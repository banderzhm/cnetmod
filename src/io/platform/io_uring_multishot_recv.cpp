module;

#include <cnetmod/config.hpp>

#ifdef CNETMOD_HAS_IO_URING
    #include <cerrno>
    #include <liburing.h>
    #include <sys/socket.h>
#endif

module cnetmod.io.platform.io_uring_multishot_recv;

#if defined(CNETMOD_HAS_IO_URING) && defined(CNETMOD_HAS_IO_URING_BUFFER_RING) && \
    defined(IORING_RECV_MULTISHOT) &&                                             \
    defined(IORING_CQE_F_BUFFER) && defined(IORING_CQE_F_MORE)

import std;
import cnetmod.coro.task;

namespace cnetmod {

namespace {

    struct recv_suspend
    {
        uring_overlapped& operation;

        auto await_ready() const noexcept -> bool
        {
            return false;
        }

        void await_suspend(std::coroutine_handle<> handle) noexcept
        {
            operation.coroutine = handle;
        }

        void await_resume() const noexcept {}
    };

    // Keep the queued request out of the normal stop coroutine frame.
    [[gnu::noinline]] auto cancel_receive_under_pressure(
        io_uring_context& context, uring_overlapped& operation) -> task<void>
    {
        uring_cancel_request cancellation{.target = &operation};
        context.enqueue_cancel(cancellation);
        co_await recv_suspend{cancellation.operation};
    }

    auto as_error(int result) -> std::error_code
    {
        return std::error_code(-result, std::generic_category());
    }

} // namespace

io_uring_received_buffer::io_uring_received_buffer(
    io_uring_multishot_recv* owner, std::uint16_t buffer_id,
    std::size_t size) noexcept
    : owner_(owner), buffer_id_(buffer_id), size_(size) {}

io_uring_received_buffer::~io_uring_received_buffer()
{
    release();
}

io_uring_received_buffer::io_uring_received_buffer(
    io_uring_received_buffer&& other) noexcept
    : owner_(std::exchange(other.owner_, nullptr)),
      buffer_id_(other.buffer_id_),
      size_(other.size_) {}

auto io_uring_received_buffer::operator=(io_uring_received_buffer&& other) noexcept
    -> io_uring_received_buffer&
{
    if (this != &other)
    {
        release();
        owner_ = std::exchange(other.owner_, nullptr);
        buffer_id_ = other.buffer_id_;
        size_ = other.size_;
    }
    return *this;
}

auto io_uring_received_buffer::data() noexcept -> mutable_buffer
{
    if (!owner_)
        return {};
    auto view = owner_->buffers_->buffer(buffer_id_);
    return {view.data, size_};
}

auto io_uring_received_buffer::data() const noexcept -> const_buffer
{
    if (!owner_)
        return {};
    auto view = owner_->buffers_->buffer(buffer_id_);
    return {view.data, size_};
}

auto io_uring_received_buffer::size() const noexcept -> std::size_t
{
    return size_;
}

void io_uring_received_buffer::release() noexcept
{
    if (owner_)
    {
        owner_->release_buffer(buffer_id_);
        owner_ = nullptr;
    }
}

io_uring_multishot_recv::io_uring_multishot_recv(
    io_uring_context& context, socket& socket, io_uring_buffer_ring& buffers)
    : context_(&context), socket_fd_(static_cast<int>(socket.native_handle())), buffers_(&buffers)
{
    operation_.completion = &on_completion;
    operation_.completion_context = this;
}

void io_uring_multishot_recv::push_ready(ready_buffer item)
{
    if ((!overflow_ready_ || overflow_ready_->empty()) &&
        inline_count_ < inline_ready_.size())
    {
        const auto tail = static_cast<std::size_t>(
            (inline_head_ + inline_count_) & (inline_ready_.size() - 1U));
        inline_ready_[tail] = item;
        ++inline_count_;
        return;
    }
    if (!overflow_ready_)
        overflow_ready_ = std::make_unique<std::deque<ready_buffer>>();
    overflow_ready_->push_back(item);
}

auto io_uring_multishot_recv::pop_ready() noexcept -> ready_buffer
{
    if (inline_count_ != 0U)
    {
        const auto item = inline_ready_[inline_head_];
        inline_head_ = static_cast<std::uint8_t>(
            (inline_head_ + 1U) & (inline_ready_.size() - 1U));
        --inline_count_;
        return item;
    }
    const auto item = overflow_ready_->front();
    overflow_ready_->pop_front();
    return item;
}

io_uring_multishot_recv::~io_uring_multishot_recv()
{
    while (has_ready())
        release_buffer(pop_ready().buffer_id);
}

void io_uring_multishot_recv::on_completion(
    uring_overlapped& operation, int32_t result, std::uint32_t flags)
{
    static_cast<io_uring_multishot_recv*>(operation.completion_context)
        ->handle_completion(result, flags);
}

void io_uring_multishot_recv::handle_completion(int32_t result, std::uint32_t flags)
{
    active_ = (flags & IORING_CQE_F_MORE) != 0;
    std::coroutine_handle<> next;

    if (result > 0 && (flags & IORING_CQE_F_BUFFER) != 0)
    {
        const auto buffer_id = static_cast<std::uint16_t>(flags >> IORING_CQE_BUFFER_SHIFT);
        if (next_waiter_ && next_waiter_->coroutine)
        {
            auto* waiter = std::exchange(next_waiter_, nullptr);
            waiter->buffer_id = buffer_id;
            waiter->result = result;
            next = waiter->coroutine;
        }
        else
        {
            push_ready({static_cast<std::uint32_t>(result), buffer_id});
        }
    }
    else if (result <= 0)
    {
        terminal_result_ = result;
        if (next_waiter_ && next_waiter_->coroutine)
        {
            auto* waiter = std::exchange(next_waiter_, nullptr);
            waiter->result = result;
            next = waiter->coroutine;
        }
    }
    else
    {
        terminal_result_ = -ENOBUFS;
    }

    std::coroutine_handle<> stopped;
    if (!active_ && stop_waiter_ && stop_waiter_->coroutine)
    {
        auto* waiter = std::exchange(stop_waiter_, nullptr);
        waiter->result = 0;
        stopped = waiter->coroutine;
    }
    // A resumed terminal consumer may destroy this receiver. Cache every
    // continuation before resuming, and never access members afterwards.
    if (next)
        next.resume();
    if (stopped)
        stopped.resume();
}

auto io_uring_multishot_recv::start() -> std::expected<void, std::error_code>
{
    auto* sqe = context_->prepare_sqe();
    if (!sqe)
        return std::unexpected(std::make_error_code(std::errc::no_buffer_space));

    ::io_uring_prep_recv_multishot(sqe, socket_fd_, nullptr, 0, 0);
    sqe->flags |= IOSQE_BUFFER_SELECT;
    sqe->buf_group = buffers_->group_id();
    ::io_uring_sqe_set_data(sqe, &operation_);
    active_ = true;
    terminal_result_ = 0;

    if (auto result = context_->flush(); !result)
    {
        active_ = false;
        return std::unexpected(result.error());
    }
    return {};
}

auto io_uring_multishot_recv::next_awaitable::await_ready() noexcept -> bool
{
    if (owner_->has_ready())
    {
        const auto ready = owner_->pop_ready();
        immediate_ = io_uring_received_buffer{owner_, ready.buffer_id, ready.size};
        has_immediate_ = true;
        return true;
    }
    if (owner_->terminal_result_ < 0)
    {
        immediate_ = std::unexpected(as_error(owner_->terminal_result_));
        has_immediate_ = true;
        return true;
    }
    if (!owner_->active_)
    {
        if (auto result = owner_->start(); !result)
        {
            immediate_ = std::unexpected(result.error());
            has_immediate_ = true;
            return true;
        }
    }
    if (owner_->next_waiter_)
    {
        immediate_ = std::unexpected(
            std::make_error_code(std::errc::operation_in_progress));
        has_immediate_ = true;
        return true;
    }
    return false;
}

void io_uring_multishot_recv::next_awaitable::await_suspend(
    std::coroutine_handle<> handle) noexcept
{
    waiter_.coroutine = handle;
    owner_->next_waiter_ = &waiter_;
}

auto io_uring_multishot_recv::next_awaitable::await_resume() noexcept
    -> std::expected<io_uring_received_buffer, std::error_code>
{
    if (has_immediate_)
        return std::move(immediate_);
    if (waiter_.result > 0)
        return io_uring_received_buffer{owner_, waiter_.buffer_id,
            static_cast<std::size_t>(waiter_.result)};
    if (waiter_.result == 0)
        return io_uring_received_buffer{};
    return std::unexpected(as_error(waiter_.result));
}

auto io_uring_multishot_recv::async_next() noexcept -> next_awaitable
{
    return next_awaitable{*this};
}

auto io_uring_multishot_recv::async_stop()
    -> task<std::expected<void, std::error_code>>
{
    if (!active_)
        co_return std::expected<void, std::error_code>{};

    stopping_ = true;
    if (auto* sqe = context_->prepare_sqe())
    {
        uring_overlapped cancellation;
        ::io_uring_prep_cancel(sqe, &operation_, 0);
        ::io_uring_sqe_set_data(sqe, &cancellation);
        (void)context_->flush();
        co_await recv_suspend{cancellation};
    }
    else
    {
        // SQ pressure must not let the caller destroy kernel-referenced state.
        co_await cancel_receive_under_pressure(*context_, operation_);
    }

    if (active_)
    {
        uring_overlapped terminal;
        stop_waiter_ = &terminal;
        co_await recv_suspend{terminal};
    }
    co_return std::expected<void, std::error_code>{};
}

void io_uring_multishot_recv::append_buffered_data(std::string& output)
{
    while (has_ready())
    {
        const auto ready = pop_ready();
        const auto view = buffers_->buffer(ready.buffer_id);
        output.append(static_cast<const char*>(view.data), ready.size);
        release_buffer(ready.buffer_id);
    }
}

void io_uring_multishot_recv::release_buffer(std::uint16_t buffer_id) noexcept
{
    buffers_->release(buffer_id);
}

} // namespace cnetmod

#endif
