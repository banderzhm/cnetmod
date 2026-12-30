module;

#include <cnetmod/config.hpp>

module cnetmod.protocol.http;

import std;
import cnetmod.protocol.http.semantics;
import :request;
import :response;
import :client;
import :client_response_semantics;
import cnetmod.core.error;
import cnetmod.coro.task;
import cnetmod.coro.cancel;
import cnetmod.protocol.http.v2.frame;
import cnetmod.protocol.http.v2.settings;
import cnetmod.protocol.http.v2.header_compression;

namespace cnetmod::http {
namespace {

struct h2_stream_ctx
{
    std::uint32_t stream_id = 0;
    std::string_view upload_body;
    std::size_t upload_offset = 0;
    bool upload_done = true;
    bool is_streaming = false;
    std::int64_t send_window = 65'535;
    std::uint32_t recv_window = 65'535;
    std::uint32_t recv_consumed = 0;
    detail::client_response_assembler response_state{http_version::http_2, false};

    [[nodiscard]] auto is_terminal() const noexcept -> bool
    {
        return response_state.is_terminal();
    }
};

auto h2_format_authority(std::string_view host, std::uint16_t port, bool is_ssl)
    -> std::string
{
    const bool is_ipv6 = host.find(':') != std::string_view::npos && !host.starts_with('[');
    const std::uint16_t default_port = is_ssl ? 443U : 80U;
    std::string out;
    if (is_ipv6)
    {
        out.push_back('[');
        out.append(host);
        out.push_back(']');
    }
    else
    {
        out.append(host);
    }
    if (port != 0U && port != default_port)
    {
        out.push_back(':');
        out.append(std::to_string(port));
    }
    return out;
}

void h2_append_frame(std::vector<std::byte>& output, v2::frame_header header,
    std::span<const std::byte> payload)
{
    header.length = static_cast<std::uint32_t>(payload.size());
    const auto encoded = v2::encode_frame_header(header);
    output.insert(output.end(), encoded.begin(), encoded.end());
    output.insert(output.end(), payload.begin(), payload.end());
}

void h2_append_window_update(std::vector<std::byte>& output,
    std::uint32_t stream_id, std::uint32_t increment)
{
    if (increment == 0U)
        return;
    const std::uint32_t clamped = std::min<std::uint32_t>(increment, 0x7fff'ffffU);
    const std::array<std::byte, 4> payload{
        static_cast<std::byte>((clamped >> 24U) & 0x7fU),
        static_cast<std::byte>((clamped >> 16U) & 0xffU),
        static_cast<std::byte>((clamped >> 8U) & 0xffU),
        static_cast<std::byte>(clamped & 0xffU),
    };
    h2_append_frame(output,
        {.type = v2::frame_type::window_update, .stream_id = stream_id},
        payload);
}

[[nodiscard]] auto h2_strip_data_padding(std::uint8_t flags,
    std::span<const std::byte> payload)
    -> std::expected<std::span<const std::byte>, std::error_code>
{
    if ((flags & 0x08U) == 0U)
        return payload;
    if (payload.empty())
        return std::unexpected(make_error_code(std::errc::protocol_error));
    const auto pad_len = std::to_integer<std::size_t>(payload.front());
    if (1U + pad_len > payload.size())
        return std::unexpected(make_error_code(std::errc::protocol_error));
    return payload.subspan(1U, payload.size() - 1U - pad_len);
}

[[nodiscard]] auto h2_strip_headers_framing(std::uint8_t flags,
    std::span<const std::byte> payload)
    -> std::expected<std::span<const std::byte>, std::error_code>
{
    std::size_t offset = 0U;
    std::size_t pad_len = 0U;
    if ((flags & 0x08U) != 0U)
    {
        if (payload.empty())
            return std::unexpected(make_error_code(std::errc::protocol_error));
        pad_len = std::to_integer<std::size_t>(payload.front());
        offset += 1U;
    }
    if ((flags & 0x20U) != 0U)
    {
        if (offset + 5U > payload.size())
            return std::unexpected(make_error_code(std::errc::protocol_error));
        offset += 5U;
    }
    if (offset + pad_len > payload.size())
        return std::unexpected(make_error_code(std::errc::protocol_error));
    return payload.subspan(offset, payload.size() - offset - pad_len);
}

[[nodiscard]] auto h2_decode_window_update(std::span<const std::byte> payload)
    -> std::expected<std::uint32_t, std::error_code>
{
    if (payload.size() != 4U)
        return std::unexpected(make_error_code(std::errc::protocol_error));
    const std::uint32_t inc =
        (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(payload[0]) & 0x7fU) << 24U) |
        (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(payload[1])) << 16U) |
        (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(payload[2])) << 8U) |
        static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(payload[3]));
    if (inc == 0U)
        return std::unexpected(make_error_code(std::errc::protocol_error));
    return inc;
}

[[nodiscard]] auto h2_build_request_headers(const request& req,
    std::string_view host, std::uint16_t port, bool is_ssl,
    const cookie_jar* cookies, std::string_view default_user_agent,
    v2::header_compression& encoder)
    -> std::expected<std::vector<std::byte>, std::error_code>
{
    std::string authority(req.get_header("Host"));
    if (authority.empty())
        authority = h2_format_authority(host, port, is_ssl);
    std::string target(req.uri());
    if (target.starts_with("http://") || target.starts_with("https://"))
    {
        auto parsed = url::parse(target);
        if (!parsed)
            return std::unexpected(make_error_code(http_errc::invalid_uri));
        target = parsed->path;
        if (!parsed->query.empty())
        {
            target.push_back('?');
            target += parsed->query;
        }
    }
    if (target.empty())
        target = "/";
    const std::string cookie_path = target;
    std::vector<v2::header_field> fields{
        {":method", std::string(method_to_string(req.method()))},
        {":scheme", is_ssl ? "https" : "http"},
        {":authority", std::move(authority)},
        {":path", std::move(target)},
    };
    fields.reserve(fields.size() + req.headers().size() + 2U);
    bool has_cookie = false;
    bool has_user_agent = false;
    for (const auto& [name, value] : req.headers())
    {
        std::string lowercase;
        lowercase.reserve(name.size());
        for (const auto ch : name)
            lowercase.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
        if (lowercase == "host" || lowercase == "connection" || lowercase == "transfer-encoding" ||
            lowercase == "upgrade" || lowercase == "keep-alive" || lowercase == "proxy-connection")
            continue;
        if (lowercase == "cookie")
            has_cookie = true;
        else if (lowercase == "user-agent")
            has_user_agent = true;
        fields.push_back({std::move(lowercase), value,
            lowercase == "authorization" || lowercase == "cookie"});
    }
    if (!has_user_agent && !default_user_agent.empty())
    {
        fields.push_back({"user-agent", std::string(default_user_agent), false});
    }
    if (!has_cookie && cookies != nullptr)
    {
        auto generated_cookie = cookies->to_cookie_header(host, cookie_path, is_ssl);
        if (!generated_cookie.empty())
            fields.push_back({"cookie", std::move(generated_cookie), true});
    }
    auto block = encoder.encode(fields);
    if (!block)
        return std::unexpected(block.error());
    return std::move(*block);
}

} // namespace

// =============================================================================
// Unified HTTP/2 Client Protocol Driver
//
// Single shared implementation of Connection State, Stream State, Frame Reader
// (HEADERS/CONTINUATION/DATA/WINDOW_UPDATE/SETTINGS/PING/RST_STREAM/GOAWAY),
// and Frame Writer (DATA framing, two-level flow control, fair round-robin
// uploads, and coalesced control writes) used by send(), send_batch(), and
// streaming uploads alike.
// =============================================================================

struct client::h2_driver
{
    client& owner;
    connection_state& conn;
    std::uint32_t stream_target_window;
    std::vector<std::byte> outbound;
    std::array<std::byte, 16 * 1024> read_scratch{};
    std::optional<std::uint32_t> continuation_stream;
    std::vector<std::byte> header_block_buf;
    bool header_block_end_stream = false;

    explicit h2_driver(client& c)
        : owner(c),
          conn(*c.state_),
          stream_target_window(std::clamp<std::uint32_t>(
              c.options_.h2_initial_window_size, 65'535U, 0x7fff'ffffU))
    {
        if (conn.h2_read_buffer.capacity() < 16 * 1024)
            conn.h2_read_buffer.reserve(16 * 1024);
    }

    // ---- Frame Writer ----

    void ensure_preface_or_piggyback()
    {
        if (!conn.h2_initialized)
        {
            constexpr std::string_view preface = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
            for (const auto ch : preface)
                outbound.push_back(static_cast<std::byte>(ch));
            const std::uint32_t conn_window = std::clamp<std::uint32_t>(
                owner.options_.h2_connection_window_size, 65'535U, 0x7fff'ffffU);
            const v2::settings settings{
                .max_concurrent_streams = owner.options_.h2_max_concurrent_streams,
                .initial_window_size = stream_target_window};
            const auto values = v2::encode_settings(settings);
            h2_append_frame(outbound, {.type = v2::frame_type::settings}, values);
            if (conn_window > 65'535U)
                h2_append_window_update(outbound, 0U, conn_window - 65'535U);
            conn.h2_conn_target_window = conn_window;
            conn.h2_conn_recv_window = conn_window;
            conn.h2_conn_consumed = 0U;
            conn.h2_conn_send_window = 65'535;
            conn.h2_peer_initial_window_size = 65'535U;
            conn.h2_peer_max_frame_size = 16'384U;
            conn.h2_peer_max_concurrent_streams = 100U;
            conn.h2_goaway_received = false;
            conn.h2_goaway_last_stream_id = 0x7fff'ffffU;
            conn.h2_initialized = true;
            return;
        }
        const std::uint32_t piggyback_threshold =
            std::max<std::uint32_t>(1U, conn.h2_conn_target_window / 4U);
        if (conn.h2_conn_consumed >= piggyback_threshold)
        {
            const std::uint32_t inc = conn.h2_conn_consumed;
            h2_append_window_update(outbound, 0U, inc);
            conn.h2_conn_recv_window += inc;
            conn.h2_conn_consumed = 0U;
        }
    }

    [[nodiscard]] auto open_stream(const request& req, h2_stream_ctx& st,
        bool streaming_body) -> std::expected<void, std::error_code>
    {
        if (conn.h2_goaway_received)
            return std::unexpected(make_error_code(std::errc::connection_aborted));
        const auto sid = conn.h2_next_stream_id;
        if (sid == 0U || sid > 0x7fff'fffdU)
            return std::unexpected(make_error_code(std::errc::resource_unavailable_try_again));
        conn.h2_next_stream_id += 2U;

        auto block = h2_build_request_headers(
            req, conn.host, conn.port, conn.is_ssl,
            owner.options_.enable_cookies ? &owner.cookies_ : nullptr,
            owner.options_.user_agent, conn.h2_encoder);
        if (!block)
            return std::unexpected(block.error());

        const bool has_body = streaming_body || !req.body().empty();
        const std::size_t max_frame = std::clamp<std::size_t>(
            conn.h2_peer_max_frame_size, 16'384U, 16'777'215U);
        if (block->size() <= max_frame)
        {
            h2_append_frame(outbound,
                {.type = v2::frame_type::headers,
                 .flags = static_cast<std::uint8_t>(0x4 | (!has_body ? 0x1 : 0x0)),
                 .stream_id = sid},
                *block);
        }
        else
        {
            h2_append_frame(outbound,
                {.type = v2::frame_type::headers,
                 .flags = static_cast<std::uint8_t>(!has_body ? 0x1 : 0x0),
                 .stream_id = sid},
                std::span{*block}.first(max_frame));
            for (std::size_t off = max_frame; off < block->size();)
            {
                const auto n = std::min(max_frame, block->size() - off);
                const bool last = (off + n == block->size());
                h2_append_frame(outbound,
                    {.type = v2::frame_type::continuation,
                     .flags = static_cast<std::uint8_t>(last ? 0x4 : 0x0),
                     .stream_id = sid},
                    std::span{*block}.subspan(off, n));
                off += n;
            }
        }

        st.stream_id = sid;
        st.send_window = static_cast<std::int64_t>(conn.h2_peer_initial_window_size);
        st.recv_window = stream_target_window;
        st.is_streaming = streaming_body;
        st.response_state.reset_for(http_version::http_2, req.method() == http_method::HEAD,
            owner.options_.http1_response_body_limit);
        if (has_body && !streaming_body)
        {
            st.upload_body = req.body();
            st.upload_offset = 0U;
            st.upload_done = false;
        }
        else
        {
            st.upload_done = !streaming_body;
        }
        return {};
    }

    void queue_pending_uploads(std::span<h2_stream_ctx> streams)
    {
        const std::size_t max_frame = std::clamp<std::size_t>(
            conn.h2_peer_max_frame_size, 16'384U, 16'777'215U);
        bool progressed = true;
        while (progressed && conn.h2_conn_send_window > 0)
        {
            progressed = false;
            for (auto& st : streams)
            {
                if (st.is_streaming || st.upload_done || st.is_terminal())
                    continue;
                const std::size_t remaining = st.upload_body.size() - st.upload_offset;
                if (remaining == 0U)
                {
                    h2_append_frame(outbound,
                        {.type = v2::frame_type::data, .flags = 0x1, .stream_id = st.stream_id},
                        {});
                    st.upload_done = true;
                    progressed = true;
                    continue;
                }
                if (conn.h2_conn_send_window <= 0 || st.send_window <= 0)
                    continue;
                const auto window_cap = static_cast<std::size_t>(
                    std::min<std::int64_t>(conn.h2_conn_send_window, st.send_window));
                const auto chunk_len = std::min({max_frame, remaining, window_cap});
                if (chunk_len == 0U)
                    continue;
                const bool is_final = (st.upload_offset + chunk_len == st.upload_body.size());
                h2_append_frame(outbound,
                    {.type = v2::frame_type::data,
                     .flags = static_cast<std::uint8_t>(is_final ? 0x1 : 0x0),
                     .stream_id = st.stream_id},
                    {reinterpret_cast<const std::byte*>(st.upload_body.data() + st.upload_offset),
                     chunk_len});
                st.upload_offset += chunk_len;
                conn.h2_conn_send_window -= static_cast<std::int64_t>(chunk_len);
                st.send_window -= static_cast<std::int64_t>(chunk_len);
                if (is_final)
                    st.upload_done = true;
                progressed = true;
            }
        }
    }

    [[nodiscard]] auto flush_outbound(cancel_token* token)
        -> task<std::expected<void, std::error_code>>
    {
        if (outbound.empty())
            co_return {};
        const std::string_view view{
            reinterpret_cast<const char*>(outbound.data()), outbound.size()};
        auto res = token ? co_await owner.write_data(view, *token)
                         : co_await owner.write_data(view);
        outbound.clear();
        co_return res;
    }

    // ---- Receive Flow Control Accounting ----

    [[nodiscard]] auto account_conn_recv(std::uint32_t frame_len)
        -> std::expected<void, std::error_code>
    {
        if (frame_len == 0U)
            return {};
        if (frame_len > conn.h2_conn_recv_window)
            return std::unexpected(make_error_code(std::errc::protocol_error));
        conn.h2_conn_recv_window -= frame_len;
        const std::uint64_t total =
            static_cast<std::uint64_t>(conn.h2_conn_consumed) + frame_len;
        conn.h2_conn_consumed = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(total, 0x7fff'ffffU));
        if (conn.h2_conn_consumed >= std::max<std::uint32_t>(1U, conn.h2_conn_target_window / 2U))
        {
            const std::uint32_t inc = conn.h2_conn_consumed;
            h2_append_window_update(outbound, 0U, inc);
            conn.h2_conn_recv_window += inc;
            conn.h2_conn_consumed = 0U;
        }
        return {};
    }

    [[nodiscard]] auto account_stream_recv(h2_stream_ctx& st,
        std::uint32_t frame_len, bool end_stream)
        -> std::expected<void, std::error_code>
    {
        if (frame_len == 0U)
            return {};
        if (frame_len > st.recv_window)
            return std::unexpected(make_error_code(std::errc::protocol_error));
        st.recv_window -= frame_len;
        if (!end_stream)
        {
            const std::uint64_t total =
                static_cast<std::uint64_t>(st.recv_consumed) + frame_len;
            st.recv_consumed = static_cast<std::uint32_t>(
                std::min<std::uint64_t>(total, 0x7fff'ffffU));
            if (st.recv_consumed >= std::max<std::uint32_t>(1U, stream_target_window / 2U))
            {
                const std::uint32_t inc = st.recv_consumed;
                h2_append_window_update(outbound, st.stream_id, inc);
                st.recv_window += inc;
                st.recv_consumed = 0U;
            }
        }
        return {};
    }

    // ---- Unified Frame Reader ----

    [[nodiscard]] static auto find_stream(std::span<h2_stream_ctx> streams,
        const std::unordered_map<std::uint32_t, std::size_t>* index_map,
        std::uint32_t stream_id) noexcept -> h2_stream_ctx*
    {
        if (index_map != nullptr)
        {
            const auto it = index_map->find(stream_id);
            return it == index_map->end() ? nullptr : &streams[it->second];
        }
        for (auto& st : streams)
        {
            if (st.stream_id == stream_id)
                return &st;
        }
        return nullptr;
    }

    [[nodiscard]] auto read_exact(std::size_t need, cancel_token* token)
        -> task<std::expected<void, std::error_code>>
    {
        auto& input = conn.h2_read_buffer;
        while (input.size() < need)
        {
            const auto read = token
                ? co_await owner.read_data(read_scratch.data(), read_scratch.size(), *token)
                : co_await owner.read_data(read_scratch.data(), read_scratch.size());
            if (!read || *read == 0U)
                co_return std::unexpected(read ? make_error_code(std::errc::connection_reset) : read.error());
            input.insert(input.end(), read_scratch.begin(),
                read_scratch.begin() + static_cast<std::ptrdiff_t>(*read));
        }
        co_return {};
    }

    /// Reads and processes one HTTP/2 frame, updates stream/connection state,
    /// coalesces any resulting control + newly unblocked upload frames, and
    /// returns the number of streams that transitioned to a terminal state.
    [[nodiscard]] auto step_frame(std::span<h2_stream_ctx> streams,
        const std::unordered_map<std::uint32_t, std::size_t>* index_map,
        cancel_token* token)
        -> task<std::expected<std::size_t, std::error_code>>
    {
        if (const auto ok = co_await read_exact(v2::frame_header_size, token); !ok)
            co_return std::unexpected(ok.error());

        auto& input = conn.h2_read_buffer;
        const auto header = v2::decode_frame_header({input.data(), v2::frame_header_size});
        if (!header || header->length > 16 * 1024 * 1024)
            co_return std::unexpected(header ? make_error_code(std::errc::message_size) : header.error());

        const auto required = v2::frame_header_size + static_cast<std::size_t>(header->length);
        if (const auto ok = co_await read_exact(required, token); !ok)
            co_return std::unexpected(ok.error());

        const auto payload = std::span{input.data() + v2::frame_header_size,
            static_cast<std::size_t>(header->length)};
        std::size_t newly_finished = 0U;

        cookie_jar* cookies = owner.options_.enable_cookies ? &owner.cookies_ : nullptr;
        auto dispatch_header_block = [&](std::uint32_t sid, std::span<const std::byte> blk,
                                         bool end_stream) -> std::expected<void, std::error_code>
        {
            const auto decoded = conn.h2_decoder.decode(blk);
            if (!decoded)
                return std::unexpected(decoded.error());
            if (auto* st = find_stream(streams, index_map, sid); st != nullptr)
            {
                const bool was_term = st->is_terminal();
                auto done = st->response_state.on_header_block(*decoded, end_stream, cookies);
                if (!done)
                    return std::unexpected(done.error());
                if (!was_term && *done)
                    ++newly_finished;
            }
            return {};
        };

        if (continuation_stream.has_value())
        {
            if (header->type != v2::frame_type::continuation ||
                header->stream_id != *continuation_stream)
                co_return std::unexpected(make_error_code(std::errc::protocol_error));
            header_block_buf.insert(header_block_buf.end(), payload.begin(), payload.end());
            if ((header->flags & 0x04U) != 0U)
            {
                const auto sid = *continuation_stream;
                continuation_stream.reset();
                const auto ok = dispatch_header_block(sid, header_block_buf, header_block_end_stream);
                header_block_buf.clear();
                if (!ok)
                    co_return std::unexpected(ok.error());
            }
        }
        else if (header->type == v2::frame_type::settings)
        {
            if ((header->flags & 0x1U) == 0U)
            {
                v2::settings peer{};
                peer.initial_window_size = conn.h2_peer_initial_window_size;
                peer.max_frame_size = conn.h2_peer_max_frame_size;
                peer.max_concurrent_streams = conn.h2_peer_max_concurrent_streams;
                if (const auto err = v2::decode_settings(payload, peer); err)
                    co_return std::unexpected(err);
                conn.h2_encoder.set_dynamic_table_limit(peer.header_table_size);
                conn.h2_peer_max_frame_size = std::clamp<std::uint32_t>(
                    peer.max_frame_size, 16'384U, 16'777'215U);
                conn.h2_peer_max_concurrent_streams = peer.max_concurrent_streams;
                const std::int64_t delta =
                    static_cast<std::int64_t>(peer.initial_window_size) -
                    static_cast<std::int64_t>(conn.h2_peer_initial_window_size);
                conn.h2_peer_initial_window_size = peer.initial_window_size;
                if (delta != 0)
                {
                    for (auto& st : streams)
                    {
                        if (!st.is_terminal())
                        {
                            st.send_window += delta;
                            if (st.send_window > 0x7fff'ffffLL)
                                co_return std::unexpected(make_error_code(std::errc::protocol_error));
                        }
                    }
                }
                h2_append_frame(outbound, {.type = v2::frame_type::settings, .flags = 0x1}, {});
            }
        }
        else if (header->type == v2::frame_type::ping && (header->flags & 0x1U) == 0U)
        {
            h2_append_frame(outbound, {.type = v2::frame_type::ping, .flags = 0x1}, payload);
        }
        else if (header->type == v2::frame_type::window_update)
        {
            const auto inc = h2_decode_window_update(payload);
            if (!inc)
                co_return std::unexpected(inc.error());
            if (header->stream_id == 0U)
            {
                conn.h2_conn_send_window += static_cast<std::int64_t>(*inc);
                if (conn.h2_conn_send_window > 0x7fff'ffffLL)
                    co_return std::unexpected(make_error_code(std::errc::protocol_error));
            }
            else if (auto* st = find_stream(streams, index_map, header->stream_id); st != nullptr)
            {
                st->send_window += static_cast<std::int64_t>(*inc);
                if (st->send_window > 0x7fff'ffffLL)
                    co_return std::unexpected(make_error_code(std::errc::protocol_error));
            }
        }
        else if (header->type == v2::frame_type::headers)
        {
            const auto fragment = h2_strip_headers_framing(header->flags, payload);
            if (!fragment)
                co_return std::unexpected(fragment.error());
            const bool end_stream = (header->flags & 0x01U) != 0U;
            const bool end_headers = (header->flags & 0x04U) != 0U;
            if (!end_headers)
            {
                continuation_stream = header->stream_id;
                header_block_end_stream = end_stream;
                header_block_buf.assign(fragment->begin(), fragment->end());
            }
            else if (const auto ok = dispatch_header_block(header->stream_id, *fragment, end_stream); !ok)
            {
                co_return std::unexpected(ok.error());
            }
        }
        else if (header->type == v2::frame_type::continuation)
        {
            co_return std::unexpected(make_error_code(std::errc::protocol_error));
        }
        else if (header->type == v2::frame_type::data)
        {
            if (const auto fc = account_conn_recv(header->length); !fc)
                co_return std::unexpected(fc.error());
            if (auto* st = find_stream(streams, index_map, header->stream_id); st != nullptr)
            {
                const auto unpadded = h2_strip_data_padding(header->flags, payload);
                if (!unpadded)
                    co_return std::unexpected(unpadded.error());
                const bool end_stream = (header->flags & 0x01U) != 0U;
                const bool was_term = st->is_terminal();
                const auto done = st->response_state.on_body_chunk(
                    std::string_view{reinterpret_cast<const char*>(unpadded->data()), unpadded->size()},
                    end_stream, cookies);
                if (!done)
                    co_return std::unexpected(done.error());
                if (const auto sfc = account_stream_recv(*st, header->length, end_stream); !sfc)
                    co_return std::unexpected(sfc.error());
                if (!was_term && *done)
                    ++newly_finished;
            }
        }
        else if (header->type == v2::frame_type::rst_stream)
        {
            if (auto* st = find_stream(streams, index_map, header->stream_id);
                st != nullptr && !st->is_terminal())
            {
                st->upload_done = true;
                st->response_state.mark_reset(make_error_code(std::errc::connection_aborted));
                ++newly_finished;
            }
        }
        else if (header->type == v2::frame_type::goaway)
        {
            // RFC 9113 §6.8: GOAWAY stops new streams and aborts only streams
            // strictly greater than last_stream_id; already-accepted streams
            // (stream_id <= last_stream_id) MUST continue to complete.
            if (payload.size() < 8U)
                co_return std::unexpected(make_error_code(std::errc::protocol_error));
            const std::uint32_t last_stream_id =
                (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(payload[0]) & 0x7fU) << 24U) |
                (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(payload[1])) << 16U) |
                (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(payload[2])) << 8U) |
                static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(payload[3]));
            conn.h2_goaway_received = true;
            conn.h2_goaway_last_stream_id =
                std::min(conn.h2_goaway_last_stream_id, last_stream_id);
            for (auto& st : streams)
            {
                if (st.stream_id != 0U && !st.is_terminal() &&
                    st.stream_id > conn.h2_goaway_last_stream_id)
                {
                    st.upload_done = true;
                    st.response_state.mark_reset(make_error_code(std::errc::connection_aborted));
                    ++newly_finished;
                }
            }
        }

        input.erase(input.begin(), input.begin() + static_cast<std::ptrdiff_t>(required));

        // Coalesce control frames + newly unblocked upload DATA frames in one write.
        queue_pending_uploads(streams);
        if (const auto wr = co_await flush_outbound(token); !wr)
            co_return std::unexpected(wr.error());
        co_return newly_finished;
    }
};

// =============================================================================
// Public HTTP/2 Client Entrypoints (thin wrappers over h2_driver)
// =============================================================================

auto client::send_http2(const request& req)
    -> task<std::expected<response, std::error_code>>
{
    cancel_token token;
    co_return co_await send_http2(req, token);
}

auto client::send_http2(const request& req, cancel_token& token)
    -> task<std::expected<response, std::error_code>>
{
    if (!state_ || !state_->conn)
        co_return std::unexpected(make_error_code(std::errc::not_connected));

    h2_driver driver{*this};
    driver.ensure_preface_or_piggyback();

    h2_stream_ctx stream{};
    const bool streaming = req.has_streaming_body();
    if (const auto opened = driver.open_stream(req, stream, streaming); !opened)
        co_return std::unexpected(opened.error());

    auto single_span = std::span{&stream, 1U};
    if (!streaming)
        driver.queue_pending_uploads(single_span);
    if (const auto wr = co_await driver.flush_outbound(&token); !wr)
        co_return std::unexpected(wr.error());

    if (const auto& source = req.body_source())
    {
        // Use the existing frame driver: uploads and replies share HPACK,
        // flow-control windows and one outstanding read on every backend.
        request_body_source::response_pull pull;
        if (source->duplex)
        {
            pull = [&]() -> task<request_body_source::pull_result>
            {
                for (;;)
                {
                    if (stream.response_state.phase() == detail::client_response_phase::reset)
                        co_return std::unexpected(stream.response_state.error());
                    auto data = stream.response_state.take_pending_data();
                    if (!data.empty())
                        co_return std::optional<std::string>{std::move(data)};
                    if (stream.is_terminal())
                        co_return std::optional<std::string>{};
                    auto step = co_await driver.step_frame(single_span, nullptr, &token);
                    if (!step)
                        co_return std::unexpected(step.error());
                }
            };
        }
        const auto expected_length = source->content_length();
        std::uint64_t sent_length = 0;
        for (;;)
        {
            if (token.is_cancelled())
            {
                close();
                co_return std::unexpected(make_error_code(errc::operation_aborted));
            }
            if (stream.response_state.phase() == detail::client_response_phase::reset)
                co_return std::unexpected(stream.response_state.error());
            auto produce = pull ? source->duplex(token, pull) : source->next(token);
            auto next = co_await std::move(produce);
            if (pull && stream.is_terminal())
                break;
            if (!next)
            {
                if (token.is_cancelled())
                {
                    close();
                    co_return std::unexpected(make_error_code(errc::operation_aborted));
                }
                break;
            }
            const auto chunk = next->view();
            if (chunk.empty())
                continue;
            if (expected_length &&
                (sent_length > *expected_length || chunk.size() > *expected_length - sent_length))
            {
                close();
                co_return std::unexpected(make_error_code(http_errc::body_too_large));
            }
            for (std::size_t offset = 0; offset < chunk.size();)
            {
                while (state_->h2_conn_send_window <= 0 || stream.send_window <= 0)
                {
                    if (stream.response_state.phase() == detail::client_response_phase::reset)
                        co_return std::unexpected(stream.response_state.error());
                    if (const auto stepped = co_await driver.step_frame(single_span, nullptr, &token); !stepped)
                        co_return std::unexpected(stepped.error());
                }
                const std::size_t max_frame = std::clamp<std::size_t>(
                    state_->h2_peer_max_frame_size, 16'384U, 16'777'215U);
                const auto window_cap = static_cast<std::size_t>(
                    std::min<std::int64_t>(state_->h2_conn_send_window, stream.send_window));
                const auto count = std::min({max_frame, chunk.size() - offset, window_cap});
                h2_append_frame(driver.outbound,
                    {.type = v2::frame_type::data, .stream_id = stream.stream_id},
                    chunk.subspan(offset, count));
                if (const auto wr = co_await driver.flush_outbound(&token); !wr)
                    co_return std::unexpected(wr.error());
                state_->h2_conn_send_window -= static_cast<std::int64_t>(count);
                stream.send_window -= static_cast<std::int64_t>(count);
                offset += count;
            }
            sent_length += chunk.size();
        }
        if (expected_length && sent_length != *expected_length)
        {
            close();
            co_return std::unexpected(make_error_code(http_errc::incomplete_message));
        }
        if (stream.response_state.phase() != detail::client_response_phase::reset)
        {
            h2_append_frame(driver.outbound,
                {.type = v2::frame_type::data, .flags = 0x1, .stream_id = stream.stream_id},
                {});
            if (const auto wr = co_await driver.flush_outbound(&token); !wr)
                co_return std::unexpected(wr.error());
        }
    }

    while (!stream.is_terminal())
    {
        if (const auto stepped = co_await driver.step_frame(single_span, nullptr, &token); !stepped)
            co_return std::unexpected(stepped.error());
    }
    const bool drained = state_ && state_->h2_goaway_received;
    if (stream.response_state.phase() == detail::client_response_phase::reset)
    {
        const auto err = stream.response_state.error();
        if (drained)
            close();
        co_return std::unexpected(err);
    }
    auto final_resp = stream.response_state.take_response();
    if (drained)
        close();
    co_return final_resp;
}

auto client::send_http2_batch(std::span<const request> requests)
    -> task<std::vector<std::expected<response, std::error_code>>>
{
    std::vector<std::expected<response, std::error_code>> results;
    results.reserve(requests.size());
    for (std::size_t i = 0; i < requests.size(); ++i)
        results.emplace_back(std::unexpected(make_error_code(std::errc::operation_canceled)));
    if (requests.empty() || !state_ || !state_->conn)
        co_return results;

    h2_driver driver{*this};
    driver.ensure_preface_or_piggyback();

    std::vector<h2_stream_ctx> streams(requests.size());
    std::vector<bool> committed(requests.size(), false);
    std::unordered_map<std::uint32_t, std::size_t> stream_indexes;
    stream_indexes.reserve(requests.size());

    std::size_t next_to_open = 0U;
    std::size_t active_streams = 0U;
    std::size_t remaining_total = requests.size();

    auto commit_terminal_streams = [&]()
    {
        for (std::size_t i = 0; i < next_to_open; ++i)
        {
            if (committed[i] || !streams[i].is_terminal())
                continue;
            committed[i] = true;
            if (streams[i].response_state.phase() == detail::client_response_phase::completed)
                results[i] = streams[i].response_state.take_response();
            else
                results[i] = std::unexpected(streams[i].response_state.error()
                    ? streams[i].response_state.error()
                    : make_error_code(std::errc::connection_aborted));
            if (active_streams > 0U)
                --active_streams;
            if (remaining_total > 0U)
                --remaining_total;
        }
    };

    auto abort_unopened_streams = [&](std::error_code ec)
    {
        while (next_to_open < requests.size())
        {
            const std::size_t idx = next_to_open++;
            committed[idx] = true;
            results[idx] = std::unexpected(ec);
            if (remaining_total > 0U)
                --remaining_total;
        }
    };

    auto open_available_streams = [&]() -> bool
    {
        bool opened_any = false;
        while (next_to_open < requests.size())
        {
            if (state_->h2_goaway_received)
            {
                abort_unopened_streams(make_error_code(std::errc::connection_aborted));
                break;
            }
            const std::uint32_t limit = state_->h2_peer_max_concurrent_streams;
            if (limit == 0U)
            {
                if (active_streams == 0U)
                    abort_unopened_streams(make_error_code(std::errc::resource_unavailable_try_again));
                break;
            }
            if (active_streams >= limit)
                break;
            const std::size_t idx = next_to_open;
            const auto opened = driver.open_stream(requests[idx], streams[idx], false);
            if (!opened)
            {
                abort_unopened_streams(opened.error());
                break;
            }
            stream_indexes.emplace(streams[idx].stream_id, idx);
            ++next_to_open;
            ++active_streams;
            opened_any = true;
        }
        return opened_any;
    };

    open_available_streams();
    if (next_to_open > 0U)
    {
        driver.queue_pending_uploads(std::span{streams.data(), next_to_open});
        if (const auto wr = co_await driver.flush_outbound(nullptr); !wr)
        {
            for (std::size_t i = 0; i < requests.size(); ++i)
                if (!committed[i])
                    results[i] = std::unexpected(wr.error());
            co_return results;
        }
    }

    while (remaining_total != 0U)
    {
        if (active_streams == 0U)
        {
            if (!open_available_streams())
            {
                abort_unopened_streams(make_error_code(std::errc::resource_unavailable_try_again));
                break;
            }
            driver.queue_pending_uploads(std::span{streams.data(), next_to_open});
            if (const auto wr = co_await driver.flush_outbound(nullptr); !wr)
            {
                commit_terminal_streams();
                for (std::size_t i = 0; i < requests.size(); ++i)
                    if (!committed[i])
                        results[i] = std::unexpected(wr.error());
                co_return results;
            }
        }

        const auto stepped = co_await driver.step_frame(
            std::span{streams.data(), next_to_open}, &stream_indexes, nullptr);
        if (!stepped)
        {
            commit_terminal_streams();
            for (std::size_t i = 0; i < requests.size(); ++i)
                if (!committed[i])
                    results[i] = std::unexpected(stepped.error());
            if (state_ && state_->h2_goaway_received)
                close();
            co_return results;
        }

        commit_terminal_streams();

        if (open_available_streams())
        {
            driver.queue_pending_uploads(std::span{streams.data(), next_to_open});
            if (const auto wr = co_await driver.flush_outbound(nullptr); !wr)
            {
                commit_terminal_streams();
                for (std::size_t i = 0; i < requests.size(); ++i)
                    if (!committed[i])
                        results[i] = std::unexpected(wr.error());
                co_return results;
            }
        }
    }

    if (state_ && state_->h2_goaway_received)
        close();
    co_return results;
}

} // namespace cnetmod::http
