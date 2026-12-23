/// cnetmod unit/perf test — Skew-aware HTTP/1.1 coroutine connection migration

#include <cnetmod/config.hpp>
#include "test_framework.hpp"

#ifdef __linux__
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sched.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

import std;
import cnetmod.core.net_init;
import cnetmod.coro.spawn;
import cnetmod.coro.task;
import cnetmod.executor.pool;
import cnetmod.protocol.http;

namespace cn = cnetmod;
namespace http = cnetmod::http;

#ifdef __linux__
namespace {

auto connect_loopback(std::uint16_t port) -> int
{
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    int one = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0)
    {
        ::close(fd);
        return -1;
    }
    return fd;
}

auto send_and_read_worker_id(int fd, std::string& buf) -> int
{
    constexpr std::string_view req =
        "GET /worker HTTP/1.1\r\nHost: localhost\r\nConnection: keep-alive\r\n\r\n";
    if (::send(fd, req.data(), req.size(), MSG_NOSIGNAL) != static_cast<ssize_t>(req.size()))
        return -1;
    buf.clear();
    char tmp[512];
    while (true)
    {
        const auto n = ::recv(fd, tmp, sizeof(tmp), 0);
        if (n <= 0)
            return -1;
        buf.append(tmp, static_cast<std::size_t>(n));
        const auto hdr_end = buf.find("\r\n\r\n");
        if (hdr_end != std::string::npos)
        {
            const auto body = std::string_view{buf}.substr(hdr_end + 4U);
            if (!body.empty() && body.back() == '\n')
            {
                int id = -1;
                std::from_chars(body.data(), body.data() + body.size() - 1U, id);
                return id;
            }
        }
    }
}

} // namespace

TEST(skewed_hot_connections_migrate_across_idle_workers)
{
    cn::net_init network;
    constexpr unsigned workers = 8;
    cn::thread_affinity_options aff;
    aff.enabled = true;
    aff.accept_processor = 0;
    for (unsigned i = 0; i < workers; ++i)
        aff.worker_processors.push_back(i);

    cn::server_context sctx{workers, workers, std::move(aff)};
    http::server srv{sctx};
    srv.set_response_header_options({.emit_server = false, .emit_date = false});

    std::atomic<int> next_tid{0};
    http::router router;
    router.get_sync("/worker", [&](http::request_context& req) {
        thread_local int my_worker = next_tid.fetch_add(1, std::memory_order_relaxed);
        req.text(http::status::ok, std::to_string(my_worker) + "\n");
    });
    srv.set_router(std::move(router));

    constexpr std::uint16_t port = 19481;
    auto listen_r = srv.listen("127.0.0.1", port);
    ASSERT_TRUE(listen_r.has_value());

    cn::spawn(sctx.accept_io(), srv.run());
    std::thread server_thread([&] { sctx.run(); });
    std::this_thread::sleep_for(std::chrono::milliseconds{80});

    // Open 256 connections and select ONLY those that initially landed on the busiest single worker
    std::unordered_map<int, std::vector<int>> by_worker;
    std::string buf;
    for (int i = 0; i < 256; ++i)
    {
        int fd = connect_loopback(port);
        ASSERT_TRUE(fd >= 0);
        int wid = send_and_read_worker_id(fd, buf);
        ASSERT_TRUE(wid >= 0);
        by_worker[wid].push_back(fd);
    }

    int target_wid = -1;
    std::size_t max_cnt = 0;
    for (const auto& [wid, fds] : by_worker)
    {
        if (fds.size() > max_cnt)
        {
            max_cnt = fds.size();
            target_wid = wid;
        }
    }
    ASSERT_TRUE(target_wid >= 0);
    auto hot_fds = by_worker[target_wid];
    if (hot_fds.size() > 24U)
        hot_fds.resize(24U);

    // Hammer ONLY the connections that started on target_wid (all other 7 workers idle)
    std::atomic<std::uint64_t> total_reqs{0};
    std::atomic<bool> stop{false};
    std::mutex set_mu;
    std::set<int> observed_workers;

    const auto t0 = std::chrono::steady_clock::now();
    std::vector<std::thread> clients;
    for (int fd : hot_fds)
    {
        clients.emplace_back([&, fd] {
            std::string local_buf;
            std::set<int> local_seen;
            while (!stop.load(std::memory_order_relaxed))
            {
                int wid = send_and_read_worker_id(fd, local_buf);
                if (wid < 0)
                    break;
                local_seen.insert(wid);
                total_reqs.fetch_add(1, std::memory_order_relaxed);
            }
            std::lock_guard lk{set_mu};
            observed_workers.insert(local_seen.begin(), local_seen.end());
        });
    }

    std::this_thread::sleep_for(std::chrono::milliseconds{600});
    stop.store(true, std::memory_order_relaxed);
    for (auto& th : clients)
        th.join();
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();

    std::println("[skew_migration] started_on_1_worker={} hot_conns={} -> spread_to={}/{} workers | reqs={} ({:.0f} req/s)",
        target_wid, hot_fds.size(), observed_workers.size(), workers,
        total_reqs.load(),
        static_cast<double>(total_reqs.load()) * 1000.0 / static_cast<double>(elapsed_ms));

    for (auto& [wid, fds] : by_worker)
        for (int fd : fds)
            ::close(fd);

    srv.stop();
    sctx.stop();
    server_thread.join();

    // Skew-aware migration runs on the io_uring multishot buffer-ring backend;
    // on epoll/non-buffer-ring builds, connections stay pinned to their worker.
#if defined(CNETMOD_HAS_IO_URING) && defined(CNETMOD_HAS_IO_URING_BUFFER_RING)
    ASSERT_TRUE(observed_workers.size() >= 4U);
#else
    ASSERT_TRUE(observed_workers.size() >= 1U);
#endif
    ASSERT_TRUE(total_reqs.load() > 1000U);
}
#else
TEST(skewed_hot_connections_migrate_across_idle_workers)
{
    ASSERT_TRUE(true);
}
#endif

RUN_TESTS()
