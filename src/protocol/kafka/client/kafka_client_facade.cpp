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
    class facade_producer_backend final : public producer_backend
    {
    public:
        facade_producer_backend(
            io_context& context, std::shared_ptr<metadata_cache> metadata,
            std::function<broker_connection*(std::int32_t)> lookup,
            std::function<broker_connection*(const broker_endpoint&)> resolve,
            std::function<broker_connection*()> seed,
            metadata_refresh_operation refresh_metadata,
            client_options client_configuration, compression_registry codecs,
            std::int16_t version, std::int16_t init_version,
            std::int16_t find_coordinator_version)
            : context_(context), metadata_(std::move(metadata)), lookup_(std::move(lookup)), resolve_(std::move(resolve)), seed_(std::move(seed)), refresh_metadata_(std::move(refresh_metadata)), client_configuration_(client_configuration), retry_(context, std::move(client_configuration)), codecs_(std::move(codecs)), version_(version), init_version_(std::min<std::int16_t>(init_version, 1)), find_coordinator_version_(std::min<std::int16_t>(find_coordinator_version, 2)) {}

        auto partitions(std::string_view topic)
            -> result<std::vector<std::int32_t>> override
        {
            auto p = metadata_->partitions(topic);
            if (p.empty())
                return std::unexpected(make_error(error_code::unknown_topic_or_partition,
                    "metadata is unavailable"));
            return p;
        }

        auto initialize_idempotent(std::optional<std::string_view> transactional,
            std::chrono::milliseconds timeout,
            cancel_token* token)
            -> task<result<std::pair<std::int64_t, std::int16_t>>> override
        {
            if (init_version_ < 0)
                co_return std::unexpected(
                    make_error(error_code::unsupported_version,
                        "broker has no compatible InitProducerId version"));
            const auto deadline = std::chrono::steady_clock::now() + timeout;
            error failure = make_error(error_code::coordinator_not_available);
            for (std::size_t attempt = 0;; ++attempt)
            {
                broker_connection* connection = nullptr;
                if (transactional)
                {
                    auto located = co_await locate_transaction_coordinator(
                        *transactional, token);
                    if (!located)
                        failure = located.error();
                    else
                        connection = transaction_coordinator();
                }
                else
                    connection = seed_();

                if (connection)
                {
                    protocol::encoder encoder;
                    if (transactional)
                        encoder.nullable_string(std::optional<std::string>{
                            std::string(*transactional)});
                    else
                        encoder.nullable_string({});
                    encoder.int32(static_cast<std::int32_t>(timeout.count()));
                    auto raw = co_await request_with_cancel(*connection,
                        protocol::api_key::init_producer_id, init_version_,
                        std::move(encoder).take(), token);
                    if (!raw)
                        failure = raw.error();
                    else
                    {
                        protocol::decoder decoder(*raw);
                        auto throttle = decoder.int32();
                        auto ec = decoder.int16();
                        auto producer_id = decoder.int64();
                        auto epoch = decoder.int16();
                        if (!throttle || !ec || !producer_id || !epoch)
                            co_return std::unexpected(make_error(
                                error_code::malformed_response,
                                "truncated InitProducerId response"));
                        if (*ec == 0)
                            co_return std::pair{*producer_id, *epoch};
                        failure = make_error(static_cast<error_code>(*ec));
                    }
                }

                auto decision = retry_.decide(failure, attempt, deadline);
                if (!decision)
                    co_return std::unexpected(decision.error());
                if (transactional && decision->recovery ==
                        kafka_retry_recovery::rediscover_coordinator)
                    transaction_coordinator_id_.reset();
                auto waited = co_await retry_.wait(*decision, token);
                if (!waited)
                    co_return std::unexpected(waited.error());
            }
        }

        auto wait_for_linger(std::chrono::milliseconds duration, cancel_token* token)
            -> task<result<void>> override
        {
            std::expected<void, std::error_code> waited;
            if (token)
                waited = co_await async_timer_wait(context_, duration, *token);
            else
                waited = co_await async_timer_wait(context_, duration);
            if (!waited)
                co_return std::unexpected(make_error(
                    waited.error() == std::make_error_code(std::errc::operation_canceled)
                        ? error_code::cancelled
                        : error_code::transport,
                    waited.error().message()));
            co_return result<void>{};
        }

        auto send_batch(const topic_partition& tp, std::span<const record> records,
            const record_batch_options& options, acknowledgement acks,
            std::chrono::steady_clock::time_point deadline,
            cancel_token* token)
            -> task<result<std::vector<record_metadata>>> override
        {
            if (version_ < 0)
                co_return std::unexpected(
                    make_error(error_code::unsupported_version,
                        "broker has no compatible non-flexible Produce version"));
            auto batch = encode_record_batch(records, options, codecs_);
            if (!batch)
                co_return std::unexpected(batch.error());
            protocol::produce_request request{.acks = acks,
                .partitions = {{tp, std::move(*batch)}}};
            request.transactional_id = options.transactional_id;
            auto body = protocol::encode_produce(request, version_);
            error last_failure =
                make_error(error_code::transport, "Produce request was not attempted");
            for (std::size_t attempt = 0;; ++attempt)
            {
                if (std::chrono::steady_clock::now() >= deadline)
                    co_return std::unexpected(
                        make_error(error_code::request_timed_out,
                            "producer delivery timeout expired"));
                auto refreshed = co_await refresh_metadata_({tp.topic}, false, token);
                if (!refreshed)
                    last_failure = refreshed.error();
                else
                {
                    auto leader = metadata_->leader(tp);
                    if (!leader)
                        last_failure = leader.error();
                    else if (auto* c = lookup_(leader->node_id); !c)
                        last_failure = make_error(error_code::leader_not_available);
                    else if (acks == acknowledgement::none)
                    {
                        result<void> sent;
                        if (token)
                            sent = co_await c->send(protocol::api_key::produce, version_, body,
                                *token);
                        else
                            sent = co_await c->send(protocol::api_key::produce, version_, body);
                        if (sent)
                        {
                            std::vector<record_metadata> out;
                            for (auto& record : records)
                                out.push_back({tp, -1, record.timestamp});
                            co_return out;
                        }
                        last_failure = sent.error();
                    }
                    else
                    {
                        auto response = co_await request_with_cancel(
                            *c, protocol::api_key::produce, version_, body, token);
                        if (!response)
                            last_failure = response.error();
                        else
                        {
                            auto decoded =
                                protocol::decode_produce(*response, version_, request);
                            if (!decoded)
                                co_return std::unexpected(decoded.error());
                            auto produced =
                                std::ranges::find(decoded->begin(), decoded->end(), tp,
                                    &protocol::produce_result::target);
                            if (produced == decoded->end())
                                co_return std::unexpected(make_error(
                                    error_code::malformed_response,
                                    "Produce response did not map the requested partition"));
                            if (produced->error == error_code::none ||
                                produced->error == error_code::duplicate_sequence_number)
                            {
                                std::vector<record_metadata> out;
                                out.reserve(records.size());
                                for (std::size_t i = 0; i < records.size(); ++i)
                                    out.push_back(
                                        {tp,
                                            produced->base_offset >= 0
                                                ? produced->base_offset + static_cast<std::int64_t>(i)
                                                : -1,
                                            produced->log_append_time >= 0 ? produced->log_append_time
                                                                           : records[i].timestamp});
                                co_return out;
                            }
                            last_failure = make_error(produced->error);
                        }
                    }
                }
                auto decision = retry_.decide(last_failure, attempt, deadline);
                if (!decision)
                    co_return std::unexpected(decision.error());
                if (decision->recovery == kafka_retry_recovery::refresh_metadata)
                {
                    auto recovery = co_await refresh_metadata_({tp.topic}, true, token);
                    if (!recovery && !recovery.error().retriable)
                        co_return std::unexpected(recovery.error());
                }
                auto waited = co_await retry_.wait(*decision, token);
                if (!waited)
                    co_return std::unexpected(waited.error());
            }
        }

        auto add_transaction_partitions(
            std::string_view transactional_id, std::int64_t producer_id,
            std::int16_t producer_epoch, std::span<const topic_partition> partitions,
            cancel_token* token) -> task<result<void>> override
        {
            std::map<std::string, std::vector<std::int32_t>, std::less<>> topics;
            for (const auto& partition : partitions)
                topics[partition.topic].push_back(partition.partition);
            const auto deadline = std::chrono::steady_clock::now() +
                client_configuration_.request_timeout *
                    static_cast<std::int64_t>(client_configuration_.retries + 1);
            error failure = make_error(error_code::coordinator_not_available);
            for (std::size_t attempt = 0;; ++attempt)
            {
                auto located = co_await locate_transaction_coordinator(
                    transactional_id, token);
                if (!located)
                    failure = located.error();
                else if (auto* connection = transaction_coordinator())
                {
                    protocol::encoder encoder;
                    encoder.string(transactional_id);
                    encoder.int64(producer_id);
                    encoder.int16(producer_epoch);
                    encoder.int32(static_cast<std::int32_t>(topics.size()));
                    for (const auto& [topic, topic_partitions] : topics)
                    {
                        encoder.string(topic);
                        encoder.int32(
                            static_cast<std::int32_t>(topic_partitions.size()));
                        for (auto partition : topic_partitions)
                            encoder.int32(partition);
                    }
                    auto response = co_await request_with_cancel(*connection,
                        protocol::api_key::add_partitions_to_txn, 1,
                        std::move(encoder).take(), token);
                    if (!response)
                        failure = response.error();
                    else
                    {
                        protocol::decoder decoder(*response);
                        auto throttle = decoder.int32();
                        auto topic_count = decoder.int32();
                        if (!throttle || !topic_count || *topic_count < 0)
                            co_return std::unexpected(make_error(
                                error_code::malformed_response,
                                "truncated AddPartitionsToTxn response"));
                        failure = make_error(error_code::none);
                        for (std::int32_t topic_index = 0;
                            topic_index < *topic_count; ++topic_index)
                        {
                            auto topic = decoder.string();
                            auto partition_count = decoder.int32();
                            if (!topic || !partition_count || *partition_count < 0)
                                co_return std::unexpected(make_error(
                                    error_code::malformed_response,
                                    "truncated AddPartitionsToTxn topic response"));
                            for (std::int32_t partition_index = 0;
                                partition_index < *partition_count; ++partition_index)
                            {
                                auto partition = decoder.int32();
                                auto code = decoder.int16();
                                if (!partition || !code)
                                    co_return std::unexpected(make_error(
                                        error_code::malformed_response,
                                        "truncated AddPartitionsToTxn partition response"));
                                if (*code != 0 && failure.code == error_code::none)
                                    failure = make_error(
                                        static_cast<error_code>(*code));
                            }
                        }
                        if (failure.code == error_code::none)
                            co_return result<void>{};
                    }
                }
                auto decision = retry_.decide(failure, attempt, deadline);
                if (!decision)
                    co_return std::unexpected(decision.error());
                if (decision->recovery ==
                    kafka_retry_recovery::rediscover_coordinator)
                    transaction_coordinator_id_.reset();
                auto waited = co_await retry_.wait(*decision, token);
                if (!waited)
                    co_return std::unexpected(waited.error());
            }
        }

        auto add_transaction_offsets(
            std::string_view transactional_id, std::int64_t producer_id,
            std::int16_t producer_epoch, std::string_view group,
            const std::map<topic_partition, offset_and_metadata>& offsets,
            cancel_token* token) -> task<result<void>> override
        {
            auto located =
                co_await locate_transaction_coordinator(transactional_id, token);
            if (!located)
                co_return std::unexpected(located.error());
            auto* connection = transaction_coordinator();
            if (!connection)
                co_return std::unexpected(
                    make_error(error_code::coordinator_not_available));
            protocol::encoder encoder;
            encoder.string(transactional_id);
            encoder.int64(producer_id);
            encoder.int16(producer_epoch);
            encoder.string(group);
            auto response = co_await request_with_cancel(
                *connection, protocol::api_key::add_offsets_to_txn, 1,
                std::move(encoder).take(), token);
            if (!response)
                co_return std::unexpected(response.error());
            protocol::decoder decoder(*response);
            auto throttle = decoder.int32();
            auto code = decoder.int16();
            if (!throttle || !code)
                co_return std::unexpected(make_error(
                    error_code::malformed_response, "truncated AddOffsetsToTxn response"));
            if (*code != 0)
                co_return std::unexpected(make_error(static_cast<error_code>(*code)));
            std::map<topic_partition, std::int64_t> plain_offsets;
            for (const auto& [partition, offset] : offsets)
                plain_offsets[partition] = offset.offset;
            auto commit_body = protocol::encode_transaction_offset_commit(
                transactional_id, group, producer_id, producer_epoch, -1, "",
                plain_offsets);
            auto committed = co_await request_with_cancel(
                *connection, protocol::api_key::txn_offset_commit, 2, commit_body,
                token);
            if (!committed)
                co_return std::unexpected(committed.error());
            protocol::decoder commit_decoder(*committed);
            auto commit_throttle = commit_decoder.int32();
            auto topic_count = commit_decoder.int32();
            if (!commit_throttle || !topic_count || *topic_count < 0)
                co_return std::unexpected(make_error(
                    error_code::malformed_response,
                    "truncated TxnOffsetCommit response"));
            for (std::int32_t topic_index = 0; topic_index < *topic_count;
                ++topic_index)
            {
                auto topic = commit_decoder.string();
                auto partition_count = commit_decoder.int32();
                if (!topic || !partition_count || *partition_count < 0)
                    co_return std::unexpected(make_error(
                        error_code::malformed_response,
                        "truncated TxnOffsetCommit topic response"));
                for (std::int32_t partition_index = 0;
                    partition_index < *partition_count; ++partition_index)
                {
                    auto partition = commit_decoder.int32();
                    auto commit_code = commit_decoder.int16();
                    if (!partition || !commit_code)
                        co_return std::unexpected(make_error(
                            error_code::malformed_response,
                            "truncated TxnOffsetCommit partition response"));
                    if (*commit_code != 0)
                        co_return std::unexpected(
                            make_error(static_cast<error_code>(*commit_code)));
                }
            }
            co_return result<void>{};
        }

        auto finish_transaction(std::string_view transactional_id,
            std::int64_t producer_id,
            std::int16_t producer_epoch, bool commit,
            cancel_token* token) -> task<result<void>> override
        {
            auto located =
                co_await locate_transaction_coordinator(transactional_id, token);
            if (!located)
                co_return std::unexpected(located.error());
            auto* connection = transaction_coordinator();
            if (!connection)
                co_return std::unexpected(
                    make_error(error_code::coordinator_not_available));
            auto body = protocol::encode_end_transaction(
                transactional_id, producer_id, producer_epoch, commit);
            auto response = co_await request_with_cancel(
                *connection, protocol::api_key::end_txn, 1, body, token);
            if (!response)
                co_return std::unexpected(response.error());
            protocol::decoder decoder(*response);
            auto throttle = decoder.int32();
            auto code = decoder.int16();
            if (!throttle || !code)
                co_return std::unexpected(make_error(
                    error_code::malformed_response, "truncated EndTxn response"));
            if (*code != 0)
                co_return std::unexpected(make_error(static_cast<error_code>(*code)));
            co_return result<void>{};
        }

    private:
        auto transaction_coordinator() -> broker_connection*
        {
            if (!transaction_coordinator_id_)
                return nullptr;
            return lookup_(*transaction_coordinator_id_);
        }

        auto locate_transaction_coordinator(std::string_view transactional_id,
            cancel_token* token)
            -> task<result<void>>
        {
            if (transaction_coordinator())
                co_return result<void>{};
            if (find_coordinator_version_ < 1)
                co_return std::unexpected(make_error(
                    error_code::unsupported_version,
                    "transactional producer requires FindCoordinator version 1+"));
            auto deadline = std::chrono::steady_clock::now() +
                client_configuration_.request_timeout *
                    static_cast<std::int64_t>(client_configuration_.retries + 1);
            error failure = make_error(error_code::coordinator_not_available,
                "transaction coordinator is unavailable");
            for (std::size_t attempt = 0;; ++attempt)
            {
                auto* bootstrap = seed_();
                if (!bootstrap)
                    failure = make_error(error_code::coordinator_not_available,
                        "bootstrap connection is unavailable");
                else
                {
                    auto body = protocol::encode_find_coordinator(
                        transactional_id, find_coordinator_version_, false);
                    auto raw = co_await request_with_cancel(
                        *bootstrap, protocol::api_key::find_coordinator,
                        find_coordinator_version_, body, token);
                    if (!raw)
                        failure = raw.error();
                    else
                    {
                        auto response = protocol::decode_find_coordinator(
                            *raw, find_coordinator_version_);
                        if (!response)
                            co_return std::unexpected(response.error());
                        if (response->error == error_code::none)
                        {
                            transaction_coordinator_id_ =
                                response->coordinator.node_id;
                            if (transaction_coordinator() ||
                                resolve_(response->coordinator))
                                co_return result<void>{};
                            failure = make_error(
                                error_code::coordinator_not_available,
                                "unable to create transaction coordinator connection");
                        }
                        else
                            failure = make_error(
                                response->error,
                                response->error_message.value_or(
                                    "FindCoordinator failed"));
                    }
                }
                transaction_coordinator_id_.reset();
                auto decision = retry_.decide(failure, attempt, deadline);
                if (!decision)
                    co_return std::unexpected(decision.error());
                if (decision->recovery ==
                        kafka_retry_recovery::refresh_metadata ||
                    decision->recovery ==
                        kafka_retry_recovery::rediscover_coordinator)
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

        io_context& context_;
        std::shared_ptr<metadata_cache> metadata_;
        std::function<broker_connection*(std::int32_t)> lookup_;
        std::function<broker_connection*(const broker_endpoint&)> resolve_;
        std::function<broker_connection*()> seed_;
        metadata_refresh_operation refresh_metadata_;
        client_options client_configuration_;
        kafka_request_retry_state_machine retry_;
        compression_registry codecs_;
        std::int16_t version_ = 3;
        std::int16_t init_version_ = 0;
        std::int16_t find_coordinator_version_ = -1;
        std::optional<std::int32_t> transaction_coordinator_id_;
    };
} // namespace

class kafka_client_runtime_state
{
public:
    struct consumer_registration
    {
        std::weak_ptr<detail::managed_consumer_backend> backend;
        std::shared_ptr<task_group> maintenance;
    };

    /**
     * @brief Retires successful inactive consumers without discarding task failures.
     * Shutdown iteration keeps its inventory stable across suspension.
     */
    void retire_consumers() noexcept
    {
        if (closing)
            return;
        std::erase_if(consumers, [](const consumer_registration& registration)
            {
                const auto completion = registration.maintenance->completion_result();
                if (!completion || *completion)
                    return false;
                const auto backend = registration.backend.lock();
                return !backend || backend->cleanup_complete();
            });
    }

    kafka_client_runtime_state(io_context& c, client_options o)
        : ctx(c), options(std::move(o)), metadata(std::make_shared<metadata_cache>()) {}

    auto connect(cancel_token* token) -> task<result<void>>
    {
        if (stopped || closing)
            co_return std::unexpected(make_error(error_code::configuration, "client runtime is stopped"));
        if (options.bootstrap_servers.empty())
            co_return std::unexpected(
                make_error(error_code::configuration, "bootstrap_servers is empty"));
        error last = make_error(error_code::transport,
            "no bootstrap broker accepted the connection");
        for (auto& e : options.bootstrap_servers)
        {
            auto conn = std::make_unique<broker_connection>(
                ctx, broker_endpoint{-1, e.host, e.port, {}}, options);
            for (auto& o : observers)
                conn->add_observer(o);
            result<void> opened;
            if (token)
                opened = co_await conn->connect(*token);
            else
                opened = co_await conn->connect();
            if (stopped)
                co_return std::unexpected(make_error(error_code::configuration, "client runtime is stopped"));
            if (!opened)
            {
                last = opened.error();
                continue;
            }
            auto body = protocol::encode_api_versions();
            auto response = co_await request_with_cancel(
                *conn, protocol::api_key::api_versions, 0, body, token);
            if (stopped)
                co_return std::unexpected(make_error(error_code::configuration, "client runtime is stopped"));
            if (!response)
            {
                last = response.error();
                continue;
            }
            auto parsed = protocol::decode_api_versions(*response, 0);
            if (!parsed)
            {
                last = parsed.error();
                continue;
            }
            versions = std::move(parsed->versions);
            bootstrap = std::move(conn);
            co_return result<void>{};
        }
        co_return std::unexpected(last);
    }

    auto refresh(std::vector<std::string> topics, cancel_token* token)
        -> task<result<void>>
    {
        co_return co_await ensure_metadata(std::move(topics), true, token);
    }

    auto ensure_metadata(std::vector<std::string> topics, bool force,
        cancel_token* token) -> task<result<void>>
    {
        if (stopped || closing)
            co_return std::unexpected(make_error(error_code::configuration, "client runtime is stopped"));
        auto now = std::chrono::steady_clock::now();
        if (!force &&
            last_metadata_refresh_ != std::chrono::steady_clock::time_point{} &&
            now - last_metadata_refresh_ < options.metadata_refresh_interval)
            co_return result<void>{};
        co_await metadata_refresh_mutex_.lock();
        async_lock_guard guard(metadata_refresh_mutex_, std::adopt_lock);
        if (stopped || closing)
            co_return std::unexpected(make_error(error_code::configuration, "client runtime is stopped"));
        now = std::chrono::steady_clock::now();
        if (!force &&
            last_metadata_refresh_ != std::chrono::steady_clock::time_point{} &&
            now - last_metadata_refresh_ < options.metadata_refresh_interval)
            co_return result<void>{};
        if (!bootstrap)
        {
            auto connected = co_await connect(token);
            if (!connected)
                co_return std::unexpected(connected.error());
        }
        auto version = api_version(protocol::api_key::metadata, 0, 7);
        if (version < 0)
            co_return std::unexpected(
                make_error(error_code::unsupported_version,
                    "broker has no compatible non-flexible Metadata version"));
        auto body = protocol::encode_metadata(topics);
        std::vector<broker_connection*> candidates;
        if (bootstrap)
            candidates.push_back(bootstrap.get());
        for (auto& [id, connection] : connections)
            if (connection.get() != bootstrap.get())
                candidates.push_back(connection.get());
        error last =
            make_error(error_code::transport, "no broker returned metadata");
        for (auto* connection : candidates)
        {
            auto response = co_await request_with_cancel(
                *connection, protocol::api_key::metadata, version, body, token);
            if (stopped)
                co_return std::unexpected(make_error(error_code::configuration, "client runtime is stopped"));
            if (!response)
            {
                last = response.error();
                continue;
            }
            auto parsed = protocol::decode_metadata(*response, version);
            if (!parsed)
            {
                last = parsed.error();
                continue;
            }
            for (auto& broker : parsed->brokers)
            {
                auto found = connections.find(broker.node_id);
                if (found == connections.end())
                {
                    auto created =
                        std::make_unique<broker_connection>(ctx, broker, options);
                    for (auto& observer : observers)
                        created->add_observer(observer);
                    connections.emplace(broker.node_id, std::move(created));
                }
                else if (found->second->endpoint().host != broker.host ||
                    found->second->endpoint().port != broker.port)
                {
                    found->second->close();
                    auto replacement =
                        std::make_unique<broker_connection>(ctx, broker, options);
                    for (auto& observer : observers)
                        replacement->add_observer(observer);
                    found->second = std::move(replacement);
                }
            }
            metadata->update(std::move(*parsed));
            last_metadata_refresh_ = std::chrono::steady_clock::now();
            co_return result<void>{};
        }
        if (last.code == error_code::transport)
        {
            bootstrap.reset();
            auto reconnected = co_await connect(token);
            if (reconnected)
            {
                auto response = co_await request_with_cancel(
                    *bootstrap, protocol::api_key::metadata, version, body, token);
                if (stopped)
                    co_return std::unexpected(make_error(error_code::configuration, "client runtime is stopped"));
                if (response)
                {
                    auto parsed = protocol::decode_metadata(*response, version);
                    if (parsed)
                    {
                        for (auto& broker : parsed->brokers)
                            resolve(broker);
                        metadata->update(std::move(*parsed));
                        last_metadata_refresh_ = std::chrono::steady_clock::now();
                        co_return result<void>{};
                    }
                    last = parsed.error();
                }
                else
                    last = response.error();
            }
        }
        co_return std::unexpected(last);
    }

    auto lookup(std::int32_t id) -> broker_connection*
    {
        if (stopped)
            return nullptr;
        auto i = connections.find(id);
        return i == connections.end() ? nullptr : i->second.get();
    }

    auto resolve(const broker_endpoint& endpoint) -> broker_connection*
    {
        if (stopped)
            return nullptr;
        if (auto* existing = lookup(endpoint.node_id))
            return existing;
        auto connection =
            std::make_unique<broker_connection>(ctx, endpoint, options);
        for (auto& observer : observers)
            connection->add_observer(observer);
        auto* result = connection.get();
        connections.emplace(endpoint.node_id, std::move(connection));
        return result;
    }

    auto api_version(protocol::api_key key, std::int16_t minimum,
        std::int16_t maximum) const -> std::int16_t
    {
        for (auto& version : versions)
            if (version.key == key)
            {
                auto lower = std::max(version.minimum, minimum);
                auto upper = std::min(version.maximum, maximum);
                return lower <= upper ? upper : static_cast<std::int16_t>(-1);
            }
        return static_cast<std::int16_t>(-1);
    }

    io_context& ctx;
    bool stopped = false;
    bool closing = false;
    async_mutex shutdown_mutex;
    std::vector<consumer_registration> consumers;
    client_options options;
    std::shared_ptr<metadata_cache> metadata;
    std::unique_ptr<broker_connection> bootstrap;
    std::map<std::int32_t, std::unique_ptr<broker_connection>> connections;
    std::vector<protocol::api_version> versions;
    std::vector<std::weak_ptr<connection_observer>> observers;
    async_mutex metadata_refresh_mutex_;
    std::chrono::steady_clock::time_point last_metadata_refresh_{};
};

class client_facade::impl
{
public:
    impl(io_context& context, client_options options_value)
        : lifetime(std::make_shared<kafka_client_runtime_state>(
              context, std::move(options_value))),
          ctx(lifetime->ctx),
          options(lifetime->options),
          metadata(lifetime->metadata),
          bootstrap(lifetime->bootstrap),
          connections(lifetime->connections),
          versions(lifetime->versions),
          observers(lifetime->observers) {}

    auto connect(cancel_token* token) -> task<result<void>>
    {
        co_return co_await lifetime->connect(token);
    }

    auto refresh(std::vector<std::string> topics, cancel_token* token)
        -> task<result<void>>
    {
        co_return co_await lifetime->refresh(std::move(topics), token);
    }

    auto lookup(std::int32_t id) -> broker_connection*
    {
        return lifetime->lookup(id);
    }

    auto resolve(const broker_endpoint& endpoint) -> broker_connection*
    {
        return lifetime->resolve(endpoint);
    }

    auto api_version(protocol::api_key key, std::int16_t minimum,
        std::int16_t maximum) const -> std::int16_t
    {
        return lifetime->api_version(key, minimum, maximum);
    }

    std::shared_ptr<kafka_client_runtime_state> lifetime;
    io_context& ctx;
    client_options& options;
    std::shared_ptr<metadata_cache>& metadata;
    std::unique_ptr<broker_connection>& bootstrap;
    std::map<std::int32_t, std::unique_ptr<broker_connection>>& connections;
    std::vector<protocol::api_version>& versions;
    std::vector<std::weak_ptr<connection_observer>>& observers;
};

client_facade::client_facade(io_context& context, client_options options)
    : impl_(std::make_unique<impl>(context, std::move(options))) {}

client_facade::~client_facade() = default;
client_facade::client_facade(client_facade&&) noexcept = default;
auto client_facade::operator=(client_facade&&) noexcept
    -> client_facade& = default;

auto client_facade::connect(cancel_token* token) -> task<result<void>>
{
    if (impl_->lifetime->closing && !impl_->lifetime->stopped)
        co_return std::unexpected(make_error(error_code::configuration, "client shutdown is incomplete"));
    if (impl_->lifetime->stopped)
    {
        auto replacement = std::make_unique<impl>(impl_->ctx, impl_->options);
        replacement->observers = impl_->observers;
        impl_ = std::move(replacement);
    }
    auto runtime = impl_->lifetime;
    co_return co_await runtime->connect(token);
}

auto client_facade::refresh_metadata(std::vector<std::string> topics,
    cancel_token* token)
    -> task<result<void>>
{
    auto runtime = impl_->lifetime;
    co_return co_await runtime->refresh(std::move(topics), token);
}

auto client_facade::metadata() const -> std::shared_ptr<metadata_cache>
{
    return impl_->metadata;
}

auto client_facade::api_versions() const
    -> std::span<const protocol::api_version>
{
    return impl_->versions;
}

auto client_facade::make_producer(producer_options options,
    std::unique_ptr<partitioner> strategy)
    -> result<producer>
{
    if (impl_->lifetime->closing || impl_->lifetime->stopped || impl_->connections.empty())
        return std::unexpected(
            make_error(error_code::configuration,
                "refresh metadata before creating a producer"));
    auto runtime = impl_->lifetime;
    auto lookup = [runtime](std::int32_t id)
    {
        return runtime->lookup(id);
    };
    auto resolve = [runtime](const broker_endpoint& endpoint)
    {
        return runtime->resolve(endpoint);
    };
    auto seed = [runtime]()
    {
        return runtime->stopped ? nullptr : runtime->bootstrap.get();
    };
    metadata_refresh_operation refresh =
        [runtime](std::vector<std::string> topics, bool force,
            cancel_token* token) -> task<result<void>>
    {
        co_return co_await runtime->ensure_metadata(std::move(topics), force,
            token);
    };
    return producer(
        std::make_shared<facade_producer_backend>(
            runtime->ctx, runtime->metadata, std::move(lookup),
            std::move(resolve), std::move(seed), std::move(refresh),
            runtime->options,
            compression_registry{},
            runtime->api_version(protocol::api_key::produce, 3, 7),
            runtime->api_version(protocol::api_key::init_producer_id, 0, 1),
            runtime->api_version(protocol::api_key::find_coordinator, 1, 2)),
        std::move(options), std::move(strategy));
}

auto client_facade::make_consumer(consumer_options options)
    -> result<consumer>
{
    if (impl_->lifetime->closing || impl_->lifetime->stopped || impl_->connections.empty())
        return std::unexpected(
            make_error(error_code::configuration,
                "refresh metadata before creating a consumer"));
    auto runtime = impl_->lifetime;
    auto lookup = [runtime](std::int32_t id)
    {
        return runtime->lookup(id);
    };
    auto make_coordinator_connection = [runtime](const broker_endpoint& endpoint)
    {
        if (runtime->stopped)
            return std::unique_ptr<broker_connection>{};
        auto connection = std::make_unique<broker_connection>(
            runtime->ctx, endpoint, runtime->options);
        for (auto& observer : runtime->observers)
            connection->add_observer(observer);
        return connection;
    };
    auto seed = [runtime]()
    {
        return runtime->stopped ? nullptr : runtime->bootstrap.get();
    };
    metadata_refresh_operation group_refresh =
        [runtime](std::vector<std::string> topics, bool force,
            cancel_token* token) -> task<result<void>>
    {
        co_return co_await runtime->ensure_metadata(std::move(topics), force,
            token);
    };
    metadata_refresh_operation consumer_refresh = group_refresh;
    detail::consumer_group_api_versions_wire versions{
        runtime->api_version(protocol::api_key::find_coordinator, 0, 2),
        runtime->api_version(protocol::api_key::join_group, 0, 5),
        runtime->api_version(protocol::api_key::sync_group, 0, 3),
        runtime->api_version(protocol::api_key::heartbeat, 0, 3),
        runtime->api_version(protocol::api_key::leave_group, 0, 3),
        runtime->api_version(protocol::api_key::offset_fetch, 1, 5),
        runtime->api_version(protocol::api_key::offset_commit, 2, 7),
        runtime->api_version(protocol::api_key::fetch, 4, 11),
        runtime->api_version(protocol::api_key::list_offsets, 0, 5)};
    auto backend = detail::make_managed_consumer_backend(
        runtime->ctx, runtime->metadata, std::move(make_coordinator_connection),
        std::move(seed), std::move(group_refresh), std::move(consumer_refresh),
        runtime->options, options, versions);
    backend->set_broker_lookup(std::move(lookup));
    auto value = consumer(backend, std::move(options));
    auto maintenance = std::make_shared<task_group>(runtime->ctx);
    runtime->retire_consumers();
    runtime->consumers.push_back({backend, maintenance});
    if (!backend->start_background_maintenance(runtime->ctx, std::move(maintenance)))
        return std::unexpected(make_error(error_code::configuration, "could not start consumer maintenance"));
    return value;
}

void client_facade::add_connection_observer(
    std::weak_ptr<connection_observer> observer)
{
    auto runtime = impl_->lifetime;
    runtime->observers.push_back(observer);
    if (runtime->bootstrap)
        runtime->bootstrap->add_observer(observer);
    for (auto& [id, connection] : runtime->connections)
        connection->add_observer(observer);
}

void client_facade::close() noexcept
{
    auto runtime = impl_->lifetime;
    runtime->stopped = true;
    runtime->closing = true;
    for (auto& registration : runtime->consumers)
    {
        if (auto backend = registration.backend.lock())
            backend->request_stop();
        registration.maintenance->cancel();
    }
    if (runtime->bootstrap)
        runtime->bootstrap->close();
    for (auto& [id, connection] : runtime->connections)
        connection->close();
}

auto client_facade::async_close(cancel_token* token) -> task<result<void>>
{
    auto runtime = impl_->lifetime;
    runtime->closing = true;
    co_await runtime->shutdown_mutex.lock();
    async_lock_guard guard{runtime->shutdown_mutex, std::adopt_lock};
    for (auto& registration : runtime->consumers)
    {
        if (auto backend = registration.backend.lock())
            backend->request_stop();
        registration.maintenance->cancel();
    }
    std::optional<error> failure;
    bool cleanup_pending = false;
    for (auto& registration : runtime->consumers)
    {
        auto joined = co_await registration.maintenance->join();
        if (!joined && !failure)
            failure = make_error(error_code::transport, "consumer maintenance failed");
        if (auto backend = registration.backend.lock())
        {
            auto cleaned = co_await backend->close(token);
            if (!cleaned && !failure)
                failure = std::move(cleaned.error());
            cleanup_pending = cleanup_pending || !backend->cleanup_complete();
        }
    }
    if (failure && cleanup_pending)
        co_return std::unexpected(std::move(*failure));
    runtime->stopped = true;
    if (runtime->bootstrap)
        runtime->bootstrap->close();
    for (auto& [id, connection] : runtime->connections)
        connection->close();
    runtime->consumers.clear();
    if (failure)
        co_return std::unexpected(std::move(*failure));
    co_return result<void>{};
}

auto client_facade::requires_async_close() const noexcept -> bool
{
    impl_->lifetime->retire_consumers();
    return !impl_->lifetime->consumers.empty();
}

auto client_facade::background_error() const noexcept -> std::error_code
{
    for (const auto& registration : impl_->lifetime->consumers)
    {
        const auto completion = registration.maintenance->completion_result();
        if (completion && *completion)
            return *completion;
    }
    return {};
}

auto client_facade::restart_failed_maintenance() -> std::expected<void, std::error_code>
{
    auto runtime = impl_->lifetime;
    if (runtime->closing || runtime->stopped)
        return std::unexpected(std::make_error_code(std::errc::operation_canceled));
    for (auto& registration : runtime->consumers)
    {
        const auto completion = registration.maintenance->completion_result();
        if (!completion || !*completion)
            continue;
        auto backend = registration.backend.lock();
        if (!backend || !backend->maintenance_restart_allowed())
            return std::unexpected(*completion);
        const auto previous = registration.maintenance;
        try
        {
            auto replacement = std::make_shared<task_group>(runtime->ctx);
            registration.maintenance = replacement;
            if (!backend->start_background_maintenance(runtime->ctx, std::move(replacement)))
                return std::unexpected(std::make_error_code(std::errc::io_error));
        }
        catch (const std::bad_alloc&)
        {
            registration.maintenance = previous;
            return std::unexpected(std::make_error_code(std::errc::not_enough_memory));
        }
        catch (...)
        {
            registration.maintenance = previous;
            return std::unexpected(std::make_error_code(std::errc::io_error));
        }
    }
    return {};
}
} // namespace cnetmod::kafka
