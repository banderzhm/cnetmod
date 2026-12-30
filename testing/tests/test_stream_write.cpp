#include <cnetmod/config.hpp>
#ifdef CNETMOD_PLATFORM_LINUX
#include <sys/socket.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#if defined(CNETMOD_HAS_IO_URING) && defined(CNETMOD_HAS_IO_URING_BUFFER_RING)
#include <liburing.h>
#endif
#endif

import std;
import cnetmod.core.net_init;
import cnetmod.core.log;
import cnetmod.core.socket;
import cnetmod.core.buffer;
import cnetmod.core.error;
import cnetmod.coro.task;
import cnetmod.coro.spawn;
import cnetmod.coro.cancel;
import cnetmod.coro.timer;
import cnetmod.io.io_context;
import cnetmod.executor.async_op;
import cnetmod.executor.pool;
import cnetmod.coro.wait_group;
#ifdef CNETMOD_HAS_IO_URING
import cnetmod.io.platform.io_uring;
#endif
#if defined(CNETMOD_HAS_IO_URING) && defined(CNETMOD_HAS_IO_URING_BUFFER_RING) && defined(IORING_RECV_MULTISHOT)
import cnetmod.io.platform.io_uring_recv_service;
import cnetmod.io.platform.io_uring_multishot_recv;
#endif

namespace {
std::size_t dispatch_failures{};

void observe_dispatch_failure(std::exception_ptr error)
{
    if (error)
        ++dispatch_failures;
}

auto mark_started(bool& started) -> cnetmod::task<void>
{
    started = true;
    co_return;
}

auto fail_dispatched() -> cnetmod::task<void>
{
    throw std::runtime_error("expected dispatch failure");
    co_return;
}

void require(bool value, std::string_view message)
{
    if (!value)
        throw std::runtime_error(std::string(message));
}

#ifdef CNETMOD_PLATFORM_LINUX
auto check_worker_processor(unsigned expected, bool& valid,
    cnetmod::async_wait_group& completed) -> cnetmod::task<void>
{
    cpu_set_t actual;
    CPU_ZERO(&actual);
    valid = ::pthread_getaffinity_np(::pthread_self(), sizeof(actual), &actual) == 0 &&
        CPU_COUNT(&actual) == 1 && CPU_ISSET(expected, &actual);
    completed.done();
    co_return;
}

void check_auto_affinity()
{
    cpu_set_t original;
    require(::pthread_getaffinity_np(::pthread_self(), sizeof(original), &original) == 0,
        "query eligible processors");
    std::vector<unsigned> eligible;
    for (unsigned i = 0; i < CPU_SETSIZE; ++i)
        if (CPU_ISSET(i, &original))
            eligible.push_back(i);
    require(!eligible.empty(), "eligible processor list");
    struct restore_affinity
    {
        cpu_set_t original;
        ~restore_affinity() { (void)::pthread_setaffinity_np(::pthread_self(), sizeof(original), &original); }
    } restore{original};
    cpu_set_t sparse;
    CPU_ZERO(&sparse);
    CPU_SET(eligible.front(), &sparse);
    CPU_SET(eligible.back(), &sparse);
    require(::pthread_setaffinity_np(::pthread_self(), sizeof(sparse), &sparse) == 0,
        "select sparse eligible processors");
    cnetmod::server_context context(2, 1, {.enabled = true, .auto_assign_workers = true});
    std::array<bool, 2> valid{};
    cnetmod::async_wait_group completed;
    completed.add(2);
    const auto work = [&]() -> cnetmod::task<void>
    {
        auto workers = context.worker_ios();
        cnetmod::spawn(*workers[0], check_worker_processor(eligible.front(), valid[0], completed));
        cnetmod::spawn(*workers[1], check_worker_processor(eligible.back(), valid[1], completed));
        co_await completed.wait();
        context.stop();
    };
    cnetmod::spawn(context.accept_io(), work());
    context.run();
    require(valid[0] && valid[1], "automatic affinity honors sparse calling-thread mask");
}

auto pair() -> std::array<cnetmod::socket, 2>
{
    int descriptors[2];
    require(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC,
        0, descriptors) == 0, "socketpair");
    const int size = 4096;
    require(::setsockopt(descriptors[0], SOL_SOCKET, SO_SNDBUF, &size, sizeof(size)) == 0,
        "bounded send buffer");
    return {cnetmod::socket::from_native(descriptors[0]),
        cnetmod::socket::from_native(descriptors[1])};
}

#if defined(CNETMOD_HAS_EPOLL) && !defined(CNETMOD_HAS_IO_URING)
auto check_stream_reads(cnetmod::io_context& io) -> cnetmod::task<void>
{
    using namespace cnetmod;
    auto sockets = pair();
    std::array<std::byte, 8> data{};
    const int peer = sockets[1].native_handle();
    require(::send(peer, "abc", 3, MSG_NOSIGNAL) == 3, "seed readable bytes");
    cancel_token cancelled;
    cancelled.cancel();
    const auto rejected = co_await async_read(io, sockets[0], buffer(data), cancelled);
    require(!rejected && rejected.error() == make_error_code(errc::operation_aborted),
        "pre-cancelled read leaves queued bytes untouched");

    cancel_token live;
    const auto first = co_await async_read(io, sockets[0], buffer(data), live);
    require(first && *first == 3 && std::memcmp(data.data(), "abc", 3) == 0,
        "short read preserves queued bytes");

    // Leave one read suspended and ensure neither a competing read nor a
    // simultaneous write can steal its readiness or its cancellation.
    cancel_token pending;
    bool retired = false;
    bool aborted = false;
    const auto reader = [&]() -> task<void>
    {
        const auto result = co_await async_read(io, sockets[0], buffer(data), pending);
        aborted = !result && result.error() == make_error_code(errc::operation_aborted);
        retired = true;
    };
    dispatch_guarded<observe_dispatch_failure>(io, reader());
    std::array<std::byte, 1> scratch{};
    const auto duplicate = co_await async_read(io, sockets[0], buffer(scratch));
    require(!duplicate && duplicate.error() == make_error_code(errc::operation_in_progress),
        "overlapping read does not replace first waiter");
    const auto sent = co_await async_write(io, sockets[0], const_buffer{"x", 1}, live);
    char byte{};
    require(sent && *sent == 1 && ::recv(peer, &byte, 1, MSG_DONTWAIT) == 1 && byte == 'x',
        "full-duplex write while read is pending");
    pending.cancel();
    while (!retired)
        (void)co_await async_sleep(io, std::chrono::milliseconds{1});
    require(aborted, "pending read cancellation");

    require(::send(peer, "z", 1, MSG_NOSIGNAL) == 1, "seed after cancellation");
    sockets[1].close();
    const auto last = co_await async_read(io, sockets[0], buffer(data));
    require(last && *last == 1 && data[0] == std::byte{'z'}, "read after cancellation");
    const auto eof = co_await async_read(io, sockets[0], buffer(data));
    require(!eof && eof.error() == make_error_code(errc::end_of_file), "EOF after drain");

    auto ready = pair();
    std::array<std::byte, 128> seed{};
    require(::send(ready[1].native_handle(), seed.data(), seed.size(), MSG_NOSIGNAL) ==
        static_cast<ssize_t>(seed.size()), "seed continuous reads");
    bool progressed = false;
    spawn_guarded<observe_dispatch_failure>(io, mark_started(progressed));
    for (std::size_t i = 0; i < seed.size(); ++i)
    {
        auto n = co_await async_read(io, ready[0], buffer(scratch));
        require(n && *n == 1, "continuous ready read");
    }
    require(progressed, "continuous ready reads yield to another task");

    progressed = false;
    spawn_guarded<observe_dispatch_failure>(io, mark_started(progressed));
    for (std::size_t i = 0; i < seed.size(); ++i)
    {
        auto n = co_await async_write(io, ready[0], const_buffer{"y", 1});
        require(n && *n == 1, "continuous ready write");
        require(::recv(ready[1].native_handle(), &byte, 1, MSG_DONTWAIT) == 1 && byte == 'y',
            "continuous writes preserve data");
    }
    require(progressed, "continuous ready writes yield to another task");
}

#endif

auto run(cnetmod::io_context& io) -> cnetmod::task<void>
{
#ifdef CNETMOD_HAS_IO_URING
    if (auto* uring = dynamic_cast<cnetmod::io_uring_context*>(&io))
    {
        const auto invalid_flush = uring->flush(0);
        require(!invalid_flush &&
                invalid_flush.error() ==
                    std::make_error_code(std::errc::invalid_argument),
            "zero io_uring submission threshold is rejected");
    }
#endif
    bool immediate = false;
    cnetmod::dispatch_guarded<observe_dispatch_failure>(io, mark_started(immediate));
    require(immediate, "owner dispatch starts inline");
    cnetmod::dispatch_guarded<observe_dispatch_failure>(io, fail_dispatched());
    require(dispatch_failures == 1, "dispatch observes exceptions once");
    bool deferred = false;
    cnetmod::spawn_guarded<observe_dispatch_failure>(io, mark_started(deferred));
    require(!deferred, "spawn retains deferred ordering");
    while (!deferred)
        (void)co_await cnetmod::async_sleep(io, std::chrono::milliseconds{1});
#if defined(CNETMOD_HAS_EPOLL) && !defined(CNETMOD_HAS_IO_URING)
    co_await check_stream_reads(io);
#endif
    auto sockets = pair();
    const std::string byte = "x";
    cnetmod::cancel_token cancelled;
    cancelled.cancel();
    auto rejected = co_await cnetmod::async_write(io, sockets[0],
        cnetmod::const_buffer{byte.data(), byte.size()}, cancelled);
    require(!rejected && rejected.error() == cnetmod::make_error_code(cnetmod::errc::operation_aborted),
        "pre-cancelled write");
    char probe;
    require(::recv(sockets[1].native_handle(), &probe, 1, MSG_DONTWAIT) < 0 &&
        (errno == EAGAIN || errno == EWOULDBLOCK), "cancelled write sent no bytes");

    std::vector<std::byte> payload(2 * 1024 * 1024);
    for (std::size_t i = 0; i < payload.size(); ++i)
        payload[i] = static_cast<std::byte>(i % 251);
    auto first = co_await cnetmod::async_write(io, sockets[0],
        cnetmod::const_buffer{payload.data(), payload.size()});
    require(first && *first > 0 && *first < payload.size(), "partial send is reported");

    bool reader_done = false;
    std::exception_ptr reader_error;
    const auto read_all = [&]() -> cnetmod::task<void>
    {
        try
        {
            std::array<std::byte, 16384> chunk;
            std::size_t total = 0;
            while (total < payload.size())
            {
                const auto read = co_await cnetmod::async_read(io, sockets[1], cnetmod::buffer(chunk));
                require(read && *read > 0, "read after backpressure");
                require(std::equal(chunk.begin(), chunk.begin() + *read, payload.begin() + total),
                    "partial sends preserve exact byte order");
                total += *read;
            }
        }
        catch (...)
        {
            reader_error = std::current_exception();
        }
        reader_done = true;
    };
    cnetmod::spawn(io, read_all());
    const auto rest = co_await cnetmod::async_write_all(io, sockets[0],
        cnetmod::const_buffer{payload.data() + *first, payload.size() - *first});
    require(static_cast<bool>(rest), "backpressured write_all completes");
    while (!reader_done)
        (void)co_await cnetmod::async_sleep(io, std::chrono::milliseconds{1});
    if (reader_error)
        std::rethrow_exception(reader_error);

    auto low_latency_sockets = pair();
    constexpr std::string_view low_latency_payload{"low-latency-write"};
    const auto low_latency_write = co_await cnetmod::async_write_all(io,
        low_latency_sockets[0],
        cnetmod::const_buffer{low_latency_payload.data(), low_latency_payload.size()},
        cnetmod::write_submission::low_latency);
    require(static_cast<bool>(low_latency_write), "low-latency write_all completes");
    std::array<char, low_latency_payload.size()> low_latency_received{};
    require(::recv(low_latency_sockets[1].native_handle(),
                low_latency_received.data(), low_latency_received.size(), 0) ==
            static_cast<ssize_t>(low_latency_received.size()),
        "low-latency write_all sends the complete payload");
    require(std::string_view{low_latency_received.data(), low_latency_received.size()} ==
            low_latency_payload,
        "low-latency write_all preserves payload bytes");

    // Force a pending write without a reader, then cancel after suspension.
    auto stalled = pair();
    const std::array<std::byte, 4096> fill{};
    while (::send(stalled[0].native_handle(), fill.data(), fill.size(), MSG_DONTWAIT | MSG_NOSIGNAL) > 0) {}
    cnetmod::cancel_token pending;
    bool timer_done = false;
    const auto cancel_later = [&]() -> cnetmod::task<void>
    {
        (void)co_await cnetmod::async_sleep(io, std::chrono::milliseconds{5});
        pending.cancel();
        timer_done = true;
    };
    cnetmod::spawn(io, cancel_later());
    const auto interrupted = co_await cnetmod::async_write(io, stalled[0],
        cnetmod::const_buffer{byte.data(), byte.size()}, pending);
    require(!interrupted && interrupted.error() == cnetmod::make_error_code(cnetmod::errc::operation_aborted),
        "pending write cancellation");
    require(timer_done, "cancellation timer retired");
    sockets[1].close();
    const auto broken = co_await cnetmod::async_write(io, sockets[0],
        cnetmod::const_buffer{byte.data(), byte.size()});
    require(!broken, "closed peer reports an error without SIGPIPE");
#if defined(CNETMOD_HAS_IO_URING) && defined(CNETMOD_HAS_IO_URING_BUFFER_RING) && defined(IORING_RECV_MULTISHOT)
    // A full SQ must delay cancellation without releasing a live receiver.
    {
        auto pressure = pair();
        auto& uring = static_cast<cnetmod::io_uring_context&>(io);
        cnetmod::io_uring_recv_service pressure_service(uring, 62001, 4096, 2);
        for (int round = 0; round < 8; ++round)
        {
            auto pending_receiver = pressure_service.make_receiver(pressure[0]);
            // Construct while inactive, await after starting: stop remains lazy.
            auto stop = pending_receiver->async_stop();
            require(::send(pressure[1].native_handle(), "x", 1, MSG_NOSIGNAL) == 1,
                "seed active receiver before SQ saturation");
            {
                auto message = co_await pending_receiver->async_next();
                require(message && message->size() == 1, "active receiver seed data");
            }
            unsigned filled{};
            while (auto* sqe = uring.get_sqe())
            {
                ::io_uring_prep_nop(sqe);
                ::io_uring_sqe_set_data(sqe, nullptr);
                ++filled;
            }
            require(filled > 0 && ::io_uring_sq_space_left(uring.native_ring()) == 0,
                "SQ deterministically full before cancellation");
            if ((uring.native_ring()->flags & IORING_SETUP_SQPOLL) != 0)
            {
                auto* queued = uring.prepare_sqe();
                require(queued != nullptr,
                    "SQPOLL pressure waits for published SQ capacity");
                ::io_uring_prep_nop(queued);
                ::io_uring_sqe_set_data(queued, nullptr);
            }
            const auto stopped = co_await std::move(stop);
            if (!stopped)
            {
                // Safely retire the old implementation before reporting failure.
                require(static_cast<bool>(uring.submit()), "release saturated SQ");
                require(static_cast<bool>(co_await pending_receiver->async_stop()),
                    "cleanup receiver after failed saturated stop");
            }
            require(static_cast<bool>(stopped),
                "receiver stop retains cancellation while SQ is full");
            pending_receiver.reset();
        }
    }
    // EOF resumes the owner from inside the terminal completion callback.
    // Destroying the joined receiver here must not leave callback member reads.
    auto ending = pair();
    cnetmod::io_uring_recv_service service(
        static_cast<cnetmod::io_uring_context&>(io), 62000, 4096, 2);
    auto receiver = service.make_receiver(ending[0]);
    require(::send(ending[1].native_handle(), "hello", 5, MSG_NOSIGNAL) == 5,
        "multishot terminal probe send");
    ending[1].close();
    {
        auto message = co_await receiver->async_next();
        require(message && message->size() == 5, "multishot terminal probe data");
    }
    auto eof = co_await receiver->async_next();
    require(eof && eof->size() == 0, "multishot terminal probe EOF");
    require(static_cast<bool>(co_await receiver->async_stop()), "join terminal receiver");
    receiver.reset();
#endif
}
#endif
}

#ifdef CNETMOD_HAS_IO_URING
namespace {
struct post_chain_state
{
    cnetmod::io_context& context;
    unsigned completed{};
    bool posting{};
    bool timer_done{};
};

void continue_post_chain(void* argument)
{
    auto& state = *static_cast<post_chain_state*>(argument);
    require(!state.posting, "owner post must remain deferred");
    if (++state.completed == 2000)
    {
        state.context.stop();
        return;
    }
    state.posting = true;
    state.context.post(continue_post_chain, &state);
    state.posting = false;
}

void keep_posting_until_timer(void* argument)
{
    auto& state = *static_cast<post_chain_state*>(argument);
    ++state.completed;
    if (state.timer_done)
        state.context.stop();
    else
        state.context.post(keep_posting_until_timer, &state);
}

void check_owner_post_progress()
{
    auto context = cnetmod::make_io_context();
    post_chain_state state{*context};
    context->post(continue_post_chain, &state);
    context->run();
    require(state.completed == 2000, "owner post chain must make progress without socket activity");

    context->restart();
    state.completed = 0;
    auto timer = [&]() -> cnetmod::task<void>
    {
        co_await cnetmod::async_sleep(*context, std::chrono::milliseconds{5});
        state.timer_done = true;
    };
    logger::info{"checking timer progress while owner posts remain queued"};
    cnetmod::spawn(*context, timer());
    context->post(keep_posting_until_timer, &state);
    context->run();
    require(state.timer_done && state.completed > 0, "posted work must not starve deferred timer completions");

    context->restart();
    state.completed = 1999;
    std::jthread producer{[&]
        {
            std::this_thread::sleep_for(std::chrono::milliseconds{10});
            context->post(continue_post_chain, &state);
        }};
    context->run();
    require(state.completed == 2000, "foreign post must wake a blocked event loop");
}
} // namespace
#endif

auto main() -> int
{
    cnetmod::net_init net;
    int result = 0;
#ifdef CNETMOD_PLATFORM_LINUX
    try
    {
        check_auto_affinity();
#ifdef CNETMOD_HAS_IO_URING
        check_owner_post_progress();
#endif
    }
    catch (const std::exception& error)
    {
        logger::error{"{}", error.what()};
        logger::shutdown();
        return 1;
    }
    auto io = cnetmod::make_io_context();
    bool outside_started = false;
    cnetmod::dispatch_guarded<observe_dispatch_failure>(*io, mark_started(outside_started));
    require(!outside_started, "foreign dispatch remains queued");
    const auto work = [&]() -> cnetmod::task<void>
    {
        try
        {
            co_await run(*io);
            logger::info{"stream partial writes, backpressure, cancellation and closed peer passed"};
        }
        catch (const std::exception& error)
        {
            logger::error{"{}", error.what()};
            result = 1;
        }
        io->stop();
    };
    cnetmod::spawn(*io, work());
    io->run();
#endif
    logger::shutdown();
    return result;
}
