namespace {

    class stream_wait_cancellation
    {
    public:
        stream_wait_cancellation(io_context& io, cancel_token& token,
            std::shared_ptr<channel<std::monostate>> progress)
            : io_(io), token_(token), progress_(std::move(progress))
        {
            node_.callback_arg = this;
            node_.callback = [](void* value)
            {
                auto& self = *static_cast<stream_wait_cancellation*>(value);
                self.dispatched_ = true;
                const auto waiter = self.waiter_;
                auto progress = self.progress_;
                // Sending may resume and destroy this registration.
                (void)progress->try_send({});
                if (waiter)
                    waiter.resume();
            };
            const auto notify = [](void* value) noexcept
            {
                auto& self = *static_cast<stream_wait_cancellation*>(value);
                self.io_.post_node_raw(&self.node_);
            };
            if (!token_.register_callback(this, notify))
                notify(this);
        }
        auto await_ready() noexcept -> bool
        {
            return token_.complete_callback(this) || dispatched_;
        }
        void await_suspend(std::coroutine_handle<> waiter) noexcept
        {
            waiter_ = waiter;
        }
        void await_resume() noexcept
        {
            token_.finish_callback(this);
        }
    private:
        io_context& io_;
        cancel_token& token_;
        std::shared_ptr<channel<std::monostate>> progress_;
        post_node node_;
        std::coroutine_handle<> waiter_;
        bool dispatched_{};
    };

    class received_packet_ranges
    {
    public:
        struct interval
        {
            std::uint64_t low;
            std::uint64_t high;
        };

        [[nodiscard]] auto empty() const noexcept -> bool { return ranges_.empty(); }
        [[nodiscard]] auto ranges() const noexcept -> std::span<const interval>
        {
            return ranges_;
        }
        auto clear() noexcept -> void { ranges_.clear(); }

        auto insert(std::uint64_t packet_number) -> void
        {
            auto next = std::ranges::lower_bound(ranges_, packet_number, {},
                &interval::high);
            if (next != ranges_.end() && next->low <= packet_number)
                return;

            const auto joins_previous = next != ranges_.begin() &&
                std::prev(next)->high != (std::numeric_limits<std::uint64_t>::max)() &&
                std::prev(next)->high + 1U == packet_number;
            const auto joins_next = next != ranges_.end() &&
                packet_number != (std::numeric_limits<std::uint64_t>::max)() &&
                packet_number + 1U == next->low;
            if (joins_previous && joins_next)
            {
                std::prev(next)->high = next->high;
                ranges_.erase(next);
            }
            else if (joins_previous)
                std::prev(next)->high = packet_number;
            else if (joins_next)
                next->low = packet_number;
            else
                ranges_.insert(next, interval{packet_number, packet_number});

            // Bound attacker-controlled reordering by range count while a
            // contiguous run of any length still occupies one compact entry.
            if (ranges_.size() > maximum_ranges)
                ranges_.erase(ranges_.begin());
        }

    private:
        static constexpr std::size_t maximum_ranges{256U};
        std::vector<interval> ranges_;
    };

    // RFC 9000 §19.3 encodes ACK ranges from the largest packet number down.
    // Keep this transformation beside the transport state rather than relying on
    // callers to hand-build gap values (an off-by-one here causes peers to declare
    // healthy packets lost).
    [[maybe_unused]] auto take_ack_frame(const received_packet_ranges& received)
        -> std::optional<ack_frame>
    {
        if (received.empty())
            return std::nullopt;

        ack_frame ack{};
        const auto ranges = received.ranges();
        const auto& highest = ranges.back();
        ack.largest_acked = highest.high;
        ack.first_ack_range = highest.high - highest.low;
        for (auto index = ranges.size() - 1U; index != 0U; --index)
        {
            const auto& previous = ranges[index];
            const auto& current = ranges[index - 1U];
            ack.ack_ranges.push_back(ack_range{
                previous.low - current.high - 2,
                current.high - current.low});
        }
        ack.ack_range_count = ack.ack_ranges.size();
        return ack;
    }

    [[maybe_unused]] auto record_ack_eliciting_packet(received_packet_ranges& received,
        std::uint64_t packet_number) -> void
    {
        received.insert(packet_number);
    }

    auto queue_crypto_frames(std::span<const std::byte> data,
        std::uint64_t& next_offset, std::size_t maximum_encoded_size,
        std::deque<std::vector<std::byte>>& destination) -> bool
    {
        auto candidate_offset = next_offset;
        std::deque<std::vector<std::byte>> candidates;
        std::size_t position{};
        while (position < data.size())
        {
            const auto remaining = data.size() - position;
            const auto offset_size = static_cast<std::size_t>(varint_size(candidate_offset));
            if (maximum_encoded_size <= 1U + offset_size + 1U)
                return false;

            auto chunk_size = std::min(remaining,
                maximum_encoded_size - 1U - offset_size - 1U);
            while (chunk_size != 0U)
            {
                const auto encoded_size = 1U + offset_size +
                    static_cast<std::size_t>(varint_size(chunk_size)) + chunk_size;
                if (encoded_size <= maximum_encoded_size)
                    break;
                chunk_size = maximum_encoded_size - 1U - offset_size -
                    static_cast<std::size_t>(varint_size(chunk_size));
            }
            if (chunk_size == 0U)
                return false;

            const auto chunk = data.subspan(position, chunk_size);
            candidates.push_back(encode_frame(crypto_frame{candidate_offset, chunk}));
            candidate_offset += chunk_size;
            position += chunk_size;
        }
        while (!candidates.empty())
        {
            destination.push_back(std::move(candidates.front()));
            candidates.pop_front();
        }
        next_offset = candidate_offset;
        return true;
    }

    [[maybe_unused]] auto fit_front_crypto_frame(std::deque<std::vector<std::byte>>& frames,
        std::size_t maximum_encoded_size) -> bool
    {
        if (frames.empty() || frames.front().size() <= maximum_encoded_size)
            return true;

        const auto& oversized = frames.front();
        const auto decoded = decode_frame(oversized);
        if (!decoded || decoded->second != oversized.size())
            return false;
        const auto* crypto = std::get_if<crypto_frame>(&decoded->first);
        if (!crypto)
            return false;

        std::deque<std::vector<std::byte>> fragments;
        auto offset = crypto->offset;
        if (!queue_crypto_frames(crypto->data, offset, maximum_encoded_size, fragments))
            return false;
        frames.pop_front();
        while (!fragments.empty())
        {
            frames.push_front(std::move(fragments.back()));
            fragments.pop_back();
        }
        return true;
    }

    constexpr auto packet_number_space_for(encryption_level level) noexcept -> pn_space
    {
        switch (level)
        {
        case encryption_level::initial:
            return pn_space::initial;
        case encryption_level::handshake:
            return pn_space::handshake;
        case encryption_level::application:
            return pn_space::application;
        case encryption_level::early_data:
            return pn_space::application;
        }
        return pn_space::application;
    }

    constexpr auto encryption_level_for(pn_space space) noexcept -> encryption_level
    {
        switch (space)
        {
        case pn_space::initial:
            return encryption_level::initial;
        case pn_space::handshake:
            return encryption_level::handshake;
        case pn_space::application:
            return encryption_level::application;
        }
        return encryption_level::application;
    }

    auto transport_params_from_config(const quic_config& config) -> transport_params
    {
        transport_params params{};
        params.max_udp_payload_size = std::clamp<std::uint64_t>(
            config.max_udp_payload_size, min_initial_pkt_size, max_udp_receive_payload);
        params.max_datagram_frame_size = std::min(config.max_datagram_frame_size,
            params.max_udp_payload_size);
        params.initial_max_data = config.max_data;
        params.initial_max_stream_data_bidi_local = config.max_stream_data;
        params.initial_max_stream_data_bidi_remote = config.max_stream_data;
        params.initial_max_stream_data_uni = config.max_stream_data;
        params.initial_max_streams_bidi = config.max_streams_bidi;
        params.initial_max_streams_uni = config.max_streams_uni;
        params.active_connection_id_limit = config.active_connection_id_limit;
        params.initial_max_path_id = config.multipath_initial_max_path_id;
        params.idle_timeout = config.idle_timeout;
        params.server_name = config.server_name;
        return params;
    }

    auto make_stateless_reset_token(const quic_config& config, const connection_id& cid)
        -> std::expected<std::array<std::byte, 16>, std::error_code>
    {
        if (config.stateless_reset_token_generator)
            return config.stateless_reset_token_generator(cid);

        std::array<std::byte, 16> token{};
        if (RAND_bytes(reinterpret_cast<unsigned char*>(token.data()), token.size()) != 1)
            return std::unexpected(std::make_error_code(std::errc::io_error));
        return token;
    }

    // UDP may report an ICMP error from a previous datagram on a later
    // recvfrom/sendto call. RFC 9000 requires a QUIC implementation to treat
    // that as a path signal, not as a connection-fatal transport error: a
    // different validated path can still carry the connection and PMTU/path
    // validation needs its normal PTO timeout to make the final decision.
    [[nodiscard]] auto is_nonfatal_udp_path_error(const std::error_code& error) noexcept -> bool
    {
        const auto condition = error.default_error_condition();
        return error == make_error_code(errc::connection_refused) ||
            error == make_error_code(errc::connection_reset) ||
            error == make_error_code(errc::connection_aborted) ||
            error == make_error_code(errc::host_unreachable) ||
            error == make_error_code(errc::network_down) ||
            error == make_error_code(errc::network_unreachable) ||
            condition == std::errc::connection_refused ||
            condition == std::errc::connection_reset ||
            condition == std::errc::connection_aborted ||
            condition == std::errc::host_unreachable ||
            condition == std::errc::network_down ||
            condition == std::errc::network_reset ||
            condition == std::errc::network_unreachable;
    }

    [[nodiscard, maybe_unused]] auto is_terminal_udp_send_error(const std::error_code& error) noexcept -> bool
    {
        const auto condition = error.default_error_condition();
        return !is_nonfatal_udp_path_error(error) &&
            error != make_error_code(errc::operation_would_block) &&
            condition != std::errc::operation_would_block &&
            condition != std::errc::resource_unavailable_try_again &&
            condition != std::errc::interrupted;
    }


} // namespace

struct quic_connection::quic_connection_impl
{
    io_context& ctx;
    io_context& socket_context;
    std::optional<udp::udp_socket> owned_socket;
    std::vector<std::byte> receive_storage;
    udp::udp_socket* socket{};
    endpoint peer;
    quic_role connection_role;
    quic_config config;
    connection_state connection_state{connection_state::idle};
    std::optional<connection_id> local_connection_id;
    std::optional<connection_id> peer_connection_id;
    std::optional<connection_id> initial_destination_id;
    std::optional<connection_id> original_destination_id;
    std::optional<quic_initial_keys> initial_keys;
    quic_version version{quic_version::v1};
    std::vector<std::byte> retry_token;
    bool retry_received{};
    std::optional<ssl_context> owned_tls_context;
    ssl_context* tls_context{};
    std::unique_ptr<quic_tls_session> tls;
    std::unordered_map<connection_id, quic_connection*> cids;

    struct local_cid_info
    {
        connection_id cid;
        std::array<std::byte, 16> stateless_reset_token{};
        std::uint32_t path_id{};
    };

    std::map<std::uint64_t, local_cid_info> local_connection_ids;
    // Path IDs other than zero have independent CID sequence spaces.  Keep
    // the RFC 9000 path-zero table unchanged and store the draft extension
    // tables separately so an identical sequence on two paths is valid.
    std::map<std::uint32_t, std::map<std::uint64_t, local_cid_info>>
        local_path_connection_ids;
    std::map<std::uint32_t, std::uint64_t> next_local_path_cid_sequences;
    std::vector<local_cid_info> retired_local_connection_ids;
    std::uint64_t next_local_cid_sequence{1};
    // Published to the UDP dispatcher, which may observe a connection while
    // its packet-owner advances the local CID set.
    std::atomic<std::uint64_t> local_cid_route_generation{1};

    struct peer_cid_info
    {
        connection_id cid;
        std::array<std::byte, 16> stateless_reset_token{};
        std::uint32_t path_id{};
    };

    std::map<std::uint64_t, peer_cid_info> peer_connection_ids;
    std::map<std::uint32_t, std::map<std::uint64_t, peer_cid_info>>
        peer_path_connection_ids;
    // Short-header DCIDs select the Path ID before packet-number recovery and
    // AEAD. A CID is immutable in that association for its full lifetime.
    std::unordered_map<connection_id, std::uint32_t> local_cid_path_ids;
    std::uint64_t peer_retire_prior_to{};
    std::optional<std::uint64_t> active_peer_cid_sequence;

    struct path_validation
    {
        endpoint peer;
        std::array<std::byte, 8> challenge{};
        time_point started;
        std::uint32_t path_id{};
    };

    // Keyed by the stable textual endpoint representation because endpoint
    // itself intentionally exposes no ordering relation. This is a bounded
    // control-plane map, never a packet hot-path routing table.
    std::map<std::string, path_validation, std::less<>> pending_path_validations;
    std::optional<endpoint> current_packet_sender;

    // Keep a stream and its one-token readiness latch in one tree entry.  A
    // QUIC STREAM frame used to probe two independent maps (and allocated two
    // map nodes) before it could notify its reader.  The connection's packet
    // owner serialises access, so co-locating the two pieces of per-stream
    // state removes that hot-path lookup without changing readiness semantics.
    struct stream_entry
    {
        std::unique_ptr<quic_stream> value;
        // It is intentionally bounded: a fast peer cannot accumulate
        // unbounded wake notifications while an application is processing a
        // previous read.
        std::shared_ptr<channel<std::monostate>> readiness;
        std::uint64_t deferred_reset_error{};
        bool local_send_accepted : 1 {};
        bool deferred_reset_stop_peer : 1 {};
        bool has_deferred_reset : 1 {};
        bool deferred_reset_queued : 1 {};
        bool deferred_stop_queued : 1 {};
    };

    std::unordered_map<stream_id, stream_entry> streams;
    // Retired peer-stream entries, kept with their stream object and (when
    // no one else holds it) their readiness channel, so that a request
    // stream reuses one instead of allocating three blocks.
    static constexpr std::size_t stream_node_pool_capacity{128U};
    std::vector<std::unordered_map<stream_id, stream_entry>::node_type> stream_node_pool;

    /// Inserts a fresh peer-stream entry; `id` must not be present.
    inline auto acquire_peer_stream(stream_id id)
        -> std::unordered_map<stream_id, stream_entry>::iterator
    {
        const auto bidirectional = is_bidirectional(id);
        if (!stream_node_pool.empty())
        {
            auto node = std::move(stream_node_pool.back());
            stream_node_pool.pop_back();
            node.key() = id;
            auto& entry = node.mapped();
            entry.value->reset(id, connection_role, bidirectional);
            if (entry.readiness.use_count() != 1 || !entry.readiness->reopen())
                entry.readiness = std::make_shared<channel<std::monostate>>(1);
            entry.deferred_reset_error = 0U;
            entry.local_send_accepted = false;
            entry.deferred_reset_stop_peer = false;
            entry.has_deferred_reset = false;
            entry.deferred_reset_queued = false;
            entry.deferred_stop_queued = false;
            return streams.insert(std::move(node)).position;
        }
        auto it = streams.try_emplace(id).first;
        it->second.value = std::make_unique<quic_stream>(id, connection_role, bidirectional);
        it->second.readiness = std::make_shared<channel<std::monostate>>(1);
        return it;
    }
    // Request handlers own these tokens; entries are removed before a handler
    // returns. QUIC packet processing and handlers share the same io_context,
    // so raw observer pointers need no cross-thread synchronization.
    std::map<stream_id, cancel_token*> stream_cancellation_observers;
    /**
     * Preserves remote stream cancellation until a late application observer
     * is registered, preventing RESET_STREAM or STOP_SENDING from being lost.
     */
    std::set<stream_id> remotely_cancelled_streams;

    retired_stream_history retired_streams;

    // While a datagram is parsed under receive_mutex, readers woken by its
    // STREAM frames are resumed only after the lock is released: resumed
    // inline they would find the state locked and fall back to a suspended
    // read per request. Packet parsing is the only collector.
    bool defer_stream_wakeups{};
    std::vector<channel<std::monostate>::pending_resumption> deferred_readiness;
    std::vector<channel<stream_id>::pending_resumption> deferred_accepts;
    inline auto resume_deferred_stream_wakeups() noexcept -> void
    {
        defer_stream_wakeups = false;
        // A resumed reader may parse another datagram and refill the lists.
        while (!deferred_accepts.empty() || !deferred_readiness.empty())
        {
            if (!deferred_accepts.empty())
            {
                auto accept = deferred_accepts.back();
                deferred_accepts.pop_back();
                accept.resume();
                continue;
            }
            auto readiness = deferred_readiness.back();
            deferred_readiness.pop_back();
            readiness.resume();
        }
    }
    channel<stream_id> accepted_streams;
    std::uint64_t peer_max_data;
    std::uint64_t sent_stream_data{};
    std::error_code terminal_send_error;
    std::error_code queued_protocol_error;
    std::uint64_t local_advertised_max_data;
    std::uint64_t received_stream_data{};
    std::uint64_t locally_consumed_data{};
    std::uint64_t peer_max_streams_bidi;
    std::uint64_t peer_max_streams_uni;
    std::uint64_t local_max_streams_bidi;
    std::uint64_t local_max_streams_uni;
    std::uint64_t retired_peer_streams_bidi{};
    std::uint64_t retired_peer_streams_uni{};
    // Authenticated MAX frames only; never provisional local configuration.
    std::uint64_t peer_max_data_from_frames{};
    std::uint64_t peer_max_streams_bidi_from_frames{};
    std::uint64_t peer_max_streams_uni_from_frames{};
    bool has_deferred_stream_cancellations{};
    bool peer_transport_parameters_applied{};

    // Pending 0-RTT retains its existing provisional initialization.
    // Ordinary 1-RTT starts at zero until authenticated peer limits apply.
    [[nodiscard]] inline auto initial_local_stream_send_limit(stream_id id) const
        -> std::optional<std::uint64_t>
    {
        if (!peer_transport_parameters_applied)
        {
            if (connection_role == quic_role::client &&
                tls->early_data_status() == early_data_state::pending)
                return std::nullopt;
            return 0U;
        }
        const auto& params = tls->received_transport_params();
        return is_unidirectional(id) ? params.initial_max_stream_data_uni
                                    : params.initial_max_stream_data_bidi_remote;
    }

    [[nodiscard]] inline auto can_defer_local_zero_send(stream_id id, const stream_entry& stream) const -> bool
    {
        const auto limit = is_bidirectional(id) ? peer_max_streams_bidi : peer_max_streams_uni;
        return (!peer_transport_parameters_applied || id / 4U + 1U > limit) &&
            is_client_initiated(id) == (connection_role == quic_role::client) &&
            !stream.local_send_accepted && !early_data_streams.contains(id) &&
            !early_data_rejected_observed &&
            (connection_role == quic_role::server || tls->early_data_status() == early_data_state::disabled) &&
            stream.value->bytes_sent() == 0U;
    }

    inline auto ensure_local_stream(stream_id id) -> stream_entry&
    {
        auto it = streams.find(id);
        if (it == streams.end())
        {
            // Publish only complete entries. Construction or map allocation
            // failure must leave both the map and next SID unchanged.
            stream_entry entry;
            entry.value = std::make_unique<quic_stream>(id, connection_role,
                is_bidirectional(id));
            if (const auto limit = initial_local_stream_send_limit(id))
                entry.value->set_initial_send_limit(*limit);
            else
                entry.value->update_send_limit(config.max_stream_data);
            entry.value->set_initial_receive_limit(config.max_stream_data);
            entry.value->init();
            entry.readiness = std::make_shared<channel<std::monostate>>(1);
            it = streams.try_emplace(id, std::move(entry)).first;
        }
        auto& next = is_bidirectional(id) ? next_bidi_stream : next_uni_stream;
        next = std::max(next, id + 4U);
        return it->second;
    }

    inline auto apply_initial_local_stream_send_limits() -> void
    {
        const auto& params = tls->received_transport_params();
        for (auto& [id, stream] : streams)
        {
            if (is_client_initiated(id) != (connection_role == quic_role::client))
                continue;
            const auto limit = is_unidirectional(id)
                ? params.initial_max_stream_data_uni
                : params.initial_max_stream_data_bidi_remote;
            // Streams begin at zero outside 0-RTT. Keep any genuine MAX_STREAM_DATA
            // already processed before this one-time transport-parameter step.
            stream.value->update_send_limit(limit);
        }
    }

    inline auto apply_initial_peer_send_limits() -> void
    {
        const auto& params = tls->received_transport_params();
        peer_max_data = std::max(params.initial_max_data, peer_max_data_from_frames);
        peer_max_streams_bidi = std::max(params.initial_max_streams_bidi,
            peer_max_streams_bidi_from_frames);
        peer_max_streams_uni = std::max(params.initial_max_streams_uni,
            peer_max_streams_uni_from_frames);
        apply_initial_local_stream_send_limits();
        if (has_deferred_stream_cancellations)
            send_flush_requested.store(true, std::memory_order_release);
    }

    bool handshake_confirmed{};
    bool multipath_negotiated{};
    std::uint32_t peer_max_path_id{};
    std::uint64_t next_bidi_stream;
    std::uint64_t next_uni_stream;
    std::deque<quic_frame_variant> send_queue;
    std::deque<quic_send_frame> encoded_send_frames;
    quic_stream_scheduler stream_scheduler;
    std::set<stream_id> pending_priority_streams;

    [[nodiscard]] inline auto has_prioritized_stream_frames() const noexcept -> bool
    {
        return !stream_scheduler.empty();
    }

    [[nodiscard]] inline auto prioritized_stream_frame_count() const noexcept -> std::size_t
    {
        return stream_scheduler.size();
    }

    inline auto enqueue_stream_frame(stream_id stream, quic_send_frame frame) -> void
    {
        stream_scheduler.enqueue(stream, std::move(frame));
    }

    [[nodiscard]] inline auto take_prioritized_stream_frame()
        -> std::optional<scheduled_quic_frame>
    {
        return stream_scheduler.take();
    }

    inline auto requeue_prioritized_stream_frame(scheduled_quic_frame frame) -> void
    {
        stream_scheduler.requeue(std::move(frame));
    }

    inline auto requeue_application_frame(quic_send_frame frame) -> void
    {
        if (!stream_scheduler.requeue_retransmission(frame))
            encoded_send_frames.push_front(std::move(frame));
    }

    inline auto set_stream_priority(stream_id stream, std::uint8_t urgency,
        bool incremental) noexcept -> void
    {
        if (retired_streams.contains(stream))
            return;
        if (!streams.contains(stream))
        {
            const bool local = is_client_initiated(stream) ==
                (connection_role == quic_role::client);
            const auto limit = is_bidirectional(stream)
                ? (local ? peer_max_streams_bidi : local_max_streams_bidi)
                : (local ? peer_max_streams_uni : local_max_streams_uni);
            // RFC 9218 permits future-stream updates. Retain a bounded set
            // inside the authenticated stream credit, without allocating a
            // QUIC stream merely for a priority hint.
            if (stream / 4U + 1U > limit ||
                (!pending_priority_streams.contains(stream) &&
                    pending_priority_streams.size() >= 256U))
                return;
            pending_priority_streams.insert(stream);
        }
        else
            pending_priority_streams.erase(stream);
        stream_scheduler.set_priority(stream, urgency, incremental);
    }

    inline auto return_receive_credit(std::uint64_t bytes) -> void
    {
        locally_consumed_data += bytes;
        if (local_advertised_max_data - locally_consumed_data <= config.max_data / 2U)
        {
            local_advertised_max_data = locally_consumed_data + config.max_data;
            encoded_send_frames.push_back(encode_frame(max_data_frame{
                local_advertised_max_data}));
        }
    }

    inline auto queue_protocol_close(quic_errc error, frame_type triggering_frame) -> void
    {
        if (queued_protocol_error)
            return;
        queued_protocol_error = make_error_code(error);
        connection_state = quic::connection_state::closing;
        send_queue.clear();
        encoded_send_frames.clear();
        unreliable_send_frames.clear();
        early_data_send_frames.clear();
        stream_scheduler = quic_stream_scheduler{};
        pending_priority_streams.clear();
        encoded_send_frames.push_back(encode_frame(connection_close_frame{
            static_cast<std::uint64_t>(error), static_cast<std::uint64_t>(triggering_frame),
            queued_protocol_error.message(), false}));
        send_flush_requested.store(true, std::memory_order_release);
    }

    // One coroutine-owned state domain serializes packet numbers, stream
    // state, recovery, and every frame queue. Packet construction enters this
    // domain briefly; UDP sends happen only after it is released.
    std::function<void(std::optional<std::chrono::steady_clock::time_point>)>
        timer_deadline_observer;
    // Last deadline published to the observer. Re-publishing an unchanged
    // future deadline would enqueue a duplicate listener entry and can
    // cancel/rearm its wakeup without making progress. Immediate (<= now)
    // edges are always published because the listener consumes them.
    std::optional<std::chrono::steady_clock::time_point> published_timer_deadline;
    inline auto publish_timer_deadline(
        std::optional<std::chrono::steady_clock::time_point> deadline) -> void
    {
        if (!timer_deadline_observer)
            return;
        if (deadline && published_timer_deadline == deadline &&
            *deadline > std::chrono::steady_clock::now())
        {
            return;
        }
        published_timer_deadline = deadline;
        timer_deadline_observer(deadline);
    }
    async_mutex receive_mutex;
    // The short-header receive path runs under receive_mutex, so one scratch
    // buffer is enough: copy the datagram once and decrypt it in place instead
    // of allocating a wire vector per candidate key and a second plaintext
    // vector for every packet.  Frame processing copies what it retains
    // (stream data, datagrams, crypto) before returning.
    std::vector<std::byte> receive_wire_buffer;
    // Publishes a snapshot while its state is still serialized, then releases
    // the mutex before notifying a shared listener. Covers every early return
    // without another task frame or an unlocked read of recovery state.
    struct listener_state_guard
    {
        quic_connection& connection;
        quic_connection_impl& state;
        bool locked{true};
        inline ~listener_state_guard() noexcept(false) { unlock_and_notify(); }
        inline auto unlock_and_notify() -> void
        {
            if (!locked)
                return;
            const auto deadline = state.timer_deadline_observer
                ? connection.next_timer_deadline() : std::nullopt;
            locked = false;
            state.receive_mutex.unlock();
            // As for every async member operation, its caller retains the
            // connection until this task completes. The observer is immutable.
            if (deadline)
                state.publish_timer_deadline(deadline);
        }
    };

    // Windows overlapped UDP sends on one socket must not be issued from
    // multiple coroutines concurrently; serialize the actual socket write
    // separately from packet construction.
    async_mutex socket_send_mutex;
    cancel_token send_cancel_token;
    // DATAGRAM frames are deliberately kept out of retransmission metadata.
    bounded_datagram_queue unreliable_send_frames;
    channel<std::vector<std::byte>> received_application_datagrams{128};
    // Packet parsing and socket writes are separate phases. A connection may
    // have many concurrent stream producers, but packet number, congestion
    // and pacing state have exactly one packet writer. `flush_mutex` is that
    // writer token; `send_flush_requested` is only a cross-coroutine wakeup
    // bit and must never be a plain bool.
    async_mutex flush_mutex;
    std::atomic<bool> send_flush_requested{};
    bool receive_batch_active{};
    inline auto can_start_requested_flush() -> bool
    {
        if (!send_flush_requested.load(std::memory_order_acquire) ||
            !flush_mutex.try_lock())
            return false;
        // An existing writer consumes this edge before releasing ownership.
        // Its socket completion must be allowed to run: an immediate receive
        // deadline while it is suspended would spin without submitting I/O.
        // Preserve the edge and use the actual PTO/idle deadline when busy.
        flush_mutex.unlock();
        return true;
    }
    // One flush admits a deeper burst so a wake-up that already has many
    // ready streams (HTTP/3 batch requests) turns into one sendmmsg instead
    // of several 16-packet rounds.
    static constexpr std::size_t max_send_batch_datagrams{64U};
    // The packet owner is unique for a connection, including across the
    // asynchronous socket submission below. Keep its MTU-sized ciphertext
    // allocations and reuse them on the next burst instead of allocating one
    // vector for every packet of every static response.
    std::array<std::vector<std::byte>, max_send_batch_datagrams>
        application_packet_storage;
    std::array<std::vector<std::byte>, max_send_batch_datagrams>
        application_payload_storage;

    // Application coroutines publish Command objects to the single packet
    // owner. The queue owns its fixed completion Object Pool.
    quic_write_queue write_commands;

    // A client connection may be blocked in a UDP receive with no outstanding
    // packet when a request coroutine creates new retransmittable data. Wake
    // that receive so it recalculates its PTO deadline instead of waiting for
    // the idle timeout. The token is owned by this connection and is reset
    // only after its completed receive operation has unwound.
    // Shared listeners never allocate a private receive cancellation token.
    std::shared_ptr<cancel_token> receive_wait_token;
    std::atomic<bool> receive_rearm_requested{};
    // 0-RTT bytes are deliberately isolated from normal application frames.
    // A rejected offer is never replayed by the transport: only the HTTP
    // layer knows whether a request is idempotent and may retry it at 1-RTT.
    std::deque<std::vector<std::byte>> early_data_send_frames;
    std::unordered_set<stream_id> early_data_streams;
    bool early_data_rejected_observed{};

    static inline auto early_frame(std::vector<std::byte> bytes) -> quic_send_frame
    {
        std::optional<stream_id> id;
        const auto decoded = decode_frame(bytes);
        if (decoded)
            if (const auto* stream = std::get_if<stream_frame>(&decoded->first))
                id = stream->stream_id;
        auto result = quic_send_frame::owned(std::move(bytes), id);
        result.mark_early_data();
        return result;
    }

    inline auto discard_queued_early_data() -> void
    {
        stream_scheduler.discard_early_data();
        std::erase_if(encoded_send_frames, [](const auto& frame) { return frame.is_early_data(); });
    }

    inline auto reject_early_data_streams() -> void
    {
        // A request stream can be opened while TLS still reports 0-RTT as
        // pending, then lose the race to the handshake result before its
        // first STREAM frame is classified as early data.  Treat every
        // client-initiated bidirectional stream from that boundary as
        // retryable transport work too. HTTP/3 already prevents unsafe
        // methods from using this path and decides whether to replay it.
        std::set<stream_id> rejected{early_data_streams.begin(),
            early_data_streams.end()};
        if (connection_role == quic_role::client)
        {
            for (const auto& [sid, _] : streams)
            {
                if (is_client_initiated(sid) && !is_unidirectional(sid))
                    rejected.insert(sid);
            }
        }
        for (const auto sid : rejected)
        {
            const auto stream = streams.find(sid);
            if (stream == streams.end())
                continue;
            const auto final_size = stream->second.value->bytes_sent();
            stream->second.value->stop_local();
            // A rejected 0-RTT stream is aborted in both directions.  Merely
            // queuing RESET_STREAM/STOP_SENDING leaves the local receive side
            // in `half_closed_local`, so an HTTP/3 response reader can wait
            // forever for readability even though the early bytes are gone.
            // Mark the receive direction reset as well; the readiness wakeup
            // below then makes async_recv() return EOF and lets the HTTP layer
            // reconnect and replay only idempotent requests at 1-RTT.
            (void)stream->second.value->reset_remote(stream->second.value->bytes_received());
            encoded_send_frames.push_back(encode_frame(reset_stream_frame{
                sid, 0x010cU, final_size}));
            if (is_bidirectional(sid))
                encoded_send_frames.push_back(encode_frame(stop_sending_frame{
                    sid, 0x010cU}));
            auto readiness = stream->second.readiness;
            (void)readiness->try_send({});
        }
        early_data_streams.clear();
    }

    // BoringSSL can expose a rejected 0-RTT offer by its terminal reason at
    // the same time that a handshake drive reports completion, rather than
    // by a distinct SSL_ERROR_EARLY_DATA_REJECTED result.  Observe the TLS
    // outcome at every handshake boundary so an affected HTTP/3 stream is
    // always woken and its owner can safely reconnect at 1-RTT.
    inline auto settle_early_data_outcome() -> std::expected<void, std::error_code>
    {
        if (connection_role != quic_role::client || early_data_rejected_observed)
            return {};
        if (tls->early_data_status() != early_data_state::rejected)
        {
            // Once application keys exist RFC 9001 forbids more 0-RTT.
            // Promote only work not yet sealed; sent early packets remain in
            // the shared Application Data recovery ledger until ACK/loss.
            if (tls->write_keys(encryption_level::application))
                while (!early_data_send_frames.empty())
                {
                    requeue_application_frame(early_frame(std::move(early_data_send_frames.back())));
                    early_data_send_frames.pop_back();
                }
            return {};
        }

        early_data_send_frames.clear();
        discard_queued_early_data();
        (void)application_paths.at(0U)->recovery.take_early_data_frames();
        early_data_rejected_observed = true;
        reject_early_data_streams();
        return tls->reset_after_early_data_rejection();
    }

    // Initial and Handshake packet number spaces remain connection-wide.
    // draft-ietf-quic-multipath-12 creates a separate Application Data packet
    // number space for every Path ID; all mutable 1-RTT recovery state lives
    // here rather than being shared by candidate paths.
    struct application_path_state
    {
        std::uint32_t id{};
        endpoint peer;
        std::optional<connection_id> local_connection_id;
        std::optional<connection_id> peer_connection_id;
        // Path zero uses the connection's original socket. Non-zero paths may
        // borrow an application-owned socket so each path can use a distinct
        // local UDP tuple without making QUIC own an unsafe receiver task.
        udp::udp_socket* path_socket{};
        std::optional<std::uint64_t> active_peer_cid_sequence;
        std::uint64_t peer_retire_prior_to{};
        std::uint64_t next_local_cid_sequence{};
        std::uint64_t last_path_status_sequence{};
        std::uint64_t next_local_path_status_sequence{};
        bool peer_marks_backup{};
        bool locally_marks_backup{};
        bool validated{};
        bool locally_abandoned{};
        bool peer_abandoned{};
        std::optional<time_point> abandonment_deadline;
        std::uint64_t bytes_received{};
        std::uint64_t bytes_sent{};
        std::uint64_t next_send_packet_number{};
        std::optional<std::uint64_t> largest_received_packet_number;
        received_packet_ranges received_ack_eliciting_packet_numbers;
        quic_recovery_controller recovery;
        std::optional<time_point> pacing_credit_updated_at;
        double pacing_credit_bytes{};
        // RFC 9000 starts every path at the 1200-byte minimum. The ceiling is
        // raised only by an acknowledged padded PING probe, independently for
        // each Path ID so a narrow/encapsulated route cannot regress another.
        std::size_t discovered_max_datagram_payload{min_initial_pkt_size};
        bool path_mtu_fast_probe{true};
        std::optional<std::size_t> path_mtu_probe_target;
        std::optional<std::size_t> path_mtu_probe_in_flight;
        std::optional<time_point> next_path_mtu_probe_at;

        inline application_path_state(std::uint32_t path_id, endpoint remote,
            const quic_config& options)
            : id(path_id), peer(std::move(remote)), recovery(options)
        {
        }
    };

    std::map<std::uint32_t, std::unique_ptr<application_path_state>> application_paths;
    // A Path ID participates in packet-protection nonces and is permanently
    // consumed once abandoned.  This outlives the three-PTO resource grace
    // state so delayed PATH_NEW_CONNECTION_ID frames can never resurrect it.
    std::set<std::uint32_t> retired_path_ids;
    std::uint32_t sending_application_path_id{};
    std::uint32_t receiving_application_path_id{};
    std::uint32_t next_application_path_to_send{};

    [[nodiscard]] inline auto sending_application_path() -> application_path_state&
    {
        return *application_paths.at(sending_application_path_id);
    }

    [[nodiscard]] inline auto sending_application_path() const -> const application_path_state&
    {
        return *application_paths.at(sending_application_path_id);
    }

    [[nodiscard]] inline auto receiving_application_path() -> application_path_state&
    {
        return *application_paths.at(receiving_application_path_id);
    }

    [[nodiscard]] inline auto path_peer_connection_id(const application_path_state& path)
        const -> const connection_id*
    {
        if (path.peer_connection_id)
            return std::addressof(*path.peer_connection_id);
        if (path.id == 0U && peer_connection_id)
            return std::addressof(*peer_connection_id);
        return nullptr;
    }

    [[nodiscard]] static inline auto path_validation_timeout(
        const application_path_state& path) noexcept -> time_point::duration
    {
        // A freshly observed path has no trustworthy RTT sample of its own.
        // Reusing a very small localhost or previous-path PTO can otherwise
        // expire validation in the same event batch that delivers a relayed
        // PATH_RESPONSE. Retain QUIC's initial RTT floor until validation.
        const auto initial_rtt = std::chrono::duration_cast<time_point::duration>(
            std::chrono::milliseconds{333});
        return std::max(path.recovery.pto_duration(), initial_rtt) * 3;
    }

    [[nodiscard]] inline auto select_application_path_for_send() -> std::uint32_t
    {
        // Path zero remains the pre-negotiation and fallback path.  Once
        // additional paths have completed validation, round-robin only over
        // paths that have a matching peer CID and are not backup paths.
        if (!multipath_negotiated)
            return 0U;
        const auto select = [this](bool allow_backup) -> std::optional<std::uint32_t>
        {
            for (const auto& [id, path] : application_paths)
            {
                if (id < next_application_path_to_send || path->locally_abandoned ||
                    path->peer_abandoned || !path->validated ||
                    (!allow_backup && (path->peer_marks_backup || path->locally_marks_backup)) ||
                    !path_peer_connection_id(*path))
                    continue;
                return id;
            }
            for (const auto& [id, path] : application_paths)
            {
                if (path->locally_abandoned || path->peer_abandoned || !path->validated ||
                    (!allow_backup && (path->peer_marks_backup || path->locally_marks_backup)) ||
                    !path_peer_connection_id(*path))
                    continue;
                return id;
            }
            return std::nullopt;
        };
        const auto chosen = select(false).or_else([&]
            {
                return select(true);
            });
        if (!chosen)
            return 0U;
        next_application_path_to_send = *chosen == std::numeric_limits<std::uint32_t>::max()
            ? 0U
            : *chosen + 1U;
        return *chosen;
    }

    [[nodiscard]] inline auto path_with_pending_ack() const -> std::optional<std::uint32_t>
    {
        for (const auto& [id, path] : application_paths)
        {
            // A PATH_ACK names the packet-number space being acknowledged,
            // not the path that carries the frame.  Keep this state visible
            // during the three-PTO abandonment grace period: a surviving
            // path can still carry the acknowledgement for a recently
            // abandoned path.  Suppressing it here makes the peer retain
            // recoverable bytes until its loss timer fires.
            if (!path->received_ack_eliciting_packet_numbers.empty())
                return id;
        }
        return std::nullopt;
    }

    [[nodiscard]] inline auto path_with_pending_mtu_probe() const -> std::optional<std::uint32_t>
    {
        for (const auto& [id, path] : application_paths)
        {
            if (path->path_mtu_probe_target && !path->locally_abandoned &&
                !path->peer_abandoned && path->validated &&
                path_peer_connection_id(*path))
                return id;
        }
        return std::nullopt;
    }

    [[nodiscard]] inline auto path_mtu_probe_limit() const noexcept -> std::size_t
    {
        const auto peer_limit = tls ? tls->received_transport_params().max_udp_payload_size
                                    : std::uint64_t{min_initial_pkt_size};
        const auto configured = std::min(config.max_udp_payload_size,
            config.max_path_mtu);
        return static_cast<std::size_t>(std::clamp<std::uint64_t>(
            std::min(configured, peer_limit), min_initial_pkt_size,
            max_udp_receive_payload));
    }

    [[nodiscard]] inline auto packet_payload_budget(const application_path_state& path) const noexcept
        -> std::size_t
    {
        const auto* destination_cid = path_peer_connection_id(path);
        const auto* keys = tls ? tls->write_keys(encryption_level::application) : nullptr;
        // Frame encodings are already part of the plaintext payload. Only the
        // short header, packet number, and AEAD tag sit outside it, so account
        // their exact negotiated sizes instead of leaving unused bytes in
        // every application datagram.
        const auto overhead = 1U + (destination_cid ? destination_cid->size() : 20U) +
            4U + (keys ? keys->tag_len : 16U);
        return path.discovered_max_datagram_payload > overhead
            ? path.discovered_max_datagram_payload - overhead
            : 0U;
    }

    inline auto arm_path_mtu_discovery(time_point now) noexcept -> void
    {
        if (!config.enable_path_mtu_discovery)
            return;
        for (auto& [_, path] : application_paths)
        {
            if (path->validated && !path->locally_abandoned && !path->peer_abandoned &&
                path->discovered_max_datagram_payload < path_mtu_probe_limit() &&
                !path->path_mtu_probe_target && !path->path_mtu_probe_in_flight &&
                !path->next_path_mtu_probe_at)
            {
                path->next_path_mtu_probe_at = now +
                    config.path_mtu_initial_probe_delay;
            }
        }
    }

    inline auto schedule_due_path_mtu_probes(time_point now) noexcept -> bool
    {
        if (!config.enable_path_mtu_discovery)
            return false;
        bool scheduled{};
        const auto ceiling = path_mtu_probe_limit();
        for (auto& [_, path] : application_paths)
        {
            if (!path->validated || path->locally_abandoned || path->peer_abandoned ||
                path->path_mtu_probe_target || path->path_mtu_probe_in_flight ||
                !path->next_path_mtu_probe_at ||
                *path->next_path_mtu_probe_at > now ||
                path->discovered_max_datagram_payload >= ceiling)
                continue;
            // Keep the first probe conservative. Its ACK unlocks fast growth
            // until a live probe is lost or reaches PTO, then keep +128.
            // confirmed < ceiling above makes subtraction/addition bounded.
            const auto confirmed = path->discovered_max_datagram_payload;
            const auto increment = std::min(ceiling - confirmed,
                path->path_mtu_fast_probe && confirmed > min_initial_pkt_size
                    ? confirmed : std::size_t{128U});
            path->path_mtu_probe_target = confirmed + increment;
            path->next_path_mtu_probe_at.reset();
            scheduled = true;
        }
        return scheduled;
    }

    [[nodiscard]] inline auto earliest_path_mtu_probe_deadline() const
        -> std::optional<time_point>
    {
        std::optional<time_point> earliest;
        for (const auto& [_, path] : application_paths)
        {
            if (path->next_path_mtu_probe_at &&
                (!earliest || *path->next_path_mtu_probe_at < *earliest))
                earliest = path->next_path_mtu_probe_at;
        }
        return earliest;
    }

    [[nodiscard]] inline auto path_can_carry_application_packet(std::uint32_t path_id) const -> bool
    {
        const auto path = application_paths.find(path_id);
        return path != application_paths.end() && !path->second->locally_abandoned &&
            !path->second->peer_abandoned && path->second->validated &&
            path_peer_connection_id(*path->second);
    }

    [[nodiscard]] inline auto can_send_on_path(const application_path_state& path,
        std::size_t bytes) const noexcept -> bool
    {
        // RFC 9000 section 8 applies independently to every unvalidated
        // server-side path.  Count the bytes when packet construction commits
        // to the UDP submission; a failed submission therefore consumes
        // credit conservatively, which is safe and avoids an async race.
        if (connection_role != quic_role::server || path.validated)
            return true;
        constexpr auto maximum = std::numeric_limits<std::uint64_t>::max();
        const auto allowed = path.bytes_received > maximum / 3U
            ? maximum
            : path.bytes_received * 3U;
        return path.bytes_sent <= allowed && bytes <= allowed - path.bytes_sent;
    }

    inline auto account_path_send(application_path_state& path, std::size_t bytes) noexcept -> void
    {
        const auto increment = static_cast<std::uint64_t>(bytes);
        constexpr auto maximum = std::numeric_limits<std::uint64_t>::max();
        path.bytes_sent = path.bytes_sent > maximum - increment
            ? maximum
            : path.bytes_sent + increment;
    }

    [[nodiscard]] inline auto earliest_application_pto() const
        -> std::optional<std::tuple<std::uint32_t, time_point, pn_space>>
    {
        std::optional<std::tuple<std::uint32_t, time_point, pn_space>> earliest;
        for (const auto& [path_id, path] : application_paths)
        {
            const auto deadline = path->recovery.next_pto_deadline();
            if (deadline && (!earliest || deadline->first < std::get<1>(*earliest)))
                earliest.emplace(path_id, deadline->first, deadline->second);
        }
        return earliest;
    }

    [[nodiscard]] inline auto earliest_abandonment_deadline() const
        -> std::optional<time_point>
    {
        std::optional<time_point> earliest;
        for (const auto& [_, path] : application_paths)
        {
            if (path->abandonment_deadline &&
                (!earliest || *path->abandonment_deadline < *earliest))
                earliest = path->abandonment_deadline;
        }
        return earliest;
    }

    inline auto retire_expired_abandoned_paths(time_point now) -> void
    {
        for (auto path = application_paths.begin(); path != application_paths.end();)
        {
            const auto path_id = path->first;
            auto& state = *path->second;
            if (path_id == 0U || !state.abandonment_deadline ||
                now < *state.abandonment_deadline)
            {
                ++path;
                continue;
            }

            // Once the three-PTO grace period elapses, RFC 9002 recovery
            // records cannot be useful anymore.  Preserve application data by
            // treating every outstanding packet as lost and returning its
            // retransmittable frames to a surviving path's send queue.
            auto outstanding = state.recovery.take_outstanding_frames(
                pn_space::application);
            for (auto frame = outstanding.rbegin(); frame != outstanding.rend(); ++frame)
                encoded_send_frames.push_front(std::move(*frame));
            state.recovery.discard_packet_number_space(pn_space::application);

            if (const auto local = local_path_connection_ids.find(path_id);
                local != local_path_connection_ids.end())
            {
                for (const auto& [_, cid] : local->second)
                {
                    cids.erase(cid.cid);
                    local_cid_path_ids.erase(cid.cid);
                    retired_local_connection_ids.push_back(cid);
                }
                local_path_connection_ids.erase(local);
                next_local_path_cid_sequences.erase(path_id);
                local_cid_route_generation.fetch_add(1U, std::memory_order_release);
            }
            peer_path_connection_ids.erase(path_id);
            path = application_paths.erase(path);
        }
    }

    quic_recovery_controller recovery;
    std::optional<time_point> pacing_credit_updated_at;
    double pacing_credit_bytes{};
    std::array<std::uint64_t, encryption_level_count> next_send_packet_number{};
    // Packet numbers are independent for Initial, Handshake and Application
    // data.  Keep the largest successfully authenticated peer packet for
    // each space so truncated packet numbers can be recovered per RFC 9000
    // Appendix A.
    std::array<std::optional<std::uint64_t>, encryption_level_count>
        largest_received_packet_number{};
    std::array<received_packet_ranges, encryption_level_count>
        received_ack_eliciting_packet_numbers{};
    std::array<std::map<std::uint64_t, std::vector<std::byte>>,
        encryption_level_count>
        crypto_fragments;
    std::array<std::uint64_t, encryption_level_count> next_crypto_offset{};
    std::array<std::uint64_t, encryption_level_count> next_send_crypto_offset{};
    std::array<std::deque<std::vector<std::byte>>, encryption_level_count>
        retransmit_crypto_frames{};
    encryption_level receiving_level{encryption_level::initial};
    bool post_handshake_data_pending{};
    std::optional<time_point> idle_deadline;
    // RFC 9000 §10.2: after receiving CONNECTION_CLOSE, endpoints enter
    // draining for at least three PTOs.  Keep an explicit deadline instead
    // of leaving a connection permanently in the intermediate state.
    std::optional<time_point> draining_deadline;
    std::optional<time_point> next_diagnostic_snapshot;

    inline quic_connection_impl(io_context& context, udp::udp_socket&& udp_socket,
        endpoint remote, quic_role role, quic_config options,
        ssl_context* supplied_tls_context = nullptr)
        : ctx(context), socket_context(context), owned_socket(std::move(udp_socket)), receive_storage(max_udp_receive_payload), socket(std::addressof(*owned_socket)), peer(std::move(remote)), connection_role(role), config(options), accepted_streams(std::max<std::uint64_t>(1U, std::min(options.max_streams_bidi, std::uint64_t{1024}) + std::min(options.max_streams_uni, std::uint64_t{1024}))), peer_max_data(options.max_data), local_advertised_max_data(options.max_data), peer_max_streams_bidi(options.max_streams_bidi), peer_max_streams_uni(options.max_streams_uni), local_max_streams_bidi(options.max_streams_bidi), local_max_streams_uni(options.max_streams_uni), next_bidi_stream(role == quic_role::client ? 0U : 1U), next_uni_stream(role == quic_role::client ? 2U : 3U), recovery(options)
    {
        streams.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(128U,
            options.max_streams_bidi + options.max_streams_uni)));
        if (config.multipath_initial_max_path_id && config.cid_length == 0U)
            throw std::system_error(std::make_error_code(std::errc::invalid_argument),
                "Multipath QUIC requires non-empty connection IDs");
        application_paths.emplace(0U,
            std::make_unique<application_path_state>(0U, peer, config));
        application_paths.at(0U)->validated = true;
        if (supplied_tls_context)
            tls_context = supplied_tls_context;
        else
        {
            auto tls_context_result = role == quic_role::client ? ssl_context::quic_client()
                                                                : ssl_context::quic_server();
            if (!tls_context_result)
                throw std::system_error(tls_context_result.error(), "create QUIC TLS context");
            owned_tls_context = std::move(*tls_context_result);
            tls_context = std::addressof(*owned_tls_context);
        }
        if (connection_role == quic_role::server && config.early_data_tickets)
        {
            if (config.early_data_context.empty())
                throw std::system_error(std::make_error_code(std::errc::invalid_argument),
                    "server 0-RTT requires an early-data context");
            auto configured = configure_server_early_data_tickets(
                *tls_context, *config.early_data_tickets);
            if (!configured)
                throw std::system_error(configured.error(),
                    "configure QUIC server ticket callbacks");
        }
        const auto transport_params = transport_params_from_config(options);
        auto tls_session = role == quic_role::client
            ? quic_tls_session::client(*tls_context, transport_params)
            : quic_tls_session::server(*tls_context, transport_params);
        if (!tls_session)
            throw std::system_error(tls_session.error(), "create QUIC TLS session");
        tls = std::move(*tls_session);
        if (connection_role == quic_role::server && !config.early_data_context.empty())
        {
            auto early_context = tls->set_early_data_context(config.early_data_context);
            if (!early_context)
                throw std::system_error(early_context.error(), "configure QUIC early-data context");
        }
        if (connection_role == quic_role::server && config.early_data_tickets)
        {
            auto enabled = tls->enable_server_early_data();
            if (!enabled)
                throw std::system_error(enabled.error(), "enable QUIC server 0-RTT");
        }
        // A client-chosen DCID is the salt input for RFC 9001 Initial keys.
        // Servers defer this until the peer's Initial header has been parsed.
        if (connection_role == quic_role::client)
        {
            std::array<std::byte, 8> local_cid_bytes{};
            std::array<std::byte, 8> destination_cid_bytes{};
            std::random_device random;
            for (auto& byte : local_cid_bytes)
                byte = static_cast<std::byte>(random() & 0xffU);
            for (auto& byte : destination_cid_bytes)
                byte = static_cast<std::byte>(random() & 0xffU);
            local_connection_id = connection_id{local_cid_bytes.data(),
                static_cast<std::uint8_t>(local_cid_bytes.size())};
            local_connection_ids.emplace(0U, local_cid_info{*local_connection_id, {}});
            local_cid_path_ids.emplace(*local_connection_id, 0U);
            initial_destination_id = connection_id{destination_cid_bytes.data(),
                static_cast<std::uint8_t>(destination_cid_bytes.size())};
            original_destination_id = *initial_destination_id;
            auto keys = derive_initial_keys(version, *initial_destination_id);
            if (!keys)
                throw std::system_error(keys.error(), "derive QUIC Initial keys");
            initial_keys = std::move(*keys);
        }
    }

    inline quic_connection_impl(io_context& context, io_context& datagram_context,
        udp::udp_socket& shared_socket, endpoint remote, quic_role role,
        quic_config options, ssl_context& supplied_tls_context)
        : ctx(context), socket_context(datagram_context), socket(std::addressof(shared_socket)), peer(std::move(remote)), connection_role(role), config(options), accepted_streams(std::max<std::uint64_t>(1U, std::min(options.max_streams_bidi, std::uint64_t{1024}) + std::min(options.max_streams_uni, std::uint64_t{1024}))), peer_max_data(options.max_data), local_advertised_max_data(options.max_data), peer_max_streams_bidi(options.max_streams_bidi), peer_max_streams_uni(options.max_streams_uni), local_max_streams_bidi(options.max_streams_bidi), local_max_streams_uni(options.max_streams_uni), next_bidi_stream(role == quic_role::client ? 0U : 1U), next_uni_stream(role == quic_role::client ? 2U : 3U), recovery(options)
    {
        streams.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(128U,
            options.max_streams_bidi + options.max_streams_uni)));
        if (config.multipath_initial_max_path_id && config.cid_length == 0U)
            throw std::system_error(std::make_error_code(std::errc::invalid_argument),
                "Multipath QUIC requires non-empty connection IDs");
        application_paths.emplace(0U,
            std::make_unique<application_path_state>(0U, peer, config));
        application_paths.at(0U)->validated = true;
        tls_context = std::addressof(supplied_tls_context);
        if (connection_role == quic_role::server && config.early_data_tickets)
        {
            if (config.early_data_context.empty())
                throw std::system_error(std::make_error_code(std::errc::invalid_argument),
                    "server 0-RTT requires an early-data context");
            auto configured = configure_server_early_data_tickets(
                *tls_context, *config.early_data_tickets);
            if (!configured)
                throw std::system_error(configured.error(),
                    "configure QUIC server ticket callbacks");
        }
        const auto transport_params = transport_params_from_config(options);
        auto tls_session = role == quic_role::client
            ? quic_tls_session::client(*tls_context, transport_params)
            : quic_tls_session::server(*tls_context, transport_params);
        if (!tls_session)
            throw std::system_error(tls_session.error(), "create QUIC TLS session");
        tls = std::move(*tls_session);
        if (connection_role == quic_role::server && !config.early_data_context.empty())
        {
            auto early_context = tls->set_early_data_context(config.early_data_context);
            if (!early_context)
                throw std::system_error(early_context.error(), "configure QUIC early-data context");
        }
        if (connection_role == quic_role::server && config.early_data_tickets)
        {
            auto enabled = tls->enable_server_early_data();
            if (!enabled)
                throw std::system_error(enabled.error(), "enable QUIC server 0-RTT");
        }
    }
};
