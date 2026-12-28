module;

#include <cnetmod/config.hpp>

#include <cstdlib>
#include <errno.h>
#include <fcntl.h>
#include <liburing.h>
#include <new>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

module cnetmod.io.platform.io_uring;

import std;
import cnetmod.core.log;

namespace cnetmod {
namespace {
    // Keep SQPOLL pressure handling out of the common acquisition path.
    [[gnu::cold, gnu::noinline]] auto acquire_sqpoll_capacity(
        io_uring_context& context, ::io_uring& ring, std::error_code& error)
        -> ::io_uring_sqe*
    {
        if (auto published = context.submit(); !published)
        {
            const auto value = published.error().value();
            if (value != EINTR && value != EAGAIN && value != EBUSY)
                return nullptr;
        }
        int result;
        do
            result = ::io_uring_sqring_wait(&ring);
        while (result == -EINTR);
        if (result < 0)
        {
            error = std::error_code(-result, std::generic_category());
            return nullptr;
        }
        error.clear();
        return ::io_uring_get_sqe(&ring);
    }
} // namespace

io_uring_context::io_uring_context(unsigned queue_depth)
    : instance_id_(next_instance_id_.fetch_add(1, std::memory_order_relaxed))
{
    queue_depth_ = queue_depth;
    sqpoll_ = env_enabled("CNETMOD_IOURING_SQPOLL", false);
    submit_batch_size_ = submit_batch_size_from_env();
    cqe_tick_limit_ = cqe_tick_limit_from_env();
    if (::pipe2(pipe_fds_, O_NONBLOCK | O_CLOEXEC) < 0)
        throw std::system_error(errno, std::generic_category(), "pipe2 failed");
}

io_uring_context::io_uring_context(io_context_options options)
    : io_uring_context(options.queue_depth)
{
    sqpoll_ = options.sqpoll;
    sqpoll_idle_ms_ = options.sqpoll_idle_ms;
    if (options.submit_batch_size > 0U)
        submit_batch_size_ = std::min(options.submit_batch_size, max_submit_batch_size_);
    if (options.cqe_tick_limit > 0U)
        cqe_tick_limit_ = std::min(options.cqe_tick_limit, max_cqe_tick_limit_);
}

void io_uring_context::ensure_ring()
{
    if (initialized_)
        return;

    int ret = 0;
    bool defer_taskrun_enabled = false;
#ifdef IORING_SETUP_CQSIZE
    const auto try_init = [this](unsigned flags)
    {
        ::io_uring_params params{};
        params.flags = IORING_SETUP_CQSIZE | flags;
        params.cq_entries = queue_depth_ * 2;
        return ::io_uring_queue_init_params(queue_depth_, &ring_, &params);
    };

    bool attempted = false;
    if (sqpoll_)
    {
        ::io_uring_params params{};
        params.flags = IORING_SETUP_CQSIZE | IORING_SETUP_SQPOLL;
        params.cq_entries = queue_depth_ * 2;
        params.sq_thread_idle = sqpoll_idle_ms_;
        ret = ::io_uring_queue_init_params(queue_depth_, &ring_, &params);
        if (ret < 0)
            throw std::system_error(-ret, std::generic_category(),
                "io_uring SQPOLL initialization failed");
        attempted = true;
    }
    #ifdef IORING_SETUP_COOP_TASKRUN
    const auto coop_taskrun =
        env_enabled("CNETMOD_IOURING_COOP_TASKRUN", true);
    #endif

    #if defined(IORING_SETUP_SINGLE_ISSUER) && defined(IORING_SETUP_DEFER_TASKRUN)
    // A task may be resumed once before run() to submit its initial operation,
    // then the context may be driven by another thread. SINGLE_ISSUER names
    // the creating task, so only enable it after this thread is established as
    // the context owner. Server worker loops enter through run_one_impl() and
    // retain the fast DEFER_TASKRUN path; pre-run submissions use COOP/basic.
    if (!attempted && running_in_this_thread() &&
        env_enabled("CNETMOD_IOURING_DEFER_TASKRUN", true))
    {
        unsigned flags = IORING_SETUP_SINGLE_ISSUER |
            IORING_SETUP_DEFER_TASKRUN;
        #ifdef IORING_SETUP_COOP_TASKRUN
        if (coop_taskrun)
            flags |= IORING_SETUP_COOP_TASKRUN;
        #endif
        ret = try_init(flags);
        attempted = true;
        defer_taskrun_enabled = ret >= 0;
    }
    #endif

    #ifdef IORING_SETUP_COOP_TASKRUN
    if ((!attempted || ret == -EINVAL || ret == -EPERM) && coop_taskrun)
    {
        ret = try_init(IORING_SETUP_COOP_TASKRUN);
        attempted = true;
        defer_taskrun_enabled = false;
    }
    #endif
    if (!attempted || ret == -EINVAL || ret == -EPERM)
    {
        ret = try_init(0);
        defer_taskrun_enabled = false;
    }
    if (ret == -EINVAL || ret == -EPERM)
    {
        ret = ::io_uring_queue_init(queue_depth_, &ring_, 0);
        defer_taskrun_enabled = false;
    }
#else
    ret = ::io_uring_queue_init(queue_depth_, &ring_, 0);
#endif
    if (ret < 0)
        throw std::system_error(-ret, std::generic_category(),
            "io_uring_queue_init failed");
    defer_taskrun_enabled_ = defer_taskrun_enabled;
    // Registering the ring descriptor lets liburing submit without resolving
    // the ordinary process fd on every io_uring_enter. Unsupported kernels
    // return an error here and keep the normal descriptor path unchanged.
#ifdef IORING_REGISTER_RING_FDS
    if (env_enabled("CNETMOD_IOURING_REGISTER_RING_FD", true))
        ring_fd_registered_ = ::io_uring_register_ring_fd(&ring_) == 1;
#endif
    initialized_ = true;
}

io_uring_context::~io_uring_context()
{
    if (pipe_fds_[0] >= 0)
        ::close(pipe_fds_[0]);
    if (pipe_fds_[1] >= 0)
        ::close(pipe_fds_[1]);
    if (initialized_)
    {
        if (ring_fd_registered_)
        {
#ifdef IORING_REGISTER_RING_FDS
            (void)::io_uring_unregister_ring_fd(&ring_);
#endif
            ring_fd_registered_ = false;
        }
        ::io_uring_queue_exit(&ring_);
        initialized_ = false;
        defer_taskrun_enabled_ = false;
    }
    // Ring-owned registrations are released only after queue_exit. This is
    // safe even when the context object itself is destroyed by its controller
    // rather than by the worker that drove the ring.
    owner_resources_.clear();
}

void io_uring_context::run()
{
    execution_scope executing{*this};
    while (!stopped_.load(std::memory_order_relaxed))
        run_one_impl(true);
}

auto io_uring_context::run_one() -> std::size_t
{
    execution_scope executing{*this};
    return run_one_impl(true);
}

auto io_uring_context::poll() -> std::size_t
{
    execution_scope executing{*this};
    return run_one_impl(false);
}

void io_uring_context::stop()
{
    stopped_.store(true, std::memory_order_relaxed);
    // Never touch the ring from the stopping thread: stop() is callable from
    // outside the reactor, and a future SINGLE_ISSUER ring rejects foreign
    // submissions. The wake pipe is safe from any thread and the loop
    // re-checks stopped() after every wakeup.
    wake();
}

auto io_uring_context::stopped() const noexcept -> bool
{
    return stopped_.load(std::memory_order_relaxed);
}

auto io_uring_context::instance_id() const noexcept -> std::uint64_t
{
    return instance_id_;
}

auto io_uring_context::ring_initialized() const noexcept -> bool
{
    return initialized_;
}

void io_uring_context::retain_owner_resource(std::shared_ptr<void> resource)
{
    if (!resource)
        return;
    if (!running_in_this_thread())
        throw std::logic_error(
            "io_uring owner resources must be registered by the driving thread");
    owner_resources_.push_back(std::move(resource));
}

auto io_uring_context::native_ring() noexcept -> ::io_uring*
{
    ensure_ring();
    return &ring_;
}

void io_uring_context::restart()
{
    stopped_.store(false, std::memory_order_relaxed);
}

auto io_uring_context::get_sqe() -> ::io_uring_sqe*
{
    ensure_ring();
    return ::io_uring_get_sqe(&ring_);
}

auto io_uring_context::prepare_sqe() -> ::io_uring_sqe*
{
    ensure_ring();
    auto* sqe = ::io_uring_get_sqe(&ring_);
    if (!sqe && (ring_.flags & IORING_SETUP_SQPOLL)) [[unlikely]]
        sqe = acquire_sqpoll_capacity(*this, ring_, submission_error_);
    if (sqe)
        ++pending_sqes_;
    return sqe;
}

auto io_uring_context::flush() -> std::expected<int, std::error_code>
{
    ensure_ring();
    if (pending_sqes_ == 0 || pending_sqes_ < submit_batch_size_)
        return 0;
    const auto result = submit_pending();
    return result ? *result : 0;
}

auto io_uring_context::flush(unsigned threshold)
    -> std::expected<int, std::error_code>
{
    ensure_ring();
    if (threshold == 0)
        return std::unexpected(
            std::make_error_code(std::errc::invalid_argument));
    if (pending_sqes_ == 0 || pending_sqes_ < threshold)
        return 0;
    const auto result = submit_pending();
    return result ? *result : 0;
}

auto io_uring_context::flush_pending() -> std::expected<int, std::error_code>
{
    ensure_ring();
    if (pending_sqes_ == 0)
        return 0;
    const auto result = submit_pending();
    return result ? *result : 0;
}

auto io_uring_context::submit_batch_size() const noexcept -> unsigned
{
    return submit_batch_size_;
}

auto io_uring_context::submit() -> std::expected<int, std::error_code>
{
    ensure_ring();
    return submit_pending();
}

auto io_uring_context::submission_error() const noexcept -> std::error_code
{
    return submission_error_;
}

void io_uring_context::enqueue_cancel(uring_cancel_request& request)
{
    request.next = nullptr;
    if (cancel_tail_)
        cancel_tail_->next = &request;
    else
        cancel_head_ = &request;
    cancel_tail_ = &request;
    drain_cancellations();
}

void io_uring_context::defer_completion(post_node& continuation) noexcept
{
    continuation.next.store(deferred_completion_head_,
        std::memory_order_relaxed);
    deferred_completion_head_ = &continuation;
}

auto io_uring_context::drain_deferred_completions() noexcept -> std::size_t
{
    auto* chain = std::exchange(deferred_completion_head_, nullptr);
    post_node* ordered = nullptr;
    while (chain)
    {
        auto* next = chain->next.load(std::memory_order_relaxed);
        chain->next.store(ordered, std::memory_order_relaxed);
        ordered = chain;
        chain = next;
    }
    std::size_t count{};
    while (ordered)
    {
        auto* node = ordered;
        ordered = node->next.load(std::memory_order_relaxed);
        node->dispatch();
        ++count;
    }
    return count;
}

void io_uring_context::drain_cancellations()
{
    while (cancel_head_)
    {
        auto* sqe = prepare_sqe();
        if (!sqe)
        {
            // Retain the request if submission cannot make room yet. The
            // reactor retries before waiting, including after transient errors.
            if (auto result = submit_pending(); !result)
                return;
            sqe = prepare_sqe();
            if (!sqe)
                return;
        }
        auto* request = cancel_head_;
        cancel_head_ = request->next;
        if (!cancel_head_)
            cancel_tail_ = nullptr;
        request->next = nullptr;
        ::io_uring_prep_cancel(sqe, request->target, 0);
        ::io_uring_sqe_set_data(sqe, &request->operation);
    }
    // Prepared cancellations must not wait for the normal submission threshold.
    if (pending_sqes_ != 0)
        (void)submit_pending();
}

void io_uring_context::wake()
{
    // SQPOLL publishes completions independently of owner-thread enters.
    // Owner posts are dispatched after CQ work without a pipe round trip.
    if (sqpoll_ && running_in_this_thread())
    {
        owner_wake_pending_ = true;
        return;
    }
    const char c = 1;
    auto written = ::write(pipe_fds_[1], &c, 1);
    while (written < 0 && errno == EINTR)
        written = ::write(pipe_fds_[1], &c, 1);
}

auto io_uring_context::submit_batch_size_from_env() noexcept -> unsigned
{
    const auto* text = std::getenv("CNETMOD_IOURING_SUBMIT_BATCH");
    if (!text || *text == '\0')
        return default_submit_batch_size_;
    char* end = nullptr;
    const auto value = std::strtoul(text, &end, 10);
    if (*end != '\0' || value == 0 || value > max_submit_batch_size_)
        return default_submit_batch_size_;
    return static_cast<unsigned>(value);
}

auto io_uring_context::env_enabled(
    const char* name, bool default_value) noexcept -> bool
{
    const auto* value = std::getenv(name);
    if (!value || value[0] == '\0')
        return default_value;
    return value[0] != '0';
}

auto io_uring_context::cqe_tick_limit_from_env() noexcept -> unsigned
{
    const auto* text = std::getenv("CNETMOD_IOURING_CQE_TICK_LIMIT");
    if (!text || *text == '\0')
        return default_cqe_tick_limit_;
    char* end = nullptr;
    const auto value = std::strtoul(text, &end, 10);
    if (*end != '\0' || value < max_cqe_batch_ || value > max_cqe_tick_limit_)
        return default_cqe_tick_limit_;
    return static_cast<unsigned>(value);
}

auto io_uring_context::submit_pending() -> std::expected<int, std::error_code>
{
    const int ret = ::io_uring_submit(&ring_);
    // This explicit submission includes raw get_sqe() entries. Raw acquisition
    // alone does not register them for automatic submission. Retain partially
    // submitted entries and failures once submission has been requested.
    // SQPOLL owns published entries. Only unpublished userspace SQEs need
    // another submit; counting the kernel backlog here prevents CQ waits.
    pending_sqes_ = (ring_.flags & IORING_SETUP_SQPOLL)
        ? ring_.sq.sqe_tail - ring_.sq.sqe_head
        : ::io_uring_sq_ready(&ring_);
    if (ret < 0)
    {
        const auto error = std::error_code(-ret, std::generic_category());
        submission_error_ = error;
        return std::unexpected(error);
    }
    submission_error_.clear();
    return ret;
}

auto io_uring_context::monotonic_now_ns() noexcept -> std::uint64_t
{
    ::timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<std::uint64_t>(ts.tv_sec) * 1'000'000'000ULL +
        static_cast<std::uint64_t>(ts.tv_nsec);
}

void io_uring_context::schedule_timer(std::uint64_t deadline_ns,
    std::coroutine_handle<> handle)
{
    has_timers_ = true;
    // O(1) FIFO fast path for monotonically non-decreasing deadlines (e.g.
    // uniform-delay requests like /delay/10), falling back to min-heap only
    // when an earlier deadline arrives out of order.
    if (fifo_timers_.empty() || deadline_ns >= fifo_timers_.back().deadline_ns)
    {
        fifo_timers_.push_back({deadline_ns, handle, nullptr, nullptr});
        return;
    }
    timers_.push_back({deadline_ns, handle, nullptr, nullptr});
    std::push_heap(timers_.begin(), timers_.end(),
        [](const uring_timer_entry& a, const uring_timer_entry& b) noexcept
        {
            return a.deadline_ns > b.deadline_ns;
        });
}

void io_uring_context::schedule_timer_callback(std::uint64_t deadline_ns,
    void (*callback)(void*) noexcept, void* context)
{
    has_timers_ = true;
    if (fifo_timers_.empty() || deadline_ns >= fifo_timers_.back().deadline_ns)
    {
        fifo_timers_.push_back({deadline_ns, {}, callback, context});
        return;
    }
    timers_.push_back({deadline_ns, {}, callback, context});
    std::push_heap(timers_.begin(), timers_.end(),
        [](const uring_timer_entry& a, const uring_timer_entry& b) noexcept
        {
            return a.deadline_ns > b.deadline_ns;
        });
}

auto io_uring_context::try_schedule_local_timer(std::uint64_t delay_ns,
    std::coroutine_handle<> handle,
    void* inline_storage, std::size_t storage_size) -> bool
{
    struct inline_timeout_op
    {
        uring_overlapped ov{};
        __kernel_timespec ts{};
    };
    static_assert(sizeof(inline_timeout_op) <= 64U);
    if (!running_in_this_thread() || !inline_storage ||
        storage_size < sizeof(inline_timeout_op))
        return false;
    auto* sqe = prepare_sqe();
    if (!sqe)
    {
        if (auto r = submit_pending(); !r)
            return false;
        sqe = prepare_sqe();
        if (!sqe)
            return false;
    }
    auto* op = ::new (inline_storage) inline_timeout_op{};
    op->ov.coroutine = handle;
    op->ts.tv_sec = static_cast<__kernel_time64_t>(delay_ns / 1'000'000'000ULL);
    op->ts.tv_nsec = static_cast<long long>(delay_ns % 1'000'000'000ULL);
    ::io_uring_prep_timeout(sqe, &op->ts, 0, 0);
    ::io_uring_sqe_set_data(sqe, &op->ov);
    if (auto r = flush(); !r)
        return false;
    return true;
}

auto io_uring_context::drain_expired_timers() noexcept -> std::size_t
{
    if (!has_timers())
        return 0;
    const auto now = monotonic_now_ns();
    std::size_t count = 0;
    while (!fifo_timers_.empty() && fifo_timers_.front().deadline_ns <= now)
    {
        const auto entry = fifo_timers_.front();
        fifo_timers_.pop_front();
        if (entry.callback)
            entry.callback(entry.context);
        else if (entry.handle)
            entry.handle.resume();
        ++count;
    }
    if (!timers_.empty())
    {
        auto cmp = [](const uring_timer_entry& a, const uring_timer_entry& b) noexcept
        {
            return a.deadline_ns > b.deadline_ns;
        };
        while (!timers_.empty() && timers_.front().deadline_ns <= now)
        {
            std::pop_heap(timers_.begin(), timers_.end(), cmp);
            const auto entry = timers_.back();
            timers_.pop_back();
            if (entry.callback)
                entry.callback(entry.context);
            else if (entry.handle)
                entry.handle.resume();
            ++count;
        }
    }
    has_timers_ = !fifo_timers_.empty() || !timers_.empty();
    if (count > 0 && pending_sqes_ > 0)
        (void)submit_pending();
    return count;
}

auto io_uring_context::run_one_impl(bool blocking) -> std::size_t
{
    ensure_ring();
    std::size_t handled = 0;
    if (has_timers())
    {
        const auto fired = drain_expired_timers();
        if (fired > 0)
        {
            handled += fired;
            blocking = false;
        }
    }
    if (cancel_head_)
        drain_cancellations();
    const bool had_wake_read = wake_read_pending_;
    if (!wake_read_pending_)
        submit_wake_read();
    const bool fatal_submission_error = submission_error_ &&
        submission_error_.value() != EINTR &&
        submission_error_.value() != EAGAIN &&
        submission_error_.value() != EBUSY;
    // A broken ring cannot safely retire prepared operations. Report the error
    // and return control instead of spinning indefinitely. Stopping is not a
    // completion/join boundary: callers must retain pending frames and buffers.
    // After external repair, restart() permits another submission attempt.
    if (fatal_submission_error &&
        !stopped_.exchange(true, std::memory_order_relaxed))
        logger::error{"io_uring submission failed: {} ({}); reactor stopped with queued operations retained",
            submission_error_.message(), submission_error_.value()};
    // Blocking here after an unsuccessful submission could strand the only
    // operation capable of cancelling a blocked send. Keep retrying on ticks.
    if (blocking && had_wake_read && !deferred_completion_head_ &&
        !owner_wake_pending_ && !fatal_submission_error && !cancel_head_)
    {
        if (::io_uring_cq_ready(&ring_) > 0U)
        {
            if (pending_sqes_ > 0)
                (void)submit_pending();
        }
        else
        {
            // Merge pending SQE submission and CQE waiting into a single
            // io_uring_enter syscall to halve kernel transitions on hot loops.
            int ret = 0;
            if (!has_timers())
            {
                ret = ::io_uring_submit_and_wait(&ring_, 1U);
            }
            else
            {
                const auto now = monotonic_now_ns();
                const auto next_deadline = next_timer_deadline();
                const auto delta_ns = next_deadline > now
                    ? next_deadline - now
                    : 1ULL;
                __kernel_timespec ts{};
                ts.tv_sec = static_cast<__kernel_time64_t>(
                    delta_ns / 1'000'000'000ULL);
                ts.tv_nsec = static_cast<long long>(
                    delta_ns % 1'000'000'000ULL);
                ::io_uring_cqe* ignored_cqe = nullptr;
#ifdef CNETMOD_HAS_IO_URING_SUBMIT_WAIT_TIMEOUT
                ret = ::io_uring_submit_and_wait_timeout(
                    &ring_, &ignored_cqe, 1U, &ts, nullptr);
#else
                if (pending_sqes_ > 0)
                    ret = ::io_uring_submit(&ring_);
                if (ret >= 0)
                    ret = ::io_uring_wait_cqe_timeout(&ring_, &ignored_cqe, &ts);
#endif
            }
            pending_sqes_ = (ring_.flags & IORING_SETUP_SQPOLL)
                ? ring_.sq.sqe_tail - ring_.sq.sqe_head
                : ::io_uring_sq_ready(&ring_);
            if (ret < 0)
            {
                const int err = -ret;
                if (err == ETIME)
                {
                    submission_error_.clear();
                    handled += drain_expired_timers();
                }
                else
                {
                    if (err != EINTR && err != EAGAIN && err != EBUSY)
                        submission_error_ = std::error_code(err, std::generic_category());
                    return handled;
                }
            }
            submission_error_.clear();
        }
    }
    else
    {
        if (pending_sqes_ > 0)
            (void)submit_pending();
        if (!blocking && !fatal_submission_error && defer_taskrun_enabled_)
        {
            // DEFER_TASKRUN rings do not necessarily publish completions until an
            // io_uring_enter call gives the owner thread a chance to run deferred
            // kernel work. Merely peeking the CQ can therefore spin forever after
            // an earlier submission (connect, cancellation, exporter delivery,
            // and similar state machines all rely on repeated poll()).
            auto enter_flags = static_cast<unsigned>(IORING_ENTER_GETEVENTS);
            auto enter_fd = ring_.ring_fd;
#ifdef IORING_ENTER_REGISTERED_RING
            if (ring_fd_registered_)
            {
                enter_fd = ring_.enter_ring_fd;
                enter_flags |= IORING_ENTER_REGISTERED_RING;
            }
#endif
            (void)::syscall(SYS_io_uring_enter, enter_fd, 0U, 0U,
                enter_flags, nullptr, 0U);
        }
    }
    unsigned reaped = 0;
    while (reaped < cqe_tick_limit_)
    {
        ::io_uring_cqe* cqes[max_cqe_batch_];
        const auto limit = std::min(max_cqe_batch_, cqe_tick_limit_ - reaped);
        const unsigned n = ::io_uring_peek_batch_cqe(&ring_, cqes, limit);
        if (n == 0)
            break;

        struct completion_record
        {
            uring_overlapped* overlapped;
            int32_t result;
            std::uint32_t flags;
        };

        completion_record completions[max_cqe_batch_];
        for (unsigned i = 0; i < n; ++i)
            completions[i] = {
                static_cast<uring_overlapped*>(::io_uring_cqe_get_data(cqes[i])),
                cqes[i]->res, cqes[i]->flags};
        ::io_uring_cq_advance(&ring_, n);
        reaped += n;
        for (unsigned i = 0; i < n; ++i)
        {
            auto* ov = completions[i].overlapped;
            const auto result = completions[i].result;
            if (!ov)
                continue;
            if (ov == &wake_ov_)
            {
                wake_read_pending_ = false;
                char buf[64];
                while (::read(pipe_fds_[0], buf, sizeof(buf)) > 0)
                {
                }
                submit_wake_read();
                if (!sqpoll_)
                    handled += drain_post_queue();
                continue;
            }
            if (ov->completion)
                ov->completion(*ov, result, completions[i].flags);
            else
            {
                ov->result = result;
                if (ov->coroutine)
                    ov->coroutine.resume();
            }
            ++handled;
        }
    }
    if (has_timers())
        handled += drain_expired_timers();
    if (deferred_completion_head_)
        handled += drain_deferred_completions();
    if (sqpoll_)
    {
        owner_wake_pending_ = false;
        handled += drain_post_queue();
    }
    return handled;
}

void io_uring_context::submit_wake_read()
{
    if (auto* sqe = prepare_sqe())
    {
        wake_read_pending_ = true;
        ::io_uring_prep_read(sqe, pipe_fds_[0], &pipe_buf_, 1, 0);
        ::io_uring_sqe_set_data(sqe, &wake_ov_);
        (void)flush_pending();
    }
}

} // namespace cnetmod
