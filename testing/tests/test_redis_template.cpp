#include "test_framework.hpp"

import std;
import cnetmod.protocol.redis;
import cnetmod.core.address;
import cnetmod.core.buffer;
import cnetmod.core.net_init;
import cnetmod.core.socket;
import cnetmod.coro.cancel;
import cnetmod.coro.spawn;
import cnetmod.coro.task;
import cnetmod.coro.timer;
import cnetmod.executor.async_op;
import cnetmod.instrumentation.tracing;
import cnetmod.io.io_context;

namespace {

struct decimal_codec
{
    template <typename T>
    static auto decode(std::string_view input) -> std::expected<T, std::error_code>
    {
        T value{};
        const auto end = input.data() + input.size();
        const auto [cursor, error] = std::from_chars(input.data(), end, value);
        if (error != std::errc{} || cursor != end)
            return std::unexpected(std::make_error_code(std::errc::invalid_argument));
        return value;
    }

    template <typename T>
    static auto encode(T value) -> std::expected<std::string, std::error_code>
    {
        return std::to_string(value);
    }
};

struct scripted_step
{
    cnetmod::redis::request expected;
    std::vector<std::string> reply_fragments;
};

[[nodiscard]] auto command(std::initializer_list<std::string_view> arguments)
    -> cnetmod::redis::request
{
    cnetmod::redis::request result;
    std::vector<std::string> copied;
    copied.reserve(arguments.size());
    for (const auto argument : arguments)
        copied.emplace_back(argument);
    (void)result.push(copied);
    return result;
}

[[nodiscard]] auto pipeline(
    std::initializer_list<std::initializer_list<std::string_view>> commands)
    -> cnetmod::redis::request
{
    cnetmod::redis::request result;
    for (const auto arguments : commands)
    {
        std::vector<std::string> copied;
        copied.reserve(arguments.size());
        for (const auto argument : arguments)
            copied.emplace_back(argument);
        (void)result.push(copied);
    }
    return result;
}

auto read_request(cnetmod::io_context& io, cnetmod::socket& peer,
    std::string_view expected) -> cnetmod::task<bool>
{
    std::string received(expected.size(), '\0');
    std::size_t offset = 0;
    while (offset < received.size())
    {
        auto result = co_await cnetmod::async_read(io, peer,
            cnetmod::mutable_buffer{
                received.data() + offset, received.size() - offset});
        if (!result || *result == 0U)
            co_return false;
        offset += *result;
    }
    co_return received == expected;
}

auto write_fragments(cnetmod::io_context& io, cnetmod::socket& peer,
    const std::vector<std::string>& fragments) -> cnetmod::task<bool>
{
    for (std::size_t index = 0; index < fragments.size(); ++index)
    {
        const auto& fragment = fragments[index];
        auto written = co_await cnetmod::async_write_all(io, peer,
            cnetmod::const_buffer{fragment.data(), fragment.size()});
        if (!written)
            co_return false;
        if (index + 1U < fragments.size())
            co_await cnetmod::async_sleep(io, std::chrono::milliseconds{1});
    }
    co_return true;
}

auto read_resp_line(cnetmod::io_context& io, cnetmod::socket& peer)
    -> cnetmod::task<std::optional<std::string>>
{
    std::string line;
    while (line.size() < 8192U)
    {
        char character{};
        auto read = co_await cnetmod::async_read(
            io, peer, cnetmod::mutable_buffer{&character, 1});
        if (!read || *read == 0U)
            co_return std::nullopt;
        line.push_back(character);
        if (line.size() >= 2U && line.ends_with("\r\n"))
        {
            line.resize(line.size() - 2U);
            co_return line;
        }
    }
    co_return std::nullopt;
}

auto read_resp_command(cnetmod::io_context& io, cnetmod::socket& peer)
    -> cnetmod::task<std::optional<std::vector<std::string>>>
{
    auto header = co_await read_resp_line(io, peer);
    if (!header || header->empty() || header->front() != '*')
        co_return std::nullopt;
    std::size_t count{};
    const auto [count_end, count_error] = std::from_chars(
        header->data() + 1, header->data() + header->size(), count);
    if (count_error != std::errc{} ||
        count_end != header->data() + header->size())
        co_return std::nullopt;

    std::vector<std::string> arguments;
    arguments.reserve(count);
    for (std::size_t index = 0; index < count; ++index)
    {
        auto bulk = co_await read_resp_line(io, peer);
        if (!bulk || bulk->empty() || bulk->front() != '$')
            co_return std::nullopt;
        std::size_t length{};
        const auto [length_end, length_error] = std::from_chars(
            bulk->data() + 1, bulk->data() + bulk->size(), length);
        if (length_error != std::errc{} ||
            length_end != bulk->data() + bulk->size())
            co_return std::nullopt;
        std::string value(length + 2U, '\0');
        std::size_t offset = 0;
        while (offset < value.size())
        {
            auto read = co_await cnetmod::async_read(io, peer,
                cnetmod::mutable_buffer{
                    value.data() + offset, value.size() - offset});
            if (!read || *read == 0U)
                co_return std::nullopt;
            offset += *read;
        }
        if (!value.ends_with("\r\n"))
            co_return std::nullopt;
        value.resize(length);
        arguments.push_back(std::move(value));
    }
    co_return arguments;
}

[[nodiscard]] auto pool_parameters(std::uint16_t port)
    -> cnetmod::redis::pool_params
{
    return {.host = "127.0.0.1",
        .port = port,
        .resp3 = false,
        .initial_size = 1,
        .max_size = 1,
        .connect_timeout = std::chrono::seconds{1},
        .pool_timeout = std::chrono::seconds{1},
        .retry_interval = std::chrono::milliseconds{10},
        .ping_interval = std::chrono::hours{1}};
}

} // namespace

TEST(redis_template_distributed_lock_uses_owner_checked_atomic_scripts)
{
    cnetmod::net_init network;
    auto io = cnetmod::make_io_context();
    auto listener = cnetmod::socket::create(
        cnetmod::address_family::ipv4, cnetmod::socket_type::stream);
    ASSERT_TRUE(listener.has_value());
    ASSERT_TRUE(listener->bind(cnetmod::endpoint{
                                   cnetmod::ipv4_address::loopback(), 0})
            .has_value());
    ASSERT_TRUE(listener->listen().has_value());
    const auto endpoint = listener->local_endpoint();
    ASSERT_TRUE(endpoint.has_value());
    if (!listener || !endpoint)
        return;

    cnetmod::redis::connection_pool pool{*io,
        pool_parameters(endpoint->port())};
    cnetmod::redis::redis_template redis{pool,
        {.ns = {.prefix = "app:"}}, {}, {}, io.get()};
    bool server_ok = false;
    bool exercise_ok = false;
    bool run_finished = false;
    bool server_finished = false;

    auto server = [&]() -> cnetmod::task<void>
    {
        auto peer = co_await cnetmod::async_accept(*io, *listener);
        if (!peer)
        {
            server_finished = true;
            co_return;
        }
        std::string owner_token;
        for (std::size_t step = 0; step < 5U; ++step)
        {
            auto arguments = co_await read_resp_command(*io, *peer);
            if (!arguments || arguments->size() < 5U ||
                (*arguments)[0] != "EVAL")
            {
                server_finished = true;
                co_return;
            }
            const auto& script = (*arguments)[1];
            const auto is_acquire = script.contains("'SET'") &&
                script.contains("'INCR'");
            const auto is_renew = script.contains("'PEXPIRE'");
            const auto is_release = script.contains("'DEL'");
            bool valid = false;
            std::string response;
            if (step == 0U || step == 3U || step == 4U)
            {
                valid = is_acquire && arguments->size() == 7U &&
                    (*arguments)[2] == "2" &&
                    (*arguments)[3] == "app:job" &&
                    (*arguments)[4] == "app:job:fence" &&
                    (*arguments)[5].size() == 32U;
                if (step == 0U)
                {
                    owner_token = (*arguments)[5];
                    valid = valid && (*arguments)[6] == "1500";
                    response = ":41\r\n";
                }
                else if (step == 3U)
                    response = ":0\r\n";
                else
                    response = ":42\r\n";
            }
            else if (step == 1U)
            {
                valid = is_renew && arguments->size() == 6U &&
                    (*arguments)[2] == "1" &&
                    (*arguments)[3] == "app:job" &&
                    (*arguments)[4] == owner_token &&
                    (*arguments)[5] == "2500";
                response = ":1\r\n";
            }
            else
            {
                valid = is_release && arguments->size() == 5U &&
                    (*arguments)[2] == "1" &&
                    (*arguments)[3] == "app:job" &&
                    (*arguments)[4] == owner_token;
                response = ":1\r\n";
            }
            if (!valid || !(co_await write_fragments(*io, *peer, {response})))
            {
                server_finished = true;
                co_return;
            }
        }
        server_ok = true;
        server_finished = true;
    };
    auto runner = [&]() -> cnetmod::task<void>
    {
        co_await pool.async_run();
        run_finished = true;
    };
    auto exercise = [&]() -> cnetmod::task<void>
    {
        auto acquired = co_await redis.try_lock(
            "job", std::chrono::milliseconds{1500});
        auto renewed = acquired && *acquired
            ? co_await (**acquired).renew(std::chrono::milliseconds{2500})
            : std::expected<bool, std::error_code>{false};
        auto released = acquired && *acquired
            ? co_await (**acquired).release()
            : std::expected<bool, std::error_code>{false};
        auto released_twice = acquired && *acquired
            ? co_await (**acquired).release()
            : std::expected<bool, std::error_code>{false};
        auto busy = co_await redis.try_lock(
            "job", std::chrono::milliseconds{1500});
        auto successor = co_await redis.try_lock(
            "job", std::chrono::milliseconds{1500});
        exercise_ok = acquired && *acquired && renewed && *renewed &&
            released && *released && released_twice && !*released_twice &&
            !(**acquired).owns_lock() &&
            (**acquired).fencing_token() == 41U && busy && !*busy &&
            successor && *successor &&
            (**successor).fencing_token() == 42U;

        co_await pool.cancel();
        while (!run_finished || !server_finished)
            co_await cnetmod::async_sleep(
                *io, std::chrono::milliseconds{1});
        io->stop();
    };

    cnetmod::spawn(*io, server());
    cnetmod::spawn(*io, runner());
    cnetmod::spawn(*io, exercise());
    io->run();
    ASSERT_TRUE(server_ok);
    ASSERT_TRUE(exercise_ok);
}

TEST(redis_template_distributed_lock_waits_with_bounded_retry)
{
    cnetmod::net_init network;
    auto io = cnetmod::make_io_context();
    auto listener = cnetmod::socket::create(
        cnetmod::address_family::ipv4, cnetmod::socket_type::stream);
    ASSERT_TRUE(listener.has_value());
    ASSERT_TRUE(listener->bind(cnetmod::endpoint{
                                   cnetmod::ipv4_address::loopback(), 0})
            .has_value());
    ASSERT_TRUE(listener->listen().has_value());
    const auto endpoint = listener->local_endpoint();
    ASSERT_TRUE(endpoint.has_value());
    if (!listener || !endpoint)
        return;

    cnetmod::redis::connection_pool pool{*io,
        pool_parameters(endpoint->port())};
    cnetmod::redis::redis_template redis{pool,
        {.ns = {.prefix = "app:"}}, {}, {}, io.get()};
    bool server_ok = false;
    bool exercise_ok = false;
    bool run_finished = false;
    bool server_finished = false;

    auto server = [&]() -> cnetmod::task<void>
    {
        auto peer = co_await cnetmod::async_accept(*io, *listener);
        if (!peer)
        {
            server_finished = true;
            co_return;
        }
        for (std::size_t step = 0; step < 3U; ++step)
        {
            auto arguments = co_await read_resp_command(*io, *peer);
            const auto acquire = step < 2U;
            const auto valid = arguments && !arguments->empty() &&
                (*arguments)[0] == "EVAL" &&
                (acquire
                        ? arguments->size() == 7U &&
                            (*arguments)[1].contains("'SET'") &&
                            (*arguments)[3] == "app:waited"
                        : arguments->size() == 5U &&
                            (*arguments)[1].contains("'DEL'") &&
                            (*arguments)[3] == "app:waited");
            const auto response = step == 0U
                ? ":0\r\n"
                : (step == 1U ? ":7\r\n" : ":1\r\n");
            if (!valid || !(co_await write_fragments(*io, *peer, {std::string{response}})))
            {
                server_finished = true;
                co_return;
            }
        }
        server_ok = true;
        server_finished = true;
    };
    auto runner = [&]() -> cnetmod::task<void>
    {
        co_await pool.async_run();
        run_finished = true;
    };
    auto exercise = [&]() -> cnetmod::task<void>
    {
        auto acquired = co_await redis.lock("waited",
            {.lease = std::chrono::seconds{5},
                .wait_timeout = std::chrono::milliseconds{200},
                .retry_interval = std::chrono::milliseconds{1},
                .retry_jitter = 0.0});
        auto released = acquired
            ? co_await acquired->release()
            : std::expected<bool, std::error_code>{false};
        exercise_ok = acquired && acquired->owns_lock() == false &&
            acquired->fencing_token() == 7U && released && *released;
        co_await pool.cancel();
        while (!run_finished || !server_finished)
            co_await cnetmod::async_sleep(
                *io, std::chrono::milliseconds{1});
        io->stop();
    };

    cnetmod::spawn(*io, server());
    cnetmod::spawn(*io, runner());
    cnetmod::spawn(*io, exercise());
    io->run();
    ASSERT_TRUE(server_ok);
    ASSERT_TRUE(exercise_ok);
}

TEST(redis_template_normalizes_values_collections_scans_pipeline_and_spans)
{
    cnetmod::net_init network;
    auto io = cnetmod::make_io_context();
    auto listener = cnetmod::socket::create(
        cnetmod::address_family::ipv4, cnetmod::socket_type::stream);
    ASSERT_TRUE(listener.has_value());
    ASSERT_TRUE(listener->bind(cnetmod::endpoint{
                                   cnetmod::ipv4_address::loopback(), 0})
            .has_value());
    ASSERT_TRUE(listener->listen().has_value());
    const auto endpoint = listener->local_endpoint();
    ASSERT_TRUE(endpoint.has_value());
    if (!listener || !endpoint)
        return;

    const std::string large(13000, 'L');
    const auto large_wire = "$13000\r\n" + large + "\r\n";
    const auto mget_wire = "*2\r\n" + large_wire + "$-1\r\n";
    std::vector<scripted_step> steps;
    steps.push_back({command({"GET", "app:missing"}), {"$-1\r\n"}});
    steps.push_back({command({"SET", "app:typed", "42", "EX", "9"}), {"+OK\r\n"}});
    steps.push_back({command({"GET", "app:typed"}), {"$2\r\n42\r\n"}});
    steps.push_back({command({"GET", "app:bad-value"}), {"$3\r\nbad\r\n"}});
    steps.push_back({command({"GET", "app:large"}),
        {large_wire.substr(0, 6300), large_wire.substr(6300)}});
    steps.push_back({command({"GETEX", "app:session", "EX", "9"}),
        {"$6\r\nactive\r\n"}});
    steps.push_back({command({"EVAL", "return 1", "2", "app:old", "app:new",
                                "payload", "9"}),
        {":1\r\n"}});
    steps.push_back({command({"SET", "app:value", "saved", "EX", "9"}),
        {"+OK\r\n"}});
    steps.push_back({command({"DEL", "app:value"}), {":1\r\n"}});
    steps.push_back({command({"EXISTS", "app:value"}), {":0\r\n"}});
    steps.push_back({command({"INCRBY", "app:counter", "4"}), {":5\r\n"}});
    steps.push_back({command({"EXPIRE", "app:counter", "7"}), {":1\r\n"}});
    steps.push_back({command({"PTTL", "app:counter"}), {":-1\r\n"}});
    steps.push_back({command({"MGET", "app:large", "app:missing"}),
        {mget_wire.substr(0, 6400), mget_wire.substr(6400)}});
    steps.push_back({pipeline({{"HSET", "app:hash", "field", "value"},
                         {"EXPIRE", "app:hash", "5"}}),
        {":1\r\n:1\r\n"}});
    steps.push_back(
        {command({"HGET", "app:hash", "missing"}), {"$-1\r\n"}});
    steps.push_back({command({"HGETALL", "app:hash"}),
        {"%2\r\n$1\r\na\r\n$1\r\n1\r\n$1\r\nb\r\n$1\r\n2\r\n"}});
    steps.push_back({command({"HDEL", "app:hash", "field"}), {":1\r\n"}});
    steps.push_back({pipeline({{"SADD", "app:set", "a"},
                         {"EXPIRE", "app:set", "9"}}),
        {":1\r\n:1\r\n"}});
    steps.push_back({command({"SREM", "app:set", "a"}), {":1\r\n"}});
    steps.push_back({command({"SISMEMBER", "app:set", "a"}), {":0\r\n"}});
    steps.push_back({command({"SSCAN", "app:set", "0", "COUNT", "2"}),
        {"*2\r\n$1\r\n7\r\n*3\r\n$1\r\na\r\n$1\r\nb\r\n$1\r\na\r\n"}});
    steps.push_back({command({"SSCAN", "app:set", "7", "COUNT", "2"}),
        {"*2\r\n$1\r\n0\r\n*2\r\n$1\r\nb\r\n$1\r\nc\r\n"}});
    steps.push_back({pipeline({{"GET", "app:a"}, {"GET", "app:b"},
                         {"INCRBY", "app:c", "1"},
                         {"private-secret", "app:key"}}),
        {"$1\r\nx\r\n-WRONGTYPE hidden-detail\r\n:2\r\n+OK\r\n"}});

    const auto create = command({"XGROUP", "CREATE", "app:q", "g", "0", "MKSTREAM"});
    steps.push_back({create, {"-BUSYGROUP Consumer Group name already exists\r\n"}});
    steps.push_back({create, {"+BUSYGROUP\r\n"}});
    steps.push_back({create, {"-WRONGTYPE unexpected value\r\n"}});
    steps.push_back({command({"XADD", "app:q", "MAXLEN", "=", "20", "1-0", "k", "v"}),
        {"$3\r\n1-0\r\n"}});
    steps.push_back({command({"XREADGROUP", "GROUP", "g", "c", "COUNT", "100", "STREAMS", "app:q", ">"}),
        {"*-1\r\n"}});
    steps.push_back({command({"XREADGROUP", "GROUP", "g", "c", "COUNT", "5", "BLOCK", "75",
        "STREAMS", "app:q", ">"}), {"_\r\n"}});
    steps.push_back({command({"XACK", "app:q", "g", "1-0", "2-0"}), {":1\r\n"}});
    const auto read = command({"XREADGROUP", "GROUP", "g", "c", "COUNT", "1", "STREAMS", "app:q", ">"});
    steps.push_back({read, {"*1\r\n*2\r\n$5\r\napp:q\r\n*1\r\n*2\r\n$3\r\n1-0\r\n",
        "*2\r\n$1\r\nk\r\n$1\r\nv\r\n"}});
    const auto claim = command({"XAUTOCLAIM", "app:q", "g", "c", "20", "0-0", "COUNT", "1"});
    steps.push_back({claim, {"*2\r\n$3\r\n2-0\r\n*0\r\n"}});
    steps.push_back({claim, {"*3\r\n$3\r\n0-0\r\n*0\r\n*1\r\n$3\r\n1-0\r\n"}});
    steps.push_back({read, {"%1\r\n$5\r\napp:q\r\n*1\r\n*2\r\n$3\r\n1-0\r\n*1\r\n$1\r\nk\r\n"}});

    cnetmod::redis::connection_pool pool{*io,
        pool_parameters(endpoint->port())};
    std::vector<cnetmod::instrumentation::completed_span> spans;
    cnetmod::instrumentation::span_exporter exporter =
        [&](const cnetmod::instrumentation::completed_span& span)
    {
        spans.push_back(span);
    };
    cnetmod::redis::redis_template redis{pool,
        {.ns = {.prefix = "app:"},
            .default_ttl = std::chrono::seconds{9},
            .scan_page = 2,
            .scan_limit = 10},
        cnetmod::instrumentation::new_root_context(), exporter};

    bool server_ok = false;
    bool exercise_ok = false;
    bool run_finished = false;
    bool server_finished = false;
    std::size_t completed_steps = 0;

    auto server = [&]() -> cnetmod::task<void>
    {
        auto peer = co_await cnetmod::async_accept(*io, *listener);
        if (!peer)
        {
            server_finished = true;
            co_return;
        }
        for (const auto& step : steps)
        {
            if (!(co_await read_request(*io, *peer, step.expected.payload())) ||
                !(co_await write_fragments(*io, *peer, step.reply_fragments)))
            {
                pool.request_stop();
                server_finished = true;
                co_return;
            }
            ++completed_steps;
        }
        server_ok = true;
        server_finished = true;
    };
    auto runner = [&]() -> cnetmod::task<void>
    {
        co_await pool.async_run();
        run_finished = true;
    };
    auto exercise = [&]() -> cnetmod::task<void>
    {
        auto missing = co_await redis.get_as<int, decimal_codec>("missing");
        auto typed_saved = co_await redis.set_as<int, decimal_codec>("typed", 42);
        cnetmod::cancel_token cancellation;
        auto typed_loaded = co_await redis.get_as<int, decimal_codec>("typed", cancellation);
        auto invalid = co_await redis.get_as<int, decimal_codec>("bad-value");
        auto loaded = co_await redis.get("large");
        auto touched = co_await redis.getex(
            "session", std::chrono::seconds{9});
        const std::vector<std::string> script_keys{"old", "new"};
        const std::vector<std::string> script_arguments{"payload", "9"};
        auto scripted = co_await redis.eval_integer(
            "return 1", script_keys, script_arguments);
        auto saved = co_await redis.set("value", "saved");
        auto deleted = co_await redis.del("value");
        auto present = co_await redis.exists("value");
        auto incremented = co_await redis.incr("counter", 4);
        auto expired = co_await redis.expire("counter", std::chrono::seconds{7});
        auto remaining = co_await redis.pttl("counter");
        const std::vector<std::string> keys{"large", "missing"};
        auto values = co_await redis.mget(keys);
        auto inserted = co_await redis.hset(
            "hash", "field", "value", std::chrono::seconds{5});
        auto hash_missing = co_await redis.hget("hash", "missing");
        auto hash = co_await redis.hgetall("hash");
        auto hash_deleted = co_await redis.hdel("hash", "field");
        auto member_added = co_await redis.sadd("set", "a");
        auto member_removed = co_await redis.srem("set", "a");
        auto member_present = co_await redis.sismember("set", "a");
        auto members = co_await redis.sscan_all("set");
        auto batch = redis.pipeline();
        batch.get("a").get("b").incr("c");
        std::vector<std::string> advanced{"private-secret", "app:key"};
        batch.raw_command(advanced);
        auto piped = co_await redis.execute(batch);
        const auto existing = co_await redis.xgroup_create("q", "g");
        const auto invalid_status = co_await redis.xgroup_create("q", "g");
        const auto rejected = co_await redis.xgroup_create("q", "g");
        const cnetmod::redis::xadd_options trim{.maxlen = 20, .approximate = false, .id = "1-0"};
        const cnetmod::redis::stream_fields input{{"k", "v"}};
        const auto added = co_await redis.xadd("q", input, trim);
        const auto poll = co_await redis.xreadgroup("q", "g", "c");
        const auto blocked = co_await redis.xreadgroup("q", "g", "c",
            {.count = 5, .block = std::chrono::milliseconds{75}});
        const std::vector<std::string> ids{"1-0", "2-0"};
        const auto acked = co_await redis.xack("q", "g", ids);
        const auto entries = co_await redis.xreadgroup("q", "g", "c", 1);
        const auto idle = std::chrono::milliseconds{20};
        const auto older = co_await redis.xautoclaim("q", "g", "c", idle, "0-0", 1);
        const auto newer = co_await redis.xautoclaim("q", "g", "c", idle, "0-0", 1);
        const auto malformed = co_await redis.xreadgroup("q", "g", "c", 1);
        const cnetmod::redis::stream_fields fields{{"k", "v"}};
        const bool streams_ok = existing && !*existing && !invalid_status && !rejected &&
            rejected.error() == cnetmod::redis::make_error_code(cnetmod::redis::redis_errc::resp3_simple_error) &&
            added && *added == "1-0" && poll && poll->empty() &&
            blocked && blocked->empty() && acked && *acked == 1 && entries && entries->size() == 1 &&
            entries->front().id == "1-0" && entries->front().fields == fields &&
            older && older->next == "2-0" && older->deleted_ids.empty() &&
            newer && newer->next == "0-0" && newer->deleted_ids == std::vector<std::string>{"1-0"} &&
            !malformed;

        exercise_ok = streams_ok && missing && !*missing && typed_saved &&
            typed_loaded && *typed_loaded && **typed_loaded == 42 &&
            !invalid && invalid.error() == std::errc::invalid_argument && loaded && *loaded &&
            **loaded == large && touched && *touched && **touched == "active" &&
            scripted && *scripted == 1 && saved && deleted && *deleted && present &&
            !*present && incremented && *incremented == 5 && expired &&
            *expired && remaining && *remaining &&
            **remaining == std::chrono::milliseconds{-1} && values &&
            values->size() == 2U && (*values)[0] && *(*values)[0] == large &&
            !(*values)[1] && inserted && *inserted && hash_missing &&
            !*hash_missing && hash && hash->size() == 2U &&
            *hash == std::vector<std::pair<std::string, std::string>>({{"a", "1"}, {"b", "2"}}) &&
            hash_deleted && *hash_deleted && member_added && *member_added &&
            member_removed && *member_removed && member_present &&
            !*member_present && members &&
            *members == std::vector<std::string>({"a", "b", "c"}) && piped &&
            piped->size() == 4U && (*piped)[0] && !(*piped)[1] &&
            (*piped)[1].error() == cnetmod::redis::make_error_code(cnetmod::redis::redis_errc::resp3_simple_error) &&
            (*piped)[2] && (*piped)[3];

        co_await pool.cancel();
        while (!run_finished || !server_finished)
            co_await cnetmod::async_sleep(*io, std::chrono::milliseconds{1});
        io->stop();
    };

    cnetmod::spawn(*io, server());
    cnetmod::spawn(*io, runner());
    cnetmod::spawn(*io, exercise());
    io->run();

    ASSERT_TRUE(server_ok);
    ASSERT_EQ(completed_steps, steps.size());
    ASSERT_TRUE(exercise_ok);
    ASSERT_TRUE(spans.size() >= steps.size());
    bool saw_get = false;
    bool saw_failed_pipeline_item = false;
    for (const auto& span : spans)
    {
        for (const auto& [name, value] : span.attributes)
        {
            ASSERT_FALSE(value.contains("app:"));
            ASSERT_FALSE(value.contains("hidden-detail"));
            if (name == "db.system.name")
                ASSERT_EQ(value, std::string{"redis"});
            if (name == "db.operation.name" && value == "GET")
                saw_get = true;
        }
        saw_failed_pipeline_item = saw_failed_pipeline_item || span.failed;
    }
    ASSERT_TRUE(saw_get);
    ASSERT_TRUE(saw_failed_pipeline_item);
}

TEST(redis_template_cancellation_discards_partial_connection_and_recovers)
{
    cnetmod::net_init network;
    auto io = cnetmod::make_io_context();
    auto listener = cnetmod::socket::create(
        cnetmod::address_family::ipv4, cnetmod::socket_type::stream);
    ASSERT_TRUE(listener.has_value());
    ASSERT_TRUE(listener->bind(cnetmod::endpoint{
                                   cnetmod::ipv4_address::loopback(), 0})
            .has_value());
    ASSERT_TRUE(listener->listen().has_value());
    const auto endpoint = listener->local_endpoint();
    ASSERT_TRUE(endpoint.has_value());
    if (!listener || !endpoint)
        return;

    cnetmod::redis::connection_pool pool{*io,
        pool_parameters(endpoint->port())};
    cnetmod::redis::redis_template redis{pool,
        {.ns = {.prefix = "app:"}}};
    const auto expected = command({"GET", "app:blocked"});
    bool first_closed = false;
    bool replacement_used = false;
    bool timed_out = false;
    bool recovered = false;
    bool run_finished = false;
    bool server_finished = false;

    auto server = [&]() -> cnetmod::task<void>
    {
        auto first = co_await cnetmod::async_accept(*io, *listener);
        if (first && co_await read_request(*io, *first, expected.payload()))
        {
            constexpr std::string_view partial = "$13000\r\npartial";
            (void)co_await cnetmod::async_write_all(*io, *first,
                cnetmod::const_buffer{partial.data(), partial.size()});
            char byte{};
            auto closed = co_await cnetmod::async_read(*io, *first,
                cnetmod::mutable_buffer{&byte, 1});
            first_closed = !closed || *closed == 0U;
        }
        auto replacement = co_await cnetmod::async_accept(*io, *listener);
        if (replacement &&
            co_await read_request(*io, *replacement, expected.payload()))
        {
            constexpr std::string_view response = "$2\r\nok\r\n";
            replacement_used = co_await write_fragments(
                *io, *replacement, {std::string{response}});
        }
        server_finished = true;
    };
    auto runner = [&]() -> cnetmod::task<void>
    {
        co_await pool.async_run();
        run_finished = true;
    };
    auto exercise = [&]() -> cnetmod::task<void>
    {
        cnetmod::cancel_token first;
        auto interrupted = co_await cnetmod::with_timeout(*io,
            std::chrono::milliseconds{20}, redis.get("blocked", first), first);
        timed_out = !interrupted &&
            interrupted.error() == std::make_error_code(std::errc::timed_out);
        cnetmod::cancel_token second;
        auto loaded = co_await cnetmod::with_timeout(*io,
            std::chrono::seconds{1}, redis.get("blocked", second), second);
        recovered = loaded && *loaded && **loaded == "ok";
        co_await pool.cancel();
        while (!run_finished || !server_finished)
            co_await cnetmod::async_sleep(*io, std::chrono::milliseconds{1});
        io->stop();
    };

    cnetmod::spawn(*io, server());
    cnetmod::spawn(*io, runner());
    cnetmod::spawn(*io, exercise());
    io->run();
    ASSERT_TRUE(timed_out);
    ASSERT_TRUE(first_closed);
    ASSERT_TRUE(replacement_used);
    ASSERT_TRUE(recovered);
}

TEST(redis_template_unreachable_pool_respects_pool_timeout)
{
    cnetmod::net_init network;
    auto io = cnetmod::make_io_context();
    auto reserved = cnetmod::socket::create(
        cnetmod::address_family::ipv4, cnetmod::socket_type::stream);
    ASSERT_TRUE(reserved);
    ASSERT_TRUE(reserved->bind(cnetmod::endpoint{
        cnetmod::ipv4_address::loopback(), 0}));
    auto endpoint = reserved->local_endpoint();
    ASSERT_TRUE(endpoint);
    auto params = pool_parameters(endpoint->port());
    params.connect_timeout = std::chrono::milliseconds{25};
    params.pool_timeout = std::chrono::milliseconds{50};
    params.retry_interval = std::chrono::milliseconds{10};
    cnetmod::redis::connection_pool pool{*io, params};
    cnetmod::redis::redis_template redis{pool};
    bool timed_out = false;
    bool explicit_timed_out = false;
    bool within_budget = false;
    bool finished = false;
    bool exercised = false;
    auto runner = [&]() -> cnetmod::task<void>
    {
        co_await pool.async_run();
        finished = true;
    };
    auto exercise = [&]() -> cnetmod::task<void>
    {
        const auto start = std::chrono::steady_clock::now();
        auto result = co_await redis.get("unreachable");
        const auto elapsed = std::chrono::steady_clock::now() - start;
        timed_out = !result && result.error() == std::errc::timed_out;
        within_budget = elapsed < std::chrono::milliseconds{500};
        cnetmod::cancel_token token;
        auto explicit_result = co_await redis.get("unreachable", token);
        explicit_timed_out = !explicit_result &&
            explicit_result.error() == std::errc::timed_out;
        co_await pool.cancel();
        exercised = true;
    };
    auto watchdog = [&]() -> cnetmod::task<void>
    {
        co_await cnetmod::async_sleep(*io, std::chrono::milliseconds{500});
        pool.request_stop();
        while (!finished || !exercised)
            co_await cnetmod::async_sleep(*io, std::chrono::milliseconds{1});
        io->stop();
    };
    cnetmod::spawn(*io, runner());
    cnetmod::spawn(*io, exercise());
    cnetmod::spawn(*io, watchdog());
    io->run();
    ASSERT_TRUE(timed_out);
    ASSERT_TRUE(explicit_timed_out);
    ASSERT_TRUE(within_budget);
}

TEST(redis_template_silent_server_respects_operation_timeout)
{
    cnetmod::net_init network;
    auto io = cnetmod::make_io_context();
    auto listener = cnetmod::socket::create(
        cnetmod::address_family::ipv4, cnetmod::socket_type::stream);
    ASSERT_TRUE(listener);
    ASSERT_TRUE(listener->bind(cnetmod::endpoint{
        cnetmod::ipv4_address::loopback(), 0}));
    ASSERT_TRUE(listener->listen());
    auto endpoint = listener->local_endpoint();
    ASSERT_TRUE(endpoint);
    cnetmod::redis::connection_pool pool{*io, pool_parameters(endpoint->port())};
    cnetmod::redis::redis_template redis{pool,
        {.operation_timeout = std::chrono::milliseconds{40}}};
    const auto expected = command({"GET", "silent"});
    bool timed_out = false;
    bool server_closed = false;
    bool run_finished = false;
    bool server_finished = false;
    cnetmod::socket* active_peer = nullptr;
    auto server = [&]() -> cnetmod::task<void>
    {
        auto peer = co_await cnetmod::async_accept(*io, *listener);
        if (peer)
        {
            active_peer = &*peer;
            if (co_await read_request(*io, *peer, expected.payload()))
            {
                char byte{};
                auto closed = co_await cnetmod::async_read(*io, *peer,
                    cnetmod::mutable_buffer{&byte, 1});
                server_closed = !closed || *closed == 0U;
            }
            active_peer = nullptr;
        }
        server_finished = true;
    };
    auto runner = [&]() -> cnetmod::task<void>
    {
        co_await pool.async_run();
        run_finished = true;
    };
    auto exercise = [&]() -> cnetmod::task<void>
    {
        auto result = co_await redis.get("silent");
        timed_out = !result && result.error() == std::errc::timed_out;
        co_await pool.cancel();
    };
    auto watchdog = [&]() -> cnetmod::task<void>
    {
        co_await cnetmod::async_sleep(*io, std::chrono::milliseconds{500});
        if (active_peer)
            active_peer->close();
        pool.request_stop();
        while (!run_finished || !server_finished)
            co_await cnetmod::async_sleep(*io, std::chrono::milliseconds{1});
        io->stop();
    };
    cnetmod::spawn(*io, server());
    cnetmod::spawn(*io, runner());
    cnetmod::spawn(*io, exercise());
    cnetmod::spawn(*io, watchdog());
    io->run();
    ASSERT_TRUE(timed_out);
    ASSERT_TRUE(server_closed);
}

TEST(redis_template_scan_limit_fails_before_returning_partial_results)
{
    cnetmod::net_init network;
    auto io = cnetmod::make_io_context();
    auto listener = cnetmod::socket::create(
        cnetmod::address_family::ipv4, cnetmod::socket_type::stream);
    ASSERT_TRUE(listener.has_value());
    ASSERT_TRUE(listener->bind(cnetmod::endpoint{
                                   cnetmod::ipv4_address::loopback(), 0})
            .has_value());
    ASSERT_TRUE(listener->listen().has_value());
    const auto endpoint = listener->local_endpoint();
    ASSERT_TRUE(endpoint.has_value());
    if (!listener || !endpoint)
        return;

    cnetmod::redis::connection_pool pool{*io,
        pool_parameters(endpoint->port())};
    cnetmod::redis::redis_template redis{pool,
        {.ns = {.prefix = "app:"}, .scan_page = 3, .scan_limit = 2}};
    const auto expected = command({"SSCAN", "app:set", "0", "COUNT", "3"});
    bool rejected = false;
    bool run_finished = false;
    bool server_finished = false;

    auto server = [&]() -> cnetmod::task<void>
    {
        auto peer = co_await cnetmod::async_accept(*io, *listener);
        if (peer && co_await read_request(*io, *peer, expected.payload()))
        {
            constexpr std::string_view response =
                "*2\r\n$1\r\n0\r\n*3\r\n$1\r\na\r\n$1\r\nb\r\n$1\r\nc\r\n";
            (void)co_await cnetmod::async_write_all(*io, *peer,
                cnetmod::const_buffer{response.data(), response.size()});
        }
        server_finished = true;
    };
    auto runner = [&]() -> cnetmod::task<void>
    {
        co_await pool.async_run();
        run_finished = true;
    };
    auto exercise = [&]() -> cnetmod::task<void>
    {
        auto members = co_await redis.sscan_all("set");
        rejected = !members && members.error() == std::make_error_code(std::errc::value_too_large);
        co_await pool.cancel();
        while (!run_finished || !server_finished)
            co_await cnetmod::async_sleep(*io, std::chrono::milliseconds{1});
        io->stop();
    };

    cnetmod::spawn(*io, server());
    cnetmod::spawn(*io, runner());
    cnetmod::spawn(*io, exercise());
    io->run();
    ASSERT_TRUE(rejected);
}

TEST(redis_template_scan_honors_precancelled_token_without_network_io)
{
    cnetmod::net_init network;
    auto io = cnetmod::make_io_context();
    cnetmod::redis::connection_pool pool{*io,
        {.initial_size = 0, .max_size = 1}};
    cnetmod::redis::redis_template redis{pool};
    cnetmod::cancel_token cancellation;
    cancellation.cancel();
    auto result = cnetmod::sync_wait(
        redis.sscan_all("never-sent", cancellation));
    ASSERT_FALSE(result.has_value());
    if (!result)
        ASSERT_EQ(result.error(),
            std::make_error_code(std::errc::operation_canceled));
}

TEST(redis_template_blocking_read_honors_precancelled_token)
{
    cnetmod::net_init network;
    auto io = cnetmod::make_io_context();
    cnetmod::redis::connection_pool pool{*io, {.initial_size = 0, .max_size = 1}};
    cnetmod::redis::redis_template redis{pool};
    cnetmod::cancel_token cancellation;
    cancellation.cancel();
    auto result = cnetmod::sync_wait(redis.xreadgroup("q", "g", "reader",
        {.block = std::chrono::seconds{1}}, cancellation));
    ASSERT_FALSE(result.has_value());
    if (!result) ASSERT_EQ(result.error(), std::make_error_code(std::errc::operation_canceled));
}

RUN_TESTS()
