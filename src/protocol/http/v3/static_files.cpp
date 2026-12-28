module;

#include <cnetmod/config.hpp>
#ifdef __linux__
    #include <time.h>
#endif

module cnetmod.protocol.http.v3.static_files;

import std;
import cnetmod.core.file;
import cnetmod.coro.cancel;
import cnetmod.executor.async_op;
import cnetmod.io.io_context;
import cnetmod.protocol.http.semantics;
import cnetmod.protocol.http.v3.session;
import cnetmod.protocol.http.v3.qpack;

namespace cnetmod::http::v3 {
namespace {

    struct cached_static_file
    {
        std::filesystem::path selected_path;
        std::filesystem::file_time_type modified_at;
        std::uintmax_t size{};
        std::string mime_type;
        std::string content_encoding;
        std::shared_ptr<const std::string> content;
        std::chrono::steady_clock::time_point validated_at;
        // A cached resource always answers 200 with the same fields, so its
        // complete HEADERS block is encoded once and copied per request.
        std::shared_ptr<const qpack_static_response_headers> encoded_headers;
        // Pre-framed complete HTTP/3 wire image (HEADERS + DATA frame header +
        // body) for zero-allocation, zero-prefix GET responses.
        std::shared_ptr<const std::string> prepared_wire;
    };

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

    struct v3_catalog_snapshot
    {
        std::uint64_t generation{1U};
        std::unordered_map<std::string, std::shared_ptr<const cached_static_file>, sv_hash, sv_equal> entries;
    };

    struct worker_static_holder
    {
        std::shared_ptr<const cached_static_file> keep_alive;
        std::string wire;
    };

    struct worker_cached_handles
    {
        std::shared_ptr<const cached_static_file> source;
        std::shared_ptr<const std::string> local_content;
        std::shared_ptr<const std::string> local_wire;
        std::shared_ptr<const qpack_static_response_headers> local_headers;
    };

    struct worker_v3_pin
    {
        std::shared_ptr<const v3_catalog_snapshot> current;
        std::uint64_t local_gen{0};
        std::int64_t next_check_ns{0};
        std::uint32_t req_tick{0};
        // Per-worker isolated shared_ptr control blocks for hot small files
        // (<= 256 KiB): every QUIC STREAM frame created and retired on this
        // worker increments/decrements an L1-local refcount with zero
        // cross-core / cross-NUMA atomic cache-line bouncing.
        std::unordered_map<std::string, worker_cached_handles, sv_hash, sv_equal> local_handles;
    };

    inline std::atomic<std::uint64_t> g_next_static_state_id{1U};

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

    struct static_file_state
    {
        explicit static_file_state(static_file_options value)
            : id(g_next_static_state_id.fetch_add(1U, std::memory_order_relaxed)),
              options(std::move(value)),
              published(std::make_shared<v3_catalog_snapshot>()) {}

        std::uint64_t id;
        static_file_options options;
        alignas(64) std::atomic<std::uint64_t> generation{1U};
        alignas(64) std::atomic<std::int64_t> next_revalidate_ns{0};
        mutable std::mutex mutex;
        std::shared_ptr<const v3_catalog_snapshot> published;

        auto snapshot() const -> std::pair<std::shared_ptr<const v3_catalog_snapshot>, std::uint64_t>
        {
            std::lock_guard lock{mutex};
            return {published, published->generation};
        }
    };

    auto worker_pin_for(std::uint64_t id) -> worker_v3_pin&
    {
        thread_local std::unordered_map<std::uint64_t, worker_v3_pin> pins;
        thread_local std::uint64_t last_id = 0;
        thread_local worker_v3_pin* last_pin = nullptr;
        if (last_pin != nullptr && last_id == id)
            return *last_pin;
        auto& entry = pins[id];
        last_id = id;
        last_pin = &entry;
        return entry;
    }

    auto is_simple_relative_path(std::string_view value) noexcept -> bool
    {
        if (value.empty() || value.front() == '/' || value.front() == '\\')
            return false;
        for (std::size_t i = 0; i < value.size(); ++i)
        {
            const char ch = value[i];
            if (ch == '%' || ch == '\\' || ch == '\0')
                return false;
            if (ch == '.' && i + 1 < value.size() && value[i + 1] == '.')
                return false;
        }
        return true;
    }

    auto hex_value(char value) noexcept -> int
    {
        if (value >= '0' && value <= '9')
            return value - '0';
        if (value >= 'a' && value <= 'f')
            return value - 'a' + 10;
        if (value >= 'A' && value <= 'F')
            return value - 'A' + 10;
        return -1;
    }

    auto decode_path(std::string_view encoded)
        -> std::expected<std::string, std::error_code>
    {
        std::string decoded;
        decoded.reserve(encoded.size());
        for (std::size_t index = 0; index < encoded.size(); ++index)
        {
            if (encoded[index] != '%')
            {
                decoded.push_back(encoded[index]);
                continue;
            }
            if (index + 2 >= encoded.size())
                return std::unexpected(
                    std::make_error_code(std::errc::invalid_argument));
            const auto high = hex_value(encoded[index + 1]);
            const auto low = hex_value(encoded[index + 2]);
            if (high < 0 || low < 0)
                return std::unexpected(
                    std::make_error_code(std::errc::invalid_argument));
            const auto value = static_cast<char>((high << 4) | low);
            if (value == '\0' || value == '\\')
                return std::unexpected(
                    std::make_error_code(std::errc::invalid_argument));
            decoded.push_back(value);
            index += 2;
        }
        return decoded;
    }

    auto is_within_root(const std::filesystem::path& root,
        const std::filesystem::path& candidate) -> bool
    {
        const auto relative = candidate.lexically_relative(root);
        return !relative.empty() && !relative.is_absolute() &&
            *relative.begin() != "..";
    }

    auto populate_response(const cached_static_file& resource,
        http_method method, http3_response& response,
        const worker_cached_handles* local = nullptr)
        -> std::expected<void, std::error_code>
    {
        response.status = status::ok;
        const auto& content = (local && local->local_content) ? local->local_content : resource.content;
        const auto& headers = (local && local->local_headers) ? local->local_headers : resource.encoded_headers;
        // Decide before constructing fields: a resource-only response uses
        // the cached block without allocating a temporary header map.
        // Existing caller fields retain their values on the ordinary path.
        if (content && headers && response.headers.empty())
        {
            response.static_headers = headers;
            if (method != http_method::HEAD && resource.size > 0)
            {
                if (local && local->local_wire)
                    response.prepared_shared_wire = local->local_wire;
                else if (resource.prepared_wire)
                    response.prepared_shared_wire = resource.prepared_wire;
            }
        }
        else
        {
            response.static_headers.reset();
            response.prepared_shared_wire.reset();
            response.headers.emplace("content-type", resource.mime_type);
            response.headers.emplace("content-length", std::to_string(resource.size));
            response.headers.emplace("vary", "Accept-Encoding");
            if (!resource.content_encoding.empty())
                response.headers.emplace("content-encoding", resource.content_encoding);
        }

        if (method == http_method::HEAD || resource.size == 0)
            return {};
        if (content)
        {
            response.shared_body = content;
            return {};
        }

        auto opened = file::open(resource.selected_path, open_mode::read);
        if (!opened)
            return std::unexpected(opened.error());
        auto source = std::make_shared<file>(std::move(*opened));
        auto offset = std::make_shared<std::uint64_t>(0);
        auto remaining = std::make_shared<std::uint64_t>(resource.size);
        response.body_source = std::make_shared<response_body_source>(
            [source, offset, remaining](cancel_token& cancellation)
                -> task<std::optional<request_body_chunk>>
            {
                if (cancellation.is_cancelled() || *remaining == 0)
                    co_return std::nullopt;
                auto* io = io_context::current();
                if (!io)
                    co_return std::nullopt;
                constexpr std::size_t chunk_size = 64U * 1024U;
                const auto requested = static_cast<std::size_t>(
                    std::min<std::uint64_t>(*remaining, chunk_size));
                request_body_chunk chunk(requested);
                auto read = co_await async_file_read(*io, *source,
                    chunk.writable_view(), *offset, cancellation);
                if (!read || *read == 0)
                    co_return std::nullopt;
                chunk.resize(*read);
                *offset += *read;
                *remaining -= *read;
                co_return chunk;
            },
            resource.size);
        return {};
    }

} // namespace

auto serve_dir(static_file_options options) -> static_file_handler
{
    std::error_code canonical_error;
    options.root = std::filesystem::weakly_canonical(
        options.root, canonical_error);
    auto shared = std::make_shared<static_file_state>(std::move(options));

    return [shared, canonical_error](http3_request& request,
               http3_response& response) -> std::expected<bool, std::error_code>
    {
        if (canonical_error)
            return std::unexpected(canonical_error);

        const auto query = request.path.find('?');
        const auto path = std::string_view{request.path}.substr(0, query);
        if (!path.starts_with(shared->options.url_prefix))
            return false;

        if (request.method != http_method::GET &&
            request.method != http_method::HEAD)
        {
            response.status = status::method_not_allowed;
            response.headers.emplace("allow", "GET, HEAD");
            return true;
        }

        const auto raw_subpath = path.substr(shared->options.url_prefix.size());
        std::string decoded_storage;
        std::string_view relative_sv;
        if (raw_subpath.empty())
        {
            relative_sv = shared->options.index_file;
        }
        else if (is_simple_relative_path(raw_subpath))
        {
            relative_sv = raw_subpath;
        }
        else
        {
            auto decoded = decode_path(raw_subpath);
            if (!decoded)
            {
                response.status = status::bad_request;
                return true;
            }
            if (decoded->empty())
                *decoded = shared->options.index_file;
            const std::filesystem::path relative_check{*decoded};
            if (relative_check.is_absolute() || relative_check.has_root_name())
            {
                response.status = status::forbidden;
                return true;
            }
            for (const auto& component : relative_check)
            {
                if (component == "..")
                {
                    response.status = status::forbidden;
                    return true;
                }
            }
            decoded_storage = std::move(*decoded);
            relative_sv = decoded_storage;
        }

        const auto encoding = request.headers.find("accept-encoding");
        const auto accepted = encoding == request.headers.end()
            ? std::string_view{}
            : std::string_view{encoding->second};
        auto requested_encoding = std::string_view{"identity"};
        if (shared->options.serve_precompressed)
        {
            if (accepts_content_encoding(accepted, "br"))
                requested_encoding = "br";
            else if (accepts_content_encoding(accepted, "gzip"))
                requested_encoding = "gzip";
        }
        thread_local std::string key_buf;
        key_buf.clear();
        key_buf.reserve(relative_sv.size() + 1U + requested_encoding.size());
        key_buf.append(relative_sv);
        key_buf.push_back('\n');
        key_buf.append(requested_encoding);

        auto& pin = worker_pin_for(shared->id);
        const auto latest_gen = shared->generation.load(std::memory_order_acquire);
        if (!pin.current || pin.local_gen != latest_gen)
        {
            auto [snap, gen] = shared->snapshot();
            pin.current = std::move(snap);
            pin.local_gen = gen;
            pin.local_handles.clear();
        }

        // Single-flight periodic revalidation using coarse monotonic clock (~4ns vDSO),
        // amortized every 64 requests via bitmask when revalidate_interval > 0.
        const auto interval_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            shared->options.revalidate_interval).count();
        if (interval_ns <= 0 || (++pin.req_tick & 63U) == 0U)
        {
            const auto now_ns = steady_now_ns();
            if (now_ns >= pin.next_check_ns)
            {
                pin.next_check_ns = now_ns + interval_ns;
                auto expected = shared->next_revalidate_ns.load(std::memory_order_relaxed);
                if (now_ns >= expected &&
                    shared->next_revalidate_ns.compare_exchange_strong(
                        expected, now_ns + interval_ns, std::memory_order_relaxed))
                {
                    std::lock_guard lock{shared->mutex};
                    bool any_stale = false;
                    for (const auto& [k, entry] : shared->published->entries)
                    {
                        std::error_code ec;
                        const auto sz = std::filesystem::file_size(entry->selected_path, ec);
                        const auto mt = ec ? std::filesystem::file_time_type{}
                                           : std::filesystem::last_write_time(entry->selected_path, ec);
                        if (ec || sz != entry->size || mt != entry->modified_at)
                        {
                            any_stale = true;
                            break;
                        }
                    }
                    if (any_stale)
                    {
                        auto next = std::make_shared<v3_catalog_snapshot>();
                        next->generation = shared->published->generation + 1U;
                        for (const auto& [k, entry] : shared->published->entries)
                        {
                            std::error_code ec;
                            const auto sz = std::filesystem::file_size(entry->selected_path, ec);
                            const auto mt = ec ? std::filesystem::file_time_type{}
                                               : std::filesystem::last_write_time(entry->selected_path, ec);
                            if (!ec && sz == entry->size && mt == entry->modified_at)
                                next->entries.emplace(k, entry);
                        }
                        shared->published = std::move(next);
                        shared->generation.store(shared->published->generation, std::memory_order_release);
                        pin.current = shared->published;
                        pin.local_gen = shared->published->generation;
                    }
                }
            }
        }

        if (auto cached_it = pin.current->entries.find(std::string_view{key_buf});
            cached_it != pin.current->entries.end())
        {
            const auto& entry_ptr = cached_it->second;
            const worker_cached_handles* local_ptr = nullptr;
            constexpr std::uintmax_t kPerWorkerCloneLimit = 256U * 1024U;
            if (entry_ptr->prepared_wire && entry_ptr->size <= kPerWorkerCloneLimit)
            {
                auto local_it = pin.local_handles.find(std::string_view{key_buf});
                if (local_it == pin.local_handles.end() || local_it->second.source != entry_ptr)
                {
                    auto holder = std::make_shared<worker_static_holder>(
                        worker_static_holder{entry_ptr, *entry_ptr->prepared_wire});
                    worker_cached_handles h;
                    h.source = entry_ptr;
                    if (entry_ptr->content)
                        h.local_content = std::shared_ptr<const std::string>(
                            holder, entry_ptr->content.get());
                    h.local_wire = std::shared_ptr<const std::string>(
                        holder, std::addressof(holder->wire));
                    if (entry_ptr->encoded_headers)
                        h.local_headers = std::shared_ptr<const qpack_static_response_headers>(
                            holder, entry_ptr->encoded_headers.get());
                    auto [ins_it, _] = pin.local_handles.insert_or_assign(
                        cached_it->first, std::move(h));
                    local_ptr = std::addressof(ins_it->second);
                }
                else
                {
                    local_ptr = std::addressof(local_it->second);
                }
            }
            auto populated = populate_response(*entry_ptr, request.method, response, local_ptr);
            if (!populated)
                return std::unexpected(populated.error());
            return true;
        }

        // Single-flight cold miss load into the shared 1x immutable catalog.
        std::lock_guard lock{shared->mutex};
        if (auto it = shared->published->entries.find(std::string_view{key_buf});
            it != shared->published->entries.end())
        {
            pin.current = shared->published;
            pin.local_gen = shared->published->generation;
            auto populated = populate_response(*it->second, request.method, response);
            if (!populated)
                return std::unexpected(populated.error());
            return true;
        }
        const auto now = std::chrono::steady_clock::now();
        const cached_static_file* cached = nullptr;

        const std::filesystem::path relative{relative_sv};
        std::error_code path_error;
        auto original = std::filesystem::weakly_canonical(
            shared->options.root / relative, path_error);
        if (path_error || !is_within_root(shared->options.root, original))
        {
            response.status = status::not_found;
            return true;
        }
        if (std::filesystem::is_directory(original, path_error))
            original = std::filesystem::weakly_canonical(
                original / shared->options.index_file, path_error);
        if (path_error || !std::filesystem::is_regular_file(original, path_error))
        {
            response.status = status::not_found;
            return true;
        }

        auto selected = original;
        std::string content_encoding;
        if (requested_encoding == "br")
        {
            auto brotli = original;
            brotli += ".br";
            if (std::filesystem::is_regular_file(brotli, path_error))
            {
                selected = std::move(brotli);
                content_encoding = "br";
            }
            path_error.clear();
        }
        if ((requested_encoding == "gzip" ||
                (requested_encoding == "br" && content_encoding.empty() &&
                    accepts_content_encoding(accepted, "gzip"))))
        {
            auto gzip = original;
            gzip += ".gz";
            if (std::filesystem::is_regular_file(gzip, path_error))
            {
                selected = std::move(gzip);
                content_encoding = "gzip";
            }
            path_error.clear();
        }

        const auto size = std::filesystem::file_size(selected, path_error);
        if (path_error)
            return std::unexpected(path_error);
        const auto modified = std::filesystem::last_write_time(
            selected, path_error);
        if (path_error)
            return std::unexpected(path_error);

        std::shared_ptr<const std::string> content;
        if (cached && cached->selected_path == selected &&
            cached->modified_at == modified && cached->size == size)
            content = cached->content;
        else if (shared->options.cache_max_file_size != 0U &&
            size <= shared->options.cache_max_file_size)
        {
            auto loaded = std::make_shared<std::string>(
                static_cast<std::size_t>(size), '\0');
            std::ifstream input{selected, std::ios::binary};
            if (!input ||
                !input.read(loaded->data(),
                    static_cast<std::streamsize>(loaded->size())))
                return std::unexpected(std::make_error_code(std::errc::io_error));
            content = std::move(loaded);
        }

        cached_static_file refreshed{
            .selected_path = std::move(selected),
            .modified_at = modified,
            .size = size,
            .mime_type = std::string{
                guess_mime_type(original.extension().string())},
            .content_encoding = std::move(content_encoding),
            .content = std::move(content),
            .validated_at = now,
        };
        if (refreshed.content)
        {
            std::vector<header_field> fields{
                {"content-type", refreshed.mime_type},
                {"content-length", std::to_string(refreshed.size)},
                {"vary", "Accept-Encoding"}};
            if (!refreshed.content_encoding.empty())
                fields.push_back({"content-encoding", refreshed.content_encoding});
            if (auto encoded = qpack_static_response_headers::encode(
                    status::ok, fields))
            {
                refreshed.encoded_headers =
                    std::make_shared<const qpack_static_response_headers>(
                        std::move(*encoded));
            }
            if (auto prepared = http3_prepared_response::encode(
                    status::ok, fields, *refreshed.content))
            {
                refreshed.prepared_wire = std::make_shared<const std::string>(
                    prepared->payload(false));
            }
        }
        auto entry_ptr = std::make_shared<cached_static_file>(std::move(refreshed));
        auto next = std::make_shared<v3_catalog_snapshot>();
        next->generation = shared->published->generation + 1U;
        next->entries = shared->published->entries;
        next->entries.insert_or_assign(std::string{key_buf}, entry_ptr);
        shared->published = std::move(next);
        shared->generation.store(shared->published->generation, std::memory_order_release);
        pin.current = shared->published;
        pin.local_gen = shared->published->generation;
        auto populated = populate_response(*entry_ptr, request.method, response);
        if (!populated)
            return std::unexpected(populated.error());
        return true;
    };
}

} // namespace cnetmod::http::v3
