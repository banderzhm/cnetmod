/// cnetmod.coro.combinators — High-level C++23 coroutine combinators & pipe adapters
///
/// Provides:
///   - sync_await(ctx, task)                — Run a coroutine to completion from synchronous code
///   - when_all_vec(ctx, tasks)             — Concurrently run a dynamic vector of tasks
///   - when_all_windowed(ctx, tasks, limit) — Bounded-concurrency fan-out preserving result order
///   - race(ctx, factories...)              — Winner-takes-all structured race with automatic sibling cancellation
///   - Pipe combinators (`|`):
///       factory | timeout_after(ctx, dur)
///       factory | deadline_at(ctx, dl)
///       factory | retry_with(ctx, opts)
///       task    | then(fn)

module;

#include <cnetmod/config.hpp>

export module cnetmod.coro.combinators;

import std;
import cnetmod.io.io_context;
import cnetmod.coro.task;
import cnetmod.coro.spawn;
import cnetmod.coro.cancel;
import cnetmod.coro.timer;
import cnetmod.coro.retry;
import cnetmod.coro.semaphore;
import cnetmod.coro.wait_group;

namespace cnetmod {

// =============================================================================
// sync_await — Bridge from synchronous code (main / tests) to a coroutine task
// =============================================================================

/// Runs `t` on `ctx` until completion, stopping `ctx` when `t` settles, and
/// returns its value (or rethrows any uncaught exception).
/// Caller must ensure `ctx` is not already running on another thread.
export template <typename T>
auto sync_await(io_context& ctx, task<T> t) -> T
{
    std::exception_ptr error;
    if constexpr (std::is_void_v<T>)
    {
        auto runner = [&]() -> task<void>
        {
            try
            {
                co_await std::move(t);
            }
            catch (...)
            {
                error = std::current_exception();
            }
            ctx.stop();
        };
        spawn(ctx, runner());
        ctx.run();
        if (error)
            std::rethrow_exception(error);
        return;
    }
    else
    {
        std::optional<T> value;
        auto runner = [&]() -> task<void>
        {
            try
            {
                value.emplace(co_await std::move(t));
            }
            catch (...)
            {
                error = std::current_exception();
            }
            ctx.stop();
        };
        spawn(ctx, runner());
        ctx.run();
        if (error)
            std::rethrow_exception(error);
        return std::move(*value);
    }
}

// =============================================================================
// when_all_windowed / when_all_vec — Dynamic & bounded-concurrency fan-out
// =============================================================================

/// Concurrently executes `tasks` with at most `max_concurrency` tasks in flight
/// simultaneously, preserving input order in the returned vector.
/// If any task throws, all remaining in-flight tasks are awaited before
/// rethrowing the first captured exception (structured concurrency).
export template <typename T>
auto when_all_windowed(io_context& ctx, std::vector<task<T>> tasks,
    std::size_t max_concurrency)
    -> task<std::conditional_t<std::is_void_v<T>, void, std::vector<T>>>
{
    const auto n = tasks.size();
    if (n == 0U)
    {
        if constexpr (std::is_void_v<T>)
            co_return;
        else
            co_return std::vector<T>{};
    }

    const auto limit = std::max<std::size_t>(1U, std::min(max_concurrency, n));
    async_semaphore sem(static_cast<std::ptrdiff_t>(limit));
    async_wait_group wg;
    wg.add(static_cast<std::int64_t>(n));

    std::exception_ptr first_error;
    std::atomic<bool> has_error{false};

    if constexpr (std::is_void_v<T>)
    {
        auto launch = [&](task<void> item) -> task<void>
        {
            co_await sem.acquire();
            struct guard_t
            {
                async_semaphore& s;
                async_wait_group& w;
                ~guard_t() noexcept
                {
                    s.release();
                    w.done();
                }
            } guard{sem, wg};
            try
            {
                co_await std::move(item);
            }
            catch (...)
            {
                if (!has_error.exchange(true, std::memory_order_acq_rel))
                    first_error = std::current_exception();
            }
        };

        for (std::size_t i = 0; i < n; ++i)
            spawn(ctx, launch(std::move(tasks[i])));

        co_await wg.wait();
        if (first_error)
            std::rethrow_exception(first_error);
        co_return;
    }
    else
    {
        std::vector<std::optional<T>> slots(n);

        auto launch = [&](std::size_t index, task<T> item) -> task<void>
        {
            co_await sem.acquire();
            struct guard_t
            {
                async_semaphore& s;
                async_wait_group& w;
                ~guard_t() noexcept
                {
                    s.release();
                    w.done();
                }
            } guard{sem, wg};
            try
            {
                slots[index].emplace(co_await std::move(item));
            }
            catch (...)
            {
                if (!has_error.exchange(true, std::memory_order_acq_rel))
                    first_error = std::current_exception();
            }
        };

        for (std::size_t i = 0; i < n; ++i)
            spawn(ctx, launch(i, std::move(tasks[i])));

        co_await wg.wait();
        if (first_error)
            std::rethrow_exception(first_error);

        std::vector<T> results;
        results.reserve(n);
        for (auto& slot : slots)
            results.push_back(std::move(*slot));
        co_return results;
    }
}

/// Concurrently executes all tasks in `tasks` without a concurrency cap,
/// returning results in input order.
export template <typename T>
auto when_all_vec(io_context& ctx, std::vector<task<T>> tasks)
    -> task<std::conditional_t<std::is_void_v<T>, void, std::vector<T>>>
{
    const auto n = tasks.size();
    return when_all_windowed<T>(ctx, std::move(tasks), n == 0U ? 1U : n);
}

// =============================================================================
// race — Structured winner-takes-all with automatic sibling cancellation
// =============================================================================

namespace detail {

    template <typename T>
    struct task_value_type;

    template <typename T>
    struct task_value_type<task<T>>
    {
        using type = T;
    };

    template <typename Factory>
    using race_result_t = typename task_value_type<
        std::remove_cvref_t<std::invoke_result_t<Factory&, cancel_token&>>>::type;

} // namespace detail

/// Concurrently runs cancellable factories `f(cancel_token&) -> task<T>`.
/// As soon as the first factory completes, every sibling's `cancel_token` is
/// cancelled and all siblings are awaited before returning `{winner_index, value}`.
export template <typename FirstFactory, typename... RestFactories>
requires(sizeof...(RestFactories) >= 1) &&
        std::invocable<FirstFactory&, cancel_token&> &&
        (std::invocable<RestFactories&, cancel_token&> && ...) &&
        (!std::is_void_v<detail::race_result_t<FirstFactory>>) &&
        (std::same_as<detail::race_result_t<FirstFactory>,
            detail::race_result_t<RestFactories>> && ...)
auto race(io_context& ctx, FirstFactory first, RestFactories... rest)
    -> task<std::pair<std::size_t, detail::race_result_t<FirstFactory>>>
{
    using ResultT = detail::race_result_t<FirstFactory>;
    constexpr std::size_t N = 1U + sizeof...(RestFactories);

    auto factories = std::tuple<FirstFactory, RestFactories...>(
        std::move(first), std::move(rest)...);
    std::array<cancel_token, N> tokens{};
    async_wait_group wg;
    wg.add(static_cast<std::int64_t>(N));

    std::atomic<bool> won{false};
    std::size_t winner_index = 0U;
    std::optional<ResultT> winner_value;
    std::exception_ptr winner_error;

    auto cancel_others = [&](std::size_t winner) noexcept
    {
        for (std::size_t i = 0; i < N; ++i)
            if (i != winner)
                tokens[i].cancel();
    };

    auto launch_one = [&]<std::size_t I>() -> task<void>
    {
        struct done_guard
        {
            async_wait_group& w;
            ~done_guard() noexcept { w.done(); }
        } guard{wg};
        try
        {
            auto value = co_await std::invoke(std::get<I>(factories), tokens[I]);
            if (!won.exchange(true, std::memory_order_acq_rel))
            {
                winner_index = I;
                winner_value.emplace(std::move(value));
                cancel_others(I);
            }
        }
        catch (...)
        {
            if (!won.exchange(true, std::memory_order_acq_rel))
            {
                winner_index = I;
                winner_error = std::current_exception();
                cancel_others(I);
            }
        }
    };

    [&]<std::size_t... Is>(std::index_sequence<Is...>)
    {
        (spawn(ctx, launch_one.template operator()<Is>()), ...);
    }(std::make_index_sequence<N>{});

    co_await wg.wait();
    if (winner_error)
        std::rethrow_exception(winner_error);
    co_return std::pair<std::size_t, ResultT>{winner_index, std::move(*winner_value)};
}

// =============================================================================
// Pipe Combinators (`|`) — Ranges-style composable async pipelines
// =============================================================================

export struct timeout_adapter
{
    io_context* ctx;
    std::chrono::steady_clock::duration duration;
};

export struct deadline_adapter
{
    io_context* ctx;
    deadline limit;
};

export struct retry_adapter
{
    io_context* ctx;
    retry_options options;
};

export template <typename Fn>
struct then_adapter
{
    Fn fn;
};

/// Pipe adapter: `factory | timeout_after(ctx, 2s)` -> returns a re-invocable
/// zero-arg factory (so it composes cleanly with `| retry_with(...)` or `co_await (f | timeout_after(...))()`).
export [[nodiscard]] inline auto timeout_after(io_context& ctx,
    std::chrono::steady_clock::duration duration) noexcept -> timeout_adapter
{
    return {&ctx, duration};
}

/// Pipe adapter: `factory | deadline_at(ctx, dl)`
export [[nodiscard]] inline auto deadline_at(io_context& ctx,
    deadline limit) noexcept -> deadline_adapter
{
    return {&ctx, limit};
}

/// Pipe adapter: `factory | retry_with(ctx, opts)` -> returns `task<std::expected<T, E>>`
export [[nodiscard]] inline auto retry_with(io_context& ctx,
    retry_options options = {}) noexcept -> retry_adapter
{
    return {&ctx, options};
}

/// Pipe adapter: `task | then(fn)` -> transforms task<T> result using `fn`
export template <typename Fn>
[[nodiscard]] auto then(Fn&& fn) -> then_adapter<std::decay_t<Fn>>
{
    return {std::forward<Fn>(fn)};
}

/// Compose a token-aware factory `f(cancel_token&) -> task<expected<T, error_code>>`
/// with `timeout_after(ctx, dur)`. Returns a zero-arg callable returning the
/// timed `task<expected<T, error_code>>` so it can be piped into `| retry_with(...)`
/// or invoked directly.
export template <typename Factory>
requires std::invocable<Factory&, cancel_token&>
auto operator|(Factory&& factory, timeout_adapter adapter)
{
    return [f = std::forward<Factory>(factory),
            ctx = adapter.ctx,
            dur = adapter.duration]() mutable
    {
        return with_deadline(*ctx, deadline::after(dur), std::ref(f));
    };
}

/// Compose a token-aware factory with `deadline_at(ctx, dl)`.
export template <typename Factory>
requires std::invocable<Factory&, cancel_token&>
auto operator|(Factory&& factory, deadline_adapter adapter)
{
    return [f = std::forward<Factory>(factory),
            ctx = adapter.ctx,
            dl = adapter.limit]() mutable
    {
        return with_deadline(*ctx, dl, std::ref(f));
    };
}

namespace detail {

    template <typename TaskT>
    struct task_expected_traits;

    template <typename V, typename E>
    struct task_expected_traits<task<std::expected<V, E>>>
    {
        using value_type = V;
        using error_type = E;
    };

} // namespace detail

/// Compose a zero-arg factory `f() -> task<expected<T, E>>` with `retry_with(ctx, opts)`.
/// Directly yields the retried `task<expected<T, E>>` ready for `co_await`.
export template <typename Factory>
requires std::invocable<Factory&> && requires {
    typename detail::task_expected_traits<
        std::remove_cvref_t<std::invoke_result_t<Factory&>>>::error_type;
}
auto operator|(Factory&& factory, retry_adapter adapter)
{
    using Traits = detail::task_expected_traits<
        std::remove_cvref_t<std::invoke_result_t<Factory&>>>;
    if constexpr (std::is_void_v<typename Traits::value_type>)
        return retry(*adapter.ctx, adapter.options, std::forward<Factory>(factory));
    else
        return retry<typename Traits::value_type, typename Traits::error_type>(
            *adapter.ctx, adapter.options, std::forward<Factory>(factory));
}

/// Compose any `task<T>` with `| then(fn)` to transform its result inline.
export template <typename T, typename Fn>
requires (!std::is_void_v<T>) && std::invocable<Fn&, T>
auto operator|(task<T> t, then_adapter<Fn> adapter)
    -> task<std::invoke_result_t<Fn&, T>>
{
    auto value = co_await std::move(t);
    if constexpr (std::is_void_v<std::invoke_result_t<Fn&, T>>)
    {
        std::invoke(adapter.fn, std::move(value));
        co_return;
    }
    else
    {
        co_return std::invoke(adapter.fn, std::move(value));
    }
}

/// Compose `task<void>` with `| then(fn)`.
export template <typename Fn>
requires std::invocable<Fn&>
auto operator|(task<void> t, then_adapter<Fn> adapter)
    -> task<std::invoke_result_t<Fn&>>
{
    co_await std::move(t);
    if constexpr (std::is_void_v<std::invoke_result_t<Fn&>>)
    {
        std::invoke(adapter.fn);
        co_return;
    }
    else
    {
        co_return std::invoke(adapter.fn);
    }
}

} // namespace cnetmod
