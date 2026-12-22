module;

#include <cnetmod/config.hpp>
#ifdef __linux__
    #include <sys/stat.h>
#endif
#ifdef CNETMOD_HAS_LIBDEFLATE
    #include <libdeflate.h>
#elif defined(CNETMOD_HAS_ZLIB)
    #include <zlib.h>
#endif
#ifdef CNETMOD_HAS_BROTLI
    #include <brotli/encode.h>
#endif

module cnetmod.protocol.http.static_files;

import std;
import cnetmod.protocol.http;
import cnetmod.protocol.http.semantics;

namespace cnetmod::http {
namespace {

    std::atomic<std::uint64_t> g_next_static_server_id{1U};

    struct sv_hash
    {
        using is_transparent = void;
        auto operator()(std::string_view value) const noexcept -> std::size_t
        {
            return std::hash<std::string_view>{}(value);
        }
    };

    struct sv_equal
    {
        using is_transparent = void;
        auto operator()(std::string_view lhs, std::string_view rhs) const noexcept -> bool
        {
            return lhs == rhs;
        }
    };

    struct cached_static_file
    {
        std::string plain;
        std::string gzip;
        std::string br;
        std::string_view content_type;
        std::int64_t mtime_sec{};
        std::int64_t mtime_nsec{};
        std::uint64_t file_size{};
        std::chrono::steady_clock::time_point last_checked{};
        bool has_gzip{false};
        bool has_br{false};
    };

    using worker_file_map =
        std::unordered_map<std::string, cached_static_file, sv_hash, sv_equal>;

    auto worker_cache_for(std::uint64_t id) -> worker_file_map&
    {
        thread_local std::unordered_map<std::uint64_t, worker_file_map> caches;
        return caches[id];
    }

    auto ascii_iequal(std::string_view lhs, std::string_view rhs) noexcept -> bool
    {
        if (lhs.size() != rhs.size())
            return false;
        for (std::size_t i = 0; i < lhs.size(); ++i)
        {
            auto a = static_cast<unsigned char>(lhs[i]);
            auto b = static_cast<unsigned char>(rhs[i]);
            if (a >= 'A' && a <= 'Z')
                a = static_cast<unsigned char>(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z')
                b = static_cast<unsigned char>(b - 'A' + 'a');
            if (a != b)
                return false;
        }
        return true;
    }

    auto is_compressible_ext(std::string_view path) noexcept -> bool
    {
        const auto dot = path.rfind('.');
        if (dot == std::string_view::npos)
            return false;
        const auto ext = path.substr(dot);
        return ascii_iequal(ext, ".html") || ascii_iequal(ext, ".htm") ||
            ascii_iequal(ext, ".css") || ascii_iequal(ext, ".js") ||
            ascii_iequal(ext, ".mjs") || ascii_iequal(ext, ".json") ||
            ascii_iequal(ext, ".svg") || ascii_iequal(ext, ".xml") ||
            ascii_iequal(ext, ".txt") || ascii_iequal(ext, ".wasm");
    }

    auto mime_type_for(std::string_view path) noexcept -> std::string_view
    {
        const auto dot = path.rfind('.');
        if (dot == std::string_view::npos)
            return "application/octet-stream";
        const auto ext = path.substr(dot);
        if (ascii_iequal(ext, ".html") || ascii_iequal(ext, ".htm"))
            return "text/html; charset=utf-8";
        if (ascii_iequal(ext, ".css"))
            return "text/css; charset=utf-8";
        if (ascii_iequal(ext, ".js") || ascii_iequal(ext, ".mjs"))
            return "application/javascript; charset=utf-8";
        if (ascii_iequal(ext, ".json"))
            return "application/json";
        if (ascii_iequal(ext, ".svg"))
            return "image/svg+xml";
        if (ascii_iequal(ext, ".png"))
            return "image/png";
        if (ascii_iequal(ext, ".jpg") || ascii_iequal(ext, ".jpeg"))
            return "image/jpeg";
        if (ascii_iequal(ext, ".gif"))
            return "image/gif";
        if (ascii_iequal(ext, ".webp"))
            return "image/webp";
        if (ascii_iequal(ext, ".ico"))
            return "image/x-icon";
        if (ascii_iequal(ext, ".woff2"))
            return "font/woff2";
        if (ascii_iequal(ext, ".woff"))
            return "font/woff";
        if (ascii_iequal(ext, ".wasm"))
            return "application/wasm";
        if (ascii_iequal(ext, ".xml"))
            return "application/xml";
        if (ascii_iequal(ext, ".txt"))
            return "text/plain; charset=utf-8";
        return "application/octet-stream";
    }

    auto compress_gzip_once(std::string_view input, int level, std::string& output) -> bool
    {
#if defined(CNETMOD_HAS_LIBDEFLATE)
        auto* comp = ::libdeflate_alloc_compressor(std::clamp(level, 1, 12));
        if (!comp)
            return false;
        const auto bound = ::libdeflate_gzip_compress_bound(comp, input.size());
        output.resize(bound);
        const auto produced = ::libdeflate_gzip_compress(
            comp, input.data(), input.size(), output.data(), output.size());
        ::libdeflate_free_compressor(comp);
        if (produced == 0U || produced >= input.size())
        {
            output.clear();
            return false;
        }
        output.resize(produced);
        return true;
#elif defined(CNETMOD_HAS_ZLIB)
        z_stream stream{};
        if (::deflateInit2(&stream, std::clamp(level, 1, 9), Z_DEFLATED,
                15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK)
            return false;
        const auto bound = ::deflateBound(&stream, static_cast<uLong>(input.size()));
        output.resize(static_cast<std::size_t>(bound));
        stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(input.data()));
        stream.avail_in = static_cast<uInt>(input.size());
        stream.next_out = reinterpret_cast<Bytef*>(output.data());
        stream.avail_out = static_cast<uInt>(output.size());
        const auto rc = ::deflate(&stream, Z_FINISH);
        const auto produced = static_cast<std::size_t>(stream.total_out);
        ::deflateEnd(&stream);
        if (rc != Z_STREAM_END || produced >= input.size())
        {
            output.clear();
            return false;
        }
        output.resize(produced);
        return true;
#else
        (void)input;
        (void)level;
        (void)output;
        return false;
#endif
    }

    auto compress_brotli_once(std::string_view input, int quality, std::string& output) -> bool
    {
#ifdef CNETMOD_HAS_BROTLI
        const auto bound = ::BrotliEncoderMaxCompressedSize(input.size());
        if (bound == 0U)
            return false;
        output.resize(bound);
        auto produced = bound;
        const auto ok = ::BrotliEncoderCompress(
            std::clamp(quality, BROTLI_MIN_QUALITY, BROTLI_MAX_QUALITY),
            18, BROTLI_MODE_TEXT, input.size(),
            reinterpret_cast<const std::uint8_t*>(input.data()),
            &produced, reinterpret_cast<std::uint8_t*>(output.data()));
        if (ok != BROTLI_TRUE || produced >= input.size())
        {
            output.clear();
            return false;
        }
        output.resize(produced);
        return true;
#else
        (void)input;
        (void)quality;
        (void)output;
        return false;
#endif
    }

    auto read_file_bytes(const std::string& path, std::string& out) -> bool
    {
        std::ifstream input{path, std::ios::binary | std::ios::ate};
        if (!input)
            return false;
        const auto size = input.tellg();
        if (size < 0)
            return false;
        out.resize(static_cast<std::size_t>(size));
        input.seekg(0);
        return size == 0 || static_cast<bool>(input.read(out.data(), size));
    }

    void emit_entry(request_context& request, const cached_static_file& entry)
    {
        const auto ae = request.get_header("Accept-Encoding");
        const bool is_head = request.method() == "HEAD";
        auto& resp = request.resp();
        resp.set_status(status::ok);
        resp.set_header("Content-Type", entry.content_type);
        resp.set_header("Vary", "Accept-Encoding");

        if (entry.has_br && accepts_content_encoding(ae, "br"))
        {
            resp.set_header("Content-Encoding", "br");
            if (!is_head)
                resp.set_body(entry.br);
            return;
        }
        if (entry.has_gzip && accepts_content_encoding(ae, "gzip"))
        {
            resp.set_header("Content-Encoding", "gzip");
            if (!is_head)
                resp.set_body(entry.gzip);
            return;
        }
        if (!is_head)
            resp.set_body(entry.plain);
    }

} // namespace

static_file_server::static_file_server(static_file_cache_options options)
    : id_(g_next_static_server_id.fetch_add(1U, std::memory_order_relaxed)),
      options_(std::move(options))
{
    while (!options_.root.empty() &&
        (options_.root.back() == '/' || options_.root.back() == '\\'))
        options_.root.pop_back();
}

static_file_server::static_file_server(std::string root)
    : static_file_server(static_file_cache_options{.root = std::move(root)})
{
}

void static_file_server::serve(request_context& request) const
{
    auto rel = request.param(options_.param_name);
    if (rel.empty())
        rel = options_.index_file;
    if (rel.front() == '/' || rel.front() == '\\' ||
        rel.find("..") != std::string_view::npos ||
        rel.find('\\') != std::string_view::npos ||
        rel.find('\0') != std::string_view::npos)
    {
        request.text(status::forbidden, "Forbidden");
        return;
    }

    auto& cache = worker_cache_for(id_);
    const auto now = std::chrono::steady_clock::now();
    auto it = cache.find(rel);
    if (it != cache.end() &&
        now - it->second.last_checked < options_.revalidate_interval)
    {
        emit_entry(request, it->second);
        return;
    }

    thread_local std::string full_path;
    full_path.clear();
    full_path.reserve(options_.root.size() + 1U + rel.size());
    full_path.append(options_.root);
    full_path.push_back('/');
    full_path.append(rel);

    std::int64_t mtime_sec{};
    std::int64_t mtime_nsec{};
    std::uint64_t file_size{};
#ifdef __linux__
    struct stat st{};
    if (::stat(full_path.c_str(), &st) != 0 || !S_ISREG(st.st_mode))
    {
        if (it != cache.end())
            cache.erase(it);
        request.text(status::not_found, "Not Found");
        return;
    }
    mtime_sec = static_cast<std::int64_t>(st.st_mtim.tv_sec);
    mtime_nsec = static_cast<std::int64_t>(st.st_mtim.tv_nsec);
    file_size = static_cast<std::uint64_t>(st.st_size);
#else
    std::error_code ec;
    if (!std::filesystem::is_regular_file(full_path, ec) || ec)
    {
        if (it != cache.end())
            cache.erase(it);
        request.text(status::not_found, "Not Found");
        return;
    }
    const auto ftime = std::filesystem::last_write_time(full_path, ec);
    if (ec)
    {
        request.text(status::not_found, "Not Found");
        return;
    }
    mtime_sec = static_cast<std::int64_t>(ftime.time_since_epoch().count());
    file_size = static_cast<std::uint64_t>(std::filesystem::file_size(full_path, ec));
    if (ec)
    {
        request.text(status::not_found, "Not Found");
        return;
    }
#endif

    if (it != cache.end() && it->second.mtime_sec == mtime_sec &&
        it->second.mtime_nsec == mtime_nsec && it->second.file_size == file_size)
    {
        it->second.last_checked = now;
        emit_entry(request, it->second);
        return;
    }

    if (file_size > options_.max_cached_file_size)
    {
        std::string plain;
        if (!read_file_bytes(full_path, plain))
        {
            request.text(status::not_found, "Not Found");
            return;
        }
        auto& resp = request.resp();
        resp.set_status(status::ok);
        resp.set_header("Content-Type", mime_type_for(rel));
        if (request.method() != "HEAD")
            resp.set_body(std::move(plain));
        return;
    }

    cached_static_file fresh;
    fresh.content_type = mime_type_for(rel);
    fresh.mtime_sec = mtime_sec;
    fresh.mtime_nsec = mtime_nsec;
    fresh.file_size = file_size;
    fresh.last_checked = now;
    if (!read_file_bytes(full_path, fresh.plain))
    {
        request.text(status::not_found, "Not Found");
        return;
    }

    if (options_.serve_precompressed)
    {
        if (read_file_bytes(full_path + ".gz", fresh.gzip) && !fresh.gzip.empty())
            fresh.has_gzip = true;
        if (read_file_bytes(full_path + ".br", fresh.br) && !fresh.br.empty())
            fresh.has_br = true;
    }

    if (options_.compress_on_the_fly && is_compressible_ext(rel) &&
        fresh.plain.size() >= 256U)
    {
        if (!fresh.has_gzip)
            fresh.has_gzip = compress_gzip_once(fresh.plain, options_.gzip_level, fresh.gzip);
        if (!fresh.has_br)
            fresh.has_br = compress_brotli_once(fresh.plain, options_.brotli_quality, fresh.br);
    }

    if (it != cache.end())
    {
        it->second = std::move(fresh);
        emit_entry(request, it->second);
    }
    else
    {
        auto [inserted, _] = cache.emplace(std::string{rel}, std::move(fresh));
        emit_entry(request, inserted->second);
    }
}

} // namespace cnetmod::http
