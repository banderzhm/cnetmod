#include "test_framework.hpp"

#include <cnetmod/config.hpp>

import std;
import cnetmod.core.net_init;
import cnetmod.io.io_context;
import cnetmod.io.storage;
import cnetmod.io.transfer;
import cnetmod.coro.task;
import cnetmod.coro.spawn;

using namespace cnetmod;

TEST(transfer_ticket_wire_roundtrip_and_same_process_scatter_gather)
{
    net_init net;
    auto io = make_io_context();
    registered_page_pool pool{*io, {.page_size = 65536, .page_count = 4, .alignment = 4096}};
    auto src_page = pool.try_acquire();
    auto dst_page = pool.try_acquire();
    ASSERT_TRUE(src_page.valid());
    ASSERT_TRUE(dst_page.valid());

    // Fill 16 scattered 4KB KV-cache blocks in src_page
    for (std::size_t blk = 0; blk < 16; ++blk)
        std::memset(src_page.data() + blk * 4096U, static_cast<int>(0x10 + blk), 4096U);
    std::memset(dst_page.data(), 0, dst_page.size());

    transfer_engine engine{*io};
    auto src_reg = engine.register_page(src_page);
    auto dst_reg = engine.register_page(dst_page);

    // Verify wire serialization roundtrip
    const auto wire = dst_reg.ticket.to_wire();
    auto parsed = region_ticket::from_wire(wire);
    ASSERT_TRUE(parsed.has_value());
    ASSERT_EQ(parsed->region_id, dst_reg.ticket.region_id);
    ASSERT_EQ(parsed->auth_token, dst_reg.ticket.auth_token);
    ASSERT_EQ(parsed->size, dst_reg.ticket.size);

    // Reverse-order scattered block mapping (block i -> block 15-i)
    std::vector<transfer_segment> segs;
    for (std::size_t i = 0; i < 16; ++i)
        segs.push_back({.local_offset = i * 4096U, .remote_offset = (15U - i) * 4096U, .length = 4096U});

    bool ok = false;
    auto run = [&]() -> task<void>
    {
        auto put_r = co_await engine.put_batch(src_reg, *parsed, segs);
        ASSERT_TRUE(put_r.has_value());
        if (put_r)
            ASSERT_EQ(*put_r, std::size_t{65536});
        ok = put_r.has_value();
        io->stop();
    };

    spawn(*io, run());
    io->run();

    ASSERT_TRUE(ok);
    ASSERT_EQ(engine.stats().local_fast_ops, std::uint64_t{1});
    for (std::size_t i = 0; i < 16; ++i)
    {
        const int expected = static_cast<int>(0x10 + i);
        const std::size_t dst_off = (15U - i) * 4096U;
        ASSERT_EQ(std::to_integer<int>(dst_page.data()[dst_off]), expected);
        ASSERT_EQ(std::to_integer<int>(dst_page.data()[dst_off + 4095U]), expected);
    }
}

TEST(transfer_shared_memory_zero_copy_same_host_path)
{
    net_init net;
    auto io = make_io_context();
    const auto shm_name = std::format("/cnetmod_xfer_shm_{}",
        std::chrono::steady_clock::now().time_since_epoch().count());
    auto shm = shared_memory_buffer::create(shm_name, 65536);
    ASSERT_TRUE(shm.has_value());
    if (!shm)
        return;
    std::memset(shm->data(), 0, shm->size());

    std::vector<std::byte> local_buf(65536, std::byte{0x7C});
    std::vector<std::byte> readback_buf(65536, std::byte{0x00});

    // Disable Tier 1 so Tier 2 (cross-process SHM) is exercised
    transfer_engine server_engine{*io, {.enable_local_fast_path = false, .enable_shm_fast_path = true}};
    transfer_engine client_engine{*io, {.enable_local_fast_path = false, .enable_shm_fast_path = true}};

    auto remote_reg = server_engine.register_shared_memory(*shm);
    auto local_src = client_engine.register_memory(local_buf.data(), local_buf.size());
    auto local_dst = client_engine.register_memory(readback_buf.data(), readback_buf.size());

    std::array<transfer_segment, 2> segs{{
        {.local_offset = 0, .remote_offset = 4096, .length = 8192},
        {.local_offset = 16384, .remote_offset = 32768, .length = 16384},
    }};

    auto run = [&]() -> task<void>
    {
        auto p = co_await client_engine.put_batch(local_src, remote_reg.ticket, segs);
        ASSERT_TRUE(p.has_value());
        if (p) ASSERT_EQ(*p, std::size_t{24576});

        auto g = co_await client_engine.get_batch(local_dst, remote_reg.ticket, segs);
        ASSERT_TRUE(g.has_value());
        if (g) ASSERT_EQ(*g, std::size_t{24576});
        io->stop();
    };

    spawn(*io, run());
    io->run();

    ASSERT_EQ(client_engine.stats().shm_ops, std::uint64_t{2});
    ASSERT_EQ(std::to_integer<int>(readback_buf[0]), 0x7C);
    ASSERT_EQ(std::to_integer<int>(readback_buf[16384]), 0x7C);
    ASSERT_EQ(std::to_integer<int>(readback_buf[32767]), 0x7C);
    ASSERT_EQ(std::to_integer<int>(readback_buf[8192]), 0x00);
}

TEST(transfer_network_put_and_get_batch_with_send_zc_and_auth)
{
    net_init net;
    auto io = make_io_context();

    // Disable Tier 1 & Tier 2 to force real Tier 3 network transport
    transfer_engine server{*io, {
        .advertise_host = "127.0.0.1",
        .enable_local_fast_path = false,
        .enable_shm_fast_path = false,
        .enable_send_zc = true,
    }};
    transfer_engine client{*io, {
        .advertise_host = "127.0.0.1",
        .enable_local_fast_path = false,
        .enable_shm_fast_path = false,
        .enable_send_zc = true,
    }};

    ASSERT_TRUE(server.listen("127.0.0.1", 0).has_value());
    ASSERT_TRUE(server.local_port() != 0);

    // 64 scattered 16KB KV-Cache blocks = 1 MiB total
    constexpr std::size_t kBlocks = 64;
    constexpr std::size_t kBlockSize = 16384;
    constexpr std::size_t kTotal = kBlocks * kBlockSize;

    std::vector<std::byte> src_tensor(kTotal);
    std::vector<std::byte> remote_tensor(kTotal, std::byte{0});
    std::vector<std::byte> pulled_tensor(kTotal, std::byte{0});
    for (std::size_t b = 0; b < kBlocks; ++b)
        std::memset(src_tensor.data() + b * kBlockSize, static_cast<int>((b % 200) + 1), kBlockSize);

    auto remote_reg = server.register_memory(remote_tensor.data(), remote_tensor.size());
    auto src_reg = client.register_memory(src_tensor.data(), src_tensor.size());
    auto pulled_reg = client.register_memory(pulled_tensor.data(), pulled_tensor.size());

    std::vector<transfer_segment> segs;
    segs.reserve(kBlocks);
    for (std::size_t b = 0; b < kBlocks; ++b)
    {
        segs.push_back({
            .local_offset = b * kBlockSize,
            .remote_offset = (kBlocks - 1U - b) * kBlockSize,
            .length = kBlockSize,
        });
    }

    auto server_task = server.serve();
    server_task.handle().resume();

    double put_gbps = 0.0;
    bool auth_rejected = false;
    constexpr int kRounds = 8;

    auto client_task = [&]() -> task<void>
    {
        // Warmup 1 round to establish persistent pooled connection
        auto warm = co_await client.put_batch(src_reg, remote_reg.ticket, segs);
        ASSERT_TRUE(warm.has_value());

        const auto t0 = std::chrono::steady_clock::now();
        for (int r = 0; r < kRounds; ++r)
        {
            auto p = co_await client.put_batch(src_reg, remote_reg.ticket, segs);
            ASSERT_TRUE(p.has_value());
            if (p)
                ASSERT_EQ(*p, kTotal);
        }
        const auto t1 = std::chrono::steady_clock::now();
        const double sec = std::chrono::duration<double>(t1 - t0).count();
        if (sec > 0.0)
            put_gbps = (static_cast<double>(kTotal * kRounds) / (1024.0 * 1024.0 * 1024.0)) / sec;

        auto g = co_await client.get_batch(pulled_reg, remote_reg.ticket, segs);
        ASSERT_TRUE(g.has_value());
        if (g)
            ASSERT_EQ(*g, kTotal);

        // Tampered capability token must be rejected
        auto bad_ticket = remote_reg.ticket;
        bad_ticket.auth_token ^= 0xDEADBEEFULL;
        auto bad = co_await client.put_batch(src_reg, bad_ticket, std::span{segs}.first(1));
        auth_rejected = !bad.has_value();

        server.stop();
        io->stop();
    };

    auto running = client_task();
    running.handle().resume();
    io->run();

    ASSERT_TRUE(auth_rejected);
    ASSERT_EQ(client.stats().network_ops, static_cast<std::uint64_t>(kRounds + 2));
    ASSERT_TRUE(client.stats().pooled_conn_hits >= static_cast<std::uint64_t>(kRounds + 1));
    ASSERT_TRUE(std::memcmp(src_tensor.data(), pulled_tensor.data(), kTotal) == 0);
    std::printf("[transfer network %dMiB/64-blocks] put=%.2f GB/s send_zc_ops=%llu pooled_hits=%llu net_ops=%llu\n",
        kRounds,
        put_gbps,
        static_cast<unsigned long long>(client.stats().send_zc_ops),
        static_cast<unsigned long long>(client.stats().pooled_conn_hits),
        static_cast<unsigned long long>(client.stats().network_ops));
}

TEST(transfer_pluggable_rdma_transport_plugin_dispatch)
{
    struct mock_rdma_plugin final : transfer_transport
    {
        std::size_t calls = 0;

        auto name() const noexcept -> std::string_view override { return "mock-rdma"; }
        auto can_handle(const registered_region_handle&, const region_ticket& remote) const noexcept
            -> bool override
        {
            return remote.domain == memory_domain::device_external;
        }
        auto put_batch(const registered_region_handle&, const region_ticket&,
            std::span<const transfer_segment> segments)
            -> task<std::expected<std::size_t, std::error_code>> override
        {
            ++calls;
            std::size_t total = 0;
            for (const auto& s : segments)
                total += s.length;
            co_return total;
        }
        auto get_batch(const registered_region_handle&, const region_ticket&,
            std::span<const transfer_segment> segments)
            -> task<std::expected<std::size_t, std::error_code>> override
        {
            ++calls;
            std::size_t total = 0;
            for (const auto& s : segments)
                total += s.length;
            co_return total;
        }
    };

    net_init net;
    auto io = make_io_context();
    transfer_engine engine{*io};
    auto plugin = std::make_shared<mock_rdma_plugin>();
    engine.add_transport_plugin(plugin);

    std::vector<std::byte> buf(4096);
    auto local_reg = engine.register_memory(buf.data(), buf.size(), memory_domain::device_external);
    region_ticket remote_gpu_ticket{
        .host = "10.0.0.2",
        .port = 9999,
        .region_id = 42,
        .size = 4096,
        .auth_token = 12345,
        .process_id = 999999,
        .domain = memory_domain::device_external,
    };
    std::array<transfer_segment, 1> segs{{{.local_offset = 0, .remote_offset = 0, .length = 4096}}};

    auto run = [&]() -> task<void>
    {
        auto r = co_await engine.put_batch(local_reg, remote_gpu_ticket, segs);
        ASSERT_TRUE(r.has_value());
        if (r) ASSERT_EQ(*r, std::size_t{4096});
        io->stop();
    };

    spawn(*io, run());
    io->run();

    ASSERT_EQ(plugin->calls, std::size_t{1});
    ASSERT_EQ(engine.stats().plugin_ops, std::uint64_t{1});
}

RUN_TESTS()
