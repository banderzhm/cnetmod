module;

#include <cnetmod/config.hpp>
#include <ctime>

#if defined(CNETMOD_HAS_IO_URING) && defined(CNETMOD_HAS_IO_URING_BUFFER_RING)
    #include <cstdlib>
    #include <liburing.h>
    #include <sys/socket.h>
#endif

module cnetmod.protocol.http;

import std;
import cnetmod.protocol.http.semantics;
import :parser;
import :request;
import :response;
import :router;
import :cookie;
import :server;
import cnetmod.core.error;
import cnetmod.core.log;
import cnetmod.core.buffer;
import cnetmod.core.socket;
import cnetmod.core.address;
import cnetmod.core.file;
import cnetmod.io.io_context;
import cnetmod.coro.task;
import cnetmod.coro.cancel;
import cnetmod.coro.timer;
import cnetmod.coro.spawn;
import cnetmod.coro.wait_group;
import cnetmod.executor.async_op;
import cnetmod.executor.pool;
import cnetmod.protocol.tcp;
import cnetmod.utils.concurrent_containers.atomic_rw_latch;
import cnetmod.utils.concurrent_containers.striped_hash_map;
import cnetmod.protocol.http.v2.session;
import cnetmod.protocol.http.v2.header_compression;

#if defined(CNETMOD_HAS_IO_URING) && defined(CNETMOD_HAS_IO_URING_BUFFER_RING)
import cnetmod.io.platform.io_uring;
import cnetmod.io.platform.io_uring_recv_service;
import cnetmod.io.platform.io_uring_multishot_recv;
#endif

#ifdef CNETMOD_HAS_SSL
import cnetmod.core.ssl;
#endif

namespace cnetmod::http {

// =============================================================================
// Static File Serving Implementation
// =============================================================================

namespace detail {

    std::atomic<std::uint64_t> next_static_file_state_id{1};

    struct cached_static_file
    {
        std::filesystem::path selected_path;
        std::filesystem::file_time_type modified_at;
        std::uint64_t size{};
        std::string mime_type;
        std::string content_encoding;
        std::shared_ptr<const std::string> content;
        std::chrono::steady_clock::time_point validated_at;
        // The fixed 200 response shape is HPACK-encoded once per resource
        // without dynamic-table references, so HTTP/2 can replay it verbatim.
        std::shared_ptr<const preencoded_header_block> h2_headers;
    };

    struct static_file_state
    {
        explicit static_file_state(static_file_options value)
            : identity(next_static_file_state_id.fetch_add(
                  1, std::memory_order_relaxed)),
              options(std::move(value)), entries(64U, 16U) {}

        std::uint64_t identity;
        static_file_options options;
        concurrent_containers::striped_hash_map<std::string,
            std::shared_ptr<const cached_static_file>>
            entries;
    };

    struct local_static_file_entry
    {
        const static_file_state* state{};
        std::uint64_t identity{};
        std::string relative;
        std::string encoding;
        std::shared_ptr<const cached_static_file> resource;
    };

    auto local_static_file_slot(const static_file_state& state,
        std::string_view relative, std::string_view encoding) noexcept
        -> local_static_file_entry&
    {
        // Request coroutines stay on their owning event-loop thread. A tiny
        // direct-mapped cache therefore removes the shared striped-map lock and
        // shared_ptr refcount from the static-file hit path without weakening
        // cross-loop cache ownership or revalidation.
        thread_local std::array<local_static_file_entry, 8> entries;
        auto hash = std::hash<std::string_view>{}(relative);
        hash ^= std::hash<std::string_view>{}(encoding) +
            0x9e3779b97f4a7c15ULL + (hash << 6U) + (hash >> 2U);
        hash ^= static_cast<std::size_t>(state.identity);
        return entries[hash & (entries.size() - 1U)];
    }

    struct static_file_stream
    {
        file source;
        io_context* io{};
        std::uint64_t offset{};
        std::uint64_t remaining{};
    };

    auto refresh_static_file(static_file_state& state, request_context& ctx,
        const std::string& relative, std::string_view accepted,
        std::string_view requested_encoding, std::string key,
        std::chrono::steady_clock::time_point now,
        std::shared_ptr<const cached_static_file> cached)
        -> task<std::expected<std::shared_ptr<const cached_static_file>,
            std::error_code>>
    {
        auto original = state.options.root / relative;
        std::error_code error;
        if (std::filesystem::is_directory(original, error))
            original /= state.options.index_file;
        if (error || !std::filesystem::is_regular_file(original, error))
            co_return std::unexpected(error ? error : std::make_error_code(std::errc::no_such_file_or_directory));

        auto selected = original;
        auto content_encoding = std::string{};
        if (requested_encoding != "identity")
        {
            auto variant = original;
            variant += requested_encoding == "br" ? ".br" : ".gz";
            if (std::filesystem::is_regular_file(variant, error) && !error)
            {
                selected = std::move(variant);
                content_encoding = requested_encoding == "br" ? "br" : "gzip";
            }
            error.clear();
            if (content_encoding.empty() && requested_encoding == "br" &&
                accepts_content_encoding(accepted, "gzip"))
            {
                variant = original;
                variant += ".gz";
                if (std::filesystem::is_regular_file(variant, error) && !error)
                {
                    selected = std::move(variant);
                    content_encoding = "gzip";
                }
                error.clear();
            }
        }

        const auto size = std::filesystem::file_size(selected, error);
        if (error)
            co_return std::unexpected(error);
        const auto modified = std::filesystem::last_write_time(selected, error);
        if (error)
            co_return std::unexpected(error);

        if (cached && cached->selected_path == selected &&
            cached->size == size && cached->modified_at == modified)
        {
            auto refreshed = std::make_shared<cached_static_file>(*cached);
            refreshed->validated_at = now;
            state.entries.insert_or_assign(key, refreshed);
            co_return refreshed;
        }

        std::shared_ptr<const std::string> content;
        if (state.options.cache_max_file_size != 0U &&
            size <= state.options.cache_max_file_size)
        {
            auto loaded = co_await async_file_read_all(ctx.io_ctx(), selected);
            if (!loaded)
                co_return std::unexpected(loaded.error());
            content = std::make_shared<const std::string>(std::move(*loaded));
        }

        auto result = std::make_shared<cached_static_file>(cached_static_file{
            .selected_path = std::move(selected),
            .modified_at = modified,
            .size = size,
            .mime_type = std::string{guess_mime_type(
                original.extension().string())},
            .content_encoding = std::move(content_encoding),
            .content = std::move(content),
            .validated_at = now,
        });
        if (result->content)
        {
            std::vector<v2::header_field> fields{
                {":status", "200"},
                {"content-length", std::to_string(result->size)},
                {"content-type", result->mime_type},
                {"accept-ranges", "bytes"}};
            if (state.options.serve_precompressed)
                fields.push_back({"vary", "Accept-Encoding"});
            if (!result->content_encoding.empty())
                fields.push_back({"content-encoding", result->content_encoding});
            // Capacity 0 forbids dynamic-table insertions, so the resulting
            // block is self-contained and safe to share across connections.
            v2::header_compression encoder(0);
            if (auto block = encoder.encode(fields))
            {
                result->h2_headers =
                    std::make_shared<const preencoded_header_block>(
                        preencoded_header_block{status::ok, std::move(*block)});
            }
        }
        state.entries.insert_or_assign(std::move(key), result);
        co_return result;
    }

    auto serve_dir_body(static_file_state& state, request_context& ctx)
        -> task<void>
    {
        auto rel_path = ctx.wildcard();
        if (rel_path.empty())
            rel_path = state.options.index_file;

        auto rel_str = std::string(rel_path);
        if (rel_str.find("..") != std::string::npos)
        {
            ctx.text(status::forbidden, "403 Forbidden");
            co_return;
        }

        const auto range_hdr = ctx.get_header("Range");
        const auto accepted = ctx.get_header("Accept-Encoding");
        auto requested_encoding = std::string_view{"identity"};
        if (range_hdr.empty() && state.options.serve_precompressed)
        {
            if (accepts_content_encoding(accepted, "br"))
                requested_encoding = "br";
            else if (accepts_content_encoding(accepted, "gzip"))
                requested_encoding = "gzip";
        }
        const auto now = std::chrono::steady_clock::now();
        auto& local = local_static_file_slot(
            state, rel_path, requested_encoding);
        const auto local_hit = local.state == &state &&
            local.identity == state.identity && local.relative == rel_path &&
            local.encoding == requested_encoding && local.resource &&
            now - local.resource->validated_at <
                state.options.revalidate_interval;

        std::shared_ptr<const cached_static_file> resolved_owner;
        const cached_static_file* resolved_resource{};
        if (local_hit)
            resolved_resource = local.resource.get();
        else
        {
            auto key = rel_str;
            key.push_back('\n');
            key.append(requested_encoding);
            auto cached = state.entries.find(key).value_or(nullptr);
            std::expected<std::shared_ptr<const cached_static_file>,
                std::error_code>
                resolved{cached};
            if (!cached || now - cached->validated_at >=
                    state.options.revalidate_interval)
                resolved = co_await refresh_static_file(state, ctx, rel_str,
                    accepted, requested_encoding, std::move(key), now,
                    std::move(cached));
            if (!resolved)
            {
                if (resolved.error() ==
                    std::errc::no_such_file_or_directory)
                    ctx.not_found();
                else
                    ctx.text(status::internal_server_error,
                        "500 Cannot read file");
                co_return;
            }
            resolved_owner = std::move(*resolved);
            local.state = &state;
            local.identity = state.identity;
            local.relative = rel_str;
            local.encoding = requested_encoding;
            local.resource = resolved_owner;
            resolved_resource = resolved_owner.get();
        }
        const auto& resource = *resolved_resource;
        const auto file_size = resource.size;

        std::uint64_t range_start = 0;
        std::uint64_t range_end = file_size == 0 ? 0 : file_size - 1;
        bool is_range = false;

        if (!range_hdr.empty() && range_hdr.starts_with("bytes="))
        {
            auto spec = range_hdr.substr(6);
            auto dash = spec.find('-');
            if (dash != std::string_view::npos)
            {
                auto start_str = spec.substr(0, dash);
                auto end_str = spec.substr(dash + 1);
                if (!start_str.empty())
                {
                    std::from_chars(start_str.data(), start_str.data() + start_str.size(),
                        range_start);
                }
                if (!end_str.empty())
                {
                    std::from_chars(end_str.data(), end_str.data() + end_str.size(),
                        range_end);
                }
                if (file_size != 0 && range_start <= range_end &&
                    range_end < file_size)
                {
                    is_range = true;
                }
            }
        }

        auto& resp = ctx.resp();
        if (!is_range && resource.content && resp.version() == http_version::http_2 &&
            resource.h2_headers)
        {
            // The immutable HPACK block already contains status, length,
            // content type, range support, encoding and Vary. Building the
            // dynamic header map first only to discard it in the H2 encoder
            // adds several string/map allocations to every cache hit.
            resp.set_status(status::ok);
            resp.set_shared_body_preserve_headers(resource.content);
            resp.set_preencoded_h2_headers(resource.h2_headers);
            co_return;
        }
        if (is_range)
        {
            resp.set_status(status::partial_content);
            auto content_len = range_end - range_start + 1;
            resp.set_header("Content-Range", std::format("bytes {}-{}/{}", range_start, range_end, file_size));
            resp.set_header("Content-Length", std::to_string(content_len));
        }
        else
        {
            resp.set_status(status::ok);
            resp.set_header("Content-Length", std::to_string(file_size));
            range_start = 0;
            range_end = file_size == 0 ? 0 : file_size - 1;
        }
        resp.set_header("Content-Type", resource.mime_type);
        resp.set_header("Accept-Ranges", "bytes");
        if (state.options.serve_precompressed)
            resp.set_header("Vary", "Accept-Encoding");
        if (!resource.content_encoding.empty())
            resp.set_header("Content-Encoding", resource.content_encoding);

        const auto content_length = file_size == 0
            ? std::uint64_t{0}
            : range_end - range_start + 1;
        if (resource.content)
        {
            if (!is_range)
            {
                resp.set_shared_body(resource.content);
                resp.set_preencoded_h2_headers(resource.h2_headers);
            }
            else
                resp.set_body(std::string_view{
                    resource.content->data() + range_start,
                    static_cast<std::size_t>(content_length)});
            co_return;
        }

        auto opened = file::open(resource.selected_path, open_mode::read);
        if (!opened)
        {
            ctx.text(status::internal_server_error, "500 Cannot open file");
            co_return;
        }
        auto stream = std::make_shared<static_file_stream>(static_file_stream{
            .source = std::move(*opened),
            .io = &ctx.io_ctx(),
            .offset = range_start,
            .remaining = content_length,
        });
        constexpr std::size_t chunk_size = 64U * 1024U;
        resp.set_body_source(std::make_shared<response_body_source>(
            [stream, chunk_size](cancel_token& token)
                -> task<std::optional<request_body_chunk>>
            {
                if (token.is_cancelled() || stream->remaining == 0)
                    co_return std::nullopt;
                const auto read_size = static_cast<std::size_t>(
                    std::min<std::uint64_t>(stream->remaining, chunk_size));
                request_body_chunk chunk(read_size);
                auto read = co_await async_file_read(*stream->io,
                    stream->source, chunk.writable_view(), stream->offset, token);
                if (!read || *read == 0)
                    co_return std::nullopt;
                chunk.resize(*read);
                stream->offset += *read;
                stream->remaining -= *read;
                co_return chunk;
            },
            content_length));
        co_return;
    }

} // namespace detail

auto serve_dir(static_file_options opts) -> handler_fn
{
    auto state = std::make_shared<detail::static_file_state>(std::move(opts));
    return [state](request_context& ctx) -> task<void>
    {
        return detail::serve_dir_body(*state, ctx);
    };
}

// =============================================================================
// File Upload Implementation
// =============================================================================

namespace detail {

    auto save_upload_body(const upload_options& opts, request_context& ctx)
        -> task<void>
    {
        auto body = ctx.body();
        if (body.empty())
        {
            ctx.text(status::bad_request, "Empty body");
            co_return;
        }

        if (body.size() > opts.max_size)
        {
            ctx.text(status::payload_too_large, "File too large");
            co_return;
        }

        std::error_code ec;
        std::filesystem::create_directories(opts.save_dir, ec);

        auto ct = ctx.get_header("Content-Type");
        auto ct_parsed = parse_content_type(ct);

        if (ct_parsed.mime == "multipart/form-data")
        {
            auto form_r = ctx.parse_form();
            if (!form_r)
            {
                ctx.text(status::bad_request, std::format("Multipart parse error: {}", form_r.error().message()));
                co_return;
            }
            auto& form = **form_r;

            std::string json_files = "[";
            bool first = true;

            for (auto& ff : form.all_files())
            {
                auto fname = ff.filename;
                if (fname.empty())
                    fname = opts.default_filename;
                if (fname.find("..") != std::string::npos ||
                    fname.find('/') != std::string::npos ||
                    fname.find('\\') != std::string::npos)
                {
                    fname = opts.default_filename;
                }

                auto full_path = opts.save_dir / fname;
                auto f = file::open(full_path, open_mode::write | open_mode::create | open_mode::truncate);
                if (!f)
                    continue;

                auto wr = co_await async_file_write(
                    ctx.io_ctx(), *f, const_buffer{ff.data.data(), ff.data.size()});
                if (!wr)
                    continue;

                if (!first)
                    json_files += ",";
                json_files += std::format(
                    R"({{"field":"{}","filename":"{}","size":{},"type":"{}"}})",
                    ff.field_name, fname, ff.data.size(), ff.content_type);
                first = false;
            }
            json_files += "]";

            std::string json_fields = "[";
            first = true;
            for (auto& field : form.all_fields())
            {
                if (!first)
                    json_fields += ",";
                json_fields += std::format(R"({{"name":"{}","value":"{}"}})", field.name,
                    field.value);
                first = false;
            }
            json_fields += "]";

            ctx.json(
                status::ok,
                std::format(
                    R"({{"files":{},"fields":{},"file_count":{},"field_count":{}}})",
                    json_files, json_fields, form.file_count(), form.field_count()));
            co_return;
        }

        // Raw body mode
        std::string filename = opts.default_filename;
        auto qs = ctx.query_string();
        auto name_pos = qs.find("name=");
        if (name_pos != std::string_view::npos)
        {
            auto start = name_pos + 5;
            auto end = qs.find('&', start);
            auto name = (end != std::string_view::npos) ? qs.substr(start, end - start)
                                                        : qs.substr(start);
            if (!name.empty())
            {
                auto name_str = std::string(name);
                if (name_str.find("..") == std::string::npos &&
                    name_str.find('/') == std::string::npos &&
                    name_str.find('\\') == std::string::npos)
                {
                    filename = std::move(name_str);
                }
            }
        }

        auto full_path = opts.save_dir / filename;
        auto f = file::open(full_path, open_mode::write | open_mode::create | open_mode::truncate);
        if (!f)
        {
            ctx.text(status::internal_server_error, "Cannot create file");
            co_return;
        }

        auto wr = co_await async_file_write(ctx.io_ctx(), *f,
            const_buffer{body.data(), body.size()});
        if (!wr)
        {
            ctx.text(status::internal_server_error, "Write failed");
            co_return;
        }

        ctx.json(status::ok, std::format(R"({{"filename":"{}","size":{}}})", filename, body.size()));
        co_return;
    }

    auto not_found_handler(request_context& ctx) -> task<void>
    {
        ctx.not_found();
        co_return;
    }

    auto unmatched_route_handler(const router& routes, std::string_view path)
        -> handler_fn
    {
        auto methods = routes.allowed_methods(path);
        auto custom = routes.unmatched_handler();
        if (methods.empty())
        {
            if (!custom)
                return not_found_handler;
            return [custom = std::move(custom)](
                       request_context& context) -> task<void>
            {
                co_await custom(context, unmatched_request{.status = status::not_found});
            };
        }

        std::string allow;
        for (const auto method : methods)
        {
            if (!allow.empty())
                allow += ", ";
            allow += method_to_string(method);
        }
        return [allow = std::move(allow), methods = std::move(methods),
                   custom = std::move(custom)](
                   request_context& context) -> task<void>
        {
            context.resp().set_header("Allow", allow);
            if (custom)
            {
                co_await custom(context, unmatched_request{.status = status::method_not_allowed, .allowed = methods});
                co_return;
            }
            context.text(status::method_not_allowed,
                "405 Method Not Allowed");
            co_return;
        };
    }

    void fill_h2_response(response& output, v2::server_response& result,
        bool borrow_body = false)
    {
        result.status = static_cast<std::uint32_t>(output.status_code());
        result.body_lease = output.take_borrowed_lease();
        result.shared_body = output.take_shared_body();
        result.body_source = output.take_body_source();
        if (result.body_lease || result.shared_body || result.body_source)
            result.has_extended_state = true;
        if (output.omit_h2_content_length())
            result.automatic_content_length = false;
        if (output.direct_body_writer() != nullptr)
        {
            result.direct_body_writer = output.direct_body_writer();
            result.direct_body_max_bytes = output.direct_body_max_bytes();
            result.direct_body_ctx = output.direct_body_ctx();
            result.automatic_content_length = false;
        }
        else if (result.body_lease)
        {
            result.borrowed_body_text = output.borrowed_body();
        }
        else if (!result.shared_body && !result.body_source)
        {
            if (borrow_body)
                result.borrowed_body_text = output.body();
            else
            {
                result.body_text = output.take_body();
                result.has_extended_state = true;
            }
        }
        result.borrowed_preencoded_headers =
            output.take_borrowed_preencoded_h2_headers();
        result.preencoded_headers = output.take_preencoded_h2_headers();
        if (result.borrowed_preencoded_headers || result.preencoded_headers)
        {
            result.has_extended_state = true;
            // The cached block already carries the fixed status and fields.
            // Consume the builder's values without materializing strings.
            output.take_headers([](std::string, std::string) {});
            (void)output.take_trailers();
            return;
        }
        if (borrow_body)
        {
            if (const auto ct = output.simple_content_type_only(); !ct.empty())
            {
                result.borrowed_content_type = ct;
                return;
            }
        }
        result.has_extended_state = true;
        const auto count = output.header_count();
        if (count > result.inline_headers.size())
            result.headers.reserve(count - result.inline_headers.size());
        output.take_headers(
            [&result](std::string name, std::string value)
            {
                for (auto& character : name)
                    if (character >= 'A' && character <= 'Z')
                        character = static_cast<char>(
                            character + ('a' - 'A'));
                if (result.inline_header_count < result.inline_headers.size())
                    result.inline_headers[result.inline_header_count++] =
                        {std::move(name), std::move(value)};
                else
                    result.headers.push_back(
                        {std::move(name), std::move(value)});
            });
        auto trailers = output.take_trailers();
        result.trailers.reserve(trailers.size());
        for (auto& [name, value] : trailers)
        {
            for (auto& character : name)
                if (character >= 'A' && character <= 'Z')
                    character = static_cast<char>(character + ('a' - 'A'));
            result.trailers.push_back(
                {std::move(name), std::move(value)});
        }
    }

    auto take_h2_response(response& output, bool borrow_body = false)
        -> v2::server_response
    {
        v2::server_response result;
        fill_h2_response(output, result, borrow_body);
        return result;
    }

} // namespace detail

auto save_upload(upload_options opts) -> handler_fn
{
    auto opts_ptr = std::make_shared<upload_options>(std::move(opts));
    return [opts_ptr](request_context& ctx) -> task<void>
    {
        return detail::save_upload_body(*opts_ptr, ctx);
    };
}

auto take_h2_response(response& output) -> v2::server_response
{
    return detail::take_h2_response(output);
}

// =============================================================================
// Date Cache Implementation
// =============================================================================

auto date_cache::get() -> std::array<char, 29U>
{
    const auto now = std::time(nullptr);
    if (now != cached_time_.load(std::memory_order_acquire) &&
        !refreshing_.test_and_set(std::memory_order_acquire))
    {
        std::tm gmt{};
#ifdef CNETMOD_PLATFORM_WINDOWS
        gmtime_s(&gmt, &now);
#else
        gmtime_r(&now, &gmt);
#endif
        char buf[30];
        std::strftime(buf, sizeof(buf), "%a, %d %b %Y %H:%M:%S GMT", &gmt);

        // Odd means that a refresh owns the words.  The words themselves are
        // atomic so this is a standard C++ data-race-free seqlock, rather
        // than relying on an unsafe concurrent memcpy of ordinary chars.
        sequence_.fetch_add(1U, std::memory_order_acq_rel);
        std::array<std::uint64_t, word_count> snapshot{};
        std::memcpy(snapshot.data(), buf, date_size);
        for (std::size_t index{}; index < word_count; ++index)
            words_[index].store(snapshot[index], std::memory_order_relaxed);
        cached_time_.store(now, std::memory_order_release);
        sequence_.fetch_add(1U, std::memory_order_release);
        sequence_.notify_all();
        refreshing_.clear(std::memory_order_release);
    }

    for (;;)
    {
        const auto before = sequence_.load(std::memory_order_acquire);
        if ((before & 1U) != 0U)
        {
            sequence_.wait(before, std::memory_order_relaxed);
            continue;
        }

        std::array<std::uint64_t, word_count> snapshot{};
        for (std::size_t index{}; index < word_count; ++index)
            snapshot[index] = words_[index].load(std::memory_order_relaxed);

        if (sequence_.load(std::memory_order_acquire) == before)
        {
            std::array<char, date_size> result{};
            std::memcpy(result.data(), snapshot.data(), result.size());
            return result;
        }
    }
}

// =============================================================================
// Server Implementation
// =============================================================================

struct server::conn_count_guard
{
    std::atomic<std::size_t>* counter;

    conn_count_guard(std::atomic<std::size_t>& c) noexcept
        : counter(&c)
    {
        counter->fetch_add(1, std::memory_order_relaxed);
    }

    conn_count_guard(std::atomic<std::size_t>& c, std::adopt_lock_t) noexcept
        : counter(&c) {}

    [[nodiscard]] static auto try_acquire(
        std::atomic<std::size_t>& counter, std::size_t limit) noexcept
        -> std::optional<conn_count_guard>
    {
        if (limit == 0)
            return conn_count_guard{counter};
        auto current = counter.load(std::memory_order_relaxed);
        while (current < limit)
        {
            if (counter.compare_exchange_weak(current, current + 1,
                    std::memory_order_acquire, std::memory_order_relaxed))
                return conn_count_guard{counter, std::adopt_lock};
        }
        return std::nullopt;
    }

    ~conn_count_guard()
    {
        if (counter)
            counter->fetch_sub(1, std::memory_order_release);
    }

    conn_count_guard(conn_count_guard&& other) noexcept
        : counter(std::exchange(other.counter, nullptr)) {}

    void release() noexcept { counter = nullptr; }

    conn_count_guard(const conn_count_guard&) = delete;
    auto operator=(const conn_count_guard&) -> conn_count_guard& = delete;
};

auto server::current_connection_shard_index() noexcept -> std::uint8_t
{
    static std::atomic<std::uint32_t> next_worker{0U};
    thread_local const std::uint8_t idx = static_cast<std::uint8_t>(
        next_worker.fetch_add(1U, std::memory_order_relaxed) &
        (server::connection_shard_count - 1U));
    return idx;
}

/**
 * @brief Tracks a socket only while its owning coroutine can use it.
 *
 * Intrusive registration does not allocate. Removal precedes destruction of
 * the socket parameter, preventing shutdown from accessing a retired socket.
 */
struct server::connection_registration
{
    server& owner;
    socket& client;
    cancel_token cancellation;
    cancel_token write_cancellation;
    connection_registration* previous{};
    connection_registration* next{};
    std::uint8_t shard_index{};

    connection_registration(server& server, socket& connection) noexcept
        : owner(server), client(connection),
          shard_index(server::current_connection_shard_index())
    {
        auto& shard = owner.connection_shards_[shard_index];
        concurrent_containers::exclusive_latch_guard lock{shard.latch};
        next = shard.head;
        if (next)
            next->previous = this;
        shard.head = this;
        if (shard.aborted)
        {
            cancellation.cancel();
            write_cancellation.cancel();
            client.shutdown_both();
        }
    }

    ~connection_registration()
    {
        auto& shard = owner.connection_shards_[shard_index];
        concurrent_containers::exclusive_latch_guard lock{shard.latch};
        if (previous)
            previous->next = next;
        else
            shard.head = next;
        if (next)
            next->previous = previous;
    }

    connection_registration(const connection_registration&) = delete;
    auto operator=(const connection_registration&) -> connection_registration& = delete;
};

struct server::recv_service_state
{
#if defined(CNETMOD_HAS_IO_URING) &&             \
    defined(CNETMOD_HAS_IO_URING_BUFFER_RING) && \
    defined(IORING_RECV_MULTISHOT) &&            \
    defined(IORING_CQE_F_BUFFER) && defined(IORING_CQE_F_MORE)
    struct alignas(64) worker_load
    {
        std::atomic<std::uint64_t> window_id{0};
        std::atomic<std::uint32_t> window_reqs{0};
        std::atomic<std::uint32_t> prev_window_reqs{0};
        // Packed (window_id_lo32 << 32) | incoming_count so remote workers
        // never overwrite the target's window_id or window_reqs.
        std::atomic<std::uint64_t> incoming_packed{0};
    };

    struct shard
    {
        io_context* owner{};
        std::weak_ptr<io_uring_recv_service> service;
        std::unique_ptr<worker_load> load;
    };

    void add(io_context& owner)
    {
        if (dynamic_cast<io_uring_context*>(&owner))
            shards.push_back({&owner, {}, std::make_unique<worker_load>()});
    }

    [[nodiscard]] auto find_index(const io_context& owner) const noexcept
        -> std::size_t
    {
        for (std::size_t i = 0; i < shards.size(); ++i)
            if (shards[i].owner == &owner)
                return i;
        return shards.size();
    }

    /// Record completed requests for `my_idx` (amortized every 64 requests,
    /// accelerating to every 16 while actively draining skew) and return the
    /// least-loaded sibling worker when load skew is detected.
    [[nodiscard]] auto maybe_pick_migration_target(
        std::size_t my_idx, std::uint32_t& local_tick,
        std::size_t& probe_cursor) noexcept -> std::pair<io_context*, std::size_t>
    {
        const auto count = shards.size();
        if (count <= 1U || my_idx >= count || (++local_tick & 63U) != 0U)
            return {nullptr, my_idx};

        const auto now_win = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count()) >> 4U;
        const auto win32 = static_cast<std::uint32_t>(now_win);

        auto& me = *shards[my_idx].load;
        std::uint32_t my_reqs{};
        const auto prev_win = me.window_id.load(std::memory_order_relaxed);
        if (prev_win != now_win)
        {
            const auto completed_prev = (prev_win + 1U == now_win)
                ? me.window_reqs.load(std::memory_order_relaxed)
                : 0U;
            me.prev_window_reqs.store(completed_prev, std::memory_order_relaxed);
            me.window_id.store(now_win, std::memory_order_relaxed);
            me.window_reqs.store(64U, std::memory_order_relaxed);
            my_reqs = 64U;
        }
        else
        {
            my_reqs = me.window_reqs.fetch_add(64U, std::memory_order_relaxed) + 64U;
        }

        if (my_reqs < 256U)
            return {nullptr, my_idx};

        // Power-of-K Choices: probe up to 8 siblings and pick the least-loaded
        // candidate. Taking max(current, previous) window avoids false-positive
        // migrations right after a sibling rolls over a 16ms window boundary.
        const auto probes = std::min<std::size_t>(count - 1U, 8U);
        std::size_t best_idx = count;
        std::uint32_t best_eff = std::numeric_limits<std::uint32_t>::max();
        for (std::size_t p = 0; p < probes; ++p)
        {
            probe_cursor = (probe_cursor + 1U) % count;
            if (probe_cursor == my_idx)
                probe_cursor = (probe_cursor + 1U) % count;
            const auto& sib = *shards[probe_cursor].load;
            const auto sib_win = sib.window_id.load(std::memory_order_relaxed);
            std::uint32_t sib_reqs = 0U;
            if (sib_win == now_win)
            {
                sib_reqs = std::max(
                    sib.window_reqs.load(std::memory_order_relaxed),
                    sib.prev_window_reqs.load(std::memory_order_relaxed));
            }
            else if (sib_win + 1U == now_win)
            {
                sib_reqs = sib.window_reqs.load(std::memory_order_relaxed);
            }
            const auto packed = sib.incoming_packed.load(std::memory_order_relaxed);
            const auto sib_in = (static_cast<std::uint32_t>(packed >> 32U) == win32)
                ? static_cast<std::uint32_t>(packed)
                : 0U;
            const auto sib_eff = sib_reqs + sib_in * 64U;
            if (sib_eff < best_eff)
            {
                best_eff = sib_eff;
                best_idx = probe_cursor;
            }
        }

        if (best_idx < count && best_eff * 3U < my_reqs)
        {
            auto& sib = *shards[best_idx].load;
            auto expected = sib.incoming_packed.load(std::memory_order_relaxed);
            for (int tries = 0; tries < 4; ++tries)
            {
                const auto cur_in =
                    (static_cast<std::uint32_t>(expected >> 32U) == win32)
                    ? static_cast<std::uint32_t>(expected)
                    : 0U;
                const auto desired =
                    (static_cast<std::uint64_t>(win32) << 32U) |
                    static_cast<std::uint64_t>(cur_in + 1U);
                if (sib.incoming_packed.compare_exchange_weak(
                        expected, desired, std::memory_order_relaxed))
                    break;
            }
            return {shards[best_idx].owner, best_idx};
        }
        return {nullptr, my_idx};
    }

    [[nodiscard]] auto find(io_context& owner) noexcept
        -> io_uring_recv_service*
    {
        for (auto& shard : shards)
            if (shard.owner == &owner)
            {
                if (auto existing = shard.service.lock())
                    return existing.get();
                if (!owner.running_in_this_thread())
                    return nullptr;
                try
                {
                    auto created = shared_io_uring_recv_service(
                        static_cast<io_uring_context&>(owner));
                    shard.service = created;
                    return created.get();
                }
                catch (const std::exception& error)
                {
                    logger::warn("HTTP multishot recv disabled for event loop: {}",
                        error.what());
                    return nullptr;
                }
            }
        return nullptr;
    }

    std::vector<shard> shards;
#else
    void add(io_context&) noexcept {}
#endif
};

server::server(io_context& ctx)
    : ctx_(ctx), recv_services_(std::make_unique<recv_service_state>())
{
    recv_services_->add(ctx_);
}

server::server(server_context& sctx)
    : ctx_(sctx.accept_io()), sctx_(&sctx), recv_services_(std::make_unique<recv_service_state>())
{
    for (auto* worker : sctx.worker_ios())
        recv_services_->add(*worker);
}

server::~server() = default;

#ifdef CNETMOD_HAS_SSL
void server::set_ssl_context(ssl_context& ssl_ctx)
{
    ssl_ctx_ = &ssl_ctx;
}
#endif

auto server::listen(std::string_view host, std::uint16_t port,
    socket_options opts, int backlog)
    -> std::expected<void, std::error_code>
{
    auto addr_r = ip_address::from_string(host);
    if (!addr_r)
        return std::unexpected(addr_r.error());

    auto ep = cnetmod::endpoint{*addr_r, port};
    opts.reuse_address = true;

#ifdef CNETMOD_PLATFORM_LINUX
    if (sctx_ && sctx_->worker_count() > 1)
    {
        // Shared-nothing admission: the kernel hashes each flow directly to a
        // listener owned by its final event loop. No accepted socket or
        // connection coroutine crosses threads.
        opts.reuse_port = true;
        auto workers = sctx_->worker_ios();
        worker_acceptors_.reserve(workers.size());
        worker_accept_cancellations_.reserve(workers.size());
        auto selected_endpoint = ep;
        for (std::size_t index{}; index < workers.size(); ++index)
        {
            auto listener = std::make_unique<tcp::acceptor>(*workers[index]);
            auto opened = listener->open(selected_endpoint, opts, backlog);
            if (!opened)
            {
                worker_acceptors_.clear();
                worker_accept_cancellations_.clear();
                return std::unexpected(opened.error());
            }
            if (index == 0 && port == 0)
            {
                auto local = listener->native_socket().local_endpoint();
                if (!local)
                    return std::unexpected(local.error());
                selected_endpoint = *local;
            }
            worker_acceptors_.push_back(std::move(listener));
            worker_accept_cancellations_.push_back(
                std::make_unique<cancel_token>());
        }
        host_ = std::string(host);
        port_ = selected_endpoint.port();
        return {};
    }
#endif

    acc_ = std::make_unique<tcp::acceptor>(ctx_);
    auto r = acc_->open(ep, opts, backlog);
    if (!r)
        return std::unexpected(r.error());

    host_ = std::string(host);
    port_ = port;
    return {};
}

auto server::local_endpoint()
    -> std::expected<cnetmod::endpoint, std::error_code>
{
    if (!worker_acceptors_.empty())
        return worker_acceptors_.front()->native_socket().local_endpoint();
    if (!acc_)
        return std::unexpected(make_error_code(errc::bad_descriptor));
    return acc_->native_socket().local_endpoint();
}

void server::set_router(router r)
{
    router_ = std::move(r);
}

void server::set_h2_sync_adapter(v2::sync_server_handler handler,
    v2::buffered_request_filter filter)
{
    if (static_cast<bool>(handler) != static_cast<bool>(filter))
        throw std::invalid_argument("HTTP/2 synchronous adapters require a matching request filter");
    h2_sync_adapter_ = std::move(handler);
    h2_sync_filter_ = std::move(filter);
}

void server::use(middleware_fn mw)
{
    if (mw)
        middlewares_.push_back(std::move(mw));
}

void server::set_max_connections(std::size_t n)
{
    max_connections_ = n;
}

void server::set_response_header_options(
    response_header_options options) noexcept
{
    response_headers_ = options;
}

auto server::active_connections() const noexcept -> std::size_t
{
    return active_connections_.load(std::memory_order_acquire);
}

void server::stop()
{
    running_ = false;
    accept_cancellation_.cancel();
    for (auto& cancellation : worker_accept_cancellations_)
        cancellation->cancel();
    if (acc_ && !accept_cancellation_.pending_.load(std::memory_order_acquire))
        acc_->close();
}

void server::abort_connections() noexcept
{
    for (std::size_t i = 0; i < connection_shards_.size(); ++i)
    {
        auto& shard = connection_shards_[i];
        concurrent_containers::exclusive_latch_guard lock{shard.latch};
        shard.aborted = true;
        for (auto* connection = shard.head; connection; connection = connection->next)
        {
            // Cancellation adapters marshal kernel cancellation to the operation's
            // owning io_context. shutdown() is deliberately issued as well: a
            // persistent multishot receive is not the token's currently registered
            // one-shot operation, so token cancellation alone cannot wake it. The
            // descriptor remains owned by the connection coroutine and is closed
            // there after the terminal receive completion; this avoids destroying a
            // worker-loop registration from the control loop.
            connection->cancellation.cancel();
            connection->write_cancellation.cancel();
            connection->client.shutdown_both();
        }
        abort_fast_h1_shard(i);
    }
}

// =============================================================================
// Server Run Method
// =============================================================================

namespace {

    /**
     * @brief Reports an isolated connection failure without exposing exception text.
     *
     * Called while the guarded dispatch still owns the connection coroutine.
     * Diagnostic failures are contained by spawn_guarded.
     */
    void report_connection_failure(std::exception_ptr failure)
    {
        std::error_code code = std::make_error_code(std::errc::io_error);
        try
        {
            if (failure)
                std::rethrow_exception(failure);
        }
        catch (const std::system_error& error)
        {
            code = error.code();
        }
        catch (const std::bad_alloc&)
        {
            code = std::make_error_code(std::errc::not_enough_memory);
        }
        catch (...)
        {
        }
        logger::error("HTTP connection task failed: category={}, code={}", code.category().name(), code.value());
    }

    /**
     * @brief Delivers an admission response before draining the rejected peer.
     *
     * The caller bounds both writing and draining with one cancellation deadline.
     * Half-closing avoids discarding the response when unread request bytes remain.
     */
    auto reject_connection(io_context& io, socket& client, cancel_token& token)
        -> task<std::expected<void, std::error_code>>
    {
        response resp(status::too_many_requests);
        resp.set_header("Connection", "close");
        resp.set_header("Retry-After", "1");
        resp.set_body(std::string_view{"429 Too Many Requests: too many connections"});
        const auto data = resp.serialize();
        const auto written = co_await async_write_all(io, client,
            const_buffer{data.data(), data.size()}, token);
        if (!written)
            co_return std::unexpected(written.error());
        client.shutdown_send();
        std::array<std::byte, 4096> discarded;
        while (!token.is_cancelled())
        {
            const auto received = co_await async_read(io, client,
                mutable_buffer{discarded.data(), discarded.size()}, token);
            if (!received || *received == 0)
                break;
        }
        co_return {};
    }

} // namespace

auto server::run() -> task<void>
{
    constexpr std::size_t accept_batch_limit = 64;

    if (!worker_acceptors_.empty())
    {
        async_wait_group completed;
        completed.add(static_cast<int>(worker_acceptors_.size()));
        running_ = true;
        for (std::size_t index{}; index < worker_acceptors_.size(); ++index)
        {
            auto* listener = worker_acceptors_[index].get();
            auto* cancellation = worker_accept_cancellations_[index].get();
            auto* owner = &listener->context();
            spawn_guarded<report_connection_failure>(*owner,
                run_accept_shard(
                    *listener, *owner, *cancellation, completed));
        }
        co_await completed.wait();
        co_return;
    }

    accept_cancellation_.reset();
    running_ = true;
    while (running_)
    {
        auto r = co_await async_accept(ctx_, acc_->native_socket(), accept_cancellation_);
        if (!r)
        {
            if (!running_)
                break;
            continue;
        }

        if (!running_)
            break;

        // Connection limit check
        if (max_connections_ > 0 &&
            active_connections_.load(std::memory_order_relaxed) >=
                max_connections_)
        {
            // A rejected peer cannot hold the listener indefinitely. The
            // deadline wrapper joins its timer and I/O before token reuse.
            (void)co_await with_timeout(ctx_, std::chrono::seconds{1},
                reject_connection(ctx_, *r, accept_cancellation_), accept_cancellation_);
            r->close();
            if (running_)
                accept_cancellation_.reset();
            continue;
        }

        dispatch_connection(std::move(*r));

        // One readiness/completion notification can represent many queued
        // connections. Drain a bounded batch before submitting the next
        // asynchronous accept, while retaining a fairness point for timers and
        // shutdown work after at most accept_batch_limit admissions.
        for (std::size_t accepted = 1;
            running_ && accepted < accept_batch_limit; ++accepted)
        {
            if (max_connections_ > 0 &&
                active_connections_.load(std::memory_order_relaxed) >=
                    max_connections_)
                break;
            auto next = acc_->try_accept();
            if (!next || !*next)
                break;
            dispatch_connection(std::move(**next));
        }
    }
    if (acc_)
        acc_->close();
}

auto server::run_accept_shard(tcp::acceptor& listener, io_context& owner,
    cancel_token& cancellation, async_wait_group& completed) -> task<void>
{
    struct completion_guard
    {
        async_wait_group& group;

        ~completion_guard()
        {
            group.done();
        }
    } completion{completed};

    constexpr std::size_t accept_batch_limit = 64;
    cancellation.reset();
    while (running_)
    {
        auto accepted = co_await async_accept(
            owner, listener.native_socket(), cancellation);
        if (!accepted)
        {
            if (!running_)
                break;
            continue;
        }
        if (!running_)
            break;

        auto admit = [&](socket client, conn_count_guard slot)
        {
#if defined(CNETMOD_HAS_IO_URING) &&             \
    defined(CNETMOD_HAS_IO_URING_BUFFER_RING) && \
    defined(IORING_RECV_MULTISHOT) &&            \
    defined(IORING_CQE_F_BUFFER) && defined(IORING_CQE_F_MORE)
            if (auto* service = recv_services_->find(owner);
                service && try_admit_fast_h1(owner, client, &service->buffers()))
            {
                slot.release();
                return;
            }
#endif
            spawn_guarded<report_connection_failure>(owner,
                handle_connection(
                    std::move(client), owner, std::move(slot)));
        };

        auto slot = conn_count_guard::try_acquire(
            active_connections_, max_connections_);
        if (slot)
            admit(std::move(*accepted), std::move(*slot));
        else
        {
            (void)co_await with_timeout(owner, std::chrono::seconds{1},
                reject_connection(owner, *accepted, cancellation),
                cancellation);
            accepted->close();
            if (running_)
                cancellation.reset();
        }

        for (std::size_t count = 1;
            running_ && count < accept_batch_limit; ++count)
        {
            auto next = listener.try_accept();
            if (!next || !*next)
                break;
            auto next_slot = conn_count_guard::try_acquire(
                active_connections_, max_connections_);
            if (!next_slot)
            {
                (**next).close();
                break;
            }
            admit(std::move(**next), std::move(*next_slot));
        }
    }
    listener.close();
}

void server::dispatch_connection(socket client)
{
    if (sctx_)
    {
        // Multi-core mode: round-robin dispatch to worker io_context.
        auto& worker = sctx_->next_worker_io();
        spawn_guarded<report_connection_failure>(worker,
            handle_connection(std::move(client), worker,
                conn_count_guard{active_connections_}));
        return;
    }

    // Single-threaded mode: handle on the listener io_context.
    spawn_guarded<report_connection_failure>(ctx_,
        handle_connection(std::move(client), ctx_,
            conn_count_guard{active_connections_}));
}

// =============================================================================
// Connection Handling
// =============================================================================

#ifdef CNETMOD_HAS_SSL
auto server::handle_tls_connection(socket& client, io_context& io,
    cancel_token& cancellation, cancel_token& write_cancellation) -> task<void>
{
    ssl_stream ssl(*ssl_ctx_, io, client);
    ssl.set_accept_state();
    auto hr = co_await ssl.async_handshake(cancellation);
    if (!hr)
        co_return;

    if (ssl.get_alpn_selected() == "h2")
    {
        (void)client.apply_options({.non_blocking = false, .no_delay = true});
        co_await handle_h2_tls(client, io, ssl, cancellation,
            write_cancellation);
    }
    else
    {
        co_await handle_h1_tls(client, io, ssl, cancellation);
    }
}
#endif

auto server::handle_connection(socket client, io_context& io,
    conn_count_guard /* ownership */) -> task<void>
{
    connection_registration registration{*this, client};

#ifdef CNETMOD_PLATFORM_WINDOWS
    // A local, small HTTP response commonly completes WSASend inline.  The
    // IOCP awaiters already handle that path without suspension, but Windows
    // only suppresses the otherwise redundant completion-port notification
    // when this mode is enabled on the connected socket.  This is a best
    // effort capability: an unusual Winsock provider may decline it without
    // changing HTTP semantics.
    (void)client.apply_options(
        {.non_blocking = false, .skip_completion_on_success = true});
#endif

#ifdef CNETMOD_HAS_SSL
    // --- TLS path ---
    // Kept in a separate coroutine so cleartext HTTP/1.1 connection frames do
    // not reserve sizeof(ssl_stream) across 1M+ held connections.
    if (ssl_ctx_)
    {
        co_await handle_tls_connection(client, io, registration.cancellation,
            registration.write_cancellation);
        co_return;
    }
#endif

    // --- Cleartext path ---
    // Read initial data and check for HTTP/2 client connection preface
    constexpr std::string_view h2_client_magic =
        "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    auto peek_buf = std::make_unique<std::array<std::byte, 2048>>();
    auto peek_rd = co_await async_read(
        io, client, mutable_buffer{peek_buf->data(), peek_buf->size()},
        registration.cancellation);
    if (!peek_rd || *peek_rd == 0)
    {
        co_return;
    }
    auto peek_len = *peek_rd;

    auto matches_h2_preface_prefix = [&]() -> bool
    {
        if (peek_len > h2_client_magic.size())
            return false;
        auto view = std::string_view{
            reinterpret_cast<const char*>(peek_buf->data()),
            peek_len,
        };
        return h2_client_magic.starts_with(view);
    };

    while (peek_len < h2_client_magic.size() && matches_h2_preface_prefix())
    {
        auto rd = co_await async_read(
            io, client,
            mutable_buffer{peek_buf->data() + peek_len,
                peek_buf->size() - peek_len},
            registration.cancellation);
        if (!rd || *rd == 0)
        {
            co_return;
        }
        peek_len += *rd;
    }

    if (peek_len >= h2_client_magic.size() &&
        std::string_view{reinterpret_cast<const char*>(peek_buf->data()),
            h2_client_magic.size()} == h2_client_magic)
    {
        // TCP_NODELAY reduces latency for HTTP/2 multiplexed frames
        (void)client.apply_options({.non_blocking = false, .no_delay = true});

        co_await handle_h2(client, io, {peek_buf->data(), peek_len},
            registration.cancellation, registration.write_cancellation);
        co_return;
    }

    // HTTP/1.1 cleartext — feed already-read bytes to parser
    co_await handle_h1_clear(
        client, io, std::move(peek_buf), peek_len,
        registration.cancellation);
}

void server::spawn_handoff_from_fast(
    socket client, io_context& io,
    std::string initial_bytes,
    std::string pending_send,
    std::optional<request_context::connection_upgrade_state> upgrade)
{
    spawn_guarded<report_connection_failure>(io,
        handle_connection_from_fast(
            std::move(client), io,
            conn_count_guard{active_connections_, std::adopt_lock},
            std::move(initial_bytes), std::move(pending_send),
            std::move(upgrade)));
}

auto server::handle_connection_from_fast(
    socket client, io_context& io, conn_count_guard /* ownership */,
    std::string initial_bytes,
    std::string pending_send,
    std::optional<request_context::connection_upgrade_state> upgrade)
    -> task<void>
{
    connection_registration registration{*this, client};

    if (!pending_send.empty())
    {
        auto written = co_await async_write_all(io, client,
            const_buffer{pending_send.data(), pending_send.size()},
            registration.cancellation);
        if (!written)
            co_return;
        pending_send.clear();
    }

    if (upgrade)
    {
        co_await upgrade->handler(io, std::move(client),
            std::move(initial_bytes), std::move(upgrade->headers));
        co_return;
    }

    constexpr std::string_view h2_client_magic =
        "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    if (!initial_bytes.empty() && initial_bytes[0] == 'P')
    {
        while (initial_bytes.size() < h2_client_magic.size() &&
            h2_client_magic.starts_with(initial_bytes))
        {
            std::array<std::byte, 64> tmp;
            auto rd = co_await async_read(io, client,
                mutable_buffer{tmp.data(), tmp.size()},
                registration.cancellation);
            if (!rd || *rd == 0)
                co_return;
            initial_bytes.append(reinterpret_cast<const char*>(tmp.data()), *rd);
        }
        if (initial_bytes.size() >= h2_client_magic.size() &&
            std::string_view{initial_bytes}.starts_with(h2_client_magic))
        {
            (void)client.apply_options({.non_blocking = false, .no_delay = true});
            co_await handle_h2(client, io,
                std::as_bytes(std::span{initial_bytes}),
                registration.cancellation, registration.write_cancellation);
            co_return;
        }
    }

    co_await handle_h1_clear_slow(client, io, nullptr, 0U, nullptr,
        std::move(initial_bytes), false, registration.cancellation);
}

auto server::make_h2_streaming_handler(io_context& io, socket& client)
    -> v2::borrowed_streaming_server_handler
{
    return [this, &io, &client](v2::server_request& request,
               cancel_token& cancellation) -> task<v2::server_response>
    {
        std::string_view method = "GET";
        std::string_view uri = "/";
        std::array<request_header_view, 32> inline_headers{};
        std::vector<request_header_view> overflow_headers;
        std::size_t header_count{};
        auto add_header = [&](const v2::header_field& field)
        {
            const request_header_view view{field.name, field.value};
            if (overflow_headers.empty() &&
                header_count < inline_headers.size())
            {
                inline_headers[header_count++] = view;
                return;
            }
            if (overflow_headers.empty())
            {
                overflow_headers.reserve(request.headers.size());
                overflow_headers.insert(overflow_headers.end(),
                    inline_headers.begin(),
                    inline_headers.begin() +
                        static_cast<std::ptrdiff_t>(header_count));
            }
            overflow_headers.push_back(view);
        };
        for (const auto& field : request.headers)
        {
            if (field.name == ":method")
                method = field.value;
            else if (field.name == ":path")
                uri = field.value;
            else if (!field.name.starts_with(':'))
                add_header(field);
        }
        const auto headers = overflow_headers.empty()
            ? std::span<const request_header_view>{
                  inline_headers.data(), header_count}
            : std::span<const request_header_view>{overflow_headers};
        const auto query = uri.find('?');
        const auto path = query == std::string::npos
            ? std::string_view(uri)
            : std::string_view(uri).substr(0, query);
        auto match = router_.match(method, path);
        response output(status::ok, http_version::http_2);
        if (response_headers_.emit_server)
            output.set_header("Server", "cnetmod");
        if (response_headers_.emit_date)
            output.set_cached_date_header(date_cache_.get());
        route_params params;
        handler_fn route;
        sync_handler_fn sync_route;
        if (match)
        {
            route = std::move(match->handler);
            sync_route = std::move(match->sync_handler);
            params = std::move(match->params);
        }
        else
        {
            route = detail::unmatched_route_handler(router_, path);
        }
        if (!request.body_stream && match && match->request_stream)
        {
            request.body_stream = std::make_shared<request_body_stream>(
                match->request_stream->chunk_capacity,
                match->request_stream->max_bytes);
            request.body_stream->close();
        }
        std::string buffered_body;
        if (request.body_stream && (!match || !match->request_stream))
        {
            while (auto chunk = co_await request.body_stream->receive())
                buffered_body.append(
                    reinterpret_cast<const char*>(chunk->data()), chunk->size());
        }
        if (request.body_stream && match && match->request_stream)
            request.body_stream->constrain_limit(match->request_stream->max_bytes);
        const auto body = request.body.empty()
            ? std::string_view{buffered_body}
            : std::string_view{reinterpret_cast<const char*>(request.body.data()),
                  request.body.size()};
        request_context context(io, client, method, uri, headers, body, output,
            std::move(params), match && match->request_stream ? request.body_stream : std::shared_ptr<request_body_stream>{});
        // Only an explicitly configured stream can dispatch a message. Own
        // the headers, since response production outlives this context.
        if (match && match->request_stream && context.endpoint())
        {
            if (auto* target = context.endpoint()->metadata.find<stream_post_target>())
            {
                auto fields = context.headers();
                fields.erase("content-length");
                fields.erase("grpc-encoding");
                fields.erase("grpc-accept-encoding");
                auto invoke = [this, &io, &client, path = target->path, fields = std::move(fields)]
                    (std::string message) -> task<response> {
                    response out(status::ok, http_version::http_2);
                    auto dest = router_.match("POST", path);
                    if (!dest || dest->request_stream || !dest->handler)
                    {
                        out.set_status(status::not_found);
                        co_return std::move(out);
                    }
                    request_context item(io, client, "POST", path, fields, message, out, std::move(dest->params));
                    co_await execute_chain(item, dest->handler);
                    co_return std::move(out);
                };
                context.scope().bind(std::make_shared<stream_post_dispatch>(stream_post_dispatch{std::move(invoke)}));
            }
        }
        if (cancellation.is_cancelled())
            context.cancel_pending_operations();
        if (middlewares_.empty() && sync_route)
            sync_route(context);
        else if (middlewares_.empty())
            co_await route(context);
        else if (sync_route)
        {
            handler_fn adapted = [&sync_route](request_context& request_context)
                -> task<void>
            {
                sync_route(request_context);
                co_return;
            };
            co_await execute_chain(context, adapted);
        }
        else
            co_await execute_chain(context, route);
        if (request.body_stream && request.body_stream->error() == std::make_error_code(std::errc::message_size))
            output.set_status(status::payload_too_large);
        co_return detail::take_h2_response(output);
    };
}

auto server::make_h2_sync_handler(io_context& io, socket& client)
    -> v2::sync_server_handler
{
    auto output = std::make_shared<response>(status::ok,
        http_version::http_2);
    return [this, &io, &client, output = std::move(output)](
               v2::server_request& request,
               cancel_token& cancellation)
               -> std::optional<v2::server_response>
    {
        if (!middlewares_.empty() || request.body_stream)
            return std::nullopt;

        if (h2_sync_adapter_ && h2_sync_filter_ &&
            h2_sync_filter_(request.headers))
            if (auto response = h2_sync_adapter_(request, cancellation))
                return response;

        std::string_view method = "GET";
        std::string_view uri = "/";
        std::array<request_header_view, 32> headers;
        std::size_t header_count{};
        for (const auto& field : request.headers)
        {
            if (field.name == ":method")
                method = field.value;
            else if (field.name == ":path")
                uri = field.value;
            else if (!field.name.starts_with(':'))
            {
                if (header_count == headers.size())
                    return std::nullopt;
                headers[header_count++] = {field.name, field.value};
            }
        }
        const auto query = uri.find('?');
        const auto path = query == std::string_view::npos
            ? uri
            : uri.substr(0, query);
        auto match = router_.match_borrowed(method, path);
        if (!match || !match->route->sync_handler ||
            match->route->request_stream)
            return std::nullopt;

        output->reset(status::ok, http_version::http_2);
        if (response_headers_.emit_server)
            output->set_header("Server", "cnetmod");
        if (response_headers_.emit_date)
            output->set_cached_date_header(date_cache_.get());
        if (match->route->prepared)
        {
            output->set_prepared(*match->route->prepared);
            return detail::take_h2_response(*output, true);
        }
        const auto body = std::string_view{
            reinterpret_cast<const char*>(request.body.data()),
            request.body.size()};
        request_context context(io, client, method, uri,
            std::span<const request_header_view>{headers.data(), header_count},
            body, *output, std::move(match->params), {});
        if (cancellation.is_cancelled())
            context.cancel_pending_operations();
        match->route->sync_handler(context);

        return detail::take_h2_response(*output, true);
    };
}

auto server::make_h2_sync_handler_into(io_context& io, socket& client)
    -> v2::sync_server_handler_into
{
    struct h2_sync_state
    {
        response output{status::ok, http_version::http_2};
        const router::route_entry* cached_route{nullptr};
        const endpoint* cached_matched{nullptr};
        std::string cached_method;
        std::string cached_path;
    };
    auto state = std::make_shared<h2_sync_state>();
    return [this, &io, &client, state = std::move(state)](
               std::span<const v2::header_field> req_headers,
               std::span<const std::byte> req_body,
               cancel_token& cancellation,
               v2::server_response& out_resp) -> bool
    {
        if (!middlewares_.empty())
            return false;

        std::string_view method = "GET";
        std::string_view uri = "/";
        std::array<request_header_view, 32> headers;
        std::size_t header_count{};
        for (const auto& field : req_headers)
        {
            if (field.name == ":method")
                method = field.value;
            else if (field.name == ":path")
                uri = field.value;
            else if (!field.name.starts_with(':'))
            {
                if (header_count == headers.size())
                    return false;
                headers[header_count++] = {field.name, field.value};
            }
        }
        if (h2_sync_adapter_ && h2_sync_filter_ &&
            h2_sync_filter_(req_headers))
            return false;

        const auto query = uri.find('?');
        const auto path = query == std::string_view::npos
            ? uri
            : uri.substr(0, query);

        const router::route_entry* route_ptr = nullptr;
        route_params params{};
        if (state->cached_route != nullptr &&
            method == state->cached_method &&
            path == state->cached_path)
        {
            route_ptr = state->cached_route;
            params.matched = state->cached_matched;
        }
        else
        {
            auto match = router_.match_borrowed(method, path);
            if (!match || !match->route->sync_handler ||
                match->route->request_stream)
                return false;
            route_ptr = match->route;
            params = std::move(match->params);
            if (params.inline_count == 0U && params.named.empty() &&
                params.wildcard.empty())
            {
                state->cached_route = route_ptr;
                state->cached_matched = params.matched;
                state->cached_method.assign(method);
                state->cached_path.assign(path);
            }
        }

        auto& output = state->output;
        output.reset(status::ok, http_version::http_2);
        if (response_headers_.emit_server)
            output.set_header("Server", "cnetmod");
        if (response_headers_.emit_date)
            output.set_cached_date_header(date_cache_.get());
        if (route_ptr->prepared)
        {
            output.set_prepared(*route_ptr->prepared);
            detail::fill_h2_response(output, out_resp, true);
            return true;
        }
        const auto body = std::string_view{
            reinterpret_cast<const char*>(req_body.data()),
            req_body.size()};
        request_context context(io, client, method, uri,
            std::span<const request_header_view>{headers.data(), header_count},
            body, output, std::move(params), {});
        if (cancellation.is_cancelled())
            context.cancel_pending_operations();
        route_ptr->sync_handler(context);

        detail::fill_h2_response(output, out_resp, true);
        return true;
    };
}

auto server::make_h2_buffered_request_filter() -> v2::buffered_request_filter
{
    const bool sync_routes = std::ranges::any_of(router_.entries_,
        [](const auto& route)
        {
            return static_cast<bool>(route.sync_handler);
        });
    if (!middlewares_.empty() || (!sync_routes && !h2_sync_filter_))
        return {};
    return [this, sync_routes](std::span<const v2::header_field> headers)
    {
        if (h2_sync_filter_ && h2_sync_filter_(headers))
            return true;
        if (!sync_routes)
            return false;
        std::string_view method = "GET", uri = "/";
        for (const auto& field : headers)
        {
            if (field.name == ":method")
                method = field.value;
            else if (field.name == ":path")
                uri = field.value;
        }
        const auto path = uri.substr(0, uri.find('?'));
        return router_.is_sync_non_stream(method, path);
    };
}

auto server::handle_h2(socket& client, io_context& io,
    std::span<const std::byte> initial, cancel_token& cancellation,
    cancel_token& write_cancellation) -> task<void>
{
    // Reads and writes overlap on multiplexed connections. A cancel_token
    // owns one pending operation; sharing it loses the reader's completion.
    // abort_connections() cancels both tokens and shuts down the socket.
    auto reader = [&io, &client, &cancellation](mutable_buffer buffer)
        -> task<std::expected<std::size_t, std::error_code>>
    {
        return async_read(io, client, buffer, cancellation);
    };
    auto writer = [&io, &client, &write_cancellation](const_buffer buffer)
        -> task<std::expected<void, std::error_code>>
    {
#if defined(CNETMOD_HAS_IO_URING) && defined(IORING_CQE_F_NOTIF)
        static std::atomic<bool> send_zc_supported{true};
        if (buffer.size >= 32768U &&
            send_zc_supported.load(std::memory_order_relaxed) &&
            io.running_in_this_thread())
        {
            if (auto* uring = dynamic_cast<io_uring_context*>(&io))
            {
                return [](io_uring_context& u, socket& s, const_buffer buf,
                           cancel_token& token)
                    -> task<std::expected<void, std::error_code>>
                {
                    const auto* ptr = static_cast<const char*>(buf.data);
                    std::size_t remaining = buf.size;
                    while (remaining > 0)
                    {
                        if (token.is_cancelled())
                            co_return std::unexpected(
                                std::make_error_code(std::errc::operation_canceled));
                        struct zc_state
                        {
                            uring_overlapped ov{};
                            std::coroutine_handle<> waiter{};
                            std::int32_t send_res{0};
                            bool done{false};
                        };
                        zc_state st{};
                        st.ov.completion_context = &st;
                        st.ov.completion = [](uring_overlapped& ov, std::int32_t res,
                                               std::uint32_t flags) noexcept
                        {
                            auto& self = *static_cast<zc_state*>(ov.completion_context);
                            if ((flags & IORING_CQE_F_NOTIF) != 0U)
                            {
                                self.done = true;
                                if (self.waiter)
                                {
                                    auto h = std::exchange(self.waiter, {});
                                    h.resume();
                                }
                                return;
                            }
                            self.send_res = res;
                            if ((flags & IORING_CQE_F_MORE) != 0U)
                                return;
                            self.done = true;
                            if (self.waiter)
                            {
                                auto h = std::exchange(self.waiter, {});
                                h.resume();
                            }
                        };
                        auto* sqe = u.prepare_sqe();
                        if (!sqe)
                            co_return std::unexpected(
                                std::make_error_code(std::errc::no_buffer_space));
                        ::io_uring_prep_send_zc(sqe, static_cast<int>(s.native_handle()),
                            ptr, remaining, MSG_NOSIGNAL, 0);
                        ::io_uring_sqe_set_data(sqe, &st.ov);
                        if (auto sub = u.flush(); !sub)
                            co_return std::unexpected(sub.error());

                        struct zc_awaiter
                        {
                            zc_state& st;
                            auto await_ready() const noexcept -> bool { return st.done; }
                            void await_suspend(std::coroutine_handle<> h) noexcept { st.waiter = h; }
                            void await_resume() const noexcept {}
                        };
                        co_await zc_awaiter{st};
                        if (st.send_res < 0)
                        {
                            const int err = -st.send_res;
                            if (err == EOPNOTSUPP || err == EINVAL || err == ENOSYS)
                            {
                                send_zc_supported.store(false, std::memory_order_relaxed);
                                co_return co_await async_write_all(
                                    u, s, const_buffer{ptr, remaining}, token);
                            }
                            co_return std::unexpected(
                                std::error_code(err, std::generic_category()));
                        }
                        if (st.send_res == 0)
                            co_return std::unexpected(
                                std::make_error_code(std::errc::broken_pipe));
                        const auto sent = static_cast<std::size_t>(st.send_res);
                        ptr += sent;
                        remaining -= sent;
                    }
                    co_return std::expected<void, std::error_code>{};
                }(*uring, client, buffer, write_cancellation);
            }
        }
#endif
        return async_write_all(io, client, buffer, write_cancellation);
    };
    auto filter = make_h2_buffered_request_filter();
    const bool buffer_complete = static_cast<bool>(filter);
    v2::session session(io, client, make_h2_streaming_handler(io, client), {},
        std::move(reader), std::move(writer),
        make_h2_sync_handler(io, client), buffer_complete, std::move(filter));
    session.set_sync_handler_into(make_h2_sync_handler_into(io, client));
#if defined(CNETMOD_PLATFORM_LINUX) && defined(CNETMOD_HAS_IO_URING) && \
    defined(CNETMOD_HAS_IO_URING_BUFFER_RING)
    session.set_direct_writer(
        [&client, &write_cancellation](const_buffer buffer)
            -> std::expected<std::size_t, std::error_code>
        {
            if (write_cancellation.is_cancelled())
                return std::unexpected(
                    std::make_error_code(std::errc::operation_canceled));
            // Keep large >= 32KB writes on the async SEND_ZC path.
            if (buffer.size >= 32768U)
                return std::size_t{0};
            for (;;)
            {
                const auto rc = ::send(
                    static_cast<int>(client.native_handle()),
                    buffer.data, buffer.size, MSG_DONTWAIT | MSG_NOSIGNAL);
                if (rc >= 0)
                    return static_cast<std::size_t>(rc);
                const int err = errno;
                if (err == EINTR)
                    continue;
                if (err == EAGAIN || err == EWOULDBLOCK)
                    return std::size_t{0};
                return std::unexpected(
                    std::error_code(err, std::generic_category()));
            }
        });
    session.set_direct_reader(
        [&client, &cancellation](mutable_buffer buffer)
            -> std::expected<std::optional<std::size_t>, std::error_code>
        {
            if (cancellation.is_cancelled())
                return std::unexpected(
                    std::make_error_code(std::errc::operation_canceled));
            for (;;)
            {
                const auto rc = ::recv(
                    static_cast<int>(client.native_handle()),
                    buffer.data, buffer.size, MSG_DONTWAIT);
                if (rc >= 0)
                    return std::optional<std::size_t>{static_cast<std::size_t>(rc)};
                const int err = errno;
                if (err == EINTR)
                    continue;
                if (err == EAGAIN || err == EWOULDBLOCK)
                    return std::optional<std::size_t>{std::nullopt};
                return std::unexpected(
                    std::error_code(err, std::generic_category()));
            }
        });
#endif
    session.set_gather_writer(
        [&io, &client, &write_cancellation](std::span<const const_buffer> parts)
            -> task<std::expected<void, std::error_code>>
        {
            return async_write_gather_all(io, client, parts, write_cancellation);
        });
    co_await session.run(initial);
}

// =============================================================================
// HTTP/1.1 Cleartext Handler
// =============================================================================

auto server::handle_h1_clear(socket& client, io_context& initial_io,
    std::unique_ptr<std::array<std::byte, 2048>> initial_buffer,
    std::size_t initial_len,
    cancel_token& cancellation)
    -> task<void>
{
    if (!middlewares_.empty())
    {
        co_await handle_h1_clear_slow(client, initial_io,
            std::move(initial_buffer), initial_len, nullptr, {}, false,
            cancellation);
        co_return;
    }

    io_context* cur_io = &initial_io;
    auto* initial_data = reinterpret_cast<const char*>(initial_buffer->data());
    bool keep_alive = true;
    const router::route_entry* cached_route = nullptr;
    const endpoint* cached_matched = nullptr;
    std::optional<http_method> cached_method;
    std::string cached_path;
    std::string cached_param_key;
    std::string cached_param_val;
    bool cached_has_param = false;

#if defined(CNETMOD_HAS_IO_URING) &&             \
    defined(CNETMOD_HAS_IO_URING_BUFFER_RING) && \
    defined(IORING_RECV_MULTISHOT) &&            \
    defined(IORING_CQE_F_BUFFER) && defined(IORING_CQE_F_MORE)
    std::size_t worker_idx = recv_services_->find_index(*cur_io);
    std::unique_ptr<io_uring_multishot_recv> recv_stream;
    bool recv_stream_tried = false;

    auto ensure_recv_stream = [&]() -> bool
    {
        if (recv_stream)
            return true;
        if (recv_stream_tried)
            return false;
        recv_stream_tried = true;
        if (auto* service = recv_services_->find(*cur_io))
        {
            try
            {
                recv_stream = service->make_receiver(client);
            }
            catch (...)
            {
                recv_stream.reset();
            }
        }
        return static_cast<bool>(recv_stream);
    };

    auto stop_recv = [&]() -> task<void>
    {
        if (recv_stream)
            (void)co_await recv_stream->async_stop();
    };

    struct fast_send_awaitable
    {
        io_uring_context& uring;
        int fd;
        const void* data;
        std::size_t size;
        uring_overlapped ov{};
        std::error_code immediate_err{};
        std::size_t immediate_sent{};
        bool ready{false};

        auto await_ready() noexcept -> bool
        {
            for (;;)
            {
                const ssize_t n = ::send(fd, data, size,
                    MSG_DONTWAIT | MSG_NOSIGNAL);
                if (n >= 0)
                {
                    immediate_sent = static_cast<std::size_t>(n);
                    ready = true;
                    return true;
                }
                const int err = errno;
                if (err == EINTR)
                    continue;
                if (err == EAGAIN || err == EWOULDBLOCK)
                    break;
                immediate_err = std::error_code(err, std::generic_category());
                ready = true;
                return true;
            }
            auto* sqe = uring.prepare_sqe();
            if (!sqe)
            {
                immediate_err = std::make_error_code(std::errc::no_buffer_space);
                ready = true;
                return true;
            }
            ::io_uring_prep_send(sqe, fd, data, size, MSG_NOSIGNAL);
            ::io_uring_sqe_set_data(sqe, &ov);
            if (auto r = uring.flush(); !r)
            {
                immediate_err = r.error();
                ready = true;
                return true;
            }
            return false;
        }
        void await_suspend(std::coroutine_handle<> h) noexcept
        {
            ov.coroutine = h;
        }
        auto await_resume() const noexcept
            -> std::expected<std::size_t, std::error_code>
        {
            if (ready)
            {
                if (immediate_err)
                    return std::unexpected(immediate_err);
                return immediate_sent;
            }
            if (ov.result < 0)
                return std::unexpected(std::error_code(
                    -ov.result, std::generic_category()));
            return static_cast<std::size_t>(ov.result);
        }
    };
#endif

    enum class fast_sync_status : std::uint8_t
    {
        handled,
        fallback,
        parse_error,
    };

    // Worker-local synchronous fast path: borrows thread_local parser,
    // response, and output scratch strictly without crossing any co_await
    // suspension point, so idle and keep-alive connections hold zero
    // parser/response/send-buffer heap memory.
    auto try_sync_fast = [&](const char* raw_data, std::size_t raw_len,
                             std::string& out_buf,
                             std::uint64_t& delay_ns_out,
                             std::optional<request_context::connection_upgrade_state>& upgrade_out)
        -> fast_sync_status
    {
        thread_local request_parser tl_parser;
        thread_local response tl_resp(status::ok);
        tl_parser.reset();
        auto consumed = tl_parser.consume(raw_data, raw_len);
        if (!consumed)
            return fast_sync_status::parse_error;
        if (!tl_parser.ready() || tl_parser.has_buffered_data())
            return fast_sync_status::fallback;

        auto uri = tl_parser.uri();
        auto qpos = uri.find('?');
        auto path = (qpos != std::string_view::npos) ? uri.substr(0, qpos) : uri;
        const auto parsed_method = tl_parser.method_enum();
        const router::route_entry* matched_route = nullptr;
        route_params rp;
        if (cached_route != nullptr &&
            parsed_method.has_value() &&
            parsed_method == cached_method &&
            path == cached_path)
        {
            matched_route = cached_route;
            rp.matched = cached_matched;
            if (cached_has_param)
            {
                rp.inline_named[0] = {cached_param_key, cached_param_val};
                rp.inline_count = 1U;
            }
        }
        else
        {
            auto mr = parsed_method
                ? router_.match_borrowed(*parsed_method, path)
                : router_.match_borrowed(tl_parser.method(), path);
            if (mr)
            {
                matched_route = mr->route;
                rp = std::move(mr->params);
                if (parsed_method.has_value() &&
                    rp.inline_count <= 1U && rp.named.empty() &&
                    rp.wildcard.empty())
                {
                    cached_route = matched_route;
                    cached_matched = rp.matched;
                    cached_method = parsed_method;
                    cached_path.assign(path);
                    cached_has_param = (rp.inline_count == 1U);
                    if (cached_has_param)
                    {
                        cached_param_key.assign(rp.inline_named[0].key);
                        cached_param_val.assign(rp.inline_named[0].value);
                    }
                }
            }
        }

        if (!matched_route || matched_route->request_stream ||
            (!matched_route->prepared && !matched_route->sync_handler))
            return fast_sync_status::fallback;

        tl_resp.reset(status::ok, tl_parser.version());
        if (response_headers_.emit_server)
            tl_resp.set_header("Server", "cnetmod");
        if (response_headers_.emit_date)
            tl_resp.set_cached_date_header(date_cache_.get());

        if (matched_route->prepared)
        {
            tl_resp.set_prepared(*matched_route->prepared);
        }
        else
        {
            request_context rctx(*cur_io, client, tl_parser, tl_resp, std::move(rp));
            rctx.enable_connection_upgrade();
            matched_route->sync_handler(rctx);
            if (auto upg = rctx.take_connection_upgrade(); upg.has_value())
            {
                if (tl_parser.version() != http_version::http_1_1 ||
                    tl_resp.status_code() != status::switching_protocols ||
                    !tl_resp.body().empty() || tl_resp.body_source() ||
                    tl_resp.is_streamed())
                    return fast_sync_status::parse_error;
                out_buf.clear();
                tl_resp.append_serialized_to(out_buf);
                upgrade_out = std::move(upg);
                return fast_sync_status::handled;
            }
        }

        if (tl_resp.body_source() || tl_resp.is_streamed() ||
            (!tl_resp.has_content_length() && !tl_resp.body().empty() &&
             tl_parser.version() == http_version::http_1_1))
            return fast_sync_status::fallback;

        delay_ns_out = tl_resp.response_delay_ns();
        keep_alive = (tl_parser.version() == http_version::http_1_1) &&
            (tl_parser.connection_header() != "close");
        out_buf.clear();
        tl_resp.append_serialized_to(out_buf);
        return fast_sync_status::handled;
    };

    bool handoff_slow = false;
    std::unique_ptr<request_parser> slow_parser;
    std::string slow_migrated;
    bool slow_parser_fed = false;
    std::exception_ptr failure;

    auto run_sync_fast = [&](const char* raw_data, std::size_t raw_len,
                             std::string& out_buf,
                             std::uint64_t& delay_ns_out,
                             std::optional<request_context::connection_upgrade_state>& upgrade_out)
        noexcept -> fast_sync_status
    {
        try
        {
            return try_sync_fast(raw_data, raw_len, out_buf, delay_ns_out, upgrade_out);
        }
        catch (...)
        {
            failure = std::current_exception();
            return fast_sync_status::parse_error;
        }
    };

    while (keep_alive)
    {
        thread_local std::string tl_out;
        thread_local std::optional<request_context::connection_upgrade_state> tl_upgrade;
        tl_out.clear();
        tl_upgrade.reset();
        std::uint64_t fast_delay_ns = 0U;
        bool fast_done = false;
        if (initial_data && initial_len > 0)
        {
            const auto st = run_sync_fast(initial_data, initial_len,
                tl_out, fast_delay_ns, tl_upgrade);
            if (st == fast_sync_status::parse_error)
                break;
            if (st == fast_sync_status::handled)
            {
                initial_data = nullptr;
                initial_len = 0;
                initial_buffer.reset();
                fast_done = true;
            }
#if defined(CNETMOD_HAS_IO_URING) &&             \
    defined(CNETMOD_HAS_IO_URING_BUFFER_RING) && \
    defined(IORING_RECV_MULTISHOT) &&            \
    defined(IORING_CQE_F_BUFFER) && defined(IORING_CQE_F_MORE)
            else if (initial_len == initial_buffer->size() && ensure_recv_stream())
            {
                // First packet filled the 2 KiB peek buffer (e.g. 10 KiB POST
                // /echo). Pull chunks into a scratch buffer (up to 32 KiB) so
                // the connection stays on the thin fast path instead of being
                // permanently demoted to handle_h1_clear_slow.
                std::string combined;
                combined.reserve(16384U);
                combined.append(initial_data, initial_len);
                bool completed = false;
                bool fatal = false;
                for (int extra = 0; extra < 3; ++extra)
                {
                    auto rd = co_await recv_stream->async_next();
                    if (!rd)
                    {
                        co_await stop_recv();
                        recv_stream.reset();
                        handoff_slow = true;
                        fatal = true;
                        break;
                    }
                    if (rd->size() == 0)
                    {
                        fatal = true;
                        break;
                    }
                    auto d = rd->data();
                    combined.append(static_cast<const char*>(d.data), d.size);
                    rd->release();
                    const auto st2 = run_sync_fast(
                        combined.data(), combined.size(),
                        tl_out, fast_delay_ns, tl_upgrade);
                    if (st2 == fast_sync_status::parse_error)
                    {
                        fatal = true;
                        break;
                    }
                    if (st2 == fast_sync_status::handled)
                    {
                        initial_data = nullptr;
                        initial_len = 0;
                        initial_buffer.reset();
                        fast_done = true;
                        completed = true;
                        break;
                    }
                    if (d.size < 8192U)
                        break;
                }
                if (fatal)
                    break;
                if (!completed)
                {
                    slow_parser = std::make_unique<request_parser>();
                    slow_parser->reset();
                    auto c = slow_parser->consume(combined.data(), combined.size());
                    if (!c)
                        break;
                    initial_data = nullptr;
                    initial_len = 0;
                    initial_buffer.reset();
                    slow_parser_fed = true;
                    handoff_slow = true;
                    break;
                }
            }
#endif
            else
            {
                handoff_slow = true;
                break;
            }
        }
#if defined(CNETMOD_HAS_IO_URING) &&             \
    defined(CNETMOD_HAS_IO_URING_BUFFER_RING) && \
    defined(IORING_RECV_MULTISHOT) &&            \
    defined(IORING_CQE_F_BUFFER) && defined(IORING_CQE_F_MORE)
        else if (recv_stream || ensure_recv_stream())
        {
            auto rd = co_await recv_stream->async_next();
            if (!rd)
            {
                co_await stop_recv();
                recv_stream.reset();
                handoff_slow = true;
                break;
            }
            if (rd->size() == 0)
            {
                break;
            }
            auto data = rd->data();
            const auto st = run_sync_fast(
                static_cast<const char*>(data.data), data.size,
                tl_out, fast_delay_ns, tl_upgrade);
            if (st == fast_sync_status::parse_error)
            {
                rd->release();
                break;
            }
            if (st == fast_sync_status::handled)
            {
                rd->release();
                fast_done = true;
            }
            else if (data.size == 8192U)
            {
                // Request exceeded one 8 KiB provided buffer (e.g. 10 KiB POST
                // /echo). Pull one more chunk before demoting to slow path.
                std::string combined;
                combined.reserve(16384U);
                combined.append(static_cast<const char*>(data.data), data.size);
                rd->release();
                auto rd2 = co_await recv_stream->async_next();
                if (!rd2)
                {
                    co_await stop_recv();
                    recv_stream.reset();
                    slow_parser = std::make_unique<request_parser>();
                    slow_parser->reset();
                    if (!slow_parser->consume(combined.data(), combined.size()))
                        break;
                    slow_parser_fed = true;
                    handoff_slow = true;
                    break;
                }
                if (rd2->size() == 0)
                    break;
                auto d2 = rd2->data();
                combined.append(static_cast<const char*>(d2.data), d2.size);
                rd2->release();
                const auto st2 = run_sync_fast(
                    combined.data(), combined.size(),
                    tl_out, fast_delay_ns, tl_upgrade);
                if (st2 == fast_sync_status::parse_error)
                    break;
                if (st2 == fast_sync_status::handled)
                {
                    fast_done = true;
                }
                else
                {
                    slow_parser = std::make_unique<request_parser>();
                    slow_parser->reset();
                    if (!slow_parser->consume(combined.data(), combined.size()))
                        break;
                    slow_parser_fed = true;
                    handoff_slow = true;
                    break;
                }
            }
            else
            {
                slow_parser = std::make_unique<request_parser>();
                slow_parser->reset();
                auto c = slow_parser->consume(
                    static_cast<const char*>(data.data), data.size);
                rd->release();
                if (!c)
                    break;
                slow_parser_fed = true;
                handoff_slow = true;
                break;
            }
        }
#endif
        else
        {
            handoff_slow = true;
            break;
        }

        if (fast_done)
        {
            if (tl_upgrade)
            {
                auto fast_upgrade = std::move(*tl_upgrade);
                tl_upgrade.reset();
                std::string received;
                std::string upgrade_resp = std::move(tl_out);
                tl_out.clear();
#if defined(CNETMOD_HAS_IO_URING) &&             \
    defined(CNETMOD_HAS_IO_URING_BUFFER_RING) && \
    defined(IORING_RECV_MULTISHOT) &&            \
    defined(IORING_CQE_F_BUFFER) && defined(IORING_CQE_F_MORE)
                if (recv_stream)
                {
                    co_await stop_recv();
                    recv_stream->append_buffered_data(received);
                    recv_stream.reset();
                }
                auto sent = co_await fast_send_awaitable{
                    static_cast<io_uring_context&>(*cur_io),
                    static_cast<int>(client.native_handle()),
                    upgrade_resp.data(),
                    upgrade_resp.size()};
                if (!sent)
                    break;
                if (*sent < upgrade_resp.size())
                {
                    auto rem = co_await async_write_all(*cur_io, client,
                        const_buffer{upgrade_resp.data() + *sent,
                            upgrade_resp.size() - *sent},
                        cancellation);
                    if (!rem)
                        break;
                }
#else
                auto written = co_await async_write_all(*cur_io, client,
                    const_buffer{upgrade_resp.data(),
                        upgrade_resp.size()},
                    cancellation);
                if (!written)
                    break;
#endif
                upgrade_resp.clear();
                co_await fast_upgrade.handler(*cur_io, std::move(client),
                    std::move(received), std::move(fast_upgrade.headers));
                break;
            }
            if (fast_delay_ns > 0U)
            {
                std::string delayed_resp = std::move(tl_out);
                tl_out.clear();
                co_await async_sleep_fast(
                    *cur_io, std::chrono::nanoseconds{fast_delay_ns});
                if (!delayed_resp.empty())
                {
                    auto written = co_await async_write_all(*cur_io, client,
                        const_buffer{delayed_resp.data(), delayed_resp.size()},
                        cancellation);
                    if (!written)
                        break;
                }
            }
            else if (!tl_out.empty())
            {
#if defined(CNETMOD_HAS_IO_URING) &&             \
    defined(CNETMOD_HAS_IO_URING_BUFFER_RING) && \
    defined(IORING_RECV_MULTISHOT) &&            \
    defined(IORING_CQE_F_BUFFER) && defined(IORING_CQE_F_MORE)
                const int fd = static_cast<int>(client.native_handle());
                std::size_t sent_now = 0U;
                bool send_err = false;
                for (;;)
                {
                    const ssize_t n = ::send(fd, tl_out.data(), tl_out.size(),
                        MSG_DONTWAIT | MSG_NOSIGNAL);
                    if (n >= 0)
                    {
                        sent_now = static_cast<std::size_t>(n);
                        break;
                    }
                    const int err = errno;
                    if (err == EINTR)
                        continue;
                    if (err == EAGAIN || err == EWOULDBLOCK)
                        break;
                    send_err = true;
                    break;
                }
                if (send_err)
                    break;
                if (sent_now < tl_out.size())
                {
                    std::string remainder_buf(
                        tl_out.data() + sent_now, tl_out.size() - sent_now);
                    tl_out.clear();
                    auto written = co_await fast_send_awaitable{
                        static_cast<io_uring_context&>(*cur_io), fd,
                        remainder_buf.data(), remainder_buf.size()};
                    if (!written)
                        break;
                    if (*written < remainder_buf.size())
                    {
                        auto rem = co_await async_write_all(*cur_io, client,
                            const_buffer{remainder_buf.data() + *written,
                                remainder_buf.size() - *written},
                            cancellation);
                        if (!rem)
                            break;
                    }
                }
                else
                {
                    tl_out.clear();
                }
#else
                std::string owned_out = std::move(tl_out);
                tl_out.clear();
                auto written = co_await async_write(*cur_io, client,
                    const_buffer{owned_out.data(), owned_out.size()});
                if (!written)
                    break;
                if (*written < owned_out.size())
                {
                    auto remainder = co_await async_write_all(*cur_io, client,
                        const_buffer{owned_out.data() + *written,
                            owned_out.size() - *written},
                        cancellation);
                    if (!remainder)
                        break;
                }
#endif
            }
#if defined(CNETMOD_HAS_IO_URING) &&             \
    defined(CNETMOD_HAS_IO_URING_BUFFER_RING) && \
    defined(IORING_RECV_MULTISHOT) &&            \
    defined(IORING_CQE_F_BUFFER) && defined(IORING_CQE_F_MORE)
            if (keep_alive && recv_stream && fast_delay_ns == 0U)
            {
                thread_local std::uint32_t worker_req_tick = 0;
                thread_local std::size_t worker_probe_cursor = 0;
                if (auto [target_io, target_idx] =
                        recv_services_->maybe_pick_migration_target(
                            worker_idx, worker_req_tick, worker_probe_cursor);
                    target_io != nullptr)
                {
                    co_await stop_recv();
                    if (recv_stream)
                        recv_stream->append_buffered_data(slow_migrated);
                    recv_stream.reset();
                    recv_stream_tried = false;
                    co_await post_awaitable{*target_io};
                    cur_io = target_io;
                    worker_idx = target_idx;
                    if (!slow_migrated.empty())
                    {
                        handoff_slow = true;
                        break;
                    }
                }
            }
#endif
        }
    }

#if defined(CNETMOD_HAS_IO_URING) &&             \
    defined(CNETMOD_HAS_IO_URING_BUFFER_RING) && \
    defined(IORING_RECV_MULTISHOT) &&            \
    defined(IORING_CQE_F_BUFFER) && defined(IORING_CQE_F_MORE)
    if (recv_stream)
    {
        co_await stop_recv();
        if (handoff_slow)
            recv_stream->append_buffered_data(slow_migrated);
        recv_stream.reset();
    }
#endif

    if (failure)
        std::rethrow_exception(failure);

    if (handoff_slow)
    {
        co_await handle_h1_clear_slow(client, *cur_io,
            std::move(initial_buffer), initial_len,
            std::move(slow_parser), std::move(slow_migrated),
            slow_parser_fed, cancellation);
    }
}

auto server::handle_h1_clear_slow(socket& client, io_context& initial_io,
    std::unique_ptr<std::array<std::byte, 2048>> initial_buffer,
    std::size_t initial_len,
    std::unique_ptr<request_parser> owned_parser,
    std::string migrated_data,
    bool initial_parser_fed,
    cancel_token& cancellation)
    -> task<void>
{
    io_context* cur_io = &initial_io;
    auto* initial_data = initial_buffer
        ? reinterpret_cast<const char*>(initial_buffer->data())
        : nullptr;
    bool keep_alive = true;
    std::unique_ptr<response> owned_resp;
    std::string pending_responses;
    std::unique_ptr<std::array<std::byte, 8192>> fallback_buffer;
    bool parse_buffered_request = false;
    bool first_iter_parser_fed = initial_parser_fed;

#if defined(CNETMOD_HAS_IO_URING) &&             \
    defined(CNETMOD_HAS_IO_URING_BUFFER_RING) && \
    defined(IORING_RECV_MULTISHOT) &&            \
    defined(IORING_CQE_F_BUFFER) && defined(IORING_CQE_F_MORE)
    std::size_t worker_idx = recv_services_->find_index(*cur_io);
    std::unique_ptr<io_uring_multishot_recv> recv_stream;
    if (auto* service = recv_services_->find(*cur_io))
    {
        try
        {
            recv_stream = service->make_receiver(client);
        }
        catch (...)
        {
            recv_stream.reset();
        }
    }

    auto stop_recv = [&]() -> task<void>
    {
        if (recv_stream)
            (void)co_await recv_stream->async_stop();
    };
#endif

#if defined(CNETMOD_HAS_IO_URING) &&             \
    defined(CNETMOD_HAS_IO_URING_BUFFER_RING) && \
    defined(IORING_RECV_MULTISHOT) &&            \
    defined(IORING_CQE_F_BUFFER) && defined(IORING_CQE_F_MORE)
    auto serve_connection = [&]() -> task<void>
    {
#endif
        const router::route_entry* cached_route = nullptr;
        const endpoint* cached_matched = nullptr;
        std::optional<http_method> cached_method;
        std::string cached_path;
        std::string cached_param_key;
        std::string cached_param_val;
        bool cached_has_param = false;

        auto ensure_parser = [&]() -> request_parser&
        {
            if (!owned_parser)
                owned_parser = std::make_unique<request_parser>();
            return *owned_parser;
        };
        auto ensure_resp = [&]() -> response&
        {
            if (!owned_resp)
                owned_resp = std::make_unique<response>(status::ok);
            return *owned_resp;
        };

        while (keep_alive)
        {
            bool parser_already_fed = std::exchange(first_iter_parser_fed, false);
            auto& parser = ensure_parser();
            auto& resp = ensure_resp();
            if (parse_buffered_request)
            {
                parse_buffered_request = false;
                if (!parser.reset_for_next_message())
                    co_return;
                if (auto parsed = parser.consume_buffered(); !parsed)
                {
                    if (!pending_responses.empty())
                        (void)co_await async_write_all(*cur_io, client,
                            const_buffer{pending_responses.data(),
                                pending_responses.size()},
                            cancellation);
                    co_return;
                }
                // Only coalesce responses while complete requests are already in
                // memory. If the next pipelined request is fragmented, release the
                // valid preceding responses before waiting for more input.
                if (!parser.ready() && !pending_responses.empty())
                {
                    auto pending = co_await async_write_all(*cur_io, client,
                        const_buffer{pending_responses.data(),
                            pending_responses.size()},
                        cancellation);
                    if (!pending)
                        co_return;
                    pending_responses.clear();
                }
            }
            else if (!parser_already_fed)
            {
                parser.reset();
            }

            // Feed pre-read data on first iteration
            if (initial_data && initial_len > 0)
            {
                auto consumed = parser.consume(initial_data, initial_len);
                if (!consumed)
                    co_return;
                initial_data = nullptr;
                initial_len = 0;
                initial_buffer.reset();
            }
            if (!migrated_data.empty())
            {
                auto consumed = parser.consume(
                    migrated_data.data(), migrated_data.size());
                migrated_data.clear();
                if (!consumed)
                    co_return;
            }

            auto receive_more = [&]() -> task<bool>
            {
#if defined(CNETMOD_HAS_IO_URING) &&             \
    defined(CNETMOD_HAS_IO_URING_BUFFER_RING) && \
    defined(IORING_RECV_MULTISHOT) &&            \
    defined(IORING_CQE_F_BUFFER) && defined(IORING_CQE_F_MORE)
                if (recv_stream)
                {
                    auto rd = co_await recv_stream->async_next();
                    if (!rd)
                    {
                        co_await stop_recv();
                        recv_stream.reset();
                    }
                    else if (rd->size() == 0)
                    {
                        co_await stop_recv();
                        co_return false;
                    }
                    else
                    {
                        auto data = rd->data();
                        auto consumed = parser.consume(
                            static_cast<const char*>(data.data), data.size);
                        rd->release();
                        if (!consumed)
                        {
                            co_await stop_recv();
                            co_return false;
                        }
                        co_return true;
                    }
                }
#endif
                if (!fallback_buffer)
                    fallback_buffer =
                        std::make_unique<std::array<std::byte, 8192>>();
                auto rd = co_await async_read(*cur_io, client,
                    mutable_buffer{fallback_buffer->data(),
                        fallback_buffer->size()},
                    cancellation);
                if (!rd || *rd == 0)
                {
#if defined(CNETMOD_HAS_IO_URING) &&             \
    defined(CNETMOD_HAS_IO_URING_BUFFER_RING) && \
    defined(IORING_RECV_MULTISHOT) &&            \
    defined(IORING_CQE_F_BUFFER) && defined(IORING_CQE_F_MORE)
                    co_await stop_recv();
#endif
                    co_return false;
                }

                auto consumed =
                    parser.consume(reinterpret_cast<const char*>(
                                       fallback_buffer->data()),
                        *rd);
                if (!consumed)
                {
#if defined(CNETMOD_HAS_IO_URING) &&             \
    defined(CNETMOD_HAS_IO_URING_BUFFER_RING) && \
    defined(IORING_RECV_MULTISHOT) &&            \
    defined(IORING_CQE_F_BUFFER) && defined(IORING_CQE_F_MORE)
                    co_await stop_recv();
#endif
                    co_return false;
                }
                co_return true;
            };

            while (!parser.headers_ready())
            {
#if defined(CNETMOD_HAS_IO_URING) &&             \
    defined(CNETMOD_HAS_IO_URING_BUFFER_RING) && \
    defined(IORING_RECV_MULTISHOT) &&            \
    defined(IORING_CQE_F_BUFFER) && defined(IORING_CQE_F_MORE)
                if (recv_stream)
                {
                    auto rd = co_await recv_stream->async_next();
                    if (rd)
                    {
                        if (rd->size() == 0)
                        {
                            co_await stop_recv();
                            co_return;
                        }
                        auto data = rd->data();
                        auto consumed = parser.consume(
                            static_cast<const char*>(data.data), data.size);
                        rd->release();
                        if (!consumed)
                        {
                            co_await stop_recv();
                            co_return;
                        }
                        continue;
                    }
                    co_await stop_recv();
                    recv_stream.reset();
                }
#endif
                if (!(co_await receive_more()))
                    co_return;
            }

            // Route matching
            auto uri = parser.uri();
            auto qpos = uri.find('?');
            auto path = (qpos != std::string_view::npos) ? uri.substr(0, qpos) : uri;

            // Borrow the route: the synchronous fast path calls the router's
            // handler in place (as HTTP/2 does) instead of copying two
            // std::function objects per request.
            const auto parsed_method = parser.method_enum();
            const router::route_entry* matched_route = nullptr;
            route_params rp;
            if (cached_route != nullptr &&
                parsed_method.has_value() &&
                parsed_method == cached_method &&
                path == cached_path)
            {
                matched_route = cached_route;
                rp.matched = cached_matched;
                if (cached_has_param)
                {
                    rp.inline_named[0] = {cached_param_key, cached_param_val};
                    rp.inline_count = 1U;
                }
            }
            else
            {
                auto mr = parsed_method
                    ? router_.match_borrowed(*parsed_method, path)
                    : router_.match_borrowed(parser.method(), path);
                if (mr)
                {
                    matched_route = mr->route;
                    rp = std::move(mr->params);
                    if (parsed_method.has_value() &&
                        rp.inline_count <= 1U && rp.named.empty() &&
                        rp.wildcard.empty())
                    {
                        cached_route = matched_route;
                        cached_matched = rp.matched;
                        cached_method = parsed_method;
                        cached_path.assign(path);
                        cached_has_param = (rp.inline_count == 1U);
                        if (cached_has_param)
                        {
                            cached_param_key.assign(rp.inline_named[0].key);
                            cached_param_val.assign(rp.inline_named[0].value);
                        }
                    }
                }
            }

            resp.reset(status::ok, parser.version());
            if (response_headers_.emit_server)
                resp.set_header("Server", "cnetmod");
            if (response_headers_.emit_date)
                resp.set_cached_date_header(date_cache_.get());
            const sync_handler_fn* sync_route = nullptr;
            std::optional<handler_fn> owned_handler;
            std::optional<request_context::connection_upgrade_state>
                connection_upgrade;

            if (matched_route)
            {
                if (matched_route->sync_handler)
                    sync_route = &matched_route->sync_handler;
            }
            // Asynchronous handlers and middleware chains take a mutable copy;
            // it is materialised only when one of those paths needs it.
            auto handler_for_chain = [&]() -> handler_fn&
            {
                if (!owned_handler)
                    owned_handler.emplace(matched_route ? matched_route->handler
                                                        : detail::unmatched_route_handler(router_, path));
                return *owned_handler;
            };

            if (matched_route && matched_route->request_stream)
            {
                const auto options = *matched_route->request_stream;
                // The body pump may append receive data while the handler is
                // using request-line/header views.
                parser.preserve_headers();
                auto body_stream = std::make_shared<request_body_stream>(
                    options.chunk_capacity, options.max_bytes);
                request_context rctx(*cur_io, client, parser, resp, std::move(rp),
                    body_stream);
                rctx.set_stream_writer(
                    [cur_io, &client, &pending_responses](std::string_view bytes,
                        cancel_token& token)
                        -> task<std::expected<void, std::error_code>>
                    {
                        if (!pending_responses.empty())
                        {
                            auto pending = co_await async_write_all(*cur_io, client,
                                const_buffer{pending_responses.data(),
                                    pending_responses.size()},
                                token);
                            if (!pending)
                                co_return std::unexpected(pending.error());
                            pending_responses.clear();
                        }
                        co_return co_await async_write_all(*cur_io, client,
                            const_buffer{bytes.data(), bytes.size()}, token);
                    });
                auto pump_body = [&]() -> task<void>
                {
                    for (;;)
                    {
                        auto data = parser.take_body_chunk();
                        if (!data.empty() && !body_stream->is_closed())
                        {
                            request_body_chunk chunk(
                                reinterpret_cast<const std::byte*>(data.data()),
                                reinterpret_cast<const std::byte*>(data.data()) +
                                    data.size());
                            (void)co_await body_stream->send(std::move(chunk));
                        }
                        if (parser.ready())
                        {
                            body_stream->close();
                            co_return;
                        }
                        if (!(co_await receive_more()))
                        {
                            body_stream->fail(
                                std::make_error_code(std::errc::connection_aborted));
                            co_return;
                        }
                    }
                };
                auto invoke_handler = [&]() -> task<void>
                {
                    if (middlewares_.empty())
                        co_await handler_for_chain()(rctx);
                    else
                        co_await execute_chain(rctx, handler_for_chain());
                    body_stream->close();
                };
                co_await when_all(invoke_handler(), pump_body());
                if (body_stream->error() ==
                        std::make_error_code(std::errc::message_size) &&
                    !resp.is_streamed())
                    rctx.text(status::payload_too_large,
                        "Request body exceeds the route limit");
                connection_upgrade = rctx.take_connection_upgrade();
            }
            else
            {
                while (!parser.ready())
                    if (!(co_await receive_more()))
                        co_return;
                if (middlewares_.empty() && matched_route && matched_route->prepared)
                    resp.set_prepared(*matched_route->prepared);
                else
                {
                    request_context rctx(
                        *cur_io, client, parser, resp, std::move(rp));
                    rctx.enable_connection_upgrade();
                    if (middlewares_.empty() && sync_route)
                        (*sync_route)(rctx);
                    else
                    {
                        if (!pending_responses.empty())
                        {
                            rctx.set_stream_writer(
                                [cur_io, &client, &pending_responses](
                                    std::string_view bytes, cancel_token& token)
                                    -> task<std::expected<void, std::error_code>>
                                {
                                    if (!pending_responses.empty())
                                    {
                                        auto pending = co_await async_write_all(
                                            *cur_io, client,
                                            const_buffer{pending_responses.data(),
                                                pending_responses.size()},
                                            token);
                                        if (!pending)
                                            co_return std::unexpected(
                                                pending.error());
                                        pending_responses.clear();
                                    }
                                    co_return co_await async_write_all(*cur_io, client,
                                        const_buffer{bytes.data(), bytes.size()},
                                        token);
                                });
                        }
                        if (middlewares_.empty())
                        {
                            if (matched_route)
                                co_await matched_route->handler(rctx);
                            else
                                co_await handler_for_chain()(rctx);
                        }
                        else
                        {
                            handler_fn adapted;
                            auto* selected = &handler_for_chain();
                            if (sync_route)
                            {
                                adapted = [sync_route](
                                              request_context& context)
                                    -> task<void>
                                {
                                    (*sync_route)(context);
                                    co_return;
                                };
                                selected = &adapted;
                            }
                            co_await execute_chain(rctx, *selected);
                        }
                    }
                    connection_upgrade = rctx.take_connection_upgrade();
                }
            }

            if (const auto delay_ns = resp.response_delay_ns(); delay_ns > 0U)
                co_await async_sleep_fast(*cur_io, std::chrono::nanoseconds{delay_ns});

            if (connection_upgrade)
            {
                if (parser.version() != http_version::http_1_1 ||
                    resp.status_code() != status::switching_protocols ||
                    !resp.body().empty() || resp.body_source() ||
                    resp.is_streamed())
                    co_return;
#if defined(CNETMOD_HAS_IO_URING) &&             \
    defined(CNETMOD_HAS_IO_URING_BUFFER_RING) && \
    defined(IORING_RECV_MULTISHOT) &&            \
    defined(IORING_CQE_F_BUFFER) && defined(IORING_CQE_F_MORE)
                auto received = parser.take_buffered_data();
                co_await stop_recv();
                if (recv_stream)
                    recv_stream->append_buffered_data(received);
                recv_stream.reset();
#else
            auto received = parser.take_buffered_data();
#endif
                resp.append_serialized_to(pending_responses);
                auto written = co_await async_write_all(*cur_io, client,
                    const_buffer{pending_responses.data(),
                        pending_responses.size()},
                    cancellation);
                if (!written)
                    co_return;
                pending_responses.clear();
                co_await connection_upgrade->handler(*cur_io, std::move(client),
                    std::move(received),
                    std::move(connection_upgrade->headers));
                co_return;
            }
            const bool has_body_source = static_cast<bool>(resp.body_source());
            if (has_body_source)
            {
                if (!pending_responses.empty())
                {
                    auto pending = co_await async_write_all(*cur_io, client,
                        const_buffer{pending_responses.data(),
                            pending_responses.size()},
                        cancellation);
                    if (!pending)
                        co_return;
                    pending_responses.clear();
                }
                if (!(co_await send_body_source(
                        *cur_io, client, resp, cancellation)))
                    co_return;
            }
            // Check if chunked encoding is needed
            bool use_chunked = false;
            if (!has_body_source && !resp.is_streamed())
            {
                // If no Content-Length and body not empty, use chunked
                if (!resp.has_content_length() && !resp.body().empty() &&
                    parser.version() == http_version::http_1_1)
                {
                    use_chunked = true;
                    resp.set_header("Transfer-Encoding", "chunked");
                }

                if (use_chunked)
                {
                    if (!pending_responses.empty())
                    {
                        auto pending = co_await async_write_all(*cur_io, client,
                            const_buffer{pending_responses.data(),
                                pending_responses.size()},
                            cancellation);
                        if (!pending)
                            co_return;
                        pending_responses.clear();
                    }
                    // Send chunked response
                    co_await send_chunked_response(*cur_io, client, resp, cancellation);
                }
                else if (pending_responses.empty() && !parser.has_buffered_data() &&
                    resp.body().size() >= 4096U)
                {
                    resp.append_serialized_headers_to(pending_responses);
                    const auto body = resp.body();
                    const std::array<const_buffer, 2> parts{{
                        const_buffer{pending_responses.data(), pending_responses.size()},
                        const_buffer{body.data(), body.size()},
                    }};
                    auto written = co_await async_write_gather_all(*cur_io, client, parts);
                    pending_responses.clear();
                    if (!written)
                        co_return;
                }
                else
                {
                    // Keep complete pipelined responses in connection-owned
                    // storage. They are submitted together when the receive batch
                    // is drained, reducing write SQEs without changing ordering.
                    resp.append_serialized_to(pending_responses);
                }
            }

            auto conn_hdr = parser.connection_header();
            if (parser.version() == http_version::http_1_1)
            {
                keep_alive = (conn_hdr != "close");
            }
            else
            {
                keep_alive = false;
            }

            if (keep_alive && parser.has_buffered_data())
            {
                parse_buffered_request = true;
                continue;
            }

            if (!pending_responses.empty())
            {
                // Small HTTP responses normally complete in one send. Avoid the
                // async_write_all coroutine frame on that hot path, retaining its
                // correctness loop only for an actual partial write.
                // Connection abort also shuts down the socket, which retires a
                // pending SEND. Avoid registering the connection-level token
                // for every ordinary response; request-scoped and streaming
                // writes retain their explicit cancellation path.
                std::expected<std::size_t, std::error_code> written;
#if defined(CNETMOD_HAS_IO_URING) &&             \
    defined(CNETMOD_HAS_IO_URING_BUFFER_RING) && \
    defined(IORING_RECV_MULTISHOT) &&            \
    defined(IORING_CQE_F_BUFFER) && defined(IORING_CQE_F_MORE)
                if (recv_stream)
                {
                    struct uring_send_awaitable
                    {
                        io_uring_context& uring;
                        int fd;
                        const void* data;
                        std::size_t size;
                        uring_overlapped ov{};
                        std::error_code immediate_err{};
                        bool ready{false};

                        auto await_ready() noexcept -> bool
                        {
                            auto* sqe = uring.prepare_sqe();
                            if (!sqe)
                            {
                                immediate_err = std::make_error_code(
                                    std::errc::no_buffer_space);
                                ready = true;
                                return true;
                            }
                            ::io_uring_prep_send(sqe, fd, data, size,
                                MSG_NOSIGNAL);
                            ::io_uring_sqe_set_data(sqe, &ov);
                            if (auto r = uring.flush(); !r)
                            {
                                immediate_err = r.error();
                                ready = true;
                                return true;
                            }
                            return false;
                        }
                        void await_suspend(std::coroutine_handle<> h) noexcept
                        {
                            ov.coroutine = h;
                        }
                        auto await_resume() const noexcept
                            -> std::expected<std::size_t, std::error_code>
                        {
                            if (ready)
                                return std::unexpected(immediate_err);
                            if (ov.result < 0)
                                return std::unexpected(std::error_code(
                                    -ov.result, std::generic_category()));
                            return static_cast<std::size_t>(ov.result);
                        }
                    };
                    written = co_await uring_send_awaitable{
                        static_cast<io_uring_context&>(*cur_io),
                        static_cast<int>(client.native_handle()),
                        pending_responses.data(),
                        pending_responses.size()};
                }
                else
#endif
                {
                    written = co_await async_write(*cur_io, client,
                        const_buffer{pending_responses.data(),
                            pending_responses.size()});
                }
                if (!written)
                    co_return;
                if (*written < pending_responses.size())
                {
                    auto remainder = co_await async_write_all(*cur_io, client,
                        const_buffer{pending_responses.data() + *written,
                            pending_responses.size() - *written},
                        cancellation);
                    if (!remainder)
                        co_return;
                }
                pending_responses.clear();
            }

#if defined(CNETMOD_HAS_IO_URING) &&             \
    defined(CNETMOD_HAS_IO_URING_BUFFER_RING) && \
    defined(IORING_RECV_MULTISHOT) &&            \
    defined(IORING_CQE_F_BUFFER) && defined(IORING_CQE_F_MORE)
            if (keep_alive && recv_stream && sync_route != nullptr &&
                resp.response_delay_ns() == 0U)
            {
                thread_local std::uint32_t worker_req_tick = 0;
                thread_local std::size_t worker_probe_cursor = 0;
                if (auto [target_io, target_idx] =
                        recv_services_->maybe_pick_migration_target(
                            worker_idx, worker_req_tick, worker_probe_cursor);
                    target_io != nullptr)
                {
                    co_await stop_recv();
                    if (recv_stream)
                        recv_stream->append_buffered_data(migrated_data);
                    recv_stream.reset();
                    resp.reset();
                    co_await post_awaitable{*target_io};
                    cur_io = target_io;
                    worker_idx = target_idx;
                    if (auto* service = recv_services_->find(*cur_io))
                    {
                        try
                        {
                            recv_stream = service->make_receiver(client);
                        }
                        catch (...)
                        {
                            recv_stream.reset();
                        }
                    }
                }
            }
#endif
        }
#if defined(CNETMOD_HAS_IO_URING) &&             \
    defined(CNETMOD_HAS_IO_URING_BUFFER_RING) && \
    defined(IORING_RECV_MULTISHOT) &&            \
    defined(IORING_CQE_F_BUFFER) && defined(IORING_CQE_F_MORE)
    };

    std::exception_ptr failure;
    try
    {
        co_await serve_connection();
    }
    catch (...)
    {
        failure = std::current_exception();
    }

    co_await stop_recv();

    if (failure)
        std::rethrow_exception(failure);
#endif
}

#ifdef CNETMOD_HAS_SSL
// =============================================================================
// TLS Handlers
// =============================================================================

auto server::handle_h2_tls(socket& client, io_context& io, ssl_stream& ssl,
    cancel_token& cancellation, cancel_token& write_cancellation) -> task<void>
{
    auto reader = [&ssl, &cancellation](mutable_buffer buffer)
        -> task<std::expected<std::size_t, std::error_code>>
    {
        return ssl.async_read(buffer, cancellation);
    };
    auto writer =
        [&ssl, &write_cancellation](
            const_buffer buffer) -> task<std::expected<void, std::error_code>>
    {
        return ssl.async_write_all(buffer, write_cancellation);
    };
    auto filter = make_h2_buffered_request_filter();
    const bool buffer_complete = static_cast<bool>(filter);
    v2::session session(io, client, make_h2_streaming_handler(io, client), {},
        std::move(reader), std::move(writer),
        make_h2_sync_handler(io, client), buffer_complete, std::move(filter));
    session.set_sync_handler_into(make_h2_sync_handler_into(io, client));
#if defined(CNETMOD_PLATFORM_LINUX)
    session.set_direct_writer(
        [&ssl, &write_cancellation](const_buffer buffer)
            -> std::expected<std::size_t, std::error_code>
        {
            if (write_cancellation.is_cancelled())
                return std::unexpected(
                    std::make_error_code(std::errc::operation_canceled));
            auto status = ssl.try_write_direct(buffer);
            if (!status)
                return std::unexpected(status.error());
            switch (*status)
            {
            case ssl_stream::direct_write_status::completed:
                return buffer.size;
            case ssl_stream::direct_write_status::needs_flush:
                return v2::session::direct_write_needs_flush;
            case ssl_stream::direct_write_status::fallback:
                return std::size_t{0};
            }
            return std::size_t{0};
        });
    session.set_direct_reader(
        [&ssl, &cancellation](mutable_buffer buffer)
            -> std::expected<std::optional<std::size_t>, std::error_code>
        {
            if (cancellation.is_cancelled())
                return std::unexpected(
                    std::make_error_code(std::errc::operation_canceled));
            return ssl.try_read_direct(buffer);
        });
#endif
    // Static responses are framed by reference and sealed straight from the
    // shared file cache instead of being copied into the frame buffer first.
    session.set_gather_writer(
        [&ssl, &write_cancellation](std::span<const const_buffer> parts)
            -> task<std::expected<void, std::error_code>>
        {
            return ssl.async_write_gather(parts, write_cancellation);
        });
    co_await session.run();
}

auto server::handle_h1_tls(socket& client, io_context& io, ssl_stream& ssl,
    cancel_token& cancellation) -> task<void>
{
    // Bodies at least this large are sealed from their own storage; smaller
    // ones are cheaper to batch with pipelined neighbours by copying.
    constexpr std::size_t tls_gather_body_threshold = 4U * 1024U;
    bool keep_alive = true;
    response resp(status::ok);
    std::string pending_responses;
    request_parser parser;
    // Match the RFC 8446 maximum TLS record plaintext size (16 KiB) with a
    // 256-byte leading headroom so large borrowed echo bodies can prepend
    // response headers in place and seal via a single zero-copy SSL_write.
    constexpr std::size_t tls_buf_headroom = 256U;
    std::array<std::byte, tls_buf_headroom + 16384U> buf_storage;
    auto buf = std::span<std::byte>{buf_storage}.subspan(tls_buf_headroom);
    bool parse_buffered_request = false;
#if defined(CNETMOD_HAS_IO_URING) && defined(CNETMOD_HAS_IO_URING_BUFFER_RING)
    auto* const uring_ptr = dynamic_cast<io_uring_context*>(&io);
    const int client_fd = static_cast<int>(client.native_handle());
    struct tls_uring_recv_awaitable
    {
        io_uring_context& uring;
        int fd;
        void* data;
        std::size_t size;
        uring_overlapped ov{};
        std::error_code immediate_err{};
        bool ready{false};

        auto await_ready() noexcept -> bool
        {
            auto* sqe = uring.prepare_sqe();
            if (!sqe)
            {
                (void)uring.submit();
                sqe = uring.prepare_sqe();
            }
            if (!sqe)
            {
                immediate_err = std::make_error_code(std::errc::no_buffer_space);
                ready = true;
                return true;
            }
            ::io_uring_prep_recv(sqe, fd, data, size, 0);
            ::io_uring_sqe_set_data(sqe, &ov);
            if (auto r = uring.flush(); !r)
            {
                immediate_err = r.error();
                ready = true;
                return true;
            }
            return false;
        }
        void await_suspend(std::coroutine_handle<> h) noexcept
        {
            ov.coroutine = h;
        }
        auto await_resume() const noexcept
            -> std::expected<std::size_t, std::error_code>
        {
            if (ready)
                return std::unexpected(immediate_err);
            if (ov.result < 0)
                return std::unexpected(std::error_code(
                    -ov.result, std::generic_category()));
            return static_cast<std::size_t>(ov.result);
        }
    };
#endif
    const router::route_entry* cached_route = nullptr;
    const endpoint* cached_matched = nullptr;
    std::optional<http_method> cached_method;
    std::string cached_path;
    std::string cached_param_key;
    std::string cached_param_val;
    bool cached_has_param = false;
    auto configure_stream_writer = [&ssl, &pending_responses](
                                       request_context& context)
    {
        context.set_stream_writer(
            [&ssl, &pending_responses](std::string_view bytes,
                cancel_token& token)
                -> task<std::expected<void, std::error_code>>
            {
                if (!pending_responses.empty())
                {
                    auto pending = co_await ssl.async_write_all(const_buffer{
                                                                    pending_responses.data(), pending_responses.size()},
                        token);
                    if (!pending)
                        co_return std::unexpected(pending.error());
                    pending_responses.clear();
                }
                co_return co_await ssl.async_write_all(
                    const_buffer{bytes.data(), bytes.size()}, token);
            });
    };

    while (keep_alive)
    {
        if (parse_buffered_request)
        {
            parse_buffered_request = false;
            if (!parser.reset_for_next_message())
                co_return;
            if (auto parsed = parser.consume_buffered(); !parsed)
            {
                if (!pending_responses.empty())
                    (void)co_await ssl.async_write_all(const_buffer{
                                                           pending_responses.data(), pending_responses.size()},
                        cancellation);
                co_return;
            }
            if (!parser.ready() && !pending_responses.empty())
            {
                auto pending = co_await ssl.async_write_all(const_buffer{
                                                                pending_responses.data(), pending_responses.size()},
                    cancellation);
                if (!pending)
                    co_return;
                pending_responses.clear();
            }
        }
        else
        {
            parser.reset();
        }

        auto receive_more = [&]() -> task<bool>
        {
            auto rd = co_await ssl.async_read(
                mutable_buffer{buf.data(), buf.size()}, cancellation);
            if (!rd || *rd == 0)
                co_return false;

            auto consumed =
                parser.consume(reinterpret_cast<const char*>(buf.data()), *rd);
            if (!consumed)
                co_return false;
            co_return true;
        };

        while (!parser.headers_ready())
        {
            std::size_t nread = 0U;
#if defined(CNETMOD_HAS_IO_URING) && defined(CNETMOD_HAS_IO_URING_BUFFER_RING)
            if (uring_ptr != nullptr && !cancellation.is_cancelled())
            {
                mutable_buffer raw_dst{};
                const auto prep = ssl.try_decrypt_or_prepare_raw_read(
                    mutable_buffer{buf.data(), buf.size()}, nread, raw_dst);
                if (!prep)
                    co_return;
                if (*prep == ssl_stream::raw_read_prep::eof)
                    co_return;
                if (*prep == ssl_stream::raw_read_prep::need_recv)
                {
                    auto raw_rd = co_await tls_uring_recv_awaitable{
                        *uring_ptr, client_fd, raw_dst.data, raw_dst.size};
                    if (!raw_rd || *raw_rd == 0U)
                        co_return;
                    auto dec = ssl.commit_raw_read_and_decrypt(
                        *raw_rd, mutable_buffer{buf.data(), buf.size()});
                    if (!dec)
                        co_return;
                    if (*dec)
                    {
                        nread = **dec;
                        if (nread == 0U)
                            co_return;
                    }
                    else
                    {
                        auto rd = co_await ssl.async_read(
                            mutable_buffer{buf.data(), buf.size()}, cancellation);
                        if (!rd || *rd == 0U)
                            co_return;
                        nread = *rd;
                    }
                }
                else if (*prep == ssl_stream::raw_read_prep::fallback)
                {
                    auto rd = co_await ssl.async_read(
                        mutable_buffer{buf.data(), buf.size()}, cancellation);
                    if (!rd || *rd == 0U)
                        co_return;
                    nread = *rd;
                }
            }
            else
#endif
            {
                auto rd = co_await ssl.async_read(
                    mutable_buffer{buf.data(), buf.size()}, cancellation);
                if (!rd || *rd == 0U)
                    co_return;
                nread = *rd;
            }
            if (!parser.consume_borrowed(
                    reinterpret_cast<const char*>(buf.data()), nread))
                co_return;
        }

        auto uri = parser.uri();
        auto qpos = uri.find('?');
        auto path = (qpos != std::string_view::npos) ? uri.substr(0, qpos) : uri;
        const auto parsed_method = parser.method_enum();

        const router::route_entry* matched_route = nullptr;
        route_params rp;
        if (cached_route != nullptr &&
            parsed_method.has_value() &&
            parsed_method == cached_method &&
            path == cached_path)
        {
            matched_route = cached_route;
            rp.matched = cached_matched;
            if (cached_has_param)
            {
                rp.inline_named[0] = {cached_param_key, cached_param_val};
                rp.inline_count = 1U;
            }
        }
        else
        {
            auto mr = parsed_method
                ? router_.match_borrowed(*parsed_method, path)
                : router_.match_borrowed(parser.method(), path);
            if (mr)
            {
                matched_route = mr->route;
                rp = std::move(mr->params);
                if (parsed_method.has_value() &&
                    rp.inline_count <= 1U && rp.named.empty() &&
                    rp.wildcard.empty())
                {
                    cached_route = matched_route;
                    cached_matched = rp.matched;
                    cached_method = parsed_method;
                    cached_path.assign(path);
                    cached_has_param = (rp.inline_count == 1U);
                    if (cached_has_param)
                    {
                        cached_param_key.assign(rp.inline_named[0].key);
                        cached_param_val.assign(rp.inline_named[0].value);
                    }
                }
            }
        }

        resp.reset(status::ok, parser.version());
        if (response_headers_.emit_server)
            resp.set_header("Server", "cnetmod");
        if (response_headers_.emit_date)
            resp.set_cached_date_header(date_cache_.get());
        const sync_handler_fn* sync_route = nullptr;
        std::optional<handler_fn> owned_handler;

        if (matched_route && matched_route->sync_handler)
            sync_route = &matched_route->sync_handler;
        // Asynchronous handlers and middleware chains take a mutable copy;
        // it is materialised only when one of those paths needs it.
        auto handler_for_chain = [&]() -> handler_fn&
        {
            if (!owned_handler)
                owned_handler.emplace(matched_route ? matched_route->handler
                                                    : detail::unmatched_route_handler(router_, path));
            return *owned_handler;
        };

        if (matched_route && matched_route->request_stream)
        {
            const auto options = *matched_route->request_stream;
            auto body_stream = std::make_shared<request_body_stream>(
                options.chunk_capacity, options.max_bytes);
            request_context rctx(io, client, parser, resp, std::move(rp),
                body_stream);
            configure_stream_writer(rctx);
            auto pump_body = [&]() -> task<void>
            {
                for (;;)
                {
                    auto data = parser.take_body_chunk();
                    if (!data.empty() && !body_stream->is_closed())
                    {
                        request_body_chunk chunk(
                            reinterpret_cast<const std::byte*>(data.data()),
                            reinterpret_cast<const std::byte*>(data.data()) +
                                data.size());
                        (void)co_await body_stream->send(std::move(chunk));
                    }
                    if (parser.ready())
                    {
                        body_stream->close();
                        co_return;
                    }
                    if (!(co_await receive_more()))
                    {
                        body_stream->fail(
                            std::make_error_code(std::errc::connection_aborted));
                        co_return;
                    }
                }
            };
            auto invoke_handler = [&]() -> task<void>
            {
                if (middlewares_.empty())
                    co_await handler_for_chain()(rctx);
                else
                    co_await execute_chain(rctx, handler_for_chain());
                body_stream->close();
            };
            co_await when_all(invoke_handler(), pump_body());
            if (body_stream->error() ==
                    std::make_error_code(std::errc::message_size) &&
                !resp.is_streamed())
                rctx.text(status::payload_too_large,
                    "Request body exceeds the route limit");
        }
        else
        {
            while (!parser.ready())
            {
                auto rd = co_await ssl.async_read(
                    mutable_buffer{buf.data(), buf.size()}, cancellation);
                if (!rd || *rd == 0)
                    co_return;
                if (!parser.consume(reinterpret_cast<const char*>(buf.data()), *rd))
                    co_return;
            }
            request_context rctx(io, client, parser, resp, std::move(rp));
            if (middlewares_.empty() && sync_route)
                (*sync_route)(rctx);
            else
            {
                configure_stream_writer(rctx);
                if (middlewares_.empty())
                    co_await handler_for_chain()(rctx);
                else
                {
                    handler_fn adapted;
                    auto* selected = &handler_for_chain();
                    if (sync_route)
                    {
                        adapted = [sync_route](request_context& context)
                            -> task<void>
                        {
                            (*sync_route)(context);
                            co_return;
                        };
                        selected = &adapted;
                    }
                    co_await execute_chain(rctx, *selected);
                }
            }
        }
        const bool next_keep_alive = (parser.version() == http_version::http_1_1) &&
            (parser.connection_header() != "close");
        const bool has_body_source = static_cast<bool>(resp.body_source());
        if (has_body_source)
        {
            if (!pending_responses.empty())
            {
                auto pending = co_await ssl.async_write_all(const_buffer{
                                                                pending_responses.data(), pending_responses.size()},
                    cancellation);
                if (!pending)
                    co_return;
                pending_responses.clear();
            }
            if (!(co_await send_body_source_tls(
                    ssl, resp, cancellation)))
                co_return;
        }
        // Check if chunked encoding is needed
        bool use_chunked = false;
        if (!has_body_source && !resp.is_streamed())
        {
            // If no Content-Length and body not empty, use chunked
            if (!resp.has_content_length() && !resp.body().empty() &&
                parser.version() == http_version::http_1_1)
            {
                use_chunked = true;
                resp.set_header("Transfer-Encoding", "chunked");
            }

            if (use_chunked)
            {
                if (!pending_responses.empty())
                {
                    auto pending = co_await ssl.async_write_all(const_buffer{
                                                                    pending_responses.data(), pending_responses.size()},
                        cancellation);
                    if (!pending)
                        co_return;
                    pending_responses.clear();
                }
                // Send chunked response (TLS)
                co_await send_chunked_response_tls(io, ssl, resp, cancellation);
            }
            else if (const auto body = resp.body(); body.size() >= tls_gather_body_threshold)
            {
                // Seal a large body straight from response storage instead of
                // copying it behind the header block. When the body is borrowed
                // from our own receive buffer (e.g. POST /echo) and fits within
                // one 16 KiB TLS record, prepend the response headers right in
                // front of the body for a 100% zero-body-copy SSL_write.
                resp.append_serialized_headers_to(pending_responses);
                const auto* const body_bytes =
                    reinterpret_cast<const std::byte*>(body.data());
                const auto* const storage_begin = buf_storage.data();
                const auto* const storage_end = buf_storage.data() + buf_storage.size();
                if (body_bytes >= storage_begin &&
                    body_bytes + body.size() <= storage_end &&
                    pending_responses.size() <=
                        static_cast<std::size_t>(body_bytes - storage_begin) &&
                    pending_responses.size() + body.size() <= 16384U)
                {
                    auto* const frame_start =
                        const_cast<std::byte*>(body_bytes) - pending_responses.size();
                    std::memcpy(frame_start, pending_responses.data(),
                        pending_responses.size());
                    const auto total_len = pending_responses.size() + body.size();
                    const auto direct = ssl.try_write_direct(
                        const_buffer{frame_start, total_len});
                    if (!direct)
                        co_return;
                    if (*direct == ssl_stream::direct_write_status::needs_flush)
                    {
                        auto flushed = co_await ssl.async_flush(cancellation);
                        if (!flushed)
                            co_return;
                    }
                    else if (*direct == ssl_stream::direct_write_status::fallback)
                    {
                        auto written = co_await ssl.async_write_all(
                            const_buffer{frame_start, total_len}, cancellation);
                        if (!written)
                            co_return;
                    }
                    pending_responses.clear();
                }
                else
                {
                    const std::array<const_buffer, 2> parts{
                        const_buffer{pending_responses.data(), pending_responses.size()},
                        const_buffer{body.data(), body.size()}};
                    const auto direct = ssl.try_write_gather_direct(parts);
                    if (!direct)
                        co_return;
                    if (*direct == ssl_stream::direct_write_status::needs_flush)
                    {
                        auto flushed = co_await ssl.async_flush(cancellation);
                        if (!flushed)
                            co_return;
                    }
                    else if (*direct == ssl_stream::direct_write_status::fallback)
                    {
                        auto written = co_await ssl.async_write_gather(parts, cancellation);
                        if (!written)
                            co_return;
                    }
                    pending_responses.clear();
                }
            }
            else
            {
                resp.append_serialized_to(pending_responses);
            }
        }

        keep_alive = next_keep_alive;

        if (keep_alive && parser.has_buffered_data())
        {
            parse_buffered_request = true;
            continue;
        }
        if (!pending_responses.empty())
        {
            const auto direct = ssl.try_write_direct(const_buffer{
                pending_responses.data(), pending_responses.size()});
            if (!direct)
                co_return;
            if (*direct == ssl_stream::direct_write_status::needs_flush)
            {
                auto flushed = co_await ssl.async_flush(cancellation);
                if (!flushed)
                    co_return;
            }
            else if (*direct == ssl_stream::direct_write_status::fallback)
            {
                auto written = co_await ssl.async_write(const_buffer{
                                                            pending_responses.data(), pending_responses.size()},
                    cancellation);
                if (!written)
                    co_return;
                if (*written < pending_responses.size())
                {
                    auto remainder = co_await ssl.async_write_all(const_buffer{
                                                                      pending_responses.data() + *written,
                                                                      pending_responses.size() - *written},
                        cancellation);
                    if (!remainder)
                        co_return;
                }
            }
            pending_responses.clear();
        }
    }
}
#endif // CNETMOD_HAS_SSL

// =============================================================================
// Middleware Chain Execution
// =============================================================================

auto server::execute_chain(request_context& ctx, handler_fn& handler,
    std::size_t idx) -> task<void>
{
    if (idx >= middlewares_.size())
    {
        co_await handler(ctx);
        co_return;
    }
    // next is a regular (non-coroutine) closure that directly returns the next
    // layer's task<void>
    next_fn next = [this, &ctx, &handler, idx]() -> task<void>
    {
        return execute_chain(ctx, handler, idx + 1);
    };
    co_await middlewares_[idx](ctx, next);
}

// =============================================================================
// Chunked Response Sending
// =============================================================================

auto server::send_chunked_response(io_context& io, socket& client,
    response& resp, cancel_token& cancellation) -> task<void>
{
    const auto body = resp.body();
    std::string header_data;
    resp.append_serialized_headers_to(header_data);
    auto wr = co_await async_write_all(
        io, client, const_buffer{header_data.data(), header_data.size()}, cancellation);
    if (!wr)
        co_return;

    // Send chunked body
    constexpr std::size_t CHUNK_SIZE = 8192;
    std::size_t offset = 0;

    while (offset < body.size())
    {
        auto chunk_size = std::min(CHUNK_SIZE, body.size() - offset);

        auto record = std::format("{:x}\r\n", chunk_size);
        record.append(body.data() + offset, chunk_size);
        record += "\r\n";
        auto written = co_await async_write_all(io, client,
            const_buffer{record.data(), record.size()}, cancellation);
        if (!written)
            co_return;

        offset += chunk_size;
    }

    // Send end chunk (0\r\n\r\n)
    auto wr_end =
        co_await async_write_all(
            io, client, const_buffer{"0\r\n\r\n", 5}, cancellation);
    (void)wr_end;
}

auto server::send_body_source(io_context& io, socket& client, response& resp,
    cancel_token& cancellation) -> task<bool>
{
    auto source = resp.take_body_source();
    if (!source)
        co_return false;
    const bool chunked = !source->content_length() &&
        resp.version() == http_version::http_1_1;
    if (chunked)
        resp.set_header("Transfer-Encoding", "chunked");
    auto header = resp.serialize();
    auto written = co_await async_write_all(io, client,
        const_buffer{header.data(), header.size()}, cancellation);
    if (!written)
        co_return false;
    std::uint64_t total = 0;
    while (auto chunk = co_await source->next(cancellation))
    {
        if (chunk->empty())
            continue;
        std::string framed;
        const_buffer bytes{chunk->data(), chunk->size()};
        if (chunked)
        {
            framed = std::format("{:x}\r\n", chunk->size());
            framed.append(reinterpret_cast<const char*>(chunk->data()),
                chunk->size());
            framed += "\r\n";
            bytes = {framed.data(), framed.size()};
        }
        auto result = co_await async_write_all(
            io, client, bytes, cancellation);
        if (!result)
            co_return false;
        total += chunk->size();
    }
    if (chunked)
    {
        auto ended = co_await async_write_all(io, client,
            const_buffer{"0\r\n\r\n", 5}, cancellation);
        if (!ended)
            co_return false;
    }
    co_return !source->content_length() || total == *source->content_length();
}

#ifdef CNETMOD_HAS_SSL
auto server::send_body_source_tls(ssl_stream& ssl, response& resp,
    cancel_token& cancellation) -> task<bool>
{
    auto source = resp.take_body_source();
    if (!source)
        co_return false;
    const bool chunked = !source->content_length() &&
        resp.version() == http_version::http_1_1;
    if (chunked)
        resp.set_header("Transfer-Encoding", "chunked");
    auto header = resp.serialize();
    auto written = co_await ssl.async_write_all(
        const_buffer{header.data(), header.size()}, cancellation);
    if (!written)
        co_return false;
    std::uint64_t total = 0;
    while (auto chunk = co_await source->next(cancellation))
    {
        if (chunk->empty())
            continue;
        std::string framed;
        const_buffer bytes{chunk->data(), chunk->size()};
        if (chunked)
        {
            framed = std::format("{:x}\r\n", chunk->size());
            framed.append(reinterpret_cast<const char*>(chunk->data()),
                chunk->size());
            framed += "\r\n";
            bytes = {framed.data(), framed.size()};
        }
        auto result = co_await ssl.async_write_all(bytes, cancellation);
        if (!result)
            co_return false;
        total += chunk->size();
    }
    if (chunked)
    {
        auto ended = co_await ssl.async_write_all(
            const_buffer{"0\r\n\r\n", 5}, cancellation);
        if (!ended)
            co_return false;
    }
    co_return !source->content_length() || total == *source->content_length();
}

auto server::send_chunked_response_tls(io_context&, ssl_stream& ssl,
    response& resp, cancel_token& cancellation) -> task<void>
{
    const auto body = resp.body();
    std::string header_data;
    resp.append_serialized_headers_to(header_data);
    auto wr = co_await ssl.async_write_all(
        const_buffer{header_data.data(), header_data.size()}, cancellation);
    if (!wr)
        co_return;

    // Send chunked body
    constexpr std::size_t CHUNK_SIZE = 8192;
    std::size_t offset = 0;

    while (offset < body.size())
    {
        auto chunk_size = std::min(CHUNK_SIZE, body.size() - offset);

        // One TLS record per HTTP chunk. This preserves streaming latency while
        // avoiding three SSL_write calls for the size, payload and CRLF.
        auto record = std::format("{:x}\r\n", chunk_size);
        record.append(body.data() + offset, chunk_size);
        record += "\r\n";
        auto written = co_await ssl.async_write_all(
            const_buffer{record.data(), record.size()}, cancellation);
        if (!written)
            co_return;

        offset += chunk_size;
    }

    // Send end chunk (0\r\n\r\n)
    auto wr_end = co_await ssl.async_write_all(
        const_buffer{"0\r\n\r\n", 5}, cancellation);
    (void)wr_end;
}
#endif

} // namespace cnetmod::http
