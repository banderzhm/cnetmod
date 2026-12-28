module;

#include <cnetmod/config.hpp>

#include <openssl/rand.h>

module cnetmod.protocol.quic;

import std;

#ifdef CNETMOD_HAS_SSL
    #ifdef CNETMOD_ENABLE_QUIC

import :connection;
import :crypto;
import :stream;
import cnetmod.core.error;
import cnetmod.coro.mutex;
import cnetmod.coro.channel;
import cnetmod.io.io_context;
import :write_queue;
import cnetmod.protocol.quic.send_pipeline;
import :recovery;

namespace cnetmod::quic {

void retired_stream_history::insert(stream_id id, final_sizes sizes)
{
    auto& ranges = ranges_[id & 3U];
    const auto sequence = id / 4U;
    const auto remember_sizes = [this, id, sizes]
    {
        if (!recent_)
            recent_ = std::make_unique<std::array<final_size_slot, final_size_capacity>>();
        static_assert((final_size_capacity & (final_size_capacity - 1U)) == 0U);
        const auto slot_idx = static_cast<std::size_t>((id >> 2U) ^ (id & 3U)) &
            (final_size_capacity - 1U);
        auto& slot = (*recent_)[slot_idx];
        if (!slot.used)
        {
            slot.used = true;
            ++recent_count_;
        }
        slot.id = id;
        slot.sizes = sizes;
    };

    // Request streams normally retire in increasing ID order (or filling a
    // 1-gap right behind ranges[0].high). Handle both in O(1) without calling
    // lower_bound.
    if (!ranges.empty())
    {
        if (sequence > ranges.back().high)
        {
            if (ranges.back().high + 1U == sequence)
                ranges.back().high = sequence;
            else
                ranges.push_back({sequence, sequence});
            remember_sizes();
            return;
        }
        if (sequence == ranges.front().high + 1U)
        {
            ranges.front().high = sequence;
            if (ranges.size() > 1U && sequence + 1U == ranges[1].low)
            {
                ranges.front().high = ranges[1].high;
                ranges.erase(ranges.begin() + 1);
            }
            remember_sizes();
            return;
        }
    }
    const auto next = std::lower_bound(ranges.begin(), ranges.end(), sequence,
        [](const closed_stream_range& range, std::uint64_t value)
        { return range.low < value; });
    const auto index = static_cast<std::size_t>(next - ranges.begin());

    if (index < ranges.size() && ranges[index].low == sequence)
        return;
    if (index != 0U && ranges[index - 1U].high >= sequence)
        return;

    const auto joins_previous = index != 0U &&
        ranges[index - 1U].high + 1U == sequence;
    const auto joins_next = index < ranges.size() &&
        sequence + 1U == ranges[index].low;
    if (joins_previous)
    {
        auto& previous = ranges[index - 1U];
        previous.high = sequence;
        if (joins_next)
        {
            previous.high = ranges[index].high;
            ranges.erase(ranges.begin() + static_cast<std::ptrdiff_t>(index));
        }
    }
    else if (joins_next)
    {
        ranges[index].low = sequence;
    }
    else
    {
        ranges.insert(ranges.begin() + static_cast<std::ptrdiff_t>(index),
            closed_stream_range{sequence, sequence});
    }

    remember_sizes();
}

auto retired_stream_history::contains(stream_id id) const -> bool
{
    const auto& ranges = ranges_[id & 3U];
    if (ranges.empty())
        return false;
    const auto sequence = id / 4U;
    if (ranges.size() == 1U)
        return sequence >= ranges[0].low && sequence <= ranges[0].high;
    const auto next = std::upper_bound(ranges.begin(), ranges.end(), sequence,
        [](std::uint64_t value, const closed_stream_range& range)
        { return value < range.low; });
    return next != ranges.begin() && std::prev(next)->high >= sequence;
}

auto retired_stream_history::find_final_sizes(stream_id id) const
    -> std::optional<final_sizes>
{
    if (!recent_)
        return std::nullopt;
    const auto slot_idx = static_cast<std::size_t>((id >> 2U) ^ (id & 3U)) &
        (final_size_capacity - 1U);
    const auto& slot = (*recent_)[slot_idx];
    return slot.used && slot.id == id ? std::optional{slot.sizes} : std::nullopt;
}

auto retired_stream_history::range_count() const -> std::size_t
{
    std::size_t result{};
    for (const auto& ranges : ranges_)
        result += ranges.size();
    return result;
}

auto retired_stream_history::final_size_count() const -> std::size_t
{
    return recent_count_;
}


#include "quic_connection_impl.inc"

quic_connection::quic_connection(io_context& ctx, udp::udp_socket&& sock,
    endpoint peer, quic_role role, quic_config config)
    : impl_(std::make_unique<quic_connection_impl>(ctx, std::move(sock),
          std::move(peer), role, config))
{
}

quic_connection::quic_connection(io_context& ctx, udp::udp_socket& shared_socket,
    endpoint peer, quic_role role, ssl_context& tls_context, quic_config config)
    : impl_(std::make_unique<quic_connection_impl>(ctx, ctx, shared_socket,
          std::move(peer), role, config, tls_context))
{
}

quic_connection::quic_connection(io_context& ctx, io_context& socket_context,
    udp::udp_socket& shared_socket, endpoint peer, quic_role role,
    ssl_context& tls_context, quic_config config)
    : impl_(std::make_unique<quic_connection_impl>(ctx, socket_context,
          shared_socket, std::move(peer), role, config, tls_context))
{
}

quic_connection::quic_connection(io_context& ctx, udp::udp_socket&& sock,
    endpoint peer, quic_role role, ssl_context& tls_context, quic_config config)
    : impl_(std::make_unique<quic_connection_impl>(ctx, std::move(sock),
          std::move(peer), role, config, std::addressof(tls_context)))
{
}

quic_connection::~quic_connection() = default;

auto quic_connection::send_datagram(std::span<const std::byte> datagram,
    const endpoint& destination, udp::udp_socket* path_socket)
    -> task<std::expected<std::size_t, std::error_code>>
{
    co_await impl_->socket_send_mutex.lock();
    async_lock_guard send_guard{impl_->socket_send_mutex, std::adopt_lock};
    auto& selected_socket = path_socket ? *path_socket : *impl_->socket;
    auto& selected_context = path_socket ? path_socket->context() : impl_->socket_context;
    const bool switch_context =
        std::addressof(impl_->ctx) != std::addressof(selected_context);
#ifdef CNETMOD_HAS_IOCP
    if (switch_context)
        co_return co_await async_sendto_on(selected_context, impl_->ctx,
            selected_socket.native_socket(), const_buffer{datagram.data(), datagram.size()},
            destination, impl_->send_cancel_token);
#endif
    if (switch_context)
        co_await post_awaitable{selected_context};

    auto sent = co_await async_sendto(selected_context,
        selected_socket.native_socket(),
        const_buffer{datagram.data(), datagram.size()}, destination, impl_->send_cancel_token);

    if (switch_context)
        co_await post_awaitable{impl_->ctx};
    co_return sent;
}

auto quic_connection::send_datagram_batch(
    std::span<const udp_send_datagram> datagrams)
    -> task<std::expected<std::size_t, std::error_code>>
{
    if (datagrams.empty())
        co_return std::size_t{};

    // Batch submission is deliberately limited to the connection's primary
    // socket. A Multipath path may be application-owned and have a different
    // executor; retaining the single-datagram path there avoids crossing an
    // executor with borrowed packet buffers.
    co_await impl_->socket_send_mutex.lock();
    async_lock_guard send_guard{impl_->socket_send_mutex, std::adopt_lock};

    const bool switch_context = std::addressof(impl_->ctx) != std::addressof(impl_->socket_context);
#ifdef CNETMOD_HAS_IOCP
    if (switch_context)
    {
        std::size_t submitted{};
        for (const auto& datagram : datagrams)
        {
            const auto sent = co_await async_sendto_on(impl_->socket_context, impl_->ctx,
                impl_->socket->native_socket(), datagram.bytes, datagram.peer, impl_->send_cancel_token);
            if (!sent)
                co_return std::unexpected(sent.error());
            ++submitted;
        }
        co_return submitted;
    }
#endif
    if (switch_context)
        co_await post_awaitable{impl_->socket_context};
    std::expected<std::size_t, std::error_code> result{std::size_t{}};
    std::size_t submitted{};
    while (submitted != datagrams.size())
    {
#ifdef CNETMOD_HAS_IO_URING
        auto accepted = impl_->config.enable_udp_segmentation_offload
            ? co_await async_sendto_segmented_batch(impl_->socket_context,
                  impl_->socket->native_socket(), datagrams.subspan(submitted),
                  impl_->send_cancel_token)
            : co_await async_sendto_batch(impl_->socket_context,
                  impl_->socket->native_socket(), datagrams.subspan(submitted),
                  impl_->send_cancel_token);
#else
        auto accepted = co_await async_sendto_batch(impl_->socket_context,
            impl_->socket->native_socket(), datagrams.subspan(submitted), impl_->send_cancel_token);
#endif
        if (!accepted || *accepted == 0U)
        {
            result = std::unexpected(!accepted ? accepted.error()
                : std::make_error_code(std::errc::operation_would_block));
            break;
        }
        submitted += *accepted;
    }
    if (switch_context)
        co_await post_awaitable{impl_->ctx};
    if (!result)
        co_return std::unexpected(result.error());
    co_return submitted;
}

auto quic_connection::async_stop_io() -> task<void>
{
    // Every platform adapter marshals cancellation to its own queue (or uses
    // thread-safe CancelIoEx). Do not retain an application path's old raw
    // context pointer after its last operation has completed.
    impl_->send_cancel_token.request_cancel();
    impl_->send_cancel_token.dispatch_cancel();
    // Cancellation is a request. Borrowed packet storage remains alive until
    // the original SENDMSG/IOCP completion releases the unique send owner.
    co_await impl_->socket_send_mutex.lock();
    impl_->socket_send_mutex.unlock();
}

auto quic_connection::set_resumption_ticket(const session_ticket& ticket)
    -> std::expected<void, std::error_code>
{
    if (impl_->connection_role != quic_role::client ||
        impl_->connection_state != connection_state::idle)
    {
        return std::unexpected(std::make_error_code(std::errc::operation_not_permitted));
    }
    return impl_->tls->set_resumption_ticket(ticket);
}

auto quic_connection::enable_early_data() -> std::expected<void, std::error_code>
{
    if (impl_->connection_role != quic_role::client ||
        impl_->connection_state != connection_state::idle)
    {
        return std::unexpected(std::make_error_code(std::errc::operation_not_permitted));
    }
    impl_->tls->enable_early_data(true);
    return {};
}

auto quic_connection::take_resumption_ticket()
    -> std::expected<session_ticket, std::error_code>
{
    return impl_->tls->take_resumption_ticket();
}

auto quic_connection::early_data_status() const noexcept -> early_data_state
{
    if (impl_->early_data_rejected_observed)
        return early_data_state::rejected;
    return impl_->tls->early_data_status();
}

auto quic_connection::early_data_write_ready() const noexcept -> bool
{
    return impl_->connection_role == quic_role::client && impl_->tls &&
        impl_->tls->early_data_status() == early_data_state::pending &&
        impl_->tls->write_keys(encryption_level::early_data) != nullptr;
}

auto quic_connection::initiate_key_update()
    -> std::expected<void, std::error_code>
{
    if (impl_->connection_state != connection_state::connected || !impl_->tls)
        return std::unexpected(std::make_error_code(std::errc::not_connected));
    return impl_->tls->initiate_key_update();
}

auto quic_connection::run() -> task<std::expected<void, std::error_code>>
{
    auto result = co_await do_run();

    if (!result && !is_closed())
        close_transport(result.error());
    co_return result;
}

auto quic_connection::process_datagram(std::span<const std::byte> datagram,
    const endpoint& sender) -> task<std::expected<void, std::error_code>>
{
    co_await impl_->receive_mutex.lock();
    // Declared before the guard so it runs after the unlock on every exit.
    struct deferred_wakeups
    {
        quic_connection_impl& state;
        ~deferred_wakeups() { state.resume_deferred_stream_wakeups(); }
    } wakeups{*impl_};
    quic_connection_impl::listener_state_guard receive_guard{*this, *impl_};
    if (impl_->connection_state == connection_state::draining)
    {
        if (impl_->draining_deadline && std::chrono::steady_clock::now() >= *impl_->draining_deadline)
        {
            close_transport(std::make_error_code(std::errc::not_connected));
        }
        // RFC 9000 §10.2: discard all packets while draining.  This must not
        // produce a response (including CONNECTION_CLOSE) to the peer.
        co_return {};
    }
    if (is_closed())
        co_return std::unexpected(std::make_error_code(std::errc::not_connected));
    impl_->defer_stream_wakeups = true;
    auto processed = co_await process_packet(datagram, sender);
    impl_->defer_stream_wakeups = false;
    if (!processed)
        co_return std::unexpected(processed.error());
    schedule_idle_timeout();
    // Do not write from the packet-processing call chain.  In a shared-socket
    // server this coroutine is the listener's receive path; awaiting pacing
    // or UDP writability here leaves no receive posted and can deadlock the
    // connection under sustained multiplexed load.  Stream producers and the
    // listener timer drive the connection-level writer after parsing returns.
    if (!impl_->encoded_send_frames.empty() || impl_->has_prioritized_stream_frames() ||
        !impl_->unreliable_send_frames.empty() || impl_->path_with_pending_ack())
        impl_->send_flush_requested.store(true, std::memory_order_release);
    co_return {};
}

auto quic_connection::begin_receive_batch() noexcept -> bool
{
    return !std::exchange(impl_->receive_batch_active, true);
}

auto quic_connection::finish_receive_batch() -> task<void>
{
    if (!std::exchange(impl_->receive_batch_active, false))
        co_return;
    co_await flush_after_direct_write();
}

auto quic_connection::async_poll_timers() -> task<void>
{
    co_await impl_->receive_mutex.lock();
    quic_connection_impl::listener_state_guard receive_guard{*this, *impl_};
    // The shared listener consumes this connection's scheduled entry before
    // invoking timer polling. Force the recomputed deadline to be published
    // even when it happens to equal the value that just fired.
    impl_->published_timer_deadline.reset();
    if (is_closed())
        co_return;

    const auto now = std::chrono::steady_clock::now();

    impl_->retire_expired_abandoned_paths(now);
    if (impl_->schedule_due_path_mtu_probes(now))
        impl_->send_flush_requested.store(true, std::memory_order_release);

    if (impl_->connection_state == connection_state::draining)
    {
        if (impl_->draining_deadline && now >= *impl_->draining_deadline)
        {
            close_transport(std::make_error_code(std::errc::not_connected));
        }
        co_return;
    }
    if (impl_->idle_deadline && now >= *impl_->idle_deadline)
    {
        handle_idle_timeout();
        co_return;
    }

    const auto handshake_pto = impl_->recovery.next_pto_deadline();
    const auto application_pto = impl_->earliest_application_pto();
    const bool pto_due = !impl_->queued_protocol_error && ((handshake_pto && handshake_pto->first <= now) ||
        (application_pto && std::get<1>(*application_pto) <= now));
    const bool flush_requested =
        impl_->send_flush_requested.load(std::memory_order_acquire) ||
        !impl_->encoded_send_frames.empty() || impl_->has_prioritized_stream_frames() ||
        impl_->path_with_pending_ack().has_value() ||
        impl_->path_with_pending_mtu_probe().has_value();
    // Packet state above belongs to the receive serial domain.  UDP sending
    // may suspend on pacing or socket writability, so it must run after that
    // domain is released; otherwise the timer can stall all incoming packets.
    receive_guard.unlock_and_notify();
    if (pto_due)
    {
        const auto probed = co_await handle_pto();
        if (!probed)
        {
            close_transport(probed.error());
            co_return;
        }
    }
    if (flush_requested)
        co_await flush_send_queue();
}

auto quic_connection::set_timer_deadline_observer(std::function<void(
    std::optional<std::chrono::steady_clock::time_point>)> observer) -> void
{
    impl_->timer_deadline_observer = std::move(observer);
}

auto quic_connection::next_timer_deadline() const
    -> std::optional<std::chrono::steady_clock::time_point>
{
    if (is_closed())
        return std::nullopt;

    const auto now = std::chrono::steady_clock::now();
    std::optional<time_point> earliest;
    const auto consider = [&earliest](std::optional<time_point> deadline)
    {
        if (deadline && (!earliest || *deadline < *earliest))
            earliest = *deadline;
    };
    if (impl_->connection_state == connection_state::draining)
    {
        consider(impl_->draining_deadline);
        return earliest;
    }
    consider(impl_->idle_deadline);
    consider(impl_->earliest_abandonment_deadline());
    consider(impl_->earliest_path_mtu_probe_deadline());
    if (const auto pto = impl_->recovery.next_pto_deadline())
        consider(pto->first);
    if (const auto pto = impl_->earliest_application_pto())
        consider(std::get<1>(*pto));

    // A producer or packet-processing pass publishes this edge when fresh
    // work can be attempted immediately. Frames left queued after a flush are
    // congestion-blocked; scheduling them at `now` spins the listener timer
    // until an ACK arrives. Their recovery PTO is already considered above,
    // and processing that ACK publishes a new flush edge.
    if (impl_->can_start_requested_flush())
        consider(now);
    return earliest;
}

auto quic_connection::do_run() -> task<std::expected<void, std::error_code>>
{
    if (!impl_->socket->is_open())
        co_return std::unexpected(std::make_error_code(std::errc::bad_file_descriptor));

    if (impl_->connection_state == connection_state::idle)
    {
        impl_->connection_state = connection_state::handshaking;
        if (impl_->connection_role == quic_role::client)
        {
            auto configured = impl_->tls->configure_initial_source_connection_id(
                *impl_->local_connection_id);
            if (!configured)
                co_return std::unexpected(configured.error());
        }
        auto handshake = impl_->tls->do_handshake();
        if (!handshake)
            co_return std::unexpected(handshake.error());
        if (impl_->connection_role == quic_role::client)
        {
            auto sent = co_await send_initial_packets();
            if (!sent)
                co_return std::unexpected(sent.error());
            if (*sent == 0U)
                co_return std::unexpected(std::make_error_code(std::errc::protocol_error));
            // BoringSSL installs the client early-write secret while creating
            // the Initial flight.  Send queued replay-safe application bytes
            // only after that secret exists, in their own 0-RTT long packet.
            const auto early_sent = co_await pack_and_send_packets();
            if (!early_sent)
                co_return std::unexpected(early_sent.error());
        }
        schedule_idle_timeout();
    }

    while (!is_closed())
    {
        auto datagram = co_await recv_datagram();
        if (!datagram)
        {
            if (is_closed())
                break;
            if (datagram.error() == std::make_error_code(std::errc::operation_canceled))
            {
                if (impl_->send_flush_requested.load(std::memory_order_acquire))
                    co_await async_poll_timers();
                continue;
            }
            if (datagram.error() == std::make_error_code(std::errc::timed_out))
            {
                // A receive deadline can be an abandonment grace deadline,
                // not only a PTO.  Run the complete timer path so expired
                // Path ID state is retired instead of spinning on the same
                // already-past deadline.
                co_await async_poll_timers();
                continue;
            }
            if (is_nonfatal_udp_path_error(datagram.error()))
            {
                // ICMP errors are asynchronous UDP path feedback. Preserve
                // the connection and let normal PTO/path-validation state
                // decide whether this path eventually fails.
                continue;
            }
            co_return std::unexpected(datagram.error());
        }

        co_await impl_->receive_mutex.lock();
        async_lock_guard receive_guard{impl_->receive_mutex, std::adopt_lock};
        auto processed = co_await process_packet(datagram->bytes, datagram->sender);
        if (!processed)
        {

            co_return std::unexpected(processed.error());
        }

        schedule_idle_timeout();

        const bool flush_requested = !impl_->encoded_send_frames.empty() ||
            !impl_->early_data_send_frames.empty() ||
            impl_->has_prioritized_stream_frames() ||
            (impl_->connection_role == quic_role::server &&
                impl_->tls->has_pending_handshake_data(encryption_level::application)) ||
            impl_->path_with_pending_ack().has_value();
        receive_guard.release();
        impl_->receive_mutex.unlock();
        if (flush_requested)
            co_await flush_send_queue();
    }

    co_return {};
}

auto quic_connection::recv_datagram()
    -> task<std::expected<received_datagram, std::error_code>>
{
    auto& storage = impl_->receive_storage;
    endpoint sender;
    if (!impl_->receive_wait_token)
        impl_->receive_wait_token = std::make_shared<cancel_token>();
    auto& token = *impl_->receive_wait_token;
    // `with_timeout` has fully joined its operation and timer before this
    // function resumes, so the previous IOCP/epoll cancellation registration
    // is no longer live here.
    token.reset();
    (void)impl_->receive_rearm_requested.exchange(false,
        std::memory_order_acq_rel);
    auto pto = impl_->recovery.next_pto_deadline();
    if (const auto application_pto = impl_->earliest_application_pto();
        application_pto && (!pto || std::get<1>(*application_pto) < pto->first))
        pto = std::pair{std::get<1>(*application_pto), std::get<2>(*application_pto)};
    std::expected<std::size_t, std::error_code> received;
    std::optional<time_point> deadline;
    if (pto)
        deadline = pto->first;
    if (impl_->idle_deadline && (!deadline || *impl_->idle_deadline < *deadline))
        deadline = impl_->idle_deadline;
    if (const auto abandoned = impl_->earliest_abandonment_deadline();
        abandoned && (!deadline || *abandoned < *deadline))
        deadline = abandoned;
    if (const auto path_mtu_probe = impl_->earliest_path_mtu_probe_deadline();
        path_mtu_probe && (!deadline || *path_mtu_probe < *deadline))
        deadline = path_mtu_probe;
    if (impl_->can_start_requested_flush())
        deadline = std::chrono::steady_clock::now();
    if (deadline)
    {
        const auto now = std::chrono::steady_clock::now();
        const auto timeout = *deadline > now ? *deadline - now
                                             : std::chrono::steady_clock::duration::zero();
        received = co_await with_timeout(impl_->ctx, timeout,
            async_recvfrom(impl_->ctx, impl_->socket->native_socket(),
                mutable_buffer{storage.data(), storage.size()}, sender, token),
            token);
        if (!received && token.is_cancelled())
        {
            const auto cancellation = token.reason();
            const bool rearm = impl_->receive_rearm_requested.exchange(false,
                std::memory_order_acq_rel);
            token.reset();
            if (rearm && cancellation == cancellation_reason::caller_cancelled)
            {
                co_return std::unexpected(
                    std::make_error_code(std::errc::operation_canceled));
            }
            if (impl_->idle_deadline && std::chrono::steady_clock::now() >= *impl_->idle_deadline)
                handle_idle_timeout();
            co_return std::unexpected(std::make_error_code(std::errc::timed_out));
        }
    }
    else
    {
        received = co_await async_recvfrom(impl_->ctx, impl_->socket->native_socket(),
            mutable_buffer{storage.data(), storage.size()}, sender, token);
        if (!received && token.is_cancelled())
        {
            const bool rearm = impl_->receive_rearm_requested.exchange(false,
                std::memory_order_acq_rel);
            token.reset();
            if (rearm)
            {
                co_return std::unexpected(
                    std::make_error_code(std::errc::operation_canceled));
            }
            co_return std::unexpected(std::make_error_code(std::errc::operation_canceled));
        }
    }
    if (!received)
    {
        token.reset();
        co_return std::unexpected(received.error());
    }

    token.reset();

    co_return received_datagram{
        std::span<const std::byte>{storage.data(), *received}, std::move(sender)};
}

auto quic_connection::process_packet(std::span<const std::byte> packet,
    const endpoint& sender)
    -> task<std::expected<void, std::error_code>>
{
    (void)sender; // path validation consumes sender in the next transport layer step
    if (packet.empty())
        co_return std::unexpected(std::make_error_code(std::errc::protocol_error));
    const auto first = std::to_integer<std::uint8_t>(packet.front());
    // Only long-header packets can be coalesced before another packet. A
    // short-header packet always consumes the remainder of its UDP datagram
    // (RFC 9000 section 12.2), so bypass the splitter and its packet-vector
    // allocation on the established-connection hot path.
    if ((first & 0x80U) != 0U)
    {
        auto coalesced = split_coalesced_packets(packet);
        if (!coalesced)
            co_return std::unexpected(coalesced.error());
        const bool packet_boundary_changed = coalesced->packets.size() != 1U ||
            coalesced->packets.front().data() != packet.data() ||
            coalesced->packets.front().size() != packet.size();
        if (packet_boundary_changed)
        {
            for (const auto individual : coalesced->packets)
            {
                auto processed = co_await process_packet(individual, sender);
                if (!processed)
                    co_return std::unexpected(processed.error());
            }
            co_return {};
        }
    }

    if ((first & 0x80U) != 0U)
    {
        auto header = decode_long_header(packet);
        if (!header)
            co_return std::unexpected(header.error());
        if (header->type == packet_type::version_negotiation)
        {
            if (impl_->connection_role != quic_role::client || impl_->retry_received ||
                !impl_->local_connection_id || !impl_->original_destination_id ||
                header->dcid != *impl_->local_connection_id ||
                header->scid != *impl_->original_destination_id ||
                header->payload.empty() || header->payload.size() % 4 != 0)
                co_return std::unexpected(make_error_code(quic_errc::protocol_violation));

            bool includes_current = false;
            bool supports_v2 = false;
            for (std::size_t offset = 0; offset < header->payload.size(); offset += 4)
            {
                const auto offered = (std::to_integer<std::uint32_t>(header->payload[offset]) << 24) |
                    (std::to_integer<std::uint32_t>(header->payload[offset + 1]) << 16) |
                    (std::to_integer<std::uint32_t>(header->payload[offset + 2]) << 8) |
                    std::to_integer<std::uint32_t>(header->payload[offset + 3]);
                includes_current = includes_current ||
                    offered == static_cast<std::uint32_t>(impl_->version);
                supports_v2 = supports_v2 || offered == quic_version_v2;
            }
            // A VN that advertises the version we selected is spoofable and
            // must be ignored (RFC 9000 §6.1); do not downgrade.
            if (includes_current)
                co_return {};
            if (!supports_v2 || impl_->version == quic_version::v2)
                co_return std::unexpected(make_error_code(quic_errc::protocol_violation));

            impl_->version = quic_version::v2;
            impl_->retry_token.clear();
            impl_->initial_destination_id = *impl_->original_destination_id;
            auto keys = derive_initial_keys(impl_->version, *impl_->initial_destination_id);
            if (!keys)
                co_return std::unexpected(keys.error());
            impl_->initial_keys = std::move(*keys);
            auto& pending = impl_->retransmit_crypto_frames[level_index(encryption_level::initial)];
            for (auto& frame : impl_->recovery.take_outstanding_frames(pn_space::initial))
                pending.push_back(frame.release_owned_bytes());
            impl_->recovery.discard_packet_number_space(pn_space::initial);
            impl_->next_send_packet_number[level_index(encryption_level::initial)] = 0;
            auto sent = co_await send_initial_packets();
            if (!sent)
                co_return std::unexpected(sent.error());
            if (*sent == 0U)
                co_return std::unexpected(std::make_error_code(std::errc::protocol_error));
            co_return {};
        }
        if (header->type == packet_type::retry)
        {
            if (impl_->connection_role != quic_role::client ||
                !impl_->original_destination_id || header->scid.empty())
                co_return std::unexpected(make_error_code(quic_errc::protocol_violation));
            // RFC 9000 §17.2.5: a client accepts at most one Retry. A
            // fragmented first flight can make a stateless server answer each
            // tokenless Initial fragment; every response after the first is
            // stale and must not replace the validated Retry SCID/token.
            if (impl_->retry_received ||
                impl_->largest_received_packet_number[level_index(encryption_level::initial)] ||
                impl_->largest_received_packet_number[level_index(encryption_level::handshake)])
                co_return {};
            auto verified = validate_retry_integrity_tag(impl_->version,
                *impl_->original_destination_id, packet);
            if (!verified)
            {

                co_return std::unexpected(verified.error());
            }

            // RFC 9000 §17.2.5: the Retry SCID becomes the DCID of the next
            // client Initial; its opaque token is copied verbatim.
            impl_->retry_token.assign(header->token.begin(), header->token.end());
            impl_->peer_connection_id = header->scid;
            impl_->initial_destination_id = header->scid;
            auto keys = derive_initial_keys(impl_->version, header->scid);
            if (!keys)
                co_return std::unexpected(keys.error());
            impl_->initial_keys = std::move(*keys);
            impl_->largest_received_packet_number[level_index(encryption_level::initial)].reset();
            auto& pending = impl_->retransmit_crypto_frames[level_index(encryption_level::initial)];
            for (auto& frame : impl_->recovery.take_outstanding_frames(pn_space::initial))
                pending.push_back(frame.release_owned_bytes());
            impl_->recovery.discard_packet_number_space(pn_space::initial);
            impl_->retry_received = true;
            // Retry changes the DCID, not packet numbers. Recover the early
            // packets the stateless server could not accept with the old CID.
            auto early = impl_->application_paths.at(0U)->recovery.take_early_data_frames();
            auto queued = impl_->stream_scheduler.take_early_data();
            std::erase_if(impl_->encoded_send_frames, [&](auto& frame)
                {
                    if (!frame.is_early_data())
                        return false;
                    queued.push_back(std::move(frame));
                    return true;
                });
            for (auto& frame : queued)
                if (std::ranges::find(early, frame) == early.end())
                    early.push_back(std::move(frame));
            for (auto frame = early.rbegin(); frame != early.rend(); ++frame)
                impl_->early_data_send_frames.push_front(frame->release_owned_bytes());
            auto sent = co_await send_initial_packets();
            if (!sent)
                co_return std::unexpected(sent.error());
            if (*sent == 0U)
                co_return std::unexpected(std::make_error_code(std::errc::protocol_error));
            co_return {};
        }
        // RFC 9001 §4.9 requires Initial keys to be discarded after the TLS
        // handshake completes. A delayed Initial is then only a duplicate
        // UDP datagram. In particular, a server must not derive a new Initial
        // key set from it: doing so would feed stale CRYPTO data back into a
        // completed BoringSSL state machine and can turn a legitimate 0-RTT
        // replay rejection into a connection-fatal protocol error.
        if (header->type == packet_type::initial &&
            impl_->tls->is_handshake_complete() && !impl_->initial_keys)
            co_return {};
        if (header->type == packet_type::initial &&
            impl_->connection_role == quic_role::client)
        {
            // The server's SCID becomes the destination CID for all client
            // packets after the first Initial (RFC 9000 §7.2).
            impl_->peer_connection_id = header->scid;
            if (!impl_->initial_keys)
                co_return {};
        }
        if (header->type == packet_type::initial &&
            impl_->connection_role == quic_role::server && !impl_->initial_keys)
        {
            // The server derives Initial protection from the client's DCID,
            // exactly as specified by RFC 9001 §5.2.
            const auto peer_version = static_cast<quic_version>(header->version);
            auto keys = derive_initial_keys(peer_version, header->dcid);
            if (!keys)
                co_return std::unexpected(keys.error());
            impl_->version = peer_version;
            impl_->initial_destination_id = header->dcid;
            impl_->initial_keys = std::move(*keys);
            impl_->peer_connection_id = header->scid;
            if (!impl_->local_connection_id)
            {
                std::array<std::byte, 8> local_cid_bytes{};
                std::random_device random;
                for (auto& byte : local_cid_bytes)
                    byte = static_cast<std::byte>(random() & 0xffU);
                impl_->local_connection_id = connection_id{local_cid_bytes.data(),
                    static_cast<std::uint8_t>(local_cid_bytes.size())};
                impl_->local_connection_ids.emplace(0U,
                    quic_connection_impl::local_cid_info{*impl_->local_connection_id, {}});
                impl_->local_cid_path_ids.emplace(*impl_->local_connection_id, 0U);
            }
            if (impl_->connection_role == quic_role::server)
            {
                auto configured = impl_->tls->configure_initial_source_connection_id(
                    *impl_->local_connection_id);
                if (!configured)
                    co_return std::unexpected(configured.error());
            }
        }
        if (header->type == packet_type::initial)
        {
            impl_->receiving_level = encryption_level::initial;
            // Locate the protected packet number using only fields that are
            // intentionally left visible in a long header.
            std::size_t offset = 1 + 4;
            if (offset >= packet.size())
                co_return std::unexpected(std::make_error_code(std::errc::bad_message));
            const auto dcid_length = std::to_integer<std::uint8_t>(packet[offset++]);
            offset += dcid_length;
            if (offset >= packet.size())
                co_return std::unexpected(std::make_error_code(std::errc::bad_message));
            const auto scid_length = std::to_integer<std::uint8_t>(packet[offset++]);
            offset += scid_length;
            auto token_length = decode_varint(packet.subspan(offset));
            if (!token_length)
                co_return std::unexpected(token_length.error());
            offset += token_length->second + static_cast<std::size_t>(token_length->first);
            auto payload_length = decode_varint(packet.subspan(offset));
            if (!payload_length)
                co_return std::unexpected(payload_length.error());
            offset += payload_length->second;
            if (!impl_->initial_keys || offset >= packet.size())
                co_return std::unexpected(std::make_error_code(std::errc::bad_message));

            std::vector<std::byte> wire(packet.begin(), packet.end());
            const auto& read_keys = impl_->connection_role == quic_role::client
                ? impl_->initial_keys->server
                : impl_->initial_keys->client;
            auto pn_length = unprotect_header(read_keys, wire, offset, true);
            if (!pn_length)
                co_return std::unexpected(pn_length.error());
            if (offset + *pn_length > wire.size())
                co_return std::unexpected(std::make_error_code(std::errc::bad_message));
            std::uint64_t truncated_packet_number{};
            for (std::size_t i = 0; i < *pn_length; ++i)
                truncated_packet_number = (truncated_packet_number << 8) |
                    std::to_integer<std::uint8_t>(wire[offset + i]);
            const auto level = encryption_level::initial;
            const auto packet_number = packet_number_decode(
                static_cast<std::uint32_t>(truncated_packet_number),
                static_cast<std::uint32_t>(*pn_length * 8),
                impl_->largest_received_packet_number[level_index(level)].value_or(0));
            auto plaintext = open_payload(read_keys,
                std::span<const std::byte>{wire}.subspan(offset + *pn_length),
                std::span<const std::byte>{wire}.first(offset + *pn_length), packet_number);
            if (!plaintext)
            {
                // RFC 9000 §5.2 / RFC 9001 §5.8: a packet that fails
                // authenticated decryption is indistinguishable from an
                // unrelated or delayed UDP datagram and must be discarded.
                // Treating it as a fatal driver error makes 0-RTT flaky: an
                // Initial/Handshake retransmission can arrive after packet
                // number/key state has advanced and otherwise tears down a
                // healthy connection with BoringSSL's BAD_DECRYPT.
                co_return {};
            }
            auto& largest = impl_->largest_received_packet_number[level_index(level)];
            if (!largest || packet_number > *largest)
                largest = packet_number;
            bool ack_eliciting = false;
            for (std::size_t frame_offset = 0; frame_offset < plaintext->size();)
            {
                // PADDING has no frame state and is legal at this encryption
                // level. Consume the run without constructing a variant and
                // two coroutine frames for every padding byte.
                while (frame_offset < plaintext->size() &&
                    (*plaintext)[frame_offset] == std::byte{})
                    ++frame_offset;
                if (frame_offset == plaintext->size())
                    break;
                auto frame = decode_frame(std::span<const std::byte>{*plaintext}.subspan(frame_offset));
                if (!frame || frame->second == 0)
                    co_return std::unexpected(frame ? std::make_error_code(std::errc::bad_message) : frame.error());
                ack_eliciting = ack_eliciting || is_ack_eliciting(frame->first);
                co_await process_frames(frame->first);

                frame_offset += frame->second;
            }
            if (ack_eliciting)
                record_ack_eliciting_packet(
                    impl_->received_ack_eliciting_packet_numbers[level_index(level)], packet_number);
            auto handshake = impl_->tls->do_handshake();
            if (!handshake)
                co_return std::unexpected(handshake.error());
            if (*handshake == handshake_result::early_data_rejected)
            {
                auto settled = impl_->settle_early_data_outcome();
                if (!settled)
                    co_return std::unexpected(settled.error());
            }
            if (impl_->tls->has_pending_handshake_data() ||
                !impl_->received_ack_eliciting_packet_numbers[level_index(encryption_level::initial)].empty())
            {
                auto initial_count = co_await send_initial_packets();
                if (!initial_count)
                    co_return std::unexpected(initial_count.error());
                auto handshake_count = co_await send_handshake_packets();
                if (!handshake_count)
                    co_return std::unexpected(handshake_count.error());
                if (*initial_count == 0U && *handshake_count == 0U)
                    co_return std::unexpected(std::make_error_code(std::errc::protocol_error));
            }
        }
        else if (header->type == packet_type::handshake)
        {
            // Handshake long headers omit the Initial token field.  Keys are
            // installed by BoringSSL after it processes the Initial flight.
            const auto* read_keys = impl_->tls->read_keys(encryption_level::handshake);
            if (!read_keys)
            {
                // UDP can deliver a Handshake packet before the Initial packet
                // that installs its read keys. RFC 9000 permits discarding a
                // packet whose keys are not available; loss recovery will
                // retransmit it. A post-handshake duplicate is discarded for
                // the same reason after the keys have been retired.
                co_return {};
            }
            std::size_t offset = 1 + 4;
            if (offset >= packet.size())
                co_return std::unexpected(std::make_error_code(std::errc::bad_message));
            const auto dcid_length = std::to_integer<std::uint8_t>(packet[offset++]);
            offset += dcid_length;
            if (offset >= packet.size())
                co_return std::unexpected(std::make_error_code(std::errc::bad_message));
            const auto scid_length = std::to_integer<std::uint8_t>(packet[offset++]);
            offset += scid_length;
            auto payload_length = decode_varint(packet.subspan(offset));
            if (!payload_length)
                co_return std::unexpected(payload_length.error());
            offset += payload_length->second;
            std::vector<std::byte> wire(packet.begin(), packet.end());
            auto pn_length = unprotect_header(*read_keys, wire, offset, true);
            if (!pn_length)
                co_return std::unexpected(pn_length.error());
            std::uint64_t truncated_packet_number{};
            for (std::size_t i = 0; i < *pn_length; ++i)
                truncated_packet_number = (truncated_packet_number << 8) |
                    std::to_integer<std::uint8_t>(wire[offset + i]);
            const auto level = encryption_level::handshake;
            const auto packet_number = packet_number_decode(
                static_cast<std::uint32_t>(truncated_packet_number),
                static_cast<std::uint32_t>(*pn_length * 8),
                impl_->largest_received_packet_number[level_index(level)].value_or(0));
            auto plaintext = open_payload(*read_keys,
                std::span<const std::byte>{wire}.subspan(offset + *pn_length),
                std::span<const std::byte>{wire}.first(offset + *pn_length), packet_number);
            if (!plaintext)
            {
                // Handshake datagrams are UDP and may be duplicated or
                // reordered.  As for Initial/application packets, failed
                // AEAD authentication is a drop, never a connection-fatal
                // transport error.
                co_return {};
            }
            // RFC 9001 §4.9: an authenticated Handshake packet proves both
            // peers have Handshake keys, so Initial keys and their CRYPTO/PN
            // state must no longer be retained.
            impl_->initial_keys.reset();
            impl_->crypto_fragments[level_index(encryption_level::initial)].clear();
            impl_->retransmit_crypto_frames[level_index(encryption_level::initial)].clear();
            impl_->recovery.discard_packet_number_space(pn_space::initial);
            auto& largest = impl_->largest_received_packet_number[level_index(level)];
            if (!largest || packet_number > *largest)
                largest = packet_number;
            impl_->receiving_level = encryption_level::handshake;
            bool ack_eliciting = false;
            for (std::size_t frame_offset = 0; frame_offset < plaintext->size();)
            {
                while (frame_offset < plaintext->size() &&
                    (*plaintext)[frame_offset] == std::byte{})
                    ++frame_offset;
                if (frame_offset == plaintext->size())
                    break;
                auto frame = decode_frame(std::span<const std::byte>{*plaintext}.subspan(frame_offset));
                if (!frame || frame->second == 0)
                    co_return std::unexpected(frame ? std::make_error_code(std::errc::bad_message) : frame.error());
                ack_eliciting = ack_eliciting || is_ack_eliciting(frame->first);
                co_await process_frames(frame->first);
                frame_offset += frame->second;
            }
            if (ack_eliciting)
                record_ack_eliciting_packet(
                    impl_->received_ack_eliciting_packet_numbers[level_index(level)], packet_number);
            auto handshake = impl_->tls->do_handshake();
            if (!handshake)
                co_return std::unexpected(handshake.error());
            if (*handshake == handshake_result::early_data_rejected)
            {
                auto settled = impl_->settle_early_data_outcome();
                if (!settled)
                    co_return std::unexpected(settled.error());
            }
            if (impl_->tls->has_pending_handshake_data() ||
                !impl_->received_ack_eliciting_packet_numbers[level_index(encryption_level::handshake)].empty())
            {
                auto sent = co_await send_handshake_packets();
                if (!sent)
                    co_return std::unexpected(sent.error());
            }
        }
        else if (header->type == packet_type::zero_rtt)
        {
            // RFC 9001 section 4.6.1: only a server that authenticated and
            // atomically consumed the application-owned ticket may process
            // early STREAM data.  A rejected/replayed offer is silently
            // discarded; it must never reach the application.
            if (impl_->connection_role != quic_role::server ||
                !impl_->tls->early_data_accepted())
            {

                co_return {};
            }
            const auto* read_keys = impl_->tls->read_keys(encryption_level::early_data);
            if (!read_keys)
                co_return {};

            std::size_t offset = 1 + 4;
            if (offset >= packet.size())
                co_return std::unexpected(std::make_error_code(std::errc::bad_message));
            const auto dcid_length = std::to_integer<std::uint8_t>(packet[offset++]);
            offset += dcid_length;
            if (offset >= packet.size())
                co_return std::unexpected(std::make_error_code(std::errc::bad_message));
            const auto scid_length = std::to_integer<std::uint8_t>(packet[offset++]);
            offset += scid_length;
            auto payload_length = decode_varint(packet.subspan(offset));
            if (!payload_length)
                co_return std::unexpected(payload_length.error());
            offset += payload_length->second;
            if (offset >= packet.size())
                co_return std::unexpected(std::make_error_code(std::errc::bad_message));

            std::vector<std::byte> wire(packet.begin(), packet.end());
            auto pn_length = unprotect_header(*read_keys, wire, offset, true);
            if (!pn_length || offset + *pn_length > wire.size())
                co_return {};
            std::uint64_t truncated_packet_number{};
            for (std::size_t index = 0; index < *pn_length; ++index)
                truncated_packet_number = (truncated_packet_number << 8) |
                    std::to_integer<std::uint8_t>(wire[offset + index]);
            impl_->receiving_application_path_id = 0U;
            auto& application_path = impl_->receiving_application_path();
            const auto packet_number = packet_number_decode(
                static_cast<std::uint32_t>(truncated_packet_number),
                static_cast<std::uint32_t>(*pn_length * 8),
                application_path.largest_received_packet_number.value_or(0));
            auto plaintext = open_payload(*read_keys,
                std::span<const std::byte>{wire}.subspan(offset + *pn_length),
                std::span<const std::byte>{wire}.first(offset + *pn_length), packet_number,
                application_path.id);
            if (!plaintext)
                co_return {};

            auto& largest = application_path.largest_received_packet_number;
            if (!largest || packet_number > *largest)
                largest = packet_number;
            impl_->receiving_level = encryption_level::early_data;
            bool ack_eliciting = false;
            for (std::size_t frame_offset = 0; frame_offset < plaintext->size();)
            {
                auto frame = decode_frame(std::span<const std::byte>{*plaintext}.subspan(frame_offset));
                if (!frame || frame->second == 0)
                    co_return {};
                // 0-RTT permits application frames but not ACK/CRYPTO or
                // connection-management frames.  Restricting this path to
                // STREAM/RESET/STOP keeps pre-handshake state bounded.
                if (!std::holds_alternative<stream_frame>(frame->first) &&
                    !std::holds_alternative<reset_stream_frame>(frame->first) &&
                    !std::holds_alternative<stop_sending_frame>(frame->first))
                    co_return {};
                ack_eliciting = ack_eliciting || is_ack_eliciting(frame->first);
                co_await process_frames(frame->first);
                frame_offset += frame->second;
            }
            if (ack_eliciting)
                record_ack_eliciting_packet(
                    application_path.received_ack_eliciting_packet_numbers, packet_number);
        }
        co_return co_await handle_long_header_packet(*header);
    }

    const auto cid_size = impl_->local_connection_id
        ? impl_->local_connection_id->size()
        : impl_->config.cid_length;
    auto header = decode_short_header(packet, cid_size);
    if (!header)
        co_return std::unexpected(header.error());
    const auto cid_path = impl_->local_cid_path_ids.find(header->dcid);
    if (cid_path == impl_->local_cid_path_ids.end() ||
        !impl_->application_paths.contains(cid_path->second))
    {
        // An in-flight datagram can target a CID that was retired between the
        // listener route lookup and this connection's serialized processing.
        // It is unrelated UDP input, not a connection-fatal parse error.
        co_return {};
    }
    const auto read_candidates = impl_->tls->application_read_key_candidates();
    if (read_candidates.empty())
    {
        // UDP reordering can deliver a short-header 0-RTT/1-RTT packet while
        // an early-data rejection is resetting the TLS application-key
        // lifecycle. It is unauthenticated at this point, so it must be
        // discarded rather than turning a replay-safe fallback into a fatal
        // connection error. A valid peer retransmission after keys are ready
        // will be processed normally.
        co_return {};
    }
    // The short-header destination CID selects the Path ID before truncated
    // packet-number reconstruction and AEAD authentication.
    impl_->receiving_application_path_id = cid_path->second;
    auto& application_path = impl_->receiving_application_path();
    const auto pn_offset = 1 + cid_size;
    // Serialized by receive_mutex: one copy into the scratch buffer, then
    // every candidate unprotects and decrypts in place in that same storage.
    impl_->receive_wire_buffer.assign(packet.begin(), packet.end());
    auto wire = std::span<std::byte>{impl_->receive_wire_buffer};
    std::span<const std::byte> plaintext;
    std::uint64_t packet_number{};
    application_read_key_kind accepted_key_kind = application_read_key_kind::current;
    const auto protected_header_size = std::min(packet.size(),
        static_cast<std::size_t>(pn_offset) + 4U);
    bool restore_ciphertext{};
    for (const auto& candidate : read_candidates)
    {
        // AEAD failure clears its output, which aliases the ciphertext here.
        // Restore the complete datagram only on that cold retry path. Header
        // protection alone changes only the flags and packet-number bytes.
        if (std::exchange(restore_ciphertext, false))
            std::ranges::copy(packet, wire.begin());
        else
            std::copy_n(packet.begin(), protected_header_size, wire.begin());
        auto pn_length = unprotect_header(*candidate.keys, wire, pn_offset, false);
        if (!pn_length || pn_offset + *pn_length > wire.size())
            continue;
        const bool wire_key_phase = (std::to_integer<std::uint8_t>(wire.front()) & 0x04U) != 0;
        if (wire_key_phase != candidate.key_phase)
            continue;
        std::uint64_t truncated_packet_number{};
        for (std::size_t i = 0; i < *pn_length; ++i)
            truncated_packet_number = (truncated_packet_number << 8) |
                std::to_integer<std::uint8_t>(wire[pn_offset + i]);
        const auto candidate_packet_number = packet_number_decode(
            static_cast<std::uint32_t>(truncated_packet_number),
            static_cast<std::uint32_t>(*pn_length * 8),
            application_path.largest_received_packet_number.value_or(0));
        auto candidate_plaintext = open_payload_in_place(*candidate.keys,
            wire, pn_offset + *pn_length,
            std::span<const std::byte>{wire}.first(pn_offset + *pn_length),
            candidate_packet_number, application_path.id);
        if (!candidate_plaintext)
        {
            restore_ciphertext = true;
            continue;
        }
        plaintext = std::span<const std::byte>{*candidate_plaintext};
        packet_number = candidate_packet_number;
        accepted_key_kind = candidate.kind;
        break;
    }
    // QUIC packet-protection failure is a datagram-level discard, not a
    // connection error (RFC 9001 5.4.1).  A peer may legitimately have sent a
    // packet from a newer/older key phase while the receive key candidates are
    // being advanced, and a corrupted UDP datagram must not tear down the
    // connection either.  Keep receiving so a retransmission can make
    // progress; authenticated frame/protocol errors are still handled below.
    if (plaintext.empty())
    {

        co_return {};
    }
    // One clock sample covers key expiry, path validation and ACK timing for
    // this packet; the exact same instant is more correct than re-sampling.
    const auto received_at = std::chrono::steady_clock::now();
    impl_->tls->confirm_application_read_key(accepted_key_kind);
    impl_->tls->discard_expired_application_read_keys(
        received_at, application_path.recovery.pto_duration() * 3);
    auto& largest = application_path.largest_received_packet_number;
    if (!largest || packet_number > *largest)
        largest = packet_number;
    application_path.bytes_received += packet.size();
    // A non-zero DCID proves which multipath state owns this packet, but it
    // does not validate the new 4-tuple.  Retain the candidate endpoint only
    // for PATH_RESPONSE/PATH_CHALLENGE traffic; the scheduler keeps data off
    // this path until async_probe_path (or the peer validation response)
    // marks it validated.
    if (application_path.id != 0U &&
        sender != application_path.peer)
    {
        application_path.peer = sender;
        application_path.validated = false;
    }
    // A server is allowed to receive a client-initiated path before it has
    // validated the client's tuple.  Replying to the client's challenge is
    // not sufficient to validate the reverse direction: issue an independent
    // challenge on the same Path ID so server response data can subsequently
    // be scheduled there only after the reverse validation boundary holds.
    if (impl_->connection_role == quic_role::server && application_path.id != 0U &&
        !application_path.validated)
    {
        const auto key = sender.to_string();
        if (!impl_->pending_path_validations.contains(key) &&
            impl_->pending_path_validations.size() < std::max<std::size_t>(
                                                         1U, impl_->config.max_pending_path_validations))
        {
            std::array<std::byte, 8> challenge{};
            if (RAND_bytes(reinterpret_cast<unsigned char*>(challenge.data()),
                    static_cast<int>(challenge.size())) == 1)
            {
                impl_->pending_path_validations.emplace(key,
                    quic_connection_impl::path_validation{sender, challenge,
                        std::chrono::steady_clock::now(), application_path.id});
                const auto previous_path = impl_->sending_application_path_id;
                impl_->sending_application_path_id = application_path.id;
                auto probe = pack_path_validation_packet(
                    encode_frame(path_challenge_frame{challenge}));
                impl_->sending_application_path_id = previous_path;
                if (!probe.empty())
                    (void)co_await send_datagram(probe, sender);
            }
        }
    }
    impl_->receiving_level = encryption_level::application;
    impl_->current_packet_sender = sender;
    bool ack_eliciting = false;
    for (std::size_t frame_offset = 0; frame_offset < plaintext.size();)
    {
        while (frame_offset < plaintext.size() &&
            plaintext[frame_offset] == std::byte{})
            ++frame_offset;
        if (frame_offset == plaintext.size())
            break;
        auto frame = decode_frame(plaintext.subspan(frame_offset));
        if (!frame || frame->second == 0)
            co_return std::unexpected(frame ? std::make_error_code(std::errc::bad_message)
                                            : frame.error());
        ack_eliciting = ack_eliciting || is_ack_eliciting(frame->first);
        if (const auto* acknowledgment = std::get_if<ack_frame>(&frame->first))
            (void)process_ack_frame_state(*acknowledgment);
        else if (const auto* stream = std::get_if<stream_frame>(&frame->first))
            process_stream_frame_state(*stream);
        else
            co_await process_frames(frame->first);

        frame_offset += frame->second;
    }
    if (ack_eliciting)
        record_ack_eliciting_packet(
            application_path.received_ack_eliciting_packet_numbers, packet_number);
    // BoringSSL requires this call after post-handshake CRYPTO data has been
    // provided, not after every ordinary 1-RTT packet. Avoid entering TLS and
    // clearing its thread-local error queue for ACK/STREAM-only traffic.
    if (std::exchange(impl_->post_handshake_data_pending, false))
    {
        auto post_handshake = impl_->tls->process_post_handshake();
        if (!post_handshake)
            co_return std::unexpected(post_handshake.error());
    }
    const auto now = received_at;
    if (!impl_->pending_path_validations.empty())
    {
        const auto validation_timeout =
            impl_->path_validation_timeout(application_path);
        std::erase_if(impl_->pending_path_validations,
            [now, validation_timeout](const auto& candidate)
            {
                return now - candidate.second.started >= validation_timeout;
            });
    }
    if (impl_->tls->is_handshake_complete() &&
        !impl_->tls->received_transport_params().disable_active_migration &&
        sender != impl_->peer)
    {
        const auto key = sender.to_string();
        if (!impl_->pending_path_validations.contains(key) &&
            impl_->pending_path_validations.size() < std::max<std::size_t>(
                                                         1U, impl_->config.max_pending_path_validations))
        {
            std::array<std::byte, 8> challenge{};
            if (RAND_bytes(reinterpret_cast<unsigned char*>(challenge.data()),
                    static_cast<int>(challenge.size())) == 1)
            {
                impl_->pending_path_validations.emplace(key,
                    quic_connection_impl::path_validation{sender, challenge, now, 0U});
                const auto encoded = encode_frame(path_challenge_frame{challenge});
                impl_->sending_application_path_id = 0U;
                auto probe = pack_path_validation_packet(encoded);
                if (!probe.empty())
                    (void)co_await send_datagram(probe, sender);
            }
        }
    }
    impl_->current_packet_sender.reset();
    co_return handle_short_header_packet(*header);
}

auto quic_connection::handle_long_header_packet(long_header header)
    -> task<std::expected<void, std::error_code>>
{
    if (header.type == packet_type::version_negotiation)
        co_return std::unexpected(make_error_code(quic_errc::protocol_violation));
    if (impl_->tls->is_handshake_complete() &&
        (impl_->connection_state == connection_state::idle ||
            impl_->connection_state == connection_state::handshaking ||
            impl_->connection_state == connection_state::connected))
    {
        auto settled = impl_->settle_early_data_outcome();
        if (!settled)
            co_return std::unexpected(settled.error());
        auto parameters_valid = validate_peer_transport_parameters();
        if (!parameters_valid)
            co_return std::unexpected(parameters_valid.error());
        if (!impl_->peer_transport_parameters_applied)
        {
            const auto& params = impl_->tls->received_transport_params();
            impl_->apply_initial_peer_send_limits();
            if (impl_->config.multipath_initial_max_path_id && params.initial_max_path_id)
            {
                impl_->multipath_negotiated = true;
                impl_->peer_max_path_id = *params.initial_max_path_id;
                impl_->application_paths.at(0U)->peer_connection_id =
                    impl_->peer_connection_id;
            }
            impl_->peer_transport_parameters_applied = true;
            auto issued = issue_parallel_local_connection_ids();
            if (!issued)
            {
                // Parameter application is a one-time transition. A failed
                // CID setup must not let a later packet skip confirmation.
                impl_->queue_protocol_close(quic_errc::internal_error, frame_type::crypto);
                co_return std::unexpected(issued.error());
            }
            if (impl_->connection_role == quic_role::server)
            {
                // RFC 9001 section 4.1.2: TLS completion confirms the server's
                // handshake. The client needs this reliable 1-RTT frame to
                // confirm its handshake and enable application-data PTO.
                impl_->encoded_send_frames.push_back(encode_frame(handshake_done_frame{}));
                impl_->send_flush_requested.store(true, std::memory_order_release);
                impl_->handshake_confirmed = true;
                impl_->tls->discard_keys(encryption_level::handshake);
                impl_->retransmit_crypto_frames[level_index(encryption_level::handshake)].clear();
                impl_->recovery.discard_packet_number_space(pn_space::handshake);
            }
        }
        impl_->connection_state = connection_state::connected;
        impl_->arm_path_mtu_discovery(std::chrono::steady_clock::now());
        if (impl_->tls->early_data_status() == early_data_state::accepted)
            impl_->early_data_streams.clear();
    }
    co_return {};
}

auto quic_connection::handle_short_header_packet(short_header)
    -> std::expected<void, std::error_code>
{
    if (impl_->tls->is_handshake_complete() &&
        (impl_->connection_state == connection_state::idle ||
            impl_->connection_state == connection_state::handshaking ||
            impl_->connection_state == connection_state::connected))
    {
        auto settled = impl_->settle_early_data_outcome();
        if (!settled)
            return std::unexpected(settled.error());
        auto parameters_valid = validate_peer_transport_parameters();
        if (!parameters_valid)
            return std::unexpected(parameters_valid.error());
        if (!impl_->peer_transport_parameters_applied)
        {
            const auto& params = impl_->tls->received_transport_params();
            impl_->apply_initial_peer_send_limits();
            if (impl_->config.multipath_initial_max_path_id && params.initial_max_path_id)
            {
                impl_->multipath_negotiated = true;
                impl_->peer_max_path_id = *params.initial_max_path_id;
                impl_->application_paths.at(0U)->peer_connection_id =
                    impl_->peer_connection_id;
            }
            impl_->peer_transport_parameters_applied = true;
            auto issued = issue_parallel_local_connection_ids();
            if (!issued)
            {
                // Parameter application is a one-time transition. A failed
                // CID setup must not let a later packet skip confirmation.
                impl_->queue_protocol_close(quic_errc::internal_error, frame_type::crypto);
                return std::unexpected(issued.error());
            }
            if (impl_->connection_role == quic_role::server)
            {
                // RFC 9001 section 4.1.2: TLS completion confirms the server's
                // handshake. The client needs this reliable 1-RTT frame to
                // confirm its handshake and enable application-data PTO.
                impl_->encoded_send_frames.push_back(encode_frame(handshake_done_frame{}));
                impl_->send_flush_requested.store(true, std::memory_order_release);
                impl_->handshake_confirmed = true;
                impl_->tls->discard_keys(encryption_level::handshake);
                impl_->retransmit_crypto_frames[level_index(encryption_level::handshake)].clear();
                impl_->recovery.discard_packet_number_space(pn_space::handshake);
            }
        }
        impl_->connection_state = connection_state::connected;
        impl_->arm_path_mtu_discovery(std::chrono::steady_clock::now());
        if (impl_->tls->early_data_status() == early_data_state::accepted)
            impl_->early_data_streams.clear();
    }
    return {};
}

auto quic_connection::validate_peer_transport_parameters()
    -> std::expected<void, std::error_code>
{
    if (impl_->connection_role != quic_role::client || impl_->peer_transport_parameters_applied)
        return {};
    const auto& parameters = impl_->tls->received_transport_params();
    // RFC 9000 §7.3: every server supplies the CID it selected as its Initial
    // source CID.  It binds the authenticated TLS parameters to the long
    // header observed by the client.
    if (!impl_->peer_connection_id || !parameters.initial_source_connection_id ||
        *parameters.initial_source_connection_id != *impl_->peer_connection_id)
        return std::unexpected(make_error_code(quic_errc::transport_parameter_error));
    if (impl_->retry_received &&
        (!impl_->original_destination_id || !impl_->initial_destination_id ||
            !parameters.original_destination_connection_id ||
            !parameters.retry_source_connection_id ||
            *parameters.original_destination_connection_id != *impl_->original_destination_id ||
            *parameters.retry_source_connection_id != *impl_->initial_destination_id))
        return std::unexpected(make_error_code(quic_errc::transport_parameter_error));
    return {};
}

auto quic_connection::issue_parallel_local_connection_ids()
    -> std::expected<void, std::error_code>
{
    if (!impl_->peer_transport_parameters_applied || !impl_->local_connection_id)
        return std::unexpected(std::make_error_code(std::errc::operation_not_permitted));

    const auto peer_limit = impl_->tls->received_transport_params().active_connection_id_limit;
    const auto target = std::min(impl_->config.active_connection_id_limit, peer_limit);
    if (target < 2U || impl_->config.cid_length == 0U ||
        impl_->config.cid_length > max_cid_length)
        return std::unexpected(make_error_code(quic_errc::transport_parameter_error));

    // In single-path QUIC, retain the usual pool of path-zero CIDs.  In
    // multipath each additional Path ID needs a CID of its own, and the
    // active-CID limit is connection-wide: spending the complete allowance
    // on path zero first would make opening another path impossible.
    while (!impl_->multipath_negotiated && impl_->local_connection_ids.size() < target)
    {
        std::array<std::byte, max_cid_length> cid_bytes{};
        std::array<std::byte, 16> reset_token{};
        if (RAND_bytes(reinterpret_cast<unsigned char*>(cid_bytes.data()), impl_->config.cid_length) != 1)
            return std::unexpected(std::make_error_code(std::errc::io_error));

        connection_id cid{cid_bytes.data(), impl_->config.cid_length};
        if (impl_->cids.contains(cid))
            continue;
        auto generated = make_stateless_reset_token(impl_->config, cid);
        if (!generated)
            return std::unexpected(generated.error());
        reset_token = *generated;
        const auto sequence = impl_->next_local_cid_sequence++;
        impl_->cids.emplace(cid, this);
        impl_->local_cid_path_ids.emplace(cid, 0U);
        impl_->local_connection_ids.emplace(sequence,
            quic_connection_impl::local_cid_info{cid, reset_token});
        impl_->local_cid_route_generation.fetch_add(1U, std::memory_order_release);
        impl_->encoded_send_frames.push_back(encode_frame(new_connection_id_frame{
            sequence, 0U, cid, reset_token}));
    }

    if (!impl_->multipath_negotiated)
        return {};

    const auto path_limit = std::min(*impl_->config.multipath_initial_max_path_id,
        impl_->peer_max_path_id);
    const auto available_path_slots = target > impl_->local_connection_ids.size()
        ? target - impl_->local_connection_ids.size()
        : 0U;
    const auto advertised_path_count = std::min<std::uint64_t>(path_limit,
        available_path_slots);
    for (std::uint32_t path_id = 1U; path_id <= advertised_path_count; ++path_id)
    {
        if (impl_->retired_path_ids.contains(path_id) ||
            impl_->local_path_connection_ids.contains(path_id))
            continue;
        std::array<std::byte, max_cid_length> cid_bytes{};
        if (RAND_bytes(reinterpret_cast<unsigned char*>(cid_bytes.data()),
                impl_->config.cid_length) != 1)
            return std::unexpected(std::make_error_code(std::errc::io_error));
        connection_id cid{cid_bytes.data(), impl_->config.cid_length};
        if (impl_->cids.contains(cid))
            continue;
        auto reset_token = make_stateless_reset_token(impl_->config, cid);
        if (!reset_token)
            return std::unexpected(reset_token.error());

        constexpr std::uint64_t sequence = 0U;
        impl_->cids.emplace(cid, this);
        impl_->local_cid_path_ids.emplace(cid, path_id);
        impl_->local_path_connection_ids[path_id].emplace(sequence,
            quic_connection_impl::local_cid_info{cid, *reset_token, path_id});
        // A locally advertised Path ID must have receive state before the
        // peer can use its CID. Otherwise a perfectly valid first
        // PATH_CHALLENGE is discarded by short-header demultiplexing while we
        // are still waiting for the peer's matching PATH_NEW_CONNECTION_ID.
        auto [path, inserted] = impl_->application_paths.try_emplace(path_id,
            std::make_unique<quic_connection_impl::application_path_state>(
                path_id, impl_->peer, impl_->config));
        path->second->local_connection_id = cid;
        impl_->local_cid_route_generation.fetch_add(1U, std::memory_order_release);
        impl_->encoded_send_frames.push_back(encode_frame(path_new_connection_id_frame{
            path_id, new_connection_id_frame{sequence, 0U, cid, *reset_token}}));
    }
    return {};
}

auto quic_connection::process_frames(const quic_frame_variant& frame) -> task<void>
{
    auto dispatch = std::visit([this](const auto& value) -> task<void>
        {
            using frame_t = std::remove_cvref_t<decltype(value)>;
            if constexpr (std::is_same_v<frame_t, ack_frame>)
                co_await process_ack_frame(value);
            else if constexpr (std::is_same_v<frame_t, stream_frame>)
                co_await process_stream_frame(value);
            else if constexpr (std::is_same_v<frame_t, reset_stream_frame>)
                co_await process_reset_stream_frame(value);
            else if constexpr (std::is_same_v<frame_t, stop_sending_frame>)
                co_await process_stop_sending_frame(value);
            else if constexpr (std::is_same_v<frame_t, crypto_frame>)
                co_await process_crypto_frame(value);
            else if constexpr (std::is_same_v<frame_t, connection_close_frame>)
                co_await process_connection_close_frame(value);
            else if constexpr (std::is_same_v<frame_t, ping_frame>)
                co_await process_ping_frame(value);
            else if constexpr (std::is_same_v<frame_t, handshake_done_frame>)
            {
                // TLS completion alone does not confirm a client's handshake.
                // Duplicate HANDSHAKE_DONE frames are valid retransmissions.
                if (impl_->connection_role != quic_role::client ||
                    impl_->receiving_level != encryption_level::application ||
                    !impl_->tls->is_handshake_complete())
                {
                    impl_->queue_protocol_close(quic_errc::protocol_violation,
                        frame_type::handshake_done);
                }
                else if (!impl_->handshake_confirmed)
                {
                    impl_->handshake_confirmed = true;
                    impl_->tls->discard_keys(encryption_level::handshake);
                    impl_->retransmit_crypto_frames[level_index(encryption_level::handshake)].clear();
                    impl_->recovery.discard_packet_number_space(pn_space::handshake);
                }
            }
            else if constexpr (std::is_same_v<frame_t, path_challenge_frame>)
                co_await process_path_challenge_frame(value);
            else if constexpr (std::is_same_v<frame_t, path_response_frame>)
                co_await process_path_response_frame(value);
            else if constexpr (std::is_same_v<frame_t, new_connection_id_frame>)
                co_await process_new_connection_id_frame(value);
            else if constexpr (std::is_same_v<frame_t, retire_connection_id_frame>)
                co_await process_retire_connection_id_frame(value);
            else if constexpr (std::is_same_v<frame_t, datagram_frame>)
                co_await process_datagram_frame(value);
            else if constexpr (std::is_same_v<frame_t, path_ack_frame> ||
                std::is_same_v<frame_t, path_abandon_frame> ||
                std::is_same_v<frame_t, path_status_frame> ||
                std::is_same_v<frame_t, path_new_connection_id_frame> ||
                std::is_same_v<frame_t, path_retire_connection_id_frame> ||
                std::is_same_v<frame_t, max_path_id_frame> ||
                std::is_same_v<frame_t, paths_blocked_frame> ||
                std::is_same_v<frame_t, path_cids_blocked_frame>)
            {
                // draft-ietf-quic-multipath-12 requires both peers to
                // advertise initial_max_path_id before accepting any of its
                // frames. The connection deliberately does not advertise it
                // until independent per-path state is active, therefore a
                // received draft frame is a protocol violation rather than
                // an ignorable unknown extension.
                if (!impl_->multipath_negotiated ||
                    impl_->receiving_level != encryption_level::application)
                {
                    impl_->connection_state = connection_state::closing;
                    co_return;
                }
                if constexpr (std::is_same_v<frame_t, path_ack_frame>)
                {
                    const auto path = impl_->application_paths.find(value.path_id);
                    if (path == impl_->application_paths.end())
                    {
                        // PATH_ACK can arrive after the three-PTO abandonment
                        // grace period. The draft requires it to be silently
                        // discarded once the path state is gone.
                        co_return;
                    }
                    const auto previous_path = impl_->receiving_application_path_id;
                    impl_->receiving_application_path_id = value.path_id;
                    co_await process_ack_frame(value.acknowledgment);
                    impl_->receiving_application_path_id = previous_path;
                }
                else if constexpr (std::is_same_v<frame_t, path_new_connection_id_frame>)
                {
                    const auto local_limit = *impl_->config.multipath_initial_max_path_id;
                    if (value.path_id == 0U || value.path_id > local_limit ||
                        value.connection_id.cid.empty() ||
                        value.connection_id.retire_prior_to > value.connection_id.sequence_number)
                    {
                        impl_->connection_state = connection_state::closing;
                        co_return;
                    }
                    if (impl_->retired_path_ids.contains(value.path_id))
                    {
                        impl_->encoded_send_frames.push_back(encode_frame(
                            path_retire_connection_id_frame{value.path_id,
                                value.connection_id.sequence_number}));
                        co_return;
                    }
                    auto [path, inserted] = impl_->application_paths.try_emplace(value.path_id,
                        std::make_unique<quic_connection_impl::application_path_state>(
                            value.path_id, impl_->peer, impl_->config));
                    auto& state = *path->second;
                    // PATH_ABANDON can legitimately overtake this frame.
                    // The CID is then immediately retired and must not
                    // resurrect an already consumed Path ID.
                    if (state.locally_abandoned || state.peer_abandoned)
                    {
                        impl_->encoded_send_frames.push_back(encode_frame(
                            path_retire_connection_id_frame{value.path_id,
                                value.connection_id.sequence_number}));
                        co_return;
                    }
                    if (value.connection_id.retire_prior_to < state.peer_retire_prior_to)
                    {
                        impl_->connection_state = connection_state::closing;
                        co_return;
                    }
                    auto& cids = impl_->peer_path_connection_ids[value.path_id];
                    const auto [it, cid_inserted] = cids.emplace(
                        value.connection_id.sequence_number,
                        quic_connection_impl::peer_cid_info{value.connection_id.cid,
                            value.connection_id.stateless_reset_token, value.path_id});
                    if (!cid_inserted && (it->second.cid != value.connection_id.cid || it->second.stateless_reset_token != value.connection_id.stateless_reset_token))
                    {
                        impl_->connection_state = connection_state::closing;
                        co_return;
                    }
                    for (auto cid = cids.begin(); cid != cids.end() &&
                        cid->first < value.connection_id.retire_prior_to;)
                    {
                        impl_->encoded_send_frames.push_back(encode_frame(
                            path_retire_connection_id_frame{value.path_id, cid->first}));
                        const auto active = state.active_peer_cid_sequence &&
                            *state.active_peer_cid_sequence == cid->first;
                        cid = cids.erase(cid);
                        if (active)
                        {
                            state.active_peer_cid_sequence.reset();
                            state.peer_connection_id.reset();
                        }
                    }
                    state.peer_retire_prior_to = value.connection_id.retire_prior_to;
                    if (!state.peer_connection_id)
                    {
                        const auto active = cids.lower_bound(state.peer_retire_prior_to);
                        if (active != cids.end())
                        {
                            state.peer_connection_id = active->second.cid;
                            state.active_peer_cid_sequence = active->first;
                        }
                    }
                }
                else if constexpr (std::is_same_v<frame_t, path_status_frame>)
                {
                    const auto path = impl_->application_paths.find(value.path_id);
                    if (path == impl_->application_paths.end() ||
                        value.sequence_number < path->second->last_path_status_sequence)
                        co_return;
                    path->second->last_path_status_sequence = value.sequence_number;
                    path->second->peer_marks_backup = value.backup;
                }
                else if constexpr (std::is_same_v<frame_t, path_abandon_frame>)
                {
                    const auto local_limit = *impl_->config.multipath_initial_max_path_id;
                    if (value.path_id > local_limit)
                    {
                        impl_->connection_state = connection_state::closing;
                        co_return;
                    }
                    impl_->retired_path_ids.insert(value.path_id);
                    // draft-ietf-quic-multipath-12 section 3.3.4 permits a
                    // peer to close an unused Path ID. Materialize a
                    // tombstone so delayed CID/control frames cannot reopen
                    // it, then acknowledge the close on a surviving path.
                    auto [path, inserted] = impl_->application_paths.try_emplace(value.path_id,
                        std::make_unique<quic_connection_impl::application_path_state>(
                            value.path_id, impl_->peer, impl_->config));
                    auto& state = *path->second;
                    if (!state.locally_abandoned)
                    {
                        state.locally_abandoned = true;
                        impl_->encoded_send_frames.push_back(encode_frame(
                            path_abandon_frame{value.path_id, value.error_code}));
                    }
                    state.peer_abandoned = true;
                    state.peer_connection_id.reset();
                    state.active_peer_cid_sequence.reset();
                    impl_->peer_path_connection_ids.erase(value.path_id);
                    state.abandonment_deadline = std::chrono::steady_clock::now() +
                        state.recovery.pto_duration() * 3;
                    const auto live_paths = std::ranges::count_if(impl_->application_paths,
                        [](const auto& entry)
                        {
                            return !entry.second->locally_abandoned &&
                                !entry.second->peer_abandoned;
                        });
                    if (live_paths == 0)
                        impl_->connection_state = connection_state::closing;
                }
                else if constexpr (std::is_same_v<frame_t, max_path_id_frame>)
                {
                    if (value.maximum_path_id < *impl_->config.multipath_initial_max_path_id)
                    {
                        impl_->connection_state = connection_state::closing;
                        co_return;
                    }
                    impl_->peer_max_path_id = std::max(impl_->peer_max_path_id,
                        value.maximum_path_id);
                }
                else if constexpr (std::is_same_v<frame_t, path_retire_connection_id_frame>)
                {
                    const auto paths = impl_->local_path_connection_ids.find(value.path_id);
                    if (value.path_id == 0U || paths == impl_->local_path_connection_ids.end())
                        impl_->connection_state = connection_state::closing;
                    else
                    {
                        const auto retired = paths->second.find(value.sequence_number);
                        if (retired == paths->second.end())
                        {
                            impl_->connection_state = connection_state::closing;
                            co_return;
                        }
                        const auto retired_cid = retired->second.cid;
                        paths->second.erase(retired);
                        impl_->cids.erase(retired_cid);
                        impl_->local_cid_path_ids.erase(retired_cid);
                        impl_->local_cid_route_generation.fetch_add(1U, std::memory_order_release);
                        const auto path = impl_->application_paths.find(value.path_id);
                        if (path != impl_->application_paths.end() &&
                            !path->second->locally_abandoned && !path->second->peer_abandoned)
                        {
                            std::array<std::byte, max_cid_length> bytes{};
                            if (RAND_bytes(reinterpret_cast<unsigned char*>(bytes.data()),
                                    impl_->config.cid_length) != 1)
                            {
                                impl_->connection_state = connection_state::closing;
                                co_return;
                            }
                            connection_id replacement{bytes.data(), impl_->config.cid_length};
                            auto token = make_stateless_reset_token(impl_->config, replacement);
                            if (!token || impl_->cids.contains(replacement))
                            {
                                impl_->connection_state = connection_state::closing;
                                co_return;
                            }
                            const auto sequence = path->second->next_local_cid_sequence++;
                            paths->second.emplace(sequence,
                                quic_connection_impl::local_cid_info{replacement, *token, value.path_id});
                            impl_->cids.emplace(replacement, this);
                            impl_->local_cid_path_ids.emplace(replacement, value.path_id);
                            impl_->encoded_send_frames.push_back(encode_frame(
                                path_new_connection_id_frame{value.path_id,
                                    new_connection_id_frame{sequence, 0U, replacement, *token}}));
                        }
                    }
                }
                else if constexpr (std::is_same_v<frame_t, paths_blocked_frame> ||
                    std::is_same_v<frame_t, path_cids_blocked_frame>)
                {
                    // Informational frames. Their bounds are nevertheless
                    // authenticated and checked to prevent path-state abuse.
                    const auto path_id = []<typename T>(const T& item)
                    {
                        if constexpr (std::is_same_v<T, paths_blocked_frame>)
                            return item.maximum_path_id;
                        else
                            return item.path_id;
                    }(value);
                    if (path_id > *impl_->config.multipath_initial_max_path_id)
                        impl_->connection_state = connection_state::closing;
                }
            }
            else if constexpr (std::is_same_v<frame_t, max_data_frame>)
            {
                impl_->peer_max_data_from_frames = std::max(
                    impl_->peer_max_data_from_frames, value.maximum);
                impl_->peer_max_data = std::max(impl_->peer_max_data, value.maximum);
            }
            else if constexpr (std::is_same_v<frame_t, max_stream_data_frame>)
            {
                const auto stream = impl_->streams.find(value.stream_id);
                if (stream != impl_->streams.end())
                    stream->second.value->update_send_limit(value.maximum);
            }
            else if constexpr (std::is_same_v<frame_t, max_streams_frame>)
            {
                auto& limit = value.bidirectional ? impl_->peer_max_streams_bidi
                                                  : impl_->peer_max_streams_uni;
                auto& from_frames = value.bidirectional
                    ? impl_->peer_max_streams_bidi_from_frames
                    : impl_->peer_max_streams_uni_from_frames;
                from_frames = std::max(from_frames, value.maximum);
                limit = std::max(limit, value.maximum);
                if (impl_->has_deferred_stream_cancellations)
                    impl_->send_flush_requested.store(true, std::memory_order_release);
            }
            else if constexpr (std::is_same_v<frame_t, streams_blocked_frame>)
            {
                const auto limit = value.bidirectional
                    ? impl_->local_max_streams_bidi
                    : impl_->local_max_streams_uni;

                // STREAMS_BLOCKED is commonly sent after the MAX_STREAMS
                // update that replenished credit was lost.  Re-advertise the
                // current absolute limit even when the peer reports an older
                // value; MAX_STREAMS is idempotent and monotonic (RFC 9000
                // sections 4.6 and 19.14).
                impl_->encoded_send_frames.push_back(encode_frame(
                    max_streams_frame{limit, value.bidirectional}));
            }
            co_return;
        },
        frame);
    co_await dispatch;
    co_return;
}

auto quic_connection::process_ack_frame_state(const ack_frame& frame)
    -> encryption_level
{
    const auto level = impl_->receiving_level;
    const auto space = packet_number_space_for(level);
    const bool path_scoped = space == pn_space::application;
    auto& application_path = impl_->receiving_application_path();
    auto& recovery = path_scoped ? application_path.recovery : impl_->recovery;
    const auto now = std::chrono::steady_clock::now();
    auto update = recovery.on_ack_received(frame, now, space);
    if (!update)
    {
        impl_->connection_state = connection_state::closing;
        return level;
    }

    if (path_scoped)
    {
        for (const auto target : update->acknowledged_path_mtu_probes)
        {
            if (!application_path.path_mtu_probe_in_flight ||
                *application_path.path_mtu_probe_in_flight != target)
                continue;
            if (target > application_path.discovered_max_datagram_payload)
            {
                application_path.discovered_max_datagram_payload = target;
                application_path.recovery.on_max_datagram_size_validated(target);
            }
            application_path.path_mtu_probe_in_flight.reset();
            if (application_path.discovered_max_datagram_payload <
                impl_->path_mtu_probe_limit())
            {
                application_path.next_path_mtu_probe_at = now +
                    impl_->config.path_mtu_probe_interval;
            }
        }
        for (const auto target : update->lost_path_mtu_probes)
        {
            if (!application_path.path_mtu_probe_in_flight ||
                *application_path.path_mtu_probe_in_flight != target)
                continue;
            application_path.path_mtu_fast_probe = false;
            application_path.path_mtu_probe_in_flight.reset();
            application_path.next_path_mtu_probe_at = now +
                impl_->config.path_mtu_probe_interval;
        }
    }

    // One ACK permits one retry; pending target alone is not a now timer.
    if (path_scoped && application_path.path_mtu_probe_target)
        impl_->send_flush_requested.store(true, std::memory_order_release);

    for (auto& frame_to_retry : update->lost_frames)
    {
        if (path_scoped)
            impl_->requeue_application_frame(std::move(frame_to_retry));
        else
            impl_->retransmit_crypto_frames[level_index(level)].push_front(
                frame_to_retry.release_owned_bytes());
    }
    return level;
}

auto quic_connection::process_ack_frame(const ack_frame& frame) -> task<void>
{
    const auto level = process_ack_frame_state(frame);
    if (level == encryption_level::initial)
        (void)co_await send_initial_packets();
    else if (level == encryption_level::handshake)
        (void)co_await send_handshake_packets();
    co_return;
}

auto quic_connection::process_crypto_frame(const crypto_frame& frame) -> task<void>
{
    // RFC 9000 CRYPTO offsets are byte offsets, not record boundaries.  Keep
    // out-of-order fragments and feed BoringSSL only the contiguous prefix.
    if (frame.data.empty())
        co_return;
    const auto level_index_value = level_index(impl_->receiving_level);
    auto& fragments = impl_->crypto_fragments[level_index_value];
    auto& next_offset = impl_->next_crypto_offset[level_index_value];
    auto [it, inserted] = fragments.try_emplace(
        frame.offset, frame.data.begin(), frame.data.end());
    if (!inserted && it->second.size() < frame.data.size())
        it->second.assign(frame.data.begin(), frame.data.end());
    for (;;)
    {
        const auto contiguous = fragments.find(next_offset);
        if (contiguous == fragments.end())
            break;
        auto provided = impl_->tls->provide_quic_data(impl_->receiving_level,
            contiguous->second);
        if (!provided)
        {
            impl_->connection_state = connection_state::closing;
            co_return;
        }
        if (impl_->receiving_level == encryption_level::application)
            impl_->post_handshake_data_pending = true;
        next_offset += contiguous->second.size();
        fragments.erase(contiguous);
    }
    co_return;
}

auto quic_connection::process_ping_frame(const ping_frame&) -> task<void>
{
    co_return;
}

auto quic_connection::process_datagram_frame(const datagram_frame& frame) -> task<void>
{
    // RFC 9221: receiving DATAGRAM without advertising support is a transport
    // protocol error. Do not let an extension frame bypass negotiated limits.
    if (impl_->config.max_datagram_frame_size == 0U ||
        frame.data.size() > impl_->config.max_datagram_frame_size)
    {
        impl_->connection_state = connection_state::closing;
        co_return;
    }
    std::vector<std::byte> copy(frame.data.begin(), frame.data.end());
    // The bounded queue is intentionally lossy: applying backpressure here
    // would turn an unreliable transport primitive into a receive-path stall.
    (void)impl_->received_application_datagrams.try_send(std::move(copy));
    co_return;
}

auto quic_connection::process_path_challenge_frame(const path_challenge_frame& frame) -> task<void>
{
    if (!impl_->current_packet_sender)
        co_return;
    const auto encoded = encode_frame(path_response_frame{frame.data});
    const auto previous_path = impl_->sending_application_path_id;
    impl_->sending_application_path_id = impl_->receiving_application_path_id;
    auto* path_socket = impl_->sending_application_path().path_socket;
    auto packet = pack_path_validation_packet(encoded);
    impl_->sending_application_path_id = previous_path;
    if (!packet.empty())
        (void)co_await send_datagram(packet, *impl_->current_packet_sender, path_socket);
    co_return;
}

auto quic_connection::process_path_response_frame(const path_response_frame& frame) -> task<void>
{
    if (impl_->current_packet_sender)
    {
        // A NAT or UDP relay can change the observed peer tuple between the
        // PATH_CHALLENGE submission and its authenticated PATH_RESPONSE. The
        // response is already bound to a Path ID by the destination CID and
        // AEAD nonce, so correlate it with the unpredictable challenge rather
        // than requiring the pre-validation endpoint string to remain stable.
        const auto candidate = std::ranges::find_if(
            impl_->pending_path_validations,
            [this, &frame](const auto& pending)
            {
                return pending.second.path_id == impl_->receiving_application_path_id &&
                    pending.second.challenge == frame.data;
            });
        if (candidate == impl_->pending_path_validations.end())
            co_return;
        const auto path_id = candidate->second.path_id;
        const auto path = impl_->application_paths.find(path_id);
        if (path == impl_->application_paths.end())
            co_return;
        // RFC 9000 §9.5: use a fresh peer-issued CID for the new path where
        // available, and retire the previous peer CID only after validation.
        // The Initial CID has no advertised sequence number and is therefore
        // deliberately left unretired here.
        if (path_id == 0U && !impl_->peer_connection_ids.empty())
        {
            const auto replacement = impl_->peer_connection_ids.lower_bound(
                impl_->peer_retire_prior_to);
            if (replacement != impl_->peer_connection_ids.end())
            {
                if (impl_->active_peer_cid_sequence &&
                    *impl_->active_peer_cid_sequence != replacement->first)
                    impl_->encoded_send_frames.push_back(encode_frame(
                        retire_connection_id_frame{*impl_->active_peer_cid_sequence}));
                impl_->peer_connection_id = replacement->second.cid;
                impl_->application_paths.at(0U)->peer_connection_id =
                    impl_->peer_connection_id;
                impl_->active_peer_cid_sequence = replacement->first;
            }
        }
        path->second->peer = *impl_->current_packet_sender;
        path->second->validated = true;
        impl_->arm_path_mtu_discovery(std::chrono::steady_clock::now());
        if (path_id == 0U)
            impl_->peer = *impl_->current_packet_sender;
        impl_->pending_path_validations.erase(candidate);
    }
    co_return;
}

auto quic_connection::process_new_connection_id_frame(const new_connection_id_frame& frame)
    -> task<void>
{
    // RFC 9000 §5.1.1: every sequence number identifies exactly one CID and
    // reset token; retire_prior_to is monotonic and cannot exceed the frame's
    // own sequence number.
    if (frame.cid.empty() || frame.retire_prior_to > frame.sequence_number ||
        frame.retire_prior_to < impl_->peer_retire_prior_to)
    {
        impl_->connection_state = connection_state::closing;
        co_return;
    }
    if (const auto existing = impl_->peer_connection_ids.find(frame.sequence_number);
        existing != impl_->peer_connection_ids.end())
    {
        if (existing->second.cid != frame.cid ||
            !std::equal(existing->second.stateless_reset_token.begin(),
                existing->second.stateless_reset_token.end(), frame.stateless_reset_token.begin()))
            impl_->connection_state = connection_state::closing;
        co_return;
    }

    impl_->peer_connection_ids.emplace(frame.sequence_number,
        quic_connection_impl::peer_cid_info{frame.cid, frame.stateless_reset_token});
    if (frame.retire_prior_to == impl_->peer_retire_prior_to)
        co_return;

    // The Initial source CID implicitly has sequence number zero but has no
    // reset token on the wire.  It is therefore not necessarily present in
    // peer_connection_ids yet.  A later retire_prior_to retires it as well.
    if (frame.retire_prior_to > 0U && impl_->peer_connection_id)
    {
        const bool active_is_announced = std::ranges::any_of(impl_->peer_connection_ids,
            [this](const auto& entry)
            {
                return entry.second.cid == *impl_->peer_connection_id;
            });
        if (!active_is_announced)
        {
            impl_->encoded_send_frames.push_back(encode_frame(retire_connection_id_frame{0}));
            impl_->peer_connection_id.reset();
            impl_->application_paths.at(0U)->peer_connection_id.reset();
        }
    }

    for (auto it = impl_->peer_connection_ids.begin();
        it != impl_->peer_connection_ids.end() && it->first < frame.retire_prior_to;)
    {
        // Retiring a peer-issued CID is explicit on the wire.  Keep this as a
        // normal retransmittable application frame; the send path records it
        // in packet metadata just like STREAM/control frames.
        impl_->encoded_send_frames.push_back(encode_frame(retire_connection_id_frame{it->first}));
        const bool was_active = impl_->peer_connection_id && it->second.cid == *impl_->peer_connection_id;
        it = impl_->peer_connection_ids.erase(it);
        if (was_active)
            impl_->peer_connection_id.reset();
        impl_->application_paths.at(0U)->peer_connection_id.reset();
    }
    impl_->peer_retire_prior_to = frame.retire_prior_to;
    if (!impl_->peer_connection_id)
    {
        const auto replacement = impl_->peer_connection_ids.lower_bound(frame.retire_prior_to);
        if (replacement == impl_->peer_connection_ids.end())
        {
            impl_->connection_state = connection_state::closing;
            co_return;
        }
        impl_->peer_connection_id = replacement->second.cid;
        impl_->application_paths.at(0U)->peer_connection_id =
            impl_->peer_connection_id;
    }
    co_return;
}

auto quic_connection::process_retire_connection_id_frame(const retire_connection_id_frame& frame)
    -> task<void>
{
    const auto retired = impl_->local_connection_ids.find(frame.sequence_number);
    if (retired == impl_->local_connection_ids.end())
    {
        impl_->connection_state = connection_state::closing;
        co_return;
    }
    const bool was_active = impl_->local_connection_id &&
        retired->second.cid == *impl_->local_connection_id;
    const auto retired_path_id = retired->second.path_id;
    impl_->cids.erase(retired->second.cid);
    impl_->local_cid_path_ids.erase(retired->second.cid);
    impl_->retired_local_connection_ids.push_back(retired->second);
    impl_->local_connection_ids.erase(retired);
    impl_->local_cid_route_generation.fetch_add(1U, std::memory_order_release);

    // RFC 9000 §5.1.2 requires replacement of a retired active CID.  Generate
    // both the routing CID and its stateless-reset token from the CSPRNG.
    if (was_active)
    {
        std::array<std::byte, max_cid_length> cid_bytes{};
        std::array<std::byte, 16> reset_token{};
        const auto cid_length = impl_->config.cid_length;
        if (cid_length == 0U || cid_length > max_cid_length ||
            RAND_bytes(reinterpret_cast<unsigned char*>(cid_bytes.data()), cid_length) != 1)
        {
            impl_->connection_state = connection_state::closing;
            co_return;
        }
        connection_id replacement{cid_bytes.data(), cid_length};
        auto generated = make_stateless_reset_token(impl_->config, replacement);
        if (!generated)
        {
            impl_->connection_state = connection_state::closing;
            co_return;
        }
        reset_token = *generated;
        const auto sequence = impl_->next_local_cid_sequence++;
        impl_->local_connection_ids.emplace(sequence,
            quic_connection_impl::local_cid_info{replacement, reset_token});
        impl_->local_cid_route_generation.fetch_add(1U, std::memory_order_release);
        impl_->cids.emplace(replacement, this);
        impl_->local_cid_path_ids.emplace(replacement, retired_path_id);
        impl_->local_connection_id = replacement;
        impl_->encoded_send_frames.push_back(encode_frame(new_connection_id_frame{
            sequence, 0U, replacement, reset_token}));
    }
    if (impl_->peer_transport_parameters_applied)
    {
        auto issued = issue_parallel_local_connection_ids();
        if (!issued)
            impl_->connection_state = connection_state::closing;
    }
    co_return;
}

auto quic_connection::process_stream_frame(const stream_frame& frame) -> task<void>
{
    process_stream_frame_state(frame);
    co_return;
}

auto quic_connection::process_stream_frame_state(const stream_frame& frame) -> void
{
    const bool locally_initiated = is_client_initiated(frame.stream_id) ==
        (impl_->connection_role == quic_role::client);
    if (locally_initiated && is_unidirectional(frame.stream_id))
    {
        impl_->queue_protocol_close(quic_errc::stream_state_error, frame_type::stream);
        return;
    }
    if (impl_->retired_streams.contains(frame.stream_id))
    {
        const auto sizes = impl_->retired_streams.find_final_sizes(frame.stream_id);
        if (!sizes)
            return;
        const auto final_size = sizes->received_final_size;
        if (frame.offset > final_size || frame.data.size() > final_size - frame.offset ||
            (frame.fin && frame.offset + frame.data.size() != final_size))
            impl_->queue_protocol_close(quic_errc::final_size_error, frame_type::stream);
        return;
    }
    auto it = impl_->streams.find(frame.stream_id);
    if (!impl_->pending_priority_streams.empty())
        impl_->pending_priority_streams.erase(frame.stream_id);
    if (it == impl_->streams.end())
    {
        const auto peer_initiated = is_client_initiated(frame.stream_id) !=
            (impl_->connection_role == quic_role::client);
        const auto peer_limit = is_bidirectional(frame.stream_id)
            ? impl_->local_max_streams_bidi
            : impl_->local_max_streams_uni;
        if (!peer_initiated || frame.stream_id / 4 + 1 > peer_limit)
        {
            impl_->queue_protocol_close(!peer_initiated ? quic_errc::stream_state_error
                : quic_errc::stream_limit_error, frame_type::stream);
            return;
        }
        it = impl_->acquire_peer_stream(frame.stream_id);
        // A peer-opened bidirectional stream uses the peer's bidi_local
        // credit for our replies. The local receive window is independent.
        // Retaining the stream's fallback cap stranded responses larger than
        // 256 KiB even when the authenticated peer advertised more credit.
        it->second.value->set_initial_send_limit(is_bidirectional(frame.stream_id)
                ? impl_->tls->received_transport_params().initial_max_stream_data_bidi_local
                : 0U);
        it->second.value->set_initial_receive_limit(impl_->config.max_stream_data);
        it->second.value->init();
        bool accepted{};
        if (impl_->defer_stream_wakeups)
        {
            channel<stream_id>::pending_resumption resumption;
            accepted = impl_->accepted_streams.try_send_deferred(frame.stream_id, resumption);
            if (resumption)
                impl_->deferred_accepts.push_back(resumption);
        }
        else
            accepted = impl_->accepted_streams.try_send(frame.stream_id);
        if (!accepted)
        {
            impl_->streams.erase(it);
            impl_->queue_protocol_close(quic_errc::internal_error, frame_type::stream);
            return;
        }
    }
    const auto highest = it->second.value->bytes_received();
    if (frame.offset > std::numeric_limits<std::uint64_t>::max() - frame.data.size())
    {
        impl_->queue_protocol_close(quic_errc::final_size_error, frame_type::stream);
        return;
    }
    const auto end = frame.offset + frame.data.size();
    if (impl_->received_stream_data > impl_->local_advertised_max_data ||
        (end > highest && end - highest >
            impl_->local_advertised_max_data - impl_->received_stream_data))
    {
        impl_->queue_protocol_close(quic_errc::flow_control_error, frame_type::stream);
        return;
    }
    const auto received_before = it->second.value->bytes_received();
    auto delivered = it->second.value->push_received(frame.offset, frame.data, frame.fin);
    if (!delivered)
    {
        impl_->queue_protocol_close(static_cast<quic_errc>(delivered.error().value()),
            frame_type::stream);
    }
    else
    {
        impl_->received_stream_data +=
            it->second.value->bytes_received() - received_before;
        const bool abandoned = it->second.value->receive_abandoned();
        std::shared_ptr<channel<std::monostate>> abandoned_readiness;
        channel<std::monostate>* readiness = it->second.readiness.get();
        if (abandoned && it->second.value->state() == stream_state::closed)
        {
            abandoned_readiness = it->second.readiness;
            readiness = abandoned_readiness.get();
            const auto final_size = it->second.value->bytes_received();
            const auto discarded = final_size - it->second.value->bytes_consumed();
            (void)it->second.value->reset_remote(final_size);
            impl_->return_receive_credit(discarded);
            (void)retire_stream(frame.stream_id);
        }
        if (impl_->defer_stream_wakeups)
        {
            // The waiter keeps its channel alive: it is suspended in it.
            channel<std::monostate>::pending_resumption resumption;
            (void)readiness->try_send_deferred({}, resumption);
            if (resumption)
                impl_->deferred_readiness.push_back(resumption);
        }
        else
            (void)readiness->try_send({});
    }
    return;
}

auto quic_connection::process_reset_stream_frame(const reset_stream_frame& frame) -> task<void>
{
    const bool locally_initiated = is_client_initiated(frame.stream_id) ==
        (impl_->connection_role == quic_role::client);
    if (locally_initiated && is_unidirectional(frame.stream_id))
    {
        impl_->queue_protocol_close(quic_errc::stream_state_error, frame_type::reset_stream);
        co_return;
    }
    if (impl_->retired_streams.contains(frame.stream_id))
    {
        if (const auto sizes = impl_->retired_streams.find_final_sizes(frame.stream_id);
            sizes && frame.final_size != sizes->received_final_size)
            impl_->queue_protocol_close(quic_errc::final_size_error, frame_type::reset_stream);
        co_return;
    }
    auto [it, inserted] = impl_->streams.try_emplace(frame.stream_id);
    impl_->pending_priority_streams.erase(frame.stream_id);
    if (inserted)
    {
        const auto limit = is_bidirectional(frame.stream_id)
            ? impl_->local_max_streams_bidi : impl_->local_max_streams_uni;
        if (locally_initiated || frame.stream_id / 4U + 1U > limit)
        {
            impl_->streams.erase(it);
            impl_->queue_protocol_close(locally_initiated ? quic_errc::stream_state_error
                : quic_errc::stream_limit_error, frame_type::reset_stream);
            co_return;
        }
        it->second.value = std::make_unique<quic_stream>(frame.stream_id,
            impl_->connection_role, is_bidirectional(frame.stream_id));
        it->second.value->set_initial_send_limit(is_bidirectional(frame.stream_id)
                ? impl_->tls->received_transport_params().initial_max_stream_data_bidi_local
                : 0U);
        it->second.value->set_initial_receive_limit(impl_->config.max_stream_data);
        it->second.value->init();
        it->second.readiness = std::make_shared<channel<std::monostate>>(1);
    }
    const auto received_before = it->second.value->bytes_received();
    const auto consumed_before = it->second.value->bytes_consumed();
    if (impl_->received_stream_data > impl_->local_advertised_max_data ||
        (frame.final_size > received_before && frame.final_size - received_before >
            impl_->local_advertised_max_data - impl_->received_stream_data))
    {
        impl_->queue_protocol_close(quic_errc::flow_control_error, frame_type::reset_stream);
        co_return;
    }
    const auto reset = it->second.value->reset_remote(frame.final_size);
    if (!reset)
        impl_->queue_protocol_close(static_cast<quic_errc>(reset.error().value()),
            frame_type::reset_stream);
    else
    {
        impl_->received_stream_data += frame.final_size - received_before;
        impl_->return_receive_credit(frame.final_size - consumed_before);
        impl_->remotely_cancelled_streams.insert(frame.stream_id);
        auto readiness = it->second.readiness;
        // Detach the observer before cancellation: its owner can unregister
        // itself as soon as cancel() resumes a pending QPACK wait.
        if (const auto observer = impl_->stream_cancellation_observers.find(frame.stream_id);
            observer != impl_->stream_cancellation_observers.end())
        {
            auto* token = observer->second;
            impl_->stream_cancellation_observers.erase(observer);
            token->cancel();
        }
        if (inserted && !impl_->accepted_streams.try_send(frame.stream_id))
            impl_->queue_protocol_close(quic_errc::internal_error, frame_type::reset_stream);
        (void)readiness->try_send({});
        const auto current = impl_->streams.find(frame.stream_id);
        if (current != impl_->streams.end() && current->second.value->receive_abandoned() &&
            current->second.value->state() == stream_state::closed)
            (void)retire_stream(frame.stream_id);
    }
    co_return;
}

auto quic_connection::process_stop_sending_frame(const stop_sending_frame& frame) -> task<void>
{
    const bool local = is_client_initiated(frame.stream_id) ==
        (impl_->connection_role == quic_role::client);
    if (is_unidirectional(frame.stream_id) && !local)
    {
        impl_->queue_protocol_close(quic_errc::stream_state_error, frame_type::stop_sending);
        co_return;
    }

    if (!impl_->retired_streams.contains(frame.stream_id))
        impl_->remotely_cancelled_streams.insert(frame.stream_id);
    if (const auto observer = impl_->stream_cancellation_observers.find(frame.stream_id);
        observer != impl_->stream_cancellation_observers.end())
    {
        auto* token = observer->second;
        impl_->stream_cancellation_observers.erase(observer);
        token->cancel();
    }
    const auto it = impl_->streams.find(frame.stream_id);
    if (it == impl_->streams.end())
    {
        if (impl_->retired_streams.contains(frame.stream_id))
        {
            if (const auto sizes = impl_->retired_streams.find_final_sizes(frame.stream_id))
                impl_->encoded_send_frames.push_back(encode_frame(reset_stream_frame{
                    frame.stream_id, frame.application_error_code,
                    sizes->sent_final_size}));
        }
        else
            impl_->queue_protocol_close(quic_errc::stream_state_error, frame_type::stop_sending);
        co_return;
    }
    if (it->second.has_deferred_reset)
        co_return; // The count-gated writer already owns this cancellation intent.
    if (impl_->can_defer_local_zero_send(frame.stream_id, it->second))
    {
        // STOP_SENDING cancels only our send direction. Keep the receive side
        // open and defer RESET0 until this local SID is actually authorized.
        it->second.value->stop_local();
        it->second.deferred_reset_error = frame.application_error_code;
        it->second.has_deferred_reset = true;
        it->second.deferred_reset_stop_peer = false;
        impl_->has_deferred_stream_cancellations = true;
        impl_->send_flush_requested.store(true, std::memory_order_release);
        (void)it->second.readiness->try_send({});
        co_return;
    }
    // The peer no longer accepts this send direction.  Stop queuing new
    // STREAM data and acknowledge the cancellation with RESET_STREAM.
    const auto final_size = it->second.value->bytes_sent();
    it->second.value->stop_local();
    impl_->encoded_send_frames.push_back(encode_frame(reset_stream_frame{
        frame.stream_id, frame.application_error_code, final_size}));
    co_return;
}

auto quic_connection::process_connection_close_frame(const connection_close_frame&) -> task<void>
{

    impl_->connection_state = connection_state::draining;
    impl_->draining_deadline = std::chrono::steady_clock::now() +
        std::max(impl_->recovery.pto_duration(),
            impl_->sending_application_path().recovery.pto_duration()) *
            3;
    close_transport(std::make_error_code(std::errc::not_connected),
        connection_state::draining);
    co_return;
}


} // namespace cnetmod::quic

    #endif // CNETMOD_ENABLE_QUIC
#endif // CNETMOD_HAS_SSL
