module;

#include <cnetmod/config.hpp>

#if defined(CNETMOD_HAS_IO_URING) && defined(CNETMOD_HAS_IO_URING_BUFFER_RING)
    #include <cerrno>
    #include <cstring>
    #include <liburing.h>
    #include <sys/socket.h>
    #include <sys/uio.h>
#endif

module cnetmod.protocol.http;

import std;
import cnetmod.protocol.http.semantics;
import :parser;
import :request;
import :response;
import :router;
import :server;
import cnetmod.core.socket;
import cnetmod.io.io_context;
import cnetmod.utils.concurrent_containers.atomic_rw_latch;

#if defined(CNETMOD_HAS_IO_URING) && defined(CNETMOD_HAS_IO_URING_BUFFER_RING)
import cnetmod.io.platform.io_uring;
import cnetmod.io.platform.io_uring_buffer_ring;
#endif

namespace cnetmod::http {

#if defined(CNETMOD_HAS_IO_URING) &&             \
    defined(CNETMOD_HAS_IO_URING_BUFFER_RING) && \
    defined(IORING_RECV_MULTISHOT) &&            \
    defined(IORING_CQE_F_BUFFER) && defined(IORING_CQE_F_MORE)

#if defined(_MSC_VER)
    #define CNETMOD_HTTP_FAST_NOINLINE __declspec(noinline)
    #define CNETMOD_HTTP_FAST_HOT
#elif defined(__GNUC__) || defined(__clang__)
    #define CNETMOD_HTTP_FAST_NOINLINE __attribute__((noinline))
    #define CNETMOD_HTTP_FAST_HOT __attribute__((hot))
#else
    #define CNETMOD_HTTP_FAST_NOINLINE
    #define CNETMOD_HTTP_FAST_HOT
#endif

// Coroutine-free cleartext HTTP/1.1 connection state machine (~192 B per
// connection vs ~2 KiB for two suspended coroutine frames). Handles 99.9% of
// synchronous keep-alive / short-lived requests directly in the io_uring CQE
// callback and seamlessly hands off HTTP/2, WebSocket, async/streaming, or
// EAGAIN-stalled connections to the full coroutine pipeline.
struct server::h1_fast_conn
{
    struct handoff_state
    {
        std::string initial_bytes;
        std::string pending_send;
        std::optional<request_context::connection_upgrade_state> upgrade;
    };

    struct delay_state
    {
        uring_overlapped timer_op{};
        __kernel_timespec ts{};
        std::string pending_reply;
        std::string queued_input;
        bool keep_alive{true};
        bool timer_active{false};
    };

    struct rx_accum_state
    {
        std::string buf;
        std::size_t expected_len{0U};

        void reset() noexcept
        {
            buf.clear();
            expected_len = 0U;
        }
    };

    server& owner;
    io_uring_context& uring;
    io_uring_buffer_ring& buffers;
    socket client;
    uring_overlapped recv_op{};
    const router::route_entry* cached_route{};
    const endpoint* cached_matched{};
    const char* cached_param_key{};
    h1_fast_conn* previous{};
    h1_fast_conn* next{};
    upgraded_stream_ops upgraded_stream{};
    std::unique_ptr<handoff_state> handoff;
    std::unique_ptr<delay_state> delay;
    std::unique_ptr<rx_accum_state> rx_accum;
    std::array<char, 16> cached_path{};
    std::uint8_t cached_path_len{};
    std::uint8_t cached_method{0xffU};
    std::uint8_t cached_param_key_len{};
    std::uint8_t cached_param_val_off{};
    std::uint8_t cached_param_val_len{};
    std::uint8_t shard_index{};
    std::uint8_t enobufs_retries{};
    bool owns_conn_slot{true};
    bool first_packet{true};
    bool recv_active{false};
    std::atomic<bool> closing{false};
    bool handed_off{false};

    h1_fast_conn(server& srv, io_uring_context& u, io_uring_buffer_ring& b,
        socket sock) noexcept
        : owner(srv), uring(u), buffers(b), client(std::move(sock)),
          shard_index(server::current_connection_shard_index())
    {
        recv_op.completion = &on_recv_completion;
        recv_op.completion_context = this;
    }

    ~h1_fast_conn()
    {
        if (upgraded_stream.state && upgraded_stream.vtable &&
            upgraded_stream.vtable->destroy)
        {
            upgraded_stream.vtable->destroy(upgraded_stream.state);
            upgraded_stream = {};
        }
        {
            auto& shard = owner.connection_shards_[shard_index];
            concurrent_containers::exclusive_latch_guard lock{shard.latch};
            if (previous)
                previous->next = next;
            else if (shard.fast_head == this)
                shard.fast_head = next;
            if (next)
                next->previous = previous;
        }
        if (owns_conn_slot)
            owner.active_connections_.fetch_sub(1, std::memory_order_release);
    }

    CNETMOD_HTTP_FAST_HOT auto arm_recv() noexcept -> bool
    {
        auto* sqe = uring.prepare_sqe();
        if (!sqe)
        {
            (void)uring.submit();
            sqe = uring.prepare_sqe();
        }
        if (!sqe)
            return false;
        ::io_uring_prep_recv_multishot(
            sqe, static_cast<int>(client.native_handle()), nullptr, 0, 0);
        sqe->flags |= IOSQE_BUFFER_SELECT;
        sqe->buf_group = buffers.group_id();
        ::io_uring_sqe_set_data(sqe, &recv_op);
        recv_active = true;
        (void)uring.flush();
        return true;
    }

    void cancel_recv() noexcept
    {
        if (!recv_active)
            return;
        auto* sqe = uring.prepare_sqe();
        if (!sqe)
        {
            (void)uring.submit();
            sqe = uring.prepare_sqe();
        }
        if (sqe)
        {
            ::io_uring_prep_cancel(sqe, &recv_op, 0);
            ::io_uring_sqe_set_data(sqe, nullptr);
            (void)uring.flush();
        }
        else
        {
            client.shutdown_both();
        }
    }

    void start()
    {
        bool aborted = false;
        {
            auto& shard = owner.connection_shards_[shard_index];
            concurrent_containers::exclusive_latch_guard lock{shard.latch};
            aborted = shard.aborted;
            if (!aborted)
            {
                next = shard.fast_head;
                if (next)
                    next->previous = this;
                shard.fast_head = this;
            }
        }
        if (aborted)
        {
            delete this;
            return;
        }
        if (!arm_recv())
        {
            owns_conn_slot = false;
            auto sock = std::move(client);
            auto& srv = owner;
            auto& u = uring;
            delete this;
            srv.spawn_handoff_from_fast(std::move(sock), u, {}, {}, std::nullopt);
        }
    }

    void finish_handoff()
    {
        owns_conn_slot = false;
        auto sock = std::move(client);
        auto st = std::move(handoff);
        auto& srv = owner;
        auto& u = uring;
        delete this;
        srv.spawn_handoff_from_fast(std::move(sock), u,
            st ? std::move(st->initial_bytes) : std::string{},
            st ? std::move(st->pending_send) : std::string{},
            st ? std::move(st->upgrade) : std::nullopt);
    }

    [[nodiscard]] auto has_active_timer() const noexcept -> bool
    {
        return delay && delay->timer_active;
    }

    void cancel_timer() noexcept
    {
        if (!has_active_timer())
            return;
        auto* sqe = uring.prepare_sqe();
        if (!sqe)
        {
            (void)uring.submit();
            sqe = uring.prepare_sqe();
        }
        if (sqe)
        {
            ::io_uring_prep_cancel(sqe, &delay->timer_op, 0);
            ::io_uring_sqe_set_data(sqe, nullptr);
            (void)uring.flush();
        }
    }

    void begin_close() noexcept
    {
        closing.store(true, std::memory_order_release);
        if (!recv_active && !has_active_timer())
        {
            delete this;
            return;
        }
        cancel_recv();
        cancel_timer();
    }

    void begin_handoff(std::string initial, std::string pending_send = {},
        std::optional<request_context::connection_upgrade_state> upg = std::nullopt)
    {
        handed_off = true;
        handoff = std::make_unique<handoff_state>(handoff_state{
            std::move(initial), std::move(pending_send), std::move(upg)});
        if (!recv_active && !has_active_timer())
        {
            finish_handoff();
            return;
        }
        cancel_recv();
        cancel_timer();
    }

    auto arm_delay_timer(std::uint64_t delay_ns, std::string_view reply,
        bool keep_alive) -> bool
    {
        if (!delay)
        {
            delay = std::make_unique<delay_state>();
            delay->timer_op.completion = &on_delay_timer;
            delay->timer_op.completion_context = this;
        }
        delay->pending_reply.assign(reply.data(), reply.size());
        delay->queued_input.clear();
        delay->keep_alive = keep_alive;
        delay->ts.tv_sec = static_cast<long long>(delay_ns / 1000000000ULL);
        delay->ts.tv_nsec = static_cast<long long>(delay_ns % 1000000000ULL);
        auto* sqe = uring.prepare_sqe();
        if (!sqe)
        {
            (void)uring.submit();
            sqe = uring.prepare_sqe();
        }
        if (!sqe)
            return false;
        ::io_uring_prep_timeout(sqe, &delay->ts, 0, 0);
        ::io_uring_sqe_set_data(sqe, &delay->timer_op);
        delay->timer_active = true;
        (void)uring.flush();
        return true;
    }

#ifdef IOSQE_CQE_SKIP_SUCCESS
    struct small_send_ring
    {
        static constexpr std::size_t k_slots = 256U;
        static constexpr std::size_t k_slot_bytes = 128U;
        alignas(64) std::array<std::array<char, k_slot_bytes>, k_slots> bufs{};
        std::size_t next{0U};

        auto copy_into_slot(const char* data, std::size_t len) noexcept -> char*
        {
            auto& slot = bufs[next++ & (k_slots - 1U)];
            std::memcpy(slot.data(), data, len);
            return slot.data();
        }
    };

    CNETMOD_HTTP_FAST_HOT auto try_queue_small_send(
        const char* data, std::size_t len) noexcept -> bool
    {
        if (len > small_send_ring::k_slot_bytes)
            return false;
        auto* sqe = uring.prepare_sqe();
        if (!sqe)
            return false;
        thread_local small_send_ring tl_send_ring;
        char* slot = tl_send_ring.copy_into_slot(data, len);
        ::io_uring_prep_send(
            sqe, static_cast<int>(client.native_handle()), slot, len, MSG_NOSIGNAL);
        sqe->flags |= IOSQE_CQE_SKIP_SUCCESS;
        ::io_uring_sqe_set_data(sqe, nullptr);
        (void)uring.flush();
        return true;
    }
#endif

    CNETMOD_HTTP_FAST_HOT static void on_delay_timer(uring_overlapped& op, int32_t /*result*/,
        std::uint32_t /*flags*/)
    {
        auto* self = static_cast<h1_fast_conn*>(op.completion_context);
        auto& d = *self->delay;
        d.timer_active = false;

        if (self->closing.load(std::memory_order_acquire))
        {
            if (!self->recv_active)
                delete self;
            return;
        }
        if (self->handed_off)
        {
            if (!self->recv_active)
                self->finish_handoff();
            return;
        }

#ifdef IOSQE_CQE_SKIP_SUCCESS
        if (d.keep_alive && d.queued_input.empty() && !d.pending_reply.empty() &&
            self->try_queue_small_send(d.pending_reply.data(), d.pending_reply.size()))
        {
            d.pending_reply.clear();
            if (!self->recv_active && !self->arm_recv())
                self->begin_handoff({});
            return;
        }
#endif

        const int fd = static_cast<int>(self->client.native_handle());
        std::size_t sent_now = 0U;
        if (!d.pending_reply.empty())
        {
            for (;;)
            {
                const ssize_t n = ::send(fd, d.pending_reply.data(),
                    d.pending_reply.size(), MSG_DONTWAIT | MSG_NOSIGNAL);
                if (n >= 0)
                {
                    sent_now = static_cast<std::size_t>(n);
                    break;
                }
                if (errno == EINTR)
                    continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK)
                    break;
                self->begin_close();
                return;
            }
        }
        if (sent_now < d.pending_reply.size())
        {
            std::string rem(d.pending_reply.data() + sent_now,
                d.pending_reply.size() - sent_now);
            std::string queued = std::move(d.queued_input);
            d.pending_reply.clear();
            d.queued_input.clear();
            self->begin_handoff(std::move(queued), std::move(rem));
            return;
        }
        d.pending_reply.clear();
        if (!d.keep_alive)
        {
            self->begin_close();
            return;
        }
        if (!d.queued_input.empty())
        {
            std::string queued = std::move(d.queued_input);
            d.queued_input.clear();
            self->begin_handoff(std::move(queued));
            return;
        }
        if (!self->recv_active && !self->arm_recv())
            self->begin_handoff({});
    }

    enum class sync_invoke_result : std::uint8_t
    {
        ok = 0,
        fast_upgrade = 1,
        coro_upgrade = 2,
        error = 3,
    };

    CNETMOD_HTTP_FAST_NOINLINE static auto invoke_sync_route(
        h1_fast_conn* self, const router::route_entry* matched_route,
        request_parser& parser, response& resp, route_params& rp,
        upgraded_stream_ops& fast_stream_out,
        std::optional<request_context::connection_upgrade_state>& coro_upgrade_out) noexcept
        -> sync_invoke_result
    {
        try
        {
            request_context rctx(self->uring, self->client, parser, resp, std::move(rp));
            rctx.enable_connection_upgrade(&fast_stream_out);
            matched_route->sync_handler(rctx);
            if (fast_stream_out.vtable != nullptr)
            {
                if (parser.version() != http_version::http_1_1 ||
                    resp.status_code() != status::switching_protocols ||
                    !resp.body().empty() || resp.body_source() ||
                    resp.is_streamed())
                {
                    if (fast_stream_out.state && fast_stream_out.vtable->destroy)
                        fast_stream_out.vtable->destroy(fast_stream_out.state);
                    fast_stream_out = {};
                    return sync_invoke_result::error;
                }
                return sync_invoke_result::fast_upgrade;
            }
            if (auto upg = rctx.take_connection_upgrade(); upg.has_value())
            {
                if (parser.version() != http_version::http_1_1 ||
                    resp.status_code() != status::switching_protocols ||
                    !resp.body().empty() || resp.body_source() ||
                    resp.is_streamed())
                    return sync_invoke_result::error;
                coro_upgrade_out = std::move(upg);
                return sync_invoke_result::coro_upgrade;
            }
            return sync_invoke_result::ok;
        }
        catch (...)
        {
            if (fast_stream_out.state && fast_stream_out.vtable &&
                fast_stream_out.vtable->destroy)
                fast_stream_out.vtable->destroy(fast_stream_out.state);
            fast_stream_out = {};
            return sync_invoke_result::error;
        }
    }

    CNETMOD_HTTP_FAST_NOINLINE static void complete_fast_upgrade(
        h1_fast_conn* self, response& resp, std::string& tl_out,
        std::uint16_t bid, bool more, upgraded_stream_ops fast_stream_out)
    {
        const auto* vt = fast_stream_out.vtable;
        tl_out.clear();
        resp.append_serialized_to(tl_out);
        self->buffers.release(bid);
        const int fd = static_cast<int>(self->client.native_handle());
        std::size_t sent_now = 0U;
        for (;;)
        {
            const ssize_t n = ::send(fd, tl_out.data(), tl_out.size(),
                MSG_DONTWAIT | MSG_NOSIGNAL);
            if (n >= 0)
            {
                sent_now = static_cast<std::size_t>(n);
                break;
            }
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                break;
            if (fast_stream_out.state && vt->destroy)
                vt->destroy(fast_stream_out.state);
            self->begin_close();
            return;
        }
        if (sent_now == tl_out.size())
        {
            tl_out.clear();
            self->upgraded_stream = fast_stream_out;
            if (!more && !self->arm_recv())
            {
                auto fallback = vt->take_fallback(self->upgraded_stream.state);
                vt->destroy(self->upgraded_stream.state);
                self->upgraded_stream = {};
                self->begin_handoff({}, {},
                    request_context::connection_upgrade_state{
                        std::move(fallback), {}});
            }
            return;
        }
        std::string rem(tl_out.data() + sent_now, tl_out.size() - sent_now);
        tl_out.clear();
        auto fallback = vt->take_fallback(fast_stream_out.state);
        vt->destroy(fast_stream_out.state);
        self->begin_handoff({}, std::move(rem),
            request_context::connection_upgrade_state{
                std::move(fallback), {}});
    }

    CNETMOD_HTTP_FAST_NOINLINE static void complete_coro_upgrade(
        h1_fast_conn* self, response& resp, std::string& tl_out,
        std::uint16_t bid,
        std::optional<request_context::connection_upgrade_state>& upgrade_out)
    {
        tl_out.clear();
        resp.append_serialized_to(tl_out);
        self->buffers.release(bid);
        const int fd = static_cast<int>(self->client.native_handle());
        std::size_t sent_now = 0U;
        for (;;)
        {
            const ssize_t n = ::send(fd, tl_out.data(), tl_out.size(),
                MSG_DONTWAIT | MSG_NOSIGNAL);
            if (n >= 0)
            {
                sent_now = static_cast<std::size_t>(n);
                break;
            }
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                break;
            upgrade_out.reset();
            self->begin_close();
            return;
        }
        std::string rem;
        if (sent_now < tl_out.size())
            rem.assign(tl_out.data() + sent_now, tl_out.size() - sent_now);
        tl_out.clear();
        auto upg = std::move(upgrade_out);
        upgrade_out.reset();
        self->begin_handoff({}, std::move(rem), std::move(upg));
    }

    static constexpr std::size_t k_max_fast_accum = 65536U;

    CNETMOD_HTTP_FAST_NOINLINE static void send_borrowed_gather(
        h1_fast_conn* self, response& resp, std::string& tl_out,
        std::uint16_t bid, bool bid_already_released, bool more,
        bool keep_alive, bool clear_accum)
    {
        const auto borrowed = resp.borrowed_body();
        tl_out.clear();
        resp.append_serialized_headers_to(tl_out, 0U);
        const std::size_t total_len = tl_out.size() + borrowed.size();
#ifdef IOSQE_CQE_SKIP_SUCCESS
        // Batch medium/large keep-alive borrowed replies (e.g. 10 KiB POST /echo)
        // through io_uring IORING_OP_SEND + IOSQE_CQE_SKIP_SUCCESS so the send
        // rides on the next io_uring_submit_and_wait with zero ::sendmsg syscall.
        static constexpr std::size_t k_large_slots = 16U;
        static constexpr std::size_t k_large_slot_bytes = 16384U;
        if (keep_alive && total_len <= k_large_slot_bytes)
        {
            if (auto* sqe = self->uring.prepare_sqe())
            {
                struct large_send_ring
                {
                    alignas(64) std::array<std::array<char, k_large_slot_bytes>, k_large_slots> bufs{};
                    std::size_t next{0U};
                };
                thread_local large_send_ring tl_large_ring;
                char* dst = tl_large_ring.bufs[tl_large_ring.next++ & (k_large_slots - 1U)].data();
                std::memcpy(dst, tl_out.data(), tl_out.size());
                std::memcpy(dst + tl_out.size(), borrowed.data(), borrowed.size());
                if (clear_accum && self->rx_accum)
                    self->rx_accum->reset();
                if (!bid_already_released)
                    self->buffers.release(bid);
                tl_out.clear();
                ::io_uring_prep_send(
                    sqe, static_cast<int>(self->client.native_handle()),
                    dst, total_len, MSG_NOSIGNAL);
                sqe->flags |= IOSQE_CQE_SKIP_SUCCESS;
                ::io_uring_sqe_set_data(sqe, nullptr);
                (void)self->uring.flush();
                if (!more && !self->arm_recv())
                    self->begin_handoff({});
                return;
            }
        }
#endif
        ::iovec iov[2]{
            {tl_out.data(), tl_out.size()},
            {const_cast<char*>(borrowed.data()), borrowed.size()},
        };
        ::msghdr msg{};
        msg.msg_iov = iov;
        msg.msg_iovlen = 2;
        const int fd = static_cast<int>(self->client.native_handle());
        std::size_t sent_now = 0U;
        for (;;)
        {
            const ssize_t n = ::sendmsg(fd, &msg, MSG_DONTWAIT | MSG_NOSIGNAL);
            if (n >= 0)
            {
                sent_now = static_cast<std::size_t>(n);
                break;
            }
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                break;
            if (clear_accum && self->rx_accum)
                self->rx_accum->reset();
            if (!bid_already_released)
                self->buffers.release(bid);
            tl_out.clear();
            self->begin_close();
            return;
        }
        if (sent_now < total_len)
        {
            std::string rem;
            rem.reserve(total_len - sent_now);
            if (sent_now < tl_out.size())
            {
                rem.append(tl_out.data() + sent_now, tl_out.size() - sent_now);
                rem.append(borrowed.data(), borrowed.size());
            }
            else
            {
                const auto off = sent_now - tl_out.size();
                rem.append(borrowed.data() + off, borrowed.size() - off);
            }
            if (clear_accum && self->rx_accum)
                self->rx_accum->reset();
            if (!bid_already_released)
                self->buffers.release(bid);
            tl_out.clear();
            self->begin_handoff({}, std::move(rem));
            return;
        }
        if (clear_accum && self->rx_accum)
            self->rx_accum->reset();
        if (!bid_already_released)
            self->buffers.release(bid);
        tl_out.clear();
        if (!keep_alive)
        {
            self->begin_close();
            return;
        }
        if (!more && !self->arm_recv())
            self->begin_handoff({});
    }

    static auto probe_expected_request_len(std::string_view data) noexcept -> std::size_t
    {
        const auto hdr_end = data.find("\r\n\r\n");
        if (hdr_end == std::string_view::npos)
            return 0U;
        const auto headers = data.substr(0, hdr_end + 2U);
        std::size_t pos = headers.find("\r\n");
        while (pos != std::string_view::npos && pos + 2U < headers.size())
        {
            const auto line_start = pos + 2U;
            const auto line_end = headers.find("\r\n", line_start);
            if (line_end == std::string_view::npos)
                break;
            const auto line = headers.substr(line_start, line_end - line_start);
            if (line.size() > 15U && line[14] == ':')
            {
                constexpr std::string_view k_cl = "content-length";
                bool match = true;
                for (std::size_t i = 0; i < 14U; ++i)
                {
                    char c = line[i];
                    if (c >= 'A' && c <= 'Z')
                        c = static_cast<char>(c - 'A' + 'a');
                    if (c != k_cl[i])
                    {
                        match = false;
                        break;
                    }
                }
                if (match)
                {
                    auto val = line.substr(15U);
                    while (!val.empty() && (val.front() == ' ' || val.front() == '\t'))
                        val.remove_prefix(1U);
                    std::size_t cl = 0U;
                    const auto [end, ec] = std::from_chars(
                        val.data(), val.data() + val.size(), cl);
                    if (ec == std::errc{} && cl <= k_max_fast_accum)
                        return hdr_end + 4U + cl;
                    return 0U;
                }
            }
            pos = line_end;
        }
        return 0U;
    }

    CNETMOD_HTTP_FAST_NOINLINE static void start_rx_accum(
        h1_fast_conn* self, const char* raw_data, std::size_t raw_len,
        std::uint16_t bid, bool more)
    {
        if (raw_len > k_max_fast_accum)
        {
            std::string copy(raw_data, raw_len);
            self->buffers.release(bid);
            self->begin_handoff(std::move(copy));
            return;
        }
        if (!self->rx_accum)
        {
            self->rx_accum = std::make_unique<rx_accum_state>();
            self->rx_accum->buf.reserve(16384U);
        }
        self->rx_accum->buf.assign(raw_data, raw_len);
        self->rx_accum->expected_len =
            probe_expected_request_len(std::string_view{raw_data, raw_len});
        self->buffers.release(bid);
        if (!more && !self->arm_recv())
        {
            std::string copy = std::move(self->rx_accum->buf);
            self->rx_accum->reset();
            self->begin_handoff(std::move(copy));
        }
    }

    CNETMOD_HTTP_FAST_NOINLINE static void handle_accum_chunk(
        h1_fast_conn* self, const char* raw_data, std::size_t raw_len,
        std::uint16_t bid, bool more)
    {
        auto& acc = *self->rx_accum;
        if (acc.buf.size() + raw_len > k_max_fast_accum)
        {
            std::string copy = std::move(acc.buf);
            acc.reset();
            copy.append(raw_data, raw_len);
            self->buffers.release(bid);
            self->begin_handoff(std::move(copy));
            return;
        }
        acc.buf.append(raw_data, raw_len);
        self->buffers.release(bid);

        if (acc.expected_len == 0U)
            acc.expected_len = probe_expected_request_len(acc.buf);
        if (acc.expected_len > 0U && acc.buf.size() < acc.expected_len)
        {
            if (!more && !self->arm_recv())
            {
                std::string copy = std::move(acc.buf);
                acc.reset();
                self->begin_handoff(std::move(copy));
            }
            return;
        }

        thread_local request_parser tl_parser;
        thread_local response tl_resp(status::ok);
        thread_local std::string tl_out;
        tl_parser.reset();
        const char* req_data = acc.buf.data();
        const std::size_t req_len = acc.buf.size();
        auto consumed = tl_parser.consume_borrowed(req_data, req_len);
        if (!consumed)
        {
            acc.reset();
            self->begin_close();
            return;
        }
        if (!tl_parser.ready())
        {
            if (!more && !self->arm_recv())
            {
                std::string copy = std::move(acc.buf);
                acc.reset();
                self->begin_handoff(std::move(copy));
            }
            return;
        }
        if (tl_parser.has_buffered_data())
        {
            std::string copy = std::move(acc.buf);
            acc.reset();
            self->begin_handoff(std::move(copy));
            return;
        }

        auto uri = tl_parser.uri();
        auto qpos = uri.find('?');
        auto path = (qpos != std::string_view::npos) ? uri.substr(0, qpos) : uri;
        const auto parsed_method = tl_parser.method_enum();
        const router::route_entry* matched_route = nullptr;
        route_params rp;
        if (self->cached_route != nullptr &&
            parsed_method.has_value() &&
            static_cast<std::uint8_t>(*parsed_method) == self->cached_method &&
            path.size() == self->cached_path_len &&
            std::memcmp(path.data(), self->cached_path.data(), path.size()) == 0)
        {
            matched_route = self->cached_route;
            rp.matched = self->cached_matched;
            if (self->cached_param_key_len > 0U)
            {
                rp.inline_named[0] = {
                    std::string_view{self->cached_param_key, self->cached_param_key_len},
                    std::string_view{path.data() + self->cached_param_val_off,
                        self->cached_param_val_len}};
                rp.inline_count = 1U;
            }
        }
        else
        {
            auto mr = parsed_method
                ? self->owner.router_.match_borrowed(*parsed_method, path)
                : self->owner.router_.match_borrowed(tl_parser.method(), path);
            if (mr)
            {
                matched_route = mr->route;
                rp = std::move(mr->params);
                if (parsed_method.has_value() &&
                    rp.inline_count == 0U && rp.named.empty() &&
                    rp.wildcard.empty() && path.size() <= self->cached_path.size())
                {
                    self->cached_route = matched_route;
                    self->cached_matched = rp.matched;
                    self->cached_method = static_cast<std::uint8_t>(*parsed_method);
                    self->cached_path_len = static_cast<std::uint8_t>(path.size());
                    std::memcpy(self->cached_path.data(), path.data(), path.size());
                    self->cached_param_key = nullptr;
                    self->cached_param_key_len = 0U;
                }
            }
        }

        if (!matched_route || matched_route->request_stream ||
            (!matched_route->prepared && !matched_route->sync_handler))
        {
            std::string copy = std::move(acc.buf);
            acc.reset();
            self->begin_handoff(std::move(copy));
            return;
        }

        tl_resp.reset(status::ok, tl_parser.version());
        if (self->owner.response_headers_.emit_server)
            tl_resp.set_header("Server", "cnetmod");
        if (self->owner.response_headers_.emit_date)
            tl_resp.set_cached_date_header(self->owner.date_cache_.get());

        if (matched_route->prepared)
        {
            tl_resp.set_prepared(*matched_route->prepared);
        }
        else
        {
            thread_local std::optional<request_context::connection_upgrade_state> tl_upgrade_out;
            upgraded_stream_ops fast_stream_out{};
            const auto inv = invoke_sync_route(
                self, matched_route, tl_parser, tl_resp, rp,
                fast_stream_out, tl_upgrade_out);
            if (inv != sync_invoke_result::ok) [[unlikely]]
            {
                acc.reset();
                self->begin_close();
                return;
            }
        }

        if (tl_resp.body_source() || tl_resp.is_streamed() ||
            (!tl_resp.has_content_length() && !tl_resp.body().empty() &&
             tl_parser.version() == http_version::http_1_1))
        {
            std::string copy = std::move(acc.buf);
            acc.reset();
            self->begin_handoff(std::move(copy));
            return;
        }

        const bool keep_alive = (tl_parser.version() == http_version::http_1_1) &&
            (tl_parser.connection_header() != "close");
        const auto delay_ns = tl_resp.response_delay_ns();
        if (delay_ns == 0U && tl_resp.borrowed_body().size() >= 512U)
        {
            send_borrowed_gather(self, tl_resp, tl_out, 0U, true, more, keep_alive, true);
            return;
        }

        tl_out.clear();
        tl_resp.append_serialized_to(tl_out);
        acc.reset();
        if (delay_ns > 0U)
        {
            if (self->arm_delay_timer(delay_ns, tl_out, keep_alive))
            {
                tl_out.clear();
                if (!more)
                    (void)self->arm_recv();
                return;
            }
            std::string copy(req_data, req_len);
            tl_out.clear();
            self->begin_handoff(std::move(copy));
            return;
        }
        if (!tl_out.empty())
        {
            const int fd = static_cast<int>(self->client.native_handle());
            std::size_t sent_now = 0U;
            for (;;)
            {
                const ssize_t n = ::send(fd, tl_out.data(), tl_out.size(),
                    MSG_DONTWAIT | MSG_NOSIGNAL);
                if (n >= 0)
                {
                    sent_now = static_cast<std::size_t>(n);
                    break;
                }
                if (errno == EINTR)
                    continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK)
                    break;
                self->begin_close();
                return;
            }
            if (sent_now < tl_out.size())
            {
                std::string rem(tl_out.data() + sent_now, tl_out.size() - sent_now);
                tl_out.clear();
                self->begin_handoff({}, std::move(rem));
                return;
            }
            tl_out.clear();
        }
        if (!keep_alive)
        {
            self->begin_close();
            return;
        }
        if (!more && !self->arm_recv())
            self->begin_handoff({});
    }

    CNETMOD_HTTP_FAST_HOT static void on_recv_completion(uring_overlapped& op, int32_t result,
        std::uint32_t flags)
    {
        auto* self = static_cast<h1_fast_conn*>(op.completion_context);
        const bool more = (flags & IORING_CQE_F_MORE) != 0;
        self->recv_active = more;

        if (self->closing.load(std::memory_order_acquire)) [[unlikely]]
        {
            if (result > 0 && (flags & IORING_CQE_F_BUFFER) != 0)
                self->buffers.release(static_cast<std::uint16_t>(flags >> IORING_CQE_BUFFER_SHIFT));
            if (!more && !self->has_active_timer())
                delete self;
            return;
        }
        if (self->handed_off) [[unlikely]]
        {
            if (result > 0 && (flags & IORING_CQE_F_BUFFER) != 0)
            {
                const auto bid = static_cast<std::uint16_t>(flags >> IORING_CQE_BUFFER_SHIFT);
                auto view = self->buffers.buffer(bid);
                if (self->handoff)
                    self->handoff->initial_bytes.append(
                        static_cast<const char*>(view.data),
                        static_cast<std::size_t>(result));
                self->buffers.release(bid);
            }
            if (!more && !self->has_active_timer())
                self->finish_handoff();
            return;
        }

        if (result <= 0 || (flags & IORING_CQE_F_BUFFER) == 0) [[unlikely]]
        {
            if (result == -ENOBUFS)
            {
                // Transient provided-buffer exhaustion under high concurrency
                // (e.g. 500 conns/core on async-32000): re-arm multishot recv
                // instead of permanently demoting to the coroutine slow path.
                if (self->enobufs_retries < 4U)
                {
                    ++self->enobufs_retries;
                    if (self->arm_recv())
                        return;
                }
                self->begin_handoff({});
                return;
            }
            if (result > 0 && (flags & IORING_CQE_F_BUFFER) == 0)
            {
                self->begin_handoff({});
                return;
            }
            self->begin_close();
            return;
        }
        self->enobufs_retries = 0U;

        const auto bid = static_cast<std::uint16_t>(flags >> IORING_CQE_BUFFER_SHIFT);
        const auto view = self->buffers.buffer(bid);
        auto* raw_bytes = static_cast<std::byte*>(view.data);
        const auto* raw_data = static_cast<const char*>(view.data);
        const auto raw_len = static_cast<std::size_t>(result);

        // If a delayed response timer is still pending (pipelined client),
        // queue incoming bytes until the timer fires and sends the prior reply.
        if (self->has_active_timer()) [[unlikely]]
        {
            self->delay->queued_input.append(raw_data, raw_len);
            self->buffers.release(bid);
            if (!more)
                (void)self->arm_recv();
            return;
        }

        if (self->upgraded_stream.vtable) [[unlikely]]
        {
            const auto* vt = self->upgraded_stream.vtable;
            const auto next = vt->on_data(
                self->upgraded_stream.state,
                static_cast<int>(self->client.native_handle()),
                std::span<std::byte>{raw_bytes, raw_len});
            self->buffers.release(bid);
            if (next == upgraded_stream_ops::action::keep_open)
            {
                if (!more && !self->arm_recv())
                {
                    auto fallback = vt->take_fallback(self->upgraded_stream.state);
                    vt->destroy(self->upgraded_stream.state);
                    self->upgraded_stream = {};
                    self->begin_handoff({}, {},
                        request_context::connection_upgrade_state{
                            std::move(fallback), {}});
                }
                return;
            }
            if (next == upgraded_stream_ops::action::close)
            {
                self->begin_close();
                return;
            }
            std::string h_initial;
            std::string h_pending;
            if (vt->take_handoff)
                vt->take_handoff(self->upgraded_stream.state, h_initial, h_pending);
            auto fallback = vt->take_fallback(self->upgraded_stream.state);
            vt->destroy(self->upgraded_stream.state);
            self->upgraded_stream = {};
            self->begin_handoff(
                std::move(h_initial),
                std::move(h_pending),
                request_context::connection_upgrade_state{
                    std::move(fallback), {}});
            return;
        }

        if (self->first_packet) [[unlikely]]
        {
            self->first_packet = false;
            constexpr std::string_view h2_magic = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
            if (raw_data[0] == 'P') [[unlikely]]
            {
                const auto sv = std::string_view{raw_data, raw_len};
                if ((raw_len < h2_magic.size() && h2_magic.starts_with(sv)) ||
                    (raw_len >= h2_magic.size() && sv.starts_with(h2_magic)))
                {
                    std::string copy(raw_data, raw_len);
                    self->buffers.release(bid);
                    self->begin_handoff(std::move(copy));
                    return;
                }
            }
        }

        if (self->rx_accum && !self->rx_accum->buf.empty()) [[unlikely]]
        {
            handle_accum_chunk(self, raw_data, raw_len, bid, more);
            return;
        }

        thread_local request_parser tl_parser;
        thread_local response tl_resp(status::ok);
        thread_local std::string tl_out;
        tl_parser.reset();
        auto consumed = tl_parser.consume_borrowed(raw_data, raw_len);
        if (!consumed) [[unlikely]]
        {
            self->buffers.release(bid);
            self->begin_close();
            return;
        }
        if (!tl_parser.ready()) [[unlikely]]
        {
            start_rx_accum(self, raw_data, raw_len, bid, more);
            return;
        }
        if (tl_parser.has_buffered_data()) [[unlikely]]
        {
            std::string copy(raw_data, raw_len);
            self->buffers.release(bid);
            self->begin_handoff(std::move(copy));
            return;
        }

        auto uri = tl_parser.uri();
        auto qpos = uri.find('?');
        auto path = (qpos != std::string_view::npos) ? uri.substr(0, qpos) : uri;
        const auto parsed_method = tl_parser.method_enum();
        const router::route_entry* matched_route = nullptr;
        route_params rp;
        if (self->cached_route != nullptr &&
            parsed_method.has_value() &&
            static_cast<std::uint8_t>(*parsed_method) == self->cached_method &&
            path.size() == self->cached_path_len &&
            std::memcmp(path.data(), self->cached_path.data(), path.size()) == 0)
        {
            matched_route = self->cached_route;
            rp.matched = self->cached_matched;
            if (self->cached_param_key_len > 0U)
            {
                rp.inline_named[0] = {
                    std::string_view{self->cached_param_key, self->cached_param_key_len},
                    std::string_view{path.data() + self->cached_param_val_off,
                        self->cached_param_val_len}};
                rp.inline_count = 1U;
            }
        }
        else
        {
            auto mr = parsed_method
                ? self->owner.router_.match_borrowed(*parsed_method, path)
                : self->owner.router_.match_borrowed(tl_parser.method(), path);
            if (mr)
            {
                matched_route = mr->route;
                rp = std::move(mr->params);
                if (parsed_method.has_value() &&
                    rp.inline_count <= 1U && rp.named.empty() &&
                    rp.wildcard.empty() && path.size() <= self->cached_path.size())
                {
                    bool can_cache = true;
                    const char* pkey = nullptr;
                    std::uint8_t pkey_len = 0U;
                    std::uint8_t pval_off = 0U;
                    std::uint8_t pval_len = 0U;
                    if (rp.inline_count == 1U)
                    {
                        const auto k = rp.inline_named[0].key;
                        const auto v = rp.inline_named[0].value;
                        if (k.size() > 255U || v.data() < path.data() ||
                            (v.data() + v.size()) > (path.data() + path.size()))
                        {
                            can_cache = false;
                        }
                        else
                        {
                            pkey = k.data();
                            pkey_len = static_cast<std::uint8_t>(k.size());
                            pval_off = static_cast<std::uint8_t>(v.data() - path.data());
                            pval_len = static_cast<std::uint8_t>(v.size());
                        }
                    }
                    if (can_cache)
                    {
                        self->cached_route = matched_route;
                        self->cached_matched = rp.matched;
                        self->cached_method = static_cast<std::uint8_t>(*parsed_method);
                        self->cached_path_len = static_cast<std::uint8_t>(path.size());
                        std::memcpy(self->cached_path.data(), path.data(), path.size());
                        self->cached_param_key = pkey;
                        self->cached_param_key_len = pkey_len;
                        self->cached_param_val_off = pval_off;
                        self->cached_param_val_len = pval_len;
                    }
                }
            }
        }

        if (!matched_route || matched_route->request_stream ||
            (!matched_route->prepared && !matched_route->sync_handler))
        {
            std::string copy(raw_data, raw_len);
            self->buffers.release(bid);
            self->begin_handoff(std::move(copy));
            return;
        }

        tl_resp.reset(status::ok, tl_parser.version());
        if (self->owner.response_headers_.emit_server)
            tl_resp.set_header("Server", "cnetmod");
        if (self->owner.response_headers_.emit_date)
            tl_resp.set_cached_date_header(self->owner.date_cache_.get());

        if (matched_route->prepared)
        {
            tl_resp.set_prepared(*matched_route->prepared);
        }
        else
        {
            thread_local std::optional<request_context::connection_upgrade_state> tl_upgrade_out;
            upgraded_stream_ops fast_stream_out{};
            const auto inv = invoke_sync_route(
                self, matched_route, tl_parser, tl_resp, rp,
                fast_stream_out, tl_upgrade_out);
            if (inv != sync_invoke_result::ok) [[unlikely]]
            {
                if (inv == sync_invoke_result::fast_upgrade)
                    complete_fast_upgrade(self, tl_resp, tl_out, bid, more, fast_stream_out);
                else if (inv == sync_invoke_result::coro_upgrade)
                    complete_coro_upgrade(self, tl_resp, tl_out, bid, tl_upgrade_out);
                else
                {
                    self->buffers.release(bid);
                    self->begin_close();
                }
                return;
            }
        }

        if (tl_resp.body_source() || tl_resp.is_streamed() ||
            (!tl_resp.has_content_length() && !tl_resp.body().empty() &&
             tl_parser.version() == http_version::http_1_1)) [[unlikely]]
        {
            std::string copy(raw_data, raw_len);
            self->buffers.release(bid);
            self->begin_handoff(std::move(copy));
            return;
        }

        const bool keep_alive = (tl_parser.version() == http_version::http_1_1) &&
            (tl_parser.connection_header() != "close");
        const auto delay_ns = tl_resp.response_delay_ns();

        if (delay_ns == 0U && tl_resp.borrowed_body().size() >= 512U) [[unlikely]]
        {
            send_borrowed_gather(self, tl_resp, tl_out, bid, false, more, keep_alive, false);
            return;
        }

        tl_out.clear();
        tl_resp.append_serialized_to(tl_out);

        if (delay_ns > 0U) [[unlikely]]
        {
            if (self->arm_delay_timer(delay_ns, tl_out, keep_alive))
            {
                self->buffers.release(bid);
                tl_out.clear();
                if (!more)
                    (void)self->arm_recv();
                return;
            }
            std::string copy(raw_data, raw_len);
            self->buffers.release(bid);
            tl_out.clear();
            self->begin_handoff(std::move(copy));
            return;
        }
        self->buffers.release(bid);

        if (!tl_out.empty()) [[likely]]
        {
#ifdef IOSQE_CQE_SKIP_SUCCESS
            if (keep_alive &&
                self->try_queue_small_send(tl_out.data(), tl_out.size())) [[likely]]
            {
                tl_out.clear();
                if (!more && !self->arm_recv()) [[unlikely]]
                    self->begin_handoff({});
                return;
            }
#endif
            const int fd = static_cast<int>(self->client.native_handle());
            std::size_t sent_now = 0U;
            for (;;)
            {
                const ssize_t n = ::send(fd, tl_out.data(), tl_out.size(),
                    MSG_DONTWAIT | MSG_NOSIGNAL);
                if (n >= 0)
                {
                    sent_now = static_cast<std::size_t>(n);
                    break;
                }
                if (errno == EINTR)
                    continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK)
                    break;
                self->begin_close();
                return;
            }
            if (sent_now < tl_out.size())
            {
                std::string rem(tl_out.data() + sent_now, tl_out.size() - sent_now);
                tl_out.clear();
                self->begin_handoff({}, std::move(rem));
                return;
            }
            tl_out.clear();
        }

        if (!keep_alive)
        {
            self->begin_close();
            return;
        }
        if (!more && !self->arm_recv())
            self->begin_handoff({});
    }
};

auto server::try_admit_fast_h1(io_context& owner, socket& client,
    void* buffer_ring) -> bool
{
    if (!buffer_ring || !middlewares_.empty())
        return false;
#ifdef CNETMOD_HAS_SSL
    if (ssl_ctx_)
        return false;
#endif
    auto* fc = new h1_fast_conn(*this,
        static_cast<io_uring_context&>(owner),
        *static_cast<io_uring_buffer_ring*>(buffer_ring),
        std::move(client));
    fc->start();
    return true;
}

void server::abort_fast_h1_shard(std::size_t shard_index) noexcept
{
    auto& shard = connection_shards_[shard_index];
    for (auto* fc = shard.fast_head; fc; fc = fc->next)
    {
        fc->closing.store(true, std::memory_order_release);
        fc->client.shutdown_both();
    }
}

#else

auto server::try_admit_fast_h1(io_context& /*owner*/, socket& /*client*/,
    void* /*buffer_ring*/) -> bool
{
    return false;
}

void server::abort_fast_h1_shard(std::size_t /*shard_index*/) noexcept {}

#endif

} // namespace cnetmod::http
