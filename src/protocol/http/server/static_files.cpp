module;

#include <cnetmod/config.hpp>
#ifdef __linux__
    #include <sys/stat.h>
    #include <time.h>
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
import cnetmod.protocol.http.v2.header_compression;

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

    struct catalog_variant
    {
        std::string body;
        std::string content_length_str;
        std::string h1_headers;
        preencoded_header_block h2_headers;
        bool valid{false};
    };

    struct catalog_entry
    {
        std::string full_path;
        std::string_view content_type;
        catalog_variant plain;
        catalog_variant gzip;
        catalog_variant br;
        std::int64_t mtime_sec{};
        std::int64_t mtime_nsec{};
        std::uint64_t file_size{};
    };

    struct static_catalog
    {
        std::uint64_t generation{};
        std::unordered_map<std::string, std::shared_ptr<const catalog_entry>, sv_hash, sv_equal> entries;
    };

    struct worker_catalog_pin
    {
        std::shared_ptr<const static_catalog> current;
        std::uint64_t local_gen{0};
        std::uint32_t in_flight_borrowed{0};
        std::int64_t next_check_ns{0};
        std::vector<std::shared_ptr<const static_catalog>> retired;

        void sync_to(const std::shared_ptr<const static_catalog>& latest, std::uint64_t gen)
        {
            if (current && current != latest)
            {
                if (in_flight_borrowed > 0U)
                    retired.push_back(std::move(current));
                else
                    current.reset();
            }
            current = latest;
            local_gen = gen;
            if (in_flight_borrowed == 0U && !retired.empty())
                retired.clear();
        }
    };

    void retain_worker_pin(void* raw) noexcept
    {
        auto* pin = static_cast<worker_catalog_pin*>(raw);
        ++pin->in_flight_borrowed;
    }

    void release_worker_pin(void* raw) noexcept
    {
        auto* pin = static_cast<worker_catalog_pin*>(raw);
        if (--pin->in_flight_borrowed == 0U && !pin->retired.empty())
            pin->retired.clear();
    }

    auto make_worker_lease(worker_catalog_pin& pin) noexcept -> borrowed_lease
    {
        ++pin.in_flight_borrowed;
        return borrowed_lease{&pin, &retain_worker_pin, &release_worker_pin};
    }

    auto worker_pin_for(std::uint64_t id) -> worker_catalog_pin&
    {
        thread_local std::unordered_map<std::uint64_t, worker_catalog_pin> pins;
        thread_local std::uint64_t last_id = 0;
        thread_local worker_catalog_pin* last_pin = nullptr;
        if (last_pin != nullptr && last_id == id)
            return *last_pin;
        auto& pin = pins[id];
        last_id = id;
        last_pin = &pin;
        return pin;
    }

    auto steady_now_ns() noexcept -> std::int64_t
    {
#if defined(__linux__) && defined(CLOCK_MONOTONIC_COARSE)
        struct timespec ts{};
        if (::clock_gettime(CLOCK_MONOTONIC_COARSE, &ts) == 0)
            return static_cast<std::int64_t>(ts.tv_sec) * 1'000'000'000LL +
                static_cast<std::int64_t>(ts.tv_nsec);
#endif
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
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

    struct file_meta
    {
        std::int64_t mtime_sec{};
        std::int64_t mtime_nsec{};
        std::uint64_t file_size{};
    };

    auto stat_regular_file(const std::string& path, file_meta& meta) -> bool
    {
#ifdef __linux__
        struct stat st{};
        if (::stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode))
            return false;
        meta.mtime_sec = static_cast<std::int64_t>(st.st_mtim.tv_sec);
        meta.mtime_nsec = static_cast<std::int64_t>(st.st_mtim.tv_nsec);
        meta.file_size = static_cast<std::uint64_t>(st.st_size);
        return true;
#else
        std::error_code ec;
        if (!std::filesystem::is_regular_file(path, ec) || ec)
            return false;
        const auto ftime = std::filesystem::last_write_time(path, ec);
        if (ec)
            return false;
        meta.mtime_sec = static_cast<std::int64_t>(ftime.time_since_epoch().count());
        meta.mtime_nsec = 0;
        meta.file_size = static_cast<std::uint64_t>(std::filesystem::file_size(path, ec));
        return !ec;
#endif
    }

    void populate_variant_headers(catalog_variant& variant,
        std::string_view content_type, std::string_view content_encoding)
    {
        variant.content_length_str = std::to_string(variant.body.size());

        // Pre-format HTTP/1.1 status line + headers (without final CRLF so
        // response::append_serialized_headers_to can still append Date cleanly).
        variant.h1_headers.clear();
        variant.h1_headers.reserve(128U + content_type.size() +
            content_encoding.size() + variant.content_length_str.size());
        variant.h1_headers.append("HTTP/1.1 200 OK\r\nContent-Type: ");
        variant.h1_headers.append(content_type);
        variant.h1_headers.append("\r\nVary: Accept-Encoding\r\n");
        if (!content_encoding.empty())
        {
            variant.h1_headers.append("Content-Encoding: ");
            variant.h1_headers.append(content_encoding);
            variant.h1_headers.append("\r\n");
        }
        variant.h1_headers.append("Content-Length: ");
        variant.h1_headers.append(variant.content_length_str);
        variant.h1_headers.append("\r\n");

        // Pre-encode self-contained HPACK block (dynamic table capacity 0).
        std::vector<v2::header_field> fields;
        fields.reserve(5U);
        fields.push_back({":status", "200"});
        fields.push_back({"content-length", variant.content_length_str});
        fields.push_back({"content-type", std::string{content_type}});
        fields.push_back({"vary", "Accept-Encoding"});
        if (!content_encoding.empty())
            fields.push_back({"content-encoding", std::string{content_encoding}});

        v2::header_compression encoder(0);
        if (auto block = encoder.encode(fields))
        {
            variant.h2_headers.status = status::ok;
            variant.h2_headers.block = std::move(*block);
        }
        variant.valid = true;
    }

    auto build_catalog_entry(const std::string& full_path, std::string_view rel,
        const file_meta& meta, const static_file_cache_options& options)
        -> std::shared_ptr<const catalog_entry>
    {
        auto entry = std::make_shared<catalog_entry>();
        entry->full_path = full_path;
        entry->content_type = mime_type_for(rel);
        entry->mtime_sec = meta.mtime_sec;
        entry->mtime_nsec = meta.mtime_nsec;
        entry->file_size = meta.file_size;

        if (!read_file_bytes(full_path, entry->plain.body))
            return nullptr;
        populate_variant_headers(entry->plain, entry->content_type, {});

        if (options.serve_precompressed)
        {
            if (read_file_bytes(full_path + ".gz", entry->gzip.body) &&
                !entry->gzip.body.empty())
                populate_variant_headers(entry->gzip, entry->content_type, "gzip");
            if (read_file_bytes(full_path + ".br", entry->br.body) &&
                !entry->br.body.empty())
                populate_variant_headers(entry->br, entry->content_type, "br");
        }

        if (options.compress_on_the_fly && is_compressible_ext(rel) &&
            entry->plain.body.size() >= 256U)
        {
            if (!entry->gzip.valid &&
                compress_gzip_once(entry->plain.body, options.gzip_level, entry->gzip.body))
                populate_variant_headers(entry->gzip, entry->content_type, "gzip");
            if (!entry->br.valid &&
                compress_brotli_once(entry->plain.body, options.brotli_quality, entry->br.body))
                populate_variant_headers(entry->br, entry->content_type, "br");
        }

        return entry;
    }

    void emit_entry(request_context& request, const catalog_entry& entry,
        worker_catalog_pin& pin)
    {
        const auto ae = request.get_header("Accept-Encoding");
        const bool is_head = request.method() == "HEAD";
        const catalog_variant* chosen = &entry.plain;
        std::string_view encoding{};

        if (entry.br.valid && accepts_content_encoding(ae, "br"))
        {
            chosen = &entry.br;
            encoding = "br";
        }
        else if (entry.gzip.valid && accepts_content_encoding(ae, "gzip"))
        {
            chosen = &entry.gzip;
            encoding = "gzip";
        }

        auto& resp = request.resp();
        if (is_head)
        {
            resp.set_status(status::ok);
            resp.set_content_type(entry.content_type);
            resp.set_header("Vary", "Accept-Encoding");
            if (!encoding.empty())
                resp.set_header("Content-Encoding", encoding);
            resp.set_header("Content-Length", chosen->content_length_str);
            return;
        }

        auto lease = make_worker_lease(pin);
        resp.set_status(status::ok);
        resp.set_borrowed_body_preserve_headers(chosen->body, std::move(lease));
        if (resp.version() == http_version::http_2 && !chosen->h2_headers.block.empty())
        {
            resp.set_borrowed_preencoded_h2_headers(&chosen->h2_headers);
            return;
        }
        resp.set_borrowed_h1_headers(chosen->h1_headers);
    }

} // namespace

struct shared_catalog_store
{
    alignas(64) std::atomic<std::uint64_t> generation{1U};
    alignas(64) std::atomic<std::int64_t> next_revalidate_ns{0};
    mutable std::mutex mutex;
    std::shared_ptr<const static_catalog> published;

    shared_catalog_store()
        : published(std::make_shared<static_catalog>(static_catalog{.generation = 1U}))
    {
    }

    auto snapshot() const -> std::pair<std::shared_ptr<const static_catalog>, std::uint64_t>
    {
        std::lock_guard lock{mutex};
        return {published, published->generation};
    }

    void maybe_revalidate_all(const static_file_cache_options& options,
        std::int64_t now_ns)
    {
        const auto interval_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            options.revalidate_interval).count();
        auto expected = next_revalidate_ns.load(std::memory_order_relaxed);
        if (now_ns < expected)
            return;
        if (!next_revalidate_ns.compare_exchange_strong(
                expected, now_ns + interval_ns, std::memory_order_relaxed))
            return;

        std::lock_guard lock{mutex};
        if (!published || published->entries.empty())
            return;

        bool any_changed = false;
        for (const auto& [rel, entry] : published->entries)
        {
            file_meta meta{};
            if (!stat_regular_file(entry->full_path, meta) ||
                meta.mtime_sec != entry->mtime_sec ||
                meta.mtime_nsec != entry->mtime_nsec ||
                meta.file_size != entry->file_size)
            {
                any_changed = true;
                break;
            }
        }
        if (!any_changed)
            return;

        auto next_entries = published->entries;
        for (auto it = next_entries.begin(); it != next_entries.end();)
        {
            file_meta meta{};
            if (!stat_regular_file(it->second->full_path, meta))
            {
                it = next_entries.erase(it);
                continue;
            }
            if (meta.mtime_sec != it->second->mtime_sec ||
                meta.mtime_nsec != it->second->mtime_nsec ||
                meta.file_size != it->second->file_size)
            {
                if (meta.file_size > options.max_cached_file_size)
                {
                    it = next_entries.erase(it);
                    continue;
                }
                auto fresh = build_catalog_entry(
                    it->second->full_path, it->first, meta, options);
                if (fresh)
                    it->second = std::move(fresh);
                else
                {
                    it = next_entries.erase(it);
                    continue;
                }
            }
            ++it;
        }

        auto next = std::make_shared<static_catalog>();
        next->generation = published->generation + 1U;
        next->entries = std::move(next_entries);
        published = std::move(next);
        generation.store(published->generation, std::memory_order_release);
    }

    auto load_entry_single_flight(std::string_view rel, const std::string& full_path,
        const static_file_cache_options& options,
        std::shared_ptr<const static_catalog>& out_catalog,
        std::uint64_t& out_gen,
        bool& out_oversized) -> std::shared_ptr<const catalog_entry>
    {
        out_oversized = false;
        std::lock_guard lock{mutex};
        if (auto it = published->entries.find(rel); it != published->entries.end())
        {
            out_catalog = published;
            out_gen = published->generation;
            return it->second;
        }

        file_meta meta{};
        if (!stat_regular_file(full_path, meta))
        {
            out_catalog = published;
            out_gen = published->generation;
            return nullptr;
        }
        if (meta.file_size > options.max_cached_file_size)
        {
            out_oversized = true;
            out_catalog = published;
            out_gen = published->generation;
            return nullptr;
        }

        auto fresh = build_catalog_entry(full_path, rel, meta, options);
        if (!fresh)
        {
            out_catalog = published;
            out_gen = published->generation;
            return nullptr;
        }

        auto next = std::make_shared<static_catalog>();
        next->generation = published->generation + 1U;
        next->entries = published->entries;
        next->entries.emplace(std::string{rel}, fresh);
        published = std::move(next);
        out_catalog = published;
        out_gen = published->generation;
        generation.store(out_gen, std::memory_order_release);
        return fresh;
    }
};

static_file_server::static_file_server(static_file_cache_options options)
    : id_(g_next_static_server_id.fetch_add(1U, std::memory_order_relaxed)),
      options_(std::move(options)),
      store_(std::make_shared<shared_catalog_store>())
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
    auto& store = *static_cast<shared_catalog_store*>(store_.get());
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

    auto& pin = worker_pin_for(id_);
    const auto interval_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        options_.revalidate_interval).count();
    const auto now_ns = steady_now_ns();
    if (now_ns >= pin.next_check_ns)
    {
        pin.next_check_ns = now_ns + interval_ns;
        store.maybe_revalidate_all(options_, now_ns);
    }

    const auto latest_gen = store.generation.load(std::memory_order_acquire);
    if (!pin.current || pin.local_gen != latest_gen)
    {
        auto [snap, gen] = store.snapshot();
        pin.sync_to(snap, gen);
    }

    if (auto it = pin.current->entries.find(rel); it != pin.current->entries.end())
    {
        emit_entry(request, *it->second, pin);
        return;
    }

    thread_local std::string full_path;
    full_path.clear();
    full_path.reserve(options_.root.size() + 1U + rel.size());
    full_path.append(options_.root);
    full_path.push_back('/');
    full_path.append(rel);

    std::shared_ptr<const static_catalog> updated_catalog;
    std::uint64_t updated_gen{};
    bool oversized = false;
    auto loaded = store.load_entry_single_flight(
        rel, full_path, options_, updated_catalog, updated_gen, oversized);

    if (updated_catalog)
        pin.sync_to(updated_catalog, updated_gen);

    if (loaded)
    {
        emit_entry(request, *loaded, pin);
        return;
    }

    if (oversized)
    {
        std::string plain;
        if (!read_file_bytes(full_path, plain))
        {
            request.text(status::not_found, "Not Found");
            return;
        }
        auto& resp = request.resp();
        resp.set_status(status::ok);
        resp.set_content_type(mime_type_for(rel));
        if (request.method() != "HEAD")
            resp.set_body(std::move(plain));
        return;
    }

    request.text(status::not_found, "Not Found");
}

} // namespace cnetmod::http
