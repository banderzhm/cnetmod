module;

#include <cnetmod/config.hpp>

module cnetmod.io.io_context;

#ifdef CNETMOD_PLATFORM_WINDOWS
import cnetmod.io.platform.iocp;
#elif defined(CNETMOD_HAS_IO_URING)
import cnetmod.io.platform.io_uring;
#ifdef CNETMOD_HAS_EPOLL
import cnetmod.io.platform.epoll;
#endif
#elif defined(CNETMOD_HAS_EPOLL)
import cnetmod.io.platform.epoll;
#elif defined(CNETMOD_HAS_KQUEUE)
import cnetmod.io.platform.kqueue;
#endif

import std;

namespace cnetmod {

auto make_io_context() -> std::unique_ptr<io_context>
{
#ifdef CNETMOD_PLATFORM_WINDOWS
    return std::make_unique<iocp_context>();
#elif defined(CNETMOD_HAS_IO_URING)
#ifdef CNETMOD_HAS_EPOLL
    try
    {
        return std::make_unique<io_uring_context>();
    }
    catch (const std::exception&)
    {
        return std::make_unique<epoll_context>();
    }
#else
    return std::make_unique<io_uring_context>();
#endif
#elif defined(CNETMOD_HAS_EPOLL)
    return std::make_unique<epoll_context>();
#elif defined(CNETMOD_HAS_KQUEUE)
    return std::make_unique<kqueue_context>();
#else
    throw std::runtime_error("make_io_context: platform not implemented");
#endif
}

auto make_io_context(io_context_options options) -> std::unique_ptr<io_context>
{
    if (options.queue_depth < 2 || options.queue_depth > 32768 ||
        options.sqpoll_idle_ms == 0 || options.sqpoll_idle_ms > 60000)
        throw std::invalid_argument("invalid io_context queue depth or SQPOLL idle time");
#ifdef CNETMOD_HAS_IO_URING
#ifdef CNETMOD_HAS_EPOLL
    try
    {
        return std::make_unique<io_uring_context>(options);
    }
    catch (const std::exception&)
    {
        if (options.sqpoll)
            throw;
        return std::make_unique<epoll_context>();
    }
#else
    return std::make_unique<io_uring_context>(options);
#endif
#else
    if (options.sqpoll)
        throw std::invalid_argument("SQPOLL requires the io_uring backend");
    return make_io_context();
#endif
}

} // namespace cnetmod
