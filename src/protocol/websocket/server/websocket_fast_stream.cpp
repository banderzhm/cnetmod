module;

#include <cnetmod/config.hpp>
#if defined(CNETMOD_PLATFORM_LINUX)
    #include <cerrno>
    #include <cstring>
    #include <sys/socket.h>
#endif

module cnetmod.protocol.websocket;

import std;
import :server;
import :connection;
import :frame;
import :types;
import cnetmod.core.buffer;
import cnetmod.core.socket;
import cnetmod.io.io_context;
import cnetmod.protocol.http;

namespace cnetmod::ws::detail {

namespace {

auto valid_fast_utf8(std::span<const std::byte> text) noexcept -> bool
{
    for (std::size_t i = 0; i < text.size();)
    {
        const auto first = std::to_integer<unsigned char>(text[i++]);
        if (first < 0x80U)
            continue;
        unsigned count;
        std::uint32_t value;
        if (first >= 0xc2U && first <= 0xdfU)
            count = 1U, value = first & 0x1fU;
        else if (first >= 0xe0U && first <= 0xefU)
            count = 2U, value = first & 0x0fU;
        else if (first >= 0xf0U && first <= 0xf4U)
            count = 3U, value = first & 0x07U;
        else
            return false;
        if (text.size() - i < count)
            return false;
        for (unsigned j = 0; j < count; ++j)
        {
            const auto next = std::to_integer<unsigned char>(text[i++]);
            if ((next & 0xc0U) != 0x80U)
                return false;
            value = (value << 6U) | (next & 0x3fU);
        }
        if ((count == 2U && value < 0x800U) || (count == 3U && value < 0x10000U) ||
            (value >= 0xd800U && value <= 0xdfffU) || value > 0x10ffffU)
            return false;
    }
    return true;
}

auto valid_fast_close_payload(std::span<const std::byte> payload) noexcept -> bool
{
    if (payload.empty())
        return true;
    if (payload.size() == 1U)
        return false;
    const auto code = (std::to_integer<unsigned>(payload[0]) << 8U) |
        std::to_integer<unsigned>(payload[1]);
    return ((code >= 1000U && code <= 1014U && code != 1004U &&
                code != 1005U && code != 1006U) ||
               (code >= 3000U && code <= 4999U)) &&
        valid_fast_utf8(payload.subspan(2U));
}

} // namespace

struct fast_ws_stream
{
    static constexpr std::size_t kDefaultMaxMessageSize = 16U * 1024U * 1024U;

    message_handler_fn handler;
    std::vector<std::byte> recv_tail;
    std::string handoff_initial;
    std::string handoff_pending_send;

    explicit fast_ws_stream(message_handler_fn h) noexcept
        : handler(std::move(h)) {}

#if defined(_MSC_VER)
    #define CNETMOD_WS_NOINLINE __declspec(noinline)
    #define CNETMOD_WS_HOT
#elif defined(__GNUC__) || defined(__clang__)
    #define CNETMOD_WS_NOINLINE __attribute__((noinline))
    #define CNETMOD_WS_HOT __attribute__((hot))
#else
    #define CNETMOD_WS_NOINLINE
    #define CNETMOD_WS_HOT
#endif

    CNETMOD_WS_NOINLINE static auto invoke_handler_safe(
        message_handler_fn& fn, opcode op, std::span<const std::byte> payload,
        message_writer& writer) noexcept -> bool
    {
        try
        {
            const auto r = fn(op, payload, writer);
            return r.has_value() && !writer.error_;
        }
        catch (...)
        {
            return false;
        }
    }

    static auto send_nonblocking(int fd, const void* ptr, std::size_t len,
        std::size_t& sent_out) noexcept -> bool
    {
#if defined(CNETMOD_PLATFORM_LINUX)
        for (;;)
        {
            const ssize_t n = ::send(fd, ptr, len, MSG_DONTWAIT | MSG_NOSIGNAL);
            if (n >= 0)
            {
                sent_out = static_cast<std::size_t>(n);
                return true;
            }
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
            {
                sent_out = 0U;
                return true;
            }
            return false;
        }
#else
        (void)fd;
        (void)ptr;
        (void)len;
        sent_out = 0U;
        return false;
#endif
    }

    CNETMOD_WS_HOT static auto on_data(void* raw_state, int fd,
        std::span<std::byte> chunk) noexcept -> http::upgraded_stream_ops::action
    {
        using action = http::upgraded_stream_ops::action;

        auto* self = static_cast<fast_ws_stream*>(raw_state);

        std::span<std::byte> input = chunk;
        bool using_tail = false;
        if (!self->recv_tail.empty())
        {
            const auto old_sz = self->recv_tail.size();
            self->recv_tail.resize(old_sz + chunk.size());
            std::memcpy(self->recv_tail.data() + old_sz, chunk.data(), chunk.size());
            input = self->recv_tail;
            using_tail = true;
        }

        thread_local std::vector<std::byte> tl_send_buf;
        thread_local message_writer tl_writer(
            tl_send_buf, false, kDefaultMaxMessageSize + 65536U, true);
        tl_send_buf.clear();
        tl_writer.clear_borrowed();
        tl_writer.reset_error();

        std::size_t consumed = 0U;
        bool need_handoff = false;
        bool received_close = false;
        bool protocol_error = false;
        std::uint16_t error_close_code = close_code::protocol_error;

        while (consumed < input.size())
        {
            auto remaining = input.subspan(consumed);
            if (remaining.size() < 2U)
                break;

            const auto b0 = static_cast<std::uint8_t>(remaining[0]);
            const auto b1 = static_cast<std::uint8_t>(remaining[1]);
            const auto len7 = static_cast<std::size_t>(b1 & 0x7FU);

            // Fast path: unfragmented small masked text/binary frame (<= 125 B).
            if (static_cast<unsigned>(b0 - 0x81U) <= 1U &&
                (b1 & 0x80U) != 0U && len7 <= 125U)
            {
                const std::size_t frame_size = 6U + len7;
                if (remaining.size() < frame_size)
                    break;

                auto payload = remaining.subspan(6U, len7);
                const auto op = static_cast<opcode>(b0 & 0x0FU);
                std::uint32_t key{};
                std::memcpy(&key, remaining.data() + 2U, 4U);
                bool validated_ascii = false;
                if (op == opcode::text)
                    validated_ascii = apply_mask_impl<true>(payload, key);
                else
                    (void)apply_mask_impl<false>(payload, key);

                if (op == opcode::text && !validated_ascii &&
                    !valid_fast_utf8(payload))
                {
                    protocol_error = true;
                    error_close_code = close_code::invalid_payload;
                    break;
                }

                // Borrow in-place ONLY when this is the sole frame in the burst
                // (echo-ws / echo-ws-limited). On pipelined bursts, write
                // directly into tl_send_buf to avoid the borrow->materialize bounce.
                const bool single_in_burst =
                    (consumed == 0U && frame_size == input.size() && tl_send_buf.empty());
                tl_writer.set_borrow_input(single_in_burst);
                tl_writer.trust_input(op, payload, remaining.first(frame_size),
                    single_in_burst);
                const bool ok = invoke_handler_safe(self->handler, op, payload, tl_writer);
                tl_writer.clear_trusted_input();
                if (!ok)
                {
                    protocol_error = true;
                    error_close_code = close_code::internal_error;
                    break;
                }
                consumed += frame_size;
                continue;
            }

            // General frame header parse (medium/large frames, close, ping, pong).
            auto parsed = parse_frame_header(std::span<const std::byte>{remaining});
            if (!parsed)
            {
                if (parsed.error() == make_error_code(ws_errc::need_more_data))
                    break;
                protocol_error = true;
                break;
            }
            const auto [header, header_size] = *parsed;
            const auto op = header.op;
            const bool control = is_control(op);
            constexpr std::uint16_t valid_op_mask = 0x0707U; // 0,1,2,8,9,10
            if (header.rsv1 || header.rsv2 || header.rsv3 ||
                ((valid_op_mask >> static_cast<unsigned>(op)) & 1U) == 0U ||
                !header.masked)
            {
                protocol_error = true;
                break;
            }
            // Fragmented frames or huge >64 KiB payloads hand off cleanly to coroutine.
            if (!control && (!header.fin || op == opcode::continuation ||
                header.payload_length > 65536U))
            {
                need_handoff = true;
                break;
            }
            const auto frame_size = header_size +
                static_cast<std::size_t>(header.payload_length);
            if (remaining.size() < frame_size)
                break;

            auto payload = remaining.subspan(header_size,
                static_cast<std::size_t>(header.payload_length));
            if (control)
            {
                apply_mask(payload, header.masking_key);
                if (op == opcode::close)
                {
                    if (!valid_fast_close_payload(payload))
                    {
                        protocol_error = true;
                        if (payload.size() > 2U && !valid_fast_utf8(payload.subspan(2U)))
                            error_close_code = close_code::invalid_payload;
                        break;
                    }
                    tl_writer.materialize_borrowed();
                    append_frame_into(tl_send_buf, opcode::close, payload, false);
                    received_close = true;
                    consumed += frame_size;
                    break;
                }
                if (op == opcode::ping)
                {
                    tl_writer.materialize_borrowed();
                    append_frame_into(tl_send_buf, opcode::pong, payload, false);
                }
                consumed += frame_size;
                continue;
            }

            const bool validated_ascii = (op == opcode::text) &&
                apply_mask_impl<true>(payload, header.masking_key);
            if (op != opcode::text)
                apply_mask(payload, header.masking_key);
            if (op == opcode::text && !validated_ascii &&
                !valid_fast_utf8(payload))
            {
                protocol_error = true;
                error_close_code = close_code::invalid_payload;
                break;
            }

            const bool single_in_burst =
                (consumed == 0U && frame_size == input.size() && tl_send_buf.empty());
            tl_writer.set_borrow_input(single_in_burst);
            tl_writer.trust_input(op, payload, remaining.first(frame_size),
                single_in_burst);
            const bool ok = invoke_handler_safe(self->handler, op, payload, tl_writer);
            tl_writer.clear_trusted_input();
            if (!ok)
            {
                protocol_error = true;
                error_close_code = close_code::internal_error;
                break;
            }
            consumed += frame_size;
        }

        if (protocol_error)
        {
            tl_writer.materialize_borrowed();
            const std::array code{
                static_cast<std::byte>(error_close_code >> 8U),
                static_cast<std::byte>(error_close_code)};
            append_frame_into(tl_send_buf, opcode::close, code, false);
        }

        // Flush queued response bytes with a single non-blocking ::send.
        const void* out_ptr = nullptr;
        std::size_t out_len = 0U;
        if (const auto single = tl_writer.single_borrowed(); single.has_value())
        {
            out_ptr = single->data;
            out_len = single->size;
        }
        else
        {
            if (tl_writer.borrowed_count() != 0U)
                tl_writer.materialize_borrowed();
            if (!tl_send_buf.empty())
            {
                out_ptr = tl_send_buf.data();
                out_len = tl_send_buf.size();
            }
        }

        std::size_t sent_now = 0U;
        if (out_len > 0U)
        {
            if (!send_nonblocking(fd, out_ptr, out_len, sent_now))
            {
                tl_writer.clear_borrowed();
                tl_send_buf.clear();
                return action::close;
            }
        }

        if (protocol_error || received_close)
        {
            tl_writer.clear_borrowed();
            tl_send_buf.clear();
            return action::close;
        }

        const bool partial_send = (sent_now < out_len);
        if (partial_send || need_handoff)
        {
            if (partial_send)
            {
                self->handoff_pending_send.assign(
                    static_cast<const char*>(out_ptr) + sent_now,
                    out_len - sent_now);
            }
            if (consumed < input.size())
            {
                self->handoff_initial.assign(
                    reinterpret_cast<const char*>(input.data() + consumed),
                    input.size() - consumed);
            }
            self->recv_tail.clear();
            tl_writer.clear_borrowed();
            tl_send_buf.clear();
            return action::handoff;
        }

        // Persist any incomplete trailing frame bytes for the next CQE.
        if (consumed < input.size())
        {
            const auto rem = input.size() - consumed;
            if (using_tail)
            {
                std::memmove(self->recv_tail.data(),
                    self->recv_tail.data() + consumed, rem);
                self->recv_tail.resize(rem);
            }
            else
            {
                self->recv_tail.assign(
                    input.data() + consumed, input.data() + input.size());
            }
        }
        else if (using_tail)
        {
            self->recv_tail.clear();
        }

        tl_writer.clear_borrowed();
        tl_send_buf.clear();
        return action::keep_open;
    }

    static void take_handoff(void* raw_state, std::string& initial,
        std::string& pending_send)
    {
        auto* self = static_cast<fast_ws_stream*>(raw_state);
        initial = std::move(self->handoff_initial);
        pending_send = std::move(self->handoff_pending_send);
    }

    static auto take_fallback(void* raw_state)
        -> http::connection_upgrade_handler_with_headers
    {
        auto* self = static_cast<fast_ws_stream*>(raw_state);
        return [handler = std::move(self->handler)](
                   io_context& io, socket transport, std::string received,
                   http::request_header_snapshot) mutable -> task<void>
        {
            connection conn(io);
            conn.attach(std::move(transport), true,
                std::as_bytes(std::span{received}));
            (void)co_await conn.async_process_messages(std::move(handler));
            if (conn.is_open())
                (void)co_await conn.async_close();
        };
    }

    static void destroy(void* raw_state) noexcept
    {
        delete static_cast<fast_ws_stream*>(raw_state);
    }
};

auto make_fast_ws_stream(message_handler_fn handler)
    -> http::upgraded_stream_ops
{
    static constexpr http::upgraded_stream_vtable kVtable{
        .on_data = &fast_ws_stream::on_data,
        .take_handoff = &fast_ws_stream::take_handoff,
        .take_fallback = &fast_ws_stream::take_fallback,
        .destroy = &fast_ws_stream::destroy,
    };
    return http::upgraded_stream_ops{
        .state = new fast_ws_stream(std::move(handler)),
        .vtable = &kVtable,
    };
}

} // namespace cnetmod::ws::detail
