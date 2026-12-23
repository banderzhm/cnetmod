#include <cnetmod/config.hpp>
#include <cstdio>

import std;
import cnetmod.core.net_init;
#ifdef CNETMOD_HAS_SSL
import cnetmod.core.ssl;
#endif
import cnetmod.coro.spawn;
import cnetmod.coro.task;
import cnetmod.executor.pool;
import cnetmod.protocol.http;
import cnetmod.protocol.http.static_files;

namespace cn = cnetmod;
namespace http = cnetmod::http;

namespace {

struct legacy_entry
{
    std::string plain;
    std::string_view content_type;
};

auto mime_for(std::string_view p) -> std::string_view
{
    if (p.ends_with(".html")) return "text/html; charset=utf-8";
    if (p.ends_with(".css")) return "text/css; charset=utf-8";
    if (p.ends_with(".js")) return "application/javascript; charset=utf-8";
    if (p.ends_with(".json")) return "application/json";
    return "application/octet-stream";
}

auto read_all(const std::string& path, std::string& out) -> bool
{
    std::ifstream in{path, std::ios::binary | std::ios::ate};
    if (!in) return false;
    const auto sz = in.tellg();
    if (sz < 0) return false;
    out.resize(static_cast<std::size_t>(sz));
    in.seekg(0);
    return sz == 0 || static_cast<bool>(in.read(out.data(), sz));
}

void serve_legacy(const std::string& root, http::request_context& req)
{
    auto rel = req.param("filepath");
    if (rel.empty()) rel = "index.html";
    thread_local std::unordered_map<std::string, legacy_entry> cache;
    std::string key{rel};
    auto it = cache.find(key);
    if (it == cache.end())
    {
        legacy_entry e;
        e.content_type = mime_for(rel);
        if (!read_all(root + "/" + key, e.plain))
        {
            req.text(http::status::not_found, "Not Found");
            return;
        }
        it = cache.emplace(std::move(key), std::move(e)).first;
    }
    auto& resp = req.resp();
    resp.set_status(http::status::ok);
    resp.set_header("Content-Type", it->second.content_type);
    resp.set_header("Vary", "Accept-Encoding");
    resp.set_body(it->second.plain);
}

} // namespace

auto main(int argc, char** argv) -> int
{
    std::uint16_t port = 18443;
    unsigned workers = 16;
    bool tls = false;
    bool http2 = false;
    bool use_rcu = true;
    std::string root, cert, key;

    for (int i = 1; i < argc; ++i)
    {
        std::string_view arg{argv[i]};
        if (arg == "--port" && i + 1 < argc) port = static_cast<std::uint16_t>(std::stoi(argv[++i]));
        else if (arg == "--workers" && i + 1 < argc) workers = static_cast<unsigned>(std::stoul(argv[++i]));
        else if (arg == "--tls") tls = true;
        else if (arg == "--http2") http2 = true;
        else if (arg == "--mode" && i + 1 < argc) use_rcu = (std::string_view{argv[++i]} == "rcu");
        else if (arg == "--root" && i + 1 < argc) root = argv[++i];
        else if (arg == "--cert" && i + 1 < argc) cert = argv[++i];
        else if (arg == "--key" && i + 1 < argc) key = argv[++i];
    }

    cn::net_init network;
    cn::thread_affinity_options affinity;
    affinity.enabled = true;
    affinity.accept_processor = 0;
    affinity.worker_processors.reserve(workers);
    for (unsigned i = 0; i < workers; ++i) affinity.worker_processors.push_back(i);

    cn::server_context context{workers, workers, std::move(affinity)};
    http::server server{context};

    http::static_file_cache_options opts;
    opts.root = root;
    opts.compress_on_the_fly = false;
    opts.serve_precompressed = false;
    auto rcu_srv = std::make_shared<http::static_file_server>(opts);

    http::router router;
    router.get_sync("/static/:filepath", [use_rcu, rcu_srv, root](http::request_context& req)
    {
        if (use_rcu)
            rcu_srv->serve(req);
        else
            serve_legacy(root, req);
    });
    server.set_router(std::move(router));

#ifdef CNETMOD_HAS_SSL
    std::optional<cn::ssl_context> tls_ctx;
    if (tls)
    {
        auto created = cn::ssl_context::server();
        if (!created) return 3;
        tls_ctx.emplace(std::move(*created));
        if (!tls_ctx->load_cert_file(cert) || !tls_ctx->load_key_file(key)) return 4;
        tls_ctx->configure_alpn_server({http2 ? "h2" : "http/1.1"});
        server.set_ssl_context(*tls_ctx);
    }
#else
    if (tls) return 3;
#endif

    if (!server.listen("127.0.0.1", port)) return 5;
    cn::spawn(context.accept_io(), server.run());
    std::println("ready {} {} {}", port, http2 ? "h2" : "h1", use_rcu ? "rcu" : "legacy");
    std::fflush(stdout);
    context.run();
    return 0;
}
