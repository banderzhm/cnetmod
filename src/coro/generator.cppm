/// cnetmod.coro.generator — Zero-overhead C++23 async_generator<T> (co_yield + co_await)
///
/// Supports symmetric transfer between producer and consumer with zero extra
/// coroutine frame allocation on `co_await gen.next()`, plus lazy streaming
/// helpers (`collect()`, `for_each()`, `| take(n)`, `| filter(pred)`, `| map(fn)`).
///
/// Usage:
///   auto stream_tokens(io_context& io) -> async_generator<std::string> {
///       for (int i = 0; i < 5; ++i) {
///           co_await async_sleep(io, 10ms);
///           co_yield std::format("tok-{}", i);
///       }
///   }
///
///   auto gen = stream_tokens(io);
///   while (auto tok = co_await gen.next()) {
///       process(*tok);
///   }

module;

#include <cnetmod/config.hpp>

export module cnetmod.coro.generator;

import std;
import cnetmod.coro.task;

namespace cnetmod {

/// Lazy, pull-based asynchronous stream generator supporting both `co_await`
/// and `co_yield` with symmetric transfer and RAII coroutine lifetime.
export template <typename T>
class [[nodiscard]] async_generator
{
public:
    using value_type = std::remove_cvref_t<T>;

    struct promise_type
    {
        std::optional<value_type> current_value;
        std::exception_ptr exception;
        std::coroutine_handle<> continuation{};

        auto get_return_object() noexcept -> async_generator
        {
            return async_generator{
                std::coroutine_handle<promise_type>::from_promise(*this)};
        }

        auto initial_suspend() noexcept -> std::suspend_always { return {}; }

        struct yield_or_final_awaiter
        {
            auto await_ready() const noexcept -> bool { return false; }

            auto await_suspend(std::coroutine_handle<promise_type> self) noexcept
                -> std::coroutine_handle<>
            {
                auto cont = std::exchange(self.promise().continuation, {});
                return cont ? cont : std::noop_coroutine();
            }

            void await_resume() const noexcept {}
        };

        auto final_suspend() noexcept -> yield_or_final_awaiter { return {}; }

        template <typename U>
        requires std::constructible_from<value_type, U&&>
        auto yield_value(U&& value)
            noexcept(std::is_nothrow_constructible_v<value_type, U&&>)
            -> yield_or_final_awaiter
        {
            current_value.emplace(std::forward<U>(value));
            return {};
        }

        void return_void() noexcept {}

        void unhandled_exception() noexcept
        {
            exception = std::current_exception();
        }
    };

    using handle_type = std::coroutine_handle<promise_type>;

    async_generator() noexcept = default;
    explicit async_generator(handle_type handle) noexcept : handle_(handle) {}

    async_generator(const async_generator&) = delete;
    auto operator=(const async_generator&) -> async_generator& = delete;

    async_generator(async_generator&& other) noexcept
        : handle_(std::exchange(other.handle_, {}))
    {
    }

    auto operator=(async_generator&& other) noexcept -> async_generator&
    {
        if (this != &other)
        {
            if (handle_)
                handle_.destroy();
            handle_ = std::exchange(other.handle_, {});
        }
        return *this;
    }

    ~async_generator()
    {
        if (handle_)
            handle_.destroy();
    }

    [[nodiscard]] explicit operator bool() const noexcept
    {
        return static_cast<bool>(handle_) && !handle_.done();
    }

    /// Zero-allocation awaitable that resumes the generator via symmetric
    /// transfer and yields `std::optional<value_type>` (`std::nullopt` on EOF).
    struct next_awaitable
    {
        handle_type handle;

        auto await_ready() const noexcept -> bool
        {
            return !handle || handle.done();
        }

        auto await_suspend(std::coroutine_handle<> waiter) noexcept
            -> std::coroutine_handle<>
        {
            handle.promise().current_value.reset();
            handle.promise().continuation = waiter;
            return handle;
        }

        auto await_resume() -> std::optional<value_type>
        {
            if (!handle)
                return std::nullopt;
            auto& p = handle.promise();
            if (p.exception)
                std::rethrow_exception(std::exchange(p.exception, {}));
            if (p.current_value.has_value())
            {
                auto out = std::move(*p.current_value);
                p.current_value.reset();
                return out;
            }
            return std::nullopt;
        }
    };

    /// Pull the next item from the async stream (`std::nullopt` when exhausted).
    [[nodiscard]] auto next() noexcept -> next_awaitable
    {
        return next_awaitable{handle_};
    }

    /// Consume the entire stream into a `std::vector<value_type>`.
    auto collect() -> task<std::vector<value_type>>
    {
        std::vector<value_type> out;
        while (auto item = co_await next())
            out.push_back(std::move(*item));
        co_return out;
    }

    /// Invoke `fn(value_type&)` for each yielded item until stream completion.
    template <typename Fn>
    requires std::invocable<Fn&, value_type&>
    auto for_each(Fn fn) -> task<void>
    {
        while (auto item = co_await next())
            std::invoke(fn, *item);
    }

private:
    handle_type handle_{};
};

// =============================================================================
// Lazy Stream Pipe Adapters (`| take(n)`, `| filter(pred)`, `| map(fn)`)
// =============================================================================

export struct take_adapter
{
    std::size_t count;
};

export template <typename Pred>
struct filter_adapter
{
    Pred pred;
};

export template <typename Fn>
struct map_adapter
{
    Fn fn;
};

/// Limit an `async_generator<T>` to at most `count` items (lazy — stops pulling immediately).
export [[nodiscard]] inline auto take(std::size_t count) noexcept -> take_adapter
{
    return {count};
}

/// Lazily filter items from an `async_generator<T>` matching `pred(const T&) -> bool`.
export template <typename Pred>
[[nodiscard]] auto filter(Pred&& pred) -> filter_adapter<std::decay_t<Pred>>
{
    return {std::forward<Pred>(pred)};
}

/// Lazily transform each item from an `async_generator<T>` using `fn(T)`.
export template <typename Fn>
[[nodiscard]] auto map(Fn&& fn) -> map_adapter<std::decay_t<Fn>>
{
    return {std::forward<Fn>(fn)};
}

export template <typename T>
auto operator|(async_generator<T> source, take_adapter adapter)
    -> async_generator<T>
{
    std::size_t remaining = adapter.count;
    while (remaining > 0U)
    {
        auto item = co_await source.next();
        if (!item)
            co_return;
        --remaining;
        co_yield std::move(*item);
    }
}

export template <typename T, typename Pred>
requires std::predicate<Pred&, const std::remove_cvref_t<T>&>
auto operator|(async_generator<T> source, filter_adapter<Pred> adapter)
    -> async_generator<T>
{
    while (auto item = co_await source.next())
    {
        if (std::invoke(adapter.pred, std::as_const(*item)))
            co_yield std::move(*item);
    }
}

export template <typename T, typename Fn>
requires std::invocable<Fn&, std::remove_cvref_t<T>>
auto operator|(async_generator<T> source, map_adapter<Fn> adapter)
    -> async_generator<std::remove_cvref_t<
        std::invoke_result_t<Fn&, std::remove_cvref_t<T>>>>
{
    while (auto item = co_await source.next())
        co_yield std::invoke(adapter.fn, std::move(*item));
}

} // namespace cnetmod
