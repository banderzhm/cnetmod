// HTTP Client Unit Tests

import std;
import cnetmod.core.log;
import cnetmod.core.net_init;
import cnetmod.core.socket;
import cnetmod.core.address;
import cnetmod.core.buffer;
import cnetmod.io.io_context;
import cnetmod.coro.task;
import cnetmod.coro.spawn;
import cnetmod.coro.cancel;
import cnetmod.executor.async_op;
import cnetmod.protocol.http;

using namespace cnetmod;
using namespace cnetmod::http;

// Test URL parsing
auto test_url_parsing() -> bool
{
    logger::info{"Testing URL parsing"};

    // Test basic HTTP URL
    auto result1 = url::parse("http://example.com/path");
    if (!result1)
    {
        logger::error{"Basic URL parsing failed"};
        return false;
    }
    if (result1->scheme != "http" || result1->host != "example.com" ||
        result1->port != 80 || result1->path != "/path")
    {
        logger::error{"Basic URL components incorrect"};
        return false;
    }

    // Test URL with port
    auto result2 = url::parse("http://example.com:8080/api/data");
    if (!result2 || result2->port != 8080)
    {
        logger::error{"URL with port parsing failed"};
        return false;
    }

    // Test URL with query
    auto result3 = url::parse("http://example.com/search?q=test&page=1");
    if (!result3 || result3->query != "q=test&page=1")
    {
        logger::error{"URL with query parsing failed"};
        return false;
    }

    logger::info{"URL parsing passed"};
    return true;
}

// Test request building
auto test_request_building() -> bool
{
    logger::info{"Testing request building"};

    request req(http_method::GET, "/api/data");
    req.set_header("Host", "example.com");
    req.set_header("User-Agent", "test-client");

    auto serialized = req.serialize();

    if (serialized.find("GET /api/data HTTP/1.1") == std::string::npos)
    {
        logger::error{"Request line incorrect"};
        return false;
    }

    if (serialized.find("Host: example.com") == std::string::npos)
    {
        logger::error{"Host header missing"};
        return false;
    }

    logger::info{"Request building passed"};
    return true;
}

// Test request with body
auto test_request_with_body() -> bool
{
    logger::info{"Testing request with body"};

    request req(http_method::POST, "/api/data");
    req.set_header("Content-Type", "application/json");
    req.set_body(std::string_view{R"({"key":"value"})"});

    auto serialized = req.serialize();

    if (serialized.find("Content-Length: 15") == std::string::npos)
    {
        logger::error{"Content-Length not set correctly"};
        return false;
    }

    if (serialized.find(R"({"key":"value"})") == std::string::npos)
    {
        logger::error{"Body not included"};
        return false;
    }

    logger::info{"Request body serialization passed"};
    return true;
}

// A streaming request body is pull-driven: the producer is not asked for the
// next chunk until the caller has consumed the previous one.
auto test_request_body_stream_source() -> bool
{
    logger::info{"Testing streaming request body source"};

    auto index = std::make_shared<std::size_t>(0);
    auto source = std::make_shared<request_body_source>(
        [index](cancel_token& token)
            -> task<std::optional<request_body_chunk>>
        {
            if (token.is_cancelled() || *index >= 2)
                co_return std::nullopt;
            const auto text = *index == 0 ? std::string_view{"part-a"}
                                          : std::string_view{"part-b"};
            ++*index;
            request_body_chunk chunk;
            chunk.insert(chunk.end(),
                reinterpret_cast<const std::byte*>(text.data()),
                reinterpret_cast<const std::byte*>(text.data()) + text.size());
            co_return chunk;
        });

    request req(http_method::POST, "/upload");
    req.set_body_stream(source);
    if (!req.has_streaming_body() || req.body_source() != source ||
        !req.body().empty() || !req.get_header("Content-Length").empty())
    {
        logger::error{"Streaming source was not attached correctly"};
        return false;
    }

    cancel_token token;
    auto first = sync_wait(source->next(token));
    auto second = sync_wait(source->next(token));
    auto eof = sync_wait(source->next(token));
    if (!first || !second || eof ||
        std::string_view(reinterpret_cast<const char*>(first->data()), first->size()) != "part-a" ||
        std::string_view(reinterpret_cast<const char*>(second->data()), second->size()) != "part-b")
    {
        logger::error{"Streaming source pull sequence is incorrect"};
        return false;
    }
    logger::info{"Streaming request body source passed"};
    return true;
}

// Test response building
auto test_response_building() -> bool
{
    logger::info{"Testing response building"};

    response resp(200);
    resp.set_header("Content-Type", "text/plain");
    resp.set_body(std::string_view{"Hello, World!"});

    auto serialized = resp.serialize();

    if (serialized.find("HTTP/1.1 200 OK") == std::string::npos)
    {
        logger::error{"Status line incorrect"};
        return false;
    }

    if (serialized.find("Content-Length: 13") == std::string::npos)
    {
        logger::error{"Response Content-Length not set correctly"};
        return false;
    }

    if (serialized.find("Hello, World!") == std::string::npos)
    {
        logger::error{"Response body not included"};
        return false;
    }

    logger::info{"Response building passed"};
    return true;
}

// Test client options
auto test_client_options() -> bool
{
    logger::info{"Testing client options"};

    auto ctx = make_io_context();

    client_options opts;
    opts.connect_timeout = std::chrono::seconds(10);
    opts.request_timeout = std::chrono::seconds(60);
    opts.follow_redirects = false;
    opts.keep_alive = false;
    opts.user_agent = "custom-agent/1.0";
    opts.version_pref = http_version_preference::http3_preferred;
    opts.h3_qpack_max_table_capacity = 32 * 1024;
    opts.h3_qpack_blocked_streams = 32;
    opts.h3_max_concurrent_streams = 16;
    opts.http3_fallback_to_tcp = true;
    opts.enable_alt_svc_http3 = false;
    opts.http3_resumption_ticket_file = "ticket-cache.bin";
    opts.enable_http3_early_data = true;

    client http_client(*ctx, opts);

    const auto& retrieved_opts = http_client.options();
    if (retrieved_opts.connect_timeout != std::chrono::seconds(10))
    {
        logger::error{"Connect timeout not set correctly"};
        return false;
    }

    if (retrieved_opts.user_agent != "custom-agent/1.0")
    {
        logger::error{"User agent not set correctly"};
        return false;
    }

    if (retrieved_opts.version_pref != http_version_preference::http3_preferred ||
        retrieved_opts.h3_qpack_max_table_capacity != 32 * 1024 ||
        retrieved_opts.h3_qpack_blocked_streams != 32 ||
        retrieved_opts.h3_max_concurrent_streams != 16 ||
        !retrieved_opts.http3_fallback_to_tcp ||
        retrieved_opts.enable_alt_svc_http3 ||
        retrieved_opts.http3_resumption_ticket_file != "ticket-cache.bin" ||
        !retrieved_opts.enable_http3_early_data)
    {
        logger::error{"HTTP/3 options not set correctly"};
        return false;
    }

    logger::info{"Client options passed"};
    return true;
}

auto test_alt_svc_cache_load() -> bool
{
#if defined(CNETMOD_HAS_SSL) && defined(CNETMOD_ENABLE_QUIC)
    logger::info{"Testing persisted Alt-Svc cache"};
    const auto path = std::filesystem::temp_directory_path() /
        ("cnetmod-alt-svc-" + std::to_string(static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count())) + ".cache");
    const auto expiry = std::chrono::duration_cast<std::chrono::milliseconds>(
        (std::chrono::system_clock::now() + std::chrono::hours{1}).time_since_epoch())
                            .count();
    {
        std::ofstream output(path, std::ios::trunc);
        output << "example.com:443\t8443\t" << expiry << '\n';
    }
    client_options opts;
    opts.alt_svc_cache_file = path.string();
    auto context = make_io_context();
    client http_client(*context, opts);
    const bool loaded = http_client.has_http3_alt_svc("example.com", 443);
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
    if (!loaded)
    {
        logger::error{"Persisted Alt-Svc entry was not loaded"};
        return false;
    }
    logger::info{"Persisted Alt-Svc cache passed"};
    return true;
#else
    return true;
#endif
}

auto test_http1_client_protocol_semantics() -> bool
{
    logger::info{"Testing HTTP/1.1 client protocol semantics (HEAD, 103, Chunked+Trailer, Set-Cookie, redirects, timeout)"};
    cnetmod::net_init network;
    auto io = make_io_context();
    auto listener = socket::create(address_family::ipv4, socket_type::stream);
    if (!listener || !listener->bind({ipv4_address::loopback(), 0}) || !listener->listen())
    {
        logger::error{"Failed to bind loopback test listener"};
        return false;
    }
    auto ep = listener->local_endpoint();
    if (!ep)
        return false;
    const std::uint16_t port = ep->port();

    bool ok = true;
    int finished = 0;
    auto done = [&]
    {
        if (++finished == 2)
            io->stop();
    };

    auto read_http_request_target = [&](socket& peer) -> task<std::string>
    {
        std::string req;
        char buf[2048];
        while (req.find("\r\n\r\n") == std::string::npos)
        {
            auto r = co_await async_read(*io, peer, mutable_buffer{buf, sizeof(buf)});
            if (!r || *r == 0)
                co_return {};
            req.append(buf, *r);
        }
        co_return req;
    };

    auto server = [&]() -> task<void>
    {
        auto send_raw = [&](socket& s, std::string_view data) -> task<bool>
        {
            auto w = co_await async_write_all(*io, s, const_buffer{data.data(), data.size()});
            co_return w.has_value();
        };

        // 1. HEAD with Content-Length: 4 and NO body on wire
        {
            auto peer = co_await async_accept(*io, *listener);
            if (!peer) { ok = false; done(); co_return; }
            (void)co_await read_http_request_target(*peer);
            (void)co_await send_raw(*peer,
                "HTTP/1.1 200 OK\r\nContent-Length: 4\r\nConnection: close\r\n\r\n");
        }
        // 2. 103 Early Hints followed by final 200 + two Set-Cookie headers
        {
            auto peer = co_await async_accept(*io, *listener);
            if (!peer) { ok = false; done(); co_return; }
            (void)co_await read_http_request_target(*peer);
            (void)co_await send_raw(*peer,
                "HTTP/1.1 103 Early Hints\r\nLink: </a.css>; rel=preload\r\n\r\n"
                "HTTP/1.1 200 OK\r\n"
                "Set-Cookie: a=1; Path=/\r\n"
                "Set-Cookie: b=2; Expires=Wed, 21 Oct 2037 07:28:00 GMT; Path=/\r\n"
                "Content-Length: 2\r\nConnection: close\r\n\r\nok");
        }
        // 3. Mixed-case Chunked + Trailer
        {
            auto peer = co_await async_accept(*io, *listener);
            if (!peer) { ok = false; done(); co_return; }
            (void)co_await read_http_request_target(*peer);
            (void)co_await send_raw(*peer,
                "HTTP/1.1 200 OK\r\nTransfer-Encoding: Chunked\r\nConnection: close\r\n\r\n"
                "4\r\ntest\r\n0\r\nX-Check: done\r\n\r\n");
        }
        // 4. Relative redirect ?v=2 -> /a/demo?v=2, then ../next -> /next
        {
            auto peer1 = co_await async_accept(*io, *listener);
            if (!peer1) { ok = false; done(); co_return; }
            (void)co_await read_http_request_target(*peer1);
            (void)co_await send_raw(*peer1,
                "HTTP/1.1 302 Found\r\nLocation: ?v=2\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");

            auto peer2 = co_await async_accept(*io, *listener);
            if (!peer2) { ok = false; done(); co_return; }
            const auto r2 = co_await read_http_request_target(*peer2);
            if (r2.find("GET /a/demo?v=2 ") == std::string::npos)
            {
                logger::error{"Relative query redirect mismatch: {}", r2.substr(0, 64)};
                ok = false;
            }
            (void)co_await send_raw(*peer2,
                "HTTP/1.1 302 Found\r\nLocation: ../next\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");

            auto peer3 = co_await async_accept(*io, *listener);
            if (!peer3) { ok = false; done(); co_return; }
            const auto r3 = co_await read_http_request_target(*peer3);
            if (r3.find("GET /next ") == std::string::npos)
            {
                logger::error{"Relative parent redirect mismatch: {}", r3.substr(0, 64)};
                ok = false;
            }
            (void)co_await send_raw(*peer3,
                "HTTP/1.1 200 OK\r\nContent-Length: 4\r\nConnection: close\r\n\r\ndone");
        }
        // 5. Silent peer for request_timeout test
        {
            auto peer = co_await async_accept(*io, *listener);
            if (peer)
            {
                (void)co_await read_http_request_target(*peer);
                char drain[64];
                (void)co_await async_read(*io, *peer, mutable_buffer{drain, sizeof(drain)});
            }
        }
        done();
    };

    auto exercise = [&]() -> task<void>
    {
        const std::string base = "http://127.0.0.1:" + std::to_string(port);
        client_options opts;
        opts.version_pref = http_version_preference::http1_only;
        opts.keep_alive = false;
        opts.request_timeout = std::chrono::milliseconds{2000};
        client cli(*io, opts);

        // 1. HEAD with Content-Length: 4
        {
            request req(http_method::HEAD, base + "/head");
            auto resp = co_await cli.send(req);
            if (!resp || resp->status_code() != 200 || !resp->body().empty() ||
                resp->get_header("Content-Length") != "4")
            {
                logger::error{"HEAD no-body / Content-Length preservation failed"};
                ok = false;
            }
        }
        // 2. 103 + 200 + dual Set-Cookie
        {
            auto resp = co_await cli.get(base + "/hints");
            if (!resp || resp->status_code() != 200 || resp->body() != "ok" ||
                !resp->get_header("Link").empty())
            {
                logger::error{"103 Early Hints isolation failed"};
                ok = false;
            }
            else
            {
                const auto cookies = resp->get_headers("Set-Cookie");
                if (cookies.size() != 2U || cookies[0].find("a=1") == std::string_view::npos ||
                    cookies[1].find("b=2") == std::string_view::npos)
                {
                    logger::error{"Multi-value Set-Cookie preservation failed (count={})", cookies.size()};
                    ok = false;
                }
            }
        }
        // 3. Mixed-case Chunked + Trailer
        {
            auto resp = co_await cli.get(base + "/chunked");
            if (!resp || resp->status_code() != 200 || resp->body() != "test")
            {
                logger::error{"Mixed-case Chunked decode failed"};
                ok = false;
            }
            else
            {
                const auto it = resp->trailers().find("X-Check");
                if (it == resp->trailers().end() || it->second != "done")
                {
                    logger::error{"Chunked trailer X-Check missing"};
                    ok = false;
                }
            }
        }
        // 4. Relative redirects (?v=2 and ../next)
        {
            auto resp = co_await cli.get(base + "/a/demo");
            if (!resp || resp->status_code() != 200 || resp->body() != "done")
            {
                logger::error{"Relative URL redirect chain failed"};
                ok = false;
            }
        }
        // 5. request_timeout enforcement on ordinary send()
        {
            client_options timeout_opts;
            timeout_opts.version_pref = http_version_preference::http1_only;
            timeout_opts.request_timeout = std::chrono::milliseconds{100};
            client timeout_cli(*io, timeout_opts);
            const auto t0 = std::chrono::steady_clock::now();
            auto resp = co_await timeout_cli.get(base + "/silent");
            const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0).count();
            if (resp.has_value() || elapsed_ms > 1500)
            {
                logger::error{"request_timeout did not fire in time (elapsed={}ms)", elapsed_ms};
                ok = false;
            }
        }
        done();
    };

    spawn(*io, server());
    spawn(*io, exercise());
    io->run();
    if (ok)
        logger::info{"HTTP/1.1 client protocol semantics passed"};
    return ok;
}

auto main() -> int
{
    logger::info{"HTTP Client Tests"};

    int passed = 0;
    int total = 0;

    auto run_test = [&](auto test_func)
    {
        total++;
        if (test_func())
        {
            passed++;
        }
    };

    run_test(test_url_parsing);
    run_test(test_request_building);
    run_test(test_request_with_body);
    run_test(test_request_body_stream_source);
    run_test(test_response_building);
    run_test(test_client_options);
    run_test(test_alt_svc_cache_load);
    run_test(test_http1_client_protocol_semantics);

    logger::info{"HTTP Client Tests: passed={}/{}", passed, total};

    return (passed == total) ? 0 : 1;
}
