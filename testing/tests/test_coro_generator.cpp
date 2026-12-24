/// cnetmod unit test — async_generator<T> (co_yield + co_await + lazy pipe adapters)

#include "test_framework.hpp"

import std;
import cnetmod.io.io_context;
import cnetmod.coro;

namespace cn = cnetmod;

namespace {

auto async_counter(cn::io_context& io, int count, int& produced) -> cn::async_generator<int>
{
    for (int i = 1; i <= count; ++i)
    {
        co_await cn::async_sleep(io, std::chrono::milliseconds{1});
        ++produced;
        co_yield i;
    }
}

auto throwing_stream(cn::io_context& io) -> cn::async_generator<int>
{
    co_await cn::async_sleep(io, std::chrono::milliseconds{1});
    co_yield 7;
    throw std::runtime_error("stream_boom");
}

} // namespace

TEST(coro_async_generator_yields_and_collects_asynchronously)
{
    auto io = cn::make_io_context();
    int produced = 0;

    auto values = cn::sync_await(*io, async_counter(*io, 5, produced).collect());
    ASSERT_EQ(produced, 5);
    ASSERT_EQ(values.size(), 5U);
    for (int i = 0; i < 5; ++i)
        ASSERT_EQ(values[static_cast<std::size_t>(i)], i + 1);
}

TEST(coro_async_generator_lazy_pipe_filter_map_take_stops_early)
{
    auto io = cn::make_io_context();
    int produced = 0;

    // Stream 1..100, keep even numbers, format as string, stop after 3 items.
    // Because evaluation is strictly lazy, producer must stop at item 6!
    auto pipeline = async_counter(*io, 100, produced)
        | cn::filter([](const int& x) { return (x % 2) == 0; })
        | cn::map([](int x) { return std::format("v{}", x * 10); })
        | cn::take(3);

    auto results = cn::sync_await(*io, pipeline.collect());
    ASSERT_EQ(produced, 6);
    ASSERT_EQ(results.size(), 3U);
    ASSERT_EQ(results[0], std::string{"v20"});
    ASSERT_EQ(results[1], std::string{"v40"});
    ASSERT_EQ(results[2], std::string{"v60"});
}

TEST(coro_async_generator_supports_move_only_types_and_propagates_exceptions)
{
    auto io = cn::make_io_context();

    auto make_ptrs = [&]() -> cn::async_generator<std::unique_ptr<int>> {
        for (int i = 1; i <= 3; ++i)
        {
            co_await cn::async_sleep(*io, std::chrono::milliseconds{1});
            co_yield std::make_unique<int>(i * 100);
        }
    };

    int sum = 0;
    cn::sync_await(*io, make_ptrs().for_each([&](std::unique_ptr<int>& p) {
        sum += *p;
    }));
    ASSERT_EQ(sum, 600);

    // Exception propagation after yielding first item
    auto io2 = cn::make_io_context();
    auto check_exc = [&]() -> cn::task<void> {
        auto gen = throwing_stream(*io2);
        auto first = co_await gen.next();
        ASSERT_TRUE(first.has_value());
        ASSERT_EQ(*first, 7);

        bool caught = false;
        try
        {
            (void)co_await gen.next();
        }
        catch (const std::runtime_error& e)
        {
            caught = (std::string_view{e.what()} == "stream_boom");
        }
        ASSERT_TRUE(caught);
    };
    cn::sync_await(*io2, check_exc());
}

RUN_TESTS()
