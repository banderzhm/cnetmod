/// cnetmod unit tests — C++23 typed HTTP extractors & fluent typed_router

#include "test_framework.hpp"

import std;
import cnetmod.core.socket;
import cnetmod.coro.task;
import cnetmod.coro.spawn;
import cnetmod.io.io_context;
import cnetmod.protocol.http;
import cnetmod.protocol.http.extractors;

namespace cn = cnetmod;
using namespace cnetmod::http;

namespace {

struct leaderboard_store
{
    std::unordered_map<std::int64_t, std::int64_t> likes;
    std::vector<std::int64_t> published_events;

    auto increment(std::int64_t post_id) -> cn::task<std::int64_t>
    {
        co_return ++likes[post_id];
    }

    auto publish(std::int64_t post_id) -> cn::task<void>
    {
        published_events.push_back(post_id);
        co_return;
    }
};

struct auth_user
{
    std::string name;
};

} // namespace

template <>
struct cnetmod::http::from_request<auth_user>
{
    static auto extract(request_context& req)
        -> std::expected<auth_user, extraction_error>
    {
        auto token = req.get_header("X-User");
        if (token.empty())
        {
            return std::unexpected(extraction_error{
                status::unauthorized, "missing X-User header"});
        }
        return auth_user{std::string(token)};
    }
};

namespace {

auto dispatch_request(cn::io_context& io, router& r, http_method method,
    std::string_view uri, const header_map& headers = {}) -> response
{
    std::string_view path_only = uri;
    if (const auto q = uri.find('?'); q != std::string_view::npos)
        path_only = uri.substr(0, q);

    auto matched = r.match(method, path_only);
    response output;
    if (!matched)
    {
        output.set_status(status::not_found);
        return output;
    }

    cn::socket sock;
    request_context req{io, sock,
        method == http_method::POST ? "POST" : "GET",
        uri, headers, {}, output, std::move(matched->params)};

    auto driver = [&]() -> cn::task<void> {
        co_await matched->handler(req);
        io.stop();
    };
    cn::spawn(io, driver());
    io.run();
    return output;
}

} // namespace

TEST(typed_router_extracts_path_state_and_dispatches_background)
{
    auto io = cn::make_io_context();
    auto store = std::make_shared<leaderboard_store>();

    router base;
    typed_router app{base};
    app.provide(store);

    app.post("/posts/:id/like", [](
        path<std::int64_t>       id,
        state<leaderboard_store> board,
        background               bg
    ) -> cn::task<json_response> {
        const auto score = co_await board->increment(*id);

        bg.dispatch([board, post_id = *id]() -> cn::task<void> {
            co_await board->publish(post_id);
        });

        co_return json_response::accepted(
            std::format(R"({{"post_id":{},"likes":{}}})", *id, score));
    });

    auto resp = dispatch_request(*io, base, http_method::POST, "/posts/42/like");
    ASSERT_EQ(resp.status_code(), status::accepted);
    ASSERT_EQ(resp.body(), std::string_view{R"({"post_id":42,"likes":1})"});

    // Drain the background coroutine posted onto the same io_context.
    io->restart();
    auto drain = [&]() -> cn::task<void> {
        io->stop();
        co_return;
    };
    cn::spawn(*io, drain());
    io->run();

    ASSERT_EQ(store->published_events.size(), 1U);
    ASSERT_EQ(store->published_events[0], 42);
}

TEST(typed_router_rejects_invalid_path_param_with_400_json)
{
    auto io = cn::make_io_context();
    router base;
    typed_router app{base};

    app.get("/posts/:id", [](path<std::int64_t> id) -> cn::task<text_response> {
        co_return text_response{std::to_string(*id)};
    });

    auto resp = dispatch_request(*io, base, http_method::GET, "/posts/not-a-number");
    ASSERT_EQ(resp.status_code(), status::bad_request);
    ASSERT_TRUE(resp.body().find("invalid numeric parameter") != std::string::npos);
}

TEST(typed_router_extracts_named_path_query_header_and_custom_extractor)
{
    auto io = cn::make_io_context();
    router base;
    typed_router app{base};

    app.get("/orgs/:org/posts/:pid", [](
        path<std::string, "org">         org,
        path<std::int64_t, "pid">        pid,
        query<int, "top">                top,
        query<std::optional<int>, "off"> off,
        header<"X-Tenant-Id">            tenant,
        auth_user                        user
    ) -> cn::task<json_response> {
        co_return json_response::ok(std::format(
            R"({{"org":"{}","pid":{},"top":{},"off":{},"tenant":"{}","user":"{}"}})",
            *org, *pid, *top, off->value_or(0), *tenant, user.name));
    });

    header_map headers;
    headers.emplace("X-Tenant-Id", "t-9");
    headers.emplace("X-User", "ada");

    auto ok_resp = dispatch_request(
        *io, base, http_method::GET, "/orgs/acme/posts/7?top=10", headers);
    ASSERT_EQ(ok_resp.status_code(), status::ok);
    ASSERT_EQ(ok_resp.body(),
        std::string_view{R"({"org":"acme","pid":7,"top":10,"off":0,"tenant":"t-9","user":"ada"})"});

    io->restart();
    auto unauth = dispatch_request(
        *io, base, http_method::GET, "/orgs/acme/posts/7?top=10");
    ASSERT_EQ(unauth.status_code(), status::unauthorized);
}

TEST(typed_router_handles_expected_error_and_background_exception_isolation)
{
    auto io = cn::make_io_context();
    router base;
    typed_router app{base};

    app.get("/check/:id", [](
        path<std::int64_t> id,
        background         bg
    ) -> cn::task<std::expected<json_response, extraction_error>> {
        bg.dispatch([]() -> cn::task<void> {
            throw std::runtime_error("simulated background failure");
            co_return;
        });

        if (*id <= 0)
        {
            co_return std::unexpected(extraction_error{
                status::unprocessable_content, "id must be positive"});
        }
        co_return json_response::ok(R"({"ok":true})");
    });

    auto resp = dispatch_request(*io, base, http_method::GET, "/check/0");
    ASSERT_EQ(resp.status_code(), status::unprocessable_content);
    ASSERT_TRUE(resp.body().find("id must be positive") != std::string::npos);

    // Background throwing coroutine must be isolated without std::terminate().
    io->restart();
    auto drain = [&]() -> cn::task<void> {
        io->stop();
        co_return;
    };
    cn::spawn(*io, drain());
    io->run();
}

RUN_TESTS()
