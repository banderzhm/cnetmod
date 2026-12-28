module;

#include <cnetmod/config.hpp>

#include <liburing.h>

export module cnetmod.io.platform.io_uring;

import std;
import cnetmod.core.error;
import cnetmod.io.io_context;
import cnetmod.io.io_operation;

namespace cnetmod {

export struct uring_overlapped
{
    std::coroutine_handle<> coroutine{};
    int32_t result = 0;
    std::uint16_t buffer_id = 0;
    void (*completion)(uring_overlapped&, int32_t, std::uint32_t) = nullptr;
    void* completion_context = nullptr;
};

/// Caller-owned cancellation state; retain it until its completion callback.
export struct uring_cancel_request
{
    uring_overlapped operation{};
    uring_overlapped* target{};
    uring_cancel_request* next{};
};

/// Linux io_uring event loop.  The interface keeps the state layout only;
/// platform and syscall logic lives in io_uring_impl.cpp.
export class io_uring_context : public io_context
{
public:
    explicit io_uring_context(unsigned queue_depth = 256);
    explicit io_uring_context(io_context_options options);
    ~io_uring_context() override;

    void run() override;
    [[nodiscard]] auto run_one() -> std::size_t override;
    [[nodiscard]] auto poll() -> std::size_t override;
    void stop() override;
    [[nodiscard]] auto stopped() const noexcept -> bool override;
    [[nodiscard]] auto instance_id() const noexcept -> std::uint64_t;
    [[nodiscard]] auto ring_initialized() const noexcept -> bool;
    /// Retain a resource whose kernel registration belongs to this ring.
    /// Call only from the thread currently driving this context. Resources
    /// are released after io_uring_queue_exit(), so their destructors never
    /// unregister ring state from a foreign thread.
    void retain_owner_resource(std::shared_ptr<void> resource);
    [[nodiscard]] auto native_ring() noexcept -> ::io_uring*;
    void restart() override;
    [[nodiscard]] auto get_sqe() -> ::io_uring_sqe*;
    [[nodiscard]] auto prepare_sqe() -> ::io_uring_sqe*;
    /// Prepared operations retain their buffers until CQE completion. Submission
    /// failures are deferred (zero submitted); inspect submission_error().
    [[nodiscard]] auto flush() -> std::expected<int, std::error_code>;
    /// Submit once at least `threshold` SQEs are pending. A zero threshold is
    /// invalid and returns invalid_argument without touching the ring.
    [[nodiscard]] auto flush(unsigned threshold)
        -> std::expected<int, std::error_code>;
    [[nodiscard]] auto flush_pending() -> std::expected<int, std::error_code>;
    [[nodiscard]] auto submit_batch_size() const noexcept -> unsigned;
    /// Explicit synchronous submission reports errors without retiring SQEs.
    /// The caller must retain every queued operation even when this fails.
    [[nodiscard]] auto submit() -> std::expected<int, std::error_code>;
    /// Owner-thread diagnostic, cleared by successful submission. Fatal errors
    /// stop the reactor without completing queued operations: stopped() does not
    /// permit destroying their frames/buffers. Keep them alive through external
    /// ring repair, restart and completion draining, or the context's teardown
    /// contract. No general fatal-ring recovery is provided here.
    [[nodiscard]] auto submission_error() const noexcept -> std::error_code;
    /// Owner-thread only. SQ pressure never discards a cancellation request.
    void enqueue_cancel(uring_cancel_request& request);
    /// Defer a caller-owned continuation until the current CQ batch has been
    /// fully dispatched. Owner-thread only; unlike post_node_raw this does not
    /// write the wake pipe.
    void defer_completion(post_node& continuation) noexcept;
    /// Schedule a userspace timer on this owning io_uring worker loop without
    /// submitting a kernel IORING_OP_TIMEOUT SQE/CQE. Owner-thread only.
    void schedule_timer(std::uint64_t deadline_ns, std::coroutine_handle<> handle);
    void schedule_timer_callback(std::uint64_t deadline_ns,
        void (*callback)(void*) noexcept, void* context);
    auto try_schedule_local_timer(std::uint64_t delay_ns,
        std::coroutine_handle<> handle,
        void* inline_storage, std::size_t storage_size) -> bool override;
    /// Current CLOCK_MONOTONIC timestamp in nanoseconds (vDSO fast path).
    [[nodiscard]] static auto monotonic_now_ns() noexcept -> std::uint64_t;

protected:
    void wake() override;

private:
    static constexpr unsigned max_cqe_batch_ = 64;
    static constexpr unsigned default_cqe_tick_limit_ = 256;
    static constexpr unsigned max_cqe_tick_limit_ = 4096;
    static constexpr unsigned default_submit_batch_size_ = 16;
    static constexpr unsigned max_submit_batch_size_ = 128;

    static auto submit_batch_size_from_env() noexcept -> unsigned;
    static auto env_enabled(const char* name, bool default_value) noexcept -> bool;
    static auto cqe_tick_limit_from_env() noexcept -> unsigned;
    /// Create the ring on its driving thread. SINGLE_ISSUER designates the
    /// creating task as the only legal submitter.
    void ensure_ring();
    [[nodiscard]] auto submit_pending() -> std::expected<int, std::error_code>;
    auto run_one_impl(bool blocking) -> std::size_t;
    void submit_wake_read();
    void drain_cancellations();
    auto drain_deferred_completions() noexcept -> std::size_t;
    auto drain_expired_timers() noexcept -> std::size_t;

    struct uring_timer_entry
    {
        std::uint64_t deadline_ns{};
        std::coroutine_handle<> handle{};
        void (*callback)(void*) noexcept{};
        void* context{};
    };
    [[nodiscard]] auto has_timers() const noexcept -> bool
    {
        return has_timers_;
    }
    [[nodiscard]] auto next_timer_deadline() const noexcept -> std::uint64_t
    {
        if (fifo_timers_.empty())
            return timers_.front().deadline_ns;
        if (timers_.empty())
            return fifo_timers_.front().deadline_ns;
        return std::min(fifo_timers_.front().deadline_ns, timers_.front().deadline_ns);
    }

    ::io_uring ring_{};
    std::atomic<bool> stopped_{false};
    bool initialized_ = false;
    bool defer_taskrun_enabled_ = false;
    bool ring_fd_registered_ = false;
    unsigned queue_depth_ = 256;
    int pipe_fds_[2] = {-1, -1};
    char pipe_buf_ = 0;
    // Startup settings fit before the aligned completion state.
    bool sqpoll_ = false;
    unsigned sqpoll_idle_ms_ = 20;
    uring_overlapped wake_ov_{};
    bool wake_read_pending_ = false;
    bool owner_wake_pending_ = false;
    unsigned pending_sqes_ = 0;
    std::error_code submission_error_{};
    uring_cancel_request* cancel_head_{};
    uring_cancel_request* cancel_tail_{};
    post_node* deferred_completion_head_{};
    unsigned submit_batch_size_ = default_submit_batch_size_;
    unsigned cqe_tick_limit_ = default_cqe_tick_limit_;
    std::vector<std::shared_ptr<void>> owner_resources_;
    inline static std::atomic<std::uint64_t> next_instance_id_{0};
    std::uint64_t instance_id_ = 0;
    bool has_timers_ = false;
    std::deque<uring_timer_entry> fifo_timers_;
    std::vector<uring_timer_entry> timers_;
};

} // namespace cnetmod
