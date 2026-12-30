module;

#include <cnetmod/config.hpp>
#ifdef CNETMOD_PLATFORM_LINUX
    #include <errno.h>
    #include <sys/socket.h>
    #include <sys/uio.h>
#endif

module cnetmod.executor.async_op;

import std;
import cnetmod.core.error;
import cnetmod.core.buffer;
import cnetmod.core.file;
import cnetmod.core.socket;
import cnetmod.io.io_context;
import cnetmod.coro.task;
import cnetmod.coro.cancel;
#ifdef CNETMOD_HAS_IO_URING
import cnetmod.io.platform.io_uring;
#endif

namespace cnetmod {
namespace detail {

#ifdef CNETMOD_PLATFORM_LINUX
    auto try_write_gather(socket& sock,
        std::span<const const_buffer> buffers)
        -> std::expected<std::size_t, std::error_code>
    {
        constexpr std::size_t gather_limit = 128;
        std::array<::iovec, gather_limit> vectors{};
        std::size_t count{};
        for (const auto& buffer : buffers)
        {
            if (buffer.size == 0)
                continue;
            vectors[count++] = {
                const_cast<void*>(buffer.data), buffer.size};
            if (count == vectors.size())
                break;
        }
        if (count == 0)
            return std::size_t{};

        ::msghdr message{};
        message.msg_iov = vectors.data();
        message.msg_iovlen = count;
        const auto written = ::sendmsg(static_cast<int>(sock.native_handle()),
            &message, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (written < 0)
            return std::unexpected(make_error_code(from_native_error(errno)));
        return static_cast<std::size_t>(written);
    }
#endif

    auto find_delimiter(const_buffer buf, std::string_view delimiter) noexcept
        -> std::optional<std::size_t>
    {
        if (delimiter.empty())
        {
            return std::nullopt;
        }

        auto* first = static_cast<const std::byte*>(buf.data);
        auto* last = first + buf.size;
        auto* delimiter_first =
            reinterpret_cast<const std::byte*>(delimiter.data());
        auto* delimiter_last = delimiter_first + delimiter.size();

        auto pos = std::search(first, last, delimiter_first, delimiter_last);
        if (pos == last)
        {
            return std::nullopt;
        }

        return static_cast<std::size_t>((pos - first) + delimiter.size());
    }

    auto async_read_until_impl(io_context& ctx, socket& sock, dynamic_buffer& buf,
        std::string delimiter, std::size_t max_bytes,
        std::size_t read_chunk_size)
        -> task<std::expected<std::size_t, std::error_code>>
    {
        if (delimiter.empty() || read_chunk_size == 0)
        {
            co_return std::unexpected(make_error_code(errc::invalid_argument));
        }

        while (true)
        {
            if (auto found = find_delimiter(buf.data(), delimiter))
            {
                co_return *found;
            }

            if (buf.readable_bytes() >= max_bytes)
            {
                co_return std::unexpected(make_error_code(errc::no_buffer_space));
            }

            auto to_read =
                std::min(read_chunk_size, max_bytes - buf.readable_bytes());
            auto dst = buf.prepare(to_read);
            auto result = co_await async_read(ctx, sock, dst);
            if (!result)
            {
                co_return std::unexpected(result.error());
            }
            if (*result == 0)
            {
                co_return std::unexpected(make_error_code(errc::end_of_file));
            }

            buf.commit(*result);
        }
    }

    auto async_read_until_impl(io_context& ctx, socket& sock, dynamic_buffer& buf,
        std::string delimiter, cancel_token& token,
        std::size_t max_bytes,
        std::size_t read_chunk_size)
        -> task<std::expected<std::size_t, std::error_code>>
    {
        if (delimiter.empty() || read_chunk_size == 0)
        {
            co_return std::unexpected(make_error_code(errc::invalid_argument));
        }

        while (true)
        {
            if (auto found = find_delimiter(buf.data(), delimiter))
            {
                co_return *found;
            }

            if (buf.readable_bytes() >= max_bytes)
            {
                co_return std::unexpected(make_error_code(errc::no_buffer_space));
            }

            auto to_read =
                std::min(read_chunk_size, max_bytes - buf.readable_bytes());
            auto dst = buf.prepare(to_read);
            auto result = co_await async_read(ctx, sock, dst, token);
            if (!result)
            {
                co_return std::unexpected(result.error());
            }
            if (*result == 0)
            {
                co_return std::unexpected(make_error_code(errc::end_of_file));
            }

            buf.commit(*result);
        }
    }

} // namespace detail

auto async_read_until(io_context& ctx, socket& sock, dynamic_buffer& buf,
    std::string_view delimiter, std::size_t max_bytes,
    std::size_t read_chunk_size)
    -> task<std::expected<std::size_t, std::error_code>>
{
    return detail::async_read_until_impl(
        ctx, sock, buf, std::string{delimiter}, max_bytes, read_chunk_size);
}

auto async_read_until(io_context& ctx, socket& sock, dynamic_buffer& buf,
    std::string_view delimiter, cancel_token& token,
    std::size_t max_bytes, std::size_t read_chunk_size)
    -> task<std::expected<std::size_t, std::error_code>>
{
    return detail::async_read_until_impl(
        ctx, sock, buf, std::string{delimiter}, token, max_bytes,
        read_chunk_size);
}

auto async_read_until(io_context& ctx, socket& sock, dynamic_buffer& buf,
    char delimiter, std::size_t max_bytes,
    std::size_t read_chunk_size)
    -> task<std::expected<std::size_t, std::error_code>>
{
    return detail::async_read_until_impl(
        ctx, sock, buf, std::string{delimiter}, max_bytes, read_chunk_size);
}

auto async_read_until(io_context& ctx, socket& sock, dynamic_buffer& buf,
    char delimiter, cancel_token& token,
    std::size_t max_bytes, std::size_t read_chunk_size)
    -> task<std::expected<std::size_t, std::error_code>>
{
    return detail::async_read_until_impl(
        ctx, sock, buf, std::string{delimiter}, token, max_bytes,
        read_chunk_size);
}

auto async_write_all(io_context& ctx, socket& sock, const_buffer buf)
    -> task<std::expected<void, std::error_code>>
{
    auto* data = static_cast<const std::byte*>(buf.data);
    std::size_t written = 0;

    while (written < buf.size)
    {
        auto result = co_await async_write(
            ctx, sock, const_buffer{data + written, buf.size - written});
        if (!result)
        {
            co_return std::unexpected(result.error());
        }
        if (*result == 0)
        {
            co_return std::unexpected(make_error_code(errc::broken_pipe));
        }
        written += *result;
    }

    co_return {};
}

auto async_write_all(io_context& ctx, socket& sock, const_buffer buf,
    write_submission submission)
    -> task<std::expected<void, std::error_code>>
{
#ifdef CNETMOD_HAS_IO_URING
    if (submission == write_submission::low_latency &&
        dynamic_cast<io_uring_context*>(&ctx) != nullptr)
        co_return co_await async_write_all_low_latency(ctx, sock, buf);
#else
    (void)submission;
#endif
    co_return co_await async_write_all(ctx, sock, buf);
}

auto async_write_all(io_context& ctx, socket& sock, const_buffer buf,
    cancel_token& token)
    -> task<std::expected<void, std::error_code>>
{
    auto* data = static_cast<const std::byte*>(buf.data);
    std::size_t written = 0;

    while (written < buf.size)
    {
        auto result = co_await async_write(
            ctx, sock, const_buffer{data + written, buf.size - written}, token);
        if (!result)
        {
            co_return std::unexpected(result.error());
        }
        if (*result == 0)
        {
            co_return std::unexpected(make_error_code(errc::broken_pipe));
        }
        written += *result;
    }

    co_return {};
}

static auto async_write_gather_impl(io_context& ctx, socket& sock,
    std::span<const const_buffer> buffers, cancel_token* token)
    -> task<std::expected<void, std::error_code>>
{
    if (token && token->is_cancelled())
        co_return std::unexpected(std::make_error_code(std::errc::operation_canceled));
    std::size_t index{};
    std::size_t offset{};
#ifdef CNETMOD_PLATFORM_LINUX
    const auto immediate = detail::try_write_gather(sock, buffers);
    if (immediate)
    {
        auto consumed = *immediate;
        while (index < buffers.size() && consumed >= buffers[index].size)
        {
            consumed -= buffers[index].size;
            ++index;
        }
        offset = consumed;
    }
    else if (immediate.error() != std::errc::resource_unavailable_try_again &&
        immediate.error() != std::errc::operation_would_block)
    {
        co_return std::unexpected(immediate.error());
    }
#endif
    for (; index < buffers.size(); ++index, offset = 0)
    {
        const auto& buffer = buffers[index];
        if (offset >= buffer.size)
            continue;
        const const_buffer remaining{static_cast<const std::byte*>(buffer.data) + offset,
            buffer.size - offset};
        auto write = token ? async_write_all(ctx, sock, remaining, *token)
                           : async_write_all(ctx, sock, remaining);
        const auto result = co_await std::move(write);
        if (!result)
            co_return result;
    }
    co_return std::expected<void, std::error_code>{};
}

auto async_write_gather_all(io_context& ctx, socket& sock,
    std::span<const const_buffer> buffers)
    -> task<std::expected<void, std::error_code>>
{
    return async_write_gather_impl(ctx, sock, buffers, nullptr);
}

auto async_write_gather_all(io_context& ctx, socket& sock,
    std::span<const const_buffer> buffers, cancel_token& token)
    -> task<std::expected<void, std::error_code>>
{
    return async_write_gather_impl(ctx, sock, buffers, &token);
}

auto async_file_read_pipeline(io_context& ctx, file& source,
    file_chunk_handler handler,
    file_pipeline_options options)
    -> task<std::expected<std::uint64_t, std::error_code>>
{
    if (!handler || options.chunk_size == 0)
        co_return std::unexpected(make_error_code(errc::invalid_argument));
    if (options.byte_count == 0)
        co_return std::uint64_t{0};

    std::array<std::vector<std::byte>, 2> buffers{
        std::vector<std::byte>(options.chunk_size),
        std::vector<std::byte>(options.chunk_size),
    };

    std::size_t current = 0;
    auto initial_size = static_cast<std::size_t>(std::min<std::uint64_t>(
        options.byte_count, options.chunk_size));
    auto initial = co_await async_file_read(
        ctx, source, mutable_buffer{buffers[current].data(), initial_size},
        options.offset);
    if (!initial)
        co_return std::unexpected(initial.error());
    if (*initial == 0)
        co_return std::uint64_t{0};

    std::size_t current_size = *initial;
    std::uint64_t current_offset = options.offset;
    std::uint64_t transferred = 0;

    while (true)
    {
        const auto consumed_after_current = transferred + current_size;
        const auto remaining =
            options.byte_count - consumed_after_current;
        if (remaining == 0)
        {
            auto handled = co_await handler(
                const_buffer{buffers[current].data(), current_size},
                current_offset);
            if (!handled)
                co_return std::unexpected(handled.error());
            transferred = consumed_after_current;
            break;
        }

        const auto next = current ^ 1;
        const auto next_size = static_cast<std::size_t>(
            std::min<std::uint64_t>(remaining, options.chunk_size));
        auto read_next = async_file_read(
            ctx, source,
            mutable_buffer{buffers[next].data(), next_size},
            current_offset + current_size);
        auto handle_current = handler(
            const_buffer{buffers[current].data(), current_size},
            current_offset);

        auto [read_result, handle_result] = co_await when_all(
            std::move(read_next), std::move(handle_current));
        if (!handle_result)
            co_return std::unexpected(handle_result.error());
        transferred = consumed_after_current;
        if (!read_result)
            co_return std::unexpected(read_result.error());
        if (*read_result == 0)
            break;

        current = next;
        current_size = *read_result;
        current_offset = options.offset + transferred;
    }

    co_return transferred;
}

#ifndef CNETMOD_HAS_IO_URING

auto async_file_read_batch(
    io_context& ctx, std::span<const file_read_request> requests)
    -> task<std::vector<file_io_result>>
{
    std::vector<file_io_result> results;
    results.reserve(requests.size());
    for (const auto& request : requests)
    {
        if (!request.source)
        {
            results.emplace_back(std::unexpected(
                make_error_code(errc::invalid_argument)));
            continue;
        }
        results.emplace_back(co_await async_file_read(
            ctx, *request.source, request.destination, request.offset));
    }
    co_return results;
}

auto async_file_write_batch(
    io_context& ctx, std::span<const file_write_request> requests)
    -> task<std::vector<file_io_result>>
{
    std::vector<file_io_result> results;
    results.reserve(requests.size());
    for (const auto& request : requests)
    {
        if (!request.destination)
        {
            results.emplace_back(std::unexpected(
                make_error_code(errc::invalid_argument)));
            continue;
        }
        results.emplace_back(co_await async_file_write(
            ctx, *request.destination, request.source, request.offset));
    }
    co_return results;
}

#endif

// =============================================================================
// Convenience File I/O
// =============================================================================

auto async_file_read_all(io_context& ctx, const std::filesystem::path& path)
    -> task<std::expected<std::string, std::error_code>>
{
    auto handle = co_await async_file_open(ctx, path, open_mode::read);
    if (!handle)
        co_return std::unexpected(handle.error());

    auto st = co_await async_file_stat(ctx, path);
    if (!st)
    {
        (void)co_await async_file_close(ctx, *handle);
        co_return std::unexpected(st.error());
    }

    std::string content(static_cast<std::size_t>(st->size), '\0');
    std::size_t read = 0;
    while (read < content.size())
    {
        auto result = co_await async_file_read(ctx, *handle,
            mutable_buffer{content.data() + read, content.size() - read}, read);
        if (!result)
        {
            (void)co_await async_file_close(ctx, *handle);
            co_return std::unexpected(result.error());
        }
        if (*result == 0)
            break;
        read += *result;
    }
    content.resize(read);
    auto closed = co_await async_file_close(ctx, *handle);
    if (!closed)
        co_return std::unexpected(closed.error());
    co_return content;
}

auto async_file_read_all(io_context& ctx, const std::filesystem::path& path,
    cancel_token& token)
    -> task<std::expected<std::string, std::error_code>>
{
    auto handle = co_await async_file_open(ctx, path, open_mode::read, token);
    if (!handle)
        co_return std::unexpected(handle.error());

    auto st = co_await async_file_stat(ctx, path, token);
    if (!st)
    {
        (void)co_await async_file_close(ctx, *handle);
        co_return std::unexpected(st.error());
    }

    std::string content(static_cast<std::size_t>(st->size), '\0');
    std::size_t read = 0;
    while (read < content.size())
    {
        auto result = co_await async_file_read(ctx, *handle,
            mutable_buffer{content.data() + read, content.size() - read}, read,
            token);
        if (!result)
        {
            (void)co_await async_file_close(ctx, *handle);
            co_return std::unexpected(result.error());
        }
        if (*result == 0)
            break;
        read += *result;
    }
    content.resize(read);
    auto closed = co_await async_file_close(ctx, *handle);
    if (!closed)
        co_return std::unexpected(closed.error());
    co_return content;
}

auto async_file_write_all(io_context& ctx, const std::filesystem::path& path,
    std::string_view content)
    -> task<std::expected<void, std::error_code>>
{
    co_return co_await async_file_write_all(ctx, path, content,
        file_write_durability::buffered);
}

auto async_file_write_all(io_context& ctx, const std::filesystem::path& path,
    std::string_view content, file_write_durability durability)
    -> task<std::expected<void, std::error_code>>
{
    auto handle = co_await async_file_open(ctx, path,
        open_mode::write | open_mode::create | open_mode::truncate);
    if (!handle)
        co_return std::unexpected(handle.error());

    if (!content.empty())
    {
        std::size_t written = 0;
        while (written < content.size())
        {
            auto n = co_await async_file_write(ctx, *handle,
                const_buffer{content.data() + written, content.size() - written},
                written);
            if (!n)
            {
                (void)co_await async_file_close(ctx, *handle);
                co_return std::unexpected(n.error());
            }
            if (*n == 0)
            {
                (void)co_await async_file_close(ctx, *handle);
                co_return std::unexpected(
                    std::make_error_code(std::errc::io_error));
            }
            written += *n;
        }
    }

    if (durability == file_write_durability::flushed)
    {
        auto flushed = co_await async_file_flush(ctx, *handle);
        if (!flushed)
        {
            (void)co_await async_file_close(ctx, *handle);
            co_return std::unexpected(flushed.error());
        }
    }
    auto closed = co_await async_file_close(ctx, *handle);
    if (!closed)
        co_return std::unexpected(closed.error());
    co_return {};
}

auto async_file_write_all(io_context& ctx, const std::filesystem::path& path,
    std::string_view content, cancel_token& token)
    -> task<std::expected<void, std::error_code>>
{
    co_return co_await async_file_write_all(ctx, path, content,
        file_write_durability::buffered, token);
}

auto async_file_write_all(io_context& ctx, const std::filesystem::path& path,
    std::string_view content, file_write_durability durability,
    cancel_token& token)
    -> task<std::expected<void, std::error_code>>
{
    auto handle = co_await async_file_open(ctx, path,
        open_mode::write | open_mode::create | open_mode::truncate, token);
    if (!handle)
        co_return std::unexpected(handle.error());

    std::size_t written = 0;
    while (written < content.size())
    {
        auto result = co_await async_file_write(ctx, *handle,
            const_buffer{content.data() + written, content.size() - written},
            written, token);
        if (!result)
        {
            (void)co_await async_file_close(ctx, *handle);
            co_return std::unexpected(result.error());
        }
        if (*result == 0)
        {
            (void)co_await async_file_close(ctx, *handle);
            co_return std::unexpected(
                std::make_error_code(std::errc::io_error));
        }
        written += *result;
    }
    if (durability == file_write_durability::flushed)
    {
        auto flushed = co_await async_file_flush(ctx, *handle, token);
        if (!flushed)
        {
            (void)co_await async_file_close(ctx, *handle);
            co_return std::unexpected(flushed.error());
        }
    }
    auto closed = co_await async_file_close(ctx, *handle);
    if (!closed)
        co_return std::unexpected(closed.error());
    co_return {};
}

} // namespace cnetmod
