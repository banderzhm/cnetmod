module;
#include <cnetmod/config.hpp>
#if defined(CNETMOD_HAS_IO_URING) && defined(CNETMOD_HAS_IO_URING_BUFFER_RING)
    #include <liburing.h>
    #include <sys/socket.h>
#endif
module cnetmod.protocol.websocket;

import std;
import cnetmod.core.buffer;
import cnetmod.core.dns;
import cnetmod.coro.cancel;
import cnetmod.coro.generator;
import cnetmod.coro.task;
import cnetmod.executor.async_op;
import cnetmod.io.io_context;
#if defined(CNETMOD_HAS_IO_URING) && defined(CNETMOD_HAS_IO_URING_BUFFER_RING)
import cnetmod.io.platform.io_uring;
import cnetmod.io.platform.io_uring_recv_service;
import cnetmod.io.platform.io_uring_multishot_recv;
#endif
#ifdef CNETMOD_HAS_SSL
import cnetmod.core.ssl;
#endif
import :connection;

namespace cnetmod::ws {
namespace {
#if defined(CNETMOD_HAS_IO_URING) && defined(CNETMOD_HAS_IO_URING_BUFFER_RING)
    struct ws_uring_send_awaitable
    {
        io_uring_context& uring;
        int fd;
        const void* data;
        std::size_t size;
        uring_overlapped ov{};
        std::error_code immediate_err{};
        std::size_t immediate_sent{};
        bool ready{false};

        auto await_ready() noexcept -> bool
        {
            for (;;)
            {
                const ssize_t n = ::send(fd, data, size, MSG_DONTWAIT | MSG_NOSIGNAL);
                if (n >= 0)
                {
                    immediate_sent = static_cast<std::size_t>(n);
                    ready = true;
                    return true;
                }
                const int err = errno;
                if (err == EINTR)
                    continue;
                if (err == EAGAIN || err == EWOULDBLOCK)
                    break;
                immediate_err = std::error_code(err, std::generic_category());
                ready = true;
                return true;
            }
            auto* sqe = uring.prepare_sqe();
            if (!sqe)
            {
                immediate_err = std::make_error_code(std::errc::no_buffer_space);
                ready = true;
                return true;
            }
            ::io_uring_prep_send(sqe, fd, data, size, MSG_NOSIGNAL);
            ::io_uring_sqe_set_data(sqe, &ov);
            if (auto r = uring.flush(); !r)
            {
                immediate_err = r.error();
                ready = true;
                return true;
            }
            return false;
        }
        void await_suspend(std::coroutine_handle<> h) noexcept
        {
            ov.coroutine = h;
        }
        auto await_resume() const noexcept
            -> std::expected<std::size_t, std::error_code>
        {
            if (ready)
            {
                if (immediate_err)
                    return std::unexpected(immediate_err);
                return immediate_sent;
            }
            if (ov.result < 0)
                return std::unexpected(std::error_code(
                    -ov.result, std::generic_category()));
            return static_cast<std::size_t>(ov.result);
        }
    };
#endif

    auto valid_message_utf8(std::span<const std::byte> text) noexcept -> bool
    {
        for (std::size_t i = 0; i < text.size();)
        {
            const auto first = std::to_integer<unsigned char>(text[i++]);
            if (first < 0x80)
                continue;
            unsigned count;
            std::uint32_t value;
            if (first >= 0xc2 && first <= 0xdf)
                count = 1, value = first & 0x1f;
            else if (first >= 0xe0 && first <= 0xef)
                count = 2, value = first & 0x0f;
            else if (first >= 0xf0 && first <= 0xf4)
                count = 3, value = first & 0x07;
            else
                return false;
            if (text.size() - i < count)
                return false;
            for (unsigned j = 0; j < count; ++j)
            {
                const auto next = std::to_integer<unsigned char>(text[i++]);
                if ((next & 0xc0) != 0x80)
                    return false;
                value = (value << 6) | (next & 0x3f);
            }
            if ((count == 2 && value < 0x800) || (count == 3 && value < 0x10000) ||
                (value >= 0xd800 && value <= 0xdfff) || value > 0x10ffff)
                return false;
        }
        return true;
    }

    auto valid_close_payload(std::span<const std::byte> payload) noexcept -> bool
    {
        if (payload.empty())
            return true;
        if (payload.size() == 1)
            return false;
        const auto code = (std::to_integer<unsigned>(payload[0]) << 8) |
            std::to_integer<unsigned>(payload[1]);
        return ((code >= 1000 && code <= 1014 && code != 1004 &&
                    code != 1005 && code != 1006) ||
                   (code >= 3000 && code <= 4999)) &&
            valid_message_utf8(payload.subspan(2));
    }
} // namespace

message_writer::message_writer(std::vector<std::byte>& output, bool mask,
    std::size_t limit, bool borrow_input)
    : output_(output), mask_(mask), borrow_input_(borrow_input), limit_(limit)
{
}

void message_writer::trust_input(opcode op,
    std::span<const std::byte> payload, std::span<std::byte> frame,
    bool borrowable) noexcept
{
    trusted_op_ = op;
    trusted_data_ = payload.data();
    trusted_size_ = payload.size();
    trusted_frame_ = frame;
    trusted_borrowable_ = borrowable;
}

void message_writer::clear_trusted_input() noexcept
{
    trusted_op_ = opcode::continuation;
    trusted_data_ = nullptr;
    trusted_size_ = 0;
    trusted_frame_ = {};
    trusted_borrowable_ = false;
}

void message_writer::materialize_borrowed()
{
    auto append = [this](const borrowed_frame& frame)
    {
        output_.insert(output_.end(), frame.encoded.begin(), frame.encoded.end());
    };
    if (first_borrowed_)
        append(*first_borrowed_);
    for (const auto& frame : additional_borrowed_)
        append(frame);
    clear_borrowed();
}

auto message_writer::single_borrowed() const noexcept -> std::optional<const_buffer>
{
    if (first_borrowed_ && additional_borrowed_.empty())
        return const_buffer{first_borrowed_->encoded};
    return std::nullopt;
}

auto message_writer::gather_borrowed() -> std::span<const const_buffer>
{
    gather_buffers_.clear();
    gather_buffers_.reserve(borrowed_count());
    auto append = [this](const borrowed_frame& frame)
    {
        gather_buffers_.emplace_back(frame.encoded);
    };
    if (first_borrowed_)
        append(*first_borrowed_);
    for (const auto& frame : additional_borrowed_)
        append(frame);
    return gather_buffers_;
}

void message_writer::clear_borrowed() noexcept
{
    first_borrowed_.reset();
    additional_borrowed_.clear();
    borrowed_size_ = 0;
}

auto message_writer::borrowed_count() const noexcept -> std::size_t
{
    return (first_borrowed_ ? 1U : 0U) + additional_borrowed_.size();
}

auto message_writer::queued_size() const noexcept -> std::size_t
{
    return output_.size() + borrowed_size_;
}

auto message_writer::send(opcode op, std::span<const std::byte> payload)
    -> std::expected<void, std::error_code>
{
    if (!error_ && (op != opcode::text && op != opcode::binary))
        error_ = make_error_code(ws_errc::reserved_opcode);
    if (!error_ && (payload.size() > limit_ - 14 || queued_size() > limit_ - 14 - payload.size()))
        error_ = std::make_error_code(std::errc::message_size);
    const bool validated_input = op == trusted_op_ &&
        payload.data() == trusted_data_ && payload.size() == trusted_size_;
    if (!error_ && op == opcode::text && !validated_input &&
        !valid_message_utf8(payload))
        error_ = make_error_code(ws_errc::invalid_utf8);
    if (error_)
        return std::unexpected(error_);
    if (borrow_input_ && validated_input && trusted_borrowable_ && !mask_ &&
        output_.empty() && (!first_borrowed_ || payload.size() > 125))
    {
        std::size_t header_size;
        if (payload.size() <= 125)
            header_size = 2;
        else if (payload.size() <= 0xffff)
            header_size = 4;
        else
            header_size = 10;
        if (trusted_frame_.size() < payload.size() + header_size)
        {
            append_frame_into(output_, op, payload, mask_);
            return {};
        }
        auto header = trusted_frame_.subspan(
            trusted_frame_.size() - payload.size() - header_size, header_size);
        header[0] = static_cast<std::byte>(
            static_cast<std::uint8_t>(op) | 0x80U);
        if (payload.size() <= 125)
        {
            header[1] = static_cast<std::byte>(payload.size());
        }
        else if (payload.size() <= 0xffff)
        {
            header[1] = static_cast<std::byte>(126);
            header[2] = static_cast<std::byte>(payload.size() >> 8);
            header[3] = static_cast<std::byte>(payload.size());
        }
        else
        {
            header[1] = static_cast<std::byte>(127);
            const auto size = static_cast<std::uint64_t>(payload.size());
            for (int index = 0; index < 8; ++index)
                header[2 + index] =
                    static_cast<std::byte>(size >> ((7 - index) * 8));
        }
        borrowed_frame frame{trusted_frame_.last(payload.size() + header_size)};
        borrowed_size_ += frame.encoded.size();
        if (!first_borrowed_)
            first_borrowed_.emplace(frame);
        else
            additional_borrowed_.push_back(frame);
        return {};
    }
    if (first_borrowed_)
    {
        if (output_.capacity() < 8192U)
            output_.reserve(8192U);
        materialize_borrowed();
    }
    if (!mask_ && payload.size() <= 125U)
    {
        const auto needed = output_.size() + 2U + payload.size();
        if (output_.capacity() < needed)
            output_.reserve(std::max<std::size_t>(needed, output_.capacity() * 2U));
        output_.push_back(static_cast<std::byte>(
            static_cast<std::uint8_t>(op) | 0x80U));
        output_.push_back(static_cast<std::byte>(payload.size()));
        if (!payload.empty())
            output_.insert(output_.end(), payload.begin(), payload.end());
        return {};
    }
    append_frame_into(output_, op, payload, mask_);
    return {};
}

auto connection::async_process_messages(message_handler_fn handler,
    std::size_t max_message_size) -> task<std::expected<void, std::error_code>>
{
    if (!connected_)
        co_return std::unexpected(make_error_code(ws_errc::not_connected));
    if (!handler || max_message_size == 0 ||
        max_message_size > std::numeric_limits<std::size_t>::max() - 65536)
        co_return std::unexpected(std::make_error_code(std::errc::invalid_argument));

#if defined(CNETMOD_HAS_IO_URING) && defined(CNETMOD_HAS_IO_URING_BUFFER_RING) && \
    defined(IORING_RECV_MULTISHOT) && defined(IORING_CQE_F_BUFFER) &&             \
    defined(IORING_CQE_F_MORE)
    std::shared_ptr<io_uring_recv_service> receive_service;
    std::unique_ptr<io_uring_multishot_recv> receiver;
    const bool multishot_eligible = !cancel_token_
    #ifdef CNETMOD_HAS_SSL
        && !secure_
    #endif
        && ctx_.running_in_this_thread() &&
        dynamic_cast<io_uring_context*>(&ctx_) != nullptr;
    auto start_receiver = [&]()
    {
        if (!multishot_eligible || receiver)
            return;
        auto* uring = static_cast<io_uring_context*>(&ctx_);
        try
        {
            receive_service = shared_io_uring_recv_service(*uring);
            receiver = receive_service->make_receiver(sock_);
        }
        catch (...)
        {
            receiver.reset();
            receive_service.reset();
        }
    };
    std::expected<void, std::error_code> result;
    std::exception_ptr exception;
#endif
    auto invoke_handler = [&](opcode op, std::span<const std::byte> payload,
                              message_writer& w)
        -> std::expected<void, std::error_code>
    {
        try
        {
            return handler(op, payload, w);
        }
        catch (...)
        {
#if defined(CNETMOD_HAS_IO_URING) && defined(CNETMOD_HAS_IO_URING_BUFFER_RING) && \
    defined(IORING_RECV_MULTISHOT) && defined(IORING_CQE_F_BUFFER) &&             \
    defined(IORING_CQE_F_MORE)
            exception = std::current_exception();
            return std::unexpected(make_error_code(ws_errc::protocol_error));
#else
            throw;
#endif
        }
    };
        struct parse_result
        {
            std::size_t consumed{};
            std::size_t missing{};
            unsigned processed{};
            bool need_more{};
        };

        std::vector<std::byte> fragments;
        auto fragmented_op = opcode::continuation;
        bool borrow_input = is_server_ && !cancel_token_;
#ifdef CNETMOD_HAS_SSL
        borrow_input = borrow_input && !secure_;
#endif
        message_writer writer(send_buf_, !is_server_, max_message_size + 65536,
            borrow_input);
        send_buf_.clear();
        std::error_code failure;
        std::uint16_t failure_close = close_code::protocol_error;
        bool received_close = false;
        auto write_submission_mode = write_submission::low_latency;

        auto parse_available = [&](std::span<std::byte> input) -> parse_result
        {
            parse_result result;
            const std::uint8_t expected_mask_bit = is_server_ ? 0x80U : 0x00U;
            const std::size_t fast_header_size = is_server_ ? 6U : 2U;
            while (result.consumed < input.size() && result.processed < 512 &&
                writer.queued_size() < 65536)
            {
                auto remaining = input.subspan(result.consumed);

                // Inline fast path for unfragmented small text/binary frames
                // (<= 125 bytes, FIN=1, RSV=0, expected mask bit), avoiding the
                // cross-TU parse_frame_header() call and std::expected overhead.
                if (fragmented_op == opcode::continuation && remaining.size() >= 2U)
                {
                    const auto b0 = static_cast<std::uint8_t>(remaining[0]);
                    const auto b1 = static_cast<std::uint8_t>(remaining[1]);
                    const auto len = static_cast<std::size_t>(b1 & 0x7FU);
                    if (static_cast<unsigned>(b0 - 0x81U) <= 1U &&
                        (b1 & 0x80U) == expected_mask_bit &&
                        len <= 125U && len <= max_message_size)
                    {
                        const std::size_t frame_size = fast_header_size + len;
                        if (remaining.size() < frame_size)
                        {
                            result.need_more = true;
                            result.missing = frame_size - remaining.size();
                            break;
                        }
                        auto payload = remaining.subspan(fast_header_size, len);
                        const auto op = static_cast<opcode>(b0 & 0x0FU);
                        bool validated_ascii = false;
                        if (is_server_)
                        {
                            std::uint32_t key{};
                            std::memcpy(&key, remaining.data() + 2U, 4U);
                            if (op == opcode::text)
                                validated_ascii = detail::apply_mask_impl<true>(payload, key);
                            else
                                (void)detail::apply_mask_impl<false>(payload, key);
                        }
                        ++result.processed;
                        if (op == opcode::text && !validated_ascii &&
                            !valid_message_utf8(payload))
                        {
                            failure = make_error_code(ws_errc::invalid_utf8);
                            failure_close = close_code::invalid_payload;
                            break;
                        }
                        writer.trust_input(op, payload,
                            remaining.first(frame_size), true);
                        const auto handled = invoke_handler(op, payload, writer);
                        writer.clear_trusted_input();
                        if (!handled || writer.error_)
                        {
                            failure = writer.error_ ? writer.error_ : handled.error();
                            failure_close = close_code::internal_error;
                            break;
                        }
                        result.consumed += frame_size;
                        continue;
                    }
                }

                auto parsed = parse_frame_header(
                    std::span<const std::byte>{remaining});
                if (!parsed)
                {
                    if (parsed.error() != make_error_code(ws_errc::need_more_data))
                        failure = parsed.error();
                    else
                        result.need_more = true;
                    break;
                }
                const auto [header, header_size] = *parsed;
                const auto op = header.op;
                const bool control = is_control(op);
                constexpr std::uint16_t valid_op_mask = 0x0707U; // 0,1,2,8,9,10
                if (header.rsv1 || header.rsv2 || header.rsv3 ||
                    ((valid_op_mask >> static_cast<unsigned>(op)) & 1U) == 0U ||
                    header.masked != is_server_ ||
                    (!control && ((op == opcode::continuation) != (fragmented_op != opcode::continuation))))
                {
                    failure = make_error_code(ws_errc::protocol_error);
                    break;
                }
                if (!control &&
                    (header.payload_length > max_message_size ||
                        header.payload_length > max_message_size - fragments.size()))
                {
                    failure = std::make_error_code(std::errc::message_size);
                    failure_close = close_code::message_too_big;
                    break;
                }
                const auto frame_size = header_size +
                    static_cast<std::size_t>(header.payload_length);
                if (remaining.size() < frame_size)
                {
                    result.need_more = true;
                    result.missing = frame_size - remaining.size();
                    break;
                }
                auto payload = remaining.subspan(header_size,
                    static_cast<std::size_t>(header.payload_length));
                const bool unfragmented_text = header.fin &&
                    op == opcode::text && fragmented_op == opcode::continuation;
                const bool validated_ascii = header.masked &&
                    unfragmented_text &&
                    detail::apply_mask_impl<true>(payload, header.masking_key);
                if (header.masked && !unfragmented_text)
                    apply_mask(payload, header.masking_key);
                ++result.processed;
                if (control)
                {
                    if (op == opcode::close)
                    {
                        if (!valid_close_payload(payload))
                        {
                            failure = make_error_code(ws_errc::invalid_close_payload);
                            if (payload.size() > 2 &&
                                !valid_message_utf8(payload.subspan(2)))
                                failure_close = close_code::invalid_payload;
                            break;
                        }
                        writer.materialize_borrowed();
                        if (!close_sent_)
                            append_frame_into(send_buf_, opcode::close,
                                payload, !is_server_);
                        close_sent_ = close_received_ = received_close = true;
                    }
                    else if (op == opcode::ping)
                    {
                        writer.materialize_borrowed();
                        append_frame_into(send_buf_, opcode::pong,
                            payload, !is_server_);
                    }
                }
                else
                {
                    auto message_op = op;
                    std::span<const std::byte> message = payload;
                    if (!header.fin || op == opcode::continuation)
                    {
                        if (op != opcode::continuation)
                            fragmented_op = op;
                        fragments.insert(fragments.end(),
                            payload.begin(), payload.end());
                        message_op = fragmented_op;
                        message = fragments;
                    }
                    if (header.fin)
                    {
                        if (message_op == opcode::text && !validated_ascii &&
                            !valid_message_utf8(message))
                        {
                            failure = make_error_code(ws_errc::invalid_utf8);
                            failure_close = close_code::invalid_payload;
                            break;
                        }
                        writer.trust_input(message_op, message,
                            remaining.first(frame_size),
                            message.data() == payload.data());
                        const auto handled = invoke_handler(message_op, message, writer);
                        writer.clear_trusted_input();
                        if (!handled || writer.error_)
                        {
                            failure = writer.error_ ? writer.error_ : handled.error();
                            failure_close = close_code::internal_error;
                            break;
                        }
                        fragments.clear();
                        fragmented_op = opcode::continuation;
                    }
                }
                result.consumed += frame_size;
                if (received_close)
                    break;
            }
            if (result.processed > 1)
                write_submission_mode = write_submission::balanced;
            return result;
        };

#if defined(CNETMOD_HAS_IO_URING) && defined(CNETMOD_HAS_IO_URING_BUFFER_RING) && \
    defined(IORING_RECV_MULTISHOT) && defined(IORING_CQE_F_BUFFER) &&             \
    defined(IORING_CQE_F_MORE)
        std::optional<io_uring_received_buffer> received_block;
        std::size_t received_offset{};
        start_receiver();
#endif
        while (connected_)
        {
            bool need_read = false;
            std::size_t next_read = 1024;
            if (recv_buf_.readable_bytes())
            {
                const auto readable = recv_buf_.data();
                auto parsed = parse_available(std::span{
                    const_cast<std::byte*>(static_cast<const std::byte*>(readable.data)),
                    readable.size});
                recv_buf_.consume(parsed.consumed);
#if defined(CNETMOD_HAS_IO_URING) && defined(CNETMOD_HAS_IO_URING_BUFFER_RING) && \
    defined(IORING_RECV_MULTISHOT) && defined(IORING_CQE_F_BUFFER) &&             \
    defined(IORING_CQE_F_MORE)
                // A one-shot read containing more than one frame identifies a
                // batched peer. Keep the latency-oriented one-shot path for
                // request/response echo, and enable provided buffers only when
                // they can amortise the persistent receive machinery.
                if (parsed.processed > 1)
                    start_receiver();
#endif
                need_read = parsed.need_more;
                if (parsed.missing)
                    next_read = std::clamp<std::size_t>(parsed.missing, 1024, 65536);
            }
#if defined(CNETMOD_HAS_IO_URING) && defined(CNETMOD_HAS_IO_URING_BUFFER_RING) && \
    defined(IORING_RECV_MULTISHOT) && defined(IORING_CQE_F_BUFFER) &&             \
    defined(IORING_CQE_F_MORE)
            else if (received_block)
            {
                const auto data = received_block->data();
                auto direct = std::span{
                    static_cast<std::byte*>(data.data) + received_offset,
                    data.size - received_offset};
                const auto parsed = parse_available(direct);
                received_offset += parsed.consumed;
                if (parsed.need_more && received_offset < data.size)
                {
                    const auto tail = data.size - received_offset;
                    auto writable = recv_buf_.prepare(tail);
                    std::copy_n(direct.data() + parsed.consumed, tail,
                        static_cast<std::byte*>(writable.data));
                    recv_buf_.commit(tail);
                    received_offset = data.size;
                }
                need_read = parsed.need_more;
            }
#endif
            else
            {
                need_read = true;
            }

            if (failure && !close_sent_)
            {
                writer.materialize_borrowed();
                const std::array code{static_cast<std::byte>(failure_close >> 8),
                    static_cast<std::byte>(failure_close)};
                append_frame_into(send_buf_, opcode::close, code, !is_server_);
                close_sent_ = true;
            }
            if (writer.borrowed_count() != 0)
            {
                std::expected<void, std::error_code> written;
                const bool direct_plain_write = !cancel_token_
#ifdef CNETMOD_HAS_SSL
                    && !secure_
#endif
                    ;
                if (const auto single = writer.single_borrowed(); single.has_value())
                {
                    const auto* ptr = static_cast<const char*>(single->data);
                    const auto len = single->size;
                    if (direct_plain_write)
                    {
#if defined(CNETMOD_HAS_IO_URING) && defined(CNETMOD_HAS_IO_URING_BUFFER_RING) && \
    defined(IORING_RECV_MULTISHOT) && defined(IORING_CQE_F_BUFFER) &&             \
    defined(IORING_CQE_F_MORE)
                        auto sent = multishot_eligible
                            ? co_await ws_uring_send_awaitable{
                                  static_cast<io_uring_context&>(ctx_),
                                  sock_.native_handle(), ptr, len}
                            : co_await cnetmod::async_write(
                                  ctx_, sock_, const_buffer{ptr, len});
#else
                        auto sent = co_await cnetmod::async_write(
                            ctx_, sock_, const_buffer{ptr, len});
#endif
                        if (!sent)
                            written = std::unexpected(sent.error());
                        else if (*sent < len)
                            written = co_await async_write_all(
                                ptr + *sent, len - *sent, write_submission_mode);
                    }
                    else
                    {
                        written = co_await async_write_all(
                            ptr, len, write_submission_mode);
                    }
                    writer.clear_borrowed();
                }
                else
                {
                const auto buffers = writer.gather_borrowed();
                if (writer.queued_size() <= 32768)
                {
                    // Coalesce small pipelined bursts into one contiguous SEND
                    // instead of submitting a fragmented multi-iovec WRITEV,
                    // and release the provided buffer before awaiting the send.
                    const auto total = writer.queued_size();
                    send_buf_.resize(total);
                    auto* dst = send_buf_.data();
                    for (const auto& part : buffers)
                    {
                        if (part.size != 0U)
                        {
                            std::memcpy(dst, part.data, part.size);
                            dst += part.size;
                        }
                    }
                    writer.clear_borrowed();
#if defined(CNETMOD_HAS_IO_URING) && defined(CNETMOD_HAS_IO_URING_BUFFER_RING) && \
    defined(IORING_RECV_MULTISHOT) && defined(IORING_CQE_F_BUFFER) &&             \
    defined(IORING_CQE_F_MORE)
                    if (received_block &&
                        received_offset == received_block->data().size)
                    {
                        received_block.reset();
                        received_offset = 0;
                    }
#endif
                    const auto* ptr = reinterpret_cast<const char*>(send_buf_.data());
                    if (direct_plain_write)
                    {
#if defined(CNETMOD_HAS_IO_URING) && defined(CNETMOD_HAS_IO_URING_BUFFER_RING) && \
    defined(IORING_RECV_MULTISHOT) && defined(IORING_CQE_F_BUFFER) &&             \
    defined(IORING_CQE_F_MORE)
                        auto sent = multishot_eligible
                            ? co_await ws_uring_send_awaitable{
                                  static_cast<io_uring_context&>(ctx_),
                                  sock_.native_handle(), ptr, total}
                            : co_await cnetmod::async_write(
                                  ctx_, sock_, const_buffer{ptr, total});
#else
                        auto sent = co_await cnetmod::async_write(
                            ctx_, sock_, const_buffer{ptr, total});
#endif
                        if (!sent)
                            written = std::unexpected(sent.error());
                        else if (*sent < total)
                            written = co_await async_write_all(
                                ptr + *sent, total - *sent, write_submission_mode);
                    }
                    else
                    {
                        written = co_await async_write_all(
                            ptr, total, write_submission_mode);
                    }
                    send_buf_.clear();
                }
                else
                {
                    written = co_await cnetmod::async_write_gather_all(
                        ctx_, sock_, buffers);
                    writer.clear_borrowed();
                }
                }
                if (!written)
                {
                    connected_ = false;
#if defined(CNETMOD_HAS_IO_URING) && defined(CNETMOD_HAS_IO_URING_BUFFER_RING) && \
    defined(IORING_RECV_MULTISHOT) && defined(IORING_CQE_F_BUFFER) &&             \
    defined(IORING_CQE_F_MORE)
                    result = std::unexpected(written.error());
                    break;
#else
                    co_return std::unexpected(written.error());
#endif
                }
            }
            else if (!send_buf_.empty())
            {
#if defined(CNETMOD_HAS_IO_URING) && defined(CNETMOD_HAS_IO_URING_BUFFER_RING) && \
    defined(IORING_RECV_MULTISHOT) && defined(IORING_CQE_F_BUFFER) &&             \
    defined(IORING_CQE_F_MORE)
                if (received_block &&
                    received_offset == received_block->data().size)
                {
                    received_block.reset();
                    received_offset = 0;
                }
#endif
                std::expected<void, std::error_code> written;
                const auto* ptr = reinterpret_cast<const char*>(send_buf_.data());
                const auto total = send_buf_.size();
                const bool direct_plain_write = !cancel_token_
#ifdef CNETMOD_HAS_SSL
                    && !secure_
#endif
                    ;
                if (direct_plain_write)
                {
#if defined(CNETMOD_HAS_IO_URING) && defined(CNETMOD_HAS_IO_URING_BUFFER_RING) && \
    defined(IORING_RECV_MULTISHOT) && defined(IORING_CQE_F_BUFFER) &&             \
    defined(IORING_CQE_F_MORE)
                    auto sent = multishot_eligible
                        ? co_await ws_uring_send_awaitable{
                              static_cast<io_uring_context&>(ctx_),
                              sock_.native_handle(), ptr, total}
                        : co_await cnetmod::async_write(
                              ctx_, sock_, const_buffer{ptr, total});
#else
                    auto sent = co_await cnetmod::async_write(
                        ctx_, sock_, const_buffer{ptr, total});
#endif
                    if (!sent)
                        written = std::unexpected(sent.error());
                    else if (*sent < total)
                        written = co_await async_write_all(
                            ptr + *sent, total - *sent, write_submission_mode);
                }
                else
                {
                    written = co_await async_write_all(
                        ptr, total, write_submission_mode);
                }
                send_buf_.clear();
                if (!written)
                {
                    connected_ = false;
#if defined(CNETMOD_HAS_IO_URING) && defined(CNETMOD_HAS_IO_URING_BUFFER_RING) && \
    defined(IORING_RECV_MULTISHOT) && defined(IORING_CQE_F_BUFFER) &&             \
    defined(IORING_CQE_F_MORE)
                    result = std::unexpected(written.error());
                    break;
#else
                    co_return std::unexpected(written.error());
#endif
                }
            }
#if defined(CNETMOD_HAS_IO_URING) && defined(CNETMOD_HAS_IO_URING_BUFFER_RING) && \
    defined(IORING_RECV_MULTISHOT) && defined(IORING_CQE_F_BUFFER) &&             \
    defined(IORING_CQE_F_MORE)
            if (received_block &&
                received_offset == received_block->data().size)
            {
                received_block.reset();
                received_offset = 0;
            }
#endif
            if (failure || received_close)
            {
                connected_ = false;
#if defined(CNETMOD_HAS_IO_URING) && defined(CNETMOD_HAS_IO_URING_BUFFER_RING) && \
    defined(IORING_RECV_MULTISHOT) && defined(IORING_CQE_F_BUFFER) &&             \
    defined(IORING_CQE_F_MORE)
                if (failure)
                    result = std::unexpected(failure);
                break;
#else
                if (failure)
                    co_return std::unexpected(failure);
                co_return {};
#endif
            }
            if (recv_buf_.readable_bytes()
#if defined(CNETMOD_HAS_IO_URING) && defined(CNETMOD_HAS_IO_URING_BUFFER_RING) && \
    defined(IORING_RECV_MULTISHOT) && defined(IORING_CQE_F_BUFFER) &&             \
    defined(IORING_CQE_F_MORE)
                || received_block
#endif
            )
            {
                if (!need_read)
                    continue;
            }

#if defined(CNETMOD_HAS_IO_URING) && defined(CNETMOD_HAS_IO_URING_BUFFER_RING) && \
    defined(IORING_RECV_MULTISHOT) && defined(IORING_CQE_F_BUFFER) &&             \
    defined(IORING_CQE_F_MORE)
            if (receiver && cancel_token_)
            {
                (void)co_await receiver->async_stop();
                receiver.reset();
                receive_service.reset();
            }
            if (receiver)
            {
                auto block = co_await receiver->async_next();
                if (!block)
                {
                    const auto error = block.error();
                    if (error == std::errc::no_buffer_space ||
                        error == std::errc::invalid_argument ||
                        error == std::errc::operation_not_supported)
                    {
                        (void)co_await receiver->async_stop();
                        receiver.reset();
                        receive_service.reset();
                        continue;
                    }
                    connected_ = false;
                    result = std::unexpected(error);
                    break;
                }
                if (block->size() == 0)
                {
                    connected_ = false;
                    result = std::unexpected(make_error_code(errc::connection_reset));
                    break;
                }

                if (!recv_buf_.readable_bytes())
                {
                    received_block.emplace(std::move(*block));
                    received_offset = 0;
                    continue;
                }

                const auto data = block->data();
                const auto readable = recv_buf_.data();
                std::size_t required{};
                auto existing = std::span{
                    static_cast<const std::byte*>(readable.data), readable.size};
                auto header = parse_frame_header(existing);
                if (header)
                {
                    const auto frame_size = header->second +
                        static_cast<std::size_t>(header->first.payload_length);
                    required = frame_size > existing.size()
                        ? frame_size - existing.size()
                        : 0;
                }
                else if (header.error() == make_error_code(ws_errc::need_more_data))
                {
                    std::array<std::byte, 14> prefix{};
                    const auto prefix_size = std::min(existing.size(), prefix.size());
                    std::copy_n(existing.data(), prefix_size, prefix.data());
                    const auto supplement = std::min(data.size,
                        prefix.size() - prefix_size);
                    std::copy_n(static_cast<const std::byte*>(data.data),
                        supplement, prefix.data() + prefix_size);
                    auto combined = parse_frame_header(std::span<const std::byte>{
                        prefix.data(), prefix_size + supplement});
                    if (combined)
                    {
                        const auto frame_size = combined->second +
                            static_cast<std::size_t>(combined->first.payload_length);
                        required = frame_size > existing.size()
                            ? frame_size - existing.size()
                            : 0;
                    }
                    else
                    {
                        required = supplement;
                    }
                }
                const auto copied = std::min(required, data.size);
                if (copied)
                {
                    auto writable = recv_buf_.prepare(copied);
                    std::copy_n(static_cast<const std::byte*>(data.data), copied,
                        static_cast<std::byte*>(writable.data));
                    recv_buf_.commit(copied);
                }
                if (copied < data.size)
                {
                    received_block.emplace(std::move(*block));
                    received_offset = copied;
                }
                continue;
            }
#endif
            auto writable = recv_buf_.prepare(next_read);
            const auto read = co_await async_read_some(
                static_cast<char*>(writable.data), writable.size);
            if (!read || *read == 0)
            {
                connected_ = false;
#if defined(CNETMOD_HAS_IO_URING) && defined(CNETMOD_HAS_IO_URING_BUFFER_RING) && \
    defined(IORING_RECV_MULTISHOT) && defined(IORING_CQE_F_BUFFER) &&             \
    defined(IORING_CQE_F_MORE)
                result = std::unexpected(read
                        ? make_error_code(errc::connection_reset)
                        : read.error());
                break;
#else
                co_return std::unexpected(read
                        ? make_error_code(errc::connection_reset)
                        : read.error());
#endif
            }
            recv_buf_.commit(*read);
        }
#if defined(CNETMOD_HAS_IO_URING) && defined(CNETMOD_HAS_IO_URING_BUFFER_RING) && \
    defined(IORING_RECV_MULTISHOT) && defined(IORING_CQE_F_BUFFER) &&             \
    defined(IORING_CQE_F_MORE)
    if (receiver)
    {
        const auto stopped = co_await receiver->async_stop();
        if (!stopped && result)
            result = std::unexpected(stopped.error());
    }
    if (exception)
        std::rethrow_exception(exception);
    co_return result;
#else
        co_return {};
#endif
}

connection::connection(io_context& ctx) noexcept
    : ctx_(ctx) {}

connection::~connection()
{
    close_socket();
}

connection::connection(connection&& o) noexcept
    : ctx_(o.ctx_), sock_(std::move(o.sock_)), is_server_(o.is_server_), connected_(std::exchange(o.connected_, false)), close_sent_(std::exchange(o.close_sent_, false)), close_received_(std::exchange(o.close_received_, false)), recv_buf_(std::move(o.recv_buf_))
#ifdef CNETMOD_HAS_SSL
      ,
      ssl_ctx_(std::move(o.ssl_ctx_)),
      ssl_(std::move(o.ssl_)),
      secure_(std::exchange(o.secure_, false))
#endif
{
}

auto connection::async_connect(std::string_view url_str,
    const connect_options& opts)
    -> task<std::expected<void, std::error_code>>
{
    auto url_r = http::url::parse(url_str);
    if (!url_r)
        co_return std::unexpected(make_error_code(ws_errc::handshake_failed));
    auto& u = *url_r;

    bool use_ssl = (u.scheme == "wss" || u.scheme == "https");

#ifndef CNETMOD_HAS_SSL
    if (use_ssl)
    {
        co_return std::unexpected(make_error_code(ws_errc::handshake_failed));
    }
#endif

    auto connect_r = co_await async_connect_happy_eyeballs(ctx_, u.host, u.port);
    if (!connect_r)
    {
        co_return std::unexpected(connect_r.error());
    }
    sock_ = std::move(connect_r->sock);

    // SSL/TLS
#ifdef CNETMOD_HAS_SSL
    if (use_ssl)
    {
        auto ssl_ctx_r = ssl_context::client();
        if (!ssl_ctx_r)
        {
            close_socket();
            co_return std::unexpected(ssl_ctx_r.error());
        }
        ssl_ctx_ = std::make_unique<ssl_context>(std::move(*ssl_ctx_r));
        ssl_ctx_->set_verify_peer(opts.tls_verify);

        if (!opts.tls_ca_file.empty())
            (void)ssl_ctx_->load_ca_file(opts.tls_ca_file);
        else if (opts.tls_verify)
            (void)ssl_ctx_->set_default_ca();

        ssl_ = std::make_unique<ssl_stream>(*ssl_ctx_, ctx_, sock_);
        ssl_->set_connect_state();
        ssl_->set_hostname(u.host);

        auto hs = co_await ssl_->async_handshake();
        if (!hs)
        {
            close_socket();
            co_return std::unexpected(hs.error());
        }
        secure_ = true;
    }
#endif

    // WebSocket handshake
    auto sec_key = generate_sec_key();
    auto expected_accept = compute_accept_key(sec_key);

    // Host header with port (for non-default ports)
    auto host_header = http::format_authority(
        u.host, u.port, u.scheme == "wss" || u.scheme == "https");

    auto req = build_upgrade_request(host_header, u.path, sec_key,
        opts.subprotocol, opts.origin);
    auto req_data = req.serialize();

    auto wr = co_await async_write_all(req_data.data(), req_data.size());
    if (!wr)
    {
        close_socket();
        co_return std::unexpected(wr.error());
    }

    // Read response
    http::response_parser resp_parser;
    while (!resp_parser.ready())
    {
        auto buf = recv_buf_.prepare(4096);
        auto rd = co_await async_read_some(static_cast<char*>(buf.data), buf.size);
        if (!rd || *rd == 0)
        {
            close_socket();
            co_return std::unexpected(make_error_code(ws_errc::handshake_failed));
        }
        recv_buf_.commit(*rd);

        auto readable = recv_buf_.data();
        auto consumed = resp_parser.consume(
            static_cast<const char*>(readable.data), readable.size);
        if (!consumed)
        {
            close_socket();
            co_return std::unexpected(consumed.error());
        }
        recv_buf_.consume(*consumed);
    }

    auto vr = validate_upgrade_response(resp_parser, expected_accept);
    if (!vr)
    {
        close_socket();
        co_return std::unexpected(vr.error());
    }

    const auto pending = resp_parser.take_buffered_data();
    if (!pending.empty())
    {
        auto destination = recv_buf_.prepare(pending.size());
        std::memcpy(destination.data, pending.data(), pending.size());
        recv_buf_.commit(pending.size());
    }
    is_server_ = false;
    connected_ = true;
    co_return {};
}

auto connection::async_accept(socket client_sock)
    -> task<std::expected<void, std::error_code>>
{
    sock_ = std::move(client_sock);
    reset_server_request_metadata();

    // Read client HTTP upgrade request
    http::request_parser req_parser;
    while (!req_parser.ready())
    {
        auto buf = recv_buf_.prepare(4096);
        auto rd = co_await async_read_some(static_cast<char*>(buf.data), buf.size);
        if (!rd || *rd == 0)
        {
            close_socket();
            co_return std::unexpected(make_error_code(ws_errc::handshake_failed));
        }
        recv_buf_.commit(*rd);

        auto readable = recv_buf_.data();
        auto consumed = req_parser.consume(static_cast<const char*>(readable.data),
            readable.size);
        if (!consumed)
        {
            close_socket();
            co_return std::unexpected(consumed.error());
        }
        recv_buf_.consume(*consumed);
    }

    store_server_request_metadata(req_parser);

    auto accept_key = validate_upgrade_request(req_parser);
    if (!accept_key)
    {
        close_socket();
        co_return std::unexpected(accept_key.error());
    }

    auto resp = build_upgrade_response(*accept_key);
    auto resp_data = resp.serialize();

    auto wr = co_await async_write_all(resp_data.data(), resp_data.size());
    if (!wr)
    {
        close_socket();
        co_return std::unexpected(wr.error());
    }

    const auto pending = req_parser.take_buffered_data();
    if (!pending.empty())
    {
        auto destination = recv_buf_.prepare(pending.size());
        std::memcpy(destination.data, pending.data(), pending.size());
        recv_buf_.commit(pending.size());
    }
    is_server_ = true;
    connected_ = true;
    co_return {};
}

#ifdef CNETMOD_HAS_SSL
auto connection::async_accept_tls(socket client_sock, ssl_context& ssl_ctx)
    -> task<std::expected<void, std::error_code>>
{
    sock_ = std::move(client_sock);
    reset_server_request_metadata();

    ssl_ = std::make_unique<ssl_stream>(ssl_ctx, ctx_, sock_);
    ssl_->set_accept_state();

    auto hs = co_await ssl_->async_handshake();
    if (!hs)
    {
        close_socket();
        co_return std::unexpected(hs.error());
    }
    secure_ = true;

    // Then perform WebSocket handshake (reuse async_accept logic)
    http::request_parser req_parser;
    while (!req_parser.ready())
    {
        auto buf = recv_buf_.prepare(4096);
        auto rd = co_await async_read_some(static_cast<char*>(buf.data), buf.size);
        if (!rd || *rd == 0)
        {
            close_socket();
            co_return std::unexpected(make_error_code(ws_errc::handshake_failed));
        }
        recv_buf_.commit(*rd);

        auto readable = recv_buf_.data();
        auto consumed = req_parser.consume(static_cast<const char*>(readable.data),
            readable.size);
        if (!consumed)
        {
            close_socket();
            co_return std::unexpected(consumed.error());
        }
        recv_buf_.consume(*consumed);
    }

    store_server_request_metadata(req_parser);

    auto accept_key = validate_upgrade_request(req_parser);
    if (!accept_key)
    {
        close_socket();
        co_return std::unexpected(accept_key.error());
    }

    auto resp = build_upgrade_response(*accept_key);
    auto resp_data = resp.serialize();

    auto wr = co_await async_write_all(resp_data.data(), resp_data.size());
    if (!wr)
    {
        close_socket();
        co_return std::unexpected(wr.error());
    }

    const auto pending = req_parser.take_buffered_data();
    if (!pending.empty())
    {
        auto destination = recv_buf_.prepare(pending.size());
        std::memcpy(destination.data, pending.data(), pending.size());
        recv_buf_.commit(pending.size());
    }
    is_server_ = true;
    connected_ = true;
    co_return {};
}
#endif

auto connection::async_send_text(std::string_view text)
    -> task<std::expected<void, std::error_code>>
{
    co_return co_await async_send(
        opcode::text,
        std::span{reinterpret_cast<const std::byte*>(text.data()), text.size()});
}

auto connection::async_send_binary(std::span<const std::byte> data)
    -> task<std::expected<void, std::error_code>>
{
    co_return co_await async_send(opcode::binary, data);
}

auto connection::async_ping(std::span<const std::byte> payload)
    -> task<std::expected<void, std::error_code>>
{
    co_return co_await async_send(opcode::ping, payload);
}

auto connection::async_send(opcode op, std::span<const std::byte> payload)
    -> task<std::expected<void, std::error_code>>
{
    if (!connected_)
        co_return std::unexpected(make_error_code(ws_errc::not_connected));
    if (close_sent_)
        co_return std::unexpected(make_error_code(ws_errc::already_closed));

    bool do_mask = !is_server_; // Client must mask
    build_frame_into(send_buf_, op, payload, do_mask);
    co_return co_await async_write_all(
        reinterpret_cast<const char*>(send_buf_.data()), send_buf_.size());
}

auto connection::async_recv()
    -> task<std::expected<ws_message, std::error_code>>
{
    if (!connected_)
        co_return std::unexpected(make_error_code(ws_errc::not_connected));

    ws_message msg;
    bool first_frame = true;

    for (;;)
    {
        // Ensure recv_buf_ has data
        auto readable = recv_buf_.data();
        auto hdr_r = parse_frame_header(std::span{
            static_cast<const std::byte*>(readable.data), readable.size});

        if (!hdr_r && hdr_r.error() == make_error_code(ws_errc::need_more_data))
        {
            // Read more data
            auto buf = recv_buf_.prepare(4096);
            auto rd =
                co_await async_read_some(static_cast<char*>(buf.data), buf.size);
            if (!rd || *rd == 0)
            {
                connected_ = false;
                co_return std::unexpected(make_error_code(errc::connection_reset));
            }
            recv_buf_.commit(*rd);
            continue;
        }

        if (!hdr_r)
            co_return std::unexpected(hdr_r.error());

        auto& [hdr, hdr_size] = *hdr_r;
        auto total_frame = hdr_size + hdr.payload_length;

        // Ensure complete frame is available
        while (recv_buf_.readable_bytes() < total_frame)
        {
            auto buf = recv_buf_.prepare(4096);
            auto rd =
                co_await async_read_some(static_cast<char*>(buf.data), buf.size);
            if (!rd || *rd == 0)
            {
                connected_ = false;
                co_return std::unexpected(make_error_code(errc::connection_reset));
            }
            recv_buf_.commit(*rd);
        }

        // Extract payload
        readable = recv_buf_.data();
        auto payload_ptr = static_cast<const std::byte*>(readable.data) + hdr_size;
        std::vector<std::byte> payload_data(payload_ptr,
            payload_ptr + hdr.payload_length);

        // Unmask
        if (hdr.masked)
            apply_mask(payload_data, hdr.masking_key);

        recv_buf_.consume(total_frame);

        // Handle control frames
        if (is_control(hdr.op))
        {
            co_await handle_control_frame(hdr, payload_data);
            if (hdr.op == opcode::close)
            {
                close_received_ = true;
                // Build close message to return
                ws_message close_msg;
                close_msg.op = opcode::close;
                close_msg.payload = std::move(payload_data);
                co_return close_msg;
            }
            continue; // ping/pong already handled, continue reading
        }

        // Data frame
        if (first_frame)
        {
            msg.op = hdr.op;
            first_frame = false;
            if (hdr.fin)
            {
                msg.payload = std::move(payload_data);
                co_return msg;
            }
        }

        msg.payload.insert(msg.payload.end(), payload_data.begin(),
            payload_data.end());

        if (hdr.fin)
        {
            co_return msg;
        }
        // Otherwise continue reading continuation frames
    }
}

auto connection::async_close(std::uint16_t code, std::string_view reason)
    -> task<std::expected<void, std::error_code>>
{
    if (!connected_)
        co_return std::unexpected(make_error_code(ws_errc::not_connected));
    if (close_sent_)
        co_return std::unexpected(make_error_code(ws_errc::already_closed));

    bool do_mask = !is_server_;
    auto frame_data = build_close_frame(code, reason, do_mask);

    auto wr = co_await async_write_all(
        reinterpret_cast<const char*>(frame_data.data()), frame_data.size());
    if (!wr)
        co_return std::unexpected(wr.error());

    close_sent_ = true;

    // If peer hasn't sent close yet, wait for it
    if (!close_received_)
    {
        auto msg = co_await async_recv();
        // Regardless of success/failure, connection should close
    }

#ifdef CNETMOD_HAS_SSL
    if (secure_ && ssl_)
    {
        (void)co_await ssl_->async_shutdown();
    }
#endif
    close_socket();
    connected_ = false;
    co_return {};
}

void connection::attach(socket sock, bool as_server) noexcept
{
    close_socket();
    recv_buf_.consume(recv_buf_.readable_bytes());
    send_buf_.clear();
    sock_ = std::move(sock);
    is_server_ = as_server;
    connected_ = true;
    close_sent_ = false;
    close_received_ = false;
}

void connection::set_cancel_token(cancel_token* t) noexcept
{
    cancel_token_ = t;
}

void connection::attach(socket sock, bool as_server, std::span<const std::byte> received)
{
    attach(std::move(sock), as_server);
    auto destination = recv_buf_.prepare(received.size());
    if (!received.empty())
        std::memcpy(destination.data, received.data(), received.size());
    recv_buf_.commit(received.size());
}

void connection::clear_cancel_token() noexcept
{
    cancel_token_ = nullptr;
}

[[nodiscard]] auto connection::is_open() const noexcept -> bool
{
    return connected_;
}

[[nodiscard]] auto connection::is_server() const noexcept -> bool
{
    return is_server_;
}

[[nodiscard]] auto connection::handshake_path() const noexcept
    -> std::string_view
{
    return handshake_path_;
}

[[nodiscard]] auto connection::handshake_query() const noexcept
    -> std::string_view
{
    return handshake_query_;
}

[[nodiscard]] auto connection::handshake_headers() const noexcept
    -> const http::header_map&
{
    return handshake_headers_;
}

#ifdef CNETMOD_HAS_SSL
[[nodiscard]] auto connection::is_secure() const noexcept -> bool
{
    return secure_;
}
#endif

auto connection::async_read_some(char* buf, std::size_t len)
    -> task<std::expected<std::size_t, std::error_code>>
{
#ifdef CNETMOD_HAS_SSL
    if (secure_ && ssl_)
    {
        co_return co_await ssl_->async_read(mutable_buffer{buf, len});
    }
#endif
    if (cancel_token_)
        co_return co_await cnetmod::async_read(
            ctx_, sock_, mutable_buffer{buf, len}, *cancel_token_);
    co_return co_await cnetmod::async_read(ctx_, sock_, mutable_buffer{buf, len});
}

auto connection::async_write_all(const char* data, std::size_t len,
    write_submission submission)
    -> task<std::expected<void, std::error_code>>
{
#ifdef CNETMOD_HAS_SSL
    if (secure_ && ssl_)
    {
        co_return co_await ssl_->async_write_all(const_buffer{data, len});
    }
#endif
    if (cancel_token_)
    {
        co_return co_await cnetmod::async_write_all(
            ctx_, sock_, const_buffer{data, len}, *cancel_token_);
    }
    co_return co_await cnetmod::async_write_all(ctx_, sock_,
        const_buffer{data, len}, submission);
}

auto connection::handle_control_frame(const frame_header& hdr,
    const std::vector<std::byte>& payload)
    -> task<void>
{
    if (hdr.op == opcode::ping)
    {
        // Auto-reply with pong
        bool do_mask = !is_server_;
        auto pong = build_frame(opcode::pong, payload, do_mask);
        (void)co_await async_write_all(reinterpret_cast<const char*>(pong.data()),
            pong.size());
    }
    else if (hdr.op == opcode::close && !close_sent_)
    {
        // Auto-reply with close
        bool do_mask = !is_server_;
        auto close_reply = build_frame(opcode::close, payload, do_mask);
        (void)co_await async_write_all(
            reinterpret_cast<const char*>(close_reply.data()), close_reply.size());
        close_sent_ = true;
    }
}

void connection::close_socket() noexcept
{
#ifdef CNETMOD_HAS_SSL
    ssl_.reset();
    ssl_ctx_.reset();
    secure_ = false;
#endif
    sock_.close();
}

void connection::reset_server_request_metadata()
{
    handshake_path_.clear();
    handshake_query_.clear();
    handshake_headers_.clear();
}

void connection::store_server_request_metadata(
    const http::request_parser& req_parser)
{
    auto uri = req_parser.uri();
    auto qpos = uri.find('?');
    if (qpos != std::string_view::npos)
    {
        handshake_path_ = std::string(uri.substr(0, qpos));
        handshake_query_ = std::string(uri.substr(qpos + 1));
    }
    else
    {
        handshake_path_ = std::string(uri);
        handshake_query_.clear();
    }
    handshake_headers_ = req_parser.headers();
}

auto connection::messages()
    -> async_generator<std::expected<ws_message, std::error_code>>
{
    while (is_open())
    {
        auto msg = co_await async_recv();
        if (!msg)
        {
            if (close_received_ || !is_open() ||
                msg.error() == make_error_code(errc::end_of_file))
                co_return;
            co_yield std::unexpected(msg.error());
            co_return;
        }
        co_yield std::move(*msg);
    }
}

} // namespace cnetmod::ws
