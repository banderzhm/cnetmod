/// cnetmod unit tests — Zero-atomic RCU static_file_server & borrowed response leases

#include "test_framework.hpp"

import std;
import cnetmod.core.socket;
import cnetmod.io.io_context;
import cnetmod.protocol.http;
import cnetmod.protocol.http.semantics;
import cnetmod.protocol.http.static_files;

namespace cn = cnetmod;
using namespace cnetmod::http;

namespace {

auto make_temp_dir(std::string_view suffix) -> std::filesystem::path
{
    auto dir = std::filesystem::temp_directory_path() /
        std::format("cnetmod_static_rcu_{}_{}",
            suffix,
            std::chrono::steady_clock::now().time_since_epoch().count());
    std::filesystem::create_directories(dir);
    return dir;
}

void write_text_file(const std::filesystem::path& path, std::string_view content)
{
    std::ofstream out{path, std::ios::binary | std::ios::trunc};
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.flush();
}

} // namespace

TEST(static_file_server_shares_single_buffer_across_threads)
{
    const auto dir = make_temp_dir("shared");
    const std::string payload(8192, 'A');
    write_text_file(dir / "asset.txt", payload);

    static_file_cache_options opts;
    opts.root = dir.string();
    opts.revalidate_interval = std::chrono::milliseconds{50};
    opts.compress_on_the_fly = false;
    static_file_server srv{opts};

    auto io = cn::make_io_context();
    cn::socket sock;
    route_params params;
    params.named["filepath"] = "asset.txt";

    // Serve on main thread (HTTP/1.1)
    request_parser parser;
    response resp1{status::ok, http_version::http_1_1};
    request_context ctx1{*io, sock, parser, resp1, params};
    srv.serve(ctx1);

    ASSERT_EQ(resp1.status_code(), status::ok);
    ASSERT_TRUE(resp1.has_borrowed_lease());
    ASSERT_EQ(resp1.body(), payload);
    ASSERT_EQ(resp1.get_header("Content-Type"), "text/plain; charset=utf-8");
    ASSERT_EQ(resp1.get_header("Vary"), "Accept-Encoding");
    ASSERT_EQ(resp1.get_header("Content-Length"), "8192");

    // Verify HTTP/1.1 serialization with cached Date header
    resp1.set_cached_date_header(std::array<char, 29>{
        'W','e','d',',',' ','2','3',' ','D','e','c',' ','2','0','2','6',' ',
        '0','8',':','0','0',':','0','0',' ','G','M','T'});
    const auto wire = resp1.serialize();
    ASSERT_EQ(wire.find("HTTP/1.1 200 OK\r\n"), 0U);
    ASSERT_TRUE(wire.find("Content-Type: text/plain; charset=utf-8\r\n") != std::string::npos);
    ASSERT_TRUE(wire.find("Date: Wed, 23 Dec 2026 08:00:00 GMT\r\n") != std::string::npos);
    ASSERT_TRUE(wire.find("\r\n\r\n" + payload) != std::string::npos);

    const char* main_ptr = resp1.body().data();

    // Serve on a second worker thread and confirm IDENTICAL physical address (1x RAM)
    const char* worker_ptr = nullptr;
    bool worker_h2_preencoded = false;
    std::thread worker([&] {
        auto wio = cn::make_io_context();
        cn::socket wsock;
        request_parser wparser;
        response wresp{status::ok, http_version::http_2};
        request_context wctx{*wio, wsock, wparser, wresp, params};
        srv.serve(wctx);
        worker_ptr = wresp.body().data();
        worker_h2_preencoded = wresp.borrowed_preencoded_h2_headers() != nullptr &&
            !wresp.borrowed_preencoded_h2_headers()->block.empty();
    });
    worker.join();

    ASSERT_EQ(worker_ptr, main_ptr);
    ASSERT_TRUE(worker_h2_preencoded);

    std::filesystem::remove_all(dir);
}

TEST(static_file_server_hot_reload_preserves_in_flight_leases)
{
    const auto dir = make_temp_dir("reload");
    const std::string v1(4096, '1');
    const std::string v2(6144, '2');
    write_text_file(dir / "index.html", v1);

    static_file_cache_options opts;
    opts.root = dir.string();
    opts.revalidate_interval = std::chrono::milliseconds{1};
    opts.compress_on_the_fly = false;
    static_file_server srv{opts};

    auto io = cn::make_io_context();
    cn::socket sock;
    route_params params;
    params.named["filepath"] = "index.html";

    // Keep resp_old alive across a reload (simulates slow in-flight TLS/H2 write)
    request_parser parser;
    response resp_old{status::ok, http_version::http_1_1};
    request_context ctx_old{*io, sock, parser, resp_old, params};
    srv.serve(ctx_old);
    ASSERT_EQ(resp_old.body(), v1);
    ASSERT_TRUE(resp_old.has_borrowed_lease());

    // Modify file size + mtime and wait past revalidate_interval
    std::this_thread::sleep_for(std::chrono::milliseconds{15});
    write_text_file(dir / "index.html", v2);

    response resp_new{status::ok, http_version::http_1_1};
    request_context ctx_new{*io, sock, parser, resp_new, params};
    srv.serve(ctx_new);

    ASSERT_EQ(resp_new.body(), v2);
    ASSERT_TRUE(resp_new.has_borrowed_lease());
    // Old borrowed response must remain intact and uncorrupted while its lease is held
    ASSERT_EQ(resp_old.body(), v1);
    ASSERT_TRUE(resp_old.body().data() != resp_new.body().data());

    // Release leases cleanly
    resp_old.reset();
    resp_new.reset();

    std::filesystem::remove_all(dir);
}

TEST(static_file_server_single_request_revalidates_after_interval)
{
    const auto dir = make_temp_dir("single_req_reload");
    const std::string v1(2048, 'X');
    const std::string v2(3072, 'Y');
    write_text_file(dir / "hero.webp", v1);

    static_file_cache_options opts;
    opts.root = dir.string();
    opts.revalidate_interval = std::chrono::milliseconds{50};
    opts.compress_on_the_fly = false;
    static_file_server srv{opts};

    auto io = cn::make_io_context();
    cn::socket sock;
    route_params params;
    params.named["filepath"] = "hero.webp";

    request_parser parser;
    response r1{status::ok, http_version::http_1_1};
    request_context c1{*io, sock, parser, r1, params};
    srv.serve(c1);
    ASSERT_EQ(r1.body(), v1);

    std::this_thread::sleep_for(std::chrono::milliseconds{75});
    write_text_file(dir / "hero.webp", v2);

    // Even a single request after revalidate_interval must see the updated file
    response r2{status::ok, http_version::http_1_1};
    request_context c2{*io, sock, parser, r2, params};
    srv.serve(c2);
    ASSERT_EQ(r2.body(), v2);

    std::filesystem::remove_all(dir);
}

RUN_TESTS()
