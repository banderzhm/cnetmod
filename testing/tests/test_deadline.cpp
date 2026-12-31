/// cnetmod unit tests -- deadline and cancellation cause

#include "test_framework.hpp"

import std;
import cnetmod.coro;
import cnetmod.io.io_context;
import cnetmod.executor.async_op;
import cnetmod.core.dns;
import cnetmod.core.error;

using namespace cnetmod;

TEST(deadline_constrains_child_budget)
{
    const auto parent = deadline::after(std::chrono::seconds{2});
    const auto child = deadline::after(std::chrono::seconds{10});
    const auto constrained = parent.constrain(child);
    ASSERT_TRUE(constrained.at_time() <= parent.at_time());

    const deadline unlimited;
    ASSERT_TRUE(unlimited.is_unlimited());
    ASSERT_FALSE(unlimited.expired());
    ASSERT_TRUE(unlimited.constrain(parent).at_time() == parent.at_time());
}

TEST(maximum_relative_deadline_is_unlimited)
{
    const auto unlimited = deadline::after(
        std::chrono::steady_clock::duration::max());
    ASSERT_TRUE(unlimited.is_unlimited());

    auto context = make_io_context();
    cancel_token token;
    auto operation = []() -> task<std::expected<int, std::error_code>>
    {
        co_return 42;
    };
    auto result = sync_wait(with_timeout(*context,
        std::chrono::steady_clock::duration::max(), operation(), token));
    ASSERT_TRUE(result.has_value());
    ASSERT_EQ(*result, 42);
    ASSERT_FALSE(token.is_cancelled());
}

TEST(cancel_token_retains_first_cancellation_cause)
{
    cancel_token caller;
    caller.cancel();
    caller.cancel_due_to_deadline();
    ASSERT_TRUE(caller.is_cancelled());
    ASSERT_EQ(static_cast<int>(caller.reason()),
        static_cast<int>(cancellation_reason::caller_cancelled));

    cancel_token timed_out;
    timed_out.cancel_due_to_deadline();
    timed_out.cancel();
    ASSERT_EQ(static_cast<int>(timed_out.reason()),
        static_cast<int>(cancellation_reason::deadline_exceeded));
}

TEST(with_deadline_expired_budget_normalizes_to_timeout)
{
    auto context = make_io_context();
    cancel_token token;
    bool started = false;
    auto operation = [&]() -> task<std::expected<int, std::error_code>>
    {
        started = true;
        co_return 42;
    };

    auto result = sync_wait(with_deadline(*context,
        deadline::at(std::chrono::steady_clock::now()), operation(), token));
    ASSERT_FALSE(started);
    ASSERT_FALSE(result.has_value());
    ASSERT_EQ(result.error(), std::make_error_code(std::errc::timed_out));
    ASSERT_EQ(static_cast<int>(token.reason()),
        static_cast<int>(cancellation_reason::deadline_exceeded));
}

TEST(with_timeout_uses_deadline_cancellation_cause)
{
    auto context = make_io_context();
    cancel_token token;
    auto operation = []() -> task<std::expected<int, std::error_code>>
    {
        co_return 42;
    };

    auto result = sync_wait(with_timeout(*context, std::chrono::nanoseconds::zero(),
        operation(), token));
    ASSERT_FALSE(result.has_value());
    ASSERT_EQ(result.error(), std::make_error_code(std::errc::timed_out));
    ASSERT_EQ(static_cast<int>(token.reason()),
        static_cast<int>(cancellation_reason::deadline_exceeded));
}

TEST(with_deadline_factory_owns_a_fresh_cancel_token)
{
    auto context = make_io_context();
    cancel_token* observed = nullptr;
    auto result = sync_wait(with_deadline(*context, deadline::after(std::chrono::seconds{1}),
        [&](cancel_token& token) -> task<std::expected<int, std::error_code>>
        {
            observed = &token;
            co_return 42;
        }));
    ASSERT_TRUE(observed != nullptr);
    ASSERT_TRUE(result.has_value());
    ASSERT_EQ(*result, 42);
}

TEST(with_deadline_owns_temporary_factory_until_task_destruction)
{
    auto context = make_io_context();
    auto retained = std::make_shared<int>(42);
    std::weak_ptr<int> lifetime = retained;
    {
        auto operation = with_deadline(*context, deadline{},
            [value = std::move(retained), unique = std::make_unique<int>(1)](cancel_token&)
                -> task<std::expected<int, std::error_code>>
            {
                co_return *value + *unique;
            });
        ASSERT_FALSE(lifetime.expired());
        auto result = sync_wait(std::move(operation));
        ASSERT_TRUE(result.has_value());
        ASSERT_EQ(*result, 43);
    }
    ASSERT_TRUE(lifetime.expired());
}

TEST(with_deadline_cancels_underlying_wait)
{
    auto context = make_io_context();
    cancel_token token;
    std::optional<std::expected<int, std::error_code>> result;

    auto operation = [&]() -> task<std::expected<int, std::error_code>>
    {
        auto waited = co_await async_timer_wait(*context, std::chrono::seconds{10}, token);
        if (!waited)
            co_return std::unexpected(waited.error());
        co_return 42;
    };
    auto wrapper = [&]() -> task<void>
    {
        result = co_await with_deadline(*context,
            deadline::after(std::chrono::milliseconds{1}), operation(), token);
        context->stop();
    };

    auto running = wrapper();
    running.handle().resume();
    context->run();

    ASSERT_TRUE(result.has_value());
    ASSERT_FALSE(result->has_value());
    ASSERT_EQ(result->error(), std::make_error_code(std::errc::timed_out));
    ASSERT_EQ(static_cast<int>(token.reason()),
        static_cast<int>(cancellation_reason::deadline_exceeded));
}

TEST(overlapping_timers_keep_independent_completion_ownership)
{
    auto context = make_io_context();
    std::atomic<unsigned> completed{};
    auto wait = [&](std::chrono::milliseconds delay) -> task<void>
    {
        const auto result = co_await async_timer_wait(*context, delay);
        ASSERT_TRUE(result.has_value());
        if (completed.fetch_add(1, std::memory_order_acq_rel) + 1 == 2)
            context->stop();
    };

    spawn(*context, wait(std::chrono::milliseconds{5}));
    spawn(*context, wait(std::chrono::milliseconds{20}));
    context->run();
    ASSERT_EQ(completed.load(std::memory_order_acquire), 2U);
}

TEST(happy_eyeballs_honors_pre_cancelled_token)
{
    auto context = make_io_context();
    cancel_token token;
    token.cancel_due_to_deadline();
    auto result = sync_wait(async_connect_happy_eyeballs(
        *context, "localhost", 443, {}, token));
    ASSERT_FALSE(result.has_value());
    ASSERT_EQ(result.error(), make_error_code(errc::operation_aborted));
}

#ifdef _WIN32
TEST(iocp_short_sleeps_resume_once_on_the_owner)
{
    auto context = make_io_context();
    constexpr unsigned count = 256;
    unsigned finished = 0;
    std::array<unsigned, count> visits{};
    auto wait = [&](unsigned index) -> task<void>
    {
        auto result = co_await async_timer_wait(*context,
            std::chrono::milliseconds{1 + index % 20});
        ASSERT_TRUE(result.has_value());
        ASSERT_TRUE(io_context::current() == context.get());
        ++visits[index];
        if (++finished == count)
            context->stop();
    };

    for (unsigned index = 0; index < count; ++index)
        spawn(*context, wait(index));
    context->run();
    for (auto visits_for_timer : visits)
        ASSERT_EQ(visits_for_timer, 1U);
}
#endif

RUN_TESTS()
