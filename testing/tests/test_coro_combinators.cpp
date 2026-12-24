/// cnetmod unit test — Coroutine combinators (sync_await, when_all_vec, when_all_windowed, race, pipe adapters)

#include "test_framework.hpp"

import std;
import cnetmod.io.io_context;
import cnetmod.coro;
import cnetmod.executor.async_op;

namespace cn = cnetmod;

namespace {

auto delayed_value(cn::io_context& io, int ms, int value) -> cn::task<int>
{
    if (ms > 0)
        co_await cn::async_sleep(io, std::chrono::milliseconds{ms});
    co_return value;
}

auto cancellable_value(cn::io_context& io, int ms, int value, cn::cancel_token& token)
    -> cn::task<std::expected<int, std::error_code>>
{
    auto waited = co_await cn::async_timer_wait(io, std::chrono::milliseconds{ms}, token);
    if (!waited)
        co_return std::unexpected(waited.error());
    co_return value;
}

} // namespace

TEST(coro_sync_await_returns_value_and_propagates_exceptions)
{
    auto io = cn::make_io_context();
    const int v = cn::sync_await(*io, delayed_value(*io, 5, 42));
    ASSERT_EQ(v, 42);

    auto io2 = cn::make_io_context();
    bool caught = false;
    try
    {
        (void)cn::sync_await(*io2, []() -> cn::task<int> {
            throw std::runtime_error("boom");
            co_return 0;
        }());
    }
    catch (const std::runtime_error& e)
    {
        caught = (std::string_view{e.what()} == "boom");
    }
    ASSERT_TRUE(caught);
}

TEST(coro_when_all_vec_and_windowed_preserve_order_and_bound_concurrency)
{
    auto io = cn::make_io_context();
    int active = 0;
    int max_active = 0;

    auto make_item = [&](int idx) -> cn::task<int> {
        ++active;
        max_active = std::max(max_active, active);
        co_await cn::async_sleep(*io, std::chrono::milliseconds{5});
        --active;
        co_return idx * 10;
    };

    std::vector<cn::task<int>> tasks;
    tasks.reserve(12);
    for (int i = 0; i < 12; ++i)
        tasks.push_back(make_item(i));

    auto results = cn::sync_await(*io, cn::when_all_windowed(*io, std::move(tasks), 3));
    ASSERT_EQ(results.size(), 12U);
    ASSERT_TRUE(max_active <= 3);
    ASSERT_TRUE(max_active >= 2);
    for (int i = 0; i < 12; ++i)
        ASSERT_EQ(results[static_cast<std::size_t>(i)], i * 10);

    // Void specialization
    auto io2 = cn::make_io_context();
    int count = 0;
    auto make_void_item = [&]() -> cn::task<void> {
        co_await cn::async_sleep(*io2, std::chrono::milliseconds{2});
        ++count;
    };
    std::vector<cn::task<void>> void_tasks;
    for (int i = 0; i < 5; ++i)
        void_tasks.push_back(make_void_item());
    cn::sync_await(*io2, cn::when_all_vec(*io2, std::move(void_tasks)));
    ASSERT_EQ(count, 5);
}

TEST(coro_race_returns_fastest_and_cancels_slower_siblings)
{
    auto io = cn::make_io_context();
    bool slow_cancelled = false;

    auto slow = [&](cn::cancel_token& tok) -> cn::task<std::expected<int, std::error_code>> {
        auto r = co_await cancellable_value(*io, 500, 1, tok);
        if (!r && tok.is_cancelled())
            slow_cancelled = true;
        co_return r;
    };
    auto fast = [&](cn::cancel_token& tok) -> cn::task<std::expected<int, std::error_code>> {
        co_return co_await cancellable_value(*io, 10, 99, tok);
    };

    const auto t0 = std::chrono::steady_clock::now();
    auto [winner_idx, winner_val] = cn::sync_await(*io, cn::race(*io, slow, fast));
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();

    ASSERT_EQ(winner_idx, 1U);
    ASSERT_TRUE(winner_val.has_value());
    ASSERT_EQ(*winner_val, 99);
    ASSERT_TRUE(slow_cancelled);
    ASSERT_TRUE(elapsed_ms < 250);
}

TEST(coro_pipe_combinators_compose_timeout_retry_and_then)
{
    auto io = cn::make_io_context();
    int attempts = 0;

    auto flaky = [&](cn::cancel_token& tok) -> cn::task<std::expected<int, std::error_code>> {
        ++attempts;
        if (attempts < 3)
        {
            // First two attempts exceed the 20ms per-attempt timeout
            co_return co_await cancellable_value(*io, 200, 0, tok);
        }
        co_return co_await cancellable_value(*io, 2, 21, tok);
    };

    auto final_result = cn::sync_await(*io,
        (flaky
            | cn::timeout_after(*io, std::chrono::milliseconds{20})
            | cn::retry_with(*io, {
                  .max_attempts = 4,
                  .initial_delay = std::chrono::milliseconds{5},
                  .max_delay = std::chrono::milliseconds{10},
                  .jitter = false,
              }))
        | cn::then([](std::expected<int, std::error_code> r) -> int {
              return r ? (*r * 2) : -1;
          }));

    ASSERT_EQ(attempts, 3);
    ASSERT_EQ(final_result, 42);
}

RUN_TESTS()
