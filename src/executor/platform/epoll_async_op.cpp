module;

#include <cnetmod/config.hpp>

// epoll is only used as async_op backend when epoll is available but io_uring is not
// When io_uring is available, io_uring is preferred
#if defined(CNETMOD_HAS_EPOLL) && !defined(CNETMOD_HAS_IO_URING)

    #include <arpa/inet.h>
    #include <cerrno>
    #include <exec/static_thread_pool.hpp>
    #include <fcntl.h>
    #include <netinet/in.h>
    #include <sys/epoll.h>
    #include <sys/sendfile.h>
    #include <sys/socket.h>
    #include <sys/timerfd.h>
    #include <unistd.h>

#endif

module cnetmod.executor.async_op;

#if defined(CNETMOD_HAS_EPOLL) && !defined(CNETMOD_HAS_IO_URING)
import cnetmod.io.platform.epoll;
import cnetmod.executor.pool;
#endif
import cnetmod.coro.cancel;
import cnetmod.coro.task;
import cnetmod.io.io_context;

namespace cnetmod {

#if defined(CNETMOD_HAS_EPOLL) && !defined(CNETMOD_HAS_IO_URING)

// =============================================================================
// Helper Functions
// =============================================================================

namespace {

    // =============================================================================
    // epoll awaiter — Readiness Notification
    // =============================================================================

    /// Register fd to epoll, resume coroutine when ready
    /// Use EPOLLONESHOT to ensure single trigger
    struct epoll_awaiter
    {
        epoll_context& ctx;
        int fd;
        uint32_t events;              // EPOLLIN or EPOLLOUT
        std::error_code sync_error{}; // Synchronous error on registration failure

        auto await_ready() const noexcept -> bool
        {
            return false;
        }

        auto await_suspend(std::coroutine_handle<> h) noexcept -> bool
        {
            auto r = ctx.add(fd, events | EPOLLONESHOT,
                reinterpret_cast<void*>(h.address()));
            if (!r)
            {
                sync_error = r.error();
                return false; // Registration failed, don't suspend
            }
            return true;
        }

        void await_resume() noexcept {}
    };

    auto last_error() noexcept -> std::error_code
    {
        return make_error_code(from_native_error(errno));
    }

    inline auto& file_pool()
    {
        static thread_pool pool;
        return pool;
    }

    auto get_socket_family(int fd) -> int
    {
        ::sockaddr_storage addr{};
        ::socklen_t addrlen = sizeof(addr);
        if (::getsockname(fd, reinterpret_cast<::sockaddr*>(&addr), &addrlen) == 0)
            return addr.ss_family;
        return AF_INET;
    }

    auto fill_sockaddr(const endpoint& ep, ::sockaddr_storage& storage) noexcept -> ::socklen_t
    {
        std::memset(&storage, 0, sizeof(storage));
        if (ep.address().is_v4())
        {
            auto& sa = reinterpret_cast<::sockaddr_in&>(storage);
            sa.sin_family = AF_INET;
            sa.sin_port = htons(ep.port());
            sa.sin_addr = ep.address().to_v4().native();
            return sizeof(::sockaddr_in);
        }
        else
        {
            auto& sa = reinterpret_cast<::sockaddr_in6&>(storage);
            sa.sin6_family = AF_INET6;
            sa.sin6_port = htons(ep.port());
            sa.sin6_addr = ep.address().to_v6().native();
            return sizeof(::sockaddr_in6);
        }
    }

    // =============================================================================
    // epoll Cancel Version Awaiter
    // =============================================================================

    static void epoll_cancel_fn(void* operation) noexcept;

    /// epoll awaiter with cancel support
    /// Register fd to epoll, resume coroutine on ready or cancel
    struct epoll_cancel_awaiter
    {
        epoll_context& ctx;
        int fd;
        uint32_t events;
        cancel_token& token;
        std::error_code sync_error{};

        /**
         * Cancellation must remain allocation-free. The suspended frame owns
         * this node until the event loop dispatches its continuation.
         */
        post_node cancellation_post{};
        std::coroutine_handle<> continuation{};

        static void ready(void* operation) noexcept
        {
            auto& awaiter = *static_cast<epoll_cancel_awaiter*>(operation);
            if (awaiter.token.complete_callback(&awaiter))
                awaiter.continuation.resume();
        }

        static void cancelled(void* operation) noexcept
        {
            auto& awaiter = *static_cast<epoll_cancel_awaiter*>(operation);
            (void)awaiter.ctx.remove(awaiter.fd, awaiter.events, &awaiter);
            awaiter.continuation.resume();
        }

        auto await_ready() const noexcept -> bool
        {
            return token.is_cancelled();
        }

        auto await_suspend(std::coroutine_handle<> h) noexcept -> bool
        {
            if (token.is_cancelled())
            {
                sync_error = make_error_code(errc::operation_aborted);
                return false;
            }

            continuation = h;

            auto r = ctx.add(fd, events | EPOLLONESHOT,
                this, &ready);
            if (!r)
            {
                sync_error = r.error();
                return false;
            }

            if (!token.register_callback(this, &epoll_cancel_fn))
            {
                token.pending_.store(false, std::memory_order_relaxed);
                (void)ctx.remove(fd, events, this);
                sync_error = make_error_code(errc::operation_aborted);
                return false;
            }

            return true;
        }

        void await_resume() noexcept
        {
            token.finish_callback(this);
        }
    };

    /// Cancellation only removes this awaiter's readiness direction.  A UDP
    /// listener may concurrently hold EPOLLIN while a separate coroutine is
    /// waiting for EPOLLOUT on the same fd.
    static void epoll_cancel_fn(void* operation) noexcept
    {
        auto* awaiter = static_cast<epoll_cancel_awaiter*>(operation);
        awaiter->cancellation_post.callback = &epoll_cancel_awaiter::cancelled;
        awaiter->cancellation_post.callback_arg = awaiter;
        awaiter->ctx.post_node_raw(&awaiter->cancellation_post);
    }

    auto endpoint_from_sockaddr(const ::sockaddr_storage& sa) noexcept -> endpoint
    {
        if (sa.ss_family == AF_INET6)
        {
            const auto& sin6 = reinterpret_cast<const ::sockaddr_in6&>(sa);
            return endpoint{ipv6_address::from_native(sin6.sin6_addr),
                ::ntohs(sin6.sin6_port)};
        }
        const auto& sin = reinterpret_cast<const ::sockaddr_in&>(sa);
        const auto* b = reinterpret_cast<const std::uint8_t*>(&sin.sin_addr);
        return endpoint{ipv4_address(b[0], b[1], b[2], b[3]),
            ::ntohs(sin.sin_port)};
    }

} // anonymous namespace

// =============================================================================
// Async Network Operations — epoll (readiness-based)
// =============================================================================

auto async_accept(io_context& ctx, socket& listener)
    -> task<std::expected<socket, std::error_code>>
{
    auto& epoll = static_cast<epoll_context&>(ctx);

    // Wait for listening socket to be readable (new connection ready)
    epoll_awaiter aw{epoll, static_cast<int>(listener.native_handle()), EPOLLIN};
    co_await aw;
    if (aw.sync_error)
        co_return std::unexpected(aw.sync_error);

    // Execute accept4 after ready
    int fd = ::accept4(static_cast<int>(listener.native_handle()),
        nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0)
        co_return std::unexpected(last_error());

    co_return socket::from_native(fd);
}

auto async_accept(io_context& ctx, socket& listener, cancel_token& token)
    -> task<std::expected<socket, std::error_code>>
{
    if (token.is_cancelled())
        co_return std::unexpected(make_error_code(errc::operation_aborted));

    auto& epoll = static_cast<epoll_context&>(ctx);

    epoll_cancel_awaiter aw{epoll, static_cast<int>(listener.native_handle()),
        EPOLLIN, token};
    co_await aw;
    if (aw.sync_error)
        co_return std::unexpected(aw.sync_error);
    if (token.is_cancelled())
        co_return std::unexpected(make_error_code(errc::operation_aborted));

    int fd = ::accept4(static_cast<int>(listener.native_handle()),
        nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0)
        co_return std::unexpected(last_error());

    co_return socket::from_native(fd);
}

auto async_connect(io_context& ctx, socket& sock, const endpoint& ep)
    -> task<std::expected<void, std::error_code>>
{
    auto& epoll = static_cast<epoll_context&>(ctx);

    ::sockaddr_storage dest{};
    ::socklen_t dest_len = fill_sockaddr(ep, dest);

    int ret = ::connect(static_cast<int>(sock.native_handle()),
        reinterpret_cast<const ::sockaddr*>(&dest), dest_len);
    if (ret == 0)
        co_return std::expected<void, std::error_code>{};

    if (errno != EINPROGRESS)
        co_return std::unexpected(last_error());

    // Wait for socket to be writable (connection complete)
    epoll_awaiter aw{epoll, static_cast<int>(sock.native_handle()), EPOLLOUT};
    co_await aw;
    if (aw.sync_error)
        co_return std::unexpected(aw.sync_error);

    // Check connection result
    int so_error = 0;
    ::socklen_t len = sizeof(so_error);
    ::getsockopt(static_cast<int>(sock.native_handle()),
        SOL_SOCKET, SO_ERROR, &so_error, &len);
    if (so_error != 0)
        co_return std::unexpected(make_error_code(from_native_error(so_error)));

    co_return std::expected<void, std::error_code>{};
}

auto async_connect(io_context& ctx, socket& sock, const endpoint& ep,
    cancel_token& token)
    -> task<std::expected<void, std::error_code>>
{
    if (token.is_cancelled())
        co_return std::unexpected(make_error_code(errc::operation_aborted));

    auto& epoll = static_cast<epoll_context&>(ctx);

    ::sockaddr_storage dest{};
    ::socklen_t dest_len = fill_sockaddr(ep, dest);

    int ret = ::connect(static_cast<int>(sock.native_handle()),
        reinterpret_cast<const ::sockaddr*>(&dest), dest_len);
    if (ret == 0)
        co_return std::expected<void, std::error_code>{};

    if (errno != EINPROGRESS)
        co_return std::unexpected(last_error());

    epoll_cancel_awaiter aw{epoll, static_cast<int>(sock.native_handle()),
        EPOLLOUT, token};
    co_await aw;
    if (aw.sync_error)
        co_return std::unexpected(aw.sync_error);
    if (token.is_cancelled())
        co_return std::unexpected(make_error_code(errc::operation_aborted));

    int so_error = 0;
    ::socklen_t len = sizeof(so_error);
    ::getsockopt(static_cast<int>(sock.native_handle()),
        SOL_SOCKET, SO_ERROR, &so_error, &len);
    if (so_error != 0)
        co_return std::unexpected(make_error_code(from_native_error(so_error)));

    co_return std::expected<void, std::error_code>{};
}

namespace {
constexpr unsigned char inline_limit = 32;
constexpr unsigned char io_pending = 255;

// Keep independent budgets for full-duplex sockets. A short transfer hints
// that the next request should wait for readiness instead of probing again.
struct stream_turn
{
    unsigned char& streak;
    unsigned char next = 0;
    ~stream_turn() { streak = next; }
};

template<bool Cancellable, class Buffer>
auto epoll_transfer(io_context& ctx, socket& sock, Buffer buf, cancel_token* token)
    -> task<std::expected<std::size_t, std::error_code>>
{
    constexpr bool write = std::is_same_v<Buffer, const_buffer>;
    const int fd = sock.native_handle();
    if constexpr (Cancellable)
        if (token->is_cancelled())
            co_return std::unexpected(make_error_code(errc::operation_aborted));

    auto& streak = epoll_io_streak(sock, write);
    if (streak == io_pending)
        co_return std::unexpected(make_error_code(errc::operation_in_progress));
    stream_turn turn{streak};
    const auto previous = std::exchange(streak, io_pending);
    bool probe = previous < inline_limit && ctx.running_in_this_thread();
    auto& epoll = static_cast<epoll_context&>(ctx);
    constexpr auto events = write ? EPOLLOUT : EPOLLIN;

    // MSG_DONTWAIT also works on blocking descriptors adopted via from_native.
    ssize_t n;
    bool waited = false;
    for (;;)
    {
        if (probe)
        {
            do
            {
                if constexpr (write)
                    n = ::send(fd, buf.data, buf.size, MSG_DONTWAIT | MSG_NOSIGNAL);
                else
                    n = ::recv(fd, buf.data, buf.size, MSG_DONTWAIT);
            } while (n < 0 && errno == EINTR);
            if (n >= 0)
                break;
            if (errno != EAGAIN && errno != EWOULDBLOCK)
                co_return std::unexpected(make_error_code(from_native_error(errno)));
        }

        waited = true;
        if constexpr (Cancellable)
        {
            epoll_cancel_awaiter aw{epoll, fd, events, *token};
            co_await aw;
            if (aw.sync_error)
                co_return std::unexpected(aw.sync_error);
            if (token->is_cancelled())
                co_return std::unexpected(make_error_code(errc::operation_aborted));
        }
        else
        {
            epoll_awaiter aw{epoll, fd, events};
            co_await aw;
            if (aw.sync_error)
                co_return std::unexpected(aw.sync_error);
        }
        // Readiness can be stale. Rearm ONESHOT if the retry would block.
        probe = true;
    }

    if (!write && n == 0)
        co_return std::unexpected(make_error_code(errc::end_of_file));
    const auto bytes = static_cast<std::size_t>(n);
    turn.next = bytes < buf.size ? inline_limit : (waited ? 0 : previous + 1);
    co_return bytes;
}
} // namespace

auto async_read(io_context& ctx, socket& sock, mutable_buffer buf)
    -> task<std::expected<std::size_t, std::error_code>>
{
    return epoll_transfer<false>(ctx, sock, buf, nullptr);
}

auto async_read(io_context& ctx, socket& sock, mutable_buffer buf, cancel_token& token)
    -> task<std::expected<std::size_t, std::error_code>>
{
    return epoll_transfer<true>(ctx, sock, buf, &token);
}

auto async_write(io_context& ctx, socket& sock, const_buffer buf)
    -> task<std::expected<std::size_t, std::error_code>>
{
    return epoll_transfer<false>(ctx, sock, buf, nullptr);
}

auto async_write(io_context& ctx, socket& sock, const_buffer buf, cancel_token& token)
    -> task<std::expected<std::size_t, std::error_code>>
{
    return epoll_transfer<true>(ctx, sock, buf, &token);
}

auto async_wait_readable(io_context& ctx, socket& sock)
    -> task<std::expected<void, std::error_code>>
{
    auto& epoll = static_cast<epoll_context&>(ctx);
    epoll_awaiter awaiter{epoll, static_cast<int>(sock.native_handle()), EPOLLIN};
    co_await awaiter;
    if (awaiter.sync_error)
        co_return std::unexpected(awaiter.sync_error);
    co_return std::expected<void, std::error_code>{};
}

auto async_wait_readable(io_context& ctx, socket& sock, cancel_token& token)
    -> task<std::expected<void, std::error_code>>
{
    if (token.is_cancelled())
        co_return std::unexpected(make_error_code(errc::operation_aborted));
    auto& epoll = static_cast<epoll_context&>(ctx);
    epoll_cancel_awaiter awaiter{epoll, static_cast<int>(sock.native_handle()),
        EPOLLIN, token};
    co_await awaiter;
    if (awaiter.sync_error)
        co_return std::unexpected(awaiter.sync_error);
    if (token.is_cancelled())
        co_return std::unexpected(make_error_code(errc::operation_aborted));
    co_return std::expected<void, std::error_code>{};
}

auto async_wait_writable(io_context& ctx, socket& sock)
    -> task<std::expected<void, std::error_code>>
{
    auto& epoll = static_cast<epoll_context&>(ctx);
    epoll_awaiter awaiter{epoll, static_cast<int>(sock.native_handle()), EPOLLOUT};
    co_await awaiter;
    if (awaiter.sync_error)
        co_return std::unexpected(awaiter.sync_error);
    co_return std::expected<void, std::error_code>{};
}

auto async_wait_writable(io_context& ctx, socket& sock, cancel_token& token)
    -> task<std::expected<void, std::error_code>>
{
    if (token.is_cancelled())
        co_return std::unexpected(make_error_code(errc::operation_aborted));
    auto& epoll = static_cast<epoll_context&>(ctx);
    epoll_cancel_awaiter awaiter{epoll, static_cast<int>(sock.native_handle()),
        EPOLLOUT, token};
    co_await awaiter;
    if (awaiter.sync_error)
        co_return std::unexpected(awaiter.sync_error);
    if (token.is_cancelled())
        co_return std::unexpected(make_error_code(errc::operation_aborted));
    co_return std::expected<void, std::error_code>{};
}

// =============================================================================
// Async File Operations — epoll (thread-pool offload)
// epoll does not support async I/O for regular files, offload pread/pwrite/fsync to thread pool
// =============================================================================

auto async_file_open(io_context& ctx,
    const std::filesystem::path& path,
    open_mode mode)
    -> task<std::expected<file, std::error_code>>
{
    co_await pool_post_awaitable{file_pool()};
    auto result = file::open(path, mode);
    co_await post_awaitable{ctx};
    co_return result;
}

auto async_file_open(io_context& ctx,
    const std::filesystem::path& path,
    open_mode mode,
    cancel_token& token)
    -> task<std::expected<file, std::error_code>>
{
    if (token.is_cancelled())
        co_return std::unexpected(make_error_code(errc::operation_aborted));

    auto result = co_await async_file_open(ctx, path, mode);
    if (token.is_cancelled())
    {
        if (result)
            (void)co_await async_file_close(ctx, *result);
        co_return std::unexpected(make_error_code(errc::operation_aborted));
    }
    co_return result;
}

auto async_file_stat(io_context& ctx,
    const std::filesystem::path& path)
    -> task<std::expected<file_stat, std::error_code>>
{
    co_await pool_post_awaitable{file_pool()};
    auto result = file::stat(path);
    co_await post_awaitable{ctx};
    co_return result;
}

auto async_file_stat(io_context& ctx,
    const std::filesystem::path& path,
    cancel_token& token)
    -> task<std::expected<file_stat, std::error_code>>
{
    if (token.is_cancelled())
        co_return std::unexpected(make_error_code(errc::operation_aborted));

    auto result = co_await async_file_stat(ctx, path);
    if (token.is_cancelled())
        co_return std::unexpected(make_error_code(errc::operation_aborted));
    co_return result;
}

auto async_file_remove(io_context& ctx, const std::filesystem::path& path)
    -> task<std::expected<void, std::error_code>>
{
    co_await pool_post_awaitable{file_pool()};
    std::error_code error;
    const auto status = std::filesystem::symlink_status(path, error);
    if (!error && std::filesystem::is_directory(status))
        error = std::make_error_code(std::errc::is_a_directory);
    if (!error)
        (void)std::filesystem::remove(path, error);
    co_await post_awaitable{ctx};
    if (error == std::errc::no_such_file_or_directory)
        error.clear();
    if (error)
        co_return std::unexpected(error);
    co_return std::expected<void, std::error_code>{};
}

auto async_file_remove(io_context& ctx, const std::filesystem::path& path,
    cancel_token& token) -> task<std::expected<void, std::error_code>>
{
    if (token.is_cancelled())
        co_return std::unexpected(make_error_code(errc::operation_aborted));
    auto result = co_await async_file_remove(ctx, path);
    if (token.is_cancelled())
        co_return std::unexpected(make_error_code(errc::operation_aborted));
    co_return result;
}

auto async_file_close(io_context& ctx, file& f)
    -> task<std::expected<void, std::error_code>>
{
    co_await pool_post_awaitable{file_pool()};
    f.close();
    co_await post_awaitable{ctx};
    co_return std::expected<void, std::error_code>{};
}

auto async_file_close(io_context& ctx, file& f, cancel_token& token)
    -> task<std::expected<void, std::error_code>>
{
    if (token.is_cancelled())
        co_return std::unexpected(make_error_code(errc::operation_aborted));

    auto result = co_await async_file_close(ctx, f);
    if (token.is_cancelled())
        co_return std::unexpected(make_error_code(errc::operation_aborted));
    co_return result;
}

auto async_file_read(io_context& ctx, file& f, mutable_buffer buf,
    std::uint64_t offset)
    -> task<std::expected<std::size_t, std::error_code>>
{
    co_await pool_post_awaitable{file_pool()};
    auto result = [&]() -> std::expected<std::size_t, std::error_code>
    {
        ssize_t n = ::pread(static_cast<int>(f.native_handle()),
            buf.data, buf.size, static_cast<off_t>(offset));
        if (n < 0)
            return std::unexpected(last_error());
        return static_cast<std::size_t>(n);
    }();
    co_await post_awaitable{ctx};
    co_return result;
}

auto async_file_read(io_context& ctx, file& f, mutable_buffer buf,
    std::uint64_t offset, cancel_token& token)
    -> task<std::expected<std::size_t, std::error_code>>
{
    if (token.is_cancelled())
        co_return std::unexpected(make_error_code(errc::operation_aborted));
    co_await pool_post_awaitable{file_pool()};
    auto result = [&]() -> std::expected<std::size_t, std::error_code>
    {
        ssize_t n = ::pread(static_cast<int>(f.native_handle()),
            buf.data, buf.size, static_cast<off_t>(offset));
        if (n < 0)
            return std::unexpected(last_error());
        return static_cast<std::size_t>(n);
    }();
    co_await post_awaitable{ctx};
    if (token.is_cancelled())
        co_return std::unexpected(make_error_code(errc::operation_aborted));
    co_return result;
}

auto async_file_write(io_context& ctx, file& f, const_buffer buf,
    std::uint64_t offset)
    -> task<std::expected<std::size_t, std::error_code>>
{
    co_await pool_post_awaitable{file_pool()};
    auto result = [&]() -> std::expected<std::size_t, std::error_code>
    {
        ssize_t n = ::pwrite(static_cast<int>(f.native_handle()),
            buf.data, buf.size, static_cast<off_t>(offset));
        if (n < 0)
            return std::unexpected(last_error());
        return static_cast<std::size_t>(n);
    }();
    co_await post_awaitable{ctx};
    co_return result;
}

auto async_file_write(io_context& ctx, file& f, const_buffer buf,
    std::uint64_t offset, cancel_token& token)
    -> task<std::expected<std::size_t, std::error_code>>
{
    if (token.is_cancelled())
        co_return std::unexpected(make_error_code(errc::operation_aborted));
    co_await pool_post_awaitable{file_pool()};
    auto result = [&]() -> std::expected<std::size_t, std::error_code>
    {
        ssize_t n = ::pwrite(static_cast<int>(f.native_handle()),
            buf.data, buf.size, static_cast<off_t>(offset));
        if (n < 0)
            return std::unexpected(last_error());
        return static_cast<std::size_t>(n);
    }();
    co_await post_awaitable{ctx};
    if (token.is_cancelled())
        co_return std::unexpected(make_error_code(errc::operation_aborted));
    co_return result;
}

auto async_file_flush(io_context& ctx, file& f)
    -> task<std::expected<void, std::error_code>>
{
    co_await pool_post_awaitable{file_pool()};
    auto result = [&]() -> std::expected<void, std::error_code>
    {
        if (::fsync(static_cast<int>(f.native_handle())) != 0)
            return std::unexpected(last_error());
        return std::expected<void, std::error_code>{};
    }();
    co_await post_awaitable{ctx};
    co_return result;
}

auto async_file_flush(io_context& ctx, file& f, cancel_token& token)
    -> task<std::expected<void, std::error_code>>
{
    if (token.is_cancelled())
        co_return std::unexpected(make_error_code(errc::operation_aborted));

    auto result = co_await async_file_flush(ctx, f);
    if (token.is_cancelled())
        co_return std::unexpected(make_error_code(errc::operation_aborted));
    co_return result;
}

auto async_send_file(io_context& ctx, socket& sock, file& source,
    std::uint64_t offset, std::uint64_t byte_count)
    -> task<std::expected<std::uint64_t, std::error_code>>
{
    auto& epoll = static_cast<epoll_context&>(ctx);
    std::uint64_t transferred = 0;
    while (transferred < byte_count)
    {
        auto file_offset = static_cast<off_t>(offset + transferred);
        const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(
            byte_count - transferred,
            static_cast<std::uint64_t>(std::numeric_limits<ssize_t>::max())));
        const auto sent = ::sendfile(static_cast<int>(sock.native_handle()),
            static_cast<int>(source.native_handle()),
            &file_offset, count);
        if (sent > 0)
        {
            transferred += static_cast<std::uint64_t>(sent);
            continue;
        }
        if (sent == 0)
            break;
        if (errno == EINTR)
            continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
        {
            epoll_awaiter writable{
                epoll, static_cast<int>(sock.native_handle()), EPOLLOUT};
            co_await writable;
            if (writable.sync_error)
                co_return std::unexpected(writable.sync_error);
            continue;
        }
        co_return std::unexpected(last_error());
    }
    co_return transferred;
}

auto async_send_file(io_context& ctx, socket& sock, file& source,
    std::uint64_t offset, std::uint64_t byte_count,
    cancel_token& token)
    -> task<std::expected<std::uint64_t, std::error_code>>
{
    if (token.is_cancelled())
        co_return std::unexpected(make_error_code(errc::operation_aborted));

    auto& epoll = static_cast<epoll_context&>(ctx);
    std::uint64_t transferred = 0;
    while (transferred < byte_count)
    {
        auto file_offset = static_cast<off_t>(offset + transferred);
        const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(
            byte_count - transferred,
            static_cast<std::uint64_t>(std::numeric_limits<ssize_t>::max())));
        const auto sent = ::sendfile(static_cast<int>(sock.native_handle()),
            static_cast<int>(source.native_handle()),
            &file_offset, count);
        if (sent > 0)
        {
            transferred += static_cast<std::uint64_t>(sent);
            continue;
        }
        if (sent == 0)
            break;
        if (errno == EINTR)
            continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
        {
            epoll_cancel_awaiter writable{
                epoll, static_cast<int>(sock.native_handle()), EPOLLOUT,
                token};
            co_await writable;
            if (token.is_cancelled())
                co_return std::unexpected(
                    make_error_code(errc::operation_aborted));
            if (writable.sync_error)
                co_return std::unexpected(writable.sync_error);
            continue;
        }
        co_return std::unexpected(last_error());
    }
    co_return transferred;
}

// =============================================================================
// Async Serial Port Operations — epoll (serial fd supports epoll events)
// =============================================================================

auto async_serial_read(io_context& ctx, serial_port& port, mutable_buffer buf)
    -> task<std::expected<std::size_t, std::error_code>>
{
    auto& epoll = static_cast<epoll_context&>(ctx);

    epoll_awaiter aw{epoll, static_cast<int>(port.native_handle()), EPOLLIN};
    co_await aw;
    if (aw.sync_error)
        co_return std::unexpected(aw.sync_error);

    ssize_t n = ::read(static_cast<int>(port.native_handle()), buf.data, buf.size);
    if (n < 0)
        co_return std::unexpected(last_error());
    if (n == 0)
        co_return std::unexpected(make_error_code(errc::end_of_file));

    co_return static_cast<std::size_t>(n);
}

auto async_serial_read(io_context& ctx, serial_port& port, mutable_buffer buf,
    cancel_token& token)
    -> task<std::expected<std::size_t, std::error_code>>
{
    if (token.is_cancelled())
        co_return std::unexpected(make_error_code(errc::operation_aborted));

    auto& epoll = static_cast<epoll_context&>(ctx);

    epoll_cancel_awaiter aw{epoll, static_cast<int>(port.native_handle()),
        EPOLLIN, token};
    co_await aw;
    if (aw.sync_error)
        co_return std::unexpected(aw.sync_error);
    if (token.is_cancelled())
        co_return std::unexpected(make_error_code(errc::operation_aborted));

    ssize_t n = ::read(static_cast<int>(port.native_handle()), buf.data, buf.size);
    if (n < 0)
        co_return std::unexpected(last_error());
    if (n == 0)
        co_return std::unexpected(make_error_code(errc::end_of_file));

    co_return static_cast<std::size_t>(n);
}

auto async_serial_write(io_context& ctx, serial_port& port, const_buffer buf)
    -> task<std::expected<std::size_t, std::error_code>>
{
    auto& epoll = static_cast<epoll_context&>(ctx);

    epoll_awaiter aw{epoll, static_cast<int>(port.native_handle()), EPOLLOUT};
    co_await aw;
    if (aw.sync_error)
        co_return std::unexpected(aw.sync_error);

    ssize_t n = ::write(static_cast<int>(port.native_handle()), buf.data, buf.size);
    if (n < 0)
        co_return std::unexpected(last_error());

    co_return static_cast<std::size_t>(n);
}

auto async_serial_write(io_context& ctx, serial_port& port, const_buffer buf,
    cancel_token& token)
    -> task<std::expected<std::size_t, std::error_code>>
{
    if (token.is_cancelled())
        co_return std::unexpected(make_error_code(errc::operation_aborted));

    auto& epoll = static_cast<epoll_context&>(ctx);

    epoll_cancel_awaiter aw{epoll, static_cast<int>(port.native_handle()),
        EPOLLOUT, token};
    co_await aw;
    if (aw.sync_error)
        co_return std::unexpected(aw.sync_error);
    if (token.is_cancelled())
        co_return std::unexpected(make_error_code(errc::operation_aborted));

    ssize_t n = ::write(static_cast<int>(port.native_handle()), buf.data, buf.size);
    if (n < 0)
        co_return std::unexpected(last_error());

    co_return static_cast<std::size_t>(n);
}

// =============================================================================
// Async Timer — epoll (timerfd)
// =============================================================================

auto async_timer_wait(io_context& ctx,
    std::chrono::steady_clock::duration duration)
    -> task<std::expected<void, std::error_code>>
{
    auto& ep = static_cast<epoll_context&>(ctx);

    int tfd = ::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (tfd < 0)
        co_return std::unexpected(last_error());

    auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count();

    struct ::itimerspec its{};

    its.it_value.tv_sec = static_cast<time_t>(ns / 1000000000LL);
    its.it_value.tv_nsec = static_cast<long>(ns % 1000000000LL);
    if (its.it_value.tv_sec == 0 && its.it_value.tv_nsec == 0)
        its.it_value.tv_nsec = 1; // Minimum 1ns

    if (::timerfd_settime(tfd, 0, &its, nullptr) < 0)
    {
        auto ec = last_error();
        ::close(tfd);
        co_return std::unexpected(ec);
    }

    epoll_awaiter aw{ep, tfd, EPOLLIN};
    co_await aw;

    // Read timerfd to clear timer
    std::uint64_t exp = 0;
    ::read(tfd, &exp, sizeof(exp));
    ::close(tfd);

    if (aw.sync_error)
        co_return std::unexpected(aw.sync_error);

    co_return std::expected<void, std::error_code>{};
}

auto async_timer_wait(io_context& ctx,
    std::chrono::steady_clock::duration duration,
    cancel_token& token)
    -> task<std::expected<void, std::error_code>>
{
    if (token.is_cancelled())
        co_return std::unexpected(make_error_code(errc::operation_aborted));

    auto& ep = static_cast<epoll_context&>(ctx);

    int tfd = ::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (tfd < 0)
        co_return std::unexpected(last_error());

    auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count();

    struct ::itimerspec its{};

    its.it_value.tv_sec = static_cast<time_t>(ns / 1000000000LL);
    its.it_value.tv_nsec = static_cast<long>(ns % 1000000000LL);
    if (its.it_value.tv_sec == 0 && its.it_value.tv_nsec == 0)
        its.it_value.tv_nsec = 1;

    if (::timerfd_settime(tfd, 0, &its, nullptr) < 0)
    {
        auto ec = last_error();
        ::close(tfd);
        co_return std::unexpected(ec);
    }

    epoll_cancel_awaiter aw{ep, tfd, EPOLLIN, token};
    co_await aw;

    std::uint64_t exp = 0;
    ::read(tfd, &exp, sizeof(exp));
    ::close(tfd);

    if (aw.sync_error)
        co_return std::unexpected(aw.sync_error);
    if (token.is_cancelled())
        co_return std::unexpected(make_error_code(errc::operation_aborted));

    co_return std::expected<void, std::error_code>{};
}

// =============================================================================
// Async UDP I/O — epoll
// =============================================================================

auto async_recvfrom(io_context& ctx, socket& sock,
    mutable_buffer buf, endpoint& peer)
    -> task<std::expected<std::size_t, std::error_code>>
{
    auto& epoll = static_cast<epoll_context&>(ctx);

    epoll_awaiter aw{epoll, static_cast<int>(sock.native_handle()), EPOLLIN};
    co_await aw;
    if (aw.sync_error)
        co_return std::unexpected(aw.sync_error);

    ::sockaddr_storage from_addr{};
    ::socklen_t from_len = sizeof(from_addr);
    ssize_t n = ::recvfrom(static_cast<int>(sock.native_handle()),
        buf.data, buf.size, 0,
        reinterpret_cast<::sockaddr*>(&from_addr), &from_len);
    if (n < 0)
        co_return std::unexpected(last_error());

    peer = endpoint_from_sockaddr(from_addr);
    co_return static_cast<std::size_t>(n);
}

auto async_recvfrom(io_context& ctx, socket& sock,
    mutable_buffer buf, endpoint& peer,
    cancel_token& token)
    -> task<std::expected<std::size_t, std::error_code>>
{
    if (token.is_cancelled())
        co_return std::unexpected(make_error_code(errc::operation_aborted));

    auto& epoll = static_cast<epoll_context&>(ctx);

    epoll_cancel_awaiter aw{epoll, static_cast<int>(sock.native_handle()),
        EPOLLIN, token};
    co_await aw;
    if (aw.sync_error)
        co_return std::unexpected(aw.sync_error);
    if (token.is_cancelled())
        co_return std::unexpected(make_error_code(errc::operation_aborted));

    ::sockaddr_storage from_addr{};
    ::socklen_t from_len = sizeof(from_addr);
    ssize_t n = ::recvfrom(static_cast<int>(sock.native_handle()),
        buf.data, buf.size, 0,
        reinterpret_cast<::sockaddr*>(&from_addr), &from_len);
    if (n < 0)
        co_return std::unexpected(last_error());

    peer = endpoint_from_sockaddr(from_addr);
    co_return static_cast<std::size_t>(n);
}

auto async_sendto(io_context& ctx, socket& sock,
    const_buffer buf, const endpoint& peer)
    -> task<std::expected<std::size_t, std::error_code>>
{
    auto& epoll = static_cast<epoll_context&>(ctx);

    ::sockaddr_storage dest{};
    ::socklen_t dest_len = fill_sockaddr(peer, dest);
    // A writable readiness notification is advisory: another sender can fill
    // the UDP queue before this coroutine gets scheduled.  Retry only after a
    // fresh EPOLLOUT notification, never by spinning on EAGAIN.
    for (;;)
    {
        epoll_awaiter aw{epoll, static_cast<int>(sock.native_handle()), EPOLLOUT};
        co_await aw;
        if (aw.sync_error)
            co_return std::unexpected(aw.sync_error);
        const ssize_t n = ::sendto(static_cast<int>(sock.native_handle()),
            buf.data, buf.size, MSG_NOSIGNAL,
            reinterpret_cast<const ::sockaddr*>(&dest), dest_len);
        if (n >= 0)
            co_return static_cast<std::size_t>(n);
        if (errno != EAGAIN && errno != EWOULDBLOCK)
            co_return std::unexpected(last_error());
    }
}

auto async_sendto(io_context& ctx, socket& sock,
    const_buffer buf, const endpoint& peer,
    cancel_token& token)
    -> task<std::expected<std::size_t, std::error_code>>
{
    if (token.is_cancelled())
        co_return std::unexpected(make_error_code(errc::operation_aborted));

    auto& epoll = static_cast<epoll_context&>(ctx);

    ::sockaddr_storage dest{};
    ::socklen_t dest_len = fill_sockaddr(peer, dest);
    for (;;)
    {
        epoll_cancel_awaiter aw{epoll, static_cast<int>(sock.native_handle()),
            EPOLLOUT, token};
        co_await aw;
        if (aw.sync_error)
            co_return std::unexpected(aw.sync_error);
        if (token.is_cancelled())
            co_return std::unexpected(make_error_code(errc::operation_aborted));
        const ssize_t n = ::sendto(static_cast<int>(sock.native_handle()),
            buf.data, buf.size, MSG_NOSIGNAL,
            reinterpret_cast<const ::sockaddr*>(&dest), dest_len);
        if (n >= 0)
            co_return static_cast<std::size_t>(n);
        if (errno != EAGAIN && errno != EWOULDBLOCK)
            co_return std::unexpected(last_error());
    }
}

auto async_recvfrom_batch(io_context& ctx, socket& sock,
    std::size_t max_datagrams, std::size_t max_datagram_size)
    -> task<std::expected<std::vector<udp_received_datagram>, std::error_code>>
{
    if (max_datagrams == 0U || max_datagram_size == 0U)
        co_return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    std::vector<udp_received_datagram> result;
    result.reserve(max_datagrams);
    udp_received_datagram first{udp_datagram_buffer{max_datagram_size}, {}};
    auto received = co_await async_recvfrom(ctx, sock,
        mutable_buffer{first.bytes.data(), first.bytes.size()}, first.peer);
    if (!received)
        co_return std::unexpected(received.error());
    first.bytes.resize(*received);
    result.push_back(std::move(first));
    while (result.size() < max_datagrams)
    {
        udp_received_datagram next{udp_datagram_buffer{max_datagram_size}, {}};
        ::sockaddr_storage sender{};
        ::socklen_t sender_length = sizeof(sender);
        const auto count = ::recvfrom(static_cast<int>(sock.native_handle()), next.bytes.data(),
            next.bytes.size(), MSG_DONTWAIT, reinterpret_cast<::sockaddr*>(&sender), &sender_length);
        if (count < 0)
        {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                break;
            co_return std::unexpected(last_error());
        }
        next.bytes.resize(static_cast<std::size_t>(count));
        next.peer = endpoint_from_sockaddr(sender);
        result.push_back(std::move(next));
    }
    co_return result;
}

auto async_sendto_batch(io_context& ctx, socket& sock,
    std::span<const udp_send_datagram> datagrams)
    -> task<std::expected<std::size_t, std::error_code>>
{
    std::size_t submitted{};
    for (const auto& datagram : datagrams)
    {
        auto sent = co_await async_sendto(ctx, sock, datagram.bytes, datagram.peer);
        if (!sent)
        {
            if (submitted != 0U)
                co_return submitted;
            co_return std::unexpected(sent.error());
        }
        ++submitted;
    }
    co_return submitted;
}

auto async_recvfrom_batch(io_context& ctx, socket& sock,
    std::size_t max_datagrams, std::size_t max_datagram_size, cancel_token& token)
    -> task<std::expected<std::vector<udp_received_datagram>, std::error_code>>
{
    if (token.is_cancelled())
        co_return std::unexpected(make_error_code(errc::operation_aborted));
    if (max_datagrams == 0U || max_datagram_size == 0U)
        co_return std::unexpected(std::make_error_code(std::errc::invalid_argument));

    std::vector<udp_received_datagram> result;
    result.reserve(max_datagrams);
    udp_received_datagram first{udp_datagram_buffer{max_datagram_size}, {}};
    auto received = co_await async_recvfrom(ctx, sock,
        mutable_buffer{first.bytes.data(), first.bytes.size()}, first.peer, token);
    if (!received)
        co_return std::unexpected(received.error());
    first.bytes.resize(*received);
    result.push_back(std::move(first));

    while (result.size() < max_datagrams && !token.is_cancelled())
    {
        udp_received_datagram next{udp_datagram_buffer{max_datagram_size}, {}};
        ::sockaddr_storage sender{};
        ::socklen_t sender_length = sizeof(sender);
        const auto count = ::recvfrom(static_cast<int>(sock.native_handle()), next.bytes.data(),
            next.bytes.size(), MSG_DONTWAIT, reinterpret_cast<::sockaddr*>(&sender), &sender_length);
        if (count < 0)
        {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                break;
            co_return std::unexpected(last_error());
        }
        next.bytes.resize(static_cast<std::size_t>(count));
        next.peer = endpoint_from_sockaddr(sender);
        result.push_back(std::move(next));
    }
    co_return result;
}

auto async_sendto_batch(io_context& ctx, socket& sock,
    std::span<const udp_send_datagram> datagrams, cancel_token& token)
    -> task<std::expected<std::size_t, std::error_code>>
{
    std::size_t submitted{};
    for (const auto& datagram : datagrams)
    {
        if (token.is_cancelled())
        {
            if (submitted != 0U)
                co_return submitted;
            co_return std::unexpected(make_error_code(errc::operation_aborted));
        }
        auto sent = co_await async_sendto(ctx, sock, datagram.bytes, datagram.peer, token);
        if (!sent)
        {
            if (submitted != 0U)
                co_return submitted;
            co_return std::unexpected(sent.error());
        }
        ++submitted;
    }
    co_return submitted;
}

#endif // CNETMOD_HAS_EPOLL && !CNETMOD_HAS_IO_URING

} // namespace cnetmod
