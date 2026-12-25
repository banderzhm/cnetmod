module cnetmod.protocol.kafka.client_facade;
import std;
import cnetmod.protocol.kafka.protocol_value_codec;
import cnetmod.protocol.kafka.record_batch;
import cnetmod.protocol.kafka.group_coordinator;
import cnetmod.protocol.kafka.offset_manager;
import cnetmod.coro.task_group;
import cnetmod.coro.timer;
import cnetmod.coro.mutex;
import cnetmod.executor.async_op;
import cnetmod.utils.concurrent_containers.copy_on_write_value;

namespace cnetmod::kafka {
#include "kafka_client_facade_shared.inc"

namespace {
    auto decode_consumer_assignment(std::span<const std::byte> payload)
        -> result<std::vector<topic_partition>>
    {
        protocol::decoder decoder(payload);
        auto version = decoder.int16();
        auto topic_count = decoder.int32();
        if (!version || !topic_count || *topic_count < 0)
            return std::unexpected(make_error(error_code::malformed_response,
                "invalid consumer assignment"));
        std::vector<topic_partition> assigned;
        for (std::int32_t i = 0; i < *topic_count; ++i)
        {
            auto topic = decoder.string();
            auto partition_count = decoder.int32();
            if (!topic || !partition_count || *partition_count < 0)
                return std::unexpected(make_error(error_code::malformed_response,
                    "truncated consumer assignment"));
            for (std::int32_t p = 0; p < *partition_count; ++p)
            {
                auto partition = decoder.int32();
                if (!partition)
                    return std::unexpected(partition.error());
                assigned.push_back({*topic, *partition});
            }
        }
        auto user_data = decoder.byte_array();
        if (!user_data)
            return std::unexpected(user_data.error());
        return assigned;
    }

    class kafka_group_request_backend final : public group_backend
    {
    public:
        kafka_group_request_backend(
            io_context& context, std::shared_ptr<metadata_cache> metadata,
            std::function<std::unique_ptr<broker_connection>(
                const broker_endpoint&)>
                make_coordinator_connection,
            std::function<broker_connection*()> seed,
            metadata_refresh_operation refresh_metadata,
            client_options client_configuration, consumer_options options,
            consumer_group_api_versions versions)
            : metadata_(std::move(metadata)),
              make_coordinator_connection_(
                  std::move(make_coordinator_connection)),
              seed_(std::move(seed)),
              refresh_metadata_(std::move(refresh_metadata)),
              client_configuration_(std::move(client_configuration)),
              options_(std::move(options)),
              versions_(versions),
              retry_(context, client_configuration_) {}

        auto join(std::string_view group, const group_state& previous,
            std::span<const std::string> topics, assignment_strategy& strategy,
            cancel_token* token) -> task<result<group_state>> override
        {
            auto deadline = std::chrono::steady_clock::now() +
                client_configuration_.request_timeout *
                    static_cast<std::int64_t>(client_configuration_.retries + 1);
            auto current = previous;
            for (std::size_t attempt = 0;; ++attempt)
            {
                auto joined = co_await join_handshake(
                    group, current, topics, strategy, token);
                if (joined)
                    co_return std::move(*joined);
                auto failure = joined.error();
                if (failure.code != error_code::rebalance_in_progress &&
                    failure.code != error_code::illegal_generation &&
                    failure.code != error_code::unknown_member_id)
                    co_return std::unexpected(std::move(failure));
                if (group_error_resets_member(failure.code))
                {
                    current.member_id.clear();
                    current.generation = -1;
                    current.protocol_name.clear();
                    current.leader = false;
                    current.assigned_partitions.clear();
                    failure.retriable = true;
                }
                auto decision = retry_.decide(failure, attempt, deadline);
                if (!decision)
                    co_return std::unexpected(decision.error());
                auto waited = co_await retry_.wait(*decision, token);
                if (!waited)
                    co_return std::unexpected(waited.error());
            }
        }

        auto join_handshake(std::string_view group, group_state& previous,
            std::span<const std::string> topics, assignment_strategy& strategy,
            cancel_token* token) -> task<result<group_state>>
        {
            if (versions_.join_group < 0 || versions_.sync_group < 0)
                co_return std::unexpected(make_error(
                    error_code::unsupported_version,
                    "broker has no compatible non-flexible consumer group version"));
            if (previous.group_instance_id && versions_.join_group < 5)
                co_return std::unexpected(
                    make_error(error_code::unsupported_version,
                        "static group membership requires JoinGroup v5"));
            auto metadata_ready = co_await ensure_subscription_metadata(topics, token);
            if (!metadata_ready)
                co_return std::unexpected(metadata_ready.error());
            auto located = co_await locate(group, token);
            if (!located)
                co_return std::unexpected(located.error());
            protocol::join_group_request request{
                .group_id = std::string(group),
                .session_timeout = options_.session_timeout,
                .rebalance_timeout = options_.max_poll_interval,
                .member_id = previous.member_id,
                .group_instance_id = previous.group_instance_id,
                .protocols = {
                    {std::string(strategy.name()),
                        strategy.metadata(topics, previous.assigned_partitions)}}};
            protocol::join_group_response joined;
            for (int attempt = 0; attempt < 3; ++attempt)
            {
                auto body = protocol::encode_join_group(request, versions_.join_group);
                auto decoded =
                    co_await request_coordinator_response<protocol::join_group_response>(
                        group, protocol::api_key::join_group, versions_.join_group, body,
                        [this](std::span<const std::byte> raw)
                        {
                            return protocol::decode_join_group(raw, versions_.join_group);
                        },
                        token);
                if (!decoded)
                    co_return std::unexpected(decoded.error());
                joined = std::move(*decoded);
                if (joined.error == error_code::member_id_required && attempt < 2 &&
                    !joined.member_id.empty())
                {
                    request.member_id = joined.member_id;
                    continue;
                }
                if (joined.error == error_code::unknown_member_id && attempt < 2)
                {
                    request.member_id.clear();
                    continue;
                }
                break;
            }
            if (joined.error != error_code::none)
                co_return std::unexpected(make_error(joined.error));
            previous.member_id = joined.member_id;
            previous.generation = joined.generation;
            previous.protocol_name = joined.protocol_name;
            previous.leader = joined.leader_id == joined.member_id;
            std::vector<protocol::sync_group_assignment> sync_assignments;
            if (joined.leader_id == joined.member_id)
            {
                std::vector<group_member> members;
                members.reserve(joined.members.size());
                for (auto& member : joined.members)
                    members.push_back({member.member_id, member.metadata});
                std::map<std::string, std::vector<std::int32_t>, std::less<>> partitions;
                for (auto& topic : topics)
                {
                    auto available = metadata_->partitions(topic);
                    if (available.empty())
                        co_return std::unexpected(
                            make_error(error_code::unknown_topic_or_partition,
                                "subscription topic has no metadata"));
                    partitions.emplace(topic, std::move(available));
                }
                auto assigned = strategy.assign(members, partitions);
                if (!assigned)
                    co_return std::unexpected(assigned.error());
                for (auto& assignment : *assigned)
                    sync_assignments.push_back(
                        {assignment.member_id, std::move(assignment.assignment)});
            }
            protocol::group_identity identity{std::string(group), joined.generation,
                joined.member_id,
                previous.group_instance_id};
            auto sync_body = protocol::encode_sync_group(
                {identity, std::move(sync_assignments)}, versions_.sync_group);
            auto synced =
                co_await request_coordinator_response<protocol::sync_group_response>(
                    group, protocol::api_key::sync_group, versions_.sync_group,
                    sync_body,
                    [this](std::span<const std::byte> raw)
                    {
                        return protocol::decode_sync_group(raw, versions_.sync_group);
                    },
                    token);
            if (!synced)
                co_return std::unexpected(synced.error());
            if (synced->error != error_code::none)
                co_return std::unexpected(make_error(synced->error));
            auto assignment = decode_consumer_assignment(synced->assignment);
            if (!assignment)
                co_return std::unexpected(assignment.error());
            co_return group_state{joined.member_id,
                previous.group_instance_id,
                joined.generation,
                joined.protocol_name,
                joined.leader_id == joined.member_id,
                std::move(*assignment)};
        }

        auto heartbeat(std::string_view group, const group_state& state,
            cancel_token* token) -> task<result<void>> override
        {
            if (versions_.heartbeat < 0)
                co_return std::unexpected(
                    make_error(error_code::unsupported_version,
                        "broker has no compatible Heartbeat version"));
            auto body =
                protocol::encode_heartbeat({std::string(group), state.generation,
                                               state.member_id, state.group_instance_id},
                    versions_.heartbeat);
            auto response = co_await request_coordinator_response<
                protocol::group_operation_response>(
                group, protocol::api_key::heartbeat, versions_.heartbeat, body,
                [this](std::span<const std::byte> raw)
                {
                    return protocol::decode_heartbeat(raw, versions_.heartbeat);
                },
                token);
            if (!response)
                co_return std::unexpected(response.error());
            if (response->error != error_code::none)
                co_return std::unexpected(make_error(response->error));
            co_return result<void>{};
        }

        auto leave(std::string_view group, const group_state& state,
            cancel_token* token) -> task<result<void>> override
        {
            if (state.member_id.empty())
                co_return result<void>{};
            if (versions_.leave_group < 0)
                co_return std::unexpected(
                    make_error(error_code::unsupported_version,
                        "broker has no compatible LeaveGroup version"));
            auto body =
                protocol::encode_leave_group({std::string(group), state.generation,
                                                 state.member_id, state.group_instance_id},
                    versions_.leave_group);
            auto response = co_await request_coordinator_response<
                protocol::group_operation_response>(
                group, protocol::api_key::leave_group, versions_.leave_group, body,
                [this](std::span<const std::byte> raw)
                {
                    return protocol::decode_leave_group(raw, versions_.leave_group);
                },
                token);
            if (!response)
                co_return std::unexpected(response.error());
            if (!leave_group_completed(response->error))
                co_return std::unexpected(make_error(response->error));
            co_return result<void>{};
        }

        auto fetch_committed_offsets(std::string_view group,
            std::span<const topic_partition> partitions,
            cancel_token* token)
            -> task<result<std::map<topic_partition, std::int64_t>>>
        {
            if (versions_.offset_fetch < 0)
                co_return std::unexpected(
                    make_error(error_code::unsupported_version,
                        "broker has no compatible OffsetFetch version"));
            auto body = protocol::encode_offset_fetch(group, partitions);
            auto response =
                co_await request_coordinator_response<protocol::offset_fetch_response>(
                    group, protocol::api_key::offset_fetch, versions_.offset_fetch,
                    body,
                    [this](std::span<const std::byte> raw)
                    {
                        return protocol::decode_offset_fetch(raw, versions_.offset_fetch);
                    },
                    token);
            if (!response)
                co_return std::unexpected(response.error());
            if (response->error != error_code::none)
                co_return std::unexpected(make_error(response->error));
            std::map<topic_partition, std::int64_t> offsets;
            for (auto& offset : response->offsets)
            {
                if (offset.error != error_code::none)
                    co_return std::unexpected(make_error(offset.error));
                if (offset.offset >= 0)
                    offsets[offset.source] = offset.offset;
            }
            co_return offsets;
        }

        auto commit_offsets(std::string_view group,
            const protocol::group_identity& identity,
            const std::map<topic_partition, std::int64_t>& offsets,
            cancel_token* token) -> task<result<void>>
        {
            auto version = versions_.offset_commit;
            if (version < 0)
                co_return std::unexpected(
                    make_error(error_code::unsupported_version,
                        "broker has no compatible OffsetCommit version"));
            auto body = protocol::encode_offset_commit(identity, offsets, version);
            auto deadline =
                std::chrono::steady_clock::now() +
                client_configuration_.request_timeout *
                    static_cast<std::int64_t>(client_configuration_.retries + 1);
            error failure = make_error(error_code::coordinator_not_available);
            for (std::size_t attempt = 0;; ++attempt)
            {
                auto located = co_await locate(group, token);
                if (!located)
                    failure = located.error();
                else if (auto* connection = coordinator(); !connection)
                    failure = make_error(error_code::coordinator_not_available);
                else
                {
                    auto raw = co_await request_with_cancel(
                        *connection, protocol::api_key::offset_commit, version, body,
                        token);
                    if (!raw)
                        failure = raw.error();
                    else
                    {
                        protocol::decoder decoder(*raw);
                        if (version >= 3)
                        {
                            auto throttle = decoder.int32();
                            if (!throttle)
                                co_return std::unexpected(throttle.error());
                        }
                        auto topic_count = decoder.int32();
                        if (!topic_count || *topic_count < 0)
                            co_return std::unexpected(
                                make_error(error_code::malformed_response,
                                    "invalid OffsetCommit response"));
                        failure = make_error(error_code::none);
                        for (std::int32_t i = 0; i < *topic_count; ++i)
                        {
                            auto topic = decoder.string();
                            auto partition_count = decoder.int32();
                            if (!topic || !partition_count || *partition_count < 0)
                                co_return std::unexpected(
                                    make_error(error_code::malformed_response,
                                        "truncated OffsetCommit response"));
                            for (std::int32_t p = 0; p < *partition_count; ++p)
                            {
                                auto partition = decoder.int32();
                                auto ec = decoder.int16();
                                if (!partition || !ec)
                                    co_return std::unexpected(
                                        make_error(error_code::malformed_response,
                                            "truncated OffsetCommit partition"));
                                if (*ec != 0 && failure.code == error_code::none)
                                    failure = make_error(static_cast<error_code>(*ec));
                            }
                        }
                        if (failure.code == error_code::none)
                            co_return result<void>{};
                    }
                }
                auto decision = retry_.decide(failure, attempt, deadline);
                if (!decision)
                    co_return std::unexpected(decision.error());
                if (decision->recovery == kafka_retry_recovery::rediscover_coordinator)
                    reset_coordinator();
                if (decision->recovery == kafka_retry_recovery::refresh_metadata)
                {
                    auto refreshed = co_await refresh_metadata_({}, true, token);
                    if (!refreshed && !refreshed.error().retriable)
                        co_return std::unexpected(refreshed.error());
                    reset_coordinator();
                }
                auto waited = co_await retry_.wait(*decision, token);
                if (!waited)
                    co_return std::unexpected(waited.error());
            }
        }

        auto ensure_coordinator(std::string_view group, cancel_token* token)
            -> task<result<void>>
        {
            co_return co_await locate(group, token);
        }

        void invalidate_coordinator() noexcept
        {
            reset_coordinator();
        }

        [[nodiscard]] auto fetch_version() const noexcept -> std::int16_t
        {
            return versions_.fetch;
        }

        [[nodiscard]] auto offset_commit_version() const noexcept -> std::int16_t
        {
            return versions_.offset_commit;
        }

        [[nodiscard]] auto list_offsets_version() const noexcept -> std::int16_t
        {
            return versions_.list_offsets;
        }

        [[nodiscard]] auto coordinator() -> broker_connection*
        {
            return coordinator_id_ ? coordinator_connection_.get() : nullptr;
        }

    private:
        template <typename Response, typename Decoder>
        auto request_coordinator_response(std::string_view group,
            protocol::api_key key, std::int16_t version,
            std::span<const std::byte> body,
            Decoder decoder, cancel_token* token)
            -> task<result<Response>>
        {
            auto deadline =
                std::chrono::steady_clock::now() +
                client_configuration_.request_timeout *
                    static_cast<std::int64_t>(client_configuration_.retries + 1);
            error failure = make_error(error_code::coordinator_not_available);
            for (std::size_t attempt = 0;; ++attempt)
            {
                auto located = co_await locate(group, token);
                if (!located)
                    failure = located.error();
                else if (auto* connection = coordinator(); !connection)
                    failure = make_error(error_code::coordinator_not_available);
                else
                {
                    auto raw = co_await request_with_cancel(*connection, key, version, body,
                        token);
                    if (!raw)
                        failure = raw.error();
                    else
                    {
                        auto response = decoder(*raw);
                        if (!response)
                            co_return std::unexpected(response.error());
                        if (response->error != error_code::coordinator_load_in_progress &&
                            response->error != error_code::coordinator_not_available &&
                            response->error != error_code::not_coordinator)
                            co_return std::move(*response);
                        failure = make_error(response->error);
                    }
                }
                auto decision = retry_.decide(failure, attempt, deadline);
                if (!decision)
                    co_return std::unexpected(decision.error());
                if (decision->recovery == kafka_retry_recovery::rediscover_coordinator)
                    reset_coordinator();
                if (decision->recovery == kafka_retry_recovery::refresh_metadata)
                {
                    auto refreshed = co_await refresh_metadata_({}, true, token);
                    if (!refreshed && !refreshed.error().retriable)
                        co_return std::unexpected(refreshed.error());
                    reset_coordinator();
                }
                auto waited = co_await retry_.wait(*decision, token);
                if (!waited)
                    co_return std::unexpected(waited.error());
            }
        }

        auto ensure_subscription_metadata(std::span<const std::string> topics,
            cancel_token* token) -> task<result<void>>
        {
            auto deadline = std::chrono::steady_clock::now() +
                client_configuration_.request_timeout;
            error failure = make_error(error_code::unknown_topic_or_partition,
                "subscription topic has no metadata");
            for (std::size_t attempt = 0;; ++attempt)
            {
                auto refreshed = co_await refresh_metadata_(
                    std::vector<std::string>(topics.begin(), topics.end()), true,
                    token);
                if (!refreshed)
                    failure = refreshed.error();
                else
                {
                    const bool complete = std::ranges::all_of(topics,
                        [this](const std::string& topic)
                        {
                            return !metadata_->partitions(topic).empty();
                        });
                    if (complete)
                        co_return result<void>{};
                    failure = make_error(error_code::unknown_topic_or_partition,
                        "subscription topic has no metadata after refresh");
                }
                auto decision = retry_.decide(failure, attempt, deadline);
                if (!decision)
                    co_return std::unexpected(decision.error());
                auto waited = co_await retry_.wait(*decision, token);
                if (!waited)
                    co_return std::unexpected(waited.error());
            }
        }

        auto locate(std::string_view group, cancel_token* token)
            -> task<result<void>>
        {
            if (versions_.find_coordinator < 0)
                co_return std::unexpected(
                    make_error(error_code::unsupported_version,
                        "broker has no compatible FindCoordinator version"));
            if (coordinator())
                co_return result<void>{};
            auto deadline =
                std::chrono::steady_clock::now() +
                client_configuration_.request_timeout *
                    static_cast<std::int64_t>(client_configuration_.retries + 1);
            error failure = make_error(error_code::coordinator_not_available);
            for (std::size_t attempt = 0;; ++attempt)
            {
                auto* connection = seed_();
                if (!connection)
                    failure = make_error(error_code::coordinator_not_available,
                        "bootstrap connection is unavailable");
                else
                {
                    auto body = protocol::encode_find_coordinator(
                        group, versions_.find_coordinator, true);
                    auto raw = co_await request_with_cancel(
                        *connection, protocol::api_key::find_coordinator,
                        versions_.find_coordinator, body, token);
                    if (!raw)
                        failure = raw.error();
                    else
                    {
                        auto response = protocol::decode_find_coordinator(
                            *raw, versions_.find_coordinator);
                        if (!response)
                            co_return std::unexpected(response.error());
                        if (response->error == error_code::none)
                        {
                            auto connection = make_coordinator_connection_(
                                response->coordinator);
                            if (!connection)
                                failure = make_error(error_code::coordinator_not_available,
                                    "unable to create coordinator connection");
                            else
                            {
                                coordinator_id_ = response->coordinator.node_id;
                                coordinator_connection_ = std::move(connection);
                                co_return result<void>{};
                            }
                        }
                        else
                            failure = make_error(
                                response->error,
                                response->error_message.value_or("FindCoordinator failed"));
                    }
                }
                auto decision = retry_.decide(failure, attempt, deadline);
                if (!decision)
                    co_return std::unexpected(decision.error());
                reset_coordinator();
                if (decision->recovery == kafka_retry_recovery::refresh_metadata ||
                    decision->recovery == kafka_retry_recovery::rediscover_coordinator)
                {
                    auto refreshed = co_await refresh_metadata_({}, true, token);
                    if (!refreshed && !refreshed.error().retriable)
                        co_return std::unexpected(refreshed.error());
                }
                auto waited = co_await retry_.wait(*decision, token);
                if (!waited)
                    co_return std::unexpected(waited.error());
            }
        }

        void reset_coordinator() noexcept
        {
            if (coordinator_connection_)
                coordinator_connection_->close();
            coordinator_connection_.reset();
            coordinator_id_.reset();
        }

        std::shared_ptr<metadata_cache> metadata_;
        std::function<std::unique_ptr<broker_connection>(
            const broker_endpoint&)>
            make_coordinator_connection_;
        std::function<broker_connection*()> seed_;
        metadata_refresh_operation refresh_metadata_;
        client_options client_configuration_;
        consumer_options options_;
        consumer_group_api_versions versions_;
        kafka_request_retry_state_machine retry_;
        std::unique_ptr<broker_connection> coordinator_connection_;
        std::optional<std::int32_t> coordinator_id_;
    };

    class facade_consumer_backend final
        : public detail::managed_consumer_backend,
          public std::enable_shared_from_this<facade_consumer_backend>
    {
    public:
        facade_consumer_backend(
            io_context& context, std::shared_ptr<metadata_cache> metadata,
            std::shared_ptr<kafka_group_request_backend> group_backend,
            metadata_refresh_operation refresh_metadata,
            client_options client_configuration, consumer_options options)
            : metadata_(std::move(metadata)),
              group_backend_(std::move(group_backend)),
              refresh_metadata_(std::move(refresh_metadata)),
              client_configuration_(std::move(client_configuration)),
              options_(std::move(options)),
              coordinator_(
                  options_.group_id, group_backend_,
                  options_.assignment_policy ==
                          consumer_assignment_policy::cooperative_sticky
                      ? std::unique_ptr<assignment_strategy>{std::make_unique<
                            cooperative_sticky_assignment>()}
                      : std::unique_ptr<assignment_strategy>{std::make_unique<
                            range_assignment>()},
                  options_.group_instance_id),
              retry_(context, client_configuration_) {}

        ~facade_consumer_backend() override
        {
            if (maintenance_)
                maintenance_->cancel();
        }

        /**
         * @brief Starts cancellable maintenance with an explicit completion owner.
         */
        auto start_background_maintenance(io_context& context, std::shared_ptr<task_group> maintenance) -> bool override
        {
            last_auto_commit_ = std::chrono::steady_clock::now();
            auto interval = options_.heartbeat_interval;
            if (options_.enable_auto_commit)
                interval = std::min(interval, options_.auto_commit_interval);
            if (interval < std::chrono::milliseconds{100})
                interval = std::chrono::milliseconds{100};
            maintenance_ = std::move(maintenance);
            return maintenance_->run([weak = weak_from_this(), &context, interval](cancel_token& token)
                {
                    return background_maintenance(weak, context, interval, token);
                });
        }

        auto subscribe(std::span<const std::string> topics, cancel_token* token)
            -> task<result<void>> override
        {
            co_await membership_mutex_.lock();
            async_lock_guard membership_guard(
                membership_mutex_, std::adopt_lock);
            if (closed_)
                co_return std::unexpected(make_error(error_code::configuration, "consumer is closed"));
            if (options_.group_id.empty())
                co_return std::unexpected(make_error(
                    error_code::configuration, "group_id is required for subscribe"));
            topics_.assign(topics.begin(), topics.end());
            explicit_assignment_ = false;
            poll_timeout_ = false;
            last_poll_ = std::chrono::steady_clock::now();
            auto joined = co_await coordinator_.join(topics_, token);
            if (!joined)
                co_return std::unexpected(joined.error());
            replace_assignment(joined->assigned_partitions);
            auto initialized = co_await initialize_assigned_positions(token);
            if (!initialized)
                co_return std::unexpected(initialized.error());
            last_heartbeat_ = std::chrono::steady_clock::now();
            co_return result<void>{};
        }

        auto assign(std::span<const topic_partition> partitions, cancel_token* token)
            -> task<result<void>> override
        {
            co_await membership_mutex_.lock();
            async_lock_guard membership_guard(
                membership_mutex_, std::adopt_lock);
            if (closed_)
                co_return std::unexpected(make_error(error_code::configuration, "consumer is closed"));
            auto sessions_closed = co_await close_fetch_sessions(token);
            if (!sessions_closed)
                co_return std::unexpected(sessions_closed.error());
            if (!explicit_assignment_ && !coordinator_.state().member_id.empty())
            {
                auto left = co_await coordinator_.leave(token);
                if (!left)
                    co_return std::unexpected(left.error());
            }
            std::vector<topic_partition> missing;
            for (auto& partition : partitions)
                if (!positions_.contains(partition))
                    missing.push_back(partition);
            auto reset = co_await fetch_reset_offsets(missing, token);
            if (!reset)
                co_return std::unexpected(reset.error());
            std::map<topic_partition, std::int64_t> next_positions;
            for (auto& partition : partitions)
            {
                auto existing = positions_.find(partition);
                next_positions[partition] = existing == positions_.end()
                    ? reset->at(partition)
                    : existing->second;
            }
            positions_ = std::move(next_positions);
            fetch_sessions_.clear();
            topics_.clear();
            replace_assignment(
                std::vector<topic_partition>(partitions.begin(), partitions.end()));
            explicit_assignment_ = true;
            co_return result<void>{};
        }

        [[nodiscard]] auto assignment() const
            -> std::vector<topic_partition> override
        {
            return assignment_snapshot_.snapshot();
        }

        auto poll(std::size_t limit, cancel_token* token)
            -> task<result<std::vector<consumed_record>>> override
        {
            if (closed_)
                co_return std::unexpected(make_error(error_code::configuration, "consumer is closed"));
            last_poll_ = std::chrono::steady_clock::now();
            poll_timeout_ = false;
            if (!explicit_assignment_)
            {
                auto ready = co_await maintain_membership(token);
                if (!ready)
                    co_return std::unexpected(ready.error());
            }
            auto deadline =
                std::chrono::steady_clock::now() +
                client_configuration_.request_timeout *
                    static_cast<std::int64_t>(client_configuration_.retries + 1);
            for (std::size_t attempt = 0;; ++attempt)
            {
                auto refreshed = co_await refresh_metadata_(topics_, false, token);
                result<std::vector<consumed_record>> fetched = std::unexpected(
                    refreshed ? make_error(error_code::transport) : refreshed.error());
                if (refreshed)
                    fetched = co_await poll_once(limit, token);
                if (fetched)
                    co_return std::move(*fetched);
                auto decision = retry_.decide(fetched.error(), attempt, deadline);
                if (!decision)
                    co_return std::unexpected(decision.error());
                if (decision->recovery == kafka_retry_recovery::refresh_metadata)
                {
                    auto recovery = co_await refresh_metadata_(topics_, true, token);
                    if (!recovery && !recovery.error().retriable)
                        co_return std::unexpected(recovery.error());
                    fetch_sessions_.clear();
                }
                auto waited = co_await retry_.wait(*decision, token);
                if (!waited)
                    co_return std::unexpected(waited.error());
            }
        }

        auto seek(const topic_partition& tp, std::int64_t offset, cancel_token*)
            -> task<result<void>> override
        {
            if (closed_)
                co_return std::unexpected(make_error(error_code::configuration, "consumer is closed"));
            if (std::ranges::find(assigned_, tp) == assigned_.end())
                co_return std::unexpected(make_error(
                    error_code::configuration, "cannot seek an unassigned partition"));
            positions_[tp] = offset;
            co_return result<void>{};
        }

        auto commit(const std::map<topic_partition, offset_and_metadata>& offsets,
            cancel_token* token) -> task<result<void>> override
        {
            if (closed_)
                co_return std::unexpected(make_error(error_code::configuration, "consumer is closed"));
            co_return co_await commit_for_cleanup(offsets, token);
        }

        void request_stop() noexcept override
        {
            closed_ = true;
            if (maintenance_)
                maintenance_->cancel();
        }

        [[nodiscard]] auto cleanup_complete() const noexcept -> bool override
        {
            return cleanup_complete_;
        }

        [[nodiscard]] auto maintenance_restart_allowed() const noexcept -> bool override
        {
            return !closed_;
        }

    private:
        auto commit_for_cleanup(const std::map<topic_partition, offset_and_metadata>& offsets,
            cancel_token* token) -> task<result<void>>
        {
            if (options_.group_id.empty())
                co_return std::unexpected(make_error(
                    error_code::configuration, "group_id is required to commit offsets"));
            auto& state = coordinator_.state();
            std::map<topic_partition, std::int64_t> plain;
            for (auto& [tp, offset] : offsets)
                plain[tp] = offset.offset;
            protocol::group_identity identity{
                options_.group_id, explicit_assignment_ ? -1 : state.generation,
                explicit_assignment_ ? std::string{} : state.member_id,
                explicit_assignment_ ? std::optional<std::string>{}
                                     : state.group_instance_id};
            co_return co_await group_backend_->commit_offsets(options_.group_id,
                identity, plain, token);
        }

    public:
        /**
         * @brief Joins maintenance before releasing membership and fetch sessions.
         */
        auto close(cancel_token* token) -> task<result<void>> override
        {
            auto lifetime = shared_from_this();
            request_stop();
            co_await close_mutex_.lock();
            async_lock_guard close_guard{close_mutex_, std::adopt_lock};
            if (cleanup_complete_)
                co_return result<void>{};
            std::expected<void, std::error_code> maintenance_result;
            if (maintenance_)
            {
                maintenance_->cancel();
                maintenance_result = co_await maintenance_->join();
            }
            co_await membership_mutex_.lock();
            async_lock_guard membership_guard(
                membership_mutex_, std::adopt_lock);
            if (options_.enable_auto_commit && !options_.group_id.empty() &&
                !positions_.empty())
            {
                std::map<topic_partition, offset_and_metadata> offsets;
                for (auto& [partition, offset] : positions_)
                    offsets[partition] = {offset, {}, {}};
                auto saved = co_await commit_for_cleanup(offsets, token);
                if (!saved)
                    co_return std::unexpected(saved.error());
            }
            auto sessions_closed = co_await close_fetch_sessions(token);
            if (!sessions_closed)
                co_return std::unexpected(sessions_closed.error());
            if (!explicit_assignment_ && !coordinator_.state().member_id.empty())
            {
                auto left = co_await coordinator_.leave(token);
                if (!left)
                    co_return std::unexpected(left.error());
            }
            clear_assignment();
            positions_.clear();
            topics_.clear();
            fetch_sessions_.clear();
            group_backend_->invalidate_coordinator();
            cleanup_complete_ = true;
            if (!maintenance_result)
                co_return std::unexpected(make_error(error_code::transport, "consumer maintenance failed"));
            co_return result<void>{};
        }

        void
        set_broker_lookup(std::function<broker_connection*(std::int32_t)> lookup) override
        {
            broker_lookup_ = std::move(lookup);
        }

    private:
        auto poll_once(std::size_t limit, cancel_token* token)
            -> task<result<std::vector<consumed_record>>>
        {
            std::map<std::int32_t, std::vector<protocol::fetch_partition>> by_broker;
            for (auto& partition : assigned_)
            {
                auto leader = metadata_->leader(partition);
                if (!leader)
                    co_return std::unexpected(leader.error());
                by_broker[leader->node_id].push_back({partition, positions_[partition]});
            }
            for (auto& [broker_id, session] : fetch_sessions_)
                if (!session.partitions.empty())
                    by_broker.try_emplace(broker_id);
            std::vector<consumed_record> out;
            auto fetch_version = group_backend_->fetch_version();
            if (fetch_version < 0)
                co_return std::unexpected(
                    make_error(error_code::unsupported_version,
                        "broker has no compatible non-flexible Fetch version"));
            for (auto& [broker_id, partitions] : by_broker)
            {
                auto* connection = lookup_broker(broker_id);
                if (!connection)
                    co_return std::unexpected(make_error(error_code::leader_not_available));
                auto& session = fetch_sessions_[broker_id];
                std::set<topic_partition> current;
                for (auto& partition : partitions)
                    current.insert(partition.source);
                std::vector<topic_partition> forgotten;
                std::ranges::set_difference(session.partitions, current,
                    std::back_inserter(forgotten));
                protocol::fetch_request request{
                    .max_wait = std::chrono::milliseconds{500},
                    .min_bytes = options_.fetch_min_bytes,
                    .max_bytes = options_.fetch_max_bytes,
                    .isolation = options_.isolation,
                    .session_id = fetch_version >= 7 ? session.id : 0,
                    .session_epoch = fetch_version >= 7 ? session.epoch : 0,
                    .partitions = std::move(partitions),
                    .forgotten_partitions = std::move(forgotten)};
                auto body = protocol::encode_fetch(request, fetch_version);
                auto raw = co_await request_with_cancel(
                    *connection, protocol::api_key::fetch, fetch_version, body, token);
                if (!raw)
                    co_return std::unexpected(raw.error());
                auto response = protocol::decode_fetch(*raw, fetch_version);
                if (!response)
                    co_return std::unexpected(response.error());
                if (response->error == error_code::fetch_session_id_not_found ||
                    response->error == error_code::invalid_fetch_session_epoch)
                {
                    session = {};
                    continue;
                }
                if (response->error != error_code::none)
                    co_return std::unexpected(make_error(response->error));
                if (fetch_version >= 7)
                {
                    session.id = response->session_id;
                    session.epoch = session.id == 0 ? 0 : session.epoch + 1;
                    session.partitions = std::move(current);
                }
                for (auto& part : response->partitions)
                {
                    if (part.error != error_code::none)
                        co_return std::unexpected(make_error(part.error));
                    std::size_t at = 0;
                    std::map<std::int64_t, std::deque<std::int64_t>>
                        aborted_transactions;
                    if (options_.isolation == isolation_level::read_committed)
                        for (const auto& aborted : part.aborted_transactions)
                            aborted_transactions[aborted.producer_id].push_back(
                                aborted.first_offset);
                    while (part.records.size() - at >= 12 && out.size() < limit)
                    {
                        protocol::decoder head(
                            std::span<const std::byte>(part.records).subspan(at + 8, 4));
                        auto n = head.int32();
                        if (!n || *n < 0 ||
                            static_cast<std::size_t>(*n) + 12 > part.records.size() - at)
                            co_return std::unexpected(make_error(
                                error_code::corrupt_message, "invalid record batch length"));
                        auto decoded = decode_record_batch(
                            std::span<const std::byte>(part.records)
                                .subspan(at, static_cast<std::size_t>(*n) + 12),
                            part.source, codecs_);
                        if (!decoded)
                            co_return std::unexpected(decoded.error());
                        const auto aborted = aborted_transactions.find(decoded->producer_id);
                        const bool discard_batch =
                            decoded->control ||
                            (decoded->transactional && aborted != aborted_transactions.end() &&
                                !aborted->second.empty() &&
                                decoded->base_offset >= aborted->second.front());
                        if (decoded->control)
                        {
                            if (aborted != aborted_transactions.end() &&
                                !aborted->second.empty() &&
                                decoded->base_offset >= aborted->second.front())
                                aborted->second.pop_front();
                        }
                        if (discard_batch)
                        {
                            positions_[part.source] = decoded->last_offset + 1;
                            at += static_cast<std::size_t>(*n) + 12;
                            continue;
                        }
                        for (auto& record : decoded->records)
                        {
                            const auto requested = positions_.find(record.source);
                            if (requested != positions_.end() &&
                                record.offset < requested->second)
                                continue;
                            positions_[record.source] = record.offset + 1;
                            out.push_back(std::move(record));
                            if (out.size() >= limit)
                                break;
                        }
                        at += static_cast<std::size_t>(*n) + 12;
                    }
                }
                if (out.size() >= limit)
                    break;
            }
            co_return out;
        }

        static auto
        background_maintenance(std::weak_ptr<facade_consumer_backend> weak,
            io_context& context,
            std::chrono::milliseconds interval, cancel_token& token)
            -> task<std::expected<void, std::error_code>>
        {
            while (!token.is_cancelled())
            {
                auto waited = co_await async_timer_wait(context, interval, token);
                if (token.is_cancelled())
                    co_return std::expected<void, std::error_code>{};
                if (!waited)
                    co_return std::unexpected(waited.error());
                auto self = weak.lock();
                if (!self || self->closed_)
                    co_return std::expected<void, std::error_code>{};
                co_await self->membership_mutex_.lock();
                async_lock_guard membership_guard(
                    self->membership_mutex_, std::adopt_lock);
                if (self->closed_ || token.is_cancelled())
                    co_return std::expected<void, std::error_code>{};
                auto maintained =
                    co_await self->maintain_membership_unlocked(&token);
                if (token.is_cancelled())
                    co_return std::expected<void, std::error_code>{};
                if (!maintained && (self->poll_timeout_ || maintained.error().code != error_code::configuration))
                    continue;
                if (self->options_.enable_auto_commit &&
                    !self->options_.group_id.empty() && !self->positions_.empty() &&
                    std::chrono::steady_clock::now() - self->last_auto_commit_ >=
                        self->options_.auto_commit_interval)
                {
                    std::map<topic_partition, offset_and_metadata> offsets;
                    for (auto& [partition, offset] : self->positions_)
                        offsets[partition] = {offset, {}, {}};
                    auto committed = co_await self->commit(offsets, &token);
                    if (committed)
                        self->last_auto_commit_ = std::chrono::steady_clock::now();
                }
            }
            co_return std::expected<void, std::error_code>{};
        }

        auto close_fetch_sessions(cancel_token* token) -> task<result<void>>
        {
            auto version = group_backend_->fetch_version();
            if (version < 7)
                co_return result<void>{};
            for (auto& [broker_id, session] : fetch_sessions_)
            {
                if (session.id == 0)
                    continue;
                auto* connection = lookup_broker(broker_id);
                if (!connection)
                    continue;
                protocol::fetch_request request{.session_id = session.id,
                    .session_epoch = -1};
                auto body = protocol::encode_fetch(request, version);
                auto raw = co_await request_with_cancel(
                    *connection, protocol::api_key::fetch, version, body, token);
                if (!raw)
                    co_return std::unexpected(raw.error());
                auto response = protocol::decode_fetch(*raw, version);
                if (!response)
                    co_return std::unexpected(response.error());
                if (response->error != error_code::none &&
                    response->error != error_code::fetch_session_id_not_found)
                    co_return std::unexpected(make_error(response->error));
            }
            co_return result<void>{};
        }

        auto lookup_broker(std::int32_t id) -> broker_connection*
        {
            return broker_lookup_ ? broker_lookup_(id) : nullptr;
        }

        auto fetch_reset_offsets(std::span<const topic_partition> partitions,
            cancel_token* token)
            -> task<result<std::map<topic_partition, std::int64_t>>>
        {
            if (partitions.empty())
                co_return std::map<topic_partition, std::int64_t>{};
            if (options_.auto_offset_reset == offset_reset_policy::error)
                co_return std::unexpected(
                    make_error(error_code::configuration,
                        "no committed offset and auto_offset_reset is error"));
            auto version = group_backend_->list_offsets_version();
            if (version < 0)
                co_return std::unexpected(
                    make_error(error_code::unsupported_version,
                        "broker has no compatible ListOffsets version"));
            std::map<std::int32_t, std::vector<protocol::list_offset_partition>>
                requests;
            auto timestamp = options_.auto_offset_reset == offset_reset_policy::earliest
                ? -2LL
                : -1LL;
            for (auto& partition : partitions)
            {
                auto leader = metadata_->leader(partition);
                if (!leader)
                    co_return std::unexpected(leader.error());
                requests[leader->node_id].push_back({partition, timestamp, -1});
            }
            std::map<topic_partition, std::int64_t> out;
            for (auto& [broker_id, entries] : requests)
            {
                auto* connection = lookup_broker(broker_id);
                if (!connection)
                    co_return std::unexpected(make_error(error_code::leader_not_available));
                auto body =
                    protocol::encode_list_offsets(entries, options_.isolation, version);
                auto raw = co_await request_with_cancel(
                    *connection, protocol::api_key::list_offsets, version, body, token);
                if (!raw)
                    co_return std::unexpected(raw.error());
                auto listed = protocol::decode_list_offsets(*raw, version);
                if (!listed)
                    co_return std::unexpected(listed.error());
                for (auto& entry : *listed)
                {
                    if (entry.error != error_code::none)
                        co_return std::unexpected(make_error(entry.error));
                    if (entry.offset < 0)
                        co_return std::unexpected(
                            make_error(error_code::offset_out_of_range,
                                "ListOffsets returned no offset"));
                    out[entry.source] = entry.offset;
                }
            }
            co_return out;
        }

        auto initialize_assigned_positions(cancel_token* token)
            -> task<result<void>>
        {
            auto committed = co_await group_backend_->fetch_committed_offsets(
                options_.group_id, assigned_, token);
            if (!committed)
                co_return std::unexpected(committed.error());
            std::vector<topic_partition> missing;
            for (auto& partition : assigned_)
                if (!positions_.contains(partition) && !committed->contains(partition))
                    missing.push_back(partition);
            auto reset = co_await fetch_reset_offsets(missing, token);
            if (!reset)
                co_return std::unexpected(reset.error());
            std::map<topic_partition, std::int64_t> next;
            for (auto& partition : assigned_)
            {
                auto existing = positions_.find(partition);
                if (existing != positions_.end())
                    next[partition] = existing->second;
                else if (auto saved = committed->find(partition);
                    saved != committed->end())
                    next[partition] = saved->second;
                else
                    next[partition] = reset->at(partition);
            }
            positions_ = std::move(next);
            co_return result<void>{};
        }

        auto maintain_membership(cancel_token* token) -> task<result<void>>
        {
            co_await membership_mutex_.lock();
            async_lock_guard membership_guard(
                membership_mutex_, std::adopt_lock);
            co_return co_await maintain_membership_unlocked(token);
        }

        auto maintain_membership_unlocked(cancel_token* token)
            -> task<result<void>>
        {
            if (topics_.empty())
                co_return std::unexpected(make_error(
                    error_code::configuration, "subscribe or assign before polling"));
            if (!poll_timeout_ && !coordinator_.state().member_id.empty() &&
                std::chrono::steady_clock::now() - last_poll_ >
                    options_.max_poll_interval)
            {
                auto left = co_await coordinator_.leave(token);
                if (!left)
                    co_return std::unexpected(left.error());
                clear_assignment();
                poll_timeout_ = true;
            }
            if (poll_timeout_)
                co_return std::unexpected(make_error(
                    error_code::configuration,
                    "max_poll_interval exceeded; poll is required before rejoining"));
            if (coordinator_.state().member_id.empty())
            {
                auto joined = co_await coordinator_.join(topics_, token);
                if (!joined)
                    co_return std::unexpected(joined.error());
                replace_assignment(joined->assigned_partitions);
                auto initialized = co_await initialize_assigned_positions(token);
                if (!initialized)
                    co_return std::unexpected(initialized.error());
                last_heartbeat_ = std::chrono::steady_clock::now();
                co_return result<void>{};
            }
            if (std::chrono::steady_clock::now() - last_heartbeat_ <
                options_.heartbeat_interval)
                co_return result<void>{};
            auto heartbeat = co_await coordinator_.heartbeat(token);
            if (heartbeat)
            {
                last_heartbeat_ = std::chrono::steady_clock::now();
                co_return result<void>{};
            }
            auto code = heartbeat.error().code;
            if (code != error_code::rebalance_in_progress &&
                code != error_code::illegal_generation &&
                code != error_code::unknown_member_id &&
                code != error_code::not_coordinator &&
                code != error_code::coordinator_not_available)
                co_return std::unexpected(heartbeat.error());
            if (code == error_code::not_coordinator ||
                code == error_code::coordinator_not_available)
                group_backend_->invalidate_coordinator();
            auto joined = co_await coordinator_.join(topics_, token);
            if (!joined)
                co_return std::unexpected(joined.error());
            replace_assignment(joined->assigned_partitions);
            auto initialized = co_await initialize_assigned_positions(token);
            if (!initialized)
                co_return std::unexpected(initialized.error());
            last_heartbeat_ = std::chrono::steady_clock::now();
            co_return result<void>{};
        }

        struct fetch_session_state
        {
            std::int32_t id = 0;
            std::int32_t epoch = 0;
            std::set<topic_partition> partitions;
        };

        void replace_assignment(std::vector<topic_partition> assignment)
        {
            assigned_ = std::move(assignment);
            assignment_snapshot_.store(assigned_);
        }

        void clear_assignment()
        {
            assigned_.clear();
            assignment_snapshot_.store({});
        }

        std::shared_ptr<metadata_cache> metadata_;
        std::shared_ptr<kafka_group_request_backend> group_backend_;
        metadata_refresh_operation refresh_metadata_;
        client_options client_configuration_;
        consumer_options options_;
        group_coordinator coordinator_;
        kafka_request_retry_state_machine retry_;
        async_mutex membership_mutex_;
        std::function<broker_connection*(std::int32_t)> broker_lookup_;
        std::vector<std::string> topics_;
        std::vector<topic_partition> assigned_;
        concurrent_containers::copy_on_write_value<std::vector<topic_partition>>
            assignment_snapshot_;
        std::map<topic_partition, std::int64_t> positions_;
        std::map<std::int32_t, fetch_session_state> fetch_sessions_;
        compression_registry codecs_;
        std::chrono::steady_clock::time_point last_heartbeat_{};
        std::chrono::steady_clock::time_point last_auto_commit_{};
        std::shared_ptr<task_group> maintenance_;
        async_mutex close_mutex_;
        bool cleanup_complete_ = false;
        std::chrono::steady_clock::time_point last_poll_{};
        bool explicit_assignment_ = false;
        bool closed_ = false;
        bool poll_timeout_ = false;
    };
} // namespace

namespace detail {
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
    -> std::shared_ptr<managed_consumer_backend>
{
    consumer_group_api_versions v{
        versions.find_coordinator, versions.join_group, versions.sync_group,
        versions.heartbeat, versions.leave_group, versions.offset_fetch,
        versions.offset_commit, versions.fetch, versions.list_offsets};
    auto group_backend = std::make_shared<kafka_group_request_backend>(
        context, metadata, std::move(make_coordinator_connection),
        std::move(seed), std::move(group_refresh), client_configuration,
        options, v);
    return std::make_shared<facade_consumer_backend>(
        context, std::move(metadata), std::move(group_backend),
        std::move(consumer_refresh), std::move(client_configuration),
        std::move(options));
}
} // namespace detail
} // namespace cnetmod::kafka
