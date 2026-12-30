#pragma once

// Explicit backend selection in regression runs must never fall back to
// another reactor. Linux builds select the matching executor at compile time.
#if defined(CNETMOD_HAS_EPOLL) && !defined(CNETMOD_HAS_IO_URING)
import cnetmod.io.platform.epoll;
#endif
#ifdef CNETMOD_HAS_IO_URING
import cnetmod.io.platform.io_uring;
#endif
#ifdef CNETMOD_PLATFORM_WINDOWS
import cnetmod.io.platform.iocp;
#elif defined(CNETMOD_HAS_KQUEUE)
import cnetmod.io.platform.kqueue;
#endif

static auto test_context(std::string_view backend) -> std::unique_ptr<cnetmod::io_context> {
#if defined(CNETMOD_HAS_EPOLL) && !defined(CNETMOD_HAS_IO_URING)
  if (backend == "epoll") return std::make_unique<cnetmod::epoll_context>();
#endif
#ifdef CNETMOD_HAS_IO_URING
  if (backend == "io_uring") return std::make_unique<cnetmod::io_uring_context>();
#endif
#ifdef CNETMOD_PLATFORM_WINDOWS
  if (backend == "iocp") return std::make_unique<cnetmod::iocp_context>();
#elif defined(CNETMOD_HAS_KQUEUE)
  if (backend == "kqueue") return std::make_unique<cnetmod::kqueue_context>();
#endif
  return backend.empty() ? cnetmod::make_io_context() : nullptr;
}
