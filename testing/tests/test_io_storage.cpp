#include "test_framework.hpp"

#include <cnetmod/config.hpp>

import std;
import cnetmod.core.file;
import cnetmod.io.io_context;
import cnetmod.io.storage;
import cnetmod.coro.task;
import cnetmod.coro.spawn;
import cnetmod.executor.async_op;

using namespace cnetmod;

TEST(storage_registered_page_pool_alignment_and_backpressure)
{
    auto io = make_io_context();
    registered_page_pool pool{*io, {.page_size = 4096, .page_count = 2, .alignment = 4096}};

    ASSERT_EQ(pool.page_size(), std::size_t{4096});
    ASSERT_EQ(pool.capacity(), std::size_t{2});
    ASSERT_EQ(pool.available(), std::size_t{2});

    auto p0 = pool.try_acquire();
    auto p1 = pool.try_acquire();
    auto p2 = pool.try_acquire();
    ASSERT_TRUE(p0.valid());
    ASSERT_TRUE(p1.valid());
    ASSERT_FALSE(p2.valid());
    ASSERT_EQ(reinterpret_cast<std::uintptr_t>(p0.data()) % 4096U, std::uintptr_t{0});
    ASSERT_EQ(reinterpret_cast<std::uintptr_t>(p1.data()) % 4096U, std::uintptr_t{0});
    ASSERT_EQ(pool.available(), std::size_t{0});

    bool acquired_after_release = false;
    auto waiter = [&]() -> task<void>
    {
        auto leased = co_await pool.acquire();
        acquired_after_release = leased.valid() &&
            (reinterpret_cast<std::uintptr_t>(leased.data()) % 4096U == 0);
        io->stop();
    };

    spawn(*io, waiter());
    ASSERT_FALSE(acquired_after_release);
    p0.reset(); // Immediately hands slot to suspended waiter
    io->run();

    ASSERT_TRUE(acquired_after_release);
    p1.reset();
    ASSERT_EQ(pool.available(), std::size_t{2});
}

TEST(storage_io_batch_read_write_and_linked_wal_fsync)
{
    auto io = make_io_context();
    registered_page_pool pool{*io, {.page_size = 4096, .page_count = 32, .alignment = 4096}};
    adaptive_disk_scheduler sched{*io};

    const auto tmp_path = std::filesystem::temp_directory_path() /
        std::format("cnetmod_storage_batch_{}.bin",
            std::chrono::steady_clock::now().time_since_epoch().count());

    bool ok = false;
    std::uint64_t reg_ops = 0;

    auto run = [&]() -> task<void>
    {
        auto opened = co_await async_file_open(*io, tmp_path,
            open_mode::read_write | open_mode::create | open_mode::truncate);
        ASSERT_TRUE(opened.has_value());
        if (!opened)
        {
            io->stop();
            co_return;
        }
        auto f = std::move(*opened);

        constexpr std::size_t kPages = 16;
        std::vector<page_lease> wleases;
        wleases.reserve(kPages);
        storage_io_batch wbatch{kPages};
        for (std::size_t i = 0; i < kPages; ++i)
        {
            auto lease = pool.try_acquire();
            ASSERT_TRUE(lease.valid());
            std::memset(lease.data(), static_cast<int>(0x20 + i), lease.size());
            wleases.push_back(std::move(lease));
            if (i + 1 == kPages)
                wbatch.add_write_and_sync(f, wleases.back(), i * 4096U);
            else
                wbatch.add_write(f, wleases.back(), i * 4096U);
        }

        auto wres = co_await sched.submit_batch(wbatch, io_priority::wal);
        ASSERT_EQ(wres.size(), kPages);
        for (const auto& r : wres)
        {
            ASSERT_TRUE(r.has_value());
            if (r)
                ASSERT_EQ(*r, std::size_t{4096});
        }

        std::vector<page_lease> rleases;
        rleases.reserve(kPages);
        storage_io_batch rbatch{kPages};
        for (std::size_t i = 0; i < kPages; ++i)
        {
            auto lease = pool.try_acquire();
            ASSERT_TRUE(lease.valid());
            std::memset(lease.data(), 0, lease.size());
            rleases.push_back(std::move(lease));
            rbatch.add_read(f, rleases.back(), i * 4096U);
        }

        auto rres = co_await sched.submit_batch(rbatch, io_priority::foreground);
        ASSERT_EQ(rres.size(), kPages);
        ok = true;
        for (std::size_t i = 0; i < kPages; ++i)
        {
            ASSERT_TRUE(rres[i].has_value());
            if (!rres[i] || *rres[i] != 4096U)
            {
                ok = false;
                continue;
            }
            const auto expected = static_cast<std::byte>(0x20 + i);
            for (std::size_t b = 0; b < 4096U; ++b)
            {
                if (rleases[i].data()[b] != expected)
                {
                    ok = false;
                    break;
                }
            }
        }

        reg_ops = sched.stats().registered_buffer_ops;
        (void)co_await async_file_close(*io, f);
        io->stop();
    };

    spawn(*io, run());
    io->run();

    std::error_code ec;
    std::filesystem::remove(tmp_path, ec);

    ASSERT_TRUE(ok);
#ifdef CNETMOD_HAS_IO_URING
    if (pool.is_ring_registered())
        ASSERT_EQ(reg_ops, std::uint64_t{32});
#else
    (void)reg_ops;
#endif
}

TEST(storage_bbr_adaptive_admission_shrinks_on_spike_and_recovers)
{
    auto io = make_io_context();
    adaptive_disk_scheduler sched{*io, {
        .initial_bg_cwnd = 8,
        .min_bg_cwnd = 1,
        .max_bg_cwnd = 32,
        .target_latency_ratio = 2.0,
        .probe_rtt_window = std::chrono::milliseconds{1000},
        .min_latency_floor_ns = 10'000,
    }};

    std::uint64_t t = 1'000'000'000ULL;
    // Healthy baseline at 50us: 8 completions grow bg_cwnd 8 -> 9
    for (int i = 0; i < 8; ++i)
    {
        t += 50'000;
        sched.record_sample(io_priority::background, 50'000, t);
    }
    ASSERT_EQ(sched.current_bg_cwnd(), std::size_t{9});

    // Latency spike (300us > 2.0 * 50us): immediate multiplicative decrease 9 -> 4
    t += 300'000;
    sched.record_sample(io_priority::foreground, 300'000, t);
    ASSERT_EQ(sched.current_bg_cwnd(), std::size_t{4});

    // Second spike: 4 -> 2
    t += 300'000;
    sched.record_sample(io_priority::foreground, 300'000, t);
    ASSERT_EQ(sched.current_bg_cwnd(), std::size_t{2});

    // Recovery after ProbeRTT window (> 1s): new baseline 60us, 2 healthy bg ops -> 3
    t += 1'500'000'000ULL;
    sched.record_sample(io_priority::background, 60'000, t);
    t += 60'000;
    sched.record_sample(io_priority::background, 60'000, t);
    ASSERT_EQ(sched.current_bg_cwnd(), std::size_t{3});
}

TEST(storage_real_mixed_workload_fg_reads_vs_bg_writes)
{
    auto io = make_io_context();
    registered_page_pool pool{*io, {.page_size = 4096, .page_count = 64, .alignment = 4096}};
    adaptive_disk_scheduler sched{*io, {.initial_bg_cwnd = 8, .min_bg_cwnd = 1, .max_bg_cwnd = 16}};

    const auto tmp_path = std::filesystem::temp_directory_path() /
        std::format("cnetmod_storage_mixed_{}.bin",
            std::chrono::steady_clock::now().time_since_epoch().count());

    std::vector<std::uint64_t> fg_latencies_us;
    fg_latencies_us.reserve(128);
    std::size_t bg_done = 0;
    std::size_t finished_workers = 0;
    constexpr std::size_t total_workers = 9;
    std::optional<file> shared_file;

    auto on_worker_done = [&]()
    {
        if (++finished_workers == total_workers)
            io->stop();
    };

    auto make_bg_worker = [&](int w) -> task<void>
    {
        for (int iter = 0; iter < 16; ++iter)
        {
            auto lease = co_await pool.acquire();
            std::memset(lease.data(), static_cast<int>(w + iter), lease.size());
            const std::uint64_t off = static_cast<std::uint64_t>((w * 8 + (iter % 8)) * 4096U);
            auto r = co_await sched.write(*shared_file, lease, off, 4096U, io_priority::background);
            ASSERT_TRUE(r.has_value());
            ++bg_done;
        }
        on_worker_done();
    };

    auto make_fg_reader = [&]() -> task<void>
    {
        for (int iter = 0; iter < 128; ++iter)
        {
            auto lease = co_await pool.acquire();
            const auto t0 = std::chrono::steady_clock::now();
            auto r = co_await sched.read(*shared_file, lease,
                static_cast<std::uint64_t>((iter % 64) * 4096U), 4096U,
                io_priority::foreground);
            const auto t1 = std::chrono::steady_clock::now();
            ASSERT_TRUE(r.has_value());
            fg_latencies_us.push_back(static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count()));
        }
        on_worker_done();
    };

    auto run = [&]() -> task<void>
    {
        auto opened = co_await async_file_open(*io, tmp_path,
            open_mode::read_write | open_mode::create | open_mode::truncate);
        ASSERT_TRUE(opened.has_value());
        if (!opened)
        {
            io->stop();
            co_return;
        }
        shared_file = std::move(*opened);

        // Pre-populate 64 pages (256KB)
        {
            auto seed = pool.try_acquire();
            std::memset(seed.data(), 0x5A, seed.size());
            for (std::size_t i = 0; i < 64; ++i)
                (void)co_await sched.write(*shared_file, seed, i * 4096U, 4096U, io_priority::background);
        }

        // Launch 8 concurrent background writer coroutines + 1 foreground reader coroutine
        for (int w = 0; w < 8; ++w)
            spawn(*io, make_bg_worker(w));
        spawn(*io, make_fg_reader());
    };

    spawn(*io, run());
    io->run();
    shared_file.reset();

    std::error_code ec;
    std::filesystem::remove(tmp_path, ec);

    ASSERT_EQ(bg_done, std::size_t{128});
    ASSERT_EQ(fg_latencies_us.size(), std::size_t{128});
    std::ranges::sort(fg_latencies_us);
    const auto st = sched.stats();
    std::printf("[storage mixed] registered=%d reg_ops=%llu fg_p50=%lluus fg_p99=%lluus bg_cwnd=%zu bg_throttled=%llu\n",
        pool.is_ring_registered() ? 1 : 0,
        static_cast<unsigned long long>(st.registered_buffer_ops),
        static_cast<unsigned long long>(fg_latencies_us[fg_latencies_us.size() / 2]),
        static_cast<unsigned long long>(fg_latencies_us[(fg_latencies_us.size() * 99) / 100]),
        st.bg_cwnd,
        static_cast<unsigned long long>(st.bg_throttled));
}

RUN_TESTS()
