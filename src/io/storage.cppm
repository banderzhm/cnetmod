/// cnetmod.io.storage — High-Performance Storage Foundation (Move 37)
///
/// Zero-intrusion, cross-platform storage primitives for databases (LSM/B+Tree/WAL),
/// file servers, and full-text / vector search engines:
///   1. registered_page_pool + page_lease:
///      4KB-aligned slab pre-registered with Linux io_uring (IORING_REGISTER_BUFFERS)
///      for zero-copy, zero-DMA-remap read_fixed/write_fixed and direct page->socket
///      forwarding, with transparent aligned fallback on epoll/IOCP/kqueue.
///   2. storage_io_batch:
///      True heterogeneous batched submission (read_fixed, write_fixed, and
///      IOSQE_IO_LINK chained write_fixed+fdatasync) in a single syscall.
///   3. adaptive_disk_scheduler:
///      Zero-config BBR/CoDel-style delay-gradient adaptive admission controller
///      (no offline `iotune` required). Protects foreground/WAL P99 latency while
///      saturating NVMe bandwidth for background compaction / bulk ingest.

module;

#include <cnetmod/config.hpp>

export module cnetmod.io.storage;

import std;
import cnetmod.core.error;
import cnetmod.core.buffer;
import cnetmod.core.file;
import cnetmod.io.io_context;
import cnetmod.coro.task;

namespace cnetmod {

// =============================================================================
// io_priority — Workload latency class
// =============================================================================

export enum class io_priority : std::uint8_t
{
    foreground = 0, // Point reads, hot file reads, search query posting lookups
    wal        = 1, // Write-ahead log append + fdatasync
    background = 2, // Compaction, snapshots, index merges, bulk ingest
};

// =============================================================================
// registered_page_pool & page_lease
// =============================================================================

export struct page_pool_options
{
    std::size_t page_size  = 4096;  // Must be power-of-2 multiple of alignment
    std::size_t page_count = 64;    // Number of pre-allocated fixed pages
    std::size_t alignment  = 4096;  // Sector / O_DIRECT alignment
    bool register_with_ring = true; // Attempt io_uring_register_buffers on Linux
};

export class registered_page_pool;

/// Move-only RAII lease to a single 4KB-aligned (and optionally io_uring-registered)
/// page slot. Can be passed directly to disk I/O and then zero-copy forwarded to
/// socket I/O via `as_const_buffer(n)`.
export class page_lease
{
public:
    page_lease() noexcept = default;
    ~page_lease();

    page_lease(const page_lease&) = delete;
    auto operator=(const page_lease&) -> page_lease& = delete;

    page_lease(page_lease&& other) noexcept;
    auto operator=(page_lease&& other) noexcept -> page_lease&;

    [[nodiscard]] auto valid() const noexcept -> bool { return data_ != nullptr; }
    explicit operator bool() const noexcept { return valid(); }

    [[nodiscard]] auto data() noexcept -> std::byte* { return data_; }
    [[nodiscard]] auto data() const noexcept -> const std::byte* { return data_; }
    [[nodiscard]] auto size() const noexcept -> std::size_t { return size_; }
    [[nodiscard]] auto buf_index() const noexcept -> std::uint16_t { return buf_index_; }
    [[nodiscard]] auto is_registered() const noexcept -> bool { return registered_; }
    [[nodiscard]] auto owner_ring_id() const noexcept -> std::uint64_t { return ring_id_; }

    [[nodiscard]] auto as_span() noexcept -> std::span<std::byte>
    {
        return {data_, size_};
    }
    [[nodiscard]] auto as_span(std::size_t len) noexcept -> std::span<std::byte>
    {
        return {data_, std::min(len, size_)};
    }
    [[nodiscard]] auto as_const_span(std::size_t len) const noexcept
        -> std::span<const std::byte>
    {
        return {data_, std::min(len, size_)};
    }
    [[nodiscard]] auto as_mutable_buffer(std::size_t len = static_cast<std::size_t>(-1)) noexcept
        -> mutable_buffer
    {
        return mutable_buffer{data_, std::min(len, size_)};
    }
    [[nodiscard]] auto as_const_buffer(std::size_t len = static_cast<std::size_t>(-1)) const noexcept
        -> const_buffer
    {
        return const_buffer{data_, std::min(len, size_)};
    }

    void reset() noexcept;

private:
    friend class registered_page_pool;
    friend class adaptive_disk_scheduler;

    struct slab_state;
    page_lease(std::shared_ptr<slab_state> slab, std::byte* ptr, std::size_t sz,
        std::uint16_t index, bool reg, std::uint64_t ring_id) noexcept;
    [[nodiscard]] auto ensure_ring_registered(io_context& ctx) noexcept -> bool;

    std::shared_ptr<slab_state> slab_;
    std::byte* data_ = nullptr;
    std::size_t size_ = 0;
    std::uint16_t buf_index_ = 0;
    bool registered_ = false;
    std::uint64_t ring_id_ = 0;
};

/// 4KB-aligned fixed page slab, optionally registered with an io_uring_context
/// via IORING_REGISTER_BUFFERS so every read/write avoids per-op DMA page pinning.
export class registered_page_pool
{
public:
    registered_page_pool(io_context& ctx, page_pool_options opts = {});
    ~registered_page_pool();

    registered_page_pool(const registered_page_pool&) = delete;
    auto operator=(const registered_page_pool&) -> registered_page_pool& = delete;
    registered_page_pool(registered_page_pool&&) noexcept;
    auto operator=(registered_page_pool&&) noexcept -> registered_page_pool&;

    /// Non-blocking lease acquisition; returns empty lease if pool is exhausted.
    [[nodiscard]] auto try_acquire() noexcept -> page_lease;

    /// Coroutine lease acquisition; suspends cleanly until a page is returned.
    [[nodiscard]] auto acquire() -> task<page_lease>;

    [[nodiscard]] auto page_size() const noexcept -> std::size_t;
    [[nodiscard]] auto capacity() const noexcept -> std::size_t;
    [[nodiscard]] auto available() const noexcept -> std::size_t;
    [[nodiscard]] auto is_ring_registered() const noexcept -> bool;

private:
    std::shared_ptr<page_lease::slab_state> slab_;
};

// =============================================================================
// storage_io_batch — Heterogeneous batched disk I/O submission
// =============================================================================

export enum class storage_op_kind : std::uint8_t
{
    read = 0,
    write = 1,
    write_and_sync = 2, // Chained write + fdatasync (IOSQE_IO_LINK on io_uring)
    fsync = 3,
};

export struct storage_io_entry
{
    storage_op_kind kind = storage_op_kind::read;
    file* target = nullptr;
    page_lease* lease = nullptr; // Preferred: pre-registered 4KB-aligned page
    void* raw_buffer = nullptr;  // Optional fallback when not using page_lease
    std::size_t length = 0;
    std::uint64_t offset = 0;
};

export using storage_io_result = std::expected<std::size_t, std::error_code>;

export class storage_io_batch
{
public:
    storage_io_batch() = default;
    explicit storage_io_batch(std::size_t reserve_count)
    {
        entries_.reserve(reserve_count);
    }

    void clear() noexcept { entries_.clear(); }
    [[nodiscard]] auto size() const noexcept -> std::size_t { return entries_.size(); }
    [[nodiscard]] auto empty() const noexcept -> bool { return entries_.empty(); }

    void add_read(file& f, page_lease& lease, std::uint64_t offset,
        std::size_t length = 0)
    {
        entries_.push_back(storage_io_entry{
            .kind = storage_op_kind::read,
            .target = &f,
            .lease = &lease,
            .length = length == 0 ? lease.size() : std::min(length, lease.size()),
            .offset = offset,
        });
    }

    void add_write(file& f, page_lease& lease, std::uint64_t offset,
        std::size_t length = 0)
    {
        entries_.push_back(storage_io_entry{
            .kind = storage_op_kind::write,
            .target = &f,
            .lease = &lease,
            .length = length == 0 ? lease.size() : std::min(length, lease.size()),
            .offset = offset,
        });
    }

    void add_write_and_sync(file& f, page_lease& lease, std::uint64_t offset,
        std::size_t length = 0)
    {
        entries_.push_back(storage_io_entry{
            .kind = storage_op_kind::write_and_sync,
            .target = &f,
            .lease = &lease,
            .length = length == 0 ? lease.size() : std::min(length, lease.size()),
            .offset = offset,
        });
    }

    void add_fsync(file& f)
    {
        entries_.push_back(storage_io_entry{
            .kind = storage_op_kind::fsync,
            .target = &f,
        });
    }

    [[nodiscard]] auto entries() const noexcept -> std::span<const storage_io_entry>
    {
        return entries_;
    }

private:
    std::vector<storage_io_entry> entries_;
};

// =============================================================================
// adaptive_disk_scheduler — Zero-config BBR/CoDel-style delay-gradient controller
// =============================================================================

export struct disk_scheduler_options
{
    std::size_t initial_bg_cwnd = 8;
    std::size_t min_bg_cwnd = 1;
    std::size_t max_bg_cwnd = 64;
    std::size_t max_fg_inflight = 256;
    /// Latency multiplier above baseline L_min that signals device queue buildup.
    double target_latency_ratio = 2.0;
    /// Periodic window after which baseline L_min refreshes (BBR ProbeRTT analog).
    std::chrono::milliseconds probe_rtt_window{10000};
    /// Minimum baseline floor (ns) to ignore sub-20us page-cache/tmpfs noise.
    std::uint64_t min_latency_floor_ns = 20'000;
};

export struct disk_scheduler_stats
{
    std::size_t bg_cwnd = 0;
    std::size_t fg_inflight = 0;
    std::size_t wal_inflight = 0;
    std::size_t bg_inflight = 0;
    std::uint64_t min_latency_ns = 0;
    std::uint64_t ewma_latency_ns = 0;
    std::uint64_t fg_completed = 0;
    std::uint64_t wal_completed = 0;
    std::uint64_t bg_completed = 0;
    std::uint64_t bg_throttled = 0;
    std::uint64_t registered_buffer_ops = 0;
};

export class adaptive_disk_scheduler
{
public:
    explicit adaptive_disk_scheduler(io_context& ctx,
        disk_scheduler_options opts = {}) noexcept;
    ~adaptive_disk_scheduler();

    adaptive_disk_scheduler(const adaptive_disk_scheduler&) = delete;
    auto operator=(const adaptive_disk_scheduler&) -> adaptive_disk_scheduler& = delete;

    /// Single-page read using registered fixed buffer when available.
    [[nodiscard]] auto read(file& f, page_lease& lease, std::uint64_t offset,
        std::size_t length = 0, io_priority priority = io_priority::foreground)
        -> task<storage_io_result>;

    /// Single-page write using registered fixed buffer when available.
    [[nodiscard]] auto write(file& f, page_lease& lease, std::uint64_t offset,
        std::size_t length = 0, io_priority priority = io_priority::background)
        -> task<storage_io_result>;

    /// Chained WAL write + fdatasync (single IOSQE_IO_LINK pair on io_uring).
    [[nodiscard]] auto write_and_sync(file& f, page_lease& lease, std::uint64_t offset,
        std::size_t length = 0, io_priority priority = io_priority::wal)
        -> task<storage_io_result>;

    /// Submit a heterogeneous batch in one kernel round-trip (io_uring) or
    /// concurrent platform async fallback.
    [[nodiscard]] auto submit_batch(const storage_io_batch& batch,
        io_priority priority = io_priority::foreground)
        -> task<std::vector<storage_io_result>>;

    /// Manually feed an observed completion latency (ns) into the BBR-style
    /// controller — useful for deterministic testing and custom I/O paths.
    void record_sample(io_priority priority, std::uint64_t latency_ns,
        std::uint64_t now_ns = 0) noexcept;

    [[nodiscard]] auto stats() const noexcept -> disk_scheduler_stats;
    [[nodiscard]] auto current_bg_cwnd() const noexcept -> std::size_t;

private:
    struct admission_waiter
    {
        std::coroutine_handle<> handle{};
        io_priority priority = io_priority::background;
        admission_waiter* next = nullptr;
    };

    struct admission_awaitable
    {
        adaptive_disk_scheduler& sched;
        io_priority priority;
        admission_waiter waiter{};

        auto await_ready() noexcept -> bool;
        auto await_suspend(std::coroutine_handle<> h) noexcept -> bool;
        void await_resume() noexcept {}
    };

    struct permit_guard
    {
        adaptive_disk_scheduler* sched = nullptr;
        io_priority priority = io_priority::foreground;
        std::uint64_t start_ns = 0;

        ~permit_guard() noexcept;
    };

    [[nodiscard]] auto can_admit(io_priority priority) const noexcept -> bool;
    void mark_admitted(io_priority priority) noexcept;
    void release_permit(io_priority priority, std::uint64_t latency_ns) noexcept;
    void wake_eligible_waiters() noexcept;
    [[nodiscard]] static auto now_ns() noexcept -> std::uint64_t;

    io_context& ctx_;
    disk_scheduler_options opts_;

    std::size_t bg_cwnd_ = 8;
    std::size_t fg_inflight_ = 0;
    std::size_t wal_inflight_ = 0;
    std::size_t bg_inflight_ = 0;
    std::size_t good_bg_completions_ = 0;

    std::uint64_t min_latency_ns_ = 0;
    std::uint64_t min_latency_stamp_ns_ = 0;
    std::uint64_t ewma_latency_ns_ = 0;

    std::uint64_t fg_completed_ = 0;
    std::uint64_t wal_completed_ = 0;
    std::uint64_t bg_completed_ = 0;
    std::uint64_t bg_throttled_ = 0;
    std::uint64_t registered_buffer_ops_ = 0;

    admission_waiter* fg_wait_head_ = nullptr;
    admission_waiter* fg_wait_tail_ = nullptr;
    admission_waiter* bg_wait_head_ = nullptr;
    admission_waiter* bg_wait_tail_ = nullptr;
};

} // namespace cnetmod
