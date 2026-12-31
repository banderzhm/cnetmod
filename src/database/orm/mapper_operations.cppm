export module cnetmod.orm.mapper_operations;

import std;
import cnetmod.orm.database_backend;
import cnetmod.orm.sql_query_data;
import cnetmod.orm.sql_parameters;
import cnetmod.orm.sql_statement_formatting;
import cnetmod.orm.sql_dialect;
import cnetmod.orm.model_metadata;
import cnetmod.orm.result_mapper;
import cnetmod.orm.repository_contract;
import cnetmod.orm.query_wrapper;
import cnetmod.orm.interceptor_chain;
import cnetmod.orm.automatic_interceptors;
import cnetmod.orm.automatic_field_fill;
import cnetmod.coro.task;
import cnetmod.coro.cancel;
import cnetmod.instrumentation.tracing;
import cnetmod.instrumentation.operation_scope;
import cnetmod.instrumentation.operation_result;
import cnetmod.instrumentation.error;

export namespace cnetmod::orm {

namespace detail {
    struct mapper_session_access;
}

/**
 * @brief Internal model-operation engine used by typed Mappers.
 *
 * This implementation owns model metadata, SQL generation, typed mapping,
 * batching and model policies. `database_session` privately stores it so the
 * public Session contract remains limited to raw execution and transactions.
 * Application code reaches these operations only through `mapper<T>` and
 * `repository<T>`.
 */
namespace detail {

    template <asynchronous_database_client Client,
        class ResultAdapter = default_database_result_adapter>
    class mapper_operations
    {
        friend struct detail::mapper_session_access;

    public:
        template <Model T>
        class cursor
        {
        public:
            cursor(mapper_operations& owner, query_wrapper<T> query,
                cursor_options options)
                : owner_(&owner), query_(std::move(query)), options_(options)
            {
            }

            /**
             * @brief Fetches the next bounded batch, returning an empty batch at EOF.
             */
            auto next() -> task<model_result<T>>
            {
                model_result<T> result;
                if (!owner_ || exhausted_ || offset_ >= options_.max_rows)
                {
                    exhausted_ = true;
                    co_return result;
                }
                if (options_.deadline && std::chrono::steady_clock::now() >= *options_.deadline)
                {
                    result.error_msg = "cursor deadline exceeded";
                    result.framework_error = std::make_error_code(
                        std::errc::timed_out);
                    co_return result;
                }
                auto bounded = query_;
                bounded.limit(static_cast<std::int64_t>(std::min(
                                  options_.batch_size, options_.max_rows - offset_)))
                    .offset(static_cast<std::int64_t>(offset_));
                result = co_await owner_->template find<T>(bounded);
                if (result.is_err())
                    co_return result;
                offset_ += result.data.size();
                if (result.data.empty() || result.data.size() < options_.batch_size)
                    exhausted_ = true;
                co_return result;
            }

            /**
             * @brief Fetches the next batch and observes a cooperative cancellation token.
             */
            auto next(cancel_token& cancellation) -> task<model_result<T>>
            {
                if (cancellation.is_cancelled())
                {
                    model_result<T> result;
                    result.error_msg = "cursor cancelled";
                    result.framework_error = std::make_error_code(
                        std::errc::operation_canceled);
                    co_return result;
                }
                co_return co_await next();
            }

            [[nodiscard]] auto done() const noexcept -> bool
            {
                return exhausted_;
            }

        private:
            mapper_operations* owner_;
            query_wrapper<T> query_;
            cursor_options options_;
            std::size_t offset_{};
            bool exhausted_{};
        };

        explicit mapper_operations(Client& client,
            sql_dialect dialect = sql_dialect::mysql,
            std::shared_ptr<const interceptor_chain> interceptors = {}) noexcept
            : client_(&client), dialect_(dialect), dialect_config_(get_dialect_config(dialect)), interceptors_(std::move(interceptors))
        {
        }

        /**
         * @brief Creates a session pinned to one routed physical table.
         *
         * Model metadata remains unchanged. Every typed CRUD statement generated
         * by this session uses the supplied physical table, while raw SQL methods
         * keep their original behavior.
         */
        mapper_operations(Client& client, std::string physical_table,
            sql_dialect dialect = sql_dialect::mysql,
            std::shared_ptr<const interceptor_chain> interceptors = {})
            : client_(&client), dialect_(dialect), dialect_config_(get_dialect_config(dialect)), physical_table_(std::move(physical_table)), interceptors_(std::move(interceptors))
        {
        }

        [[nodiscard]] auto underlying() noexcept -> Client&
        {
            return *client_;
        }

        auto query(std::string_view sql) -> task<query_result>
        {
            auto statement = prepare_statement(std::string{sql}, {},
                classify_operation(sql));
            if (!statement)
            {
                query_result rejected;
                rejected.error_msg = statement.error();
                co_return rejected;
            }
            if (statement->args.empty())
            {
                interceptor_chain::observation scope;
                if (interceptors_) interceptors_->observe(*statement, scope);
                co_return adapt(co_await client_->query(statement->query));
            }
            co_return co_await execute_prepared(std::move(*statement));
        }

        auto execute(std::string_view sql) -> task<query_result>
        {
            auto statement = prepare_statement(std::string{sql}, {},
                classify_operation(sql));
            if (!statement)
            {
                query_result rejected;
                rejected.error_msg = statement.error();
                co_return rejected;
            }
            if (statement->args.empty())
            {
                interceptor_chain::observation scope;
                if (interceptors_) interceptors_->observe(*statement, scope);
                co_return adapt(co_await client_->execute(statement->query));
            }
            co_return co_await execute_prepared(std::move(*statement));
        }

        auto execute(parameterized_query query) -> task<query_result>
        {
            co_return co_await execute(std::move(query), {});
        }

        auto execute(parameterized_query query,
            statement_interceptor_options interceptor_options)
            -> task<query_result>
        {
            // Every protocol adapter accepts the ORM's common parameter object.
            // PostgreSQL sends it as a bound extended query; MySQL renders it with
            // its connection charset/escaping rules before COM_QUERY.  Keeping
            // that conversion at the protocol edge avoids both SQL interpolation
            // in repositories and dialect-specific client knowledge here.
            const auto operation = classify_operation(query.query);
            auto statement = prepare_statement(std::move(query.query),
                std::move(query.args), operation, interceptor_options);
            if (!statement)
            {
                query_result rejected;
                rejected.error_msg = statement.error();
                co_return rejected;
            }
            co_return co_await execute_prepared(std::move(*statement));
        }

        [[nodiscard]] auto dialect() const noexcept -> sql_dialect
        {
            return dialect_;
        }

    private:
        /**
         * @brief Builds an intercepted SELECT statement without executing it.
         *
         * Protocol-specific streaming adapters use this boundary to share routed
         * table names, dialect placeholders and the session interceptor chain. The
         * returned object owns both SQL text and bind values across suspension.
         */
        template <Model T>
        auto prepare_select(const query_wrapper<T>& query) const
            -> std::expected<parameterized_query, std::string>
        {
            auto [sql, parameters] = query.build_select_sql(
                table_name<T>(), dialect_config_);
            return prepare_statement(std::move(sql), std::move(parameters),
                sql_operation::query);
        }

        /**
         * @brief Opens a stateful cursor over a typed query.
         */
        template <Model T>
        auto open_cursor(query_wrapper<T> query = {}, cursor_options options = {})
            -> cursor<T>
        {
            options.batch_size = std::max<std::size_t>(1, options.batch_size);
            return cursor<T>{*this, std::move(query), options};
        }

        /**
         * @brief Installs the standard tenant, logical-delete and SQL-safety chain.
         *
         * Installation is explicit so low-level sessions retain their historical
         * behavior. Application repositories and gateways can call this once at
         * composition time; all subsequent typed and raw operations share the
         * same frozen chain. Model-stage field filling and optimistic locking are
         * installed from the same options so disabling a policy is effective for
         * every operation performed by this session.
         */
        template <Model T>
        auto enable_automatic_interceptors(automatic_interceptor_options options = {})
            -> std::expected<void, std::string>
        {
            options.dialect = dialect_;
            options.mapped_table = std::string{table_name<T>()};
            auto chain = make_automatic_interceptor_chain<T>(options);
            if (!chain)
                return std::unexpected(chain.error());
            interceptors_ = *chain;
            field_fill_enabled_ = options.field_fill;
            optimistic_lock_enabled_ = options.optimistic_lock;
            scoped_keys_immutable_ = options.tenant_scope_required ||
                static_cast<bool>(options.tenant);
            return {};
        }

        /**
         * @brief Installs the standard chain, reusing a caller-owned cache slot.
         *
         * Repositories own one slot per policy set. The first operation builds
         * the chain for this session's dialect; later operations reuse the
         * frozen chain instead of rebuilding tenant, logical-delete, SQL-safety
         * and data-permission policies on every statement (Flyweight).
         */
        template <Model T>
        auto enable_automatic_interceptors(automatic_interceptor_options options,
            interceptor_chain_cache& cache)
            -> std::expected<void, std::string>
        {
            auto chain = cache.load();
            if (!chain)
            {
                auto flags = options;
                flags.dialect = dialect_;
                flags.mapped_table = std::string{table_name<T>()};
                auto built = make_automatic_interceptor_chain<T>(flags);
                if (!built)
                    return std::unexpected(built.error());
                chain = cache.publish(std::move(*built));
            }
            interceptors_ = std::move(chain);
            field_fill_enabled_ = options.field_fill;
            optimistic_lock_enabled_ = options.optimistic_lock;
            scoped_keys_immutable_ = options.tenant_scope_required ||
                static_cast<bool>(options.tenant);
            return {};
        }

    public:
        // Long-lived units of work need an explicit lifecycle because their
        // repositories may suspend between individual commands. Keep the dialect
        // specific statements inside the ORM boundary rather than duplicating
        // them in every primary-store adapter.
        auto begin_transaction(std::optional<isolation_level> isolation = std::nullopt)
            -> task<std::expected<void, std::string>>
        {
            auto started = co_await begin_expected_transaction(isolation);
            if (started.is_err())
                co_return std::unexpected(std::move(started.error_msg));
            co_return std::expected<void, std::string>{};
        }

        auto commit_transaction() -> task<std::expected<void, std::string>>
        {
            auto committed = co_await execute("COMMIT");
            if (committed.is_err())
                co_return std::unexpected(transaction_phase_error("commit", committed));
            co_return std::expected<void, std::string>{};
        }

        auto rollback_transaction() -> task<std::expected<void, std::string>>
        {
            auto rolled_back = co_await execute("ROLLBACK");
            if (rolled_back.is_err())
                co_return std::unexpected(transaction_phase_error("rollback", rolled_back));
            co_return std::expected<void, std::string>{};
        }

    private:
        // Model mapping and CRUD are private implementation hooks. The public
        // The public typed surface is cnetmod::orm::mapper<T>. This internal
        // implementation owns model SQL generation while database_session exposes
        // only protocol-neutral execution and transaction operations.

        template <Model T> auto find_all() -> task<model_result<T>>
        {
            co_return co_await find(query_wrapper<T>{});
        }

        template <Model T> auto find_by_id(param_value id) -> task<model_result<T>>
        {
            const auto& meta = model_traits<T>::meta();
            const auto* primary_key = meta.pk();
            if (!primary_key)
                co_return failure<T>("model has no primary key");

            query_wrapper<T> query;
            query.eq(runtime_column{primary_key->col.column_name}, id);
            co_return co_await find_one(query, single_result_policy::first);
        }

        template <Model T>
        auto find_one_by(std::string_view column, param_value value) -> task<model_result<T>>
        {
            const auto& meta = model_traits<T>::meta();
            const auto* field = meta.find_column(column);
            if (!field)
                co_return failure<T>(std::format("model '{}' has no mapped column '{}'",
                    meta.table_name, column));

            query_wrapper<T> query;
            query.eq(runtime_column{field->col.column_name}, value);
            co_return co_await find_one(query);
        }

        /**
         * @brief Finds one model while enforcing an explicit cardinality policy.
         *
         * The strict policy requests at most two rows, which detects ambiguous
         * results without materializing the entire result set. Database diagnostics
         * are preserved unchanged. An ambiguity is reported through
         * `framework_error` and never masquerades as an empty result.
         */
        template <Model T>
        auto find_one(const query_wrapper<T>& query,
            single_result_policy policy = single_result_policy::require_unique)
            -> task<model_result<T>>
        {
            auto bounded = query;
            bounded.limit(policy == single_result_policy::require_unique ? 2 : 1);
            auto result = co_await find(bounded);
            if (result.is_err())
                co_return result;

            if (policy == single_result_policy::require_unique && result.data.size() > 1)
            {
                result.data.clear();
                result.error_msg = "single-row query matched more than one row";
                result.framework_error = std::make_error_code(std::errc::result_out_of_range);
            }
            co_return result;
        }

        /**
         * @brief Finds the first matching model without asserting uniqueness.
         */
        template <Model T>
        auto find_first(const query_wrapper<T>& query) -> task<model_result<T>>
        {
            co_return co_await find_one(query, single_result_policy::first);
        }

        /**
         * @brief Consumes rows in bounded pages with cooperative backpressure.
         *
         * The next page is not requested until the handler completes, keeping
         * memory bounded for clients without a wire-level cursor.
         */
        template <Model T>
        auto for_each(const query_wrapper<T>& query,
            std::function<task<std::expected<void, std::string>>(const T&)> handler,
            stream_options options = {}) -> task<std::expected<void, std::string>>
        {
            if (!handler || options.batch_size == 0)
                co_return std::unexpected("stream handler and batch_size are required");
            std::size_t offset = 0;
            std::size_t delivered = 0;
            while (delivered < options.max_rows)
            {
                if (options.deadline && std::chrono::steady_clock::now() >= *options.deadline)
                    co_return std::unexpected("row stream deadline exceeded");
                auto page_query = query;
                const auto remaining = options.max_rows - delivered;
                page_query.limit(static_cast<std::int64_t>(
                    std::min(options.batch_size, remaining)));
                page_query.offset(static_cast<std::int64_t>(offset));
                auto page_result = co_await find(page_query);
                if (page_result.is_err())
                    co_return std::unexpected(page_result.error_msg);
                if (page_result.data.empty())
                    break;
                for (const auto& row : page_result.data)
                {
                    if (options.deadline && std::chrono::steady_clock::now() >= *options.deadline)
                        co_return std::unexpected("row stream deadline exceeded");
                    auto handled = co_await handler(row);
                    if (!handled)
                        co_return handled;
                    ++delivered;
                    if (delivered >= options.max_rows)
                        break;
                }
                offset += page_result.data.size();
                if (page_result.data.size() < options.batch_size)
                    break;
            }
            co_return std::expected<void, std::string>{};
        }

        /**
         * @brief Streams dynamic projection maps in bounded pages.
         */
        template <Model T>
        auto for_each_map(const query_wrapper<T>& query,
            std::function<task<std::expected<void, std::string>>(
                const projection_row&)>
                handler,
            stream_options options = {}) -> task<std::expected<void, std::string>>
        {
            if (!handler || options.batch_size == 0)
                co_return std::unexpected("projection handler and batch_size are required");
            std::size_t offset{};
            std::size_t delivered{};
            while (delivered < options.max_rows)
            {
                if (options.deadline &&
                    std::chrono::steady_clock::now() >= *options.deadline)
                    co_return std::unexpected("projection stream deadline exceeded");
                auto page_query = query;
                const auto remaining = options.max_rows - delivered;
                page_query.limit(static_cast<std::int64_t>(
                    std::min(options.batch_size, remaining)));
                page_query.offset(static_cast<std::int64_t>(offset));
                auto page = co_await select_maps(page_query);
                if (page.is_err())
                    co_return std::unexpected(page.error_msg);
                if (page.data.empty())
                    break;
                for (const auto& row : page.data)
                {
                    if (options.deadline &&
                        std::chrono::steady_clock::now() >= *options.deadline)
                        co_return std::unexpected("projection stream deadline exceeded");
                    auto handled = co_await handler(row);
                    if (!handled)
                        co_return handled;
                    if (++delivered >= options.max_rows)
                        break;
                }
                offset += page.data.size();
                if (page.data.size() < options.batch_size)
                    break;
            }
            co_return std::expected<void, std::string>{};
        }

        /**
         * @brief Streams dynamic projection maps with cooperative cancellation.
         */
        template <Model T>
        auto for_each_map(const query_wrapper<T>& query,
            std::function<task<std::expected<void, std::string>>(
                const projection_row&)>
                handler,
            stream_options options, cancel_token& cancellation)
            -> task<std::expected<void, std::string>>
        {
            if (!handler || options.batch_size == 0)
                co_return std::unexpected("projection handler and batch_size are required");
            std::size_t offset{};
            std::size_t delivered{};
            while (delivered < options.max_rows)
            {
                if (cancellation.is_cancelled())
                    co_return std::unexpected("projection stream cancelled");
                if (options.deadline &&
                    std::chrono::steady_clock::now() >= *options.deadline)
                    co_return std::unexpected("projection stream deadline exceeded");
                auto page_query = query;
                const auto remaining = options.max_rows - delivered;
                page_query.limit(static_cast<std::int64_t>(
                    std::min(options.batch_size, remaining)));
                page_query.offset(static_cast<std::int64_t>(offset));
                auto page = co_await select_maps(page_query);
                if (page.is_err())
                    co_return std::unexpected(page.error_msg);
                if (page.data.empty())
                    break;
                for (const auto& row : page.data)
                {
                    if (cancellation.is_cancelled())
                        co_return std::unexpected("projection stream cancelled");
                    if (options.deadline &&
                        std::chrono::steady_clock::now() >= *options.deadline)
                        co_return std::unexpected("projection stream deadline exceeded");
                    auto handled = co_await handler(row);
                    if (!handled)
                        co_return handled;
                    if (++delivered >= options.max_rows)
                        break;
                }
                offset += page.data.size();
                if (page.data.size() < options.batch_size)
                    break;
            }
            co_return std::expected<void, std::string>{};
        }

        /**
         * @brief Cancellable overload of the bounded row stream.
         */
        template <Model T>
        auto for_each(const query_wrapper<T>& query,
            std::function<task<std::expected<void, std::string>>(const T&)> handler,
            stream_options options, cancel_token& cancellation)
            -> task<std::expected<void, std::string>>
        {
            if (!handler || options.batch_size == 0)
                co_return std::unexpected("stream handler and batch_size are required");
            std::size_t offset = 0;
            std::size_t delivered = 0;
            while (delivered < options.max_rows)
            {
                if (cancellation.is_cancelled())
                    co_return std::unexpected("row stream cancelled");
                if (options.deadline && std::chrono::steady_clock::now() >= *options.deadline)
                    co_return std::unexpected("row stream deadline exceeded");
                auto page_query = query;
                const auto remaining = options.max_rows - delivered;
                page_query.limit(static_cast<std::int64_t>(
                    std::min(options.batch_size, remaining)));
                page_query.offset(static_cast<std::int64_t>(offset));
                auto page_result = co_await find(page_query);
                if (page_result.is_err())
                    co_return std::unexpected(page_result.error_msg);
                if (page_result.data.empty())
                    break;
                for (const auto& row : page_result.data)
                {
                    if (cancellation.is_cancelled())
                        co_return std::unexpected("row stream cancelled");
                    if (options.deadline && std::chrono::steady_clock::now() >= *options.deadline)
                        co_return std::unexpected("row stream deadline exceeded");
                    auto handled = co_await handler(row);
                    if (!handled)
                        co_return handled;
                    ++delivered;
                    if (delivered >= options.max_rows)
                        break;
                }
                offset += page_result.data.size();
                if (page_result.data.size() < options.batch_size)
                    break;
            }
            co_return std::expected<void, std::string>{};
        }

        /**
         * @brief Finds models whose primary keys occur in @p ids.
         */
        template <Model T, typename Id>
        auto find_by_ids(std::span<const Id> ids) -> task<model_result<T>>
        {
            if (ids.empty())
                co_return model_result<T>{};

            const auto* primary_key = model_traits<T>::meta().pk();
            if (!primary_key)
                co_return failure<T>("model has no primary key");

            query_wrapper<T> query;
            query.in(runtime_column{primary_key->col.column_name},
                normalize_values(ids));
            co_return co_await find(query);
        }

        /**
         * @brief Finds models matching a set of mapped column equalities.
         *
         * Unknown columns are rejected before I/O. Null values use `IS NULL`.
         */
        template <Model T>
        auto find_by_map(std::span<const std::pair<std::string, param_value>> values)
            -> task<model_result<T>>
        {
            if (auto error = validate_columns<T>(values))
                co_return failure<T>(*error, std::make_error_code(std::errc::invalid_argument));

            query_wrapper<T> query;
            query.all_eq(values);
            co_return co_await find(query);
        }

        /**
         * @brief Tests whether at least one row matches while preserving errors.
         */
        template <Model T>
        auto exists(const query_wrapper<T>& query) -> task<model_result<bool>>
        {
            auto found = co_await find_first(query);
            model_result<bool> result;
            result.affected_rows = found.affected_rows;
            result.last_insert_id = found.last_insert_id;
            result.error_msg = std::move(found.error_msg);
            result.sql_state = std::move(found.sql_state);
            result.error_code = found.error_code;
            result.framework_error = found.framework_error;
            if (result.ok())
                result.data.push_back(!found.data.empty());
            co_return result;
        }

        /**
         * @brief Executes a projection and returns each row as a named field map.
         */
        template <Model T>
        auto select_maps(const query_wrapper<T>& query) -> task<model_result<projection_row>>
        {
            auto [sql, parameters] = query.build_select_sql(table_name<T>(), dialect_config_);
            auto raw = co_await execute_bound(std::move(sql), std::move(parameters));
            co_return map_projection_rows(std::move(raw));
        }

        /**
         * @brief Returns the first projected column from every matching row.
         */
        template <Model T>
        auto select_objects(const query_wrapper<T>& query) -> task<model_result<field_value>>
        {
            auto [sql, parameters] = query.build_select_sql(table_name<T>(), dialect_config_);
            auto raw = co_await execute_bound(std::move(sql), std::move(parameters));
            auto result = diagnostics<field_value>(raw);
            if (result.is_err())
                co_return result;

            result.data.reserve(raw.rows.size());
            for (auto& row : raw.rows)
                if (!row.empty())
                    result.data.push_back(std::move(row.front()));
            co_return result;
        }

        /**
         * @brief Executes a projection page while retaining count/select failures.
         */
        template <Model T>
        auto page_maps(std::size_t page, std::size_t page_size,
            const query_wrapper<T>& query = {}) -> task<page_result<projection_row>>
        {
            page_result<projection_row> result;
            result.page = std::max<std::size_t>(1, page);
            result.page_size = std::max<std::size_t>(1, page_size);

            auto [count_sql, count_parameters] = query.build_count_sql(
                table_name<T>(), dialect_config_);
            auto count_result = co_await execute_bound(
                std::move(count_sql), std::move(count_parameters));
            result.records = diagnostics<projection_row>(count_result);
            if (result.records.is_err())
                co_return result;
            if (!count_result.rows.empty() && !count_result.rows.front().empty())
            {
                const auto& value = count_result.rows.front().front();
                if (value.is_uint64())
                    result.total = static_cast<std::size_t>(value.get_uint64());
                else if (value.is_int64() && value.get_int64() >= 0)
                    result.total = static_cast<std::size_t>(value.get_int64());
                else
                {
                    result.records = failure<projection_row>(
                        "count query returned a non-integral value",
                        std::make_error_code(std::errc::illegal_byte_sequence));
                    co_return result;
                }
            }

            result.total_pages = result.total == 0
                ? 0
                : (result.total + result.page_size - 1) / result.page_size;
            if (result.total == 0 || result.page > result.total_pages)
                co_return result;

            auto bounded = query;
            bounded.limit(static_cast<std::int64_t>(result.page_size))
                .offset(static_cast<std::int64_t>((result.page - 1) * result.page_size));
            result.records = co_await select_maps(bounded);
            co_return result;
        }

        /**
         * @brief Executes a typed model page with count and query diagnostics.
         */
        template <Model T>
        auto page(std::size_t page, std::size_t page_size,
            const query_wrapper<T>& query = {}) -> task<page_result<T>>
        {
            page_result<T> result;
            result.page = std::max<std::size_t>(1, page);
            result.page_size = std::max<std::size_t>(1, page_size);

            auto [count_sql, count_parameters] = query.build_count_sql(
                table_name<T>(), dialect_config_);
            auto count_result = co_await execute_bound(
                std::move(count_sql), std::move(count_parameters));
            result.records = diagnostics<T>(count_result);
            if (result.records.is_err())
                co_return result;
            if (!count_result.rows.empty() && !count_result.rows.front().empty())
            {
                const auto& value = count_result.rows.front().front();
                if (value.is_uint64())
                    result.total = static_cast<std::size_t>(value.get_uint64());
                else if (value.is_int64() && value.get_int64() >= 0)
                    result.total = static_cast<std::size_t>(value.get_int64());
                else
                {
                    result.records = failure<T>(
                        "count query returned a non-integral value",
                        std::make_error_code(std::errc::illegal_byte_sequence));
                    co_return result;
                }
            }

            result.total_pages = result.total == 0
                ? 0
                : (result.total + result.page_size - 1) / result.page_size;
            if (result.total == 0 || result.page > result.total_pages)
                co_return result;

            auto bounded = query;
            bounded.limit(static_cast<std::int64_t>(result.page_size))
                .offset(static_cast<std::int64_t>((result.page - 1) * result.page_size));
            result.records = co_await find(bounded);
            co_return result;
        }

        template <Model T> auto insert(T& model) -> task<model_result<T>>
        {
            if (dialect_ == sql_dialect::clickhouse)
                if (const auto* pk = model_traits<T>::meta().pk(); pk && pk->col.is_auto())
                    co_return failure<T>("ClickHouse requires an application-generated primary key", std::make_error_code(std::errc::operation_not_supported));
            if (field_fill_enabled_)
                global_auto_fill_interceptor().template fill_insert_fields<T>(model);
            const auto& meta = model_traits<T>::meta();
            const auto fields = meta.insertable_fields();
            if (fields.empty())
                co_return failure<T>("model has no insertable fields");

            std::string sql = "INSERT INTO ";
            sql += quote_identifier(table_name<T>(), dialect_config_);
            sql += " (";
            std::vector<param_value> parameters;
            parameters.reserve(fields.size());
            for (std::size_t index = 0; index < fields.size(); ++index)
            {
                if (index != 0)
                    sql += ", ";
                sql += quote_identifier(fields[index]->col.column_name, dialect_config_);
                parameters.push_back(fields[index]->getter(model));
            }
            sql += ") VALUES (";
            for (std::size_t index = 0; index < fields.size(); ++index)
            {
                if (index != 0)
                    sql += ", ";
                sql += make_placeholder(static_cast<int>(index + 1), dialect_config_);
            }
            sql += ")";
            if (dialect_config_.supports_returning)
                sql += " RETURNING *";

            auto result = map<T>(co_await execute_bound(std::move(sql), std::move(parameters)));
            if (result.is_err())
                co_return result;
            if (!result.data.empty())
            {
                model = result.data.front();
            }
            else
            {
                fill_insert_id<T>(model, result.last_insert_id);
                result.data.push_back(model);
            }
            co_return result;
        }

        /**
         * @brief Inserts or updates a model using the database native upsert form.
         *
         * MySQL uses `ON DUPLICATE KEY UPDATE`; PostgreSQL uses `ON CONFLICT`.
         * Values remain bound parameters and database diagnostics are preserved.
         */
        template <Model T> auto upsert(T& model) -> task<model_result<T>>
        {
            if (dialect_ == sql_dialect::clickhouse)
                co_return failure<T>("ClickHouse does not provide relational atomic upsert", std::make_error_code(std::errc::operation_not_supported));
            if (field_fill_enabled_)
                global_auto_fill_interceptor().template fill_insert_fields<T>(model);
            const auto& meta = model_traits<T>::meta();
            const auto* primary_key = meta.pk();
            const auto fields = meta.insertable_fields();
            if (!primary_key)
                co_return failure<T>("upsert requires a primary key");
            if (fields.empty())
                co_return failure<T>("model has no insertable fields");

            std::string sql = "INSERT INTO ";
            sql += quote_identifier(table_name<T>(), dialect_config_) + " (";
            std::vector<param_value> parameters;
            parameters.reserve(fields.size());
            for (std::size_t index = 0; index < fields.size(); ++index)
            {
                if (index != 0)
                    sql += ", ";
                sql += quote_identifier(fields[index]->col.column_name, dialect_config_);
                parameters.push_back(fields[index]->getter(model));
            }
            sql += ") VALUES (";
            for (std::size_t index = 0; index < fields.size(); ++index)
            {
                if (index != 0)
                    sql += ", ";
                sql += make_placeholder(static_cast<int>(index + 1), dialect_config_);
            }
            sql += ")";

            const auto updates = meta.updatable_fields();
            if (dialect_ == sql_dialect::postgresql)
            {
                sql += " ON CONFLICT (" +
                    quote_identifier(primary_key->col.column_name, dialect_config_) + ") DO ";
                if (updates.empty())
                    sql += "NOTHING";
                else
                {
                    sql += "UPDATE SET ";
                    for (std::size_t index = 0; index < updates.size(); ++index)
                    {
                        if (index != 0)
                            sql += ", ";
                        const auto name = quote_identifier(updates[index]->col.column_name,
                            dialect_config_);
                        sql += name + " = EXCLUDED." + name;
                    }
                }
                sql += " RETURNING *";
            }
            else
            {
                sql += " ON DUPLICATE KEY UPDATE ";
                if (updates.empty())
                    sql += quote_identifier(primary_key->col.column_name, dialect_config_) +
                        " = " + quote_identifier(primary_key->col.column_name, dialect_config_);
                else
                {
                    for (std::size_t index = 0; index < updates.size(); ++index)
                    {
                        if (index != 0)
                            sql += ", ";
                        const auto name = quote_identifier(updates[index]->col.column_name,
                            dialect_config_);
                        sql += name + " = VALUES(" + name + ")";
                    }
                }
            }

            auto result = map<T>(co_await execute_bound(std::move(sql), std::move(parameters)));
            if (result.is_err())
                co_return result;
            if (!result.data.empty())
                model = result.data.front();
            else
            {
                fill_insert_id<T>(model, result.last_insert_id);
                result.data.push_back(model);
            }
            co_return result;
        }

        /**
         * @brief Executes native upserts in one transaction.
         */
        template <Model T>
        auto upsert_batch(std::span<T> models, std::size_t batch_size = 256)
            -> task<model_result<T>>
        {
            if (models.empty())
                co_return model_result<T>{};
            if (batch_size == 0)
                co_return failure<T>("batch_size must be greater than zero",
                    std::make_error_code(std::errc::invalid_argument));
            auto started = co_await begin_expected_transaction(std::nullopt);
            if (started.is_err())
                co_return map<T>(std::move(started));

            model_result<T> aggregate;
            for (std::size_t offset = 0; offset < models.size(); offset += batch_size)
            {
                const auto end = std::min(models.size(), offset + batch_size);
                for (std::size_t index = offset; index < end; ++index)
                {
                    auto current = co_await upsert(models[index]);
                    if (current.is_err())
                    {
                        current.batch_index = offset / batch_size;
                        current.item_index = index;
                        current.operation = "upsert";
                        co_return co_await rollback_batch_failure(std::move(current));
                    }
                    aggregate.affected_rows += current.affected_rows;
                    aggregate.last_insert_id = current.last_insert_id != 0
                        ? current.last_insert_id
                        : aggregate.last_insert_id;
                    aggregate.data.insert(aggregate.data.end(),
                        std::make_move_iterator(current.data.begin()),
                        std::make_move_iterator(current.data.end()));
                }
            }
            auto committed = co_await execute("COMMIT");
            if (committed.is_err())
                co_return co_await rollback_batch_failure(map<T>(std::move(committed)));
            co_return aggregate;
        }

        template <Model T> auto update(T& model) -> task<model_result<T>>
        {
            if (field_fill_enabled_)
                global_auto_fill_interceptor().template fill_update_fields<T>(model);
            auto result = co_await update_sql(static_cast<const T&>(model));
            if (optimistic_lock_enabled_ && result.ok() && result.affected_rows != 0)
            {
                const auto& meta = model_traits<T>::meta();
                for (const auto& field : meta.fields)
                {
                    if (field.col.column_name != "version" &&
                        field.col.column_name != "Version" &&
                        !has_flag(field.col.flags, col_flag::version))
                        continue;
                    const auto value = field.getter(model);
                    if (value.kind == param_value::kind_t::int64_kind)
                        field.setter(model, field_value::from_int64(value.int_val + 1));
                    else if (value.kind == param_value::kind_t::uint64_kind)
                        field.setter(model, field_value::from_uint64(value.uint_val + 1));
                    break;
                }
            }
            co_return result;
        }

        template <Model T> auto update(const T& model) -> task<model_result<T>>
        {
            if (!field_fill_enabled_)
                co_return co_await update_sql(model);
            auto filled = model;
            global_auto_fill_interceptor().template fill_update_fields<T>(filled);
            co_return co_await update_sql(filled);
        }

    private:
        template <Model T> auto update_sql(const T& model) -> task<model_result<T>>
        {
            const auto& meta = model_traits<T>::meta();
            const auto* primary_key = meta.pk();
            if (!primary_key)
                co_return failure<T>("model has no primary key");

            auto fields = meta.updatable_fields();
            if (scoped_keys_immutable_)
                std::erase_if(fields, [](const auto* field)
                    {
                        return has_flag(field->col.flags, col_flag::data_partition) ||
                            has_flag(field->col.flags, col_flag::data_owner);
                    });
            if (fields.empty())
                co_return failure<T>("model has no updatable fields");

            const field_mapping<T>* version_field = nullptr;
            if (optimistic_lock_enabled_)
            {
                for (const auto& field : meta.fields)
                {
                    if (field.col.column_name == "version" ||
                        field.col.column_name == "Version" ||
                        has_flag(field.col.flags, col_flag::version))
                    {
                        version_field = &field;
                        break;
                    }
                }
            }

            if (version_field && dialect_ == sql_dialect::clickhouse)
                co_return failure<T>("ClickHouse mutations do not provide relational optimistic-lock affected-row guarantees", std::make_error_code(std::errc::operation_not_supported));
            std::string sql = "UPDATE ";
            sql += quote_identifier(table_name<T>(), dialect_config_);
            sql += " SET ";
            std::vector<param_value> parameters;
            parameters.reserve(fields.size() + (version_field ? 1 : 0) + 1);
            std::size_t assignment_count = 0;
            for (const auto* field : fields)
            {
                if (version_field && field->col.column_name == version_field->col.column_name)
                    continue;
                if (assignment_count != 0)
                    sql += ", ";
                sql += quote_identifier(field->col.column_name, dialect_config_);
                sql += " = ";
                sql += make_placeholder(static_cast<int>(parameters.size() + 1),
                    dialect_config_);
                parameters.push_back(field->getter(model));
                ++assignment_count;
            }
            if (version_field)
            {
                if (assignment_count != 0)
                    sql += ", ";
                const auto version_name = quote_identifier(version_field->col.column_name,
                    dialect_config_);
                sql += version_name + " = " + version_name + " + 1";
            }
            if (assignment_count == 0 && !version_field)
                co_return failure<T>("model has no updatable fields");
            parameters.push_back(primary_key->getter(model));
            sql += " WHERE ";
            sql += quote_identifier(primary_key->col.column_name, dialect_config_);
            sql += " = ";
            sql += make_placeholder(static_cast<int>(parameters.size()), dialect_config_);
            if (version_field)
            {
                sql += " AND " + quote_identifier(version_field->col.column_name, dialect_config_) + " = ";
                sql += make_placeholder(static_cast<int>(parameters.size() + 1),
                    dialect_config_);
                parameters.push_back(version_field->getter(model));
            }
            if (dialect_config_.supports_returning)
                sql += " RETURNING *";
            auto result = map<T>(co_await execute_bound(std::move(sql), std::move(parameters)));
            if (version_field && result.ok() && result.affected_rows == 0)
            {
                result.error_msg = "optimistic lock conflict";
                result.framework_error = std::make_error_code(
                    std::errc::state_not_recoverable);
            }
            co_return result;
        }

    public:
        /**
         * @brief Inserts a missing model or updates the row identified by its key.
         *
         * Auto-increment keys with an unset value are inserted directly. Other
         * keys are checked on the same session before choosing INSERT or UPDATE.
         */
        template <Model T> auto save_or_update(T& model) -> task<model_result<T>>
        {
            const auto* primary_key = model_traits<T>::meta().pk();
            if (!primary_key)
                co_return failure<T>("model has no primary key");

            auto key = primary_key->getter(model);
            if (primary_key->col.is_auto() && is_unset_key(key))
                co_return co_await insert(model);

            auto existing = co_await find_by_id<T>(key);
            if (existing.is_err())
                co_return existing;
            if (existing.data.empty())
                co_return co_await insert(model);
            co_return co_await update(model);
        }

        /**
         * @brief Updates models by primary key in one transaction.
         */
        template <Model T>
        auto update_batch_by_id(std::span<const T> models,
            std::size_t batch_size = 256) -> task<model_result<T>>
        {
            if (models.empty())
                co_return model_result<T>{};
            if (batch_size == 0)
            {
                co_return failure<T>("batch_size must be greater than zero",
                    std::make_error_code(std::errc::invalid_argument));
            }

            auto started = co_await begin_expected_transaction(std::nullopt);
            if (started.is_err())
                co_return map<T>(std::move(started));

            model_result<T> aggregate;
            for (std::size_t offset = 0; offset < models.size(); offset += batch_size)
            {
                const auto end = std::min(models.size(), offset + batch_size);
                for (std::size_t index = offset; index < end; ++index)
                {
                    auto updated = co_await update(models[index]);
                    if (updated.is_err())
                    {
                        updated.batch_index = offset / batch_size;
                        updated.item_index = index;
                        updated.operation = "update_batch_by_id";
                        co_return co_await rollback_batch_failure(std::move(updated));
                    }
                    aggregate.affected_rows += updated.affected_rows;
                    aggregate.data.insert(aggregate.data.end(),
                        std::make_move_iterator(updated.data.begin()),
                        std::make_move_iterator(updated.data.end()));
                }
            }

            auto committed = co_await execute("COMMIT");
            if (committed.is_err())
                co_return co_await rollback_batch_failure(map<T>(std::move(committed)));
            co_return aggregate;
        }

        /**
         * @brief Saves or updates models atomically on the current session.
         */
        template <Model T>
        auto save_or_update_batch(std::span<T> models,
            std::size_t batch_size = 256) -> task<model_result<T>>
        {
            if (models.empty())
                co_return model_result<T>{};
            if (batch_size == 0)
            {
                co_return failure<T>("batch_size must be greater than zero",
                    std::make_error_code(std::errc::invalid_argument));
            }

            auto started = co_await begin_expected_transaction(std::nullopt);
            if (started.is_err())
                co_return map<T>(std::move(started));

            model_result<T> aggregate;
            for (std::size_t offset = 0; offset < models.size(); offset += batch_size)
            {
                const auto end = std::min(models.size(), offset + batch_size);
                for (std::size_t index = offset; index < end; ++index)
                {
                    auto saved = co_await save_or_update(models[index]);
                    if (saved.is_err())
                    {
                        saved.batch_index = offset / batch_size;
                        saved.item_index = index;
                        saved.operation = "save_or_update_batch";
                        co_return co_await rollback_batch_failure(std::move(saved));
                    }
                    aggregate.affected_rows += saved.affected_rows;
                    aggregate.last_insert_id = saved.last_insert_id != 0
                        ? saved.last_insert_id
                        : aggregate.last_insert_id;
                    aggregate.data.insert(aggregate.data.end(),
                        std::make_move_iterator(saved.data.begin()),
                        std::make_move_iterator(saved.data.end()));
                }
            }

            auto committed = co_await execute("COMMIT");
            if (committed.is_err())
                co_return co_await rollback_batch_failure(map<T>(std::move(committed)));
            co_return aggregate;
        }

        template <Model T> auto remove(const T& model) -> task<model_result<T>>
        {
            const auto& meta = model_traits<T>::meta();
            const auto* primary_key = meta.pk();
            if (!primary_key)
                co_return failure<T>("model has no primary key");

            co_return co_await remove_by<T>(primary_key->col.column_name,
                primary_key->getter(model));
        }

        template <Model T>
        auto remove_by(std::string_view column, param_value value) -> task<model_result<T>>
        {
            const auto& meta = model_traits<T>::meta();
            const auto* field = meta.find_column(column);
            if (!field)
                co_return failure<T>(std::format("model '{}' has no mapped column '{}'",
                    meta.table_name, column));

            query_wrapper<T> query;
            query.eq(runtime_column{field->col.column_name}, value);
            co_return co_await remove(query);
        }

        template <Model T> auto remove_by_id(param_value id) -> task<model_result<T>>
        {
            const auto* primary_key = model_traits<T>::meta().pk();
            if (!primary_key)
                co_return failure<T>("model has no primary key");
            co_return co_await remove_by<T>(primary_key->col.column_name, std::move(id));
        }

        /**
         * @brief Removes rows whose primary keys occur in @p ids.
         */
        template <Model T, typename Id>
        auto remove_by_ids(std::span<const Id> ids) -> task<model_result<T>>
        {
            if (ids.empty())
                co_return model_result<T>{};
            const auto* primary_key = model_traits<T>::meta().pk();
            if (!primary_key)
                co_return failure<T>("model has no primary key");

            query_wrapper<T> query;
            query.in(runtime_column{primary_key->col.column_name},
                normalize_values(ids));
            co_return co_await remove(query);
        }

        /**
         * @brief Removes rows matching mapped column equalities.
         */
        template <Model T>
        auto remove_by_map(std::span<const std::pair<std::string, param_value>> values)
            -> task<model_result<T>>
        {
            if (values.empty())
            {
                co_return failure<T>(
                    "empty map delete requires the allow_full_table tag",
                    std::make_error_code(std::errc::operation_not_permitted));
            }
            if (auto error = validate_columns<T>(values))
                co_return failure<T>(*error, std::make_error_code(std::errc::invalid_argument));

            query_wrapper<T> query;
            query.all_eq(values);
            co_return co_await remove(query);
        }

        template <Model T> auto find(const query_wrapper<T>& query) -> task<model_result<T>>
        {
            auto statement = prepare_select<T>(query);
            if (!statement)
                co_return failure<T>(statement.error());
            co_return map<T>(co_await execute_prepared(std::move(*statement)));
        }

        template <Model T>
        auto count(const query_wrapper<T>& query)
            -> task<std::expected<std::size_t, std::string>>
        {
            auto [sql, parameters] = query.build_count_sql(table_name<T>(), dialect_config_);
            auto result = co_await execute_bound(std::move(sql), std::move(parameters));
            if (result.is_err())
                co_return std::unexpected(std::move(result.error_msg));
            if (result.rows.empty() || result.rows.front().empty())
                co_return std::size_t{};

            const auto& value = result.rows.front().front();
            if (value.is_uint64())
                co_return static_cast<std::size_t>(value.get_uint64());
            if (value.is_int64())
                co_return static_cast<std::size_t>(value.get_int64());
            co_return std::unexpected("count query returned a non-integral value");
        }

        /**
         * @brief Counts rows while preserving native database diagnostics.
         */
        template <Model T>
        auto count_result(const query_wrapper<T>& query)
            -> task<model_result<std::int64_t>>
        {
            auto [sql, parameters] = query.build_count_sql(table_name<T>(), dialect_config_);
            auto raw = co_await execute_bound(std::move(sql), std::move(parameters));
            model_result<std::int64_t> result = diagnostics<std::int64_t>(raw);
            if (result.is_err())
                co_return result;
            if (raw.rows.empty() || raw.rows.front().empty())
                co_return result;
            const auto& value = raw.rows.front().front();
            if (value.is_uint64())
                result.data.push_back(static_cast<std::int64_t>(value.get_uint64()));
            else if (value.is_int64())
                result.data.push_back(value.get_int64());
            else
                result = failure<std::int64_t>(
                    "count query returned a non-integral value",
                    std::make_error_code(std::errc::illegal_byte_sequence));
            co_return result;
        }

        /**
         * @brief Inserts models in transactionally bounded batches.
         *
         * A failed item rolls the active transaction back and reports both its
         * batch and absolute item position in the returned result.
         */
        template <Model T>
        auto insert_batch(std::span<T> models, std::size_t batch_size = 256)
            -> task<model_result<T>>
        {
            if (models.empty())
                co_return model_result<T>{};
            if (batch_size == 0)
                co_return failure<T>("batch_size must be greater than zero",
                    std::make_error_code(std::errc::invalid_argument));

            model_result<T> aggregate;
            for (std::size_t offset = 0; offset < models.size(); offset += batch_size)
            {
                const auto end = std::min(models.size(), offset + batch_size);
                if (dialect_config_.supports_transactions)
                {
                    auto started = co_await begin_expected_transaction(std::nullopt);
                    if (started.is_err()) co_return map<T>(std::move(started));
                }
                for (std::size_t index = offset; index < end; ++index)
                {
                    auto inserted = co_await insert(models[index]);
                    if (inserted.is_err())
                    {
                        inserted.batch_index = offset / batch_size;
                        inserted.item_index = index;
                        inserted.operation = "insert_batch";
                        if (!dialect_config_.supports_transactions) co_return inserted;
                        co_return co_await rollback_batch_failure(std::move(inserted));
                    }
                    aggregate.affected_rows += inserted.affected_rows;
                    aggregate.last_insert_id = inserted.last_insert_id != 0
                        ? inserted.last_insert_id
                        : aggregate.last_insert_id;
                    aggregate.data.insert(aggregate.data.end(),
                        std::make_move_iterator(inserted.data.begin()),
                        std::make_move_iterator(inserted.data.end()));
                }
                if (!dialect_config_.supports_transactions) continue;
                auto committed = co_await execute("COMMIT");
                if (committed.is_err())
                {
                    auto failure_result = map<T>(std::move(committed));
                    failure_result.batch_index = offset / batch_size;
                    failure_result.operation = "insert_batch";
                    co_return co_await rollback_batch_failure(std::move(failure_result));
                }
            }
            co_return aggregate;
        }

        template <Model T> auto remove(const query_wrapper<T>& query) -> task<model_result<T>>
        {
            if (query.is_empty())
            {
                co_return failure<T>(
                    "full-table delete requires the allow_full_table tag",
                    std::make_error_code(std::errc::operation_not_permitted));
            }
            co_return co_await remove(query, allow_full_table);
        }

        /**
         * @brief Executes DELETE with explicit authorization for an empty filter.
         */
        template <Model T>
        auto remove(const query_wrapper<T>& query, allow_full_table_t)
            -> task<model_result<T>>
        {
            auto [sql, parameters] = query.build_delete_sql(table_name<T>(), dialect_config_);
            if (dialect_config_.supports_returning)
                sql += " RETURNING *";
            co_return map<T>(co_await execute_bound(std::move(sql), std::move(parameters)));
        }

        template <Model T> auto update(const update_wrapper<T>& update) -> task<model_result<T>>
        {
            if (!update.has_conditions())
            {
                co_return failure<T>(
                    "full-table update requires the allow_full_table tag",
                    std::make_error_code(std::errc::operation_not_permitted));
            }
            co_return co_await this->update(update, allow_full_table);
        }

        /**
         * @brief Executes UPDATE with explicit authorization for an empty filter.
         */
        template <Model T>
        auto update(const update_wrapper<T>& update, allow_full_table_t)
            -> task<model_result<T>>
        {
            if (!update.has_assignments())
            {
                co_return failure<T>("update has no assignments",
                    std::make_error_code(std::errc::invalid_argument));
            }
            auto filled = update;
            if (field_fill_enabled_)
                global_auto_fill_interceptor().template fill_update_wrapper<T>(filled);
            auto [sql, parameters] = filled.build_sql(table_name<T>(), dialect_config_);
            if (dialect_config_.supports_returning)
                sql += " RETURNING *";
            co_return map<T>(co_await execute_bound(std::move(sql), std::move(parameters)));
        }

        /**
         * @brief Executes a tagged query wrapper directly.
         *
         * A query wrapper defaults to SELECT. Callers opt into DELETE
         * explicitly with `as_delete()`.
         */
        template <Model T> auto execute(const query_wrapper<T>& query) -> task<model_result<T>>
        {
            if (query.execution_kind() == query_execution_kind::delete_)
                co_return co_await remove(query);
            co_return co_await find(query);
        }

        /**
         * @brief Executes an update wrapper as one SQL operation.
         */
        template <Model T> auto execute(const update_wrapper<T>& update) -> task<model_result<T>>
        {
            co_return co_await this->update(update);
        }

    public:
        /**
         * @brief Observes a query without coupling the database to HTTP or OTEL.
         * An empty sink returns the original task without an observation frame.
         */
        auto query(std::string_view sql, const instrumentation::trace_context& parent,
            const instrumentation::span_exporter& on_end,
            sql_observation_options options = {}) -> task<query_result>
        {
            if (!on_end)
                return query(sql);
            return observe_sql(std::string{sql}, parent, on_end, options, false);
        }

        /**
         * @brief Observes execution while preserving results and exceptions.
         */
        auto execute(std::string_view sql, const instrumentation::trace_context& parent,
            const instrumentation::span_exporter& on_end,
            sql_observation_options options = {}) -> task<query_result>
        {
            if (!on_end)
                return execute(sql);
            return observe_sql(std::string{sql}, parent, on_end, options, true);
        }

        /**
         * @brief Observes bound execution without capturing parameter values.
         * The statement retains ownership of its bindings across suspension.
         */
        auto execute(parameterized_query statement, const instrumentation::trace_context& parent,
            const instrumentation::span_exporter& on_end,
            sql_observation_options options = {}) -> task<query_result>
        {
            if (!on_end)
                return execute(std::move(statement));
            return observe_sql(std::move(statement), parent, on_end, options, true);
        }

        /**
         * @brief Runs an expected-returning operation in a transaction.
         *
         * The operation's value is returned after a successful commit. Any
         * failure attempts a rollback before returning the original error.
         */
        template <typename T, typename Function>
        requires std::invocable<Function&> && requires(Function& function) {
            { function() } -> std::same_as<task<std::expected<T, std::string>>>;
        }
        [[nodiscard]] auto transaction(Function function)
            -> task<std::expected<T, std::string>>
        {
            co_return co_await expected_transaction<T>(
                std::move(function), std::nullopt);
        }

        /**
         * @brief Runs an expected-returning transaction at an isolation level.
         */
        template <typename T, typename Function>
        requires std::invocable<Function&> && requires(Function& function) {
            { function() } -> std::same_as<task<std::expected<T, std::string>>>;
        }
        [[nodiscard]] auto transaction(Function function, isolation_level isolation)
            -> task<std::expected<T, std::string>>
        {
            co_return co_await expected_transaction<T>(
                std::move(function), isolation);
        }

        template <typename Function>
        requires std::invocable<Function> && requires(Function function) {
            { function() } -> std::same_as<task<void>>;
        }
        auto transaction(Function&& function) -> task<query_result>
        {
            auto started = co_await execute(
                dialect_ == sql_dialect::postgresql ? "BEGIN" : "START TRANSACTION");
            if (started.is_err())
                co_return started;

            std::string transaction_error;
            try
            {
                co_await function();
            }
            catch (const std::exception& error)
            {
                transaction_error = error.what();
            }
            catch (...)
            {
                transaction_error = "transaction failed";
            }

            if (transaction_error.empty())
                co_return co_await execute("COMMIT");

            (void)co_await execute("ROLLBACK");
            query_result result;
            result.error_msg = std::move(transaction_error);
            co_return result;
        }

        template <typename Function>
        requires std::invocable<Function> && requires(Function function) {
            { function() } -> std::same_as<task<void>>;
        }
        auto transaction(Function&& function, isolation_level isolation)
            -> task<query_result>
        {
            const auto isolation_name = isolation_level_name(isolation);
            query_result started;
            if (dialect_ == sql_dialect::postgresql)
            {
                const auto begin = std::format(
                    "BEGIN ISOLATION LEVEL {}", isolation_name);
                started = co_await execute(begin);
            }
            else
            {
                const auto configure = std::format(
                    "SET TRANSACTION ISOLATION LEVEL {}", isolation_name);
                auto configured = co_await execute(configure);
                if (configured.is_err())
                    co_return configured;
                started = co_await execute("START TRANSACTION");
            }
            if (started.is_err())
                co_return started;

            std::string transaction_error;
            try
            {
                co_await function();
            }
            catch (const std::exception& error)
            {
                transaction_error = error.what();
            }
            catch (...)
            {
                transaction_error = "transaction failed";
            }

            if (transaction_error.empty())
                co_return co_await execute("COMMIT");

            (void)co_await execute("ROLLBACK");
            query_result result;
            result.error_msg = std::move(transaction_error);
            co_return result;
        }

    private:
        template <Model T>
        [[nodiscard]] auto table_name() const noexcept -> std::string_view
        {
            if (!physical_table_.empty())
                return physical_table_;
            return model_traits<T>::meta().table_name;
        }

        /**
         * @brief Owns observation inputs without starting an unexecuted operation.
         */
        struct pending_observation
        {
            instrumentation::trace_context parent;
            instrumentation::span_exporter sink;
            sql_observation_options options;
        };

        /**
         * @brief Captures sink ownership before returning the lazy database task.
         */
        template <typename Statement>
        auto observe_sql(Statement sql, const instrumentation::trace_context& parent,
            const instrumentation::span_exporter& sink, sql_observation_options options,
            bool execution) -> task<query_result>
        {
            std::optional<pending_observation> observation;
            try
            {
                observation.emplace(pending_observation{parent, sink, options});
                auto pending = execute_observed(sql, observation, execution);
                // Transfer inputs only after the observation frame exists. The
                // first suspension below precedes all instrumentation and I/O.
                pending.handle().resume();
                return pending;
            }
            catch (...)
            {
                // Input-copy or frame-allocation failure leaves the SQL untouched.
                if constexpr (std::same_as<Statement, parameterized_query>)
                    return execute(std::move(sql));
                else
                    return execute_owned(std::move(sql), execution);
            }
        }

        /**
         * @brief Starts and completes observation within the executing coroutine.
         * The caller primes ownership transfer before returning this task. Source
         * references are never accessed after the explicit ownership suspension.
         */
        template <typename Statement>
        auto execute_observed(Statement& source, std::optional<pending_observation>& pending,
            bool execution) -> task<query_result>
        {
            static_assert(std::is_nothrow_move_constructible_v<Statement>);
            static_assert(std::is_nothrow_move_constructible_v<pending_observation>);
            auto sql = std::move(source);
            auto observation = std::move(pending);
            co_await std::suspend_always{};
            instrumentation::operation_scope scope;
            if (observation)
            {
                scope = instrumentation::operation_scope::start(observation->sink, [&]
                    {
                        return instrumentation::start_client_span(observation->parent,
                            execution ? "SQL EXECUTE" : "SQL QUERY");
                    });
                scope.annotate([&]
                    {
                        const auto& options = observation->options;
                        std::vector<std::pair<std::string, std::string>> attributes{
                            {"db.system.name", dialect_ == sql_dialect::postgresql ? "postgresql" : dialect_ == sql_dialect::clickhouse ? "clickhouse" : "mysql"},
                            {"db.operation.name", execution ? "execute" : "query"}};
                        if (options.capture_query_text && options.max_query_bytes > 0)
                        {
                            if constexpr (std::same_as<Statement, parameterized_query>)
                                attributes.emplace_back("db.query.text", sql.query.substr(0, options.max_query_bytes));
                            else
                                attributes.emplace_back("db.query.text", sql.substr(0, options.max_query_bytes));
                        }
                        return attributes;
                    });
                observation.reset();
            }
            try
            {
                query_result result;
                if constexpr (std::same_as<Statement, parameterized_query>)
                    result = co_await execute(std::move(sql));
                else
                    result = execution ? co_await execute(sql) : co_await query(sql);
                if (result.is_err())
                    scope.annotate([&]
                        {
                            std::vector<std::pair<std::string, std::string>> attributes;
                            std::string code;
                            if (dialect_ != sql_dialect::postgresql && result.error_code != 0)
                                code = std::to_string(result.error_code);
                            else if (dialect_ == sql_dialect::postgresql && result.sql_state.size() == 5 &&
                                std::ranges::all_of(result.sql_state, [](char character)
                                    {
                                        return (character >= '0' && character <= '9') || (character >= 'A' && character <= 'Z');
                                    }))
                                code = result.sql_state;
                            if (!code.empty())
                            {
                                attributes.emplace_back("db.response.status_code", code);
                                attributes.emplace_back("error.type", std::move(code));
                            }
                            return attributes;
                        });
                scope.complete({result.is_err() ? instrumentation::operation_status::error
                                                : instrumentation::operation_status::success,
                    {}});
                co_return result;
            }
            catch (const std::system_error& error)
            {
                scope.complete(instrumentation::classify_error(error.code()));
                throw;
            }
            catch (...)
            {
                scope.complete({instrumentation::operation_status::error, {}});
                throw;
            }
        }

        template <typename T, typename Function>
        auto expected_transaction(Function function,
            std::optional<isolation_level> isolation)
            -> task<std::expected<T, std::string>>
        {
            auto started = co_await begin_expected_transaction(isolation);
            if (started.is_err())
                co_return std::unexpected(std::move(started.error_msg));

            std::optional<std::expected<T, std::string>> operation;
            std::string exception_error;
            try
            {
                operation.emplace(co_await std::invoke(function));
            }
            catch (const std::exception& error)
            {
                exception_error = std::format(
                    "transaction operation threw: {}", error.what());
            }
            catch (...)
            {
                exception_error = "transaction operation threw an unknown exception";
            }

            if (!exception_error.empty())
                co_return std::unexpected(co_await rollback_after_failure(
                    std::move(exception_error)));

            if (!operation)
                co_return std::unexpected(co_await rollback_after_failure(
                    "transaction operation completed without a result"));

            if (!*operation)
            {
                auto operation_error = operation->error().empty()
                    ? std::string{"transaction operation failed"}
                    : std::move(operation->error());
                co_return std::unexpected(co_await rollback_after_failure(
                    std::move(operation_error)));
            }

            auto committed = co_await execute("COMMIT");
            if (committed.is_err())
            {
                auto commit_error = transaction_phase_error("commit", committed);
                co_return std::unexpected(co_await rollback_after_failure(
                    std::move(commit_error)));
            }

            if constexpr (std::is_void_v<T>)
                co_return std::expected<void, std::string>{};
            else
                co_return std::move(**operation);
        }

        auto begin_expected_transaction(std::optional<isolation_level> isolation)
            -> task<query_result>
        {
            if (!dialect_config_.supports_transactions)
            {
                query_result failure;
                failure.error_msg = "ClickHouse ORM transactions are not supported";
                co_return failure;
            }
            if (!isolation)
            {
                auto started = co_await execute(
                    dialect_ == sql_dialect::postgresql ? "BEGIN" : "START TRANSACTION");
                if (started.is_err())
                    started.error_msg = transaction_phase_error("begin", started);
                co_return started;
            }

            const auto isolation_name = isolation_level_name(*isolation);
            if (dialect_ == sql_dialect::postgresql)
            {
                auto started = co_await execute(std::format(
                    "BEGIN ISOLATION LEVEL {}", isolation_name));
                if (started.is_err())
                    started.error_msg = transaction_phase_error("begin", started);
                co_return started;
            }

            auto configured = co_await execute(std::format(
                "SET TRANSACTION ISOLATION LEVEL {}", isolation_name));
            if (configured.is_err())
            {
                configured.error_msg = transaction_phase_error(
                    "configure transaction isolation", configured);
                co_return configured;
            }

            auto started = co_await execute("START TRANSACTION");
            if (started.is_err())
                started.error_msg = transaction_phase_error("begin", started);
            co_return started;
        }

        auto rollback_after_failure(std::string primary_error)
            -> task<std::string>
        {
            auto rolled_back = co_await execute("ROLLBACK");
            if (rolled_back.is_err())
            {
                primary_error += "; ";
                primary_error += transaction_phase_error("rollback", rolled_back);
            }
            co_return primary_error;
        }

        static auto transaction_phase_error(std::string_view phase,
            const query_result& result) -> std::string
        {
            if (result.error_msg.empty())
                return std::format("transaction {} failed", phase);
            return std::format("transaction {} failed: {}", phase,
                result.error_msg);
        }

        static auto isolation_level_name(isolation_level isolation)
            -> std::string_view
        {
            switch (isolation)
            {
            case isolation_level::read_uncommitted:
                return "READ UNCOMMITTED";
            case isolation_level::repeatable_read:
                return "REPEATABLE READ";
            case isolation_level::serializable:
                return "SERIALIZABLE";
            case isolation_level::read_committed:
            default:
                return "READ COMMITTED";
            }
        }

        template <class Result> static auto adapt(Result&& result) -> query_result
        {
            return ResultAdapter::adapt(std::forward<Result>(result));
        }

        auto execute_bound(std::string sql, std::vector<param_value> parameters)
            -> task<query_result>
        {
            // `sql` remains in this coroutine frame until the protocol operation
            // consumes the string_view held by parameterized_query.
            co_return co_await execute(parameterized_query{sql, std::move(parameters)});
        }

        /**
         * @brief Keeps raw SQL alive while a lazy fallback operation executes.
         *
         * Observation setup can fail before its coroutine frame takes ownership.
         * This coroutine owns the SQL string so the string_view accepted by the
         * public raw methods cannot outlive its storage.
         */
        auto execute_owned(std::string sql, bool execution) -> task<query_result>
        {
            if (execution)
                co_return co_await execute(std::string_view{sql});
            co_return co_await query(std::string_view{sql});
        }

        [[nodiscard]] auto prepare_statement(std::string sql,
            std::vector<param_value> parameters, sql_operation operation,
            statement_interceptor_options interceptor_options = {}) const
            -> std::expected<parameterized_query, std::string>
        {
            if (interceptors_ && !interceptors_->empty())
            {
                auto intercepted = interceptors_->apply(operation,
                    intercepted_statement{std::move(sql), std::move(parameters)},
                    interceptor_options);
                if (!intercepted)
                    return std::unexpected(intercepted.error());
                sql = std::move(intercepted->sql);
                parameters = std::move(intercepted->parameters);
            }
            return parameterized_query{std::move(sql), std::move(parameters)};
        }

        auto execute_prepared(parameterized_query statement) -> task<query_result>
        {
            interceptor_chain::observation scope;
            if (interceptors_) interceptors_->observe(statement, scope);
            co_return adapt(co_await client_->execute(std::move(statement)));
        }

        [[nodiscard]] static auto classify_operation(std::string_view sql) noexcept
            -> sql_operation
        {
            while (!sql.empty() && std::isspace(static_cast<unsigned char>(sql.front())))
                sql.remove_prefix(1);
            const auto length = std::min<std::size_t>(sql.size(), 6);
            std::array<char, 6> verb{};
            for (std::size_t index = 0; index < length; ++index)
                verb[index] = static_cast<char>(std::toupper(
                    static_cast<unsigned char>(sql[index])));
            const auto keyword = std::string_view{verb.data(), length};
            if (keyword.starts_with("SELECT") || keyword.starts_with("WITH"))
                return sql_operation::query;
            if (keyword.starts_with("INSERT"))
                return sql_operation::insert;
            if (keyword.starts_with("UPDATE"))
                return sql_operation::update;
            if (keyword.starts_with("DELETE"))
                return sql_operation::remove;
            return sql_operation::execute;
        }

        [[nodiscard]] static auto is_unset_key(const param_value& value) noexcept -> bool
        {
            switch (value.kind)
            {
            case param_value::kind_t::null_kind:
                return true;
            case param_value::kind_t::int64_kind:
                return value.int_val == 0;
            case param_value::kind_t::uint64_kind:
                return value.uint_val == 0;
            case param_value::kind_t::string_kind:
                return value.str_val.empty();
            default:
                return false;
            }
        }

        template <typename Value>
        static auto normalize_values(std::span<const Value> values)
            -> std::vector<param_value>
        {
            std::vector<param_value> normalized;
            normalized.reserve(values.size());
            for (const auto& value : values)
            {
                if constexpr (std::integral<Value> && std::is_signed_v<Value>)
                    normalized.push_back(param_value::from_int(
                        static_cast<std::int64_t>(value)));
                else if constexpr (std::integral<Value>)
                    normalized.push_back(param_value::from_uint(
                        static_cast<std::uint64_t>(value)));
                else
                    normalized.push_back(to_query_parameter(value));
            }
            return normalized;
        }

        template <Model T>
        static auto validate_columns(
            std::span<const std::pair<std::string, param_value>> values)
            -> std::optional<std::string>
        {
            const auto& metadata = model_traits<T>::meta();
            for (const auto& [column, value] : values)
            {
                static_cast<void>(value);
                if (!metadata.find_column(column))
                {
                    return std::format("model '{}' has no mapped column '{}'",
                        metadata.table_name, column);
                }
            }
            return std::nullopt;
        }

        template <class T>
        static auto diagnostics(const query_result& source) -> model_result<T>
        {
            model_result<T> result;
            result.affected_rows = source.affected_rows;
            result.last_insert_id = source.last_insert_id;
            result.error_msg = source.error_msg;
            result.sql_state = source.sql_state;
            result.error_code = source.error_code;
            return result;
        }

        static auto map_projection_rows(query_result source)
            -> model_result<projection_row>
        {
            auto result = diagnostics<projection_row>(source);
            if (result.is_err())
                return result;

            result.data.reserve(source.rows.size());
            for (auto& fields : source.rows)
            {
                projection_row row;
                const auto width = std::min(source.columns.size(), fields.size());
                for (std::size_t index = 0; index < width; ++index)
                    row.insert_or_assign(source.columns[index].name, std::move(fields[index]));
                result.data.push_back(std::move(row));
            }
            return result;
        }

        template <Model T>
        auto rollback_batch_failure(model_result<T> failure_result)
            -> task<model_result<T>>
        {
            auto rolled_back = co_await execute("ROLLBACK");
            if (rolled_back.is_err())
            {
                if (!failure_result.error_msg.empty())
                    failure_result.error_msg += "; ";
                failure_result.error_msg += transaction_phase_error("rollback", rolled_back);
            }
            co_return failure_result;
        }

        template <class T> static auto failure(std::string message,
            std::error_code framework_error = {}) -> model_result<T>
        {
            model_result<T> result;
            result.error_msg = std::move(message);
            result.framework_error = framework_error;
            return result;
        }

        template <Model T> static auto map(query_result result) -> model_result<T>
        {
            model_result<T> mapped;
            mapped.affected_rows = result.affected_rows;
            mapped.last_insert_id = result.last_insert_id;
            mapped.sql_state = std::move(result.sql_state);
            mapped.error_code = result.error_code;
            if (result.is_err())
            {
                mapped.error_msg = std::move(result.error_msg);
                return mapped;
            }
            mapped.data = from_result_set<T>(result);
            return mapped;
        }

        Client* client_;
        sql_dialect dialect_;
        dialect_config dialect_config_;
        std::string physical_table_;
        std::shared_ptr<const interceptor_chain> interceptors_;
        bool field_fill_enabled_ = true;
        bool optimistic_lock_enabled_ = true;
        bool scoped_keys_immutable_ = false;
    };

} // namespace detail

namespace detail {

    /**
     * @brief Bridges Mapper APIs to their private model-operation engine.
     *
     * The bridge keeps model SQL generation out of the public database_session
     * contract without requiring a cross-module mapper<T> friend declaration.
     */
    struct mapper_session_access
    {
    private:
        template <class Session>
        static auto operations(Session& session) noexcept -> decltype(auto)
        {
            return session.mapper_operations();
        }

    public:
        template <Model T, class Session>
        static auto configure(Session& session,
            automatic_interceptor_options options = {})
        {
            return operations(session).template enable_automatic_interceptors<T>(
                options);
        }

        template <Model T, class Session>
        static auto configure(Session& session,
            automatic_interceptor_options options,
            interceptor_chain_cache& cache)
        {
            return operations(session).template enable_automatic_interceptors<T>(
                std::move(options), cache);
        }

        template <Model T, class Session>
        static auto prepare_select(Session& session, const query_wrapper<T>& query)
        {
            return operations(session).template prepare_select<T>(query);
        }

        template <Model T, class Session>
        static auto open_cursor(Session& session, query_wrapper<T> query = {},
            cursor_options options = {})
        {
            return operations(session).template open_cursor<T>(
                std::move(query), options);
        }

        template <Model T, class Session>
        static auto select_by_id(Session& session, param_value id)
        {
            return operations(session).template find_by_id<T>(std::move(id));
        }

        template <Model T, class Session>
        static auto select_one(Session& session, const query_wrapper<T>& query)
        {
            return operations(session).template find_one<T>(query);
        }

        template <Model T, class Session>
        static auto select_first(Session& session, const query_wrapper<T>& query)
        {
            return operations(session).template find_first<T>(query);
        }

        template <Model T, class Session>
        static auto select_list(Session& session, const query_wrapper<T>& query)
        {
            return operations(session).template find<T>(query);
        }

        template <Model T, class Session, typename Id>
        static auto select_by_ids(Session& session, std::span<const Id> ids)
        {
            return operations(session).template find_by_ids<T>(ids);
        }

        template <Model T, class Session>
        static auto select_by_map(Session& session,
            std::span<const std::pair<std::string, param_value>> values)
        {
            return operations(session).template find_by_map<T>(values);
        }

        template <Model T, class Session>
        static auto exists(Session& session, const query_wrapper<T>& query)
        {
            return operations(session).template exists<T>(query);
        }

        template <Model T, class Session>
        static auto count(Session& session, const query_wrapper<T>& query)
        {
            return operations(session).template count_result<T>(query);
        }

        template <Model T, class Session>
        static auto select_page(Session& session, std::size_t page,
            std::size_t page_size, const query_wrapper<T>& query)
        {
            return operations(session).template page<T>(page, page_size, query);
        }

        template <Model T, class Session>
        static auto select_maps(Session& session, const query_wrapper<T>& query)
        {
            return operations(session).template select_maps<T>(query);
        }

        template <Model T, class Session>
        static auto select_objects(Session& session, const query_wrapper<T>& query)
        {
            return operations(session).template select_objects<T>(query);
        }

        template <Model T, class Session>
        static auto select_maps_page(Session& session, std::size_t page,
            std::size_t page_size, const query_wrapper<T>& query)
        {
            return operations(session).template page_maps<T>(
                page, page_size, query);
        }

        template <Model T, class Session>
        static auto insert(Session& session, T& model)
        {
            return operations(session).insert(model);
        }

        template <Model T, class Session>
        static auto update_by_id(Session& session, T& model)
        {
            return operations(session).update(model);
        }

        template <Model T, class Session>
        static auto update_by_id(Session& session, const T& model)
        {
            return operations(session).update(model);
        }

        template <Model T, class Session>
        static auto update(Session& session, const update_wrapper<T>& query)
        {
            return operations(session).template update<T>(query);
        }

        template <Model T, class Session>
        static auto update(Session& session, const update_wrapper<T>& query,
            allow_full_table_t permission)
        {
            return operations(session).template update<T>(query, permission);
        }

        template <Model T, class Session>
        static auto save_or_update(Session& session, T& model)
        {
            return operations(session).template save_or_update<T>(model);
        }

        template <Model T, class Session>
        static auto upsert(Session& session, T& model)
        {
            return operations(session).template upsert<T>(model);
        }

        template <Model T, class Session>
        static auto remove(Session& session, const query_wrapper<T>& query)
        {
            return operations(session).template remove<T>(query);
        }

        template <Model T, class Session>
        static auto remove(Session& session, const query_wrapper<T>& query,
            allow_full_table_t permission)
        {
            return operations(session).template remove<T>(query, permission);
        }

        template <Model T, class Session>
        static auto remove_by_id(Session& session, param_value id)
        {
            return operations(session).template remove_by_id<T>(std::move(id));
        }

        template <Model T, class Session, typename Id>
        static auto remove_by_ids(Session& session, std::span<const Id> ids)
        {
            return operations(session).template remove_by_ids<T>(ids);
        }

        template <Model T, class Session>
        static auto remove_by_map(Session& session,
            std::span<const std::pair<std::string, param_value>> values)
        {
            return operations(session).template remove_by_map<T>(values);
        }

        template <Model T, class Session>
        static auto insert_batch(Session& session, std::span<T> models,
            std::size_t batch_size)
        {
            return operations(session).template insert_batch<T>(models, batch_size);
        }

        template <Model T, class Session>
        static auto update_batch(Session& session, std::span<const T> models,
            std::size_t batch_size)
        {
            return operations(session).template update_batch_by_id<T>(
                models, batch_size);
        }

        template <Model T, class Session>
        static auto save_or_update_batch(Session& session, std::span<T> models,
            std::size_t batch_size)
        {
            return operations(session).template save_or_update_batch<T>(
                models, batch_size);
        }

        template <Model T, class Session>
        static auto upsert_batch(Session& session, std::span<T> models,
            std::size_t batch_size)
        {
            return operations(session).template upsert_batch<T>(models, batch_size);
        }

        template <Model T, class Session, class Handler>
        static auto for_each(Session& session, const query_wrapper<T>& query,
            Handler handler, stream_options options)
        {
            return operations(session).template for_each<T>(
                query, std::move(handler), options);
        }

        template <Model T, class Session, class Handler>
        static auto for_each(Session& session, const query_wrapper<T>& query,
            Handler handler, stream_options options, cancel_token& cancellation)
        {
            return operations(session).template for_each<T>(query,
                std::move(handler), options, cancellation);
        }

        template <Model T, class Session, class Handler>
        static auto for_each_map(Session& session, const query_wrapper<T>& query,
            Handler handler, stream_options options)
        {
            return operations(session).template for_each_map<T>(
                query, std::move(handler), options);
        }

        template <Model T, class Session, class Handler>
        static auto for_each_map(Session& session, const query_wrapper<T>& query,
            Handler handler, stream_options options, cancel_token& cancellation)
        {
            return operations(session).template for_each_map<T>(query,
                std::move(handler), options, cancellation);
        }
    };

} // namespace detail

} // namespace cnetmod::orm
