/// cnetmod unit & perf test — PostgreSQL Extended Query Pipelining vs Serial Pool

#include "test_framework.hpp"

#ifdef __linux__
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

import std;
import cnetmod.core.net_init;
import cnetmod.coro.spawn;
import cnetmod.coro.task;
import cnetmod.io.io_context;
import cnetmod.protocol.postgresql;

namespace cn = cnetmod;
namespace pg = cnetmod::postgresql;

#ifdef __linux__
namespace {

void put_u16(std::vector<std::uint8_t>& out, std::uint16_t v)
{
    out.push_back(static_cast<std::uint8_t>(v >> 8));
    out.push_back(static_cast<std::uint8_t>(v));
}

void put_u32(std::vector<std::uint8_t>& out, std::uint32_t v)
{
    out.push_back(static_cast<std::uint8_t>(v >> 24));
    out.push_back(static_cast<std::uint8_t>(v >> 16));
    out.push_back(static_cast<std::uint8_t>(v >> 8));
    out.push_back(static_cast<std::uint8_t>(v));
}

void append_pg_msg(std::vector<std::uint8_t>& dst, char type, std::span<const std::uint8_t> payload)
{
    dst.push_back(static_cast<std::uint8_t>(type));
    put_u32(dst, static_cast<std::uint32_t>(payload.size() + 4U));
    dst.insert(dst.end(), payload.begin(), payload.end());
}

auto build_fortune_response(bool include_parse_complete, bool include_row_desc) -> std::vector<std::uint8_t>
{
    std::vector<std::uint8_t> out;
    if (include_parse_complete)
        append_pg_msg(out, '1', {});
    append_pg_msg(out, '2', {}); // BindComplete

    if (include_row_desc)
    {
        // RowDescription: 2 columns (id int4 oid=23, message text oid=25)
        std::vector<std::uint8_t> rd;
        put_u16(rd, 2);
        auto add_col = [&](std::string_view name, std::uint32_t oid) {
            rd.insert(rd.end(), name.begin(), name.end());
            rd.push_back(0);
            put_u32(rd, 0);
            put_u16(rd, 0);
            put_u32(rd, oid);
            put_u16(rd, 0xffffU);
            put_u32(rd, 0xffffffffU);
            put_u16(rd, 0);
        };
        add_col("id", 23);
        add_col("message", 25);
        append_pg_msg(out, 'T', rd);
    }

    // 120 Fortune DataRows (realistic multi-row payload like HttpArena /fortunes)
    constexpr int kRows = 120;
    for (int i = 1; i <= kRows; ++i)
    {
        std::vector<std::uint8_t> row;
        put_u16(row, 2);
        auto id_s = std::to_string(i);
        put_u32(row, static_cast<std::uint32_t>(id_s.size()));
        row.insert(row.end(), id_s.begin(), id_s.end());
        constexpr std::string_view msg = "A computer scientist is someone who fixes things that aren't broken.";
        put_u32(row, static_cast<std::uint32_t>(msg.size()));
        row.insert(row.end(), msg.begin(), msg.end());
        append_pg_msg(out, 'D', row);
    }

    constexpr std::string_view tag = "SELECT 120";
    std::vector<std::uint8_t> cc(tag.begin(), tag.end());
    cc.push_back(0);
    append_pg_msg(out, 'C', cc);

    std::uint8_t idle = 'I';
    append_pg_msg(out, 'Z', {&idle, 1});
    return out;
}

class mock_pg_server
{
public:
    explicit mock_pg_server(std::uint16_t port)
    {
        listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        int one = 1;
        ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        ::listen(listen_fd_, 64);

        accept_thread_ = std::thread([this] { run_accept(); });
    }

    ~mock_pg_server()
    {
        stop_.store(true);
        ::shutdown(listen_fd_, SHUT_RDWR);
        ::close(listen_fd_);
        if (accept_thread_.joinable())
            accept_thread_.join();
        for (auto& t : workers_)
            if (t.joinable())
                t.join();
    }

    std::atomic<std::uint64_t> recv_calls{0};
    std::atomic<std::uint64_t> queries_served{0};

private:
    static auto read_exact(int fd, std::uint8_t* dst, std::size_t n) -> bool
    {
        std::size_t got = 0;
        while (got < n)
        {
            const auto r = ::recv(fd, dst + got, n - got, 0);
            if (r <= 0)
                return false;
            got += static_cast<std::size_t>(r);
        }
        return true;
    }

    void handle_conn(int fd)
    {
        int one = 1;
        ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

        // Read StartupMessage (or SSLRequest 80877103 -> reply 'N' and read StartupMessage)
        std::uint8_t len_buf[4];
        while (true)
        {
            if (!read_exact(fd, len_buf, 4))
            {
                ::close(fd);
                return;
            }
            const std::uint32_t startup_len =
                (std::uint32_t(len_buf[0]) << 24) | (std::uint32_t(len_buf[1]) << 16) |
                (std::uint32_t(len_buf[2]) << 8) | std::uint32_t(len_buf[3]);
            std::vector<std::uint8_t> startup(startup_len - 4U);
            if (!read_exact(fd, startup.data(), startup.size()))
            {
                ::close(fd);
                return;
            }
            if (startup_len == 8U && startup.size() == 4U)
            {
                const std::uint32_t code =
                    (std::uint32_t(startup[0]) << 24) | (std::uint32_t(startup[1]) << 16) |
                    (std::uint32_t(startup[2]) << 8) | std::uint32_t(startup[3]);
                if (code == 80877103U)
                {
                    char no_ssl = 'N';
                    ::send(fd, &no_ssl, 1, MSG_NOSIGNAL);
                    continue;
                }
            }
            break;
        }

        // Send AuthenticationOk + ReadyForQuery
        std::vector<std::uint8_t> hello;
        std::uint8_t auth_ok[4]{0, 0, 0, 0};
        append_pg_msg(hello, 'R', auth_ok);
        std::uint8_t idle = 'I';
        append_pg_msg(hello, 'Z', {&idle, 1});
        ::send(fd, hello.data(), hello.size(), MSG_NOSIGNAL);

        const auto resp_with_parse = build_fortune_response(true, true);
        const auto resp_with_desc = build_fortune_response(false, true);
        const auto resp_no_desc = build_fortune_response(false, false);

        std::vector<std::uint8_t> rx;
        rx.reserve(65536);
        std::vector<std::uint8_t> tx;
        tx.reserve(65536);
        std::uint8_t tmp[16384];
        bool saw_parse = false;
        bool saw_describe = false;

        while (!stop_.load(std::memory_order_relaxed))
        {
            const auto n = ::recv(fd, tmp, sizeof(tmp), 0);
            if (n <= 0)
                break;
            recv_calls.fetch_add(1, std::memory_order_relaxed);
            rx.insert(rx.end(), tmp, tmp + n);

            std::size_t pos = 0;
            tx.clear();
            while (pos + 5U <= rx.size())
            {
                const char type = static_cast<char>(rx[pos]);
                const std::uint32_t len =
                    (std::uint32_t(rx[pos + 1]) << 24) | (std::uint32_t(rx[pos + 2]) << 16) |
                    (std::uint32_t(rx[pos + 3]) << 8) | std::uint32_t(rx[pos + 4]);
                if (pos + 1U + len > rx.size())
                    break;
                pos += 1U + len;
                if (type == 'X')
                {
                    ::close(fd);
                    return;
                }
                if (type == 'P')
                    saw_parse = true;
                else if (type == 'D')
                    saw_describe = true;
                else if (type == 'S')
                {
                    const auto& resp = saw_parse
                        ? resp_with_parse
                        : (saw_describe ? resp_with_desc : resp_no_desc);
                    tx.insert(tx.end(), resp.begin(), resp.end());
                    saw_parse = false;
                    saw_describe = false;
                    queries_served.fetch_add(1, std::memory_order_relaxed);
                }
            }
            if (pos > 0)
                rx.erase(rx.begin(), rx.begin() + static_cast<std::ptrdiff_t>(pos));
            if (!tx.empty())
                ::send(fd, tx.data(), tx.size(), MSG_NOSIGNAL);
        }
        ::close(fd);
    }

    void run_accept()
    {
        while (!stop_.load(std::memory_order_relaxed))
        {
            int fd = ::accept(listen_fd_, nullptr, nullptr);
            if (fd < 0)
                break;
            workers_.emplace_back([this, fd] { handle_conn(fd); });
        }
    }

    int listen_fd_{-1};
    std::atomic<bool> stop_{false};
    std::thread accept_thread_;
    std::vector<std::thread> workers_;
};

auto run_serial_worker(pg::connection_pool& pool, int iters, int& done, int& errs) -> cn::task<void>
{
    for (int i = 0; i < iters; ++i)
    {
        auto lease = co_await pool.acquire();
        if (!lease)
        {
            ++errs;
            break;
        }
        auto res = co_await lease->get().execute("SELECT id, message FROM fortune");
        if (res.is_err() || res.rows.size() != 120U)
        {
            ++errs;
            break;
        }
    }
    ++done;
}

auto run_pipe_worker(pg::connection_pool& pool, int iters, int& done, int& errs) -> cn::task<void>
{
    for (int i = 0; i < iters; ++i)
    {
        auto res = co_await pool.execute("SELECT id, message FROM fortune");
        if (res.is_err() || res.rows.size() != 120U)
        {
            ++errs;
            break;
        }
    }
    ++done;
}

auto run_pipe_each_worker(pg::connection_pool& pool, int iters, int& done, int& errs) -> cn::task<void>
{
    for (int i = 0; i < iters; ++i)
    {
        std::size_t count = 0;
        std::int64_t id_sum = 0;
        auto visitor = [&](pg::raw_row_view row) {
            if (row.size() == 2U && row[0] && row[1])
            {
                std::int64_t id{};
                std::from_chars(row[0]->data(), row[0]->data() + row[0]->size(), id);
                id_sum += id;
                ++count;
            }
        };
        auto res = co_await pool.execute_each("SELECT id, message FROM fortune", visitor);
        if (res.is_err() || count != 120U || id_sum != 7260)
        {
            ++errs;
            break;
        }
    }
    ++done;
}

} // namespace

TEST(postgresql_pool_pipelining_beats_serial_and_preserves_correctness)
{
    cn::net_init network;
    constexpr std::uint16_t port = 19543;
    mock_pg_server mock{port};

    auto io = cn::make_io_context();
    pg::connection_pool_options opts;
    opts.connection.host = "127.0.0.1";
    opts.connection.port = port;
    opts.connection.username = "bench";
    opts.connection.database = "bench";
    opts.minimum_connections = 2;
    opts.maximum_connections = 2;
    opts.max_pipeline_batch = 16;

    pg::connection_pool pool{*io, opts};

    constexpr int concurrency = 16;
    constexpr int iters_per_coro = 400; // 6,400 total queries per mode

    double serial_qps = 0.0;
    double pipe_qps = 0.0;
    double each_qps = 0.0;
    std::uint64_t serial_recvs = 0;
    std::uint64_t pipe_recvs = 0;
    std::uint64_t each_recvs = 0;
    int serial_errs = 0;
    int pipe_errs = 0;
    int each_errs = 0;

    auto run_bench = [&]() -> cn::task<void> {
        auto warm = co_await pool.warm_up();
        if (warm.is_err())
            std::println("warm_up error: {}", warm.error_msg);
        ASSERT_TRUE(!warm.is_err());

        // --- Mode A: Serial acquire() + execute() ---
        mock.recv_calls.store(0);
        mock.queries_served.store(0);
        int serial_done = 0;
        const auto t0 = std::chrono::steady_clock::now();
        for (int c = 0; c < concurrency; ++c)
            cn::spawn(*io, run_serial_worker(pool, iters_per_coro, serial_done, serial_errs));
        while (serial_done < concurrency)
            co_await cn::post_awaitable{*io};
        const auto dt_serial = std::chrono::duration<double>(
            std::chrono::steady_clock::now() - t0).count();
        serial_qps = static_cast<double>(concurrency * iters_per_coro) / dt_serial;
        serial_recvs = mock.recv_calls.load();

        // --- Mode B: Coalesced Pipelined pool.execute() ---
        mock.recv_calls.store(0);
        mock.queries_served.store(0);
        int pipe_done = 0;
        const auto t1 = std::chrono::steady_clock::now();
        for (int c = 0; c < concurrency; ++c)
            cn::spawn(*io, run_pipe_worker(pool, iters_per_coro, pipe_done, pipe_errs));
        while (pipe_done < concurrency)
            co_await cn::post_awaitable{*io};
        const auto dt_pipe = std::chrono::duration<double>(
            std::chrono::steady_clock::now() - t1).count();
        pipe_qps = static_cast<double>(concurrency * iters_per_coro) / dt_pipe;
        pipe_recvs = mock.recv_calls.load();

        // --- Mode C: Coalesced Pipelined Zero-Copy pool.execute_each() ---
        mock.recv_calls.store(0);
        mock.queries_served.store(0);
        int each_done = 0;
        const auto t2 = std::chrono::steady_clock::now();
        for (int c = 0; c < concurrency; ++c)
            cn::spawn(*io, run_pipe_each_worker(pool, iters_per_coro, each_done, each_errs));
        while (each_done < concurrency)
            co_await cn::post_awaitable{*io};
        const auto dt_each = std::chrono::duration<double>(
            std::chrono::steady_clock::now() - t2).count();
        each_qps = static_cast<double>(concurrency * iters_per_coro) / dt_each;
        each_recvs = mock.recv_calls.load();

        std::println("[pg_pipeline] 2 conns x 16 coros (6400 queries):");
        std::println("  serial   : {:.0f} qps | server recv() calls = {} | errs = {}",
            serial_qps, serial_recvs, serial_errs);
        std::println("  pipelined: {:.0f} qps ({:+.1f}%) | server recv() calls = {} ({:.1f}x fewer) | errs = {}",
            pipe_qps, (pipe_qps / serial_qps - 1.0) * 100.0,
            pipe_recvs, static_cast<double>(serial_recvs) / std::max<std::uint64_t>(1, pipe_recvs),
            pipe_errs);
        std::println("  zero-copy: {:.0f} qps ({:+.1f}% vs pipe) | server recv() calls = {} | errs = {}",
            each_qps, (each_qps / pipe_qps - 1.0) * 100.0,
            each_recvs, each_errs);

        co_await pool.close();
        io->stop();
    };

    cn::spawn(*io, run_bench());
    io->run();

    ASSERT_EQ(serial_errs, 0);
    ASSERT_EQ(pipe_errs, 0);
    ASSERT_EQ(each_errs, 0);
    ASSERT_TRUE(pipe_qps > serial_qps);
    ASSERT_TRUE(each_qps > serial_qps);
    ASSERT_TRUE(pipe_recvs < serial_recvs);
}
#else
TEST(postgresql_pool_pipelining_beats_serial_and_preserves_correctness)
{
    ASSERT_TRUE(true);
}
#endif

RUN_TESTS()
