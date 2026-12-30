export module cnetmod.coro.cancel;

import std;
import cnetmod.utils.concurrent_containers.atomic_rw_latch;

namespace cnetmod {

/// Why a cancellable operation was stopped. The first cancellation wins.
export enum class cancellation_reason : std::uint8_t
{
    none,
    caller_cancelled,
    deadline_exceeded,
};

// =============================================================================
// cancel_token — Async operation cancellation handle
// =============================================================================

/// Cancellable async operation handle
/// Usage:
///   cancel_token token;
///   auto t = async_read(ctx, sock, buf, token);  // Read with cancel
///   // In another coroutine or thread:
///   token.cancel();  // Request cancellation
///
/// Note: cancel_token is not copyable/movable (address stability), can be reused via reset()
export class cancel_token
{
public:
    cancel_token() = default;
    ~cancel_token() = default;

    // Not copyable/movable (awaiter stores pointer to token)
    cancel_token(const cancel_token&) = delete;
    cancel_token& operator=(const cancel_token&) = delete;

    /// Request cancellation. Thread-safe, can be called from any thread.
    /// If there's a pending operation, will cancel it via platform-specific mechanism.
    /// Safe to call multiple times (only first call takes effect).
    void cancel() noexcept;

    /**
     * @brief Records caller cancellation without invoking the platform adapter.
     *
     * Event-loop owners use this operation to publish cancellation immediately
     * and marshal kernel interaction onto the owning thread. A later call to
     * dispatch_cancel() invokes the registered adapter at most once.
     */
    void request_cancel() noexcept;

    /**
     * @brief Dispatches a previously requested cancellation at most once.
     */
    void dispatch_cancel() noexcept;

    /// Independent RAII subscriptions for fan-out. Does not occupy the I/O callback slot.
    [[nodiscard]] auto child_stop_token() -> std::stop_token;

    /// Request cancellation because the enclosing deadline elapsed.
    /// This is separate from `cancel()` so callers can map a deadline to a
    /// timeout response without losing an explicit caller cancellation.
    void cancel_due_to_deadline() noexcept;

    /// Whether cancellation has been requested
    [[nodiscard]] auto is_cancelled() const noexcept -> bool;

    [[nodiscard]] auto reason() const noexcept -> cancellation_reason;

    /// Reset token (reuse for next operation)
    /// Prerequisite: no pending operation currently
    void reset() noexcept;

    /**
     * @brief Publishes an operation whose cancellation notification only queues work.
     * Returns false if cancellation was already requested. The callback must not
     * reenter this token; completion and cancellation arbitrate the same registration.
     */
    [[nodiscard]] auto register_callback(void* operation, void (*notify)(void*) noexcept) noexcept -> bool;

    /**
     * @brief Claims normal completion; false means cancellation owns completion.
     */
    [[nodiscard]] auto complete_callback(void* operation) noexcept -> bool;

    /**
     * @brief Retires a cancelled registration after its queued completion runs.
     * Pending remains true until this owner-thread acknowledgement.
     */
    void finish_callback(void* operation) noexcept;

    // =================================================================
    // Following fields are set internally by platform awaiter, users should not manipulate directly
    // =================================================================

    std::atomic<bool> cancelled_{false}; // Whether cancellation has been requested
    std::atomic<cancellation_reason> reason_{cancellation_reason::none};
    std::atomic<bool> pending_{false}; // Whether an operation is pending

    /// Platform-specific cancel function (set by cancel awaiter)
    void (*cancel_fn_)(cancel_token&) noexcept = nullptr;

    void* ctx_{};                         // Platform context pointer (epoll_context*/io_uring_context*)
    void* io_handle_{};                   // IOCP: HANDLE (socket/file)
    void* overlapped_{};                  // IOCP: OVERLAPPED* / io_uring: uring_overlapped*
    int fd_{-1};                          // epoll/kqueue: file descriptor
    std::int16_t filter_{0};              // kqueue: EVFILT_READ / EVFILT_WRITE
    std::coroutine_handle<> coroutine_{}; // epoll/kqueue: suspended coroutine

private:
    auto dispatch_callback() noexcept -> bool;
    concurrent_containers::atomic_rw_latch callback_latch_;
    std::stop_source children_{std::nostopstate};
    void* callback_operation_{};
    void (*callback_notify_)(void*) noexcept = nullptr;
    bool callback_mode_ = false;
    std::atomic<bool> cancel_dispatched_{false};
};

} // namespace cnetmod
