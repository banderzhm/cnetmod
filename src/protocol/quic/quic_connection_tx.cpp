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
namespace {
auto pending_stream_header(std::span<std::byte> output, std::uint64_t stream,
    std::uint64_t offset, std::size_t count, bool fin) -> std::size_t
{
    if (output.empty())
        return 0U;
    output[0] = static_cast<std::byte>(
        0x0aU | (offset != 0U ? 0x04U : 0U) | (fin ? 0x01U : 0U));
    std::size_t used = 1U;
    const auto append = [&](std::uint64_t value) noexcept -> bool
    {
        const auto encoded = encode_varint_to(value, output.subspan(used));
        if (!encoded)
            return false;
        used += *encoded;
        return true;
    };
    if (!append(stream) || (offset != 0U && !append(offset)) || !append(count))
        return 0U;
    return used;
}
} // namespace

#include "quic_connection_impl.inc"

auto quic_connection::handle_pto()
    -> task<std::expected<void, std::error_code>>
{
    struct pending_probe
    {
        std::vector<std::byte> packet;
        endpoint peer;
        udp::udp_socket* path_socket{};
    };

    std::vector<pending_probe> probes;
    // Build probe packets in the connection's serial state domain, but send
    // them after releasing it. Awaiting UDP writability here previously let a
    // timer stall the server listener's receive path.
    co_await impl_->receive_mutex.lock();
    quic_connection_impl::listener_state_guard receive_guard{*this, *impl_};
    const auto handshake_due = impl_->recovery.next_pto_deadline();
    const auto application_due = impl_->earliest_application_pto();
    const bool application_is_due = application_due && (!handshake_due || std::get<1>(*application_due) < handshake_due->first);
    const auto due = application_is_due
        ? std::optional{std::pair{std::get<1>(*application_due),
              std::get<2>(*application_due)}}
        : handshake_due;
    if (!due || due->first > std::chrono::steady_clock::now())
        co_return std::expected<void, std::error_code>{};

    const auto level = encryption_level_for(due->second);
    const bool path_scoped = level == encryption_level::application;
    if (path_scoped)
        impl_->sending_application_path_id = std::get<0>(*application_due);
    auto& application_path = impl_->sending_application_path();
    auto& recovery = path_scoped ? application_path.recovery : impl_->recovery;
    // This selected application-space deadline is based on the latest
    // ACK-eliciting send, at or after this still-live PMTU probe's send.
    // Cover reliable-data PTOs too; their original probe record stays live.
    if (path_scoped && application_path.path_mtu_probe_in_flight)
        application_path.path_mtu_fast_probe = false;

    // RFC 9002 §6.2.4: PTO sends probes and retains the original packets as
    // in-flight.  Do not erase their metadata here; a later ACK may still
    // acknowledge either original or probe packet.
    // Prefer the newest outstanding retransmittable state.  Flow-control
    // frames carry absolute monotonic limits; probing the oldest MAX_STREAMS
    // value can leave a peer blocked even though a newer limit is already in
    // flight.  Packets whose frames were delivered through another PTO copy
    // remain in the map only for congestion accounting and are skipped.
    const auto probe_frames = recovery.newest_probe_frames(due->second);
    if (!probe_frames)
    {
        // Packets containing only PMTU PING/padding or RFC 9221 DATAGRAM
        // data have no retransmittable application frame. Retire them at
        // PTO instead of leaving the same already-due deadline armed forever;
        // that would spin the connection driver and starve unrelated work on
        // the executor. A failed PMTU probe is retried only after its bounded
        // per-path interval, while unreliable DATAGRAM data is discarded.
        if (path_scoped)
        {
            const auto now = std::chrono::steady_clock::now();
            for (const auto target : recovery.discard_non_retransmittable(
                     pn_space::application))
            {
                if (application_path.path_mtu_probe_in_flight &&
                    *application_path.path_mtu_probe_in_flight == target)
                {
                    application_path.path_mtu_probe_in_flight.reset();
                    application_path.next_path_mtu_probe_at = now +
                        impl_->config.path_mtu_probe_interval;
                }
            }
        }
        co_return std::expected<void, std::error_code>{};
    }
    recovery.on_pto_expired(due->second);

    constexpr std::size_t probe_count = 2;
    for (std::size_t probe = 0; probe < probe_count; ++probe)
    {
        if (level == encryption_level::application)
        {
            probe_frames->for_each_reverse(
                [this](const auto& frame)
                {
                    impl_->encoded_send_frames.push_front(frame);
                });
            // MAX_STREAMS carries absolute monotonic state and a peer is not
            // required to emit STREAMS_BLOCKED when the newest update is
            // lost.  Include the current limits in every application PTO so
            // stream creation cannot deadlock behind a lost credit packet.
            impl_->encoded_send_frames.push_front(encode_frame(max_streams_frame{
                impl_->local_max_streams_uni, false}));
            impl_->encoded_send_frames.push_front(encode_frame(max_streams_frame{
                impl_->local_max_streams_bidi, true}));
            impl_->encoded_send_frames.push_front(encode_frame(ping_frame{}));
            auto packet = pack_one_rtt_packet(true);
            if (!packet)
                co_return std::unexpected(packet.error());
            if (!packet->empty())
                probes.push_back(
                    {std::move(*packet), application_path.peer, application_path.path_socket});
        }
        else
        {
            auto& pending = impl_->retransmit_crypto_frames[level_index(level)];
            probe_frames->for_each_reverse(
                [&pending](const auto& frame)
                {
                    pending.push_front(frame.owned_bytes());
                });
            auto packet = level == encryption_level::initial
                ? pack_initial_packet()
                : pack_handshake_packet();
            if (!packet.empty())
                probes.push_back({std::move(packet), impl_->peer, nullptr});
        }
    }
    receive_guard.unlock_and_notify();
    for (const auto& probe : probes)
    {
        const auto sent = co_await send_datagram(probe.packet, probe.peer, probe.path_socket);
        if (!sent && !probe.path_socket && is_terminal_udp_send_error(sent.error()))
        {
            co_return std::unexpected(sent.error());
        }
    }
    co_return std::expected<void, std::error_code>{};
}

auto quic_connection::pack_and_send_packet()
    -> task<std::expected<void, std::error_code>>
{
    std::vector<std::byte> packet;
    endpoint peer;
    udp::udp_socket* path_socket{};
    std::optional<time_point> timer_deadline;
    {
        co_await impl_->receive_mutex.lock();
        async_lock_guard guard{impl_->receive_mutex, std::adopt_lock};
        // Prefer the ACK's own path while it is usable.  Once that path has
        // been abandoned, draft multipath QUIC requires its PATH_ACK to be
        // carried by another live path; select the normal scheduler path in
        // that case rather than dropping the acknowledgement.
        const auto pending_ack_path = impl_->path_with_pending_ack();
        const auto preferred_control_path = pending_ack_path
            ? pending_ack_path
            : impl_->path_with_pending_mtu_probe();
        const auto preferred_path = preferred_control_path &&
                impl_->path_can_carry_application_packet(*preferred_control_path)
            ? *preferred_control_path
            : impl_->select_application_path_for_send();
        std::vector<std::uint32_t> candidates{preferred_path};
        // A full cwnd on one path must not strand frames that another
        // validated path can send immediately.  `pack_one_rtt_packet()` puts
        // a rejected frame back in its original priority queue, so trying the
        // remaining paths here is lossless and does not require a second
        // producer wakeup.
        for (const auto& [path_id, state] : impl_->application_paths)
        {
            if (path_id == preferred_path || state->locally_abandoned ||
                state->peer_abandoned || !state->validated ||
                !impl_->path_peer_connection_id(*state))
                continue;
            candidates.push_back(path_id);
        }
        for (const auto path_id : candidates)
        {
            impl_->sending_application_path_id = path_id;
            packet = pack_zero_rtt_packet();
            if (packet.empty())
            {
                auto built = pack_one_rtt_packet();
                if (!built)
                    co_return std::unexpected(built.error());
                packet = std::move(*built);
            }
            if (!packet.empty())
            {
                peer = impl_->sending_application_path().peer;
                path_socket = impl_->sending_application_path().path_socket;
                break;
            }
        }
        if (!packet.empty() && impl_->timer_deadline_observer)
            timer_deadline = next_timer_deadline();
    }
    if (timer_deadline)
        impl_->publish_timer_deadline(timer_deadline);
    if (packet.empty())
        co_return std::expected<void, std::error_code>{};
    co_await await_application_pacing(packet.size());
    const auto sent = co_await send_datagram(packet, peer, path_socket);
    if (!sent && !path_socket && is_terminal_udp_send_error(sent.error()))
        co_return std::unexpected(sent.error());
    co_return std::expected<void, std::error_code>{};
}

auto quic_connection::pack_and_send_packets()
    -> task<std::expected<void, std::error_code>>
{
    struct pending_datagram
    {
        std::vector<std::byte> packet;
        endpoint peer;
    };

    // Both arrays live on the flush coroutine's stack: a batch is bounded by
    // max_send_batch_datagrams, so neither needs a heap allocation per flush.
    std::array<pending_datagram, quic_connection_impl::max_send_batch_datagrams>
        pending{};
    std::size_t pending_count{};
    bool primary_socket_only{};
    std::optional<time_point> timer_deadline;
    {
        co_await impl_->receive_mutex.lock();
        async_lock_guard guard{impl_->receive_mutex, std::adopt_lock};

        // The batch API operates on one socket/context. The normal HTTP/3
        // path has exactly path 0 on the connection socket; Multipath keeps
        // the established packet-at-a-time path, including its per-path
        // scheduler and application-owned socket support.
        if (impl_->application_paths.size() != 1U ||
            !impl_->application_paths.contains(0U))
        {
            primary_socket_only = false;
        }
        else
        {
            primary_socket_only = true;
            impl_->sending_application_path_id = 0U;
            const auto batch_now = std::chrono::steady_clock::now();
            for (std::size_t index{};
                index < quic_connection_impl::max_send_batch_datagrams; ++index)
            {
                auto packet = pack_zero_rtt_packet();
                if (packet.empty())
                {
                    auto built = pack_one_rtt_packet(false,
                        std::move(impl_->application_packet_storage[index]),
                        std::addressof(impl_->application_payload_storage[index]),
                        batch_now);
                    // No datagram in this batch has been submitted yet. Abort
                    // the entire local prefix before pacing, observers, or UDP;
                    // the caller closes recovery after this lock is released.
                    if (!built)
                        co_return std::unexpected(built.error());
                    packet = std::move(*built);
                }
                if (packet.empty())
                {
                    impl_->application_packet_storage[index] = std::move(packet);
                    break;
                }
                pending[pending_count++] = {std::move(packet),
                    impl_->sending_application_path().peer};
            }
        }
        if (pending_count != 0U && impl_->timer_deadline_observer)
            timer_deadline = next_timer_deadline();
    }
    if (timer_deadline)
        impl_->publish_timer_deadline(timer_deadline);
    if (!primary_socket_only)
    {
        co_return co_await pack_and_send_packet();
    }
    if (pending_count == 0U)
        co_return std::expected<void, std::error_code>{};

    // The packer has already limited this burst to the path's available
    // congestion window. Reserve its aggregate pacing credit with one timer,
    // then submit the admitted packets together. Sleeping once for the total
    // byte budget preserves the controller's average rate without creating a
    // timer and an io_uring wakeup for every UDP packet.
    std::size_t paced_bytes{};
    for (std::size_t index{}; index < pending_count; ++index)
        paced_bytes += pending[index].packet.size();
    co_await await_application_pacing(paced_bytes);

    std::array<udp_send_datagram, quic_connection_impl::max_send_batch_datagrams>
        datagrams{};
    for (std::size_t index{}; index < pending_count; ++index)
    {
        datagrams[index] = {const_buffer{pending[index].packet.data(),
                                             pending[index].packet.size()},
            pending[index].peer};
    }
    // async_sendto_batch preserves partial submission and retries the unsent
    // suffix after readiness. Packet metadata was already marked in-flight by
    // the packer, exactly as on the pre-existing single-send path.
    const auto sent = co_await send_datagram_batch(
        std::span<const udp_send_datagram>{datagrams.data(), pending_count});
    if (!sent && is_terminal_udp_send_error(sent.error()))
        co_return std::unexpected(sent.error());
    for (std::size_t index{}; index < pending_count; ++index)
    {
        pending[index].packet.clear();
        impl_->application_packet_storage[index] =
            std::move(pending[index].packet);
    }
    co_return std::expected<void, std::error_code>{};
}

auto quic_connection::send_initial_packets()
    -> task<std::expected<std::size_t, std::error_code>>
{
    std::size_t packet_count{};
    while (true)
    {
        auto packet = pack_initial_packet();
        if (packet.empty())
            break;
        auto sent = co_await send_datagram(packet, impl_->peer);
        if (!sent)
            co_return std::unexpected(sent.error());
        ++packet_count;
    }
    co_return packet_count;
}

auto quic_connection::send_handshake_packets()
    -> task<std::expected<std::size_t, std::error_code>>
{
    std::size_t packet_count{};
    while (true)
    {
        auto packet = pack_handshake_packet();
        if (packet.empty())
            break;
        auto sent = co_await send_datagram(packet, impl_->peer);
        if (!sent)
            co_return std::unexpected(sent.error());
        ++packet_count;
    }
    co_return packet_count;
}

auto quic_connection::pack_zero_rtt_packet() -> std::vector<std::byte>
{
    if (impl_->connection_role != quic_role::client || !impl_->local_connection_id ||
        !impl_->tls || impl_->early_data_send_frames.empty() ||
        impl_->tls->early_data_status() != early_data_state::pending ||
        impl_->tls->write_keys(encryption_level::application))
        return {};

    const auto* destination_cid = impl_->peer_connection_id
        ? std::addressof(*impl_->peer_connection_id)
        : impl_->initial_destination_id ? std::addressof(*impl_->initial_destination_id)
                                        : nullptr;
    if (!destination_cid)
        return {};

    const auto* keys = impl_->tls->write_keys(encryption_level::early_data);
    if (!keys)
        return {};

    auto& path = impl_->sending_application_path();

    std::vector<std::byte> payload;
    std::vector<std::vector<std::byte>> frames;
    // Reserve the largest CID/length encoding so a Retry with a longer CID
    // never invalidates already-fragmented early STREAM frames.
    const auto overhead = 1U + 4U + 1U + 20U + 1U + 20U + 8U + 4U + keys->tag_len;
    const auto payload_budget = max_udp_payload - overhead;
    while (!impl_->early_data_send_frames.empty() &&
        impl_->early_data_send_frames.front().size() <= payload_budget - payload.size())
    {
        auto frame = std::move(impl_->early_data_send_frames.front());
        impl_->early_data_send_frames.pop_front();
        payload.insert(payload.end(), frame.begin(), frame.end());
        frames.push_back(std::move(frame));
    }
    if (payload.empty())
        return {};
    if (!path.recovery.can_send_datagram(payload.size() + overhead))
    {
        for (auto it = frames.rbegin(); it != frames.rend(); ++it)
            impl_->early_data_send_frames.push_front(std::move(*it));
        return {};
    }


    constexpr std::size_t pn_length = 4;
    const auto packet_number = path.next_send_packet_number++;
    const auto length = encode_varint(pn_length + payload.size() + keys->tag_len);
    if (!length)
        return {};

    std::vector<std::byte> packet;
    packet.reserve(1 + 4 + 2 + destination_cid->size() +
        impl_->local_connection_id->size() + length->second + pn_length +
        payload.size() + keys->tag_len);
    const auto type_bits = impl_->version == quic_version::v2 ? 0x20U : 0x10U;
    packet.push_back(static_cast<std::byte>(0xc0U | type_bits | 0x03U));
    const auto version = static_cast<std::uint32_t>(impl_->version);
    for (int shift = 24; shift >= 0; shift -= 8)
        packet.push_back(static_cast<std::byte>((version >> shift) & 0xffU));
    packet.push_back(static_cast<std::byte>(destination_cid->size()));
    packet.insert(packet.end(), destination_cid->data(),
        destination_cid->data() + destination_cid->size());
    packet.push_back(static_cast<std::byte>(impl_->local_connection_id->size()));
    packet.insert(packet.end(), impl_->local_connection_id->data(),
        impl_->local_connection_id->data() + impl_->local_connection_id->size());
    packet.insert(packet.end(), length->first.begin(), length->first.begin() + length->second);
    for (int shift = 24; shift >= 0; shift -= 8)
        packet.push_back(static_cast<std::byte>((packet_number >> shift) & 0xffU));
    const auto pn_offset = packet.size() - pn_length;
    if (!append_sealed_payload(*keys, payload, packet, packet_number, path.id))
    {
        for (auto it = frames.rbegin(); it != frames.rend(); ++it)
            impl_->early_data_send_frames.push_front(std::move(*it));
        return {};
    }
    if (!protect_header(*keys, packet, pn_offset, true))
    {
        for (auto it = frames.rbegin(); it != frames.rend(); ++it)
            impl_->early_data_send_frames.push_front(std::move(*it));
        return {};
    }
    retransmittable_frame_storage recovery_frames;
    for (auto& frame : frames)
        recovery_frames.push_back(quic_connection_impl::early_frame(std::move(frame)));
    path.recovery.on_packet_sent(packet_number, packet.size(),
        std::chrono::steady_clock::now(), true, pn_space::application,
        std::move(recovery_frames));
    return packet;
}

auto quic_connection::await_application_pacing(std::size_t packet_size) -> task<void>
{
    auto& path = impl_->sending_application_path();
    const auto& peer_address = path.peer.address();
    // Loopback has no physical bottleneck queue to protect with timer-based
    // pacing. Congestion-window admission still bounds each burst, while
    // avoiding sub-millisecond timer wakeups that only delay local IPC.
    if ((peer_address.is_v4() && peer_address.to_v4().is_loopback()) ||
        (peer_address.is_v6() && peer_address.to_v6().is_loopback()))
        co_return;
    const auto rate = path.recovery.pacing_rate();
    if (!rate || !std::isfinite(*rate) || *rate <= 0.0)
        co_return;

    const auto now = std::chrono::steady_clock::now();
    const auto burst_capacity = static_cast<double>(path.recovery.congestion_window());
    if (!path.pacing_credit_updated_at)
    {
        path.pacing_credit_updated_at = now;
        path.pacing_credit_bytes = burst_capacity;
    }
    else if (*path.pacing_credit_updated_at < now)
    {
        const auto elapsed = std::chrono::duration<double>(
            now - *path.pacing_credit_updated_at)
                                 .count();
        path.pacing_credit_bytes = std::min(
            burst_capacity, path.pacing_credit_bytes + elapsed * *rate);
        path.pacing_credit_updated_at = now;
    }

    const auto bytes = static_cast<double>(packet_size);
    if (path.pacing_credit_bytes >= bytes)
    {
        path.pacing_credit_bytes -= bytes;
        co_return;
    }

    const auto reservation_time = std::max(now, *path.pacing_credit_updated_at);
    const auto wait = std::chrono::duration<double>(
        (bytes - path.pacing_credit_bytes) / *rate);
    const auto deadline = reservation_time +
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(wait);
    path.pacing_credit_bytes = 0.0;
    path.pacing_credit_updated_at = deadline;
    if (deadline > now)
    {
        co_await async_sleep(impl_->ctx, deadline - now);
    }
    co_return;
}

auto quic_connection::try_reserve_application_pacing(std::size_t packet_size)
    -> bool
{
    auto& path = impl_->sending_application_path();
    const auto& peer_address = path.peer.address();
    if ((peer_address.is_v4() && peer_address.to_v4().is_loopback()) ||
        (peer_address.is_v6() && peer_address.to_v6().is_loopback()))
        return true;
    const auto rate = path.recovery.pacing_rate();
    if (!rate || !std::isfinite(*rate) || *rate <= 0.0)
        return true;

    const auto now = std::chrono::steady_clock::now();
    const auto burst_capacity = static_cast<double>(path.recovery.congestion_window());
    if (!path.pacing_credit_updated_at)
    {
        path.pacing_credit_updated_at = now;
        path.pacing_credit_bytes = burst_capacity;
    }
    else if (*path.pacing_credit_updated_at < now)
    {
        const auto elapsed = std::chrono::duration<double>(
            now - *path.pacing_credit_updated_at)
                                 .count();
        path.pacing_credit_bytes = std::min(
            burst_capacity, path.pacing_credit_bytes + elapsed * *rate);
        path.pacing_credit_updated_at = now;
    }

    const auto bytes = static_cast<double>(packet_size);
    if (path.pacing_credit_bytes < bytes)
        return false;
    path.pacing_credit_bytes -= bytes;
    return true;
}

auto quic_connection::pack_initial_packet() -> std::vector<std::byte>
{
    if (!impl_->initial_keys || !impl_->local_connection_id || !impl_->tls ||
        (impl_->connection_role == quic_role::server && !impl_->peer_connection_id))
        return {};
    const auto& destination_id = impl_->connection_role == quic_role::client
        ? *impl_->initial_destination_id
        : *impl_->peer_connection_id;
    constexpr std::size_t pn_length = 4;
    constexpr std::size_t tag_length = 16;
    const auto retry_token_length = encode_varint(impl_->retry_token.size());
    if (!retry_token_length)
        return {};
    const std::size_t fixed_header = 1 + 4 + 1 + destination_id.size() +
        1 + impl_->local_connection_id->size() + retry_token_length->second +
        impl_->retry_token.size();
    constexpr std::size_t length_field_size = 2;
    if (fixed_header + length_field_size + pn_length + tag_length >= max_udp_payload)
        return {};
    const auto maximum_payload = max_udp_payload - fixed_header -
        length_field_size - pn_length - tag_length;

    std::vector<std::byte> payload;
    retransmittable_frame_storage retransmittable_frames;
    auto& retransmit = impl_->retransmit_crypto_frames[level_index(encryption_level::initial)];
    if (retransmit.empty())
    {
        const auto crypto = impl_->tls->take_handshake_data(encryption_level::initial);
        if (!crypto.empty() && !queue_crypto_frames(crypto, impl_->next_send_crypto_offset[level_index(encryption_level::initial)], maximum_payload, retransmit))
            return {};
    }
    if (!retransmit.empty())
    {
        if (!fit_front_crypto_frame(retransmit, maximum_payload))
            return {};
        auto frame = std::move(retransmit.front());
        retransmit.pop_front();
        payload.insert(payload.end(), frame.begin(), frame.end());
        retransmittable_frames.push_back(std::move(frame));
    }
    auto& received =
        impl_->received_ack_eliciting_packet_numbers[level_index(encryption_level::initial)];
    if (auto ack = take_ack_frame(received))
    {
        const auto ack_begin = payload.size();
        append_ack_frame(payload, *ack);
        if (payload.size() <= maximum_payload)
            received.clear();
        else
            payload.resize(ack_begin);
    }
    if (payload.empty())
        return {};
    // Initial datagrams must be at least 1200 octets (RFC 9000 §14.1).  The
    // padding is authenticated and therefore added before sealing.
    const auto minimum_payload = min_initial_pkt_size > fixed_header +
                length_field_size + pn_length + tag_length
        ? min_initial_pkt_size - fixed_header - length_field_size - pn_length - tag_length
        : 0;
    if (payload.size() < minimum_payload)
        payload.resize(minimum_payload, std::byte{0});
    const auto payload_length = payload.size() + pn_length + tag_length;
    auto length = encode_varint(payload_length);
    if (!length)
        return {};
    std::vector<std::byte> header;
    header.reserve(fixed_header + length->second + pn_length);
    const auto is_v2 = impl_->version == quic_version::v2;
    header.push_back(is_v2 ? std::byte{0xd3} : std::byte{0xc3});
    const auto version = static_cast<std::uint32_t>(impl_->version);
    for (int shift = 24; shift >= 0; shift -= 8)
        header.push_back(static_cast<std::byte>((version >> shift) & 0xffU));
    header.push_back(static_cast<std::byte>(destination_id.size()));
    header.insert(header.end(), destination_id.data(), destination_id.data() + destination_id.size());
    header.push_back(static_cast<std::byte>(impl_->local_connection_id->size()));
    header.insert(header.end(), impl_->local_connection_id->data(),
        impl_->local_connection_id->data() + impl_->local_connection_id->size());
    header.insert(header.end(), retry_token_length->first.begin(),
        retry_token_length->first.begin() + retry_token_length->second);
    header.insert(header.end(), impl_->retry_token.begin(), impl_->retry_token.end());
    header.insert(header.end(), length->first.begin(), length->first.begin() + length->second);
    const auto packet_number =
        impl_->next_send_packet_number[level_index(encryption_level::initial)]++;
    for (int shift = 24; shift >= 0; shift -= 8)
        header.push_back(static_cast<std::byte>((packet_number >> shift) & 0xffU));
    const auto& write_keys = impl_->connection_role == quic_role::client
        ? impl_->initial_keys->client
        : impl_->initial_keys->server;
    const auto pn_offset = header.size() - pn_length;
    if (!append_sealed_payload(write_keys, payload, header, packet_number))
        return {};
    if (!protect_header(write_keys, header, pn_offset, true))
        return {};
    const auto ack_eliciting = !retransmittable_frames.empty();
    impl_->recovery.on_packet_sent(packet_number, header.size(),
        std::chrono::steady_clock::now(), ack_eliciting, pn_space::initial,
        std::move(retransmittable_frames));
    return header;
}

auto quic_connection::pack_handshake_packet() -> std::vector<std::byte>
{
    if (!impl_->local_connection_id || !impl_->peer_connection_id || !impl_->tls)
        return {};
    const auto* keys = impl_->tls->write_keys(encryption_level::handshake);
    if (!keys)
        return {};
    constexpr std::size_t pn_length = 4;
    constexpr std::size_t tag_length = 16;
    constexpr std::size_t length_field_size = 2;
    const std::size_t fixed_header = 1 + 4 + 1 +
        impl_->peer_connection_id->size() + 1 + impl_->local_connection_id->size();
    if (fixed_header + length_field_size + pn_length + tag_length >= max_udp_payload)
        return {};
    const auto maximum_payload = max_udp_payload - fixed_header -
        length_field_size - pn_length - tag_length;

    std::vector<std::byte> payload;
    retransmittable_frame_storage retransmittable_frames;
    auto& retransmit = impl_->retransmit_crypto_frames[level_index(encryption_level::handshake)];
    if (retransmit.empty())
    {
        const auto crypto = impl_->tls->take_handshake_data(encryption_level::handshake);
        if (!crypto.empty() && !queue_crypto_frames(crypto, impl_->next_send_crypto_offset[level_index(encryption_level::handshake)], maximum_payload, retransmit))
            return {};
    }
    if (!retransmit.empty())
    {
        if (!fit_front_crypto_frame(retransmit, maximum_payload))
            return {};
        auto frame = std::move(retransmit.front());
        retransmit.pop_front();
        payload.insert(payload.end(), frame.begin(), frame.end());
        retransmittable_frames.push_back(std::move(frame));
    }
    auto& received =
        impl_->received_ack_eliciting_packet_numbers[level_index(encryption_level::handshake)];
    if (auto ack = take_ack_frame(received))
    {
        const auto ack_begin = payload.size();
        append_ack_frame(payload, *ack);
        if (payload.size() <= maximum_payload)
            received.clear();
        else
            payload.resize(ack_begin);
    }
    if (payload.empty())
        return {};
    auto length = encode_varint(payload.size() + pn_length + tag_length);
    if (!length)
        return {};
    std::vector<std::byte> header;
    header.reserve(1 + 4 + 1 + impl_->peer_connection_id->size() + 1 +
        impl_->local_connection_id->size() + length->second + pn_length +
        payload.size() + tag_length);
    header.push_back(impl_->version == quic_version::v2 ? std::byte{0xf3} : std::byte{0xe3});
    const auto version = static_cast<std::uint32_t>(impl_->version);
    for (int shift = 24; shift >= 0; shift -= 8)
        header.push_back(static_cast<std::byte>((version >> shift) & 0xffU));
    header.push_back(static_cast<std::byte>(impl_->peer_connection_id->size()));
    header.insert(header.end(), impl_->peer_connection_id->data(),
        impl_->peer_connection_id->data() + impl_->peer_connection_id->size());
    header.push_back(static_cast<std::byte>(impl_->local_connection_id->size()));
    header.insert(header.end(), impl_->local_connection_id->data(),
        impl_->local_connection_id->data() + impl_->local_connection_id->size());
    header.insert(header.end(), length->first.begin(), length->first.begin() + length->second);
    const auto packet_number =
        impl_->next_send_packet_number[level_index(encryption_level::handshake)]++;
    for (int shift = 24; shift >= 0; shift -= 8)
        header.push_back(static_cast<std::byte>((packet_number >> shift) & 0xffU));
    const auto pn_offset = header.size() - pn_length;
    if (!append_sealed_payload(*keys, payload, header, packet_number))
        return {};
    if (!protect_header(*keys, header, pn_offset, true))
        return {};
    const auto ack_eliciting = !retransmittable_frames.empty();
    impl_->recovery.on_packet_sent(packet_number, header.size(),
        std::chrono::steady_clock::now(), ack_eliciting, pn_space::handshake,
        std::move(retransmittable_frames));
    return header;
}

auto quic_connection::pack_one_rtt_packet(bool pto_probe,
    std::vector<std::byte> packet_storage,
    std::vector<std::byte>* payload_storage,
    std::optional<time_point> batch_now)
    -> std::expected<std::vector<std::byte>, std::error_code>
{
    if (!impl_->tls)
        return {};
    const auto* keys = impl_->tls->write_keys(encryption_level::application);
    if (!keys)
        return {};

    auto& path = impl_->sending_application_path();
    const auto* destination_cid = impl_->path_peer_connection_id(path);
    if (!destination_cid || path.locally_abandoned || path.peer_abandoned)
        return {};

    // Assemble plaintext after the reserved header and seal that same
    // storage in place. The private scratch parameter stays for compatibility.
    (void)payload_storage;
    constexpr std::size_t pn_length = 4U;
    const auto header_size = 1U + destination_cid->size() + pn_length;
    const auto application_level = level_index(encryption_level::application);
    const auto payload_budget = impl_->packet_payload_budget(path);
    auto& payload = packet_storage;
    payload.clear();
    payload.reserve(header_size + payload_budget + keys->tag_len);
    payload.resize(header_size);
    // PATH_ACK explicitly identifies the source packet-number space.  This
    // matters during PATH_ABANDON: the source can be in its three-PTO grace
    // period while this packet is sent on a different validated path.
    auto* ack_source = std::addressof(path);
    if (impl_->multipath_negotiated)
    {
        if (const auto pending = impl_->path_with_pending_ack())
            ack_source = impl_->application_paths.at(*pending).get();
    }
    const auto ack = take_ack_frame(ack_source->received_ack_eliciting_packet_numbers);
    if (ack)
    {
        if (impl_->multipath_negotiated)
            append_path_ack_frame(payload, path_ack_frame{ack_source->id, *ack});
        else
            append_ack_frame(payload, *ack);
    }
    retransmittable_frame_storage retransmittable_frames;

    // Keep the priority metadata separate from the retransmission bytes. It
    // lets a packet rejected by congestion control return a STREAM frame to
    // its original priority class instead of silently demoting it into the
    // generic FIFO queue.
    struct scheduled_stream_frame_metadata
    {
        stream_id stream{};
        std::uint8_t urgency{};
        bool default_fifo{};
        bool selection_reserved{};
    };

    using scheduled_metadata_entry =
        std::pair<std::size_t, scheduled_stream_frame_metadata>;
    constexpr std::size_t inline_metadata_capacity = 8U;
    std::array<scheduled_metadata_entry, inline_metadata_capacity> inline_scheduled_metadata;
    std::size_t inline_scheduled_metadata_count{};
    std::vector<scheduled_metadata_entry> overflow_scheduled_metadata;
    const auto remember_scheduled_metadata =
        [&inline_scheduled_metadata, &inline_scheduled_metadata_count,
         &overflow_scheduled_metadata](
            std::size_t index, scheduled_stream_frame_metadata metadata)
    {
        if (inline_scheduled_metadata_count < inline_metadata_capacity)
            inline_scheduled_metadata[inline_scheduled_metadata_count++] = {index, metadata};
        else
            overflow_scheduled_metadata.emplace_back(index, metadata);
    };
    const auto scheduled_metadata_for =
        [&inline_scheduled_metadata, &inline_scheduled_metadata_count,
         &overflow_scheduled_metadata](
            std::size_t index) -> const scheduled_stream_frame_metadata*
    {
        for (std::size_t i = 0U; i < inline_scheduled_metadata_count; ++i)
        {
            if (inline_scheduled_metadata[i].first == index)
                return std::addressof(inline_scheduled_metadata[i].second);
        }
        const auto found = std::ranges::find(overflow_scheduled_metadata,
            index, &scheduled_metadata_entry::first);
        return found == overflow_scheduled_metadata.end()
            ? nullptr
            : std::addressof(found->second);
    };
    // Preserve the existing PTO exception; defer optional PMTU enlargement
    // when an ordinary packet lacks credit, leaving validated-size work free.
    std::optional<std::size_t> path_mtu_probe_target;
    if (path.path_mtu_probe_target &&
        (pto_probe || path.recovery.can_send_datagram(*path.path_mtu_probe_target)))
        path_mtu_probe_target = path.path_mtu_probe_target;
    const bool contains_path_mtu_probe = path_mtu_probe_target.has_value();
    if (contains_path_mtu_probe)
    {
        // A padded PING is an RFC 9000 ack-eliciting PMTU probe. It is never
        // retransmitted as application work: its one purpose is to establish
        // that this exact UDP payload reached the peer.
        const auto ping = encode_frame(ping_frame{});
        payload.insert(payload.end(), ping.begin(), ping.end());
    }
    if (impl_->connection_role == quic_role::server)
    {
        auto& retransmit_crypto = impl_->retransmit_crypto_frames[application_level];
        if (!retransmit_crypto.empty())
        {
            auto frame = std::move(retransmit_crypto.front());
            retransmit_crypto.pop_front();
            payload.insert(payload.end(), frame.begin(), frame.end());
            retransmittable_frames.push_back(
                quic_send_frame{std::move(frame)});
        }
        else
        {
            const auto crypto = impl_->tls->take_handshake_data(encryption_level::application);
            if (!crypto.empty())
            {
                auto frame = encode_frame(crypto_frame{
                    impl_->next_send_crypto_offset[application_level], crypto});
                impl_->next_send_crypto_offset[application_level] += crypto.size();
                payload.insert(payload.end(), frame.begin(), frame.end());
                retransmittable_frames.push_back(
                    quic_send_frame{std::move(frame)});
            }
        }
    }
    const bool selection_reserved = impl_->stream_scheduler.has_pending_writes();
    if (selection_reserved)
        impl_->stream_scheduler.begin_packet_selection();
    const bool credit_sized_ranges = selection_reserved && !pto_probe &&
        !contains_path_mtu_probe && impl_->encoded_send_frames.empty() &&
        retransmittable_frames.empty() && impl_->unreliable_send_frames.empty() &&
        impl_->connection_state == connection_state::connected;
    const auto range_credit = credit_sized_ranges ? path.recovery.remaining_send_credit() : 0U;
    // Select materialization once; eager packets carry no virtual/defer state.
    struct deferred_materialization_state
    {
        std::size_t virtual_payload_size;
        std::optional<std::size_t> deferred_reliable_begin;
    };
    bool contains_connection_close = false;
    bool contains_unreliable_datagram = false;
    auto materialize = [&]<bool Defer>(auto state) -> std::size_t
    {
        const auto selected_size = [&]() -> std::size_t
        {
            if constexpr (Defer)
                return state.virtual_payload_size;
            else
                return payload.size();
        };
        while ((!impl_->encoded_send_frames.empty() || impl_->has_prioritized_stream_frames()) &&
            (selected_size() - header_size) < payload_budget)
        {
            quic_send_frame frame;
            std::optional<scheduled_stream_frame_metadata> frame_metadata;
            if (!impl_->encoded_send_frames.empty())
            {
                frame = std::move(impl_->encoded_send_frames.front());
                impl_->encoded_send_frames.pop_front();
            }
            else
            {
                const auto remaining_budget = payload_budget - (selected_size() - header_size);
                if (remaining_budget < 4U)
                    break;
                std::optional<std::size_t> pending_credit;
                if (credit_sized_ranges)
                {
                    const auto occupied = selected_size() + keys->tag_len;
                    pending_credit = range_credit > occupied ? range_credit - occupied : 0U;
                }
                auto scheduled = selection_reserved
                    ? impl_->stream_scheduler.take_selected_frame(
                          remaining_budget, pending_credit)
                    : impl_->take_prioritized_stream_frame();
                if (!scheduled)
                    break;
                frame = std::move(scheduled->frame);
                frame_metadata.emplace(scheduled_stream_frame_metadata{
                    scheduled->stream, scheduled->urgency, scheduled->default_fifo, selection_reserved});
            }
            // The next frame must fit as a whole. Checking only the current
            // payload length can coalesce two full STREAM fragments into an
            // oversized UDP datagram and strand a multi-packet response.
            if (frame.size() > payload_budget - (selected_size() - header_size))
            {
                if (frame_metadata)
                {
                    auto restored = scheduled_quic_frame{
                        frame_metadata->stream, frame_metadata->urgency,
                        frame_metadata->default_fifo, std::move(frame)};
                    if (frame_metadata->selection_reserved)
                        impl_->stream_scheduler.rollback_selected_frame(std::move(restored));
                    else
                        impl_->requeue_prioritized_stream_frame(std::move(restored));
                }
                else
                {
                    impl_->encoded_send_frames.push_front(std::move(frame));
                }
                break;
            }
            if constexpr (Defer)
            {
                state.virtual_payload_size += frame.size();
                if (!state.deferred_reliable_begin &&
                    !path.recovery.can_send_datagram(selected_size() + keys->tag_len))
                    state.deferred_reliable_begin = retransmittable_frames.size();
                if (!state.deferred_reliable_begin)
                    frame.append_to(payload);
            }
            else
            {
                frame.append_to(payload);
            }
            if (frame_metadata)
                remember_scheduled_metadata(retransmittable_frames.size(), *frame_metadata);
            retransmittable_frames.push_back(std::move(frame));
        }
        contains_connection_close = retransmittable_frames.any_of(
            [](const auto& frame)
            {
                return frame.is_connection_close();
            });
        // Only CLOSE can exempt these reliable frames from the final CC rejection.
        // It is fully known before DATAGRAM selection; replay only that suffix.
        if constexpr (Defer)
        {
            if (contains_connection_close && state.deferred_reliable_begin)
            {
                for (auto index = *state.deferred_reliable_begin;
                     index < retransmittable_frames.size(); ++index)
                    retransmittable_frames[index].append_to(payload);
            }
        }
        while (!impl_->unreliable_send_frames.empty())
        {
            const auto& frame = impl_->unreliable_send_frames.front();
            if ((selected_size() - header_size) + frame.size() > payload_budget)
                break;
            if constexpr (Defer)
            {
                state.virtual_payload_size += frame.size();
                if (contains_connection_close ||
                    path.recovery.can_send_datagram(selected_size() + keys->tag_len))
                    payload.insert(payload.end(), frame.begin(), frame.end());
            }
            else
            {
                payload.insert(payload.end(), frame.begin(), frame.end());
            }
            impl_->unreliable_send_frames.pop_front();
            contains_unreliable_datagram = true;
        }
        if (path_mtu_probe_target)
        {
            constexpr std::size_t fixed_packet_overhead = 1U + 4U + 16U;
            const auto required_payload = *path_mtu_probe_target >
                    destination_cid->size() + fixed_packet_overhead
                ? *path_mtu_probe_target - destination_cid->size() - fixed_packet_overhead
                : (selected_size() - header_size);
            if ((selected_size() - header_size) < required_payload)
            {
                if constexpr (Defer)
                {
                    state.virtual_payload_size = header_size + required_payload;
                    if (contains_connection_close ||
                        path.recovery.can_send_datagram(selected_size() + keys->tag_len))
                        payload.resize(selected_size(), std::byte{0});
                }
                else
                {
                    payload.resize(header_size + required_payload, std::byte{0});
                }
            }
        }
        return selected_size();
    };
    const auto selected_payload_size = pto_probe ||
        path.recovery.can_send_datagram(header_size + payload_budget + keys->tag_len)
        ? materialize.template operator()<false>(nullptr)
        : materialize.template operator()<true>(
            deferred_materialization_state{payload.size(), std::nullopt});
    if (selected_payload_size == header_size)
    {
        if (selection_reserved)
            impl_->stream_scheduler.finish_packet_selection(false);
        packet_storage.clear();
        return packet_storage;
    }
    const auto estimated_packet_size = 1 + destination_cid->size() + 4 +
        (selected_payload_size - header_size) + keys->tag_len;
    if (!impl_->can_send_on_path(path, estimated_packet_size))
    {
        for (std::size_t index = retransmittable_frames.size(); index != 0U; --index)
        {
            auto& frame = retransmittable_frames[index - 1U];
            const auto* metadata = scheduled_metadata_for(index - 1U);
            if (metadata)
            {
                auto restored = scheduled_quic_frame{
                    metadata->stream, metadata->urgency, metadata->default_fifo, std::move(frame)};
                if (metadata->selection_reserved)
                    impl_->stream_scheduler.rollback_selected_frame(std::move(restored));
                else
                    impl_->requeue_prioritized_stream_frame(std::move(restored));
            }
            else
            {
                impl_->encoded_send_frames.push_front(std::move(frame));
            }
        }
        if (selection_reserved)
            impl_->stream_scheduler.finish_packet_selection(false);
        packet_storage.clear();
        return packet_storage;
    }
    if (!pto_probe &&
        (!retransmittable_frames.empty() || contains_unreliable_datagram ||
            contains_path_mtu_probe) &&
        !contains_connection_close &&
        !path.recovery.can_send_datagram(estimated_packet_size))
    {
        // DATAGRAM frames were consumed above. Drop them under congestion
        // instead of transmitting beyond cwnd (RFC 9221 section 5.4).

        for (std::size_t index = retransmittable_frames.size(); index != 0U; --index)
        {
            auto& frame = retransmittable_frames[index - 1U];
            const auto* metadata = scheduled_metadata_for(index - 1U);
            if (metadata)
            {
                auto restored = scheduled_quic_frame{
                    metadata->stream, metadata->urgency, metadata->default_fifo, std::move(frame)};
                if (metadata->selection_reserved)
                    impl_->stream_scheduler.rollback_selected_frame(std::move(restored));
                else
                    impl_->requeue_prioritized_stream_frame(std::move(restored));
            }
            else
            {
                impl_->encoded_send_frames.push_front(std::move(frame));
            }
        }
        if (selection_reserved)
            impl_->stream_scheduler.finish_packet_selection(false);
        packet_storage.clear();
        return packet_storage;
    }
    const auto packet_number = path.next_send_packet_number++;
    auto packet = std::move(packet_storage);
    packet[0] = impl_->tls->application_write_key_phase()
        ? std::byte{0x47}
        : std::byte{0x43};
    std::ranges::copy(std::span{destination_cid->data(), destination_cid->size()},
        packet.begin() + 1U);
    const auto pn_offset = header_size - pn_length;
    for (std::size_t index{}; index < pn_length; ++index)
        packet[pn_offset + index] = static_cast<std::byte>(
            (packet_number >> ((pn_length - 1U - index) * 8U)) & 0xffU);
    // A crypto failure is terminal work, not an empty/congestion-blocked
    // packet. Some crypto backends fail without pushing an error-queue entry.
    if (const auto sealed = seal_packet_payload_in_place(*keys, packet, header_size, packet_number, path.id);
        !sealed)
    {
        if (selection_reserved) impl_->stream_scheduler.finish_packet_selection(true);
        return std::unexpected(sealed.error() ? sealed.error()
            : std::make_error_code(std::errc::io_error));
    }
    if (const auto protected_header = protect_header(*keys, packet, pn_offset, false);
        !protected_header)
    {
        if (selection_reserved) impl_->stream_scheduler.finish_packet_selection(true);
        return std::unexpected(protected_header.error() ? protected_header.error()
            : std::make_error_code(std::errc::io_error));
    }
    if (selection_reserved) impl_->stream_scheduler.finish_packet_selection(true);
    impl_->account_path_send(path, packet.size());
    // ACK state is cleared only once an authenticated packet containing the
    // frame has been constructed.  The UDP submission path awaits writability
    // on EAGAIN, so this packet remains live until it has either been handed
    // to the socket or the connection observes a terminal send error.
    if (ack)
        ack_source->received_ack_eliciting_packet_numbers.clear();
    if (path_mtu_probe_target)
    {
        path.path_mtu_probe_in_flight = *path_mtu_probe_target;
        path.path_mtu_probe_target.reset();
    }
    const auto recovery_tracked = (!retransmittable_frames.empty() || contains_unreliable_datagram ||
                                      contains_path_mtu_probe) &&
        !contains_connection_close;
    path.recovery.on_packet_sent(packet_number, packet.size(),
        batch_now ? *batch_now : std::chrono::steady_clock::now(), recovery_tracked,
        pn_space::application, std::move(retransmittable_frames),
        path_mtu_probe_target, pto_probe);
    return packet;
}

auto quic_connection::pack_path_validation_packet(std::span<const std::byte> frame)
    -> std::vector<std::byte>
{
    if (!impl_->tls || frame.empty())
        return {};
    const auto* keys = impl_->tls->write_keys(encryption_level::application);
    if (!keys)
        return {};
    auto& path = impl_->sending_application_path();
    const auto* destination_cid = impl_->path_peer_connection_id(path);
    if (!destination_cid || path.locally_abandoned || path.peer_abandoned)
        return {};
    constexpr std::size_t pn_length = 4;
    const auto estimated_packet_size = 1 + destination_cid->size() + pn_length +
        frame.size() + keys->tag_len;
    if (!impl_->can_send_on_path(path, estimated_packet_size))
        return {};
    const auto packet_number = path.next_send_packet_number++;
    std::vector<std::byte> packet;
    packet.reserve(estimated_packet_size);
    packet.push_back(impl_->tls->application_write_key_phase()
            ? std::byte{0x47}
            : std::byte{0x43});
    packet.insert(packet.end(), destination_cid->data(),
        destination_cid->data() + destination_cid->size());
    for (int shift = 24; shift >= 0; shift -= 8)
        packet.push_back(static_cast<std::byte>((packet_number >> shift) & 0xffU));
    const auto pn_offset = packet.size() - pn_length;
    if (!append_sealed_payload(*keys, frame, packet, packet_number, path.id))
        return {};
    if (!protect_header(*keys, packet, pn_offset, false))
        return {};
    impl_->account_path_send(path, packet.size());
    path.recovery.on_packet_sent(packet_number, packet.size(),
        std::chrono::steady_clock::now(), true, pn_space::application,
        retransmittable_frame_storage{quic_send_frame{
            std::vector<std::byte>(frame.begin(), frame.end())}});
    return packet;
}

void quic_connection::publish_deferred_stream_cancellations()
{
    if (impl_->connection_state == connection_state::closing ||
        impl_->connection_state == connection_state::draining || is_closed() ||
        !impl_->tls->write_keys(encryption_level::application))
        return;
    // Keep the retry edge true until the entire scan succeeds. Each queued
    // intent is independently recoverable if a later stream or retirement throws.
    std::vector<stream_id> pending;
    for (const auto& [sid, entry] : impl_->streams)
        if (entry.has_deferred_reset)
            pending.push_back(sid);
    bool remaining{};
    for (const auto sid : pending)
    {
        const auto current = impl_->streams.find(sid);
        if (current == impl_->streams.end() || !current->second.has_deferred_reset)
            continue;
        auto& entry = current->second;
        const auto limit = impl_->peer_transport_parameters_applied
            ? (is_bidirectional(sid) ? impl_->peer_max_streams_bidi : impl_->peer_max_streams_uni)
            : (is_bidirectional(sid) ? impl_->peer_max_streams_bidi_from_frames
                                    : impl_->peer_max_streams_uni_from_frames);
        if (!entry.deferred_reset_queued)
        {
            if (sid / 4U + 1U > limit)
            {
                remaining = true;
                continue;
            }
            const auto error = entry.deferred_reset_error;
            auto reset = encode_frame(reset_stream_frame{sid, error, 0U});
            auto stop = entry.deferred_reset_stop_peer
                ? std::optional{encode_frame(stop_sending_frame{sid, error})} : std::nullopt;
            const auto before = impl_->encoded_send_frames.size();
            try
            {
                impl_->encoded_send_frames.push_back(std::move(reset));
                if (stop)
                    impl_->encoded_send_frames.push_back(std::move(*stop));
            }
            catch (...)
            {
                while (impl_->encoded_send_frames.size() > before)
                    impl_->encoded_send_frames.pop_back();
                throw;
            }
            // Queue ownership is durable even if retirement or a later stream
            // throws. A retry must retire this entry without queueing it twice.
            entry.local_send_accepted = true;
            entry.deferred_reset_queued = true;
            entry.deferred_stop_queued = entry.deferred_reset_stop_peer;
        }
        // Full cancellation may upgrade a STOP-only intent after RESET already
        // reached the reliable queue but an exception postponed retirement.
        if (entry.deferred_reset_stop_peer && !entry.deferred_stop_queued)
        {
            impl_->encoded_send_frames.push_back(encode_frame(stop_sending_frame{
                sid, entry.deferred_reset_error}));
            entry.deferred_stop_queued = true;
        }
        if (entry.value->state() == stream_state::closed)
        {
            // Snapshot IDs, not iterators: retirement may notify application code.
            // A failed/throwing retirement leaves its queued intent retryable.
            if (const auto retired = retire_stream(sid); !retired)
                remaining = true;
        }
        else
        {
            // Both STOP-only and full cancellation retain an unfinished receive
            // half. Only a real peer FIN/RESET supplies its final size.
            entry.has_deferred_reset = false;
            entry.deferred_reset_queued = false;
            entry.deferred_reset_stop_peer = false;
            entry.deferred_stop_queued = false;
        }
    }
    impl_->has_deferred_stream_cancellations = remaining;
}

auto quic_connection::flush_send_queue() -> task<void>
{
    // Producers may request a flush from packet receive, a HTTP/3 response
    // coroutine, cancellation, or a timer. The request bit is lock-free;
    // packet construction itself has exactly one owner. This replaces the
    // former unsynchronised bool/spin loop, which could strand the receive
    // path behind a timer on Windows.
    impl_->send_flush_requested.store(true, std::memory_order_release);
    // Only the coroutine that wins this non-blocking claim becomes packet
    // owner.  A producer that loses has already published both its command
    // and the request bit, so queueing it behind the owner would merely cause
    // an empty lock hand-off per response.  The owner below rechecks after
    // releasing the token, which closes the publish/release race without
    // making producers contend on a coroutine waiter list.
    if (!impl_->flush_mutex.try_lock())
        co_return;
    async_lock_guard flush_guard{impl_->flush_mutex, std::adopt_lock};
    bool coalescing_checked{};
    // A single application write can be fragmented into multiple STREAM
    // frames.  Drain all packets that the congestion window currently admits;
    // every packet passes through await_application_pacing() and async_sendto
    // parks on platform writability, so this neither bursts past pacing nor
    // spins when the UDP queue is full.  If pack_one_rtt_packet() restores the
    // frames because cwnd is full, the queue size does not decrease and the
    // loop yields to ACK/loss/PTO processing instead of busy-looping.
    for (;;)
    {
        impl_->send_flush_requested.store(false, std::memory_order_release);
        // The packet owner is the only code allowed to turn an application
        // write into stream state and QUIC frames.  Keep the state critical
        // section bounded to command application; socket/pacing awaits below
        // stay outside it so receive processing remains responsive.
        co_await impl_->receive_mutex.lock();
        async_lock_guard state_guard{impl_->receive_mutex, std::adopt_lock};
        if (impl_->has_deferred_stream_cancellations)
            publish_deferred_stream_cancellations();
        if (!std::exchange(coalescing_checked, true) &&
            impl_->connection_state == connection_state::connected &&
            !impl_->queued_protocol_error &&
            (impl_->write_commands.approximate_size() != 0U ||
                impl_->has_prioritized_stream_frames()))
        {
            // This is a bounded scheduling hint, independent of MAX_STREAMS
            // or stream-ID gaps. Avoid a reactor turn for a single active
            // stream; at most sixteen real entries are examined under the
            // existing state lock, and control-only/many-uni connections may
            // simply miss the optimization rather than pay an unbounded scan.
            std::size_t inspected{};
            std::size_t active_bidirectional{};
            for (const auto& [id, stream] : impl_->streams)
            {
                if (is_bidirectional(id) && stream.value &&
                    stream.value->state() != stream_state::closed &&
                    ++active_bidirectional == 2U)
                    break;
                if (++inspected == 16U)
                    break;
            }
            if (active_bidirectional == 2U)
            {
                // Only the writer owner posts. Already-ready stream services
                // can publish while its token stays held, without a timer or
                // dependence on another incoming datagram.
                state_guard.release();
                impl_->receive_mutex.unlock();
                co_await post_awaitable{impl_->ctx};
                // close_transport completes queued producers. A local CLOSE
                // instead remains queued and is drained on the next pass.
                if (is_closed() || impl_->connection_state == connection_state::draining)
                    co_return;
                continue;
            }
        }
        using completion_result = std::pair<quic_write_completion*,
            std::expected<void, std::error_code>>;
        std::optional<completion_result> first_completion;
        std::vector<completion_result> additional_completions;
        while (auto command = impl_->write_commands.try_dequeue())
        {
            if (command->type == quic_write_command::operation::set_priority)
            {
                impl_->set_stream_priority(command->stream, command->urgency,
                    command->incremental);
                continue;
            }
            auto result = command->type ==
                    quic_write_command::operation::datagram
                ? co_await apply_application_datagram(std::move(command->bytes))
                : command->shared_bytes
                ? apply_stream_write(command->stream,
                      command->bytes, command->shared_bytes, command->fin)
                : apply_stream_write(command->stream,
                      command->bytes, command->fin);
            if (!result && result.error() == make_error_code(quic_errc::flow_control_error) &&
                command->completion)
            {
                command->completion->rejected_bytes = std::move(command->bytes);
                command->completion->rejected_shared_bytes =
                    std::move(command->shared_bytes);
            }
            if (command->completion)
            {
                if (!first_completion)
                    first_completion.emplace(command->completion, std::move(result));
                else
                    additional_completions.emplace_back(command->completion, std::move(result));
            }
        }
        state_guard.release();
        impl_->receive_mutex.unlock();
        // Completion resumes producers synchronously; never run them while
        // holding the connection state mutex.
        if (first_completion)
            first_completion->first->complete(std::move(first_completion->second));
        for (auto& [completion, result] : additional_completions)
            completion->complete(std::move(result));
        bool send_ack = impl_->path_with_pending_ack().has_value() ||
            impl_->path_with_pending_mtu_probe().has_value();
        const auto has_early_data = [&]() noexcept
        {
            return !impl_->early_data_send_frames.empty() &&
                impl_->connection_role == quic_role::client &&
                (impl_->connection_state == connection_state::idle ||
                    impl_->connection_state == connection_state::handshaking);
        };
        while (send_ack || !impl_->encoded_send_frames.empty() ||
            impl_->has_prioritized_stream_frames() ||
            !impl_->unreliable_send_frames.empty() ||
            (impl_->connection_role == quic_role::server &&
                impl_->tls->has_pending_handshake_data(encryption_level::application)) ||
            has_early_data())
        {
            const auto pending_progress_before = impl_->stream_scheduler.pending_progress();
            const auto queued_before = impl_->encoded_send_frames.size() +
                impl_->prioritized_stream_frame_count() +
                impl_->unreliable_send_frames.size() +
                impl_->early_data_send_frames.size();
            const auto sent = co_await pack_and_send_packets();
            if (!sent)
            {
                // The receive lock and packet/path references are gone. Keep
                // the writer claim until queued producers have been failed;
                // async_close joins it before reclaiming connection storage.
                // Existing accepted completions retain their queue semantics.
                close_transport(sent.error());
                co_return;
            }
            send_ack = false;
            if (impl_->encoded_send_frames.size() + impl_->prioritized_stream_frame_count() +
                    impl_->unreliable_send_frames.size() +
                    impl_->early_data_send_frames.size() >=
                queued_before &&
                impl_->stream_scheduler.pending_progress() == pending_progress_before)
                break;
        }
        if (impl_->queued_protocol_error && impl_->encoded_send_frames.empty())
        {
            close_transport(impl_->queued_protocol_error);
        }
        // A newly published command must be applied even when there were no
        // previously encoded frames.  The old compound condition required
        // both a command and an existing frame, which could leave a producer
        // waiting until a later timer tick.
        if (impl_->send_flush_requested.load(std::memory_order_acquire) ||
            impl_->write_commands.approximate_size() != 0U)
            continue;

        // Do not transfer the owner token through a long coroutine waiter
        // chain.  Release it, then recheck: a producer that published before
        // this release is observed here; one that publishes afterwards wins
        // try_lock() in its own flush request.
        flush_guard.release();
        impl_->flush_mutex.unlock();
        if (!impl_->send_flush_requested.load(std::memory_order_acquire) &&
            impl_->write_commands.approximate_size() == 0U)
            co_return;
        if (!impl_->flush_mutex.try_lock())
            co_return;
        flush_guard = async_lock_guard{impl_->flush_mutex, std::adopt_lock};
    }
}

auto quic_connection::apply_stream_write(stream_id sid, std::vector<std::byte>& data,
    bool fin) -> std::expected<void, std::error_code>
{
    return apply_stream_write(sid, data, {}, fin);
}

auto quic_connection::apply_stream_write(stream_id sid,
    std::vector<std::byte>& prefix,
    const std::shared_ptr<const std::string>& shared_data, bool fin)
    -> std::expected<void, std::error_code>
{
    const std::span<const std::byte> prefix_payload{prefix.data(), prefix.size()};
    const auto shared_payload = shared_data
        ? std::as_bytes(std::span{shared_data->data(), shared_data->size()})
        : std::span<const std::byte>{};
    const auto payload_size = prefix_payload.size() + shared_payload.size();
    if (is_closed() || impl_->connection_state == connection_state::closing ||
        impl_->connection_state == connection_state::draining)
        return std::unexpected(std::make_error_code(std::errc::not_connected));
    if (impl_->retired_streams.contains(sid))
        return std::unexpected(std::make_error_code(std::errc::operation_not_permitted));
    if (sid > ((std::uint64_t{1} << 62U) - 1U))
        return std::unexpected(make_error_code(quic_errc::stream_limit_error));
    const bool local_stream = is_client_initiated(sid) ==
        (impl_->connection_role == quic_role::client);
    if (local_stream)
    {
        const bool provisional_early = impl_->connection_role == quic_role::client &&
            impl_->tls->early_data_status() == early_data_state::pending;
        const auto count_limit = impl_->peer_transport_parameters_applied || provisional_early
            ? (is_bidirectional(sid) ? impl_->peer_max_streams_bidi : impl_->peer_max_streams_uni)
            : (is_bidirectional(sid) ? impl_->peer_max_streams_bidi_from_frames
                                    : impl_->peer_max_streams_uni_from_frames);
        if (sid / 4U + 1U > count_limit)
            return std::unexpected(make_error_code(quic_errc::stream_limit_error));
    }
    auto it = impl_->streams.find(sid);
    if (it == impl_->streams.end())
    {
        if (!local_stream)
            return std::unexpected(std::make_error_code(std::errc::operation_not_permitted));
        (void)impl_->ensure_local_stream(sid);
        it = impl_->streams.find(sid);
    }
    if (payload_size > impl_->peer_max_data -
            std::min(impl_->peer_max_data, impl_->sent_stream_data))
        return std::unexpected(make_error_code(quic_errc::flow_control_error));
    // Reserve the whole logical write before mutating stream accounting. A
    // shared response is submitted as a small prefix followed by its cached
    // body; accepting the prefix and then rejecting the body would otherwise
    // leave a partial HTTP/3 frame on the stream.
    if (payload_size > it->second.value->remaining_send_window())
        return std::unexpected(make_error_code(quic_errc::flow_control_error));
    if (!prefix_payload.empty())
    {
        auto sent = it->second.value->apply_send_state(prefix_payload);
        if (!sent)
            return std::unexpected(sent.error());
    }
    if (!shared_payload.empty())
    {
        auto sent = it->second.value->apply_send_state(shared_payload);
        if (!sent)
            return std::unexpected(sent.error());
    }
    if (payload_size == 0U)
    {
        auto sent = it->second.value->apply_send_state({});
        if (!sent)
            return std::unexpected(sent.error());
    }
    if (local_stream)
        it->second.local_send_accepted = true;
    if (fin)
        it->second.value->apply_close_local_state();
    impl_->sent_stream_data += payload_size;

    // `quic_stream::send` accounts bytes before this point.  The wire offset
    // must therefore be the beginning of this write, not zero for every
    // STREAM frame.  Fragment the write so one application datagram never
    // exceeds the UDP payload budget.
    const auto first_offset = it->second.value->bytes_sent() - payload_size;
    auto send_packet_payload = max_udp_payload;
    for (const auto& [_, path] : impl_->application_paths)
    {
        if (!path->locally_abandoned && !path->peer_abandoned && path->validated)
            send_packet_payload = std::min(send_packet_payload == max_udp_payload
                    ? impl_->packet_payload_budget(*path)
                    : send_packet_payload,
                impl_->packet_payload_budget(*path));
    }
    const auto use_early_data = impl_->connection_role == quic_role::client &&
        (impl_->connection_state == connection_state::idle ||
            impl_->connection_state == connection_state::handshaking) &&
        impl_->tls->early_data_status() == early_data_state::pending &&
        !impl_->tls->write_keys(encryption_level::application);
    if (use_early_data)
    {
        impl_->early_data_streams.insert(sid);
        const auto* keys = impl_->tls->write_keys(encryption_level::early_data);
        const auto overhead = 1U + 4U + 1U + 20U + 1U + 20U + 8U + 4U +
            (keys ? keys->tag_len : 16U);
        send_packet_payload = std::min(send_packet_payload, max_udp_payload - overhead);
    }
    const bool pending_shared_write = !use_early_data && shared_data &&
        (payload_size != 0U || fin) && impl_->connection_state == connection_state::connected &&
        impl_->config.max_datagram_frame_size == 0U && impl_->application_paths.size() == 1U &&
        impl_->application_paths.contains(0U) && !impl_->multipath_negotiated &&
        send_packet_payload > 2U + static_cast<std::size_t>(varint_size(sid)) +
            static_cast<std::size_t>(varint_size(first_offset + (payload_size != 0U ? payload_size - 1U : 0U)));
    if (pending_shared_write)
    {
        impl_->stream_scheduler.enqueue_shared_write(sid, std::move(prefix), shared_data,
            first_offset, fin, send_packet_payload, pending_stream_header);
    }
    else if (!use_early_data && !shared_data && payload_size != 0U && [&]
        {
            const auto header = 1U + static_cast<std::size_t>(varint_size(sid)) +
                (first_offset != 0U ? static_cast<std::size_t>(varint_size(first_offset)) : 0U) +
                static_cast<std::size_t>(varint_size(payload_size));
            return header + payload_size <= send_packet_payload;
        }())
    {
        // The whole write is one STREAM frame: write its header in front of
        // the producer's buffer and hand that buffer over, instead of
        // encoding a copy of the payload into a second allocation.
        std::array<std::byte, 32> header{};
        const auto header_size = pending_stream_header(header, sid, first_offset,
            payload_size, fin);
        if (header_size == 0U)
            return std::unexpected(std::make_error_code(std::errc::message_size));
        if (header_size + payload_size <= quic_send_frame::inline_capacity)
        {
            impl_->enqueue_stream_frame(sid,
                quic_send_frame::inline_stream(
                    std::span{header}.first(header_size),
                    std::span{prefix}, sid));
        }
        else
        {
            prefix.insert(prefix.begin(), header.begin(), header.begin() +
                static_cast<std::ptrdiff_t>(header_size));
            impl_->enqueue_stream_frame(sid, quic_send_frame{std::move(prefix)});
        }
    }
    else
    {
        for (std::size_t sent_offset = 0; sent_offset < payload_size;)
        {
            const auto stream_offset = first_offset + sent_offset;
            const auto fixed_frame_size = 1U +
                static_cast<std::size_t>(varint_size(sid)) +
                static_cast<std::size_t>(varint_size(stream_offset));
            if (send_packet_payload <= fixed_frame_size + 1U)
                return std::unexpected(std::make_error_code(std::errc::message_size));
            auto chunk = std::min(payload_size - sent_offset,
                send_packet_payload - fixed_frame_size - 1U);
            while (fixed_frame_size + static_cast<std::size_t>(varint_size(chunk)) +
                    chunk >
                send_packet_payload)
                --chunk;
            const auto frame_fin = fin && sent_offset + chunk == payload_size;
            if (!use_early_data && shared_data &&
                sent_offset + chunk > prefix_payload.size())
            {
                std::array<std::byte, 32> header{};
                std::size_t header_size{};
                const auto append_varint = [&header, &header_size](std::uint64_t value)
                {
                    const auto encoded = encode_varint_to(value,
                        std::span{header}.subspan(header_size));
                    if (!encoded)
                        std::terminate();
                    header_size += *encoded;
                };
                std::uint64_t frame_type = 0x0aU;
                if (stream_offset != 0U)
                    frame_type |= 0x04U;
                if (frame_fin)
                    frame_type |= 0x01U;
                append_varint(frame_type);
                append_varint(sid);
                if (stream_offset != 0U)
                    append_varint(stream_offset);
                append_varint(chunk);
                if (sent_offset >= prefix_payload.size())
                {
                    impl_->enqueue_stream_frame(sid,
                        quic_send_frame::shared_stream(
                            std::span{header}.first(header_size), shared_data,
                            sent_offset - prefix_payload.size(), chunk, sid));
                }
                else
                {
                    const auto prefix_count = prefix_payload.size() - sent_offset;
                    impl_->enqueue_stream_frame(sid,
                        quic_send_frame::shared_stream_with_prefix(
                            std::span{header}.first(header_size),
                            prefix_payload.subspan(sent_offset, prefix_count), shared_data,
                            0U, chunk - prefix_count, sid));
                }
                sent_offset += chunk;
                continue;
            }
            std::vector<std::byte> boundary_chunk;
            std::span<const std::byte> chunk_payload;
            if (sent_offset + chunk <= prefix_payload.size())
            {
                chunk_payload = prefix_payload.subspan(sent_offset, chunk);
            }
            else if (sent_offset >= prefix_payload.size())
            {
                chunk_payload = shared_payload.subspan(
                    sent_offset - prefix_payload.size(), chunk);
            }
            else
            {
                const auto prefix_count = prefix_payload.size() - sent_offset;
                boundary_chunk.reserve(chunk);
                boundary_chunk.insert(boundary_chunk.end(),
                    prefix_payload.begin() + sent_offset, prefix_payload.end());
                boundary_chunk.insert(boundary_chunk.end(), shared_payload.begin(),
                    shared_payload.begin() + (chunk - prefix_count));
                chunk_payload = boundary_chunk;
            }
            auto frame = encode_frame(stream_frame{
                sid, stream_offset, chunk_payload,
                frame_fin});
            if (use_early_data)
                impl_->early_data_send_frames.push_back(std::move(frame));
            else
                impl_->enqueue_stream_frame(sid, std::move(frame));
            sent_offset += chunk;
        }
        if (payload_size == 0U && fin)
        {
            auto frame = encode_frame(stream_frame{sid, first_offset, {}, true});
            if (use_early_data)
                impl_->early_data_send_frames.push_back(std::move(frame));
            else
                impl_->enqueue_stream_frame(sid, std::move(frame));
        }
    }
    // If the driver entered recv_datagram() while the connection had no
    // in-flight packets, its receive has no PTO deadline. Cancel that wait so
    // it immediately re-arms with the deadline for this newly queued STREAM
    // frame. This is edge-triggered and does not serialize or block writers.
    impl_->receive_rearm_requested.store(true, std::memory_order_release);
    if (impl_->receive_wait_token && impl_->receive_wait_token->pending_.load(std::memory_order_acquire))
    {
        impl_->receive_wait_token->cancel();
    }
    return {};
}

auto quic_connection::async_send(stream_id sid, std::span<const std::byte> data,
    bool fin) -> task<std::expected<void, std::error_code>>
{
    std::vector<std::byte> owned_data{data.begin(), data.end()};
    co_return co_await async_send(sid, std::move(owned_data), fin);
}

auto quic_connection::await_local_stream_send_authority(stream_id sid)
    -> task<std::expected<void, std::error_code>>
{
    if (sid > ((std::uint64_t{1} << 62U) - 1U))
        co_return std::unexpected(make_error_code(quic_errc::stream_limit_error));
    for (;;)
    {
        {
            co_await impl_->receive_mutex.lock();
            async_lock_guard guard{impl_->receive_mutex, std::adopt_lock};
            if (impl_->terminal_send_error)
                co_return std::unexpected(impl_->terminal_send_error);
            if (is_closed() || impl_->connection_state == connection_state::closing ||
                impl_->connection_state == connection_state::draining)
                co_return std::unexpected(std::make_error_code(std::errc::not_connected));
            if (impl_->retired_streams.contains(sid))
                co_return std::unexpected(std::make_error_code(std::errc::operation_not_permitted));
            if (const auto stream = impl_->streams.find(sid); stream != impl_->streams.end() &&
                (stream->second.value->state() == stream_state::closed ||
                    stream->second.value->state() == stream_state::half_closed_local))
                co_return std::unexpected(std::make_error_code(std::errc::operation_not_permitted));
            const bool pending_early = impl_->connection_role == quic_role::client &&
                impl_->tls->early_data_status() == early_data_state::pending;
            const auto frame_count = is_bidirectional(sid)
                ? impl_->peer_max_streams_bidi_from_frames : impl_->peer_max_streams_uni_from_frames;
            if (impl_->peer_transport_parameters_applied || pending_early ||
                sid / 4U + 1U <= frame_count)
                co_return {};
            // The old producer path created this zero-authority stream before
            // returning a flow-control rejection. Keep that cancellation target.
            (void)impl_->ensure_local_stream(sid);
        }
        // No queue slot or state lock is retained while negotiation is pending.
        co_await async_sleep(impl_->ctx, std::chrono::milliseconds{1});
    }
}

auto quic_connection::try_apply_stream_write_now(stream_id sid,
    std::vector<std::byte>& prefix,
    const std::shared_ptr<const std::string>& shared_data, bool fin)
    -> std::optional<std::expected<void, std::error_code>>
{
    // Responses are emitted where they are produced, as one state-locked
    // write, instead of a command, a completion and a resumption per
    // response. A queued command for any stream goes first: the queue is
    // FIFO, and a command already dequeued is applied under this same lock,
    // so an empty queue observed under the lock means no earlier write of
    // this producer is still pending.
    if (impl_->write_commands.approximate_size() != 0U ||
        !impl_->receive_mutex.try_lock())
        return std::nullopt;
    async_lock_guard guard{impl_->receive_mutex, std::adopt_lock};
    if (impl_->write_commands.approximate_size() != 0U)
        return std::nullopt;
    auto result = apply_stream_write(sid, prefix, shared_data, fin);
    if (!result && result.error() != make_error_code(quic_errc::flow_control_error))
        return result;
    if (result)
    {
        impl_->send_flush_requested.store(true, std::memory_order_release);
        impl_->receive_rearm_requested.store(true, std::memory_order_release);
        if (impl_->receive_wait_token &&
            impl_->receive_wait_token->pending_.load(std::memory_order_acquire))
            impl_->receive_wait_token->cancel();
    }
    return result;
}

auto quic_connection::try_send_now(stream_id sid, std::vector<std::byte>& data,
    const std::shared_ptr<const std::string>& shared_data, bool fin)
    -> std::optional<std::expected<void, std::error_code>>
{
    // Locally initiated streams may still need send authority from the
    // peer's transport parameters; only async_send waits for it.
    if (is_client_initiated(sid) == (impl_->connection_role == quic_role::client))
        return std::nullopt;
    auto result = try_apply_stream_write_now(sid, data, shared_data, fin);
    if (result && !*result && result->error() == make_error_code(quic_errc::flow_control_error))
        return std::nullopt;
    if (result && *result && impl_->terminal_send_error)
        return std::expected<void, std::error_code>{std::unexpect, impl_->terminal_send_error};
    return result;
}

auto quic_connection::flush_pending_writes() -> task<void>
{
    co_await flush_after_direct_write();
}

auto quic_connection::try_queue_send(stream_id sid,
    std::span<const std::byte> data) -> bool
{
    std::vector<std::byte> owned{data.begin(), data.end()};
    const auto committed = try_apply_stream_write_now(sid, owned, {}, false);
    return committed && committed->has_value();
}

auto quic_connection::flush_after_direct_write() -> task<void>
{
    if (impl_->receive_batch_active)
        co_return;
    // A coroutine that already owns the packet writer rechecks the request
    // bit before it releases ownership, so a loser needs no coroutine frame.
    if (impl_->can_start_requested_flush())
        co_await flush_send_queue();
}

auto quic_connection::async_send_fragments(stream_id sid,
    std::vector<std::byte> owned_data, bool fin)
    -> task<std::expected<void, std::error_code>>
{
    constexpr std::size_t fragment_size = max_udp_payload - 96U;
    // A complete application write need not fit the peer's current
    // stream/connection credit. Submit bounded fragments, allowing the
    // receive driver to process MAX_DATA/MAX_STREAM_DATA between them.
    // Keep the small-write path below unchanged.
    std::size_t offset{};
    while (offset < owned_data.size())
    {
        std::uint64_t credit{};
        {
            co_await impl_->receive_mutex.lock();
            async_lock_guard guard{impl_->receive_mutex, std::adopt_lock};
            if (is_closed() || impl_->connection_state == connection_state::draining)
                co_return std::unexpected(std::make_error_code(std::errc::not_connected));
            const auto stream = impl_->streams.find(sid);
            if (stream == impl_->streams.end())
                co_return std::unexpected(std::make_error_code(std::errc::no_such_file_or_directory));
            if (stream->second.value->state() == stream_state::closed ||
                stream->second.value->state() == stream_state::half_closed_local)
                co_return std::unexpected(std::make_error_code(std::errc::operation_not_permitted));
            const auto connection_credit = impl_->peer_max_data > impl_->sent_stream_data
                ? impl_->peer_max_data - impl_->sent_stream_data
                : 0U;
            credit = std::min(connection_credit,
                stream->second.value->remaining_send_window());
        }
        if (credit == 0U)
        {
            co_await async_sleep(impl_->ctx, std::chrono::milliseconds{1});
            continue;
        }
        const auto count = std::min<std::size_t>({fragment_size,
            owned_data.size() - offset, static_cast<std::size_t>(credit)});
        std::vector<std::byte> fragment(owned_data.begin() + offset,
            owned_data.begin() + offset + count);
        const auto sent = co_await async_send(sid, std::move(fragment),
            fin && offset + count == owned_data.size());
        if (!sent)
        {
            // Another producer may consume credit after the snapshot.
            // Retry only a rejected write; no bytes have been committed.
            if (sent.error() != make_error_code(quic_errc::flow_control_error))
                co_return std::unexpected(sent.error());
            co_await async_sleep(impl_->ctx, std::chrono::milliseconds{1});
            continue;
        }
        offset += count;
    }
    co_return {};
}

auto quic_connection::async_send(stream_id sid, std::vector<std::byte>&& owned_data,
    bool fin) -> task<std::expected<void, std::error_code>>
{
    // Stream initiator and connection role are immutable; peer responses bypass
    // this coroutine and its state lock entirely.
    if (is_client_initiated(sid) == (impl_->connection_role == quic_role::client))
    {
        const auto authority = co_await await_local_stream_send_authority(sid);
        if (!authority)
            co_return std::unexpected(authority.error());
    }
    if (auto direct = try_apply_stream_write_now(sid, owned_data, {}, fin))
    {
        if (!*direct)
        {
            if (direct->error() == make_error_code(quic_errc::flow_control_error))
                co_return co_await async_send_fragments(sid, std::move(owned_data), fin);
            co_return std::unexpected(direct->error());
        }
        co_await flush_after_direct_write();
        if (impl_->terminal_send_error)
            co_return std::unexpected(impl_->terminal_send_error);
        co_return {};
    }
    for (;;)
    {
        auto* const completion = impl_->write_commands.try_acquire();
        if (!completion)
        {
            if (is_closed() || impl_->connection_state == connection_state::draining)
                co_return std::unexpected(std::make_error_code(std::errc::not_connected));
            co_await async_sleep(impl_->ctx, std::chrono::milliseconds{1});
            continue;
        }
        if (!impl_->write_commands.try_enqueue({quic_write_command::operation::write,
                sid, std::move(owned_data), fin, 0U, false, completion, {}}))
        {
            impl_->write_commands.release(*completion);
            co_return std::unexpected(std::make_error_code(std::errc::resource_unavailable_try_again));
        }

        impl_->send_flush_requested.store(true, std::memory_order_release);
        impl_->receive_rearm_requested.store(true, std::memory_order_release);
        if (impl_->receive_wait_token && impl_->receive_wait_token->pending_.load(std::memory_order_acquire))
            impl_->receive_wait_token->cancel();

        // Submit the complete application write first. apply_stream_write()
        // fragments it into UDP-sized STREAM frames under one state lock and
        // one completion. Only a real flow-control rejection needs the slower
        // credit-aware fragment loop below.
        co_await flush_send_queue();
        const auto result = co_await completion->receive();
        owned_data = std::exchange(completion->rejected_bytes, {});
        impl_->write_commands.release(*completion);
        if (impl_->terminal_send_error)
            co_return std::unexpected(impl_->terminal_send_error);
        if (!result && result.error() == make_error_code(quic_errc::flow_control_error))
        {
            // Short HEADERS/DATA writes need the same backpressure as large
            // responses. A transient credit shortage must not abandon a response
            // with no FIN (which previously left the client waiting indefinitely).
            co_return co_await async_send_fragments(sid, std::move(owned_data), fin);
        }
        if (!result)
            co_return std::unexpected(result.error());
        co_return {};
    }
}

auto quic_connection::async_send_shared(stream_id sid,
    std::vector<std::byte>&& prefix,
    std::shared_ptr<const std::string> shared_data, bool fin)
    -> task<std::expected<void, std::error_code>>
{
    if (!shared_data)
        co_return co_await async_send(sid, std::move(prefix), fin);
    // Stream initiator and connection role are immutable; peer responses bypass
    // this coroutine and its state lock entirely.
    if (is_client_initiated(sid) == (impl_->connection_role == quic_role::client))
    {
        const auto authority = co_await await_local_stream_send_authority(sid);
        if (!authority)
            co_return std::unexpected(authority.error());
    }
    if (auto direct = try_apply_stream_write_now(sid, prefix, shared_data, fin))
    {
        if (!*direct && direct->error() != make_error_code(quic_errc::flow_control_error))
            co_return std::unexpected(direct->error());
        if (*direct)
        {
            co_await flush_after_direct_write();
            if (impl_->terminal_send_error)
                co_return std::unexpected(impl_->terminal_send_error);
            co_return {};
        }
        std::vector<std::byte> owned_data;
        owned_data.reserve(prefix.size() + shared_data->size());
        owned_data.insert(owned_data.end(), prefix.begin(), prefix.end());
        const auto bytes = std::as_bytes(std::span{shared_data->data(), shared_data->size()});
        owned_data.insert(owned_data.end(), bytes.begin(), bytes.end());
        co_return co_await async_send_fragments(sid, std::move(owned_data), fin);
    }
    for (;;)
    {
        auto* const completion = impl_->write_commands.try_acquire();
        if (!completion)
        {
            if (is_closed() || impl_->connection_state == connection_state::draining)
                co_return std::unexpected(std::make_error_code(std::errc::not_connected));
            co_await async_sleep(impl_->ctx, std::chrono::milliseconds{1});
            continue;
        }
        if (!impl_->write_commands.try_enqueue({quic_write_command::operation::write,
                sid, std::move(prefix), fin, 0U, false, completion,
                std::move(shared_data)}))
        {
            impl_->write_commands.release(*completion);
            co_return std::unexpected(
                std::make_error_code(std::errc::resource_unavailable_try_again));
        }

        impl_->send_flush_requested.store(true, std::memory_order_release);
        impl_->receive_rearm_requested.store(true, std::memory_order_release);
        if (impl_->receive_wait_token && impl_->receive_wait_token->pending_.load(std::memory_order_acquire))
            impl_->receive_wait_token->cancel();
        co_await flush_send_queue();
        const auto result = co_await completion->receive();
        prefix = std::exchange(completion->rejected_bytes, {});
        shared_data = std::exchange(completion->rejected_shared_bytes, {});
        impl_->write_commands.release(*completion);
        if (impl_->terminal_send_error)
            co_return std::unexpected(impl_->terminal_send_error);
        if (!result && result.error() == make_error_code(quic_errc::flow_control_error))
        {
            std::vector<std::byte> owned_data;
            owned_data.reserve(prefix.size() +
                (shared_data ? shared_data->size() : 0U));
            owned_data.insert(owned_data.end(), prefix.begin(), prefix.end());
            if (shared_data)
            {
                const auto bytes = std::as_bytes(
                    std::span{shared_data->data(), shared_data->size()});
                owned_data.insert(owned_data.end(), bytes.begin(), bytes.end());
            }
            co_return co_await async_send_fragments(sid, std::move(owned_data), fin);
        }
        if (!result)
            co_return std::unexpected(result.error());
        co_return {};
    }
}

auto quic_connection::set_stream_priority(stream_id sid, std::uint8_t urgency,
    bool incremental) noexcept -> bool
{
    // Priority updates share the producer path with stream writes.  They are
    // ordered before later writes from the same coroutine and never race the
    // owner while it traverses the RFC 9218 queues.
    if (!impl_->write_commands.try_enqueue({quic_write_command::operation::set_priority,
            sid, {}, false, urgency, incremental, {}, {}}))
        return false;
    impl_->send_flush_requested.store(true, std::memory_order_release);
    impl_->receive_rearm_requested.store(true, std::memory_order_release);
    if (impl_->receive_wait_token && impl_->receive_wait_token->pending_.load(std::memory_order_acquire))
        impl_->receive_wait_token->cancel();
    return true;
}

auto quic_connection::apply_application_datagram(std::vector<std::byte> data)
    -> task<std::expected<void, std::error_code>>
{
    if (is_closed() || impl_->connection_state != connection_state::connected)
        co_return std::unexpected(std::make_error_code(std::errc::not_connected));
    const auto peer_limit = impl_->tls->received_transport_params().max_datagram_frame_size;
    if (impl_->config.max_datagram_frame_size == 0U || peer_limit == 0U)
        co_return std::unexpected(std::make_error_code(std::errc::not_supported));
    auto frame = encode_frame(datagram_frame{
        std::span<const std::byte>{data.data(), data.size()}, true});
    if (frame.size() > impl_->config.max_datagram_frame_size || frame.size() > peer_limit ||
        frame.size() > max_udp_payload - 64)
        co_return std::unexpected(std::make_error_code(std::errc::message_size));
    // A valid unreliable send may be accepted but dropped locally when its
    // bounded pending queue is full. Keep validation errors above unchanged.
    (void)impl_->unreliable_send_frames.try_push(std::move(frame));
    co_return {};
}

auto quic_connection::async_send_datagram(std::span<const std::byte> data)
    -> task<std::expected<void, std::error_code>>
{
    auto* const completion = impl_->write_commands.try_acquire();
    if (!completion)
        co_return std::unexpected(std::make_error_code(std::errc::resource_unavailable_try_again));
    std::vector<std::byte> owned_data;
    try
    {
        owned_data.assign(data.begin(), data.end());
    }
    catch (...)
    {
        // No command owns this slot until try_enqueue succeeds.
        impl_->write_commands.release(*completion);
        throw;
    }
    if (!impl_->write_commands.try_enqueue({quic_write_command::operation::datagram,
            {}, std::move(owned_data), false, 0U, false, completion, {}}))
    {
        impl_->write_commands.release(*completion);
        co_return std::unexpected(std::make_error_code(std::errc::resource_unavailable_try_again));
    }
    impl_->send_flush_requested.store(true, std::memory_order_release);
    impl_->receive_rearm_requested.store(true, std::memory_order_release);
    if (impl_->receive_wait_token && impl_->receive_wait_token->pending_.load(std::memory_order_acquire))
        impl_->receive_wait_token->cancel();
    co_await flush_send_queue();
    const auto result = co_await completion->receive();
    impl_->write_commands.release(*completion);
    if (impl_->terminal_send_error)
        co_return std::unexpected(impl_->terminal_send_error);
    if (!result)
        co_return std::unexpected(result.error());
    co_return {};
}

auto quic_connection::async_receive_datagram()
    -> task<std::expected<std::vector<std::byte>, std::error_code>>
{
    auto value = co_await impl_->received_application_datagrams.receive();
    if (!value)
        co_return std::unexpected(std::make_error_code(std::errc::not_connected));
    co_return std::move(*value);
}

auto quic_connection::async_recv(stream_id sid, mutable_buffer buffer)
    -> task<std::expected<std::size_t, std::error_code>>
{
    co_await impl_->receive_mutex.lock();
    async_lock_guard guard{impl_->receive_mutex, std::adopt_lock};
    const auto it = impl_->streams.find(sid);
    if (it == impl_->streams.end())
        co_return std::unexpected(std::make_error_code(std::errc::no_such_file_or_directory));
    auto received = it->second.value->apply_receive_state(buffer);
    if (!received || *received == 0)
        co_return received;

    const auto queued_before = impl_->encoded_send_frames.size();
    impl_->return_receive_credit(*received);
    const auto consumed = it->second.value->bytes_consumed();
    if (it->second.value->remaining_receive_window() <= impl_->config.max_stream_data / 2)
    {
        const auto new_limit = consumed + impl_->config.max_stream_data;
        it->second.value->extend_receive_limit(new_limit);
        impl_->encoded_send_frames.push_back(encode_frame(max_stream_data_frame{
            sid, new_limit}));
    }
    // Write only when this read granted the peer new credit. A pending ACK
    // alone is left to the response this read usually leads to (or to the
    // listener/connection writer, which already has the flush request): an
    // unconditional flush here sent a separate ACK-only packet ahead of almost
    // every response, doubling the datagrams per request.
    const bool granted_credit = impl_->encoded_send_frames.size() != queued_before;
    guard.release();
    impl_->receive_mutex.unlock();
    if (granted_credit)
        co_await flush_send_queue();
    co_return received;
}

auto quic_connection::try_recv(stream_id sid, mutable_buffer buffer)
    -> std::optional<std::expected<std::size_t, std::error_code>>
{
    bool ignored_fin = false;
    return try_recv_with_fin(sid, buffer, ignored_fin);
}

auto quic_connection::try_recv_with_fin(stream_id sid, mutable_buffer buffer,
    bool& fin_reached)
    -> std::optional<std::expected<std::size_t, std::error_code>>
{
    fin_reached = false;
    if (!impl_->receive_mutex.try_lock())
        return std::nullopt;
    async_lock_guard guard{impl_->receive_mutex, std::adopt_lock};
    const auto it = impl_->streams.find(sid);
    if (it == impl_->streams.end())
        return std::expected<std::size_t, std::error_code>{
            std::unexpect, std::make_error_code(std::errc::no_such_file_or_directory)};
    auto& stream = *it->second.value;
    // async_recv extends a credit limit when the stream window has fallen to
    // half, or when this read moves the connection window to half. Both need
    // a frame write, so leave those reads to the coroutine path.
    const auto half_stream = impl_->config.max_stream_data / 2;
    const auto connection_remaining =
        impl_->local_advertised_max_data - impl_->locally_consumed_data;
    if (stream.remaining_receive_window() <= half_stream ||
        connection_remaining <= impl_->config.max_data / 2U ||
        buffer.size >= connection_remaining - impl_->config.max_data / 2U)
        return std::nullopt;
    auto received = stream.apply_receive_state(buffer);
    if (received)
    {
        if (*received != 0)
            impl_->return_receive_credit(*received);
        const auto st = stream.state();
        fin_reached = (*received == 0U ||
            st == stream_state::half_closed_remote ||
            st == stream_state::closed);
    }
    return received;
}

auto quic_connection::async_wait_readable(stream_id sid)
    -> task<std::expected<void, std::error_code>>
{
    if (is_closed())
        co_return std::unexpected(std::make_error_code(std::errc::not_connected));

    const auto stream = impl_->streams.find(sid);
    if (stream == impl_->streams.end())
        co_return std::unexpected(std::make_error_code(std::errc::no_such_file_or_directory));

    // A stream may have become readable between async_recv() returning
    // would_block and this call.  Checking before awaiting avoids a lost
    // notification and leaves the hot path allocation-free.
    if (stream->second.value->is_readable())
        co_return {};

    auto readiness = stream->second.readiness;
    const auto notification = co_await readiness->receive();
    if (!notification)
        co_return std::unexpected(std::make_error_code(std::errc::not_connected));
    co_return {};
}

auto quic_connection::async_wait_readable(stream_id sid, cancel_token& token)
    -> task<std::expected<void, std::error_code>>
{
    if (token.is_cancelled())
        co_return std::unexpected(make_error_code(errc::operation_aborted));
    if (is_closed())
        co_return std::unexpected(std::make_error_code(std::errc::not_connected));

    const auto stream = impl_->streams.find(sid);
    if (stream == impl_->streams.end())
        co_return std::unexpected(std::make_error_code(std::errc::no_such_file_or_directory));
    if (stream->second.value->is_readable())
        co_return {};

    auto readiness = stream->second.readiness;
    stream_wait_cancellation cancellation{impl_->ctx, token, readiness};
    const auto notification = co_await readiness->receive();
    co_await cancellation;
    if (token.is_cancelled())
        co_return std::unexpected(make_error_code(errc::operation_aborted));
    if (!notification)
        co_return std::unexpected(std::make_error_code(std::errc::not_connected));
    co_return {};
}

auto quic_connection::async_cancel_stream(stream_id sid,
    std::uint64_t application_error_code)
    -> task<std::expected<void, std::error_code>>
{
    co_await impl_->receive_mutex.lock();
    async_lock_guard guard{impl_->receive_mutex, std::adopt_lock};
    if (is_closed())
        co_return std::unexpected(std::make_error_code(std::errc::not_connected));
    const auto stream = impl_->streams.find(sid);
    if (stream == impl_->streams.end())
        co_return std::unexpected(std::make_error_code(std::errc::no_such_file_or_directory));

    if (stream->second.has_deferred_reset || impl_->can_defer_local_zero_send(sid, stream->second))
    {
        // Keep only the stream's zero-final-size cancellation intent. Waiting
        // producers retain their own payload and observe the closed state.
        const bool already_abandoned = stream->second.value->receive_abandoned();
        stream->second.value->stop_local();
        stream->second.value->abandon_receive();
        // Cancellation abandons delivery; it cannot invent a remote final size.
        // Abandonment closes receive only when FIN/RESET already established it.
        // Otherwise the normal receive path accounts and retires on peer final.
        if (!already_abandoned && stream->second.value->state() == stream_state::closed)
        {
            const auto received = stream->second.value->bytes_received();
            const auto discarded = received - stream->second.value->bytes_consumed();
            (void)stream->second.value->reset_remote(received);
            impl_->return_receive_credit(discarded);
        }
        if (!stream->second.has_deferred_reset)
            stream->second.deferred_reset_error = application_error_code;
        stream->second.has_deferred_reset = true;
        stream->second.deferred_reset_stop_peer = is_bidirectional(sid);
        impl_->has_deferred_stream_cancellations = true;
        impl_->send_flush_requested.store(true, std::memory_order_release);
        auto readiness = stream->second.readiness;
        (void)readiness->try_send({});
        guard.release();
        impl_->receive_mutex.unlock();
        co_await flush_send_queue();
        co_return {};
    }

    const auto final_size = stream->second.value->bytes_sent();
    stream->second.value->stop_local();
    stream->second.value->abandon_receive();
    const bool fully_closed = stream->second.value->state() == stream_state::closed;
    if (fully_closed)
    {
        const auto final_received = stream->second.value->bytes_received();
        const auto discarded = final_received - stream->second.value->bytes_consumed();
        (void)stream->second.value->reset_remote(final_received);
        impl_->return_receive_credit(discarded);
    }
    const bool local = is_client_initiated(sid) ==
        (impl_->connection_role == quic_role::client);
    if (is_bidirectional(sid) || local)
        impl_->encoded_send_frames.push_back(encode_frame(reset_stream_frame{
            sid, application_error_code, final_size}));
    if (is_bidirectional(sid) || !local)
        impl_->encoded_send_frames.push_back(encode_frame(stop_sending_frame{
            sid, application_error_code}));
    auto readiness = stream->second.readiness;
    if (fully_closed)
        (void)retire_stream(sid);
    (void)readiness->try_send({});
    guard.release();
    impl_->receive_mutex.unlock();
    co_await flush_send_queue();
    co_return {};
}

auto quic_connection::is_stream_cancelled(stream_id sid) const noexcept -> bool
{
    return (!impl_->remotely_cancelled_streams.empty() &&
               impl_->remotely_cancelled_streams.contains(sid)) ||
        impl_->connection_state == connection_state::closing ||
        impl_->connection_state == connection_state::draining ||
        impl_->connection_state == connection_state::closed;
}

void quic_connection::register_stream_cancellation(stream_id sid,
    cancel_token& token) noexcept
{
    if (impl_->remotely_cancelled_streams.contains(sid) ||
        impl_->connection_state == connection_state::closing ||
        impl_->connection_state == connection_state::draining ||
        impl_->connection_state == connection_state::closed)
    {
        token.cancel();
        return;
    }
    impl_->stream_cancellation_observers.insert_or_assign(sid, std::addressof(token));
}

void quic_connection::unregister_stream_cancellation(stream_id sid) noexcept
{
    impl_->stream_cancellation_observers.erase(sid);
}

auto quic_connection::async_open_stream(bool bidirectional)
    -> task<std::expected<stream_id, std::error_code>>
{
    co_await impl_->receive_mutex.lock();
    async_lock_guard guard{impl_->receive_mutex, std::adopt_lock};
    if (is_closed() || impl_->connection_state == connection_state::closing ||
        impl_->connection_state == connection_state::draining)
        co_return std::unexpected(std::make_error_code(std::errc::not_connected));
    auto& next = bidirectional ? impl_->next_bidi_stream : impl_->next_uni_stream;
    const auto id = next;
    if (id > ((std::uint64_t{1} << 62U) - 1U))
        co_return std::unexpected(make_error_code(quic_errc::stream_limit_error));
    const auto opened_count = id / 4 + 1;
    const auto limit = bidirectional ? impl_->peer_max_streams_bidi : impl_->peer_max_streams_uni;
    if (opened_count > limit)
        co_return std::unexpected(make_error_code(quic_errc::stream_limit_error));
    (void)impl_->ensure_local_stream(id);
    impl_->pending_priority_streams.erase(id);
    co_return id;
}

auto quic_connection::try_accept_stream() noexcept -> std::optional<stream_id>
{
    if (is_closed() || impl_->connection_state == connection_state::draining)
        return std::nullopt;
    return impl_->accepted_streams.try_receive();
}

auto quic_connection::async_accept_stream()
    -> task<std::expected<stream_id, std::error_code>>
{
    if (is_closed() || impl_->connection_state == connection_state::draining)
        co_return std::unexpected(std::make_error_code(std::errc::not_connected));
    auto stream = co_await impl_->accepted_streams.receive();
    if (!stream)
        co_return std::unexpected(std::make_error_code(std::errc::not_connected));
    co_return *stream;
}

auto quic_connection::retire_stream(stream_id sid)
    -> std::expected<void, std::error_code>
{
    const auto stream = impl_->streams.find(sid);
    if (stream == impl_->streams.end())
        return std::unexpected(std::make_error_code(std::errc::no_such_file_or_directory));
    if ((stream->second.has_deferred_reset &&
            (!stream->second.deferred_reset_queued ||
                (stream->second.deferred_reset_stop_peer && !stream->second.deferred_stop_queued))) ||
        stream->second.value->state() != stream_state::closed)
        return std::unexpected(std::make_error_code(std::errc::operation_in_progress));

    bool credit_updated{};
    if (is_client_initiated(sid) != (impl_->connection_role == quic_role::client))
    {
        const auto bidirectional = is_bidirectional(sid);
        auto& limit = bidirectional ? impl_->local_max_streams_bidi
                                    : impl_->local_max_streams_uni;
        const auto configured_window = bidirectional
            ? impl_->config.max_streams_bidi
            : impl_->config.max_streams_uni;
        auto& retired = bidirectional ? impl_->retired_peer_streams_bidi
                                     : impl_->retired_peer_streams_uni;
        constexpr auto maximum_streams = std::uint64_t{1} << 60U;
        if (retired < maximum_streams)
            ++retired;
        const auto window = std::min(configured_window, maximum_streams);
        const auto available = window + std::min(retired, maximum_streams - window);
        const auto replenish_threshold = std::max<std::uint64_t>(1U,
            window / 2U);
        // MAX_STREAMS is an absolute, monotonic credit limit.  Updating it for
        // every completed request creates one retransmittable control frame
        // per request and makes a long connection walk old credit updates on
        // PTO. Batch actual retirements; a high stream ID does not release
        // the credit still occupied by unfinished lower-numbered streams.
        if (available > limit && available - limit >= replenish_threshold)
        {
            limit = available;
            credit_updated = true;
            impl_->encoded_send_frames.push_back(encode_frame(max_streams_frame{limit,
                bidirectional}));
        }
    }
    impl_->retired_streams.insert(sid,
        retired_stream_history::final_sizes{
            stream->second.value->bytes_received(), stream->second.value->bytes_sent()});
    if (!impl_->remotely_cancelled_streams.empty())
        impl_->remotely_cancelled_streams.erase(sid);
    impl_->stream_scheduler.retire_stream(sid);
    if (!impl_->pending_priority_streams.empty())
        impl_->pending_priority_streams.erase(sid);
    auto readiness = stream->second.readiness;
    if (impl_->stream_node_pool.size() < quic_connection_impl::stream_node_pool_capacity &&
        is_client_initiated(sid) != (impl_->connection_role == quic_role::client))
    {
        if (impl_->stream_node_pool.capacity() == 0U)
            impl_->stream_node_pool.reserve(quic_connection_impl::stream_node_pool_capacity);
        impl_->stream_node_pool.push_back(impl_->streams.extract(stream));
    }
    else
        impl_->streams.erase(stream);
    auto* const context = std::addressof(impl_->ctx);
    std::unique_ptr<std::function<void()>> notification;
    if (credit_updated)
    {
        impl_->send_flush_requested.store(true, std::memory_order_release);
        if (impl_->timer_deadline_observer)
        {
            // Retirement also runs inside packet parsing. Carry only the
            // immutable weak observer across the deferred control-plane edge.
            notification = std::make_unique<std::function<void()>>(
                [observer = impl_->timer_deadline_observer,
                    deadline = std::chrono::steady_clock::now()] { observer(deadline); });
        }
        else if (const auto token = impl_->receive_wait_token;
            token && token->pending_.load(std::memory_order_acquire))
        {
            impl_->receive_rearm_requested.store(true, std::memory_order_release);
            token->request_cancel();
            notification = std::make_unique<std::function<void()>>(
                [token] { token->dispatch_cancel(); });
        }
    }
    readiness->close();
    // Completion can resume application code synchronously. No connection
    // storage is accessed after notifying readiness.
    if (notification)
    {
        context->post([](void* value)
            {
                // post's cleanup owns only callbacks discarded before dispatch.
                // A dispatched callback must release its notification itself.
                std::unique_ptr<std::function<void()>> owned{
                    static_cast<std::function<void()>*>(value)};
                (*owned)();
            },
            notification.get(), [](void* value) { delete static_cast<std::function<void()>*>(value); });
        (void)notification.release();
    }
    return {};
}

auto quic_connection::context() noexcept -> io_context&
{
    return impl_->ctx;
}

auto quic_connection::async_close(std::error_code error, std::string_view reason,
    bool application_error) -> task<void>
{
    co_await impl_->receive_mutex.lock();
    async_lock_guard guard{impl_->receive_mutex, std::adopt_lock};
    if (is_closed() || impl_->connection_state == connection_state::draining)
        co_return;

    // A close frame must not remain behind application data or a saturated
    // congestion window. It is not retransmittable application data and the
    // peer needs it promptly to release listener-owned connection state.
    impl_->stream_scheduler = quic_stream_scheduler{};
    impl_->pending_priority_streams.clear();
    impl_->send_queue.clear();
    impl_->encoded_send_frames.clear();
    impl_->unreliable_send_frames.clear();
    impl_->early_data_send_frames.clear();
    impl_->write_commands.fail_all(std::make_error_code(std::errc::operation_canceled));
    impl_->encoded_send_frames.push_back(encode_frame(connection_close_frame{
        static_cast<std::uint64_t>(error.value()), 0, std::string(reason), application_error}));
    impl_->connection_state = connection_state::closing;
    guard.release();
    impl_->receive_mutex.unlock();
    co_await flush_send_queue();
    // flush_send_queue() can yield ownership to an existing writer. Join it
    // before reclaiming the queued CLOSE or its packet/recovery storage.
    co_await impl_->flush_mutex.lock();
    async_lock_guard writer_join{impl_->flush_mutex, std::adopt_lock};
    if (!is_closed())
        close_transport(error ? error : std::make_error_code(std::errc::operation_canceled));
}

auto quic_connection::async_probe_path(std::uint32_t path_id, endpoint peer)
    -> task<std::expected<void, std::error_code>>
{
    co_return co_await async_probe_path_impl(path_id, std::move(peer), nullptr);
}

auto quic_connection::async_probe_path(std::uint32_t path_id, endpoint peer,
    udp::udp_socket& local_socket) -> task<std::expected<void, std::error_code>>
{
    co_return co_await async_probe_path_impl(path_id, std::move(peer),
        std::addressof(local_socket));
}

auto quic_connection::async_probe_path_impl(std::uint32_t path_id, endpoint peer,
    udp::udp_socket* path_socket) -> task<std::expected<void, std::error_code>>
{
    std::vector<std::byte> probe;
    std::array<std::byte, 8> challenge{};
    const auto key = peer.to_string();
    udp::udp_socket* selected_path_socket = path_socket;
    auto retry_interval = std::chrono::milliseconds{20};
    auto validation_deadline = std::chrono::steady_clock::now();
    {
        co_await impl_->receive_mutex.lock();
        quic_connection_impl::listener_state_guard guard{*this, *impl_};
        if (!impl_->multipath_negotiated || path_id == 0U ||
            !impl_->config.multipath_initial_max_path_id ||
            path_id > *impl_->config.multipath_initial_max_path_id)
            co_return std::unexpected(std::make_error_code(std::errc::operation_not_permitted));
        const auto path = impl_->application_paths.find(path_id);
        if (path == impl_->application_paths.end() || path->second->locally_abandoned ||
            path->second->peer_abandoned || !impl_->path_peer_connection_id(*path->second))
            co_return std::unexpected(std::make_error_code(std::errc::no_such_file_or_directory));
        if (path_socket && (!path_socket->is_open() || std::addressof(path_socket->context()) != std::addressof(impl_->socket_context)))
            co_return std::unexpected(std::make_error_code(std::errc::invalid_argument));
        if (path_socket)
            path->second->path_socket = path_socket;
        else
            selected_path_socket = path->second->path_socket;
        bool inserted_validation{};
        if (const auto pending = impl_->pending_path_validations.find(key);
            pending != impl_->pending_path_validations.end())
        {
            // Path CID control frames and the first PATH_CHALLENGE can cross
            // on the wire. Re-send the same opaque challenge once the peer
            // CID becomes available; this is idempotent and avoids turning
            // that legal reordering into a permanently unvalidated path.
            if (pending->second.path_id != path_id)
                co_return std::unexpected(std::make_error_code(std::errc::operation_in_progress));
            challenge = pending->second.challenge;
        }
        else
        {
            if (impl_->pending_path_validations.size() >= std::max<std::size_t>(
                                                              1U, impl_->config.max_pending_path_validations))
                co_return std::unexpected(std::make_error_code(std::errc::resource_unavailable_try_again));
            if (RAND_bytes(reinterpret_cast<unsigned char*>(challenge.data()),
                    static_cast<int>(challenge.size())) != 1)
                co_return std::unexpected(std::make_error_code(std::errc::io_error));
            impl_->pending_path_validations.emplace(key,
                quic_connection_impl::path_validation{peer, challenge,
                    std::chrono::steady_clock::now(), path_id});
            inserted_validation = true;
        }
        path->second->validated = false;
        // Validation is a control-plane exchange, not merely a successful
        // UDP submission. Bound the wait by three PTOs with the initial-RTT
        // floor, while retrying often enough to survive a lost datagram.
        const auto pto = path->second->recovery.pto_duration();
        validation_deadline = std::chrono::steady_clock::now() +
            impl_->path_validation_timeout(*path->second);
        retry_interval = std::clamp(
            std::chrono::duration_cast<std::chrono::milliseconds>(pto / 2),
            std::chrono::milliseconds{20}, std::chrono::milliseconds{200});
        const auto previous_path = impl_->sending_application_path_id;
        impl_->sending_application_path_id = path_id;
        probe = pack_path_validation_packet(encode_frame(path_challenge_frame{challenge}));
        impl_->sending_application_path_id = previous_path;
        if (probe.empty())
        {
            if (inserted_validation)
                impl_->pending_path_validations.erase(key);
            co_return std::unexpected(std::make_error_code(std::errc::protocol_error));
        }
    }
    auto sent = co_await send_datagram(probe, peer, selected_path_socket);
    if (!sent && !is_nonfatal_udp_path_error(sent.error()))
        co_return std::unexpected(sent.error());

    for (;;)
    {
        const auto now = std::chrono::steady_clock::now();
        if (now >= validation_deadline)
        {
            co_await impl_->receive_mutex.lock();
            quic_connection_impl::listener_state_guard guard{*this, *impl_};
            if (const auto pending = impl_->pending_path_validations.find(key);
                pending != impl_->pending_path_validations.end() &&
                pending->second.path_id == path_id && pending->second.challenge == challenge)
                impl_->pending_path_validations.erase(pending);
            co_return std::unexpected(std::make_error_code(std::errc::timed_out));
        }

        const auto wait = std::min(
            retry_interval,
            std::chrono::duration_cast<std::chrono::milliseconds>(validation_deadline - now));
        const auto waited = co_await async_timer_wait(impl_->ctx, wait);
        if (!waited)
            co_return std::unexpected(waited.error());

        std::vector<std::byte> retry;
        {
            co_await impl_->receive_mutex.lock();
            quic_connection_impl::listener_state_guard guard{*this, *impl_};
            if (impl_->connection_state == connection_state::closed)
                co_return std::unexpected(std::make_error_code(std::errc::operation_canceled));
            const auto path = impl_->application_paths.find(path_id);
            if (path == impl_->application_paths.end() || path->second->locally_abandoned ||
                path->second->peer_abandoned)
                co_return std::unexpected(std::make_error_code(std::errc::operation_canceled));
            if (path->second->validated)
                co_return {};
            const auto pending = impl_->pending_path_validations.find(key);
            if (pending == impl_->pending_path_validations.end() ||
                pending->second.path_id != path_id || pending->second.challenge != challenge)
                co_return std::unexpected(std::make_error_code(std::errc::timed_out));

            const auto previous_path = impl_->sending_application_path_id;
            impl_->sending_application_path_id = path_id;
            retry = pack_path_validation_packet(
                encode_frame(path_challenge_frame{challenge}));
            impl_->sending_application_path_id = previous_path;
            if (retry.empty())
                co_return std::unexpected(std::make_error_code(std::errc::protocol_error));
        }
        sent = co_await send_datagram(retry, peer, selected_path_socket);
        if (!sent && !is_nonfatal_udp_path_error(sent.error()))
            co_return std::unexpected(sent.error());
    }
}

auto quic_connection::set_path_backup(std::uint32_t path_id, bool backup)
    -> std::expected<void, std::error_code>
{
    if (!impl_->multipath_negotiated)
        return std::unexpected(std::make_error_code(std::errc::operation_not_permitted));
    const auto path = impl_->application_paths.find(path_id);
    if (path == impl_->application_paths.end() || path->second->locally_abandoned ||
        path->second->peer_abandoned)
        return std::unexpected(std::make_error_code(std::errc::no_such_file_or_directory));
    path->second->locally_marks_backup = backup;
    ++path->second->next_local_path_status_sequence;
    impl_->encoded_send_frames.push_back(encode_frame(path_status_frame{
        path_id, path->second->next_local_path_status_sequence, backup}));
    impl_->send_flush_requested.store(true, std::memory_order_release);
    if (impl_->timer_deadline_observer)
        impl_->publish_timer_deadline(next_timer_deadline());
    else if (impl_->receive_wait_token && impl_->receive_wait_token->pending_.load(std::memory_order_acquire))
        impl_->receive_wait_token->cancel();
    return {};
}

auto quic_connection::async_abandon_path(std::uint32_t path_id,
    std::uint64_t error_code) -> task<std::expected<void, std::error_code>>
{
    co_await impl_->receive_mutex.lock();
    quic_connection_impl::listener_state_guard guard{*this, *impl_};
    if (!impl_->multipath_negotiated || path_id == 0U)
        co_return std::unexpected(std::make_error_code(std::errc::operation_not_permitted));
    const auto path = impl_->application_paths.find(path_id);
    if (path == impl_->application_paths.end() || path->second->locally_abandoned ||
        path->second->peer_abandoned)
        co_return std::unexpected(std::make_error_code(std::errc::no_such_file_or_directory));

    // The peer's CIDs for this Path ID are immediately retired locally.  Keep
    // our local CID routes and recovery state until the PTO grace deadline so
    // in-flight peer packets are discarded safely rather than misrouted.
    path->second->locally_abandoned = true;
    impl_->retired_path_ids.insert(path_id);
    path->second->peer_connection_id.reset();
    path->second->active_peer_cid_sequence.reset();
    impl_->peer_path_connection_ids.erase(path_id);
    path->second->abandonment_deadline = std::chrono::steady_clock::now() +
        path->second->recovery.pto_duration() * 3;
    impl_->encoded_send_frames.push_back(encode_frame(path_abandon_frame{
        path_id, error_code}));
    impl_->send_flush_requested.store(true, std::memory_order_release);
    guard.unlock_and_notify();
    if (!impl_->timer_deadline_observer && impl_->receive_wait_token &&
        impl_->receive_wait_token->pending_.load(std::memory_order_acquire))
        impl_->receive_wait_token->cancel();
    co_return {};
}

auto quic_connection::discovered_path_mtu(std::uint32_t path_id) const
    -> std::optional<std::size_t>
{
    const auto path = impl_->application_paths.find(path_id);
    if (path == impl_->application_paths.end())
        return std::nullopt;
    return path->second->discovered_max_datagram_payload;
}

auto quic_connection::path_is_validated(std::uint32_t path_id) const noexcept -> bool
{
    const auto path = impl_->application_paths.find(path_id);
    return path != impl_->application_paths.end() && path->second->validated &&
        !path->second->locally_abandoned && !path->second->peer_abandoned;
}

auto quic_connection::local_path_endpoint(std::uint32_t path_id)
    -> std::expected<endpoint, std::error_code>
{
    const auto path = impl_->application_paths.find(path_id);
    if (path == impl_->application_paths.end())
        return std::unexpected(std::make_error_code(std::errc::no_such_file_or_directory));
    auto* socket = path->second->path_socket ? path->second->path_socket : impl_->socket;
    return socket->native_socket().local_endpoint();
}

auto quic_connection::register_cid(connection_id cid) -> std::expected<void, std::error_code>
{
    if (cid.empty() || cid.size() > max_cid_length)
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    auto [_, inserted] = impl_->cids.emplace(cid, this);
    if (!inserted)
        return std::unexpected(std::make_error_code(std::errc::file_exists));
    impl_->local_connection_id = std::move(cid);
    impl_->local_cid_path_ids.emplace(*impl_->local_connection_id, 0U);
    if (impl_->local_connection_ids.empty())
    {
        std::array<std::byte, 16> reset_token{};
        if (impl_->connection_role == quic_role::server)
        {
            auto generated = make_stateless_reset_token(impl_->config, *impl_->local_connection_id);
            if (!generated)
            {
                impl_->cids.erase(*impl_->local_connection_id);
                impl_->local_connection_id.reset();
                return std::unexpected(generated.error());
            }
            reset_token = *generated;
        }
        impl_->local_connection_ids.emplace(0U,
            quic_connection_impl::local_cid_info{*impl_->local_connection_id, reset_token});
        impl_->local_cid_route_generation.fetch_add(1U, std::memory_order_release);
    }
    return {};
}

auto quic_connection::unregister_cid(connection_id cid) -> task<void>
{
    impl_->cids.erase(cid);
    impl_->local_cid_path_ids.erase(cid);
    const auto erased = std::erase_if(impl_->local_connection_ids, [&cid](const auto& entry)
        {
            return entry.second.cid == cid;
        });
    if (erased != 0U)
        impl_->local_cid_route_generation.fetch_add(1U, std::memory_order_release);
    if (impl_->local_connection_id && *impl_->local_connection_id == cid)
        impl_->local_connection_id.reset();
    co_return;
}

auto quic_connection::close_stream_readiness() noexcept -> void
{
    std::vector<std::shared_ptr<channel<std::monostate>>> readiness;
    readiness.reserve(impl_->streams.size());
    for (const auto& [_, stream] : impl_->streams)
        readiness.push_back(stream.readiness);
    // Pop only the observer being called. A synchronous completion can
    // unregister another token; it must remove that still-pending observer
    // from this live map before its owner is destroyed.
    while (!impl_->stream_cancellation_observers.empty())
    {
        const auto observer = impl_->stream_cancellation_observers.begin();
        auto* token = observer->second;
        impl_->stream_cancellation_observers.erase(observer);
        token->cancel();
    }
    for (const auto& latch : readiness)
        latch->close();
    impl_->received_application_datagrams.close();
}

auto quic_connection::close_transport(std::error_code error, connection_state state) noexcept -> void
{
    impl_->connection_state = state;
    impl_->terminal_send_error = error;
    impl_->send_queue.clear();
    impl_->encoded_send_frames.clear();
    impl_->unreliable_send_frames.clear();
    impl_->early_data_send_frames.clear();
    impl_->stream_scheduler = quic_stream_scheduler{};
    impl_->pending_priority_streams.clear();
    for (const auto space : {pn_space::initial, pn_space::handshake, pn_space::application})
        impl_->recovery.discard_packet_number_space(space);
    for (auto& [_, path] : impl_->application_paths)
        path->recovery.discard_packet_number_space(pn_space::application);
    impl_->write_commands.fail_all(error);
    impl_->accepted_streams.close();
    close_stream_readiness();
    impl_->streams.clear();
    impl_->has_deferred_stream_cancellations = false;
    impl_->remotely_cancelled_streams.clear();
    if (state == connection_state::draining)
        return;
    impl_->receive_rearm_requested.store(false, std::memory_order_release);
    if (impl_->receive_wait_token)
        impl_->receive_wait_token->cancel();
    if (impl_->owned_socket)
        impl_->socket->close();
}

auto quic_connection::is_closed() const noexcept -> bool
{
    return impl_->connection_state == connection_state::closed;
}

auto quic_connection::state() const noexcept -> connection_state
{
    return impl_->connection_state;
}

auto quic_connection::datagrams_configured() const noexcept -> bool
{
    return impl_->config.max_datagram_frame_size != 0U;
}

auto quic_connection::native_socket() -> udp::udp_socket&
{
    return *impl_->socket;
}

auto quic_connection::peer_endpoint() const noexcept -> const endpoint&
{
    return impl_->peer;
}

auto quic_connection::role() const noexcept -> quic_role
{
    return impl_->connection_role;
}

auto quic_connection::local_cid() const noexcept -> const connection_id*
{
    return impl_->local_connection_id ? std::addressof(*impl_->local_connection_id) : nullptr;
}

auto quic_connection::local_cids() const -> std::vector<connection_id>
{
    std::vector<connection_id> result;
    std::size_t path_count{};
    for (const auto& [_, path_cids] : impl_->local_path_connection_ids)
        path_count += path_cids.size();
    result.reserve(impl_->local_connection_ids.size() + path_count);
    for (const auto& [_, info] : impl_->local_connection_ids)
        result.push_back(info.cid);
    for (const auto& [_, path_cids] : impl_->local_path_connection_ids)
        for (const auto& [_, info] : path_cids)
            result.push_back(info.cid);
    return result;
}

auto quic_connection::local_cid_routes() const -> std::vector<local_cid_route>
{
    std::vector<local_cid_route> result;
    std::size_t path_count{};
    for (const auto& [_, path_cids] : impl_->local_path_connection_ids)
        path_count += path_cids.size();
    result.reserve(impl_->local_connection_ids.size() + path_count);
    for (const auto& [_, info] : impl_->local_connection_ids)
        result.push_back({info.cid, info.stateless_reset_token});
    // The shared HTTP/3 listener routes solely by DCID. Non-zero Path IDs
    // have their own CID sequence spaces, so omitting them here makes every
    // valid first multipath packet look like an unknown connection.
    for (const auto& [_, path_cids] : impl_->local_path_connection_ids)
        for (const auto& [_, info] : path_cids)
            result.push_back({info.cid, info.stateless_reset_token});
    return result;
}

auto quic_connection::local_cid_route_generation() const noexcept -> std::uint64_t
{
    return impl_->local_cid_route_generation.load(std::memory_order_acquire);
}

auto quic_connection::take_retired_local_cid_routes() -> std::vector<local_cid_route>
{
    std::vector<local_cid_route> result;
    result.reserve(impl_->retired_local_connection_ids.size());
    for (const auto& info : impl_->retired_local_connection_ids)
        result.push_back({info.cid, info.stateless_reset_token});
    impl_->retired_local_connection_ids.clear();
    return result;
}

auto quic_connection::set_original_destination_connection_id(connection_id cid)
    -> std::expected<void, std::error_code>
{
    if (impl_->connection_role != quic_role::server || impl_->connection_state != connection_state::idle ||
        cid.empty() || cid.size() > max_cid_length)
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    if (!impl_->local_connection_id)
        return std::unexpected(std::make_error_code(std::errc::operation_not_permitted));
    auto configured = impl_->tls->configure_retry_transport_parameters(cid,
        *impl_->local_connection_id);
    if (!configured)
        return std::unexpected(configured.error());
    impl_->original_destination_id = std::move(cid);
    return {};
}

void quic_connection::schedule_idle_timeout()
{
    if (impl_->config.idle_timeout <= std::chrono::milliseconds::zero())
    {
        impl_->idle_deadline.reset();
        return;
    }
    impl_->idle_deadline = std::chrono::steady_clock::now() + impl_->config.idle_timeout;
}

void quic_connection::handle_idle_timeout()
{
    // RFC 9000 §10.1: an idle timeout closes the connection without sending
    // a CONNECTION_CLOSE frame, because the peer may already be unreachable.

    close_transport(std::make_error_code(std::errc::timed_out));
}

auto quic_connection::can_write_to_stream(stream_id sid) noexcept -> bool
{
    return impl_->streams.contains(sid) && !is_closed();
}

} // namespace cnetmod::quic

    #endif
#endif
