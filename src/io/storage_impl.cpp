/// cnetmod.io.storage — Implementation

module;

#include <cnetmod/config.hpp>

#ifdef CNETMOD_PLATFORM_WINDOWS
    #include <malloc.h>
#else
    #include <cstdlib>
    #include <errno.h>
    #include <sys/uio.h>
#endif

#ifdef CNETMOD_HAS_IO_URING
    #include <liburing.h>
#endif

module cnetmod.io.storage;

import std;
import cnetmod.core.error;
import cnetmod.core.buffer;
import cnetmod.core.file;
import cnetmod.io.io_context;
import cnetmod.coro.task;
import cnetmod.executor.async_op;
#ifdef CNETMOD_HAS_IO_URING
import cnetmod.io.platform.io_uring;
#endif

namespace cnetmod {

namespace {

auto round_up_pow2(std::size_t value, std::size_t alignment) noexcept -> std::size_t
{
    return (value + alignment - 1U) & ~(alignment - 1U);
}

auto allocate_aligned_slab(std::size_t total_bytes, std::size_t alignment) noexcept -> std::byte*
{
#ifdef CNETMOD_PLATFORM_WINDOWS
    return static_cast<std::byte*>(::_aligned_malloc(total_bytes, alignment));
#else
    void* ptr = nullptr;
    if (::posix_memalign(&ptr, alignment, total_bytes) != 0)
        return nullptr;
    return static_cast<std::byte*>(ptr);
#endif
}

void free_aligned_slab(std::byte* ptr) noexcept
{
    if (ptr == nullptr)
        return;
#ifdef CNETMOD_PLATFORM_WINDOWS
    ::_aligned_free(ptr);
#else
    std::free(ptr);
#endif
}

} // namespace

// =============================================================================
// page_lease::slab_state
// =============================================================================

struct page_lease::slab_state
{
    struct waiter_node
    {
        std::coroutine_handle<> handle{};
        std::uint16_t assigned_slot = 0;
        bool has_slot = false;
        waiter_node* next = nullptr;
    };

    std::byte* memory = nullptr;
    std::size_t page_size = 4096;
    std::size_t capacity = 0;
    bool allow_register = true;
    bool register_attempted = false;
    bool registered = false;
    std::uint64_t ring_id = 0;
    std::vector<std::uint16_t> free_slots;
    waiter_node* wait_head = nullptr;
    waiter_node* wait_tail = nullptr;

    ~slab_state()
    {
        free_aligned_slab(memory);
        memory = nullptr;
    }

    auto try_register_on_driving_thread(const std::shared_ptr<slab_state>& self,
        io_context& ctx) noexcept -> bool
    {
        if (registered)
            return true;
        if (!allow_register || register_attempted)
            return false;
#ifdef CNETMOD_HAS_IO_URING
        auto* uring_ctx = dynamic_cast<io_uring_context*>(&ctx);
        if (uring_ctx == nullptr || !uring_ctx->running_in_this_thread())
            return false;
        register_attempted = true;
        if (auto* ring = uring_ctx->native_ring())
        {
            std::vector<::iovec> iovs(capacity);
            for (std::size_t i = 0; i < capacity; ++i)
            {
                iovs[i].iov_base = memory + i * page_size;
                iovs[i].iov_len = page_size;
            }
            if (::io_uring_register_buffers(ring, iovs.data(),
                    static_cast<unsigned>(iovs.size())) == 0)
            {
                registered = true;
                ring_id = uring_ctx->instance_id();
                uring_ctx->retain_owner_resource(self);
                return true;
            }
        }
#else
        (void)self;
        (void)ctx;
        register_attempted = true;
#endif
        return false;
    }

    auto pop_slot() noexcept -> std::optional<std::uint16_t>
    {
        if (free_slots.empty())
            return std::nullopt;
        const auto idx = free_slots.back();
        free_slots.pop_back();
        return idx;
    }

    void release_slot(std::uint16_t idx) noexcept
    {
        if (wait_head != nullptr)
        {
            auto* w = wait_head;
            wait_head = w->next;
            if (wait_head == nullptr)
                wait_tail = nullptr;
            w->assigned_slot = idx;
            w->has_slot = true;
            auto h = w->handle;
            w->handle = {};
            if (h)
                h.resume();
            return;
        }
        free_slots.push_back(idx);
    }
};

// =============================================================================
// page_lease
// =============================================================================

page_lease::page_lease(std::shared_ptr<slab_state> slab, std::byte* ptr,
    std::size_t sz, std::uint16_t index, bool reg, std::uint64_t ring_id) noexcept
    : slab_(std::move(slab))
    , data_(ptr)
    , size_(sz)
    , buf_index_(index)
    , registered_(reg)
    , ring_id_(ring_id)
{}

page_lease::~page_lease()
{
    reset();
}

page_lease::page_lease(page_lease&& other) noexcept
    : slab_(std::move(other.slab_))
    , data_(std::exchange(other.data_, nullptr))
    , size_(std::exchange(other.size_, 0))
    , buf_index_(std::exchange(other.buf_index_, 0))
    , registered_(std::exchange(other.registered_, false))
    , ring_id_(std::exchange(other.ring_id_, 0))
{}

auto page_lease::operator=(page_lease&& other) noexcept -> page_lease&
{
    if (this != &other)
    {
        reset();
        slab_ = std::move(other.slab_);
        data_ = std::exchange(other.data_, nullptr);
        size_ = std::exchange(other.size_, 0);
        buf_index_ = std::exchange(other.buf_index_, 0);
        registered_ = std::exchange(other.registered_, false);
        ring_id_ = std::exchange(other.ring_id_, 0);
    }
    return *this;
}

void page_lease::reset() noexcept
{
    if (slab_ && data_ != nullptr)
    {
        auto slab = std::move(slab_);
        const auto idx = buf_index_;
        data_ = nullptr;
        size_ = 0;
        buf_index_ = 0;
        registered_ = false;
        ring_id_ = 0;
        slab->release_slot(idx);
    }
    else
    {
        slab_.reset();
        data_ = nullptr;
        size_ = 0;
        buf_index_ = 0;
        registered_ = false;
        ring_id_ = 0;
    }
}

auto page_lease::ensure_ring_registered(io_context& ctx) noexcept -> bool
{
    if (!slab_ || data_ == nullptr)
        return false;
    if (slab_->try_register_on_driving_thread(slab_, ctx))
    {
        registered_ = true;
        ring_id_ = slab_->ring_id;
        return true;
    }
    return false;
}

// =============================================================================
// registered_page_pool
// =============================================================================

registered_page_pool::registered_page_pool(io_context& ctx, page_pool_options opts)
{
    const std::size_t align = std::max<std::size_t>(
        4096U, std::bit_ceil(std::max<std::size_t>(opts.alignment, sizeof(void*))));
    const std::size_t page_sz = round_up_pow2(std::max<std::size_t>(opts.page_size, align), align);
    const std::size_t count = std::clamp<std::size_t>(opts.page_count, 1U, 16384U);

    auto slab = std::make_shared<page_lease::slab_state>();
    slab->page_size = page_sz;
    slab->capacity = count;
    slab->allow_register = opts.register_with_ring;
    slab->memory = allocate_aligned_slab(page_sz * count, align);
    if (slab->memory == nullptr)
        throw std::bad_alloc{};

    slab->free_slots.reserve(count);
    for (std::size_t i = count; i > 0; --i)
        slab->free_slots.push_back(static_cast<std::uint16_t>(i - 1U));

    (void)slab->try_register_on_driving_thread(slab, ctx);
    slab_ = std::move(slab);
}

registered_page_pool::~registered_page_pool() = default;
registered_page_pool::registered_page_pool(registered_page_pool&&) noexcept = default;
auto registered_page_pool::operator=(registered_page_pool&&) noexcept
    -> registered_page_pool& = default;

auto registered_page_pool::try_acquire() noexcept -> page_lease
{
    if (!slab_)
        return {};
    auto idx = slab_->pop_slot();
    if (!idx)
        return {};
    return page_lease{
        slab_,
        slab_->memory + static_cast<std::size_t>(*idx) * slab_->page_size,
        slab_->page_size,
        *idx,
        slab_->registered,
        slab_->ring_id,
    };
}

auto registered_page_pool::acquire() -> task<page_lease>
{
    if (auto immediate = try_acquire())
        co_return immediate;

    struct lease_awaitable
    {
        page_lease::slab_state& slab;
        page_lease::slab_state::waiter_node node{};

        auto await_ready() noexcept -> bool
        {
            if (auto idx = slab.pop_slot())
            {
                node.assigned_slot = *idx;
                node.has_slot = true;
                return true;
            }
            return false;
        }

        auto await_suspend(std::coroutine_handle<> h) noexcept -> bool
        {
            node.handle = h;
            node.next = nullptr;
            if (slab.wait_tail == nullptr)
            {
                slab.wait_head = &node;
                slab.wait_tail = &node;
            }
            else
            {
                slab.wait_tail->next = &node;
                slab.wait_tail = &node;
            }
            return true;
        }

        auto await_resume() noexcept -> std::uint16_t
        {
            return node.assigned_slot;
        }
    };

    const auto idx = co_await lease_awaitable{*slab_};
    co_return page_lease{
        slab_,
        slab_->memory + static_cast<std::size_t>(idx) * slab_->page_size,
        slab_->page_size,
        idx,
        slab_->registered,
        slab_->ring_id,
    };
}

auto registered_page_pool::page_size() const noexcept -> std::size_t
{
    return slab_ ? slab_->page_size : 0;
}

auto registered_page_pool::capacity() const noexcept -> std::size_t
{
    return slab_ ? slab_->capacity : 0;
}

auto registered_page_pool::available() const noexcept -> std::size_t
{
    return slab_ ? slab_->free_slots.size() : 0;
}

auto registered_page_pool::is_ring_registered() const noexcept -> bool
{
    return slab_ ? slab_->registered : false;
}

// =============================================================================
// Low-level io_uring fixed-buffer & linked-SQE batch execution
// =============================================================================

namespace {

#ifdef CNETMOD_HAS_IO_URING
struct uring_storage_batch_state
{
    std::vector<storage_io_result> results;
    std::size_t remaining = 0;
    std::coroutine_handle<> waiter{};
};

struct uring_storage_op_slot
{
    uring_overlapped ov{};
    uring_storage_batch_state* state = nullptr;
    std::size_t result_index = 0;
    bool is_linked_fsync = false;
};

void complete_storage_op(uring_overlapped& ov, int32_t res, std::uint32_t) noexcept
{
    auto& slot = *static_cast<uring_storage_op_slot*>(ov.completion_context);
    auto& state = *slot.state;
    auto& out = state.results[slot.result_index];

    if (slot.is_linked_fsync)
    {
        // Only overwrite the paired write result if fsync failed while write succeeded.
        if (res < 0 && out.has_value())
            out = std::unexpected(make_error_code(from_native_error(-res)));
    }
    else
    {
        if (res < 0)
            out = std::unexpected(make_error_code(from_native_error(-res)));
        else
            out = static_cast<std::size_t>(res);
    }

    if (--state.remaining == 0 && state.waiter)
    {
        auto h = state.waiter;
        state.waiter = {};
        h.resume();
    }
}

struct uring_storage_batch_awaiter
{
    uring_storage_batch_state& state;

    auto await_ready() const noexcept -> bool { return state.remaining == 0; }
    auto await_suspend(std::coroutine_handle<> h) noexcept -> bool
    {
        if (state.remaining == 0)
            return false;
        state.waiter = h;
        return true;
    }
    void await_resume() const noexcept {}
};

auto execute_batch_uring(io_uring_context& uring_ctx,
    std::span<const storage_io_entry> entries,
    std::uint64_t& registered_hits) -> task<std::vector<storage_io_result>>
{
    std::vector<storage_io_result> all_results;
    all_results.resize(entries.size(), std::size_t{0});

    const std::uint64_t ring_id = uring_ctx.instance_id();
    // Chunk into batches of at most 32 entries (<= 64 SQEs when every entry is write_and_sync)
    constexpr std::size_t max_chunk_entries = 32;

    for (std::size_t base = 0; base < entries.size(); base += max_chunk_entries)
    {
        const std::size_t chunk = std::min(max_chunk_entries, entries.size() - base);
        uring_storage_batch_state state;
        state.results.resize(chunk, std::size_t{0});
        std::vector<uring_storage_op_slot> slots;
        slots.reserve(chunk * 2U);

        for (std::size_t i = 0; i < chunk; ++i)
        {
            const auto& e = entries[base + i];
            if (e.target == nullptr || !e.target->is_open())
            {
                state.results[i] = std::unexpected(make_error_code(errc::invalid_argument));
                continue;
            }
            const int fd = static_cast<int>(e.target->native_handle());
            const bool use_fixed = (e.lease != nullptr && e.lease->valid() &&
                e.lease->is_registered() && e.lease->owner_ring_id() == ring_id);
            void* buf_ptr = (e.lease != nullptr && e.lease->valid())
                ? static_cast<void*>(e.lease->data())
                : e.raw_buffer;

            if (e.kind == storage_op_kind::fsync)
            {
                auto* sqe = uring_ctx.prepare_sqe();
                if (sqe == nullptr)
                {
                    state.results[i] = std::unexpected(make_error_code(errc::no_buffer_space));
                    continue;
                }
                auto& s = slots.emplace_back();
                s.state = &state;
                s.result_index = i;
                s.ov.completion = &complete_storage_op;
                s.ov.completion_context = &s;
                ::io_uring_prep_fsync(sqe, fd, IORING_FSYNC_DATASYNC);
                ::io_uring_sqe_set_data(sqe, &s.ov);
                ++state.remaining;
                continue;
            }

            if (buf_ptr == nullptr || e.length == 0)
            {
                state.results[i] = std::size_t{0};
                continue;
            }

            auto* sqe = uring_ctx.prepare_sqe();
            if (sqe == nullptr)
            {
                state.results[i] = std::unexpected(make_error_code(errc::no_buffer_space));
                continue;
            }
            auto& s = slots.emplace_back();
            s.state = &state;
            s.result_index = i;
            s.ov.completion = &complete_storage_op;
            s.ov.completion_context = &s;

            if (e.kind == storage_op_kind::read)
            {
                if (use_fixed)
                {
                    ::io_uring_prep_read_fixed(sqe, fd, buf_ptr,
                        static_cast<unsigned>(e.length), e.offset, e.lease->buf_index());
                    ++registered_hits;
                }
                else
                {
                    ::io_uring_prep_read(sqe, fd, buf_ptr,
                        static_cast<unsigned>(e.length), e.offset);
                }
                ::io_uring_sqe_set_data(sqe, &s.ov);
                ++state.remaining;
            }
            else if (e.kind == storage_op_kind::write || e.kind == storage_op_kind::write_and_sync)
            {
                if (use_fixed)
                {
                    ::io_uring_prep_write_fixed(sqe, fd, buf_ptr,
                        static_cast<unsigned>(e.length), e.offset, e.lease->buf_index());
                    ++registered_hits;
                }
                else
                {
                    ::io_uring_prep_write(sqe, fd, buf_ptr,
                        static_cast<unsigned>(e.length), e.offset);
                }
                ::io_uring_sqe_set_data(sqe, &s.ov);
                ++state.remaining;

                if (e.kind == storage_op_kind::write_and_sync)
                {
                    auto* sqe_sync = uring_ctx.prepare_sqe();
                    if (sqe_sync != nullptr)
                    {
                        sqe->flags |= IOSQE_IO_LINK;
                        auto& s2 = slots.emplace_back();
                        s2.state = &state;
                        s2.result_index = i;
                        s2.is_linked_fsync = true;
                        s2.ov.completion = &complete_storage_op;
                        s2.ov.completion_context = &s2;
                        ::io_uring_prep_fsync(sqe_sync, fd, IORING_FSYNC_DATASYNC);
                        ::io_uring_sqe_set_data(sqe_sync, &s2.ov);
                        ++state.remaining;
                    }
                }
            }
        }

        if (state.remaining > 0)
        {
            auto submitted = uring_ctx.submit();
            if (!submitted)
            {
                for (std::size_t i = 0; i < chunk; ++i)
                    all_results[base + i] = std::unexpected(submitted.error());
                continue;
            }
            co_await uring_storage_batch_awaiter{state};
        }

        for (std::size_t i = 0; i < chunk; ++i)
            all_results[base + i] = std::move(state.results[i]);
    }

    co_return all_results;
}
#endif

auto execute_batch_fallback(io_context& ctx,
    std::span<const storage_io_entry> entries)
    -> task<std::vector<storage_io_result>>
{
    std::vector<storage_io_result> results;
    results.reserve(entries.size());
    for (const auto& e : entries)
    {
        if (e.target == nullptr || !e.target->is_open())
        {
            results.emplace_back(std::unexpected(make_error_code(errc::invalid_argument)));
            continue;
        }
        void* buf_ptr = (e.lease != nullptr && e.lease->valid())
            ? static_cast<void*>(e.lease->data())
            : e.raw_buffer;

        if (e.kind == storage_op_kind::fsync)
        {
            auto r = co_await async_file_flush(ctx, *e.target);
            if (!r)
                results.emplace_back(std::unexpected(r.error()));
            else
                results.emplace_back(std::size_t{0});
        }
        else if (e.kind == storage_op_kind::read)
        {
            results.emplace_back(co_await async_file_read(
                ctx, *e.target, mutable_buffer{buf_ptr, e.length}, e.offset));
        }
        else if (e.kind == storage_op_kind::write)
        {
            results.emplace_back(co_await async_file_write(
                ctx, *e.target, const_buffer{buf_ptr, e.length}, e.offset));
        }
        else
        {
            auto wr = co_await async_file_write(
                ctx, *e.target, const_buffer{buf_ptr, e.length}, e.offset);
            if (!wr)
            {
                results.emplace_back(std::unexpected(wr.error()));
                continue;
            }
            auto sr = co_await async_file_flush(ctx, *e.target);
            if (!sr)
                results.emplace_back(std::unexpected(sr.error()));
            else
                results.emplace_back(*wr);
        }
    }
    co_return results;
}

} // namespace

// =============================================================================
// adaptive_disk_scheduler
// =============================================================================

adaptive_disk_scheduler::adaptive_disk_scheduler(io_context& ctx,
    disk_scheduler_options opts) noexcept
    : ctx_(ctx)
    , opts_(opts)
    , bg_cwnd_(std::clamp(opts.initial_bg_cwnd,
          std::max<std::size_t>(1U, opts.min_bg_cwnd),
          std::max<std::size_t>(1U, opts.max_bg_cwnd)))
{
    opts_.min_bg_cwnd = std::max<std::size_t>(1U, opts_.min_bg_cwnd);
    opts_.max_bg_cwnd = std::max<std::size_t>(opts_.min_bg_cwnd, opts_.max_bg_cwnd);
    opts_.max_fg_inflight = std::max<std::size_t>(1U, opts_.max_fg_inflight);
    if (opts_.target_latency_ratio < 1.1)
        opts_.target_latency_ratio = 1.1;
}

adaptive_disk_scheduler::~adaptive_disk_scheduler() = default;

auto adaptive_disk_scheduler::now_ns() noexcept -> std::uint64_t
{
#ifdef CNETMOD_HAS_IO_URING
    return io_uring_context::monotonic_now_ns();
#else
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
#endif
}

auto adaptive_disk_scheduler::can_admit(io_priority priority) const noexcept -> bool
{
    if (priority == io_priority::background)
        return bg_inflight_ < bg_cwnd_;
    return (fg_inflight_ + wal_inflight_) < opts_.max_fg_inflight;
}

void adaptive_disk_scheduler::mark_admitted(io_priority priority) noexcept
{
    if (priority == io_priority::foreground)
        ++fg_inflight_;
    else if (priority == io_priority::wal)
        ++wal_inflight_;
    else
        ++bg_inflight_;
}

auto adaptive_disk_scheduler::admission_awaitable::await_ready() noexcept -> bool
{
    if (sched.can_admit(priority))
    {
        sched.mark_admitted(priority);
        return true;
    }
    if (priority == io_priority::background)
        ++sched.bg_throttled_;
    return false;
}

auto adaptive_disk_scheduler::admission_awaitable::await_suspend(
    std::coroutine_handle<> h) noexcept -> bool
{
    if (sched.can_admit(priority))
    {
        sched.mark_admitted(priority);
        return false;
    }
    waiter.handle = h;
    waiter.priority = priority;
    waiter.next = nullptr;
    if (priority == io_priority::background)
    {
        if (sched.bg_wait_tail_ == nullptr)
        {
            sched.bg_wait_head_ = &waiter;
            sched.bg_wait_tail_ = &waiter;
        }
        else
        {
            sched.bg_wait_tail_->next = &waiter;
            sched.bg_wait_tail_ = &waiter;
        }
    }
    else
    {
        if (sched.fg_wait_tail_ == nullptr)
        {
            sched.fg_wait_head_ = &waiter;
            sched.fg_wait_tail_ = &waiter;
        }
        else
        {
            sched.fg_wait_tail_->next = &waiter;
            sched.fg_wait_tail_ = &waiter;
        }
    }
    return true;
}

adaptive_disk_scheduler::permit_guard::~permit_guard() noexcept
{
    if (sched != nullptr)
    {
        const auto end = adaptive_disk_scheduler::now_ns();
        const auto elapsed = end >= start_ns ? (end - start_ns) : 0U;
        sched->release_permit(priority, elapsed);
    }
}

void adaptive_disk_scheduler::record_sample(io_priority priority,
    std::uint64_t latency_ns, std::uint64_t sample_now_ns) noexcept
{
    const std::uint64_t t = sample_now_ns != 0 ? sample_now_ns : now_ns();
    const std::uint64_t floored = std::max(latency_ns, opts_.min_latency_floor_ns);
    const std::uint64_t window_ns = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            opts_.probe_rtt_window).count());

    // BBR ProbeRTT-like periodic min-latency window refresh
    if (min_latency_ns_ == 0 || floored < min_latency_ns_ ||
        (window_ns > 0 && t > min_latency_stamp_ns_ && (t - min_latency_stamp_ns_) >= window_ns))
    {
        min_latency_ns_ = floored;
        min_latency_stamp_ns_ = t;
    }

    if (ewma_latency_ns_ == 0)
        ewma_latency_ns_ = floored;
    else
        ewma_latency_ns_ = (ewma_latency_ns_ * 7U + floored) / 8U;

    const auto threshold = static_cast<std::uint64_t>(
        static_cast<double>(min_latency_ns_) * opts_.target_latency_ratio);

    const bool latency_spike = (floored > threshold) ||
        (ewma_latency_ns_ > threshold && (fg_inflight_ > 0 || wal_inflight_ > 0 ||
            priority != io_priority::background));

    if (latency_spike)
    {
        // Multiplicative decrease (MD) to drain device queue immediately
        bg_cwnd_ = std::max(opts_.min_bg_cwnd, bg_cwnd_ / 2U);
        good_bg_completions_ = 0;
    }
    else if (priority == io_priority::background)
    {
        // Additive increase (AI): +1 per full healthy window of background completions
        if (++good_bg_completions_ >= bg_cwnd_)
        {
            bg_cwnd_ = std::min(opts_.max_bg_cwnd, bg_cwnd_ + 1U);
            good_bg_completions_ = 0;
        }
    }
}

void adaptive_disk_scheduler::release_permit(io_priority priority,
    std::uint64_t latency_ns) noexcept
{
    if (priority == io_priority::foreground)
    {
        if (fg_inflight_ > 0) --fg_inflight_;
        ++fg_completed_;
    }
    else if (priority == io_priority::wal)
    {
        if (wal_inflight_ > 0) --wal_inflight_;
        ++wal_completed_;
    }
    else
    {
        if (bg_inflight_ > 0) --bg_inflight_;
        ++bg_completed_;
    }

    record_sample(priority, latency_ns);
    wake_eligible_waiters();
}

void adaptive_disk_scheduler::wake_eligible_waiters() noexcept
{
    // Always prioritize foreground & WAL waiters before background waiters
    while (fg_wait_head_ != nullptr &&
        (fg_inflight_ + wal_inflight_) < opts_.max_fg_inflight)
    {
        auto* w = fg_wait_head_;
        fg_wait_head_ = w->next;
        if (fg_wait_head_ == nullptr)
            fg_wait_tail_ = nullptr;
        mark_admitted(w->priority);
        auto h = w->handle;
        w->handle = {};
        if (h)
            h.resume();
    }

    while (bg_wait_head_ != nullptr && bg_inflight_ < bg_cwnd_)
    {
        auto* w = bg_wait_head_;
        bg_wait_head_ = w->next;
        if (bg_wait_head_ == nullptr)
            bg_wait_tail_ = nullptr;
        mark_admitted(io_priority::background);
        auto h = w->handle;
        w->handle = {};
        if (h)
            h.resume();
    }
}

auto adaptive_disk_scheduler::read(file& f, page_lease& lease,
    std::uint64_t offset, std::size_t length, io_priority priority)
    -> task<storage_io_result>
{
    storage_io_batch batch{1};
    batch.add_read(f, lease, offset, length);
    auto res = co_await submit_batch(batch, priority);
    co_return res.empty() ? storage_io_result{std::size_t{0}} : std::move(res[0]);
}

auto adaptive_disk_scheduler::write(file& f, page_lease& lease,
    std::uint64_t offset, std::size_t length, io_priority priority)
    -> task<storage_io_result>
{
    storage_io_batch batch{1};
    batch.add_write(f, lease, offset, length);
    auto res = co_await submit_batch(batch, priority);
    co_return res.empty() ? storage_io_result{std::size_t{0}} : std::move(res[0]);
}

auto adaptive_disk_scheduler::write_and_sync(file& f, page_lease& lease,
    std::uint64_t offset, std::size_t length, io_priority priority)
    -> task<storage_io_result>
{
    storage_io_batch batch{1};
    batch.add_write_and_sync(f, lease, offset, length);
    auto res = co_await submit_batch(batch, priority);
    co_return res.empty() ? storage_io_result{std::size_t{0}} : std::move(res[0]);
}

auto adaptive_disk_scheduler::submit_batch(const storage_io_batch& batch,
    io_priority priority) -> task<std::vector<storage_io_result>>
{
    if (batch.empty())
        co_return std::vector<storage_io_result>{};

    co_await admission_awaitable{*this, priority};
    permit_guard guard{this, priority, now_ns()};

#ifdef CNETMOD_HAS_IO_URING
    if (auto* uring_ctx = dynamic_cast<io_uring_context*>(&ctx_))
    {
        for (const auto& e : batch.entries())
        {
            if (e.lease != nullptr && e.lease->valid() && !e.lease->is_registered())
                (void)e.lease->ensure_ring_registered(ctx_);
        }
        co_return co_await execute_batch_uring(*uring_ctx, batch.entries(),
            registered_buffer_ops_);
    }
#endif

    co_return co_await execute_batch_fallback(ctx_, batch.entries());
}

auto adaptive_disk_scheduler::stats() const noexcept -> disk_scheduler_stats
{
    return disk_scheduler_stats{
        .bg_cwnd = bg_cwnd_,
        .fg_inflight = fg_inflight_,
        .wal_inflight = wal_inflight_,
        .bg_inflight = bg_inflight_,
        .min_latency_ns = min_latency_ns_,
        .ewma_latency_ns = ewma_latency_ns_,
        .fg_completed = fg_completed_,
        .wal_completed = wal_completed_,
        .bg_completed = bg_completed_,
        .bg_throttled = bg_throttled_,
        .registered_buffer_ops = registered_buffer_ops_,
    };
}

auto adaptive_disk_scheduler::current_bg_cwnd() const noexcept -> std::size_t
{
    return bg_cwnd_;
}

} // namespace cnetmod
