module;

#include <cnetmod/config.hpp>
#include <cstring>

module cnetmod.protocol.postgresql;

import std;
import :connection;
import cnetmod.core.dns;
import cnetmod.core.error;
import cnetmod.coro.timer;
import cnetmod.coro.cancel;
import cnetmod.executor.async_op;
#ifdef CNETMOD_HAS_SSL
import cnetmod.core.ssl;
#endif

namespace cnetmod::postgresql {
namespace {

    // MSVC requires a machine-level tail call for task's symmetric transfer.
    // Portal streaming deliberately keeps a rich state object alive between
    // protocol actions, so schedule child tasks through the owning event loop
    // instead. This is local to the portal driver; all other task users retain
    // zero-hop symmetric transfer.
    template <typename T> class portal_task_awaiter
    {
    public:
        portal_task_awaiter(io_context& context, task<T>&& operation) noexcept
            : context_(context), operation_(std::move(operation)) {}

        auto await_ready() const noexcept -> bool
        {
            return false;
        }

        void await_suspend(std::coroutine_handle<> caller) noexcept
        {
            operation_.handle().promise().set_caller(caller);
            context_.post(operation_.handle());
        }

        auto await_resume() -> T
        {
            return operation_.handle().promise().result();
        }

    private:
        io_context& context_;
        task<T> operation_;
    };

    template <> class portal_task_awaiter<void>
    {
    public:
        portal_task_awaiter(io_context& context, task<void>&& operation) noexcept
            : context_(context), operation_(std::move(operation)) {}

        auto await_ready() const noexcept -> bool
        {
            return false;
        }

        void await_suspend(std::coroutine_handle<> caller) noexcept
        {
            operation_.handle().promise().set_caller(caller);
            context_.post(operation_.handle());
        }

        void await_resume()
        {
            operation_.handle().promise().result();
        }

    private:
        io_context& context_;
        task<void> operation_;
    };

    template <typename T>
    auto await_portal_task(io_context& context, task<T>&& operation) -> portal_task_awaiter<T>
    {
        return {context, std::move(operation)};
    }

    auto read_u16(std::span<const std::uint8_t> input) -> std::uint16_t
    {
        return (std::uint16_t(input[0]) << 8) | input[1];
    }

    auto read_u32(std::span<const std::uint8_t> input) -> std::uint32_t
    {
        return (std::uint32_t(input[0]) << 24) | (std::uint32_t(input[1]) << 16) |
            (std::uint32_t(input[2]) << 8) | input[3];
    }

    auto read_cstring(std::span<const std::uint8_t> input, std::size_t& position)
        -> std::optional<std::string>
    {
        if (position >= input.size())
            return std::nullopt;
        auto end = std::find(input.begin() + static_cast<std::ptrdiff_t>(position), input.end(), 0);
        if (end == input.end())
            return std::nullopt;
        std::string value(reinterpret_cast<const char*>(input.data() + position),
            static_cast<std::size_t>(end - (input.begin() + static_cast<std::ptrdiff_t>(position))));
        position += value.size() + 1;
        return value;
    }

    auto make_error(std::string message, std::string state = {}) -> result_set
    {
        result_set result;
        result.error_msg = std::move(message);
        result.sql_state = std::move(state);
        return result;
    }

    auto normalized_sql(std::string_view input) -> std::string
    {
        std::string out;
        out.reserve(input.size());
        bool literal{};
        for (std::size_t i = 0; i < input.size(); ++i)
        {
            // MySQL's X'ABCD' byte literal is emitted by the shared ORM formatter.
            // PostgreSQL represents the same value as decode('ABCD', 'hex').
            if (!literal && (input[i] == 'X' || input[i] == 'x') &&
                i + 2 < input.size() && input[i + 1] == '\'')
            {
                const auto end = input.find('\'', i + 2);
                if (end != std::string_view::npos)
                {
                    out += "decode('";
                    out.append(input.substr(i + 2, end - i - 2));
                    out += "', 'hex')";
                    i = end;
                    continue;
                }
            }
            const char c = input[i];
            if (c == '\'' && (i == 0 || input[i - 1] != '\\'))
                literal = !literal;
            out.push_back(!literal && c == '`' ? '"' : c);
        }
        auto replace_all = [&out](std::string_view from, std::string_view to)
        {
            std::size_t position{};
            while ((position = out.find(from, position)) != std::string::npos)
            {
                out.replace(position, from.size(), to);
                position += to.size();
            }
        };
        replace_all(" AUTO_INCREMENT", " GENERATED BY DEFAULT AS IDENTITY");
        replace_all(" TINYINT", " SMALLINT");
        replace_all(" MEDIUMINT", " INTEGER");
        replace_all(" INT ", " INTEGER ");
        replace_all(" DATETIME", " TIMESTAMP");
        replace_all(" DOUBLE ", " DOUBLE PRECISION ");
        replace_all(" YEAR", " SMALLINT");
        replace_all(" BINARY(255)", " BYTEA");
        replace_all(" VARBINARY(255)", " BYTEA");
        replace_all(" BLOB", " BYTEA");
        replace_all(" UNSIGNED", "");
        if (auto suffix = out.find(" ENGINE=InnoDB"); suffix != std::string::npos)
            out.erase(suffix);
        return out;
    }

    struct operation_guard
    {
        std::atomic_flag& flag;

        ~operation_guard()
        {
            flag.clear(std::memory_order_release);
        }
    };

    auto retryable_connect_error(const std::error_code& error) noexcept -> bool
    {
        return error == make_error_code(errc::operation_aborted) ||
            error == make_error_code(errc::connection_timed_out) ||
            error == make_error_code(errc::connection_refused) ||
            error == make_error_code(errc::connection_aborted) ||
            error == make_error_code(errc::connection_reset) ||
            error == make_error_code(errc::network_unreachable) ||
            error == make_error_code(errc::host_unreachable) ||
            error == std::errc::operation_canceled ||
            error == std::errc::timed_out ||
            error == std::errc::connection_refused ||
            error == std::errc::connection_aborted ||
            error == std::errc::connection_reset ||
            error == std::errc::network_unreachable ||
            error == std::errc::host_unreachable;
    }

} // namespace

client::client(io_context& context) : context_(context)
{
    format_options_.backslash_escapes = false;
}

client::~client() = default;

auto client::connect(connection_options options) -> task<result_set>
{
    return connect_impl(std::move(options), nullptr);
}

auto client::connect(connection_options options, cancel_token& cancellation) -> task<result_set>
{
    return connect_impl(std::move(options), &cancellation);
}

template <typename Cancellation>
auto client::connect_impl(connection_options options, Cancellation cancellation) -> task<result_set>
{
    if (operation_in_progress_.test_and_set(std::memory_order_acquire))
        co_return make_error("another PostgreSQL operation is already in progress");
    operation_guard guard{operation_in_progress_};
    if constexpr (!std::same_as<Cancellation, std::nullptr_t>)
    {
        if (cancellation->is_cancelled())
        {
            last_error_ = std::make_error_code(std::errc::operation_canceled);
            co_return make_error("PostgreSQL connect cancelled before execution");
        }
    }
    disconnect();
    options_ = std::move(options);
    if (options_.maximum_message_size < 8 || options_.maximum_message_size > 1024ULL * 1024 * 1024)
        co_return make_error("maximum_message_size is outside the supported range");

    happy_eyeballs_options connect_options;
    connect_options.connect_timeout = options_.connect_timeout;
    connect_options.socket_opts.no_delay = true;
    const auto maximum_attempts = std::max<std::size_t>(
        1, options_.maximum_connect_attempts);
    std::expected<connect_result, std::error_code> connected =
        std::unexpected(std::make_error_code(std::errc::host_unreachable));
    for (std::size_t attempt = 1; attempt <= maximum_attempts; ++attempt)
    {
        if constexpr (std::same_as<Cancellation, std::nullptr_t>)
            connected = co_await async_connect_happy_eyeballs(
                context_, options_.host, options_.port, connect_options);
        else
            connected = co_await async_connect_happy_eyeballs(
                context_, options_.host, options_.port, connect_options, *cancellation);
        if (connected || !retryable_connect_error(connected.error()) ||
            attempt == maximum_attempts)
            break;
        if constexpr (std::same_as<Cancellation, std::nullptr_t>)
            co_await async_sleep(context_, options_.connect_retry_backoff * static_cast<int>(attempt));
        else
        {
            auto waited = co_await async_timer_wait(context_,
                options_.connect_retry_backoff * static_cast<int>(attempt), *cancellation);
            if (!waited)
            {
                connected = std::unexpected(waited.error());
                break;
            }
        }
    }
    if (!connected)
    {
        last_error_ = connected.error();
        co_return make_error("connect: " + connected.error().message());
    }
    socket_ = std::move(connected->sock);

    if (options_.tls != tls_mode::disable)
    {
#ifdef CNETMOD_HAS_SSL
        auto request = detail::ssl_request();
        if (!co_await write_all(request, cancellation))
            co_return make_error("failed to send SSLRequest");
        std::uint8_t response{};
        if (!co_await read_exact(&response, 1, cancellation))
            co_return make_error("failed to read SSL negotiation response");
        if (response == 'S')
        {
            auto context = ssl_context::client();
            if (!context)
            {
                disconnect();
                co_return make_error("TLS context: " + context.error().message());
            }
            ssl_context_ = std::make_unique<ssl_context>(std::move(*context));
            const bool verify = options_.tls == tls_mode::verify_ca || options_.tls == tls_mode::verify_full;
            ssl_context_->set_verify_peer(verify);
            if (!options_.tls_ca_file.empty())
            {
                if (auto loaded = ssl_context_->load_ca_file(options_.tls_ca_file); !loaded)
                {
                    disconnect();
                    co_return make_error("failed to load PostgreSQL CA file");
                }
            }
            else if (verify)
            {
                if (auto loaded = ssl_context_->set_default_ca(); !loaded)
                {
                    disconnect();
                    co_return make_error("failed to load system CA certificates");
                }
            }
            if (!options_.tls_cert_file.empty() && !ssl_context_->load_cert_file(options_.tls_cert_file))
            {
                disconnect();
                co_return make_error("failed to load PostgreSQL client certificate");
            }
            if (!options_.tls_key_file.empty() && !ssl_context_->load_key_file(options_.tls_key_file))
            {
                disconnect();
                co_return make_error("failed to load PostgreSQL client key");
            }
            ssl_stream_ = std::make_unique<ssl_stream>(*ssl_context_, context_, socket_);
            ssl_stream_->set_connect_state();
            if (options_.tls == tls_mode::verify_full)
                ssl_stream_->set_hostname(options_.host);
            std::expected<void, std::error_code> handshake;
            if constexpr (std::same_as<Cancellation, std::nullptr_t>)
                handshake = co_await ssl_stream_->async_handshake();
            else
                handshake = co_await ssl_stream_->async_handshake(*cancellation);
            if (!handshake)
            {
                auto message = handshake.error().message();
                disconnect(handshake.error());
                co_return make_error("TLS handshake: " + message);
            }
            secure_ = true;
        }
        else if (response != 'N')
        {
            disconnect();
            co_return make_error("invalid SSL negotiation response");
        }
        else if (options_.tls != tls_mode::prefer)
        {
            disconnect();
            co_return make_error("PostgreSQL server rejected required TLS");
        }
#else
        if (options_.tls != tls_mode::prefer)
        {
            disconnect();
            co_return make_error("TLS requested but cnetmod was built without OpenSSL");
        }
#endif
    }

    auto startup = detail::startup_message(options_);
    if (!co_await write_all(startup, cancellation))
        co_return make_error("failed to send StartupMessage");
    auto authenticated = co_await authenticate(cancellation);
    if (authenticated.is_err())
        disconnect(last_error_);
    co_return authenticated;
}

auto client::reconnect() -> task<result_set>
{
    auto saved = options_;
    co_return co_await connect(std::move(saved));
}

template <typename Cancellation>
auto client::authenticate(Cancellation cancellation) -> task<result_set>
{
    detail::scram_client scram;
    bool scram_started{};
    for (;;)
    {
        auto message = co_await read_message(cancellation);
        if (!message)
            co_return make_error(message.error());
        auto payload = std::span<const std::uint8_t>(message->payload);
        if (message->type == 'R')
        {
            if (payload.size() < 4)
                co_return make_error("truncated AuthenticationRequest");
            const auto method = read_u32(payload.first(4));
            if (method == 0)
                continue;
            if (method == 3)
            {
                if (!secure_)
                    co_return make_error("cleartext password authentication is refused without TLS");
                if (!co_await write_all(detail::password_message(options_.password), cancellation))
                    co_return make_error("failed to send password");
            }
            else if (method == 5)
            {
                if (payload.size() != 8)
                    co_return make_error("invalid MD5 authentication request");
                auto password = detail::md5_password(options_.username, options_.password,
                    std::span<const std::uint8_t, 4>(payload.subspan(4, 4)));
                if (!password)
                    co_return make_error(password.error());
                if (!co_await write_all(detail::password_message(*password), cancellation))
                    co_return make_error("failed to send MD5 password");
            }
            else if (method == 10)
            {
                bool supports_sha256{};
                std::size_t position = 4;
                while (position < payload.size())
                {
                    auto mechanism = read_cstring(payload, position);
                    if (!mechanism || mechanism->empty())
                        break;
                    if (*mechanism == "SCRAM-SHA-256")
                        supports_sha256 = true;
                }
                if (!supports_sha256)
                    co_return make_error("server does not offer SCRAM-SHA-256");
                std::string first;
                try
                {
                    first = scram.begin(options_.username);
                }
                catch (const std::exception& error)
                {
                    co_return make_error(error.what());
                }
                scram_started = true;
                if (!co_await write_all(detail::scram_initial_response("SCRAM-SHA-256", first), cancellation))
                    co_return make_error("failed to send SCRAM initial response");
            }
            else if (method == 11 && scram_started)
            {
                std::string challenge(reinterpret_cast<const char*>(payload.data() + 4), payload.size() - 4);
                auto response = scram.respond(options_.password, challenge);
                if (!response)
                    co_return make_error(response.error());
                if (!co_await write_all(detail::scram_response(*response), cancellation))
                    co_return make_error("failed to send SCRAM proof");
            }
            else if (method == 12 && scram_started)
            {
                std::string final_message(reinterpret_cast<const char*>(payload.data() + 4), payload.size() - 4);
                if (auto verified = scram.verify(final_message); !verified)
                    co_return make_error(verified.error());
            }
            else
                co_return make_error(std::format("unsupported PostgreSQL authentication method {}", method));
        }
        else if (message->type == 'E')
        {
            auto error = detail::parse_error(payload);
            co_return make_error(error.message.empty() ? "PostgreSQL authentication failed" : error.message, error.sql_state);
        }
        else if (message->type == 'S')
        {
            std::size_t position{};
            auto key = read_cstring(payload, position);
            auto value = read_cstring(payload, position);
            if (key && value)
                parameters_.insert_or_assign(std::move(*key), std::move(*value));
        }
        else if (message->type == 'K' && payload.size() == 8)
        {
            process_id_ = read_u32(payload.first(4));
            secret_key_ = read_u32(payload.subspan(4));
        }
        else if (message->type == 'Z')
        {
            connected_ = true;
            transaction_failed_ = !payload.empty() && payload[0] == 'E';
            co_return result_set{};
        }
    }
}

auto client::query(std::string_view sql) -> task<result_set>
{
    if (!connected_)
        co_return make_error("not connected");
    if (operation_in_progress_.test_and_set(std::memory_order_acquire))
        co_return make_error("another PostgreSQL operation is already in progress");
    operation_guard guard{operation_in_progress_};
    auto command = detail::simple_query_message(normalized_sql(sql));
    if (!co_await write_all(command))
        co_return make_error("failed to send query");
    co_return co_await collect_results();
}

auto client::query(std::string_view sql, cancel_token& cancellation) -> task<result_set>
{
    if (!connected_)
        co_return make_error("not connected");
    if (operation_in_progress_.test_and_set(std::memory_order_acquire))
        co_return make_error("another PostgreSQL operation is already in progress");
    operation_guard guard{operation_in_progress_};
    if (cancellation.is_cancelled())
    {
        last_error_ = std::make_error_code(std::errc::operation_canceled);
        co_return make_error("PostgreSQL query cancelled before execution");
    }
    auto command = detail::simple_query_message(normalized_sql(sql));
    if (!co_await write_all(command, &cancellation))
        co_return make_error("failed to send query");
    co_return co_await collect_results(&cancellation);
}

auto client::execute(std::string_view sql) -> task<result_set>
{
    if (options_.statement_cache_capacity > 0U &&
        sql.find(';') == std::string_view::npos &&
        sql.size() >= 7U &&
        ((sql[0] == 'S' || sql[0] == 's') &&
         (sql[1] == 'E' || sql[1] == 'e') &&
         (sql[2] == 'L' || sql[2] == 'l') &&
         (sql[3] == 'E' || sql[3] == 'e') &&
         (sql[4] == 'C' || sql[4] == 'c') &&
         (sql[5] == 'T' || sql[5] == 't') &&
         (sql[6] == ' ' || sql[6] == '\t' || sql[6] == '\n')))
    {
        return execute(with_params(sql, {}));
    }
    return query(sql);
}

auto client::execute(parameterized_query parameters) -> task<result_set>
{
    co_return co_await execute_raw(std::move(parameters), {});
}

auto client::execute_raw(parameterized_query parameters, raw_row_sink sink) -> task<result_set>
{
    if (!connected_)
        co_return make_error("not connected");
    if (operation_in_progress_.test_and_set(std::memory_order_acquire))
        co_return make_error("another PostgreSQL operation is already in progress");
    operation_guard guard{operation_in_progress_};

    // Fast path: transparent raw-SQL lookup avoids normalized_sql() allocation,
    // 12-pass compatibility scanning, and parameter counting on every hit.
    const auto cached = statement_cache_.find(parameters.query);
    const bool reuse = cached != statement_cache_.end();
    std::string sql;
    std::string name;
    std::size_t expected_params{};
    if (reuse)
    {
        expected_params = cached->second.param_count;
        if (expected_params != parameters.args.size())
            co_return make_error("PostgreSQL parameter count mismatch");
        name = cached->second.name;
    }
    else
    {
        sql = normalized_sql(parameters.query);
        expected_params = detail::count_postgresql_parameters(sql);
        if (expected_params != parameters.args.size())
            co_return make_error("PostgreSQL parameter count mismatch");
        if (statement_cache_.size() < options_.statement_cache_capacity)
            name = std::format("cnetmod_q{}", ++statement_counter_);
    }

    const cached_statement* cached_meta =
        (reuse && cached != statement_cache_.end() && !cached->second.oids.empty())
            ? &cached->second
            : nullptr;
    auto messages = detail::extended_query_messages(
        name, sql, parameters.args, !reuse, cached_meta == nullptr);
    if (messages.size() > options_.maximum_message_size)
        co_return make_error("parameterized query exceeds maximum_message_size");
    if (!co_await write_all(messages))
        co_return make_error("failed to send parameterized query");
    parse_completed_ = false;
    auto result = co_await collect_results(nullptr, cached_meta, sink);
    if (!name.empty())
    {
        // 26000: the statement no longer exists (DEALLOCATE / DISCARD).
        // 0A000: its cached plan no longer matches the schema.
        if (reuse && (result.sql_state == "26000" || result.sql_state == "0A000"))
            statement_cache_.erase(cached);
        else if (!reuse && parse_completed_)
        {
            std::vector<std::uint32_t> oids;
            oids.reserve(result.columns.size());
            for (const auto& col : result.columns)
                oids.push_back(col.native_type);
            statement_cache_.emplace(std::string{parameters.query},
                cached_statement{std::move(name), expected_params,
                    std::move(oids), result.columns, result.rows.size()});
        }
        else if (reuse && cached != statement_cache_.end() &&
            !result.is_err() && result.rows.size() > cached->second.row_hint)
        {
            cached->second.row_hint = result.rows.size();
        }
    }
    co_return result;
}

auto client::execute_batch(std::span<const parameterized_query> queries,
    std::span<const raw_row_sink> sinks)
    -> task<std::vector<result_set>>
{
    std::vector<result_set> results;
    if (queries.empty())
        co_return results;
    results.resize(queries.size());

    if (!connected_)
    {
        for (auto& r : results)
            r = make_error("not connected");
        co_return results;
    }
    if (operation_in_progress_.test_and_set(std::memory_order_acquire))
    {
        for (auto& r : results)
            r = make_error("another PostgreSQL operation is already in progress");
        co_return results;
    }
    operation_guard guard{operation_in_progress_};

    struct batch_item
    {
        std::string_view raw_sql;
        std::string stmt_name;
        std::size_t param_count{};
        bool parsed_now{};
        bool cached_before{};
        const cached_statement* cached_meta{};
    };

    std::vector<batch_item> items;
    items.reserve(queries.size());
    std::unordered_map<std::string_view, cached_statement> pending_in_batch;
    std::vector<std::uint8_t> combined;
    combined.reserve(queries.size() * 64U);

    for (std::size_t i = 0; i < queries.size(); ++i)
    {
        const auto& q = queries[i];
        std::string sql;
        std::string name;
        std::size_t expected_params{};
        bool parse_now = false;
        bool cached_before = false;
        const cached_statement* cached_meta = nullptr;

        if (auto it = statement_cache_.find(q.query); it != statement_cache_.end())
        {
            name = it->second.name;
            expected_params = it->second.param_count;
            cached_before = true;
            if (!it->second.oids.empty())
                cached_meta = &it->second;
        }
        else if (auto pit = pending_in_batch.find(q.query); pit != pending_in_batch.end())
        {
            name = pit->second.name;
            expected_params = pit->second.param_count;
        }
        else
        {
            sql = normalized_sql(q.query);
            expected_params = detail::count_postgresql_parameters(sql);
            parse_now = true;
            if (statement_cache_.size() + pending_in_batch.size() < options_.statement_cache_capacity)
            {
                name = std::format("cnetmod_q{}", ++statement_counter_);
                pending_in_batch.emplace(
                    q.query, cached_statement{name, expected_params, {}, {}, 0U});
            }
        }

        if (expected_params != q.args.size())
        {
            for (auto& r : results)
                r = make_error("PostgreSQL parameter count mismatch");
            co_return results;
        }

        const auto before_len = combined.size();
        detail::append_extended_query_messages(
            combined, name, sql, q.args, parse_now, cached_meta == nullptr);
        if (combined.size() - before_len > options_.maximum_message_size)
        {
            for (auto& r : results)
                r = make_error("parameterized query exceeds maximum_message_size");
            co_return results;
        }
        items.push_back({q.query, std::move(name), expected_params,
            parse_now, cached_before, cached_meta});
    }

    if (!co_await write_all(combined))
    {
        for (auto& r : results)
            r = make_error("failed to send pipelined PostgreSQL batch");
        co_return results;
    }

    for (std::size_t i = 0; i < queries.size(); ++i)
    {
        parse_completed_ = false;
        const auto& item = items[i];
        const raw_row_sink sink = i < sinks.size() ? sinks[i] : raw_row_sink{};
        results[i] = co_await collect_results(nullptr, item.cached_meta, sink);
        if (!item.stmt_name.empty())
        {
            if (item.cached_before &&
                (results[i].sql_state == "26000" || results[i].sql_state == "0A000"))
            {
                if (auto it = statement_cache_.find(item.raw_sql); it != statement_cache_.end())
                    statement_cache_.erase(it);
            }
            else if (item.parsed_now && parse_completed_)
            {
                std::vector<std::uint32_t> oids;
                oids.reserve(results[i].columns.size());
                for (const auto& col : results[i].columns)
                    oids.push_back(col.native_type);
                statement_cache_.emplace(std::string{item.raw_sql},
                    cached_statement{item.stmt_name, item.param_count,
                        std::move(oids), results[i].columns, results[i].rows.size()});
            }
            else if (item.cached_before && !results[i].is_err())
            {
                if (auto it = statement_cache_.find(item.raw_sql);
                    it != statement_cache_.end() &&
                    results[i].rows.size() > it->second.row_hint)
                    it->second.row_hint = results[i].rows.size();
            }
        }
        if (!connected_)
        {
            for (std::size_t j = i + 1; j < queries.size(); ++j)
                results[j] = make_error("PostgreSQL connection lost during pipeline");
            break;
        }
    }

    co_return results;
}

auto client::prepare(std::string_view sql, std::string name)
    -> task<std::expected<prepared_statement, std::string>>
{
    if (!connected_)
        co_return std::unexpected("not connected");
    if (operation_in_progress_.test_and_set(std::memory_order_acquire))
        co_return std::unexpected("another PostgreSQL operation is already in progress");
    operation_guard guard{operation_in_progress_};
    if (name.empty())
        name = std::format("cnetmod_{}", ++statement_counter_);
    if (name.find('\0') != std::string::npos)
        co_return std::unexpected("statement name contains NUL");
    const auto normalized = normalized_sql(sql);
    const auto parameter_count = detail::count_postgresql_parameters(normalized);
    if (parameter_count > 65535)
        co_return std::unexpected("PostgreSQL supports at most 65535 statement parameters");
    auto messages = detail::prepare_statement_messages(name, normalized);
    if (messages.size() > options_.maximum_message_size)
        co_return std::unexpected("prepared statement exceeds maximum_message_size");
    if (!co_await write_all(messages))
        co_return std::unexpected("failed to send Parse message");
    auto result = co_await collect_results();
    if (result.is_err())
        co_return std::unexpected(result.error_msg);
    co_return prepared_statement{std::move(name), normalized, parameter_count};
}

auto client::execute(const prepared_statement& statement,
    std::span<const param_value> parameters) -> task<result_set>
{
    if (!connected_)
        co_return make_error("not connected");
    if (!statement.valid())
        co_return make_error("invalid prepared statement");
    if (parameters.size() != statement.parameter_count)
        co_return make_error("prepared statement parameter count mismatch");
    if (operation_in_progress_.test_and_set(std::memory_order_acquire))
        co_return make_error("another PostgreSQL operation is already in progress");
    operation_guard guard{operation_in_progress_};
    auto messages = detail::extended_query_messages(statement.name, {}, parameters, false);
    if (!co_await write_all(messages))
        co_return make_error("failed to bind prepared statement");
    co_return co_await collect_results();
}

auto client::close_statement(const prepared_statement& statement) -> task<result_set>
{
    if (!connected_)
        co_return make_error("not connected");
    if (operation_in_progress_.test_and_set(std::memory_order_acquire))
        co_return make_error("another PostgreSQL operation is already in progress");
    operation_guard guard{operation_in_progress_};
    std::vector<std::uint8_t> message{'C', 0, 0, 0, 0, 'S'};
    message.insert(message.end(), statement.name.begin(), statement.name.end());
    message.push_back(0);
    const auto length = static_cast<std::uint32_t>(message.size() - 1);
    message[1] = static_cast<std::uint8_t>(length >> 24);
    message[2] = static_cast<std::uint8_t>(length >> 16);
    message[3] = static_cast<std::uint8_t>(length >> 8);
    message[4] = static_cast<std::uint8_t>(length);
    message.insert(message.end(), {'S', 0, 0, 0, 4});
    if (!co_await write_all(message))
        co_return make_error("failed to close prepared statement");
    co_return co_await collect_results();
}

auto client::copy_from(std::string_view copy_sql, copy_data_source source)
    -> task<result_set>
{
    if (!connected_)
        co_return make_error("not connected");
    if (!source)
        co_return make_error("COPY source callback is empty");
    if (operation_in_progress_.test_and_set(std::memory_order_acquire))
        co_return make_error("another PostgreSQL operation is already in progress");
    operation_guard guard{operation_in_progress_};
    if (!co_await write_all(detail::simple_query_message(normalized_sql(copy_sql))))
        co_return make_error("failed to start COPY FROM STDIN");
    auto response = co_await read_message();
    if (!response)
        co_return make_error(response.error());
    if (response->type == 'E')
    {
        auto error = detail::parse_error(response->payload);
        co_return make_error(error.message, error.sql_state);
    }
    if (response->type != 'G')
        co_return make_error("server did not enter COPY FROM STDIN mode");
    std::string copy_failure;
    for (;;)
    {
        std::optional<std::vector<std::uint8_t>> chunk;
        try
        {
            chunk = co_await source();
        }
        catch (const std::exception& error)
        {
            copy_failure = error.what();
            break;
        }
        catch (...)
        {
            copy_failure = "COPY source callback failed";
            break;
        }
        if (!chunk)
            break;
        if (chunk->size() + 4 > options_.maximum_message_size)
        {
            copy_failure = "COPY data chunk exceeds maximum_message_size";
            break;
        }
        std::vector<std::uint8_t> message{'d', 0, 0, 0, 0};
        const auto length = static_cast<std::uint32_t>(chunk->size() + 4);
        message[1] = static_cast<std::uint8_t>(length >> 24);
        message[2] = static_cast<std::uint8_t>(length >> 16);
        message[3] = static_cast<std::uint8_t>(length >> 8);
        message[4] = static_cast<std::uint8_t>(length);
        message.insert(message.end(), chunk->begin(), chunk->end());
        if (!co_await write_all(message))
            co_return make_error("failed to stream COPY data");
    }
    if (!copy_failure.empty())
    {
        std::vector<std::uint8_t> fail{'f', 0, 0, 0, 0};
        fail.insert(fail.end(), copy_failure.begin(), copy_failure.end());
        fail.push_back(0);
        const auto length = static_cast<std::uint32_t>(fail.size() - 1);
        fail[1] = static_cast<std::uint8_t>(length >> 24);
        fail[2] = static_cast<std::uint8_t>(length >> 16);
        fail[3] = static_cast<std::uint8_t>(length >> 8);
        fail[4] = static_cast<std::uint8_t>(length);
        if (!co_await write_all(fail))
            co_return make_error("failed to abort COPY FROM STDIN");
        auto aborted = co_await collect_results();
        if (aborted.error_msg.empty())
            aborted.error_msg = std::move(copy_failure);
        co_return aborted;
    }
    const std::array<std::uint8_t, 5> done{'c', 0, 0, 0, 4};
    if (!co_await write_all(done))
        co_return make_error("failed to finish COPY FROM STDIN");
    co_return co_await collect_results();
}

auto client::copy_to(std::string_view copy_sql, copy_data_sink sink)
    -> task<result_set>
{
    if (!connected_)
        co_return make_error("not connected");
    if (!sink)
        co_return make_error("COPY sink callback is empty");
    if (operation_in_progress_.test_and_set(std::memory_order_acquire))
        co_return make_error("another PostgreSQL operation is already in progress");
    operation_guard guard{operation_in_progress_};
    if (!co_await write_all(detail::simple_query_message(normalized_sql(copy_sql))))
        co_return make_error("failed to start COPY TO STDOUT");
    result_set result;
    bool copy_started{};
    std::exception_ptr sink_failure;
    for (;;)
    {
        auto message = co_await read_message();
        if (!message)
            co_return make_error(message.error());
        if (message->type == 'H')
            copy_started = true;
        else if (message->type == 'd')
        {
            if (!copy_started)
                co_return make_error("COPY data received before CopyOutResponse");
            if (!sink_failure)
            {
                try
                {
                    co_await sink(message->payload);
                }
                catch (...)
                {
                    sink_failure = std::current_exception();
                }
            }
        }
        else if (message->type == 'C')
        {
            std::size_t position{};
            auto tag = read_cstring(std::span<const std::uint8_t>(message->payload), position);
            if (tag)
                result.info = *tag;
        }
        else if (message->type == 'E')
        {
            auto error = detail::parse_error(message->payload);
            result.error_msg = error.message;
            result.sql_state = error.sql_state;
        }
        else if (message->type == 'Z')
        {
            if (sink_failure)
                std::rethrow_exception(sink_failure);
            co_return result;
        }
    }
}

auto client::drain_until_ready() -> task<bool>
{
    for (;;)
    {
        auto message = co_await read_message();
        if (!message)
            co_return false;
        if (message->type == 'Z')
            co_return true;
    }
}

auto client::abort_streaming_portal(std::string_view portal) -> task<void>
{
    if (!co_await write_all(detail::streaming_portal_close_messages(portal)))
    {
        disconnect();
        co_return;
    }
    if (!co_await drain_until_ready())
        disconnect();
}

auto client::deliver_batch(std::vector<row>& batch,
    const std::function<task<void>(std::span<const row>)>& consume)
    -> task<std::exception_ptr>
{
    if (batch.empty())
        co_return nullptr;
    try
    {
        co_await consume(std::span<const row>(batch));
    }
    catch (...)
    {
        batch.clear();
        co_return std::current_exception();
    }
    batch.clear();
    co_return nullptr;
}

struct client::streaming_portal_state
{
    streaming_portal_state(std::size_t requested_batch_size,
        std::function<task<void>(std::span<const row>)> batch_consumer)
        : consume(std::move(batch_consumer)), batch_size(requested_batch_size)
    {
        batch.reserve(batch_size);
    }

    result_set result;
    std::vector<std::uint32_t> oids;
    std::vector<row> batch;
    std::function<task<void>(std::span<const row>)> consume;
    std::size_t batch_size;
    bool command_complete{};
    bool completed{};
    bool transaction_failed{};
};

auto client::parse_streaming_row_description(std::span<const std::uint8_t> payload,
    result_set& result, std::vector<std::uint32_t>& oids) const -> std::optional<std::string>
{
    if (payload.size() < 2)
        return "truncated RowDescription";
    const auto count = read_u16(payload.first(2));
    if (count > options_.maximum_column_count)
        return "PostgreSQL column limit exceeded";
    result.columns.clear();
    oids.clear();
    result.columns.reserve(count);
    oids.reserve(count);
    std::size_t position = 2;
    for (std::uint16_t i = 0; i < count; ++i)
    {
        auto name = read_cstring(payload, position);
        if (!name || position + 18 > payload.size())
            return "invalid RowDescription";
        column_meta column;
        column.name = *name;
        column.original_name = *name;
        position += 6;
        const auto oid = read_u32(payload.subspan(position, 4));
        position += 4;
        column.native_type = oid;
        oids.push_back(oid);
        const auto width = read_u16(payload.subspan(position, 2));
        position += 2;
        column.type_size = width == 0xffff ? -1 : static_cast<std::int16_t>(width);
        column.type_modifier = static_cast<std::int32_t>(read_u32(payload.subspan(position, 4)));
        position += 4;
        column.format_code = static_cast<std::int16_t>(read_u16(payload.subspan(position, 2)));
        position += 2;
        result.columns.push_back(std::move(column));
    }
    return std::nullopt;
}

auto client::parse_streaming_data_row(std::span<const std::uint8_t> payload,
    const std::vector<std::uint32_t>& oids) const -> std::expected<row, std::string>
{
    if (payload.size() < 2)
        return std::unexpected("truncated DataRow");
    const auto count = read_u16(payload.first(2));
    if (count != oids.size())
        return std::unexpected("DataRow column count mismatch");
    std::size_t position = 2;
    row values;
    values.reserve(count);
    for (std::size_t i = 0; i < count; ++i)
    {
        if (position + 4 > payload.size())
            return std::unexpected("truncated DataRow field length");
        const auto length = read_u32(payload.subspan(position, 4));
        position += 4;
        if (length == 0xffffffffU)
        {
            values.push_back(field_value::null());
            continue;
        }
        if (length > payload.size() - position)
            return std::unexpected("invalid DataRow field length");
        std::string_view value(reinterpret_cast<const char*>(payload.data() + position), length);
        values.push_back(detail::decode_text_field(oids[i], value));
        position += length;
    }
    return values;
}

void client::parse_streaming_command_complete(std::span<const std::uint8_t> payload, result_set& result)
{
    std::size_t position{};
    if (auto tag = read_cstring(payload, position))
    {
        result.info = *tag;
        if (auto split = tag->find_last_of(' '); split != std::string::npos)
            (void)std::from_chars(tag->data() + split + 1, tag->data() + tag->size(), result.affected_rows);
    }
}

enum class client::streaming_portal_action : std::uint8_t
{
    none,
    abort,
    deliver,
    deliver_and_continue,
    deliver_and_synchronize,
    synchronize,
    complete,
};

auto client::advance_streaming_portal_state(streaming_portal_state& state,
    const detail::backend_message& message) const -> streaming_portal_action
{
    const auto payload = std::span<const std::uint8_t>(message.payload);
    switch (message.type)
    {
    case 'T':
        if (auto error = parse_streaming_row_description(payload, state.result, state.oids))
        {
            state.result = make_error(std::move(*error));
            return streaming_portal_action::abort;
        }
        return streaming_portal_action::none;
    case 'D':
    {
        auto values = parse_streaming_data_row(payload, state.oids);
        if (!values)
        {
            state.result = make_error(values.error());
            return streaming_portal_action::abort;
        }
        state.batch.push_back(std::move(*values));
        return state.batch.size() == state.batch_size ? streaming_portal_action::deliver : streaming_portal_action::none;
    }
    case 's':
        return streaming_portal_action::deliver_and_continue;
    case 'C':
        parse_streaming_command_complete(payload, state.result);
        state.command_complete = true;
        return streaming_portal_action::deliver_and_synchronize;
    case 'E':
    {
        auto error = detail::parse_error(payload);
        state.result.error_msg = std::move(error.message);
        state.result.sql_state = std::move(error.sql_state);
        return streaming_portal_action::synchronize;
    }
    case 'Z':
        state.completed = true;
        state.transaction_failed = !payload.empty() && payload[0] == 'E';
        if (!state.command_complete && state.result.error_msg.empty())
            state.result.error_msg = "streaming portal ended without CommandComplete";
        return streaming_portal_action::complete;
    default:
        return streaming_portal_action::none;
    }
}

auto client::run_streaming_portal(std::string_view portal, streaming_portal_state& state) -> task<void>
{
    for (;;)
    {
        streaming_portal_action action{};
        {
            auto message = co_await await_portal_task(context_, read_message());
            if (!message)
            {
                disconnect();
                state.result = make_error(std::move(message.error()));
                state.completed = true;
                action = streaming_portal_action::complete;
            }
            else
                action = advance_streaming_portal_state(state, *message);
        }
        if (action == streaming_portal_action::abort)
        {
            co_await await_portal_task(context_, abort_streaming_portal(portal));
            co_return;
        }
        if (action == streaming_portal_action::deliver ||
            action == streaming_portal_action::deliver_and_continue ||
            action == streaming_portal_action::deliver_and_synchronize)
        {
            auto callback_failure = co_await await_portal_task(context_,
                deliver_batch(state.batch, state.consume));
            if (callback_failure)
            {
                co_await await_portal_task(context_, abort_streaming_portal(portal));
                std::rethrow_exception(callback_failure);
            }
        }
        if (action == streaming_portal_action::deliver_and_continue)
        {
            if (!co_await await_portal_task(context_,
                    write_all(detail::streaming_portal_continue_messages(portal,
                        static_cast<std::uint32_t>(state.batch_size)))))
            {
                disconnect();
                state.result = make_error("failed to continue streaming portal");
                co_return;
            }
        }
        if (action == streaming_portal_action::deliver_and_synchronize ||
            action == streaming_portal_action::synchronize)
        {
            if (!co_await await_portal_task(context_, write_all(detail::synchronization_message())))
            {
                disconnect();
                state.result = make_error("failed to synchronize streaming portal");
                co_return;
            }
        }
        if (state.completed)
        {
            transaction_failed_ = state.transaction_failed;
            co_return;
        }
    }
}

auto client::query_batches(std::string_view sql, std::size_t batch_size,
    std::function<task<void>(std::span<const row>)> consume) -> task<result_set>
{
    if (batch_size == 0 || batch_size > std::numeric_limits<std::uint32_t>::max() || !consume)
        co_return make_error("invalid query batch consumer");
    if (!connected_)
        co_return make_error("not connected");
    if (operation_in_progress_.test_and_set(std::memory_order_acquire))
        co_return make_error("another PostgreSQL operation is already in progress");
    operation_guard guard{operation_in_progress_};

    const std::string portal = std::format("cnetmod_stream_{}", ++statement_counter_);
    streaming_portal_state state{batch_size, std::move(consume)};
    bool started{};
    {
        auto start = detail::streaming_portal_start_messages(portal, normalized_sql(sql),
            static_cast<std::uint32_t>(batch_size));
        started = co_await await_portal_task(context_, write_all(start));
    }
    if (!started)
        co_return make_error("failed to start streaming portal");
    co_await await_portal_task(context_, run_streaming_portal(portal, state));
    co_return std::move(state.result);
}

auto client::cancel_current_operation() -> task<result_set>
{
    if (!connected_ || process_id_ == 0 || secret_key_ == 0)
        co_return make_error("no active PostgreSQL backend key is available");
    happy_eyeballs_options connect_options;
    connect_options.connect_timeout = options_.connect_timeout;
    connect_options.socket_opts.no_delay = true;
    auto connection = co_await async_connect_happy_eyeballs(
        context_, options_.host, options_.port, connect_options);
    if (!connection)
        co_return make_error("cancel connect: " + connection.error().message());
    std::array<std::uint8_t, 16> request{};
    auto write_u32 = [&request](std::size_t offset, std::uint32_t value)
    {
        request[offset] = static_cast<std::uint8_t>(value >> 24);
        request[offset + 1] = static_cast<std::uint8_t>(value >> 16);
        request[offset + 2] = static_cast<std::uint8_t>(value >> 8);
        request[offset + 3] = static_cast<std::uint8_t>(value);
    };
    write_u32(0, 16);
    write_u32(4, 80877102);
    write_u32(8, process_id_);
    write_u32(12, secret_key_);
    auto sent = co_await async_write_all(context_, connection->sock,
        const_buffer{request.data(), request.size()});
    connection->sock.close();
    if (!sent)
        co_return make_error("failed to send PostgreSQL CancelRequest: " + sent.error().message());
    co_return result_set{};
}

template <typename Cancellation>
auto client::collect_results(Cancellation cancellation,
    const cached_statement* cached_meta, raw_row_sink sink) -> task<result_set>
{
    result_set result;
    std::vector<std::uint32_t> oids;
    const std::vector<std::uint32_t>* active_oids = &oids;
    if (cached_meta != nullptr && !cached_meta->oids.empty())
    {
        active_oids = &cached_meta->oids;
        if (!sink)
        {
            result.columns = cached_meta->columns;
            if (cached_meta->row_hint > 0U)
                result.rows.reserve(cached_meta->row_hint);
        }
    }
    std::size_t streamed_rows = 0U;
    std::optional<detail::backend_message> owned;
    for (;;)
    {
        char type{};
        std::span<const std::uint8_t> payload;
        bool buffered = false;
        if constexpr (std::same_as<Cancellation, std::nullptr_t>)
            buffered = take_buffered_message(type, payload);
        else
            buffered = !cancellation->is_cancelled() && take_buffered_message(type, payload);
        if (!buffered)
        {
            auto message = co_await read_message(cancellation);
            if (!message)
                co_return make_error(message.error());
            owned = std::move(*message);
            type = owned->type;
            payload = owned->payload;
        }
        if (type == 'T')
        {
            if (payload.size() < 2)
                co_return make_error("truncated RowDescription");
            const auto count = read_u16(payload.first(2));
            if (count > options_.maximum_column_count)
                co_return make_error("PostgreSQL column limit exceeded");
            result.columns.clear();
            oids.clear();
            active_oids = &oids;
            result.columns.reserve(count);
            oids.reserve(count);
            std::size_t position = 2;
            for (std::uint16_t i = 0; i < count; ++i)
            {
                auto name = read_cstring(payload, position);
                if (!name || position + 18 > payload.size())
                    co_return make_error("invalid RowDescription");
                column_meta column;
                column.name = *name;
                column.original_name = *name;
                const auto table_oid = read_u32(payload.subspan(position, 4));
                position += 4;
                const auto attribute = read_u16(payload.subspan(position, 2));
                position += 2;
                (void)table_oid;
                (void)attribute;
                const auto oid = read_u32(payload.subspan(position, 4));
                position += 4;
                column.native_type = oid;
                oids.push_back(oid);
                const auto width = read_u16(payload.subspan(position, 2));
                position += 2;
                column.type_size = width == 0xffff ? -1 : static_cast<std::int16_t>(width);
                column.type_modifier = static_cast<std::int32_t>(read_u32(payload.subspan(position, 4)));
                position += 4;
                column.format_code = static_cast<std::int16_t>(read_u16(payload.subspan(position, 2)));
                position += 2;
                result.columns.push_back(std::move(column));
            }
        }
        else if (type == 'D')
        {
            if (sink)
            {
                if (streamed_rows >= options_.maximum_row_count)
                    co_return make_error("PostgreSQL row limit exceeded");
                if (payload.size() < 2)
                    co_return make_error("truncated DataRow");
                const auto count = read_u16(payload.first(2));
                if (count != active_oids->size())
                    co_return make_error("DataRow column count mismatch");
                std::size_t position = 2;
                std::array<std::optional<std::string_view>, 16> stack_fields;
                std::vector<std::optional<std::string_view>> heap_fields;
                std::optional<std::string_view>* fields = stack_fields.data();
                if (count > stack_fields.size())
                {
                    heap_fields.resize(count);
                    fields = heap_fields.data();
                }
                for (std::size_t i = 0; i < count; ++i)
                {
                    if (position + 4 > payload.size())
                        co_return make_error("truncated DataRow field length");
                    const auto length = read_u32(payload.subspan(position, 4));
                    position += 4;
                    if (length == 0xffffffffU)
                    {
                        fields[i] = std::nullopt;
                        continue;
                    }
                    if (length > payload.size() - position)
                        co_return make_error("invalid DataRow field length");
                    fields[i] = std::string_view(
                        reinterpret_cast<const char*>(payload.data() + position), length);
                    position += length;
                }
                sink(raw_row_view{fields, count});
                ++streamed_rows;
                continue;
            }
            if (result.rows.size() >= options_.maximum_row_count)
                co_return make_error("PostgreSQL row limit exceeded");
            if (payload.size() < 2)
                co_return make_error("truncated DataRow");
            const auto count = read_u16(payload.first(2));
            if (count != active_oids->size())
                co_return make_error("DataRow column count mismatch");
            std::size_t position = 2;
            row values;
            values.reserve(count);
            for (std::size_t i = 0; i < count; ++i)
            {
                if (position + 4 > payload.size())
                    co_return make_error("truncated DataRow field length");
                const auto length = read_u32(payload.subspan(position, 4));
                position += 4;
                if (length == 0xffffffffU)
                {
                    values.push_back(field_value::null());
                    continue;
                }
                if (length > payload.size() - position)
                    co_return make_error("invalid DataRow field length");
                std::string_view value(reinterpret_cast<const char*>(payload.data() + position), length);
                values.push_back(detail::decode_text_field((*active_oids)[i], value));
                position += length;
            }
            result.rows.push_back(std::move(values));
        }
        else if (type == 'C')
        {
            if (sink)
                continue;
            std::size_t position{};
            auto tag = read_cstring(payload, position);
            if (tag)
            {
                result.info = *tag;
                auto split = tag->find_last_of(' ');
                if (split != std::string::npos)
                {
                    std::uint64_t count{};
                    auto parsed = std::from_chars(tag->data() + split + 1, tag->data() + tag->size(), count);
                    if (parsed.ec == std::errc{})
                        result.affected_rows = count;
                }
            }
        }
        else if (type == 'E')
        {
            auto error = detail::parse_error(payload);
            result.error_msg = error.message.empty() ? "PostgreSQL query failed" : error.message;
            if (!error.detail.empty())
                result.error_msg += ": " + error.detail;
            result.sql_state = error.sql_state;
        }
        else if (type == 'S')
        {
            std::size_t position{};
            auto key = read_cstring(payload, position);
            auto value = read_cstring(payload, position);
            if (key && value)
                parameters_.insert_or_assign(std::move(*key), std::move(*value));
        }
        else if (type == 'K' && payload.size() == 8)
        {
            process_id_ = read_u32(payload.first(4));
            secret_key_ = read_u32(payload.subspan(4));
        }
        else if (type == '1')
            parse_completed_ = true;
        else if (type == 'Z')
        {
            transaction_failed_ = !payload.empty() && payload[0] == 'E';
            if (!result.rows.empty() && !result.rows.front().empty())
            {
                const auto& value = result.rows.front().front();
                if (value.is_int64() && value.get_int64() >= 0)
                    result.last_insert_id = static_cast<std::uint64_t>(value.get_int64());
                else if (value.is_uint64())
                    result.last_insert_id = value.get_uint64();
            }
            co_return result;
        }
    }
}

auto client::terminate() -> task<void>
{
    if (connected_)
    {
        auto message = detail::terminate_message();
        (void)co_await write_all(message);
#ifdef CNETMOD_HAS_SSL
        if (ssl_stream_)
            (void)co_await ssl_stream_->async_shutdown();
#endif
    }
    disconnect();
    co_return;
}

auto client::terminate(cancel_token& cancellation) -> task<std::expected<void, std::error_code>>
{
    if (operation_in_progress_.test_and_set(std::memory_order_acquire))
        co_return std::unexpected(std::make_error_code(std::errc::operation_in_progress));
    operation_guard guard{operation_in_progress_};
    if (cancellation.is_cancelled())
        co_return std::unexpected(std::make_error_code(std::errc::operation_canceled));
    if (connected_)
    {
        auto message = detail::terminate_message();
        if (!co_await write_all(message, &cancellation))
            co_return std::unexpected(last_error_ ? last_error_ : std::make_error_code(std::errc::io_error));
#ifdef CNETMOD_HAS_SSL
        if (ssl_stream_)
        {
            auto shutdown = co_await ssl_stream_->async_shutdown(cancellation);
            if (!shutdown)
            {
                const auto error = shutdown.error();
                disconnect(error);
                co_return std::unexpected(error);
            }
        }
#endif
    }
    disconnect();
    co_return {};
}

/**
 * @brief Selects cancellable transport at compile time without a shared token slot.
 */
template <typename Cancellation>
auto client::write_all(std::span<const std::uint8_t> bytes, Cancellation cancellation) -> task<bool>
{
    if (bytes.empty() || bytes.size() > options_.maximum_message_size)
    {
        disconnect(std::make_error_code(std::errc::message_size));
        co_return false;
    }
    const_buffer buffer{bytes.data(), bytes.size()};
#ifdef CNETMOD_HAS_SSL
    if (ssl_stream_)
    {
        std::expected<void, std::error_code> written;
        if constexpr (std::same_as<Cancellation, std::nullptr_t>)
            written = co_await ssl_stream_->async_write_all(buffer);
        else
            written = co_await ssl_stream_->async_write_all(buffer, *cancellation);
        if (!written)
        {
            disconnect(written.error());
            co_return false;
        }
        co_return true;
    }
#endif
    std::expected<void, std::error_code> written;
    if constexpr (std::same_as<Cancellation, std::nullptr_t>)
        written = co_await async_write_all(context_, socket_, buffer);
    else
        written = co_await async_write_all(context_, socket_, buffer, *cancellation);
    if (!written)
    {
        disconnect(written.error());
        co_return false;
    }
    co_return true;
}

template <typename Cancellation>
auto client::read_exact(std::uint8_t* destination, std::size_t length, Cancellation cancellation) -> task<bool>
{
    std::size_t received{};
    while (received < length)
    {
        if constexpr (!std::same_as<Cancellation, std::nullptr_t>)
        {
            if (cancellation->is_cancelled())
            {
                disconnect(std::make_error_code(
                    cancellation->reason() == cancellation_reason::deadline_exceeded
                        ? std::errc::timed_out : std::errc::operation_canceled));
                co_return false;
            }
        }
        const auto available = receive_end_ - receive_begin_;
        if (available != 0)
        {
            const auto count = std::min(available, length - received);
            std::copy_n(receive_buffer_.data() + receive_begin_, count, destination + received);
            receive_begin_ += count;
            received += count;
            continue;
        }
        // Read ahead across backend message boundaries, retaining surplus for
        // the next header. Never wait for the buffer to become full.
        mutable_buffer buffer{receive_buffer_.data(), receive_buffer_.size()};
        std::expected<std::size_t, std::error_code> part;
#ifdef CNETMOD_HAS_SSL
        if (ssl_stream_)
        {
            if constexpr (std::same_as<Cancellation, std::nullptr_t>)
                part = co_await ssl_stream_->async_read(buffer);
            else
                part = co_await ssl_stream_->async_read(buffer, *cancellation);
        }
        else
#endif
        {
            if constexpr (std::same_as<Cancellation, std::nullptr_t>)
                part = co_await async_read(context_, socket_, buffer);
            else
                part = co_await async_read(context_, socket_, buffer, *cancellation);
        }
        if (!part || *part == 0)
        {
            disconnect(part ? std::make_error_code(std::errc::connection_reset) : part.error());
            co_return false;
        }
        receive_begin_ = 0;
        receive_end_ = *part;
    }
    co_return true;
}

template <typename Cancellation>
auto client::read_message(Cancellation cancellation) -> task<std::expected<detail::backend_message, std::string>>
{
    std::array<std::uint8_t, 5> header{};
    if (!co_await read_exact(header.data(), header.size(), cancellation))
        co_return std::unexpected("connection lost while reading PostgreSQL message");
    const auto length = read_u32(std::span<const std::uint8_t>(header).subspan(1));
    if (length < 4 || length > options_.maximum_message_size)
    {
        disconnect();
        co_return std::unexpected("invalid PostgreSQL message length");
    }
    std::vector<std::uint8_t> wire(length + 1);
    std::copy(header.begin(), header.end(), wire.begin());
    if (length > 4 && !co_await read_exact(wire.data() + 5, length - 4, cancellation))
        co_return std::unexpected("connection lost while reading PostgreSQL payload");
    co_return detail::parse_message(wire);
}

auto client::take_buffered_message(char& type, std::span<const std::uint8_t>& payload) noexcept -> bool
{
    const auto available = receive_end_ - receive_begin_;
    if (available < 5)
        return false;
    const auto* header = receive_buffer_.data() + receive_begin_;
    const auto length = read_u32(std::span<const std::uint8_t>(header + 1, 4));
    // Invalid lengths are left for read_message, which reports and disconnects.
    if (length < 4 || length > options_.maximum_message_size || available - 1 < length)
        return false;
    type = static_cast<char>(header[0]);
    payload = std::span<const std::uint8_t>(header + 5, length - 4);
    receive_begin_ += std::size_t{length} + 1;
    return true;
}

void client::disconnect(std::error_code error) noexcept
{
    receive_begin_ = receive_end_ = 0;
    connected_ = false;
    secure_ = false;
    transaction_failed_ = false;
    last_error_ = error;
    parameters_.clear();
    // Server-side statements belong to the closed session.
    statement_cache_.clear();
    process_id_ = 0;
    secret_key_ = 0;
#ifdef CNETMOD_HAS_SSL
    ssl_stream_.reset();
    ssl_context_.reset();
#endif
    socket_.close();
}

auto client::is_open() const noexcept -> bool
{
    return connected_ && socket_.is_open();
}

auto client::secure_channel() const noexcept -> bool
{
    return secure_;
}

auto client::last_error() const noexcept -> std::error_code
{
    return last_error_;
}

auto client::current_format_opts() const noexcept -> const format_options&
{
    return format_options_;
}

auto client::server_parameters() const noexcept -> const std::unordered_map<std::string, std::string>&
{
    return parameters_;
}

auto client::backend_process_id() const noexcept -> std::uint32_t
{
    return process_id_;
}

auto client::backend_secret_key() const noexcept -> std::uint32_t
{
    return secret_key_;
}

void client::append_insert_returning(std::string& sql, std::string_view column) const
{
    sql += " RETURNING \"";
    for (char c : column)
    {
        if (c == '"')
            sql += "\"\"";
        else
            sql.push_back(c);
    }
    sql += '"';
}

} // namespace cnetmod::postgresql
