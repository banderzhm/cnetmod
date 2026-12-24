# cnetmod.io.storage — 高性能存储底座

> 零侵入、跨平台的异步存储原语，面向数据库（LSM/B+Tree/WAL）、文件服务器和全文/向量检索引擎。

## 核心原则

1. `import std;` 与 `import cnetmod.io.storage;` — 无需任何平台宏判断，业务代码三端统一
2. 4KB 扇区对齐由 `registered_page_pool` 统一管理，天然兼容 `open_mode::direct`（Linux `O_DIRECT` / Windows `FILE_FLAG_NO_BUFFERING` / macOS `F_NOCACHE`）
3. Linux `io_uring` 下自动在驱动线程调用 `io_uring_register_buffers` 预注册 DMA 页槽，并使用 `read_fixed` / `write_fixed` 与 `IOSQE_IO_LINK` 链式 `write + fdatasync`；非 `io_uring` 平台自动平滑回退到对齐池 + 原生异步文件操作
4. 禁止对 `page_lease` 拷贝，采用 move-only RAII 自动归还页槽

## API 签名

```cpp
export module cnetmod.io.storage;

namespace cnetmod {

export enum class io_priority : std::uint8_t { foreground, wal, background };

export struct page_pool_options {
    std::size_t page_size  = 4096;
    std::size_t page_count = 64;
    std::size_t alignment  = 4096;
    bool register_with_ring = true;
};

export class page_lease {
public:
    [[nodiscard]] auto valid() const noexcept -> bool;
    [[nodiscard]] auto data() noexcept -> std::byte*;
    [[nodiscard]] auto size() const noexcept -> std::size_t;
    [[nodiscard]] auto is_registered() const noexcept -> bool;
    [[nodiscard]] auto as_mutable_buffer(std::size_t len = -1) noexcept -> mutable_buffer;
    [[nodiscard]] auto as_const_buffer(std::size_t len = -1) const noexcept -> const_buffer;
    void reset() noexcept;
};

export class registered_page_pool {
public:
    registered_page_pool(io_context& ctx, page_pool_options opts = {});
    [[nodiscard]] auto try_acquire() noexcept -> page_lease;
    [[nodiscard]] auto acquire() -> task<page_lease>;
    [[nodiscard]] auto is_ring_registered() const noexcept -> bool;
};

export class storage_io_batch {
public:
    explicit storage_io_batch(std::size_t reserve_count = 0);
    void add_read(file& f, page_lease& lease, std::uint64_t offset, std::size_t length = 0);
    void add_write(file& f, page_lease& lease, std::uint64_t offset, std::size_t length = 0);
    void add_write_and_sync(file& f, page_lease& lease, std::uint64_t offset, std::size_t length = 0);
    void add_fsync(file& f);
};

export struct disk_scheduler_options {
    std::size_t initial_bg_cwnd = 8;
    std::size_t min_bg_cwnd = 1;
    std::size_t max_bg_cwnd = 64;
    std::size_t max_fg_inflight = 256;
    double target_latency_ratio = 2.0;
    std::chrono::milliseconds probe_rtt_window{10000};
    std::uint64_t min_latency_floor_ns = 20'000;
};

export class adaptive_disk_scheduler {
public:
    explicit adaptive_disk_scheduler(io_context& ctx, disk_scheduler_options opts = {}) noexcept;
    [[nodiscard]] auto read(file& f, page_lease& lease, std::uint64_t offset,
        std::size_t length = 0, io_priority priority = io_priority::foreground) -> task<storage_io_result>;
    [[nodiscard]] auto write(file& f, page_lease& lease, std::uint64_t offset,
        std::size_t length = 0, io_priority priority = io_priority::background) -> task<storage_io_result>;
    [[nodiscard]] auto write_and_sync(file& f, page_lease& lease, std::uint64_t offset,
        std::size_t length = 0, io_priority priority = io_priority::wal) -> task<storage_io_result>;
    [[nodiscard]] auto submit_batch(const storage_io_batch& batch,
        io_priority priority = io_priority::foreground) -> task<std::vector<storage_io_result>>;
    [[nodiscard]] auto stats() const noexcept -> disk_scheduler_stats;
    [[nodiscard]] auto current_bg_cwnd() const noexcept -> std::size_t;
};

} // namespace cnetmod
```

## 参数说明

| 参数 / 字段 | 说明 |
|-------------|------|
| `page_size` / `page_count` / `alignment` | 单页字节数（默认 4096）、总页数及扇区对齐值 |
| `register_with_ring` | 是否在 Linux `io_uring` 上自动注册为内核固定 DMA 缓冲区 |
| `io_priority` | `foreground`（点查/热读）、`wal`（日志刷盘）、`background`（Compaction/大文件落盘） |
| `target_latency_ratio` | 延迟超过空闲基准 $L_{\min}$ 该倍率时自动乘性收缩 `bg_cwnd`，保护前台尾延迟 |
| `probe_rtt_window` | 定期刷新 $L_{\min}$ 基准的时间窗口，自适应云盘限流或硬件波动 |

## 可运行示例

```cpp
import std;
import cnetmod.core.file;
import cnetmod.io.io_context;
import cnetmod.io.storage;
import cnetmod.coro.task;
import cnetmod.executor.async_op;

auto wal_append_and_read(cnetmod::io_context& io, cnetmod::file& f,
    cnetmod::registered_page_pool& pool,
    cnetmod::adaptive_disk_scheduler& sched) -> cnetmod::task<void>
{
    auto page = co_await pool.acquire();
    std::memset(page.data(), 0x42, page.size());

    // WAL 链式 write_fixed + fdatasync（io_uring 上单次系统调用）
    auto wr = co_await sched.write_and_sync(f, page, 0, 4096, cnetmod::io_priority::wal);
    if (!wr)
        co_return;

    // 批量提交多页读取
    cnetmod::storage_io_batch batch{1};
    batch.add_read(f, page, 0, 4096);
    auto rr = co_await sched.submit_batch(batch, cnetmod::io_priority::foreground);
    (void)rr;
}
```

## CMake 启用方式

属于核心运行时组件 `cnetmod_runtime`，**默认启用，无需额外协议开关**。
