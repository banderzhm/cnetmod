// Internal shared types and factory for cnetmod.protocol.kafka.client_facade.
namespace detail {
struct consumer_group_api_versions_wire
{
    std::int16_t find_coordinator = 2;
    std::int16_t join_group = 5;
    std::int16_t sync_group = 3;
    std::int16_t heartbeat = 3;
    std::int16_t leave_group = 3;
    std::int16_t offset_fetch = 5;
    std::int16_t offset_commit = 7;
    std::int16_t fetch = 11;
    std::int16_t list_offsets = 5;
};

using facade_metadata_refresh_fn =
    std::function<task<result<void>>(std::vector<std::string>, bool, cancel_token*)>;

class managed_consumer_backend : public consumer_backend
{
public:
    ~managed_consumer_backend() override = default;
    virtual void set_broker_lookup(std::function<broker_connection*(std::int32_t)> lookup) = 0;
    virtual auto start_background_maintenance(io_context& context,
        std::shared_ptr<task_group> maintenance) -> bool = 0;
    virtual void request_stop() noexcept = 0;
    [[nodiscard]] virtual auto cleanup_complete() const noexcept -> bool = 0;
    [[nodiscard]] virtual auto maintenance_restart_allowed() const noexcept -> bool = 0;
};

auto make_managed_consumer_backend(
    io_context& context,
    std::shared_ptr<metadata_cache> metadata,
    std::function<std::unique_ptr<broker_connection>(const broker_endpoint&)> make_coordinator_connection,
    std::function<broker_connection*()> seed,
    facade_metadata_refresh_fn group_refresh,
    facade_metadata_refresh_fn consumer_refresh,
    client_options client_configuration,
    consumer_options options,
    consumer_group_api_versions_wire versions)
    -> std::shared_ptr<managed_consumer_backend>;
} // namespace detail

namespace {
    constexpr auto leave_group_completed(error_code code) noexcept -> bool
    {
        return code == error_code::none ||
            code == error_code::rebalance_in_progress ||
            code == error_code::illegal_generation ||
            code == error_code::unknown_member_id;
    }

    static_assert(leave_group_completed(error_code::rebalance_in_progress));
    static_assert(leave_group_completed(error_code::illegal_generation));
    static_assert(leave_group_completed(error_code::unknown_member_id));
    static_assert(!leave_group_completed(error_code::fenced_instance_id));

    constexpr auto group_error_resets_member(error_code code) noexcept -> bool
    {
        return code == error_code::illegal_generation ||
            code == error_code::unknown_member_id;
    }

    static_assert(group_error_resets_member(error_code::illegal_generation));
    static_assert(group_error_resets_member(error_code::unknown_member_id));
    static_assert(!group_error_resets_member(error_code::rebalance_in_progress));
    static_assert(!group_error_resets_member(error_code::fenced_instance_id));

    struct consumer_group_api_versions
    {
        std::int16_t find_coordinator = 2;
        std::int16_t join_group = 5;
        std::int16_t sync_group = 3;
        std::int16_t heartbeat = 3;
        std::int16_t leave_group = 3;
        std::int16_t offset_fetch = 5;
        std::int16_t offset_commit = 7;
        std::int16_t fetch = 11;
        std::int16_t list_offsets = 0;
    };

    auto request_with_cancel(broker_connection& c, protocol::api_key key,
        std::int16_t version, std::span<const std::byte> body,
        cancel_token* token) -> task<result<bytes>>
    {
        if (token)
            co_return co_await c.request(key, version, body, *token);
        co_return co_await c.request(key, version, body);
    }

    enum class kafka_retry_recovery
    {
        none,
        refresh_metadata,
        rediscover_coordinator
    };

    struct kafka_retry_decision
    {
        kafka_retry_recovery recovery = kafka_retry_recovery::none;
        std::chrono::milliseconds delay{};
    };

    class kafka_request_retry_state_machine
    {
    public:
        kafka_request_retry_state_machine(io_context& context, client_options options)
            : context_(context), options_(std::move(options)) {}

        auto decide(const error& failure, std::size_t failed_attempt,
            std::chrono::steady_clock::time_point deadline) const
            -> result<kafka_retry_decision>
        {
            if (!failure.retriable || failed_attempt >= options_.retries)
                return std::unexpected(failure);
            auto now = std::chrono::steady_clock::now();
            if (now >= deadline)
                return std::unexpected(make_error(error_code::request_timed_out,
                    "Kafka retry deadline expired"));
            auto shift = std::min<std::size_t>(failed_attempt, 20);
            auto multiplier = std::int64_t{1} << shift;
            auto capped_base = std::min(options_.retry_backoff.count(),
                options_.retry_backoff_max.count());
            auto capped_count =
                capped_base > 0 &&
                    multiplier > options_.retry_backoff_max.count() / capped_base
                ? options_.retry_backoff_max.count()
                : capped_base * multiplier;
            auto delay = std::min(std::chrono::milliseconds{capped_count},
                options_.retry_backoff_max);
            delay = std::min(
                delay,
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now));
            kafka_retry_recovery recovery = kafka_retry_recovery::none;
            switch (failure.code)
            {
            case error_code::unknown_topic_or_partition:
            case error_code::leader_not_available:
            case error_code::not_leader_or_follower:
            case error_code::transport:
                recovery = kafka_retry_recovery::refresh_metadata;
                break;
            case error_code::coordinator_load_in_progress:
            case error_code::coordinator_not_available:
            case error_code::not_coordinator:
                recovery = kafka_retry_recovery::rediscover_coordinator;
                break;
            default:
                break;
            }
            return kafka_retry_decision{recovery, delay};
        }

        auto wait(const kafka_retry_decision& decision, cancel_token* token)
            -> task<result<void>>
        {
            if (decision.delay <= std::chrono::milliseconds::zero())
                co_return result<void>{};
            std::expected<void, std::error_code> waited;
            if (token)
                waited = co_await async_timer_wait(context_, decision.delay, *token);
            else
                waited = co_await async_timer_wait(context_, decision.delay);
            if (!waited)
            {
                auto code =
                    waited.error() == std::make_error_code(std::errc::operation_canceled)
                    ? error_code::cancelled
                    : error_code::transport;
                co_return std::unexpected(make_error(code, waited.error().message()));
            }
            co_return result<void>{};
        }

    private:
        io_context& context_;
        client_options options_;
    };

    using metadata_refresh_operation = std::function<task<result<void>>(
        std::vector<std::string>, bool, cancel_token*)>;

} // namespace
