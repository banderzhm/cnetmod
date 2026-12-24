/// cnetmod unit tests — HTTP router matching

#include "test_framework.hpp"

import std;
import cnetmod.core.socket;
import cnetmod.coro.task;
import cnetmod.io.io_context;
import cnetmod.protocol.http;

using namespace cnetmod::http;

TEST(request_context_json_moves_owned_bodies_and_copies_views)
{
    auto io = cnetmod::make_io_context();
    cnetmod::socket socket;
    header_map headers;
    response output;
    request_context request{*io, socket, "GET", "/", headers, {}, output, {}};

    // A literal and a named string resolve to the copying overload.
    request.json(status::ok, R"({"a":1})");
    ASSERT_EQ(output.body(), std::string_view{R"({"a":1})"});
    const std::string named = R"({"b":2})";
    request.json(status::ok, named);
    ASSERT_EQ(output.body(), std::string_view{R"({"b":2})"});
    ASSERT_EQ(named, std::string{R"({"b":2})"});

    // An rvalue string hands its storage over instead of being copied.
    std::string owned(4096, 'x');
    const auto* storage = owned.data();
    request.json(status::created, std::move(owned));
    ASSERT_EQ(output.status_code(), status::created);
    ASSERT_EQ(output.body().size(), 4096U);
    ASSERT_EQ(output.body().data(), storage);
    ASSERT_EQ(output.get_header("Content-Type"),
        std::string_view{"application/json; charset=utf-8"});
}

// Helper: create a dummy handler that sets a marker
static auto make_handler(std::string marker) -> handler_fn
{
    return [m = std::move(marker)](request_context&) -> cnetmod::task<void>
    {
        (void)m;
        co_return;
    };
}

// =============================================================================
// Exact match
// =============================================================================

TEST(router_exact_match)
{
    router r;
    r.get("/", make_handler("root"));
    r.get("/api/users", make_handler("users"));

    auto m1 = r.match(http_method::GET, "/");
    ASSERT_TRUE(m1.has_value());

    auto m2 = r.match(http_method::GET, "/api/users");
    ASSERT_TRUE(m2.has_value());
}

TEST(router_normalizes_noncanonical_exact_paths_without_penalizing_common_paths)
{
    router r;
    r.get("/api/users", make_handler("users"));

    ASSERT_TRUE(r.match(http_method::GET, "//api//users/").has_value());
    ASSERT_TRUE(r.match(http_method::GET, "api/users").has_value());
}

TEST(router_no_match)
{
    router r;
    r.get("/api/users", make_handler("users"));

    auto m = r.match(http_method::GET, "/api/posts");
    ASSERT_FALSE(m.has_value());
}

// =============================================================================
// Method filtering
// =============================================================================

TEST(router_method_filter)
{
    router r;
    r.get("/data", make_handler("get"));
    r.post("/data", make_handler("post"));

    auto m_get = r.match(http_method::GET, "/data");
    ASSERT_TRUE(m_get.has_value());

    auto m_post = r.match(http_method::POST, "/data");
    ASSERT_TRUE(m_post.has_value());

    auto m_put = r.match(http_method::PUT, "/data");
    ASSERT_FALSE(m_put.has_value());

    const auto allowed = r.allowed_methods("/data");
    ASSERT_EQ(allowed.size(), std::size_t{2});
    ASSERT_EQ(method_to_string(allowed[0]), std::string_view{"GET"});
    ASSERT_EQ(method_to_string(allowed[1]), std::string_view{"POST"});
}

TEST(router_distinguishes_method_mismatch_from_unknown_path)
{
    router r;
    r.get("/users/:id", make_handler("get-user"));
    r.patch("/users/:id", make_handler("patch-user"));

    ASSERT_TRUE(r.allowed_methods("/missing/42").empty());
    const auto allowed = r.allowed_methods("/users/42");
    ASSERT_EQ(allowed.size(), std::size_t{2});
    ASSERT_EQ(method_to_string(allowed[0]), std::string_view{"GET"});
    ASSERT_EQ(method_to_string(allowed[1]), std::string_view{"PATCH"});
}

TEST(router_keeps_the_application_unmatched_handler)
{
    router r;
    ASSERT_FALSE(static_cast<bool>(r.unmatched_handler()));
    int observed = 0;
    r.on_unmatched([&observed](request_context&, const unmatched_request& unmatched)
        -> cnetmod::task<void>
    {
        observed = unmatched.status;
        co_return;
    });
    ASSERT_TRUE(static_cast<bool>(r.unmatched_handler()));
    auto moved = std::move(r);
    ASSERT_TRUE(static_cast<bool>(moved.unmatched_handler()));
    (void)observed;
}

TEST(router_any_route_has_no_method_mismatch)
{
    router r;
    r.any("/health", make_handler("health"));

    ASSERT_TRUE(r.match(http_method::TRACE, "/health").has_value());
    ASSERT_TRUE(r.allowed_methods("/health").empty());
}

TEST(router_any_method)
{
    router r;
    r.any("/health", make_handler("health"));

    ASSERT_TRUE(r.match(http_method::GET, "/health").has_value());
    ASSERT_TRUE(r.match(http_method::POST, "/health").has_value());
    ASSERT_TRUE(r.match(http_method::DELETE_, "/health").has_value());
}

TEST(router_indexed_exact_routes_keep_method_and_any_precedence)
{
    router r;
    for (int index = 0; index < 9; ++index)
        r.get(std::format("/filler/{}", index), make_handler("filler"));
    r.any("/target", make_handler("any"),
        endpoint_metadata{endpoint_name{"target.any"}});
    r.get("/target", make_handler("get"),
        endpoint_metadata{endpoint_name{"target.get"}});

    const auto get = r.match(http_method::GET, "/target");
    ASSERT_TRUE(get.has_value());
    ASSERT_TRUE(get->params.matched != nullptr);
    ASSERT_EQ(get->params.matched->name, std::string{"target.get"});

    const auto post = r.match(http_method::POST, "/target");
    ASSERT_TRUE(post.has_value());
    ASSERT_TRUE(post->params.matched != nullptr);
    ASSERT_EQ(post->params.matched->name, std::string{"target.any"});
}

TEST(router_sync_handler_is_preserved_without_coroutine_adapter)
{
    router routes;
    bool called = false;
    routes.get_sync("/health", [&called](request_context& context)
        {
            called = true;
            context.text(status::ok, "ok");
        });

    auto matched = routes.match(http_method::GET, "/health");
    ASSERT_TRUE(matched.has_value());
    ASSERT_TRUE(static_cast<bool>(matched->sync_handler));
    ASSERT_FALSE(static_cast<bool>(matched->handler));
}

TEST(router_prepared_response_retains_normal_sync_handler_semantics)
{
    router routes;
    routes.get_prepared("/health",
        prepared_response{status::ok, "text/plain", "ok"},
        endpoint_metadata{endpoint_name{"health"}});

    auto matched = routes.match(http_method::GET, "/health");
    ASSERT_TRUE(matched.has_value());
    ASSERT_TRUE(static_cast<bool>(matched->sync_handler));
    ASSERT_TRUE(matched->params.matched != nullptr);
    ASSERT_EQ(matched->params.matched->name, std::string{"health"});

    auto io = cnetmod::make_io_context();
    cnetmod::socket socket;
    header_map headers;
    response output;
    request_context request{
        *io, socket, "GET", "/health", headers, {}, output, {}};
    matched->sync_handler(request);
    ASSERT_EQ(output.status_code(), status::ok);
    ASSERT_EQ(output.get_header("Content-Type"),
        std::string_view{"text/plain"});
    ASSERT_EQ(output.body(), std::string_view{"ok"});
}

// =============================================================================
// Param match (:id)
// =============================================================================

TEST(router_param_match)
{
    router r;
    r.get("/api/users/:id", make_handler("user"));

    auto m = r.match(http_method::GET, "/api/users/42");
    ASSERT_TRUE(m.has_value());
    ASSERT_EQ(m->params.get("id"), std::string_view("42"));
}

TEST(router_param_multiple)
{
    router r;
    r.get("/api/users/:uid/posts/:pid", make_handler("post"));

    auto m = r.match(http_method::GET, "/api/users/7/posts/99");
    ASSERT_TRUE(m.has_value());
    ASSERT_EQ(m->params.get("uid"), std::string_view("7"));
    ASSERT_EQ(m->params.get("pid"), std::string_view("99"));
}

TEST(router_preserves_routes_with_more_than_two_parameters)
{
    router r;
    r.get("/org/:tenant/region/:region/team/:team/user/:user",
        make_handler("hierarchy"));

    auto m = r.match(http_method::GET,
        "/org/acme/region/east/team/platform/user/42");
    ASSERT_TRUE(m.has_value());
    ASSERT_EQ(m->params.param_count(), std::size_t{4});
    ASSERT_EQ(m->params.get("tenant"), std::string_view("acme"));
    ASSERT_EQ(m->params.get("region"), std::string_view("east"));
    ASSERT_EQ(m->params.get("team"), std::string_view("platform"));
    ASSERT_EQ(m->params.get("user"), std::string_view("42"));
}

TEST(router_param_no_match_extra_segment)
{
    router r;
    r.get("/api/users/:id", make_handler("user"));

    // Extra segment should not match
    auto m = r.match(http_method::GET, "/api/users/42/extra");
    ASSERT_FALSE(m.has_value());
}

TEST(router_param_no_match_missing_segment)
{
    router r;
    r.get("/api/users/:id", make_handler("user"));

    auto m = r.match(http_method::GET, "/api/users");
    ASSERT_FALSE(m.has_value());
}

// =============================================================================
// Wildcard match (*filepath)
// =============================================================================

TEST(router_wildcard_match)
{
    router r;
    r.get("/static/*filepath", make_handler("static"));

    auto m = r.match(http_method::GET, "/static/css/style.css");
    ASSERT_TRUE(m.has_value());
    ASSERT_EQ(m->params.wildcard, std::string("css/style.css"));
}

TEST(router_wildcard_single_segment)
{
    router r;
    r.get("/files/*path", make_handler("files"));

    auto m = r.match(http_method::GET, "/files/readme.txt");
    ASSERT_TRUE(m.has_value());
    ASSERT_EQ(m->params.wildcard, std::string("readme.txt"));
}

TEST(router_wildcard_empty)
{
    router r;
    r.get("/files/*path", make_handler("files"));

    auto m = r.match(http_method::GET, "/files");
    ASSERT_TRUE(m.has_value());
    ASSERT_TRUE(m->params.wildcard.empty());
}

// =============================================================================
// Priority: exact > param > wildcard
// =============================================================================

TEST(router_priority_exact_over_param)
{
    router r;
    r.get("/api/users/me", make_handler("me"));
    r.get("/api/users/:id", make_handler("user"));

    auto m = r.match(http_method::GET, "/api/users/me");
    ASSERT_TRUE(m.has_value());
    // Exact should win — params should be empty (no :id captured)
    ASSERT_TRUE(m->params.get("id").empty());
}

TEST(router_priority_param_over_wildcard)
{
    router r;
    r.get("/api/:resource", make_handler("resource"));
    r.get("/api/*rest", make_handler("catch-all"));

    auto m = r.match(http_method::GET, "/api/users");
    ASSERT_TRUE(m.has_value());
    // Param should win
    ASSERT_EQ(m->params.get("resource"), std::string_view("users"));
    ASSERT_TRUE(m->params.wildcard.empty());
}

TEST(router_priority_method_specific_over_any)
{
    router r;
    r.any("/items/:id", make_handler("any"));
    r.get("/items/:name", make_handler("get"));

    auto m = r.match(http_method::GET, "/items/42");
    ASSERT_TRUE(m.has_value());
    ASSERT_TRUE(m->params.get("id").empty());
    ASSERT_EQ(m->params.get("name"), std::string_view("42"));
}

TEST(router_indexed_exact_over_dynamic_registered_late)
{
    router r;
    r.any("/*path", make_handler("grpc-catch-all"));
    r.get("/:tenant/users", make_handler("tenant-users"));
    r.get("/grpc.health.v1.Health/Check", make_handler("health"));

    auto m = r.match(http_method::GET, "/grpc.health.v1.Health/Check");
    ASSERT_TRUE(m.has_value());
    ASSERT_TRUE(m->params.wildcard.empty());
    ASSERT_TRUE(m->params.get("tenant").empty());
}

TEST(router_generic_first_segment_routes_still_match)
{
    router r;
    r.get("/api/users/:id", make_handler("api-user"));
    r.get("/:service/:method", make_handler("generic-rpc"));

    auto generic = r.match(http_method::GET, "/Greeter/SayHello");
    ASSERT_TRUE(generic.has_value());
    ASSERT_EQ(generic->params.get("service"), std::string_view("Greeter"));
    ASSERT_EQ(generic->params.get("method"), std::string_view("SayHello"));

    auto api = r.match(http_method::GET, "/api/users/7");
    ASSERT_TRUE(api.has_value());
    ASSERT_EQ(api->params.get("id"), std::string_view("7"));
    ASSERT_TRUE(api->params.get("service").empty());
}

TEST(request_body_stream_receives_chunks_in_order)
{
    request_body_stream stream;

    request_body_chunk a(2);
    a[0] = static_cast<std::byte>('h');
    a[1] = static_cast<std::byte>('i');
    request_body_chunk b(1);
    b[0] = static_cast<std::byte>('!');

    ASSERT_TRUE(stream.push(std::move(a)));
    ASSERT_TRUE(stream.push(std::move(b)));
    stream.close();

    auto read_all = [&stream]() -> cnetmod::task<std::string>
    {
        std::string out;
        while (auto chunk = co_await stream.receive())
        {
            out.append(reinterpret_cast<const char*>(chunk->data()), chunk->size());
        }
        co_return out;
    };

    auto body = cnetmod::sync_wait(read_all());
    ASSERT_EQ(body, std::string("hi!"));
}

TEST(request_body_stream_enforces_cumulative_limit)
{
    request_body_stream stream(2, 3);
    ASSERT_TRUE(stream.push(request_body_chunk(2)));
    ASSERT_FALSE(stream.push(request_body_chunk(2)));
    ASSERT_TRUE(stream.is_closed());
    ASSERT_EQ(stream.received_bytes(), std::size_t{2});
    ASSERT_EQ(stream.error(), std::make_error_code(std::errc::message_size));
}

TEST(router_stream_route_preserves_transport_options)
{
    router r;
    r.stream_post("/upload", make_handler("upload"),
        {.max_bytes = 4096, .chunk_capacity = 4});

    auto match = r.match(http_method::POST, "/upload");
    ASSERT_TRUE(match.has_value());
    ASSERT_TRUE(match->request_stream.has_value());
    ASSERT_EQ(match->request_stream->max_bytes, std::size_t{4096});
    ASSERT_EQ(match->request_stream->chunk_capacity, std::size_t{4});
}

// =============================================================================
// String method overload
// =============================================================================

TEST(router_string_method_match)
{
    router r;
    r.get("/test", make_handler("test"));

    auto m = r.match(std::string_view("GET"), std::string_view("/test"));
    ASSERT_TRUE(m.has_value());
}

TEST(router_string_method_invalid)
{
    router r;
    r.get("/test", make_handler("test"));

    auto m = r.match(std::string_view("INVALID"), std::string_view("/test"));
    ASSERT_FALSE(m.has_value());
}

// =============================================================================
// All HTTP methods
// =============================================================================

TEST(router_put_del_patch)
{
    router r;
    r.put("/item", make_handler("put"));
    r.del("/item", make_handler("del"));
    r.patch("/item", make_handler("patch"));

    ASSERT_TRUE(r.match(http_method::PUT, "/item").has_value());
    ASSERT_TRUE(r.match(http_method::DELETE_, "/item").has_value());
    ASSERT_TRUE(r.match(http_method::PATCH, "/item").has_value());
}

RUN_TESTS()
