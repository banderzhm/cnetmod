module;

#include <cnetmod/config.hpp>

module cnetmod.protocol.grpc.client;

import std;

import cnetmod.protocol.http;
import cnetmod.io.io_context;
import cnetmod.coro.task;
import cnetmod.coro.cancel;
import cnetmod.coro.generator;
import cnetmod.protocol.http.semantics;
import cnetmod.protocol.http.middleware.tracing;
import cnetmod.protocol.grpc.types;
import cnetmod.protocol.grpc.streaming;
import cnetmod.protocol.grpc.codec;

namespace cnetmod::grpc {

void client::close() noexcept
{
    http_.close();
}

namespace {

    auto make_unavailable(std::string message) -> status
    {
        return status{.code = status_code::unavailable,
            .message = std::move(message)};
    }

    auto cancelled_status(const cancel_token& token, std::string message) -> status
    {
        return status{
            .code = token.reason() == cancellation_reason::deadline_exceeded
                ? status_code::deadline_exceeded
                : status_code::cancelled,
            .message = std::move(message),
        };
    }

    auto make_internal(std::string message) -> status
    {
        return status{.code = status_code::internal, .message = std::move(message)};
    }

    auto response_messages(const http::response& resp, const client_options& opts)
        -> std::expected<std::vector<byte_buffer>, status>
    {
        auto encoding =
            compression_from_header(header_value(resp.headers(), "grpc-encoding"))
                .value_or(compression_algorithm::identity);
        auto body = resp.body();
        auto frames = decode_frames(std::span<const std::byte>{
            reinterpret_cast<const std::byte*>(body.data()), body.size()});
        if (!frames)
            return std::unexpected(make_internal(frames.error().message()));
        return frames_to_messages(
            *frames, codec_options{
                         .compression = encoding,
                         .accept_compressed = (opts.accept_gzip && encoding == compression_algorithm::gzip) || (opts.accept_zstd && encoding == compression_algorithm::zstd && compression_supported(compression_algorithm::zstd)) || (opts.accept_brotli && encoding == compression_algorithm::brotli && compression_supported(compression_algorithm::brotli)),
                         .max_message_bytes = opts.max_receive_message_bytes,
                     });
    }

    auto response_unary_identity_payload(const http::response& resp,
        const client_options& opts)
        -> std::expected<byte_buffer, status>
    {
        auto encoding =
            compression_from_header(header_value(resp.headers(), "grpc-encoding"))
                .value_or(compression_algorithm::identity);
        if (encoding != compression_algorithm::identity)
        {
            auto messages = response_messages(resp, opts);
            if (!messages)
                return std::unexpected(messages.error());
            if (messages->size() > 1)
            {
                return std::unexpected(
                    make_internal("unary grpc response returned multiple messages"));
            }
            if (messages->empty())
                return byte_buffer{};
            return std::move(messages->front());
        }

        auto body = resp.body();
        if (body.empty())
            return byte_buffer{};
        if (body.size() < 5)
        {
            return std::unexpected(make_internal("invalid unary grpc frame"));
        }

        const auto* bytes = reinterpret_cast<const std::byte*>(body.data());
        if (std::to_integer<unsigned char>(bytes[0]) != 0)
        {
            return std::unexpected(
                make_internal("compressed unary grpc frame missing grpc-encoding"));
        }

        auto n = (static_cast<std::uint32_t>(std::to_integer<unsigned char>(bytes[1]))
                     << 24) |
            (static_cast<std::uint32_t>(std::to_integer<unsigned char>(bytes[2]))
                << 16) |
            (static_cast<std::uint32_t>(std::to_integer<unsigned char>(bytes[3]))
                << 8) |
            static_cast<std::uint32_t>(std::to_integer<unsigned char>(bytes[4]));
        if (static_cast<std::size_t>(n) > opts.max_receive_message_bytes)
        {
            return std::unexpected(make_status(status_code::resource_exhausted,
                "grpc message exceeds receive limit"));
        }
        if (static_cast<std::size_t>(n) + 5 != body.size())
        {
            return std::unexpected(
                make_internal("unary grpc response returned multiple messages"));
        }

        byte_buffer out;
        out.assign(bytes + 5, bytes + 5 + n);
        return out;
    }

    auto make_identity_frame_body(std::span<const std::byte> payload)
        -> std::expected<std::string, status>
    {
        if (payload.size() > std::numeric_limits<std::uint32_t>::max())
        {
            return std::unexpected(make_status(status_code::resource_exhausted,
                "grpc message exceeds frame limit"));
        }

        std::string body;
        body.reserve(payload.size() + 5);
        body.push_back('\0');
        auto n = static_cast<std::uint32_t>(payload.size());
        body.push_back(static_cast<char>((n >> 24) & 0xff));
        body.push_back(static_cast<char>((n >> 16) & 0xff));
        body.push_back(static_cast<char>((n >> 8) & 0xff));
        body.push_back(static_cast<char>(n & 0xff));
        body.append(reinterpret_cast<const char*>(payload.data()), payload.size());
        return body;
    }

    auto validate_outbound(const streaming_request& req, const client_options& opts)
        -> std::expected<void, status>
    {
        if (metadata_wire_size(req.headers) > opts.max_metadata_bytes)
        {
            return std::unexpected(make_status(status_code::resource_exhausted,
                "grpc metadata exceeds send limit"));
        }
        for (const auto& msg : req.messages)
        {
            if (msg.size() > opts.max_send_message_bytes)
            {
                return std::unexpected(make_status(status_code::resource_exhausted,
                    "grpc message exceeds send limit"));
            }
        }
        return {};
    }

    struct client_exchange
    {
        call_context context;
        message_stream_decoder decoder;
        message_stream_encoder encoder;
        std::size_t limit;
        const http::request_body_source::response_pull* pull{};
        std::vector<byte_buffer> queue;
        std::size_t index{};
        status failure;
        stream_reader read = [this] { return receive(); };
        response_stream upload;

        auto receive() -> task<std::expected<std::optional<byte_buffer>, status>>
        {
            while (failure.ok())
            {
                if (index < queue.size())
                    co_return std::optional<byte_buffer>{std::move(queue[index++])};
                auto chunk = co_await (*pull)();
                if (!chunk)
                {
                    failure = make_unavailable(chunk.error().message());
                    break;
                }
                if (!*chunk)
                    co_return std::optional<byte_buffer>{};
                auto decoded = decoder.feed(std::as_bytes(std::span{**chunk}));
                if (!decoded)
                {
                    failure = std::move(decoded.error());
                    break;
                }
                index = 0;
                queue = std::move(*decoded);
            }
            co_return std::unexpected(failure);
        }

        auto next(const http::request_body_source::response_pull& reader)
            -> task<std::optional<http::request_body_chunk>>
        {
            pull = &reader;
            try
            {
                auto item = co_await upload.next();
                pull = nullptr;
                if (!item || !failure.ok())
                    co_return std::nullopt;
                if (!*item)
                    failure = std::move(item->error());
                else if ((*item)->size() > limit)
                    failure = make_status(status_code::resource_exhausted, "request exceeds send limit");
                else
                {
                    auto frame = encoder.encode(**item);
                    if (frame)
                        co_return http::request_body_chunk{frame->begin(), frame->end()};
                    failure = std::move(frame.error());
                }
            }
            catch (...)
            {
                pull = nullptr;
                failure = make_internal("duplex producer failed");
            }
            co_return std::nullopt;
        }
    };
} // namespace

client::client(io_context& ctx, std::string base_url, http::client_options opts)
    : client(ctx, std::move(base_url),
          client_options{.http = std::move(opts)}) {}

client::client(io_context& ctx, std::string base_url, client_options opts)
    : http_(ctx, std::move(opts.http)), base_url_(std::move(base_url)), opts_(std::move(opts))
{
    if (!base_url_.empty() && base_url_.back() == '/')
    {
        base_url_.pop_back();
    }
}

auto client::send_streaming(streaming_request req)
    -> task<std::expected<streaming_response, status>>
{
    cancel_token token;
    co_return co_await send_streaming(std::move(req), token);
}

auto client::duplex(streaming_request req, duplex_handler handler, cancel_token& token)
    -> task<std::expected<streaming_response, status>>
{
    if (!handler || !req.messages.empty())
        co_return std::unexpected(make_status(status_code::invalid_argument,
            "duplex requests must be yielded by the producer"));
    co_return co_await send_streaming(std::move(req), token, std::move(handler));
}

auto client::send_streaming(streaming_request req, cancel_token& token, duplex_handler handler)
    -> task<std::expected<streaming_response, status>>
{
    if (req.compression == compression_algorithm::identity)
    {
        req.compression = opts_.default_compression;
    }
    if (auto valid = validate_outbound(req, opts_); !valid)
    {
        co_return std::unexpected(valid.error());
    }

    client_call call{
        .service = req.service,
        .method = req.method,
        .path = service_path(req.service, req.method),
        .headers = std::move(req.headers),
        .timeout = req.timeout,
    };
    for (auto& interceptor : opts_.request_interceptors)
    {
        auto accepted = interceptor(call);
        if (!accepted)
            co_return std::unexpected(accepted.error());
    }

    http::request http_req(http::http_method::POST, base_url_ + call.path);
    http_req.set_header("Content-Type", "application/grpc");
    http_req.set_header("TE", "trailers");
    std::string accepted_encodings = "identity";
    if (opts_.accept_gzip && compression_supported(compression_algorithm::gzip))
        accepted_encodings += ",gzip";
    if (opts_.accept_zstd && compression_supported(compression_algorithm::zstd))
        accepted_encodings += ",zstd";
    if (opts_.accept_brotli && compression_supported(compression_algorithm::brotli))
        accepted_encodings += ",br";
    http_req.set_header("grpc-accept-encoding", handler ? "identity" : std::move(accepted_encodings));
    if (req.compression != compression_algorithm::identity)
    {
        http_req.set_header("grpc-encoding",
            std::string(compression_name(req.compression)));
    }
    if (req.timeout.count() > 0)
    {
        http_req.set_header("grpc-timeout", format_timeout(req.timeout));
    }
    append_metadata_headers(http_req, call.headers);
    std::unique_ptr<client_exchange> exchange;
    if (handler)
    {
        exchange.reset(new client_exchange{
            .context = {.service = call.service, .method = call.method, .path = call.path,
                .headers = call.headers, .timeout = call.timeout},
            .decoder = message_stream_decoder({.max_message_bytes = opts_.max_receive_message_bytes}),
            .encoder = message_stream_encoder(req.compression), .limit = opts_.max_send_message_bytes});
        exchange->upload = handler(exchange->read, exchange->context);
        auto source = std::make_shared<http::request_body_source>(http::request_body_reader{});
        source->duplex = [&exchange](cancel_token&, const auto& reader) {
            return exchange->next(reader);
        };
        http_req.set_body_source(std::move(source));
    }
    else
    {
        auto encoded = encode_frames(req.messages, req.compression);
        if (!encoded)
            co_return std::unexpected(encoded.error());
        http_req.set_body(std::string(reinterpret_cast<const char*>(encoded->data()), encoded->size()));
    }

    auto resp = co_await http_.send(http_req, token);
    if (!resp)
        co_return std::unexpected(token.is_cancelled()
                ? cancelled_status(token, "grpc call cancelled")
                : make_unavailable(resp.error().message()));

    streaming_response out;
    out.headers = metadata_from_headers(resp->headers());
    out.st = status_from_response(*resp);
    for (auto& interceptor : opts_.response_interceptors)
    {
        interceptor(call, out.st);
    }
    if (exchange)
    {
        if (!exchange->failure.ok())
            co_return std::unexpected(exchange->failure);
        if (!out.st.ok())
            co_return std::unexpected(out.st);
        for (; exchange->index < exchange->queue.size(); ++exchange->index)
            out.messages.push_back(std::move(exchange->queue[exchange->index]));
        auto tail = exchange->decoder.feed(std::as_bytes(std::span{resp->body()}));
        if (!tail)
            co_return std::unexpected(tail.error());
        if (exchange->decoder.buffered_bytes())
            co_return std::unexpected(make_internal("truncated grpc reply"));
        for (auto& message : *tail)
            out.messages.push_back(std::move(message));
        co_return out;
    }
    auto messages = response_messages(*resp, opts_);
    if (!messages)
        co_return std::unexpected(messages.error());
    out.messages = std::move(*messages);
    if (!out.st.ok())
        co_return std::unexpected(out.st);
    co_return out;
}

auto client::unary(unary_request req)
    -> task<std::expected<unary_response, status>>
{
    cancel_token token;
    co_return co_await unary(std::move(req), token);
}

auto client::unary(unary_request req, cancel_token& token)
    -> task<std::expected<unary_response, status>>
{
    if (req.compression == compression_algorithm::identity &&
        opts_.default_compression == compression_algorithm::identity)
    {
        if (metadata_wire_size(req.headers) > opts_.max_metadata_bytes)
        {
            co_return std::unexpected(make_status(
                status_code::resource_exhausted, "grpc metadata exceeds send limit"));
        }
        if (req.payload.size() > opts_.max_send_message_bytes)
        {
            co_return std::unexpected(make_status(status_code::resource_exhausted,
                "grpc message exceeds send limit"));
        }

        client_call call{
            .service = req.service,
            .method = req.method,
            .path = service_path(req.service, req.method),
            .headers = std::move(req.headers),
            .timeout = req.timeout,
        };
        for (auto& interceptor : opts_.request_interceptors)
        {
            auto accepted = interceptor(call);
            if (!accepted)
                co_return std::unexpected(accepted.error());
        }

        auto body = make_identity_frame_body(req.payload);
        if (!body)
            co_return std::unexpected(body.error());

        http::request http_req(http::http_method::POST, base_url_ + call.path);
        http_req.set_header("Content-Type", "application/grpc");
        http_req.set_header("TE", "trailers");
        http_req.set_header("grpc-accept-encoding",
            opts_.accept_gzip ? "identity,gzip" : "identity");
        if (req.timeout.count() > 0)
        {
            http_req.set_header("grpc-timeout", format_timeout(req.timeout));
        }
        append_metadata_headers(http_req, call.headers);
        http_req.set_body(std::move(*body));

        auto resp = co_await http_.send(http_req, token);
        if (!resp)
            co_return std::unexpected(token.is_cancelled()
                    ? cancelled_status(token, "grpc call cancelled")
                    : make_unavailable(resp.error().message()));

        unary_response out{
            .st = status_from_response(*resp),
            .headers = metadata_from_headers(resp->headers()),
        };
        for (auto& interceptor : opts_.response_interceptors)
        {
            interceptor(call, out.st);
        }
        auto payload = response_unary_identity_payload(*resp, opts_);
        if (!payload)
            co_return std::unexpected(payload.error());
        out.payload = std::move(*payload);
        if (!out.st.ok())
            co_return std::unexpected(out.st);
        co_return out;
    }

    streaming_request sr{
        .service = std::move(req.service),
        .method = std::move(req.method),
        .headers = std::move(req.headers),
        .messages = {std::move(req.payload)},
        .timeout = req.timeout,
    };
    auto r = co_await send_streaming(std::move(sr), token);
    if (!r)
        co_return std::unexpected(r.error());
    if (r->messages.size() > 1)
    {
        co_return std::unexpected(
            make_internal("unary grpc response returned multiple messages"));
    }
    unary_response out{
        .st = std::move(r->st),
        .headers = std::move(r->headers),
    };
    if (!r->messages.empty())
        out.payload = std::move(r->messages.front());
    co_return out;
}

auto client::unary(unary_request req, const http::request_context& parent)
    -> task<std::expected<unary_response, status>>
{
    if (const auto context = http::tracing::context_from(parent))
        (void)inject_trace_context(req.headers, *context);
    co_return co_await unary(std::move(req));
}

auto client::unary(unary_request req,
    const http::tracing::trace_context& parent)
    -> task<std::expected<unary_response, status>>
{
    (void)inject_trace_context(req.headers, parent);
    co_return co_await unary(std::move(req));
}

auto client::client_streaming(streaming_request req)
    -> task<std::expected<unary_response, status>>
{
    auto r = co_await send_streaming(std::move(req));
    if (!r)
        co_return std::unexpected(r.error());
    if (r->messages.size() > 1)
    {
        co_return std::unexpected(make_internal(
            "client-streaming grpc response returned multiple messages"));
    }
    unary_response out{
        .st = std::move(r->st),
        .headers = std::move(r->headers),
    };
    if (!r->messages.empty())
        out.payload = std::move(r->messages.front());
    co_return out;
}

auto client::server_streaming(unary_request req)
    -> task<std::expected<streaming_response, status>>
{
    streaming_request sr{
        .service = std::move(req.service),
        .method = std::move(req.method),
        .headers = std::move(req.headers),
        .messages = {std::move(req.payload)},
        .timeout = req.timeout,
    };
    co_return co_await send_streaming(std::move(sr));
}

auto client::bidi_streaming(streaming_request req)
    -> task<std::expected<streaming_response, status>>
{
    co_return co_await send_streaming(std::move(req));
}

auto client::server_stream_messages(unary_request req)
    -> async_generator<std::expected<byte_buffer, status>>
{
    auto resp = co_await server_streaming(std::move(req));
    if (!resp)
    {
        co_yield std::unexpected(std::move(resp.error()));
        co_return;
    }
    for (auto& msg : resp->messages)
        co_yield std::move(msg);
}

auto client::bidi_stream_messages(streaming_request req)
    -> async_generator<std::expected<byte_buffer, status>>
{
    auto resp = co_await bidi_streaming(std::move(req));
    if (!resp)
    {
        co_yield std::unexpected(std::move(resp.error()));
        co_return;
    }
    for (auto& msg : resp->messages)
        co_yield std::move(msg);
}

} // namespace cnetmod::grpc
