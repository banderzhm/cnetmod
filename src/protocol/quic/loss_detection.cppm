module;

#include <cnetmod/config.hpp>

export module cnetmod.protocol.quic:loss_detection;

import std;
import :foundation;
import :frame;

namespace cnetmod::quic {

// =============================================================================
// RTT Sample Structure (RFC 9002 §7)
// =============================================================================

export struct rtt_sample
{
    std::chrono::steady_clock::duration smoothed_rtt_{};
    std::chrono::steady_clock::duration rtt_var_{};
    std::chrono::steady_clock::duration min_rtt_{};
    std::chrono::steady_clock::duration latest_rtt_{};
};

// =============================================================================
// PTO Calculation Parameters
// =============================================================================

export struct pto_params
{
    std::uint32_t count = 3; // probe packet count
};

// =============================================================================
// Loss Detection State for a Packet Number Space
// =============================================================================

export class loss_detector
{
public:
    explicit loss_detector(const quic_config& config)
        : config_(config)
    {
        // Min RTT starts at infinity, will be reduced on first sample
        rtt_samples_.min_rtt_ = std::chrono::seconds{60};
    }

    /// Packet sent notification
    void on_packet_sent(
        std::uint64_t pn,
        std::uint64_t bytes_in_flight,
        time_point send_time,
        bool ack_eliciting,
        pn_space space)
    {
        auto& space_state = get_pn_space_state(space);

        // ACK ranges report packet numbers, not merely packets that elicited
        // an ACK. A later ACK-eliciting packet can cause the peer to include
        // intervening ACK-only packets in the same range (RFC 9000 section
        // 13.2). Track every sent packet number for protocol validation while
        // keeping only ACK-eliciting packets in the recovery map.
        space_state.largest_sent_packet_number_ = pn;
        space_state.has_sent_packet_ = true;

        // Only ack-eliciting packets participate in loss detection or
        // bytes-in-flight accounting (RFC 9002 §3).
        if (!ack_eliciting)
            return;

        space_state.in_flight_packets_.insert(
            inflight_packet{pn, bytes_in_flight, send_time, ack_eliciting});
        space_state.bytes_in_flight_ += bytes_in_flight;
        space_state.time_of_last_ack_eliciting_packet_ = send_time;
    }

    /// ACK received notification (reuses caller-supplied scratch buffer)
    auto on_ack_received_into(
        const ack_frame& frame,
        std::uint64_t largest_acked_pn,
        time_point recv_time,
        pn_space space,
        std::vector<std::uint64_t>& newly_acked) -> std::expected<void, std::error_code>
    {
        newly_acked.clear();
        auto& space_state = get_pn_space_state(space);
        if (!space_state.has_sent_packet_ ||
            largest_acked_pn > space_state.largest_sent_packet_number_)
            return std::unexpected(make_error_code(quic_errc::protocol_violation));
        if (frame.largest_acked != largest_acked_pn)
            return std::unexpected(make_error_code(quic_errc::frame_encoding_error));
        if (!valid_ack_ranges(frame, largest_acked_pn))
            return std::unexpected(make_error_code(quic_errc::frame_encoding_error));
        if (space_state.largest_acked_pn_ == std::numeric_limits<std::uint64_t>::max() ||
            largest_acked_pn > space_state.largest_acked_pn_)
            space_state.largest_acked_pn_ = largest_acked_pn;

        const auto* largest_acked = space_state.in_flight_packets_.find(largest_acked_pn);
        if (largest_acked != nullptr)
        {
            space_state.largest_acked_pn_sent_time_ = largest_acked->sent_time;
            auto rtt = recv_time - largest_acked->sent_time;
            update_rtt_estimate(rtt, static_cast<std::uint32_t>(frame.ack_delay));
        }

        auto range_high = largest_acked_pn;
        auto range_low = range_high - frame.first_ack_range;
        auto acknowledge_range = [&](std::uint64_t low, std::uint64_t high)
        {
            space_state.in_flight_packets_.erase_range(
                low, high, newly_acked, space_state.bytes_in_flight_);
        };
        acknowledge_range(range_low, range_high);
        for (const auto& range : frame.ack_ranges)
        {
            range_high = range_low - 2U - range.gap;
            range_low = range_high - range.ack_range_length;
            acknowledge_range(range_low, range_high);
        }
        if (!newly_acked.empty())
            space_state.pto_count_ = 0;
        return {};
    }

    /// ACK received notification
    auto on_ack_received(
        const ack_frame& frame,
        std::uint64_t largest_acked_pn,
        time_point recv_time,
        pn_space space) -> std::expected<std::vector<std::uint64_t>, std::error_code>
    {
        std::vector<std::uint64_t> newly_acked;
        auto res = on_ack_received_into(frame, largest_acked_pn, recv_time, space, newly_acked);
        if (!res)
            return std::unexpected(res.error());
        return newly_acked;
    }

    /// Detect lost packets into caller-supplied scratch buffer
    auto detect_lost_packets_into(time_point now, pn_space space,
        std::vector<std::uint64_t>& lost) -> void
    {
        lost.clear();
        auto& space_state = get_pn_space_state(space);
        if (space_state.largest_acked_pn_ == std::numeric_limits<std::uint64_t>::max())
            return;
        auto max_rtt = rtt_samples_.smoothed_rtt_;
        if (max_rtt == duration_type{})
            max_rtt = std::chrono::milliseconds(333);
        if (rtt_samples_.latest_rtt_ > max_rtt)
            max_rtt = rtt_samples_.latest_rtt_;

        const auto loss_threshold = std::max(max_rtt + max_rtt / 8,
            duration_type{std::chrono::milliseconds(1)});

        space_state.in_flight_packets_.detect_lost(
            space_state.largest_acked_pn_, now, loss_threshold,
            lost, space_state.bytes_in_flight_);
    }

    /// Detect lost packets based on threshold and timers
    auto detect_lost_packets(time_point now, pn_space space) -> std::vector<std::uint64_t>
    {
        std::vector<std::uint64_t> lost;
        detect_lost_packets_into(now, space, lost);
        return lost;
    }

    /// Get next PTO timeout time (for scheduling probes)
    auto get_loss_time_and_space(pn_space space) -> std::optional<std::pair<time_point, pn_space>>
    {
        auto& space_state = get_pn_space_state(space);

        if (space_state.in_flight_packets_.empty())
        {
            return std::nullopt;
        }

        auto loss_time = get_loss_time_for_space(space, space_state);

        if (loss_time.has_value())
        {
            return std::make_pair(*loss_time, space);
        }

        return std::nullopt;
    }

    /// Earliest PTO deadline across active packet number spaces.  PTO does
    /// not declare packets lost; it asks the transport to send probes.
    auto next_pto_deadline() const -> std::optional<std::pair<time_point, pn_space>>
    {
        std::optional<std::pair<time_point, pn_space>> earliest;
        const auto consider = [&](const pn_space_state& state, pn_space space)
        {
            if (state.in_flight_packets_.empty() ||
                state.time_of_last_ack_eliciting_packet_ == time_point::min())
                return;
            auto timeout = pto_duration_for(space);
            for (std::uint32_t count = 0; count < state.pto_count_; ++count)
                timeout *= 2;
            const auto deadline = state.time_of_last_ack_eliciting_packet_ + timeout;
            if (!earliest || deadline < earliest->first)
                earliest = std::pair{deadline, space};
        };
        consider(initial_space_, pn_space::initial);
        consider(handshake_space_, pn_space::handshake);
        consider(app_space_, pn_space::application);
        return earliest;
    }

    void on_pto_expired(pn_space space) noexcept
    {
        auto& state = get_pn_space_state(space);
        ++state.pto_count_;
    }

    /// Retire an acknowledged-or-lost packet from recovery without waiting
    /// for an ACK range. PLPMTUD uses this for a padded probe that reached
    /// its PTO: the probe is intentionally not retransmitted as payload.
    void discard_inflight_packet(std::uint64_t pn, pn_space space) noexcept
    {
        (void)remove_if_inflight(pn, space);
    }

    /// Forget a packet number space once QUIC has discarded its keys.  The
    /// peer can no longer acknowledge packets in that space, so retaining
    /// them would leave an already-expired PTO armed forever.
    [[nodiscard]] auto discard_packet_number_space(pn_space space) noexcept
        -> std::uint64_t;

    /// Calculate PTO duration
    auto pto_duration() const noexcept -> std::chrono::steady_clock::duration
    {
        // PTO = smoothed_rtt + max(4 * rtt_var, granularity) + max_ack_delay
        const auto smoothed_rtt = rtt_samples_.smoothed_rtt_ == duration_type{}
            ? duration_type{std::chrono::milliseconds(333)}
            : rtt_samples_.smoothed_rtt_;
        const auto rtt_var = rtt_samples_.rtt_var_ == duration_type{}
            ? smoothed_rtt / 2
            : rtt_samples_.rtt_var_;
        auto pto_beyond = std::max<duration_type>(4 * rtt_var, std::chrono::milliseconds(1));

        // Use max ack delay from peer (we don't have this info, use conservative default)
        const auto max_ack_delay = std::chrono::milliseconds(25); // Default from spec

        return smoothed_rtt + pto_beyond + max_ack_delay;
    }

    /// Get current RTT estimates
    auto rtt_estimate() const noexcept -> const struct rtt_sample&
    {
        return rtt_samples_;
    }

    [[nodiscard]] auto in_flight_packet_count(pn_space space) const noexcept
        -> std::size_t
    {
        return get_pn_space_state(space).in_flight_packets_.size();
    }

    [[nodiscard]] auto bytes_in_flight(pn_space space) const noexcept
        -> std::uint64_t
    {
        return get_pn_space_state(space).bytes_in_flight_;
    }

    /// Initialize RTT from first handshake ACK
    void initialize_rtt(std::chrono::steady_clock::duration rtt)
    {
        update_rtt_estimate_internal(rtt);
    }

private:
    [[nodiscard]] static auto valid_ack_ranges(const ack_frame& frame,
        std::uint64_t largest_acked_pn) noexcept -> bool;

    using clock_type = std::chrono::steady_clock;
    using duration_type = std::chrono::steady_clock::duration;

    quic_config config_;
    rtt_sample rtt_samples_;

    // Per packet number space (Initial, Handshake, Application)
    struct inflight_packet
    {
        std::uint64_t pn;
        std::uint64_t bytes;
        time_point sent_time;
        bool ack_eliciting;
    };

    class inflight_packet_store
    {
    public:
        inflight_packet_store() = default;
        inflight_packet_store(const inflight_packet_store&) = default;
        auto operator=(const inflight_packet_store&) -> inflight_packet_store& = default;
        inflight_packet_store(inflight_packet_store&& other) noexcept;
        auto operator=(inflight_packet_store&& other) noexcept
            -> inflight_packet_store&;

        auto insert(inflight_packet packet) -> void;
        [[nodiscard]] auto find(std::uint64_t packet_number) noexcept
            -> inflight_packet*;
        [[nodiscard]] auto find(std::uint64_t packet_number) const noexcept
            -> const inflight_packet*;
        auto erase(std::uint64_t packet_number) noexcept -> void;
        auto release() noexcept -> void;

        auto erase_range(std::uint64_t low, std::uint64_t high,
            std::vector<std::uint64_t>& acknowledged,
            std::uint64_t& bytes_in_flight) -> void
        {
            const auto cap = slots_.size();
            if (cap != 0U && high >= low && (high - low) < cap &&
                overflow_.empty())
            {
                const auto mask = cap - 1U;
                for (auto pn = low;; ++pn)
                {
                    auto& slot = slots_[static_cast<std::size_t>(pn) & mask];
                    if (slot.packet && slot.packet_number == pn)
                    {
                        bytes_in_flight -= slot.packet->bytes;
                        acknowledged.push_back(pn);
                        slot.packet.reset();
                        --primary_size_;
                    }
                    if (pn == high)
                        break;
                }
                if (primary_size_ == 0U)
                {
                    min_pn_ = std::numeric_limits<std::uint64_t>::max();
                    max_pn_ = 0U;
                }
                else if (low <= min_pn_ && high >= min_pn_)
                {
                    min_pn_ = high + 1U;
                }
                return;
            }
            for (auto& slot : slots_)
            {
                if (slot.packet && slot.packet->pn >= low && slot.packet->pn <= high)
                {
                    bytes_in_flight -= slot.packet->bytes;
                    acknowledged.push_back(slot.packet->pn);
                    slot.packet.reset();
                    --primary_size_;
                }
            }
            if (!overflow_.empty())
            {
                auto it = overflow_.lower_bound(low);
                while (it != overflow_.end() && it->first <= high)
                {
                    bytes_in_flight -= it->second.bytes;
                    acknowledged.push_back(it->first);
                    it = overflow_.erase(it);
                }
            }
            if (empty())
            {
                min_pn_ = std::numeric_limits<std::uint64_t>::max();
                max_pn_ = 0U;
            }
            else if (low <= min_pn_ && high >= min_pn_)
            {
                min_pn_ = high + 1U;
            }
        }

        auto detect_lost(std::uint64_t largest_acked_pn, time_point now,
            duration_type loss_threshold, std::vector<std::uint64_t>& lost,
            std::uint64_t& bytes_in_flight) -> void
        {
            if (empty())
                return;
            const auto cap = slots_.size();
            if (cap != 0U && overflow_.empty() &&
                min_pn_ != std::numeric_limits<std::uint64_t>::max() &&
                max_pn_ >= min_pn_ && (max_pn_ - min_pn_) < cap)
            {
                const auto mask = cap - 1U;
                const auto upper = std::min(largest_acked_pn, max_pn_);
                auto pn = min_pn_;
                while (pn <= upper)
                {
                    auto& slot = slots_[static_cast<std::size_t>(pn) & mask];
                    if (slot.packet && slot.packet_number == pn)
                    {
                        const bool packet_threshold = pn + 3U <= largest_acked_pn;
                        const bool time_threshold = slot.packet->sent_time + loss_threshold <= now;
                        if (packet_threshold || time_threshold)
                        {
                            bytes_in_flight -= slot.packet->bytes;
                            lost.push_back(pn);
                            slot.packet.reset();
                            --primary_size_;
                        }
                        else
                        {
                            // Both packet numbers and send times are monotonic:
                            // no higher packet can satisfy either threshold.
                            min_pn_ = pn;
                            return;
                        }
                    }
                    ++pn;
                }
                if (primary_size_ == 0U)
                {
                    min_pn_ = std::numeric_limits<std::uint64_t>::max();
                    max_pn_ = 0U;
                }
                else
                {
                    min_pn_ = pn;
                }
                return;
            }
            // Fallback when overflow_ is non-empty or span exceeds ring cap.
            for_each([&](const inflight_packet& packet)
                {
                    if (packet.pn > largest_acked_pn)
                        return;
                    const bool packet_threshold = packet.pn + 3U <= largest_acked_pn;
                    const bool time_threshold = packet.sent_time + loss_threshold <= now;
                    if (packet_threshold || time_threshold)
                        lost.push_back(packet.pn);
                });
            for (const auto packet_number : lost)
            {
                const auto* packet = find(packet_number);
                if (packet == nullptr)
                    continue;
                bytes_in_flight -= packet->bytes;
                erase(packet_number);
            }
        }

        template <class Function>
        auto for_each(Function&& function) const -> void
        {
            for (const auto& slot : slots_)
            {
                if (slot.packet)
                    function(*slot.packet);
            }
            for (const auto& [packet_number, packet] : overflow_)
            {
                (void)packet_number;
                function(packet);
            }
        }

        [[nodiscard]] auto empty() const noexcept -> bool
        {
            return primary_size_ == 0U && overflow_.empty();
        }
        [[nodiscard]] auto size() const noexcept -> std::size_t
        { return primary_size_ + overflow_.size(); }

    private:
        struct packet_slot
        {
            std::uint64_t packet_number{};
            std::optional<inflight_packet> packet;
        };

        static constexpr std::size_t initial_capacity{64U};
        [[nodiscard]] auto slot_index(std::uint64_t packet_number) const noexcept
            -> std::size_t;
        [[nodiscard]] auto ensure_available(std::uint64_t packet_number) -> bool;
        auto grow() -> void;

        std::vector<packet_slot> slots_;
        std::map<std::uint64_t, inflight_packet> overflow_;
        std::size_t primary_size_{};
        std::uint64_t min_pn_{std::numeric_limits<std::uint64_t>::max()};
        std::uint64_t max_pn_{};
    };

    struct pn_space_state
    {
        inflight_packet_store in_flight_packets_{};
        std::uint64_t largest_sent_packet_number_ = 0;
        bool has_sent_packet_ = false;
        std::uint64_t largest_acked_pn_ = std::numeric_limits<std::uint64_t>::max();
        time_point largest_acked_pn_sent_time_ = time_point::min();
        time_point time_of_last_ack_eliciting_packet_ = time_point::min();
        std::uint32_t pto_count_ = 0;
        std::uint64_t bytes_in_flight_ = 0;
    };

    pn_space_state initial_space_{};
    pn_space_state handshake_space_{};
    pn_space_state app_space_{};

    auto get_pn_space_state(pn_space space) -> pn_space_state&
    {
        switch (space)
        {
        case pn_space::initial:
            return initial_space_;
        case pn_space::handshake:
            return handshake_space_;
        case pn_space::application:
            return app_space_;
        }
        return app_space_;
    }

    auto get_pn_space_state(pn_space space) const -> const pn_space_state&
    {
        switch (space)
        {
        case pn_space::initial:
            return initial_space_;
        case pn_space::handshake:
            return handshake_space_;
        case pn_space::application:
            return app_space_;
        }
        return app_space_;
    }

    auto remove_if_inflight(std::uint64_t pn, pn_space space) -> bool
    {
        auto& state = get_pn_space_state(space);
        const auto* packet = state.in_flight_packets_.find(pn);
        if (packet != nullptr)
        {
            state.bytes_in_flight_ -= packet->bytes;
            state.in_flight_packets_.erase(pn);
            return true;
        }

        return false;
    }

    auto get_loss_time_for_space(pn_space, const pn_space_state& state)
        -> std::optional<time_point>
    {
        if (state.in_flight_packets_.empty())
        {
            return std::nullopt;
        }

        auto max_rtt = rtt_samples_.smoothed_rtt_;
        if (max_rtt == duration_type{})
            max_rtt = std::chrono::milliseconds(333);
        if (rtt_samples_.latest_rtt_ > max_rtt)
        {
            max_rtt = rtt_samples_.latest_rtt_;
        }

        const auto loss_delay = std::max(max_rtt + max_rtt / 8,
            duration_type{std::chrono::milliseconds(1)});
        auto loss_time = state.largest_acked_pn_sent_time_ + loss_delay;

        return loss_time;
    }

    auto pto_expires(time_point now, pn_space space) -> bool
    {
        auto& state = get_pn_space_state(space);

        if (state.in_flight_packets_.empty())
        {
            return false;
        }

        auto loss_time = get_loss_time_for_space(space, state);
        if (!loss_time.has_value())
        {
            return false;
        }

        return now >= *loss_time;
    }

    auto pto_duration_for(pn_space space) const noexcept -> duration_type
    {
        const auto smoothed_rtt = rtt_samples_.smoothed_rtt_ == duration_type{}
            ? duration_type{std::chrono::milliseconds(333)}
            : rtt_samples_.smoothed_rtt_;
        const auto rtt_var = rtt_samples_.rtt_var_ == duration_type{}
            ? smoothed_rtt / 2
            : rtt_samples_.rtt_var_;
        auto duration = smoothed_rtt +
            std::max<duration_type>(4 * rtt_var, std::chrono::milliseconds(1));
        if (space == pn_space::application)
            duration += std::chrono::milliseconds(25);
        return duration;
    }

    auto update_rtt_estimate(duration_type rtt, std::uint32_t ack_delay) -> void
    {
        // Update min_rtt
        if (rtt < rtt_samples_.min_rtt_)
        {
            rtt_samples_.min_rtt_ = rtt;
        }

        // Before peer transport parameters are plumbed into this component,
        // decode ACK delay using QUIC's default exponent (3) and cap it as
        // RFC 9002 §5.3 requires: it may never reduce RTT below min_rtt.
        const auto bounded_ack_delay = std::min<std::uint64_t>(ack_delay,
            static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)() >> 3));
        const auto encoded_delay = std::chrono::microseconds{
            static_cast<std::int64_t>(bounded_ack_delay << 3)};
        const auto delay = duration_type{encoded_delay};
        auto adjusted_rtt = rtt;
        if (rtt >= rtt_samples_.min_rtt_ + delay)
            adjusted_rtt -= delay;
        adjust_rtt_estimate(adjusted_rtt);

        rtt_samples_.latest_rtt_ = rtt;
    }

    void adjust_rtt_estimate(duration_type filtered_rtt)
    {
        if (rtt_samples_.smoothed_rtt_ == duration_type{})
        {
            rtt_samples_.smoothed_rtt_ = filtered_rtt;
            rtt_samples_.rtt_var_ = filtered_rtt / 2;
        }
        else
        {
            // SmoothedRTT = (1 - G) * SmootheRTT + G * filtered_RTT
            auto weighted_variance = rtt_samples_.rtt_var_;
            if (filtered_rtt > rtt_samples_.smoothed_rtt_)
            {
                weighted_variance = ((7 * weighted_variance) +
                                        (filtered_rtt - rtt_samples_.smoothed_rtt_)) /
                    8;
            }
            else
            {
                weighted_variance = ((7 * weighted_variance) +
                                        (rtt_samples_.smoothed_rtt_ - filtered_rtt)) /
                    8;
            }

            rtt_samples_.rtt_var_ = weighted_variance;

            const auto diff = filtered_rtt - rtt_samples_.smoothed_rtt_;
            rtt_samples_.smoothed_rtt_ += diff / 8;
        }
    }

    void update_rtt_estimate_internal(duration_type rtt)
    {
        if (rtt < rtt_samples_.min_rtt_)
        {
            rtt_samples_.min_rtt_ = rtt;
        }

        if (rtt_samples_.smoothed_rtt_ == duration_type{})
        {
            rtt_samples_.smoothed_rtt_ = rtt;
            rtt_samples_.rtt_var_ = rtt / 2;
        }
        else
        {
            auto weighted_variance = rtt_samples_.rtt_var_;
            if (rtt > rtt_samples_.smoothed_rtt_)
            {
                weighted_variance = ((7 * weighted_variance) + (rtt - rtt_samples_.smoothed_rtt_)) / 8;
            }
            else
            {
                weighted_variance = ((7 * weighted_variance) + (rtt_samples_.smoothed_rtt_ - rtt)) / 8;
            }

            rtt_samples_.rtt_var_ = weighted_variance;

            const auto diff = rtt - rtt_samples_.smoothed_rtt_;
            rtt_samples_.smoothed_rtt_ += diff / 8;
        }
    }
};

} // namespace cnetmod::quic
