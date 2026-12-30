module;

#include <cnetmod/config.hpp>

module cnetmod.protocol.http.v3.session;

import std;
import cnetmod.core.buffer;
import cnetmod.core.error;
import cnetmod.core.log;
import cnetmod.coro.spawn;
import cnetmod.coro.task;
import cnetmod.coro.cancel;
import cnetmod.io.io_context;
import cnetmod.protocol.http.semantics;
import cnetmod.protocol.quic;
import cnetmod.protocol.http.v3.frame;
import cnetmod.protocol.http.v3.qpack;
import cnetmod.utils;

namespace cnetmod::http::v3 {

// MSVC does not make a non-exported using-declaration from the primary module
// interface visible to an implementation unit.  Keep these local aliases so
// this implementation has the same unambiguous QUIC spelling on every
// compiler.
using quic::quic_connection;
using quic::stream_id;


#include "http3_session_shared.inc"

http3_client_session::http3_client_session(quic_connection& connection, client_request_handler handler)
    : conn_(connection), handler_(std::move(handler)), encoder_(0), decoder_(0) {}

auto http3_client_session::configure_local_settings(http3_settings settings) noexcept -> void
{
    settings_ = settings;
    // Local SETTINGS authorize the peer encoder's dynamic-table capacity.
    // Our encoder remains at zero until peer SETTINGS authorize its budget.
    decoder_.set_max_table_capacity(settings.qpack_max_table_capacity);
    decoder_.set_max_blocked_streams(settings.qpack_blocked_streams);
}

auto http3_client_session::configure_server_push(
    std::optional<std::uint64_t> max_push_id, server_push_handler handler,
    server_push_promise_handler promise_handler) -> void
{
    // A callback without a limit must not accidentally authorize pushes.
    local_max_push_id_ = max_push_id;
    push_handler_ = std::move(handler);
    push_promise_handler_ = std::move(promise_handler);
    if (!local_max_push_id_)
    {
        push_handler_ = {};
        push_promise_handler_ = {};
    }
}

auto http3_client_session::connect() -> task<std::expected<void, std::error_code>>
{
    if (control_stream_sent_)
        co_return {};
    auto sent = co_await send_control_stream(conn_, settings_);
    if (!sent)
        co_return std::unexpected(sent.error());
    control_stream_sent_ = true;
    control_stream_ = *sent;
    if (local_max_push_id_)
    {
        const auto advertised = co_await conn_.async_send(*control_stream_,
            encode_http3_frame(max_push_id_frame{*local_max_push_id_}), false);
        if (!advertised)
            co_return std::unexpected(advertised.error());
    }
    auto qpack_streams = co_await initialize_qpack_streams(conn_, qpack_encoder_stream_, qpack_decoder_stream_);
    if (!qpack_streams)
        co_return std::unexpected(qpack_streams.error());
    co_return {};
}

auto http3_client_session::close() -> task<void>
{
    co_await conn_.async_close({}, "HTTP/3 client session closed");
}

auto http3_client_session::close_all() -> task<void>
{
    co_await close();
}

auto http3_client_session::update_priority(stream_id request_stream,
    http_priority priority) -> task<std::expected<void, std::error_code>>
{
    co_return co_await send_priority_update(conn_, control_stream_,
        control_stream_mutex_, published_priorities_, request_stream, priority);
}

auto http3_client_session::cancel_server_push(std::uint64_t push_id)
    -> task<std::expected<void, std::error_code>>
{
    if (!local_max_push_id_ || push_id > *local_max_push_id_)
        co_return std::unexpected(std::make_error_code(std::errc::invalid_argument));

    // The promised-push and cancelled-push maps share qpack_mutex_ with the
    // PUSH_PROMISE parser.  Publish local suppression before putting the
    // control frame on the wire so an already buffered Push stream cannot
    // race through to the completion handler.
    co_await qpack_mutex_.lock();
    cnetmod::async_lock_guard qpack_guard{qpack_mutex_, std::adopt_lock};
    if (cancelled_pushes_.contains(push_id))
        co_return {};
    if (!promised_pushes_.contains(push_id))
        co_return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    cancelled_pushes_.insert_or_assign(push_id, true);
    qpack_guard.release();
    qpack_mutex_.unlock();

    co_await control_stream_mutex_.lock();
    cnetmod::async_lock_guard control_guard{control_stream_mutex_, std::adopt_lock};
    if (!control_stream_)
        co_return std::unexpected(std::make_error_code(std::errc::not_connected));
    const auto sent = co_await conn_.async_send(*control_stream_,
        encode_http3_frame(cancel_push_frame{push_id}), false);
    if (!sent)
    {
        control_guard.release();
        control_stream_mutex_.unlock();
        co_await qpack_mutex_.lock();
        cnetmod::async_lock_guard rollback{qpack_mutex_, std::adopt_lock};
        cancelled_pushes_.erase(push_id);
        co_return std::unexpected(sent.error());
    }
    co_return {};
}

auto http3_client_session::dispatch_server_push_promises(stream_id parent_stream)
    -> task<void>
{
    std::vector<server_push_promise> pending;
    {
        co_await qpack_mutex_.lock();
        cnetmod::async_lock_guard qpack_guard{qpack_mutex_, std::adopt_lock};
        for (const auto& [push_id, request] : promised_pushes_)
        {
            if (request.request_stream != parent_stream ||
                notified_pushes_.contains(push_id) ||
                cancelled_pushes_.contains(push_id))
                continue;
            notified_pushes_.insert_or_assign(push_id, true);
            pending.push_back({push_id, request});
        }
    }
    if (!push_promise_handler_)
        co_return;
    for (auto& promise : pending)
    {
        const auto push_id = promise.push_id;
        const auto accepted = co_await push_promise_handler_(std::move(promise));
        if (!accepted)
        {
            const auto cancelled = co_await cancel_server_push(push_id);
            if (!cancelled)
                logger::warn{"HTTP/3 could not send CANCEL_PUSH {}: {} ({})",
                    push_id, cancelled.error().message(), cancelled.error().value()};
        }
    }
}

auto http3_client_session::send_request(const http3_request& request)
    -> task<std::expected<http3_response, std::error_code>>
{
    if (request.body_source)
    {
        cnetmod::cancel_token token;
        co_return co_await send_request(request, token);
    }
    // Preserve the established hot path exactly: a normal HTTP/3 request
    // neither creates a cancellation token nor registers a wake-up callback.
    if (received_goaway_)
        co_return std::unexpected(std::make_error_code(std::errc::connection_aborted));
    auto connected = co_await connect();
    if (!connected)
        co_return std::unexpected(connected.error());

    auto stream = co_await conn_.async_open_stream(true);
    if (!stream)
        co_return std::unexpected(stream.error());
    if (request.priority)
    {
        const auto updated = co_await update_priority(*stream, *request.priority);
        if (!updated)
        {
            (void)co_await conn_.async_cancel_stream(*stream);
            co_return std::unexpected(updated.error());
        }
    }
    std::expected<void, std::error_code> sent;
    {
        co_await request_header_mutex_.lock();
        cnetmod::async_lock_guard header_guard{
            request_header_mutex_, std::adopt_lock};
        auto block = encoder_.encode(headers_for(request), *stream);
        if (!block)
            co_return std::unexpected(block.error());
        auto encoder_flush = co_await flush_qpack_encoder_instructions(
            conn_, encoder_, qpack_encoder_stream_);
        if (!encoder_flush)
            co_return std::unexpected(encoder_flush.error());
        auto headers = encode_http3_frame(headers_frame{*block});
        sent = co_await conn_.async_send(*stream, headers,
            request.body.empty() && !request.body_source && request.trailers.empty());
    }
    if (!sent)
        co_return std::unexpected(sent.error());
    if (!request.body.empty())
    {
        auto data = encode_http3_frame(data_frame{::utils::conv::to_bytes(request.body)});
        sent = co_await conn_.async_send(*stream, data, request.trailers.empty());
        if (!sent)
            co_return std::unexpected(sent.error());
    }
    if (!request.trailers.empty())
    {
        std::vector<header_field> trailers;
        trailers.reserve(request.trailers.size());
        for (const auto& [name, value] : request.trailers)
        {
            if (name.starts_with(':'))
                co_return std::unexpected(std::make_error_code(std::errc::protocol_error));
            trailers.push_back({name, value});
        }
        {
            co_await request_header_mutex_.lock();
            cnetmod::async_lock_guard header_guard{
                request_header_mutex_, std::adopt_lock};
            auto trailer_block = encoder_.encode(trailers, *stream);
            if (!trailer_block)
                co_return std::unexpected(trailer_block.error());
            auto encoder_flush = co_await flush_qpack_encoder_instructions(
                conn_, encoder_, qpack_encoder_stream_);
            if (!encoder_flush)
                co_return std::unexpected(encoder_flush.error());
            auto trailer_frame = encode_http3_frame(headers_frame{*trailer_block});
            sent = co_await conn_.async_send(*stream, trailer_frame, true);
        }
        if (!sent)
            co_return std::unexpected(sent.error());
    }

    dynamic_buffer wire{stream_read_chunk_size};
    for (;;)
    {
        auto received = co_await conn_.async_recv(*stream, wire.prepare(stream_read_chunk_size));
        if (!received)
        {
            if (received.error() == std::make_error_code(std::errc::operation_would_block))
            {
                auto ready = co_await conn_.async_wait_readable(*stream);
                if (ready)
                    continue;
                co_return std::unexpected(ready.error());
            }
            co_return std::unexpected(received.error());
        }
        if (*received == 0U)
            break;

        wire.commit(*received);
        if (max_response_body_bytes_ != 0U)
        {
            constexpr std::size_t max_framing_overhead = 64U * 1024U;
            const std::size_t wire_cap =
                (max_response_body_bytes_ > std::numeric_limits<std::size_t>::max() - max_framing_overhead)
                    ? std::numeric_limits<std::size_t>::max()
                    : max_response_body_bytes_ + max_framing_overhead;
            if (wire.readable_bytes() > wire_cap)
                co_return std::unexpected(std::make_error_code(std::errc::message_size));
        }
    }

    std::shared_ptr<channel<std::monostate>> qpack_waiter;
    auto parse_response = [&]() -> task<std::expected<http3_response, std::error_code>>
    {
        co_await qpack_mutex_.lock();
        cnetmod::async_lock_guard qpack_guard{qpack_mutex_, std::adopt_lock};
        auto& completed_headers = completed_headers_[*stream];
        auto parsed = response_from_frames(decoder_, wire.readable_view(), *stream,
            completed_headers, &promised_pushes_,
            local_max_push_id_ ? &local_max_push_id_ : nullptr,
            &push_promise_progress_, max_response_body_bytes_);
        if (!parsed && parsed.error() == std::make_error_code(std::errc::resource_unavailable_try_again))
            qpack_waiter = qpack_waiter_for(qpack_waiters_, *stream);
        else
            qpack_waiters_.erase(*stream);
        co_return parsed;
    };
    auto response = co_await parse_response();
    while (!response && response.error() == std::make_error_code(std::errc::resource_unavailable_try_again))
    {
        const auto progress = co_await wait_for_peer_qpack_progress(conn_, decoder_, qpack_decoder_stream_, *stream, qpack_waiter);
        if (!progress)
            co_return std::unexpected(std::make_error_code(std::errc::not_connected));
        response = co_await parse_response();
    }
    {
        co_await qpack_mutex_.lock();
        cnetmod::async_lock_guard qpack_guard{qpack_mutex_, std::adopt_lock};
        completed_headers_.erase(*stream);
        qpack_waiters_.erase(*stream);
    }
    if (!response)
        co_return std::unexpected(response.error());

    co_await dispatch_server_push_promises(*stream);

    auto decoder_flush = co_await flush_qpack_decoder_instructions(conn_, decoder_, qpack_decoder_stream_);
    if (!decoder_flush)
        co_return std::unexpected(decoder_flush.error());
    (void)conn_.retire_stream(*stream);

    co_return *response;
}

auto http3_client_session::connect_webtransport(const http3_request& request)
    -> task<std::expected<webtransport_session, std::error_code>>
{
    if (received_goaway_)
        co_return std::unexpected(std::make_error_code(std::errc::connection_aborted));
    if (!settings_.enable_connect_protocol || !settings_.enable_datagram ||
        request.method != http_method::CONNECT || request.protocol != "webtransport" ||
        !request.body.empty() || !request.trailers.empty())
        co_return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    auto connected = co_await connect();
    if (!connected)
        co_return std::unexpected(connected.error());

    const auto stream = co_await conn_.async_open_stream(true);
    if (!stream)
        co_return std::unexpected(stream.error());
    if (request.priority)
    {
        const auto updated = co_await update_priority(*stream, *request.priority);
        if (!updated)
        {
            (void)co_await conn_.async_cancel_stream(*stream);
            co_return std::unexpected(updated.error());
        }
    }
    const auto block = encoder_.encode(headers_for(request), *stream);
    if (!block)
        co_return std::unexpected(block.error());
    const auto encoder_flush = co_await flush_qpack_encoder_instructions(
        conn_, encoder_, qpack_encoder_stream_);
    if (!encoder_flush)
        co_return std::unexpected(encoder_flush.error());
    const auto headers = encode_http3_frame(headers_frame{*block});
    const auto sent = co_await conn_.async_send(*stream, headers, false);
    if (!sent)
        co_return std::unexpected(sent.error());

    dynamic_buffer wire{stream_read_chunk_size};
    std::shared_ptr<channel<std::monostate>> qpack_waiter;
    for (;;)
    {
        const auto received = co_await conn_.async_recv(*stream,
            wire.prepare(stream_read_chunk_size));
        if (!received)
        {
            if (received.error() != std::make_error_code(std::errc::operation_would_block))
                co_return std::unexpected(received.error());
            const auto ready = co_await conn_.async_wait_readable(*stream);
            if (!ready)
                co_return std::unexpected(ready.error());
            continue;
        }
        if (*received == 0U)
            co_return std::unexpected(std::make_error_code(std::errc::connection_aborted));
        wire.commit(*received);
        std::expected<http3_response, std::error_code> response;
        {
            co_await qpack_mutex_.lock();
            cnetmod::async_lock_guard qpack_guard{qpack_mutex_, std::adopt_lock};
            auto& completed_headers = completed_headers_[*stream];
            response = response_from_frames(decoder_, wire.readable_view(),
                *stream, completed_headers, &promised_pushes_,
                local_max_push_id_ ? &local_max_push_id_ : nullptr,
                &push_promise_progress_);
            if (!response && response.error() == std::make_error_code(std::errc::resource_unavailable_try_again))
                qpack_waiter = qpack_waiter_for(qpack_waiters_, *stream);
            else
                qpack_waiters_.erase(*stream);
        }
        if (!response)
        {
            if (response.error() == std::make_error_code(std::errc::message_size))
                continue;
            if (response.error() == std::make_error_code(std::errc::resource_unavailable_try_again))
            {
                const auto progress = co_await wait_for_peer_qpack_progress(conn_, decoder_, qpack_decoder_stream_, *stream, qpack_waiter);
                if (progress)
                    continue;
                co_return std::unexpected(std::make_error_code(std::errc::not_connected));
            }
            co_return std::unexpected(response.error());
        }
        {
            co_await qpack_mutex_.lock();
            cnetmod::async_lock_guard qpack_guard{qpack_mutex_, std::adopt_lock};
            completed_headers_.erase(*stream);
            qpack_waiters_.erase(*stream);
        }
        co_await dispatch_server_push_promises(*stream);
        const auto decoder_flush = co_await flush_qpack_decoder_instructions(
            conn_, decoder_, qpack_decoder_stream_);
        if (!decoder_flush)
            co_return std::unexpected(decoder_flush.error());
        if (response->status < 200 || response->status >= 300)
        {
            (void)co_await conn_.async_cancel_stream(*stream);
            co_return std::unexpected(std::make_error_code(std::errc::connection_refused));
        }
        webtransport_session session{conn_, *stream};
        webtransport_sessions_.insert_or_assign(*stream, session.state());
        spawn(conn_.context(), consume_webtransport_close_capsules(conn_, session.state()));
        if (!datagram_dispatcher_started_)
        {
            datagram_dispatcher_started_ = true;
            spawn(conn_.context(), dispatch_datagrams());
        }
        co_return session;
    }
}


auto http3_client_session::send_request(const http3_request& request,
    cnetmod::cancel_token& token)
    -> task<std::expected<http3_response, std::error_code>>
{

    co_await request_mutex_.lock();
    cnetmod::async_lock_guard request_guard{request_mutex_, std::adopt_lock};

    if (token.is_cancelled())
        co_return std::unexpected(cnetmod::make_error_code(cnetmod::errc::operation_aborted));
    if (received_goaway_)
        co_return std::unexpected(std::make_error_code(std::errc::connection_aborted));
    auto connected = co_await connect();
    if (!connected)
        co_return std::unexpected(connected.error());

    auto stream = co_await conn_.async_open_stream(true);
    if (!stream)
        co_return std::unexpected(stream.error());
    conn_.register_stream_cancellation(*stream, token);
    scope_guard unregister_cancellation{[this, stream]
        {
            conn_.unregister_stream_cancellation(*stream);
            if (qpack_waiters_.contains(*stream))
                (void)decoder_.cancel_blocked_stream(*stream);
            qpack_waiters_.erase(*stream);
            completed_headers_.erase(*stream);
        }};

    if (request.priority)
    {
        const auto updated = co_await update_priority(*stream, *request.priority);
        if (!updated)
        {
            (void)co_await conn_.async_cancel_stream(*stream);
            co_return std::unexpected(updated.error());
        }
    }

    auto cancel_stream = [&]() -> task<void>
    {
        (void)co_await conn_.async_cancel_stream(*stream);
    };
    std::expected<void, std::error_code> sent;
    {
        co_await request_header_mutex_.lock();
        cnetmod::async_lock_guard header_guard{
            request_header_mutex_, std::adopt_lock};
        auto block = encoder_.encode(headers_for(request), *stream);
        if (!block)
            co_return std::unexpected(block.error());
        auto encoder_flush = co_await flush_qpack_encoder_instructions(
            conn_, encoder_, qpack_encoder_stream_);
        if (!encoder_flush)
            co_return std::unexpected(encoder_flush.error());
        auto headers = encode_http3_frame(headers_frame{*block});
        sent = co_await conn_.async_send(*stream, headers,
            request.body.empty() && !request.body_source && request.trailers.empty());
    }
    if (!sent)
        co_return std::unexpected(sent.error());

    if (token.is_cancelled())
    {
        co_await cancel_stream();
        co_return std::unexpected(cnetmod::make_error_code(cnetmod::errc::operation_aborted));
    }
    if (token.is_cancelled())
    {
        co_await cancel_stream();
        co_return std::unexpected(cnetmod::make_error_code(cnetmod::errc::operation_aborted));
    }
    if (request.body_source)
    {
        const auto expected_length = request.body_source->content_length();
        std::uint64_t sent_length = 0;
        std::vector<std::byte> pending_chunk;
        auto send_pending = [&](bool fin) -> task<std::expected<void, std::error_code>>
        {
            if (pending_chunk.empty())
                co_return {};
            if (expected_length &&
                (sent_length > *expected_length ||
                    pending_chunk.size() > *expected_length - sent_length))
                co_return std::unexpected(make_error_code(http_errc::body_too_large));
            auto data = encode_http3_frame(
                data_frame{std::span<const std::byte>{pending_chunk.data(), pending_chunk.size()}});
            auto result = co_await conn_.async_send(*stream, data, fin);
            if (!result)
                co_return std::unexpected(result.error());
            sent_length += pending_chunk.size();
            pending_chunk.clear();
            co_return {};
        };
        for (;;)
        {
            if (token.is_cancelled())
            {
                co_await cancel_stream();
                co_return std::unexpected(cnetmod::make_error_code(cnetmod::errc::operation_aborted));
            }
            auto next = co_await request.body_source->next(token);
            if (!next)
            {
                if (token.is_cancelled())
                {
                    co_await cancel_stream();
                    co_return std::unexpected(cnetmod::make_error_code(cnetmod::errc::operation_aborted));
                }
                break;
            }
            const auto chunk = next->view();
            if (chunk.empty())
                continue;
            if (!pending_chunk.empty())
            {
                auto flushed = co_await send_pending(false);
                if (!flushed)
                {
                    co_await cancel_stream();
                    co_return std::unexpected(flushed.error());
                }
            }
            pending_chunk.assign(chunk.begin(), chunk.end());
        }
        if (!pending_chunk.empty())
        {
            auto flushed = co_await send_pending(request.trailers.empty());
            if (!flushed)
            {
                co_await cancel_stream();
                co_return std::unexpected(flushed.error());
            }
        }
        if (expected_length && sent_length != *expected_length)
        {
            co_await cancel_stream();
            co_return std::unexpected(make_error_code(http_errc::incomplete_message));
        }
        if (request.trailers.empty() && sent_length == 0)
        {
            sent = co_await conn_.async_send(*stream, std::span<const std::byte>{}, true);
            if (!sent)
                co_return std::unexpected(sent.error());
        }
    }
    else if (!request.body.empty())
    {
        auto data = encode_http3_frame(
            data_frame{::utils::conv::to_bytes(request.body)});
        sent = co_await conn_.async_send(*stream, data, request.trailers.empty());
        if (!sent)
            co_return std::unexpected(sent.error());
        if (token.is_cancelled())
        {
            co_await cancel_stream();
            co_return std::unexpected(cnetmod::make_error_code(cnetmod::errc::operation_aborted));
        }
    }
    if (!request.trailers.empty())
    {
        std::vector<header_field> trailers;
        trailers.reserve(request.trailers.size());
        for (const auto& [name, value] : request.trailers)
        {
            if (name.starts_with(':'))
                co_return std::unexpected(std::make_error_code(std::errc::protocol_error));
            trailers.push_back({name, value});
        }
        {
            co_await request_header_mutex_.lock();
            cnetmod::async_lock_guard header_guard{
                request_header_mutex_, std::adopt_lock};
            auto trailer_block = encoder_.encode(trailers, *stream);
            if (!trailer_block)
                co_return std::unexpected(trailer_block.error());
            auto encoder_flush = co_await flush_qpack_encoder_instructions(
                conn_, encoder_, qpack_encoder_stream_);
            if (!encoder_flush)
                co_return std::unexpected(encoder_flush.error());
            auto trailer_frame = encode_http3_frame(headers_frame{*trailer_block});
            sent = co_await conn_.async_send(*stream, trailer_frame, true);
        }
        if (!sent)
            co_return std::unexpected(sent.error());
        if (token.is_cancelled())
        {
            co_await cancel_stream();
            co_return std::unexpected(cnetmod::make_error_code(cnetmod::errc::operation_aborted));
        }
    }

    // The QUIC writer and QPACK encoder are protected during request
    // submission. Once the request FIN is on the wire, response reads are
    // independent streams and must not hold the write gate; releasing it here
    // allows HTTP/3 batch requests to receive concurrently.
    request_guard.release();
    request_mutex_.unlock();

    dynamic_buffer wire{stream_read_chunk_size};
    for (;;)
    {
        auto received = co_await conn_.async_recv(
            *stream, wire.prepare(stream_read_chunk_size));
        if (!received)
        {
            if (received.error() == std::make_error_code(std::errc::operation_would_block))
            {
                auto ready = co_await conn_.async_wait_readable(*stream, token);
                if (ready)
                    continue;
                if (token.is_cancelled())
                    co_await cancel_stream();
                co_return std::unexpected(ready.error());
            }
            co_return std::unexpected(received.error());
        }
        if (*received == 0U)
            break;

        wire.commit(*received);
        if (max_response_body_bytes_ != 0U)
        {
            constexpr std::size_t max_framing_overhead = 64U * 1024U;
            const std::size_t wire_cap =
                (max_response_body_bytes_ > std::numeric_limits<std::size_t>::max() - max_framing_overhead)
                    ? std::numeric_limits<std::size_t>::max()
                    : max_response_body_bytes_ + max_framing_overhead;
            if (wire.readable_bytes() > wire_cap)
                co_return std::unexpected(std::make_error_code(std::errc::message_size));
        }
    }

    std::shared_ptr<channel<std::monostate>> qpack_waiter;
    auto parse_response = [&]() -> task<std::expected<http3_response, std::error_code>>
    {
        co_await qpack_mutex_.lock();
        cnetmod::async_lock_guard qpack_guard{qpack_mutex_, std::adopt_lock};
        auto& completed_headers = completed_headers_[*stream];
        auto parsed = response_from_frames(decoder_, wire.readable_view(), *stream,
            completed_headers, &promised_pushes_,
            local_max_push_id_ ? &local_max_push_id_ : nullptr,
            &push_promise_progress_, max_response_body_bytes_);
        if (!parsed && parsed.error() == std::make_error_code(std::errc::resource_unavailable_try_again))
            qpack_waiter = qpack_waiter_for(qpack_waiters_, *stream);
        else
            qpack_waiters_.erase(*stream);
        co_return parsed;
    };
    auto response = co_await parse_response();
    while (!response && response.error() == std::make_error_code(std::errc::resource_unavailable_try_again))
    {
        const auto progress = co_await wait_for_peer_qpack_progress(conn_, decoder_, qpack_decoder_stream_, *stream, qpack_waiter, &token);
        if (!progress)
        {
            if (token.is_cancelled())
                co_await cancel_stream();
            co_return std::unexpected(progress.error());
        }
        response = co_await parse_response();
    }
    {
        co_await qpack_mutex_.lock();
        cnetmod::async_lock_guard qpack_guard{qpack_mutex_, std::adopt_lock};
        completed_headers_.erase(*stream);
        qpack_waiters_.erase(*stream);
    }
    if (!response)
        co_return std::unexpected(response.error());

    co_await dispatch_server_push_promises(*stream);

    auto decoder_flush = co_await flush_qpack_decoder_instructions(conn_, decoder_, qpack_decoder_stream_);
    if (!decoder_flush)
        co_return std::unexpected(decoder_flush.error());
    (void)conn_.retire_stream(*stream);

    co_return *response;
}

auto http3_client_session::send_request_streaming(const http3_request& request,
    streaming_client_response_handler handler)
    -> task<std::expected<http3_response, std::error_code>>
{
    cnetmod::cancel_token token;
    co_return co_await send_request_streaming(request, std::move(handler), token);
}

auto http3_client_session::send_request_streaming(const http3_request& request,
    streaming_client_response_handler handler, cnetmod::cancel_token& token)
    -> task<std::expected<http3_response, std::error_code>>
{
    if (!handler)
        co_return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    co_await request_mutex_.lock();
    cnetmod::async_lock_guard request_guard{request_mutex_, std::adopt_lock};

    if (token.is_cancelled())
        co_return std::unexpected(cnetmod::make_error_code(cnetmod::errc::operation_aborted));
    if (received_goaway_)
        co_return std::unexpected(std::make_error_code(std::errc::connection_aborted));
    auto connected = co_await connect();
    if (!connected)
        co_return std::unexpected(connected.error());

    auto stream = co_await conn_.async_open_stream(true);
    if (!stream)
        co_return std::unexpected(stream.error());
    conn_.register_stream_cancellation(*stream, token);
    scope_guard unregister_cancellation{[this, stream]
        {
            conn_.unregister_stream_cancellation(*stream);
            if (qpack_waiters_.contains(*stream))
                (void)decoder_.cancel_blocked_stream(*stream);
            qpack_waiters_.erase(*stream);
            completed_headers_.erase(*stream);
        }};

    if (request.priority)
    {
        const auto updated = co_await update_priority(*stream, *request.priority);
        if (!updated)
        {
            (void)co_await conn_.async_cancel_stream(*stream);
            co_return std::unexpected(updated.error());
        }
    }
    auto cancel_stream = [&]() -> task<void>
    {
        (void)co_await conn_.async_cancel_stream(*stream);
    };
    std::expected<void, std::error_code> sent;
    {
        co_await request_header_mutex_.lock();
        cnetmod::async_lock_guard header_guard{request_header_mutex_, std::adopt_lock};
        auto block = encoder_.encode(headers_for(request), *stream);
        if (!block)
            co_return std::unexpected(block.error());
        auto encoder_flush = co_await flush_qpack_encoder_instructions(
            conn_, encoder_, qpack_encoder_stream_);
        if (!encoder_flush)
            co_return std::unexpected(encoder_flush.error());
        auto headers = encode_http3_frame(headers_frame{*block});
        sent = co_await conn_.async_send(*stream, headers,
            request.body.empty() && !request.body_source && request.trailers.empty());
    }
    if (!sent)
        co_return std::unexpected(sent.error());

    if (token.is_cancelled())
    {
        co_await cancel_stream();
        co_return std::unexpected(cnetmod::make_error_code(cnetmod::errc::operation_aborted));
    }
    if (request.body_source)
    {
        const auto expected_length = request.body_source->content_length();
        std::uint64_t sent_length = 0;
        std::vector<std::byte> pending_chunk;
        auto send_pending = [&](bool fin) -> task<std::expected<void, std::error_code>>
        {
            if (pending_chunk.empty())
                co_return {};
            if (expected_length &&
                (sent_length > *expected_length ||
                    pending_chunk.size() > *expected_length - sent_length))
                co_return std::unexpected(make_error_code(http_errc::body_too_large));
            auto data = encode_http3_frame(data_frame{
                std::span<const std::byte>{pending_chunk.data(), pending_chunk.size()}});
            auto result = co_await conn_.async_send(*stream, data, fin);
            if (!result)
                co_return std::unexpected(result.error());
            sent_length += pending_chunk.size();
            pending_chunk.clear();
            co_return {};
        };
        for (;;)
        {
            if (token.is_cancelled())
            {
                co_await cancel_stream();
                co_return std::unexpected(cnetmod::make_error_code(cnetmod::errc::operation_aborted));
            }
            auto next = co_await request.body_source->next(token);
            if (!next)
            {
                if (token.is_cancelled())
                {
                    co_await cancel_stream();
                    co_return std::unexpected(cnetmod::make_error_code(
                        cnetmod::errc::operation_aborted));
                }
                break;
            }
            if (next->empty())
                continue;
            if (!pending_chunk.empty())
            {
                auto flushed = co_await send_pending(false);
                if (!flushed)
                {
                    co_await cancel_stream();
                    co_return std::unexpected(flushed.error());
                }
            }
            pending_chunk.assign(next->begin(), next->end());
        }
        if (!pending_chunk.empty())
        {
            auto flushed = co_await send_pending(request.trailers.empty());
            if (!flushed)
            {
                co_await cancel_stream();
                co_return std::unexpected(flushed.error());
            }
        }
        if (expected_length && sent_length != *expected_length)
        {
            co_await cancel_stream();
            co_return std::unexpected(make_error_code(http_errc::incomplete_message));
        }
        if (request.trailers.empty() && sent_length == 0U)
        {
            sent = co_await conn_.async_send(*stream, std::span<const std::byte>{}, true);
            if (!sent)
                co_return std::unexpected(sent.error());
        }
    }
    else if (!request.body.empty())
    {
        auto data = encode_http3_frame(data_frame{::utils::conv::to_bytes(request.body)});
        sent = co_await conn_.async_send(*stream, data, request.trailers.empty());
        if (!sent)
            co_return std::unexpected(sent.error());
    }
    if (!request.trailers.empty())
    {
        std::vector<header_field> trailers;
        trailers.reserve(request.trailers.size());
        for (const auto& [name, value] : request.trailers)
        {
            if (name.starts_with(':'))
                co_return std::unexpected(std::make_error_code(std::errc::protocol_error));
            trailers.push_back({name, value});
        }
        co_await request_header_mutex_.lock();
        cnetmod::async_lock_guard header_guard{request_header_mutex_, std::adopt_lock};
        auto trailer_block = encoder_.encode(trailers, *stream);
        if (!trailer_block)
            co_return std::unexpected(trailer_block.error());
        auto encoder_flush = co_await flush_qpack_encoder_instructions(
            conn_, encoder_, qpack_encoder_stream_);
        if (!encoder_flush)
            co_return std::unexpected(encoder_flush.error());
        sent = co_await conn_.async_send(*stream,
            encode_http3_frame(headers_frame{*trailer_block}), true);
        if (!sent)
            co_return std::unexpected(sent.error());
    }

    request_guard.release();
    request_mutex_.unlock();

    streaming_cancellation cancellation{conn_.context(), token};
    http3_response response;
    response.version = http_version::http_3;
    response.body_stream = std::make_shared<request_body_stream>();
    channel<std::expected<void, std::error_code>> handler_done{1};
    bool handler_finished{};
    bool handler_cancelled{};
    auto handler_task = [&]() -> task<void>
    {
        auto result = co_await handler(response, *response.body_stream,
            cancellation.handler);
        handler_cancelled = cancellation.handler.is_cancelled();
        handler_finished = true;
        cancellation.pump.cancel();
        response.body_stream->close();
        // Completion can resume the enclosing coroutine inline. Do not touch
        // its captured state after sending this final notification.
        (void)handler_done.try_send(std::move(result));
    };
    const auto internal_pump_stop = [&](std::error_code error)
    {
        return handler_finished && !token.is_cancelled() &&
            cancellation.pump.is_cancelled() &&
            error == cnetmod::make_error_code(cnetmod::errc::operation_aborted);
    };

    dynamic_buffer wire{stream_read_chunk_size};
    std::size_t consumed{};
    bool headers_seen{};
    bool trailers_seen{};
    bool status_seen{};
    bool handler_started{};
    bool peer_fin{};
    std::uint64_t body_length{};
    auto declared_length = std::optional<std::uint64_t>{};
    std::error_code parse_error;
    std::optional<std::expected<void, std::error_code>> handler_result;
    std::shared_ptr<channel<std::monostate>> qpack_waiter;

    auto parse_available = [&]() -> task<std::expected<void, std::error_code>>
    {
        while (consumed < wire.readable_bytes())
        {
            const auto available = wire.readable_view().subspan(consumed);
            auto decoded = decode_http3_frame(available);
            if (!decoded)
            {
                if (decoded.error() == std::make_error_code(std::errc::message_size))
                    co_return {};
                co_return std::unexpected(decoded.error());
            }
            if (decoded->second == 0U)
                co_return std::unexpected(std::make_error_code(std::errc::protocol_error));
            if (const auto* frame = std::get_if<headers_frame>(&decoded->first))
            {
                std::expected<std::vector<header_field>, std::error_code> fields;
                {
                    co_await qpack_mutex_.lock();
                    cnetmod::async_lock_guard qpack_guard{qpack_mutex_, std::adopt_lock};
                    auto& completed = completed_headers_[*stream];
                    fields = decode_header_block(decoder_,
                        frame->encoded_headers, *stream, completed);
                    if (!fields && fields.error() == std::make_error_code(std::errc::resource_unavailable_try_again))
                        qpack_waiter = qpack_waiter_for(qpack_waiters_, *stream);
                    else
                        qpack_waiters_.erase(*stream);
                }
                if (!fields)
                {
                    if (fields.error() == std::make_error_code(std::errc::resource_unavailable_try_again))
                        co_return std::unexpected(fields.error());
                    co_return std::unexpected(fields.error());
                }
                const auto applied = apply_http3_response_header_block(
                    response, *fields, headers_seen, trailers_seen, status_seen);
                if (!applied)
                    co_return std::unexpected(applied.error());
                if (!*applied)
                    continue;
                if (!handler_started)
                {
                    if (!status_seen)
                        co_return std::unexpected(std::make_error_code(std::errc::protocol_error));
                    auto length = response_declared_length(response);
                    if (!length)
                        co_return std::unexpected(length.error());
                    declared_length = *length;
                    handler_started = true;
                    spawn(conn_.context(), handler_task());
                }
            }
            else if (const auto* data = std::get_if<data_frame>(&decoded->first))
            {
                if (!headers_seen || trailers_seen)
                    co_return std::unexpected(std::make_error_code(std::errc::protocol_error));
                const bool no_body = request.method == http_method::HEAD ||
                    (response.status >= 100 && response.status < 200) ||
                    response.status == 204 || response.status == 304;
                if (no_body || (declared_length && body_length + data->data.size() > *declared_length))
                    co_return std::unexpected(std::make_error_code(std::errc::message_size));
                body_length += data->data.size();
                request_body_chunk chunk{data->data.begin(), data->data.end()};
                if (!co_await response.body_stream->send(std::move(chunk)))
                    co_return std::unexpected(cnetmod::make_error_code(cnetmod::errc::operation_aborted));
            }
            else if (const auto* promise = std::get_if<push_promise_frame>(&decoded->first))
            {
                if (!local_max_push_id_ || promise->promised_stream_id > *local_max_push_id_)
                    co_return std::unexpected(std::make_error_code(std::errc::protocol_error));
                {
                    co_await qpack_mutex_.lock();
                    cnetmod::async_lock_guard qpack_guard{qpack_mutex_, std::adopt_lock};
                    if (promised_pushes_.contains(promise->promised_stream_id))
                        co_return std::unexpected(std::make_error_code(std::errc::protocol_error));
                    auto& completed = completed_headers_[*stream];
                    auto fields = decode_header_block(decoder_,
                        promise->encoded_headers, *stream, completed);
                    if (!fields)
                    {
                        if (fields.error() == std::make_error_code(std::errc::resource_unavailable_try_again))
                            qpack_waiter = qpack_waiter_for(
                                qpack_waiters_, *stream);
                        co_return std::unexpected(fields.error());
                    }
                    completed.push_back(std::move(*fields));
                    const auto placeholder = encode_http3_frame(headers_frame{{}});
                    auto request = request_from_frames(decoder_,
                        byte_view{placeholder.data(), placeholder.size()}, *stream,
                        completed);
                    if (!request || !request->body.empty() || !request->trailers.empty())
                        co_return std::unexpected(request
                                ? std::make_error_code(std::errc::protocol_error)
                                : request.error());
                    promised_pushes_.emplace(promise->promised_stream_id,
                        std::move(*request));
                }
                (void)push_promise_progress_.try_send({});
                // Run the application decision while no QPACK gate is held:
                // rejecting here sends CANCEL_PUSH before parent DATA and the
                // delayed Push body producer can race into application code.
                co_await dispatch_server_push_promises(*stream);
            }
            else if (std::holds_alternative<goaway_frame>(decoded->first))
                co_return std::unexpected(std::make_error_code(std::errc::connection_aborted));
            else if (!std::holds_alternative<unknown_frame>(decoded->first))
                co_return std::unexpected(std::make_error_code(std::errc::protocol_error));
            consumed += decoded->second;
        }
        if (consumed != 0U)
        {
            wire.consume(consumed);
            consumed = 0U;
        }
        co_return {};
    };

    for (;;)
    {
        if (handler_finished)
            break;
        auto parsed = co_await parse_available();
        if (!parsed && parsed.error() == std::make_error_code(std::errc::resource_unavailable_try_again))
        {
            auto progress = co_await wait_for_peer_qpack_progress(conn_, decoder_, qpack_decoder_stream_, *stream, qpack_waiter, &cancellation.pump);
            if (!progress)
            {
                if (!internal_pump_stop(progress.error()))
                    parse_error = progress.error();
                break;
            }
            continue;
        }
        if (!parsed)
        {
            if (!internal_pump_stop(parsed.error()))
                parse_error = parsed.error();
            break;
        }
        if (auto done = handler_done.try_receive(); done)
        {
            handler_result = std::move(*done);
            if (!*handler_result)
                parse_error = handler_result->error();
            if (parse_error)
                break;
        }
        auto received = co_await conn_.async_recv(*stream, wire.prepare(stream_read_chunk_size));
        if (!received)
        {
            if (received.error() == std::make_error_code(std::errc::operation_would_block))
            {
                auto ready = co_await conn_.async_wait_readable(*stream, cancellation.pump);
                if (ready)
                    continue;
                if (!internal_pump_stop(ready.error()))
                    parse_error = ready.error();
                break;
            }
            parse_error = received.error();
            break;
        }
        if (*received == 0U)
        {
            peer_fin = true;
            break;
        }
        wire.commit(*received);
    }

    if (peer_fin && !parse_error)
    {
        auto parsed = co_await parse_available();
        if (!parsed && parsed.error() == std::make_error_code(std::errc::resource_unavailable_try_again))
            parse_error = std::make_error_code(std::errc::protocol_error);
        else if (!parsed)
            parse_error = parsed.error();
        if (wire.readable_bytes() != 0U && !parse_error)
            parse_error = std::make_error_code(std::errc::protocol_error);
        if (!headers_seen || !status_seen)
            parse_error = std::make_error_code(std::errc::protocol_error);
        if (declared_length && body_length != *declared_length)
            parse_error = std::make_error_code(std::errc::message_size);
    }
    response.body_stream->close();
    {
        co_await qpack_mutex_.lock();
        cnetmod::async_lock_guard qpack_guard{qpack_mutex_, std::adopt_lock};
        qpack_waiters_.erase(*stream);
    }
    if (parse_error)
    {
        cancellation.handler.cancel();
        if (handler_started)
        {
            if (!handler_result)
                handler_result = co_await handler_done.receive();
        }
    }
    else if (handler_started)
    {
        if (!handler_result)
            handler_result = co_await handler_done.receive();
    }
    // The parent callback can still be queued even after both children finish.
    // Join it before destroying either token or returning to the caller.
    co_await cancellation;
    if (token.is_cancelled() || (!parse_error && handler_cancelled))
        parse_error = cnetmod::make_error_code(cnetmod::errc::operation_aborted);
    if (!parse_error && handler_started && !handler_result)
        parse_error = std::make_error_code(std::errc::not_connected);
    if (!parse_error && handler_result && !*handler_result)
        parse_error = handler_result->error();
    if (parse_error || !peer_fin)
        co_await cancel_stream();
    if (parse_error)
        co_return std::unexpected(parse_error);
    auto decoder_flush = co_await flush_qpack_decoder_instructions(
        conn_, decoder_, qpack_decoder_stream_);
    if (!decoder_flush)
        co_return std::unexpected(decoder_flush.error());
    completed_headers_.erase(*stream);
    (void)conn_.retire_stream(*stream);
    co_return response;
}


auto http3_client_session::take_peer_unidirectional_consumed_bytes(stream_id id) noexcept
    -> std::size_t
{
    const auto cursor = peer_unidirectional_stream_bytes_.find(id);
    return cursor == peer_unidirectional_stream_bytes_.end() ? 0U
                                                             : std::exchange(cursor->second, 0U);
}

auto http3_client_session::finish_peer_unidirectional_stream(stream_id id) -> task<void>
{
    const auto type = peer_unidirectional_stream_types_.find(id);
    const bool critical = type != peer_unidirectional_stream_types_.end() &&
        (type->second == control_stream_type || type->second == qpack_encoder_stream_type ||
            type->second == qpack_decoder_stream_type);
    if (critical && !conn_.is_closed())
        co_await conn_.async_close(std::error_code{0x104, std::generic_category()},
            "HTTP/3 critical stream closed", true);
    peer_unidirectional_stream_types_.erase(id);
    peer_unidirectional_stream_bytes_.erase(id);
    (void)conn_.retire_stream(id);
}


auto http3_client_session::process_peer_unidirectional_stream(stream_id id,
    byte_view bytes) -> task<std::expected<void, std::error_code>>
{
    co_await qpack_mutex_.lock();
    cnetmod::async_lock_guard qpack_guard{qpack_mutex_, std::adopt_lock};
    if (!peer_unidirectional_stream_types_.contains(id))
    {
        const auto type = quic::decode_varint(bytes);
        if (type)
            peer_unidirectional_stream_types_.try_emplace(id, type->first);
    }
    auto result = validate_peer_uni_stream(conn_, decoder_, encoder_, peer_control_stream_seen_, peer_settings_seen_,
        peer_qpack_encoder_stream_seen_, peer_qpack_decoder_stream_seen_, peer_datagram_enabled_,
        peer_connect_protocol_enabled_, peer_webtransport_enabled_, peer_max_push_id_, received_goaway_,
        goaway_stream_id_, nullptr, true, id, bytes, peer_unidirectional_stream_types_,
        peer_unidirectional_stream_bytes_);
    if (!result)
        co_return result;
    auto completed = decoder_.take_completed_header_blocks();
    for (auto& block : completed)
    {
        completed_headers_[block.stream_id].push_back(std::move(block.headers));
    }
    qpack_guard.release();
    qpack_mutex_.unlock();
    for (const auto& block : completed)
        notify_qpack_waiter(qpack_waiters_, block.stream_id);
    co_return co_await flush_qpack_decoder_instructions(conn_, decoder_, qpack_decoder_stream_);
}

auto http3_client_session::consume_server_push_stream(stream_id id,
    byte_view bytes) -> task<std::expected<void, std::error_code>>
{
    if ((id & 0x03U) != 0x03U || !local_max_push_id_)
        co_return std::unexpected(std::make_error_code(std::errc::protocol_error));
    const auto type = quic::decode_varint(bytes);
    if (!type || type->first != push_stream_type)
        co_return std::unexpected(type
                ? std::make_error_code(std::errc::protocol_error)
                : type.error());
    const auto push_id = quic::decode_varint(bytes.subspan(type->second));
    if (!push_id || push_id->first > *local_max_push_id_)
        co_return std::unexpected(push_id
                ? std::make_error_code(std::errc::protocol_error)
                : push_id.error());
    // QUIC may deliver the unidirectional push stream before the parent
    // request stream's PUSH_PROMISE. Wait for that ordered control point
    // rather than assuming cross-stream receive order.
    bool locally_cancelled{};
    for (;;)
    {
        {
            co_await qpack_mutex_.lock();
            cnetmod::async_lock_guard qpack_guard{qpack_mutex_, std::adopt_lock};
            if (promised_pushes_.contains(push_id->first))
            {
                locally_cancelled = cancelled_pushes_.contains(push_id->first);
                if (locally_cancelled)
                {
                    promised_pushes_.erase(push_id->first);
                    notified_pushes_.erase(push_id->first);
                    cancelled_pushes_.erase(push_id->first);
                }
                break;
            }
        }
        if (conn_.is_closed())
            co_return std::unexpected(std::make_error_code(std::errc::not_connected));
        const auto progressed = co_await push_promise_progress_.receive();
        if (!progressed)
            co_return std::unexpected(std::make_error_code(std::errc::not_connected));
    }

    if (locally_cancelled)
    {
        (void)co_await conn_.async_cancel_stream(id);
        (void)conn_.retire_stream(id);
        co_return {};
    }

    http3_request promise;
    http3_response response;
    std::shared_ptr<channel<std::monostate>> qpack_waiter;
    for (;;)
    {
        std::expected<http3_response, std::error_code> parsed;
        {
            co_await qpack_mutex_.lock();
            cnetmod::async_lock_guard qpack_guard{qpack_mutex_, std::adopt_lock};
            const auto promised = promised_pushes_.find(push_id->first);
            if (promised == promised_pushes_.end())
                co_return std::unexpected(std::make_error_code(std::errc::protocol_error));
            promise = promised->second;
            auto& completed_headers = completed_headers_[id];
            parsed = response_from_frames(decoder_,
                bytes.subspan(type->second + push_id->second), id,
                completed_headers);
            if (!parsed && parsed.error() == std::make_error_code(std::errc::resource_unavailable_try_again))
                qpack_waiter = qpack_waiter_for(qpack_waiters_, id);
            else
                qpack_waiters_.erase(id);
            if (parsed)
            {
                promised_pushes_.erase(push_id->first);
                notified_pushes_.erase(push_id->first);
                cancelled_pushes_.erase(push_id->first);
                completed_headers_.erase(id);
                auto decoder_flush = co_await flush_qpack_decoder_instructions(
                    conn_, decoder_, qpack_decoder_stream_);
                if (!decoder_flush)
                    co_return std::unexpected(decoder_flush.error());
                response = std::move(*parsed);
            }
        }
        if (parsed)
            break;
        if (parsed.error() !=
            std::make_error_code(std::errc::resource_unavailable_try_again))
            co_return std::unexpected(parsed.error());
        // The peer encoder stream shares qpack_mutex_; wait outside the
        // critical section so its instruction consumer can make progress.
        const auto progress = co_await wait_for_peer_qpack_progress(conn_, decoder_, qpack_decoder_stream_, id, qpack_waiter);
        if (!progress)
            co_return std::unexpected(std::make_error_code(std::errc::not_connected));
    }

    if (push_handler_)
    {
        auto handled = co_await push_handler_(std::move(promise),
            std::move(response));
        if (!handled)
        {
            (void)co_await conn_.async_cancel_stream(id);
            // Application rejection is not an HTTP/3 connection error. The
            // parent request and unrelated pushes remain usable.
            co_return {};
        }
    }
    (void)conn_.retire_stream(id);
    co_return {};
}

auto http3_client_session::accepting_requests() const noexcept -> bool
{
    return !received_goaway_ && !conn_.is_closed();
}

auto http3_client_session::peer_settings_received() const noexcept -> bool
{
    return peer_settings_seen_;
}

auto make_http3_server_session(quic_connection& connection, server_request_handler handler)
    -> std::unique_ptr<http3_server_session>
{
    return std::make_unique<http3_server_session>(connection, std::move(handler));
}

auto http3_client_session::datagrams_enabled() const noexcept -> bool
{
    return settings_.enable_datagram && peer_settings_seen_ && peer_datagram_enabled_;
}

auto http3_client_session::webtransport_enabled() const noexcept -> bool
{
    return datagrams_enabled() && settings_.enable_connect_protocol &&
        settings_.enable_webtransport && peer_connect_protocol_enabled_ &&
        peer_webtransport_enabled_;
}

auto http3_client_session::route_webtransport_stream(stream_id id, byte_view bytes,
    bool unidirectional) -> std::expected<bool, std::error_code>
{
    if (webtransport_sessions_.empty())
        return false;
    if (!unidirectional)
    {
        auto session_id = quic::decode_varint(bytes);
        if (!session_id)
        {
            if (session_id.error() == std::make_error_code(std::errc::bad_message))
                return std::unexpected(std::make_error_code(std::errc::message_size));
            return false;
        }
        if (session_id->first == webtransport_legacy_bidirectional_stream_type)
        {
            session_id = quic::decode_varint(bytes.subspan(session_id->second));
            if (!session_id)
                return std::unexpected(std::make_error_code(std::errc::message_size));
        }
        const auto session = webtransport_sessions_.find(static_cast<stream_id>(session_id->first));
        if (session == webtransport_sessions_.end())
            return false;
        if (!is_webtransport_session_id(session_id->first))
            return std::unexpected(std::make_error_code(std::errc::protocol_error));
        session->second->owned_streams.insert(id);
        if (!session->second->streams.try_send(id))
        {
            session->second->owned_streams.erase(id);
            return std::unexpected(std::make_error_code(std::errc::protocol_error));
        }
        return true;
    }
    const auto type = quic::decode_varint(bytes);
    if (!type)
        return std::unexpected(std::make_error_code(std::errc::message_size));
    if (type->first != webtransport_unidirectional_stream_type)
        return false;
    const auto session_id = quic::decode_varint(bytes.subspan(type->second));
    if (!session_id)
        return std::unexpected(std::make_error_code(std::errc::message_size));
    const auto session = webtransport_sessions_.find(static_cast<stream_id>(session_id->first));
    if (session == webtransport_sessions_.end() || !is_webtransport_session_id(session_id->first))
        return std::unexpected(std::make_error_code(std::errc::protocol_error));
    session->second->owned_streams.insert(id);
    if (!session->second->streams.try_send(id))
    {
        session->second->owned_streams.erase(id);
        return std::unexpected(std::make_error_code(std::errc::protocol_error));
    }
    return true;
}

auto http3_client_session::send_datagram(std::uint64_t context_id, byte_view payload)
    -> task<std::expected<void, std::error_code>>
{
    if (!datagrams_enabled())
        co_return std::unexpected(std::make_error_code(std::errc::not_supported));
    const auto wire = encode_http_datagram({context_id, payload});
    co_return co_await conn_.async_send_datagram(wire);
}

auto http3_client_session::receive_datagram()
    -> task<std::expected<std::pair<std::uint64_t, std::vector<std::byte>>, std::error_code>>
{
    if (!datagrams_enabled())
        co_return std::unexpected(std::make_error_code(std::errc::not_supported));
    if (!datagram_dispatcher_started_)
    {
        datagram_dispatcher_started_ = true;
        spawn(conn_.context(), dispatch_datagrams());
    }
    auto datagram = co_await http_datagrams_.receive();
    if (!datagram)
        co_return std::unexpected(std::make_error_code(std::errc::not_connected));
    co_return std::move(*datagram);
}

auto http3_client_session::dispatch_datagrams() -> task<void>
{
    while (!conn_.is_closed())
    {
        auto wire = co_await conn_.async_receive_datagram();
        if (!wire)
            break;
        auto decoded = decode_http_datagram(byte_view{wire->data(), wire->size()});
        if (!decoded)
            continue;
        std::vector<std::byte> payload(decoded->payload.begin(), decoded->payload.end());
        const auto session_id = webtransport_session_id_from_datagram_context(decoded->context_id);
        if (session_id)
        {
            if (const auto session = webtransport_sessions_.find(*session_id);
                session != webtransport_sessions_.end() && !session->second->closed.load())
            {
                (void)session->second->datagrams.try_send(std::move(payload));
                continue;
            }
        }
        (void)http_datagrams_.try_send(
            std::pair{decoded->context_id, std::move(payload)});
    }
    http_datagrams_.close();
    for (auto& [_, session] : webtransport_sessions_)
        session->datagrams.close();
}

auto make_http3_server_session(quic_connection& connection,
    async_server_request_handler handler) -> std::unique_ptr<http3_server_session>
{
    return std::make_unique<http3_server_session>(connection, std::move(handler));
}

auto make_http3_server_session(quic_connection& connection,
    streaming_server_request_handler handler) -> std::unique_ptr<http3_server_session>
{
    return std::make_unique<http3_server_session>(connection, std::move(handler));
}

auto make_http3_server_session(quic_connection& connection,
    async_webtransport_handler handler) -> std::unique_ptr<http3_server_session>
{
    return std::make_unique<http3_server_session>(connection, std::move(handler));
}

auto make_http3_server_session(quic_connection& connection, http3_server_handlers handlers)
    -> std::unique_ptr<http3_server_session>
{
    return std::make_unique<http3_server_session>(connection, std::move(handlers));
}

auto make_http3_client_session(quic_connection& connection, client_request_handler handler)
    -> std::unique_ptr<http3_client_session>
{
    return std::make_unique<http3_client_session>(connection, std::move(handler));
}


} // namespace cnetmod::http::v3
