#include "common.hpp"
#include "httplib/util/when_all.hpp"

#include <catch2/catch_test_macros.hpp>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace
{
    struct LifetimeProbe
    {
        std::shared_ptr<int> value;
        std::shared_ptr<int> live_count;

        explicit LifetimeProbe(int v) : value(std::make_shared<int>(v)), live_count(std::make_shared<int>(1)) {}

        LifetimeProbe(LifetimeProbe const& other) : value(other.value), live_count(other.live_count)
        {
            ++*live_count;
        }

        LifetimeProbe(LifetimeProbe&& other) noexcept : value(std::move(other.value)), live_count(std::move(other.live_count))
        {
        }

        ~LifetimeProbe()
        {
            if (live_count)
            {
                --*live_count;
            }
        }

        bool
        alive() const noexcept
        {
            return value && live_count && *live_count > 0;
        }

        int
        copies_alive() const noexcept
        {
            return live_count ? *live_count : 0;
        }

        int
        get() const
        {
            return *value;
        }
    };

    net::awaitable<int>
    value(int v)
    {
        co_return v;
    }

    net::awaitable<int>
    fail_int()
    {
        throw std::runtime_error("boom");
        co_return 0;
    }
} // namespace

TEST_CASE("when_all: lvalue vector is copied, not emptied", "[when-all]")
{
    test_common::run_error(
        [](net::thread_pool&) -> net::awaitable<void>
        {
            std::vector<std::function<net::awaitable<int>()>> ops;
            ops.emplace_back([] { return value(1); });
            ops.emplace_back([] { return value(2); });

            auto const first = co_await httplib::util::when_all(ops);
            REQUIRE(first == std::vector<int> { 1, 2 });

            REQUIRE(ops[0]);
            REQUIRE(ops[1]);
            auto const second = co_await httplib::util::when_all(ops);
            REQUIRE(second == first);
        });
}

TEST_CASE("when_all: rvalue vector accepts move-only awaitables", "[when-all]")
{
    test_common::run_error(
        [](net::thread_pool&) -> net::awaitable<void>
        {
            std::vector<net::awaitable<int>> ops;
            ops.push_back(value(10));
            ops.push_back(value(20));

            auto const result = co_await httplib::util::when_all(std::move(ops));
            REQUIRE(result == std::vector<int> { 10, 20 });
        });
}

TEST_CASE("when_all: variadic overload compiles and preserves order", "[when-all]")
{
    test_common::run_error(
        [](net::thread_pool&) -> net::awaitable<void>
        {
            auto const result = co_await httplib::util::when_all(value(1), value(2), value(3));
            REQUIRE(result == std::vector<int> { 1, 2, 3 });
        });
}

TEST_CASE("when_all: error is rethrown", "[when-all]")
{
    test_common::run_error(
        [](net::thread_pool&) -> net::awaitable<void>
        {
            std::vector<std::function<net::awaitable<int>()>> ops;
            ops.emplace_back([] { return value(1); });
            ops.emplace_back(fail_int);

            bool threw = false;
            try
            {
                (void)co_await httplib::util::when_all(ops);
            }
            catch (std::runtime_error const& e)
            {
                threw = std::string(e.what()) == "boom";
            }
            REQUIRE(threw);
        });
}

TEST_CASE("when_all_fail_fast: first error is rethrown", "[when-all]")
{
    test_common::run_error(
        [](net::thread_pool&) -> net::awaitable<void>
        {
            std::vector<std::function<net::awaitable<void>()>> ops;
            ops.emplace_back(
                []() -> net::awaitable<void>
                {
                    throw std::runtime_error("boom");
                    co_return;
                });
            ops.emplace_back(
                []() -> net::awaitable<void>
                {
                    co_return;
                });

            bool threw = false;
            try
            {
                co_await httplib::util::when_all_fail_fast(ops);
            }
            catch (std::runtime_error const& e)
            {
                threw = std::string(e.what()) == "boom";
            }
            REQUIRE(threw);
        });
}

TEST_CASE("when_all: void operations run once each", "[when-all]")
{
    test_common::run_error(
        [](net::thread_pool&) -> net::awaitable<void>
        {
            int a = 0;
            int b = 0;
            co_await httplib::util::when_all(
                [&]() -> net::awaitable<void>
                {
                    ++a;
                    co_return;
                },
                [&]() -> net::awaitable<void>
                {
                    ++b;
                    co_return;
                });
            REQUIRE(a == 1);
            REQUIRE(b == 1);
        });
}

TEST_CASE("when_all: by-move captured object survives source scope exit", "[when-all]")
{
    test_common::run_error(
        [](net::thread_pool&) -> net::awaitable<void>
        {
            std::vector<std::move_only_function<net::awaitable<int>()>> ops;
            {
                LifetimeProbe probe(7);
                ops.emplace_back(
                    [probe = std::move(probe)]() mutable -> net::awaitable<int>
                    {
                        // 源对象已出作用域，所有权已移入 op 内的捕获对象。
                        REQUIRE(probe.alive());
                        REQUIRE(probe.copies_alive() == 1);
                        co_return probe.get();
                    });
            }

            auto const result = co_await httplib::util::when_all(std::move(ops));
            REQUIRE(result == std::vector<int> { 7 });
        });
}
