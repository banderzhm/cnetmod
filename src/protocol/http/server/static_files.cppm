module;

#include <cnetmod/config.hpp>

export module cnetmod.protocol.http.static_files;

import std;
import cnetmod.protocol.http;

export namespace cnetmod::http {

struct static_file_cache_options
{
    std::string root;
    std::string param_name{"filepath"};
    std::string index_file{"index.html"};
    std::size_t max_cached_file_size = 4U * 1024U * 1024U;
    std::chrono::milliseconds revalidate_interval{100};
    bool serve_precompressed = true;
    bool compress_on_the_fly = true;
    int gzip_level = 1;
    int brotli_quality = 1;
};

/**
 * @brief High-throughput, lock-free per-worker static file server for HTTP/1.1
 * and HTTP/2 synchronous routes.
 *
 * Maintains a thread-local cache per worker thread to eliminate cross-core
 * mutex/refcount contention while periodically revalidating mtime and size
 * against disk. Serves precompressed `.br` / `.gz` sibling files when present
 * and optionally compresses eligible assets once on load.
 */
class static_file_server
{
public:
    explicit static_file_server(static_file_cache_options options);
    explicit static_file_server(std::string root);

    void serve(request_context& request) const;

private:
    std::uint64_t id_;
    static_file_cache_options options_;
};

} // namespace cnetmod::http
