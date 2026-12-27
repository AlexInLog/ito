#include "common.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/trompeloeil.hpp>
#include <ito/async/future.hpp>
#include <ito/async/sleep.hpp>
#include <ito/coro.hpp>
#include <ito/details/ready_node.hpp>
#include <ito/exceptions.hpp>
#include <ito/loop.hpp>
#include <ito/task.hpp>
#include <trompeloeil/mock.hpp>
#include <trompeloeil/sequence.hpp>

#include <array>
#include <chrono>
#include <concepts>
#include <coroutine>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

namespace
{
    using blocking_hint = std::optional<std::chrono::steady_clock::time_point>;

    class blocking_hint_probe final : public ito::details::intrusive_ready_node
    {
    public:
        explicit blocking_hint_probe(ito::async::promise<blocking_hint> promise) noexcept
            : intrusive_ready_node{g_S_OPS}
            , m_promise{std::move(promise)}
        {
        }

    private:
        static void invoke(intrusive_ready_node& self, blocking_hint hint) noexcept
        {
            // Only blocking_hint_probe installs this operations table.
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast)
            static_cast<blocking_hint_probe&>(self).m_promise.set_result(hint);
        }

        constexpr static ops g_S_OPS{.invoke = &invoke};

        ito::async::promise<blocking_hint> m_promise;
    };
} // namespace


TEST_CASE("loop bounds self to current")
{
    ito::loop loop{};
    REQUIRE_THROWS_AS(ito::loop::current(), ito::exceptions::invalid_loop_state);

    loop.run_until_complete([&]() -> ito::coro<> {
        REQUIRE(&loop == &ito::loop::current());
        co_return;
    }());

    REQUIRE_THROWS_AS(ito::loop::current(), ito::exceptions::invalid_loop_state);
}

TEST_CASE("can't run loop inside loop")
{
    ito::loop loop{};
    loop.run_until_complete([]() -> ito::coro<> {
        REQUIRE_THROWS_AS(
            ito::loop{}.run_until_complete([]() -> ito::coro<> {
                co_return;
            }()),
            ito::exceptions::invalid_loop_state
        );
        co_return;
    }());
}

TEST_CASE("can't run same loop inside loop")
{
    ito::loop loop{};
    loop.run_until_complete([&]() -> ito::coro<> {
        REQUIRE_THROWS_AS(
            loop.run_until_complete([]() -> ito::coro<> {
                co_return;
            }()),
            ito::exceptions::invalid_loop_state
        );
        co_return;
    }());
}

TEST_CASE("schedule relatively to run_until_complete")
{
    ito::loop             loop{};
    call_mock             mock{};
    trompeloeil::sequence s{};

    SECTION("no-op coro")
    {
        const auto first = loop.schedule([&]() noexcept { mock.call(1); });
        // queued by the coroutine but held out here, so it outlives the coroutine and runs during the next run
        std::optional<ito::scheduled_callback<>> second{};

        {
            REQUIRE_CALL(mock, call(1)).IN_SEQUENCE(s);

            loop.run_until_complete([&]() -> ito::coro<> {
                second.emplace(loop.schedule([&]() noexcept { mock.call(2); }, ito::type_erased));
                co_return;
            }());
        }

        const auto third = loop.schedule([&]() noexcept { mock.call(3); });

        REQUIRE_CALL(mock, call(2)).IN_SEQUENCE(s);
        REQUIRE_CALL(mock, call(3)).IN_SEQUENCE(s);
        loop.run_until_complete([&]() -> ito::coro<> {
            co_return;
        }());
    }

    SECTION("suspending coro")
    {
        const auto first = loop.schedule([&]() noexcept { mock.call(1); });

        REQUIRE_CALL(mock, call(1)).IN_SEQUENCE(s);

        REQUIRE_THROWS_AS(
            loop.run_until_complete([&]() -> ito::coro<> {
                const auto second = loop.schedule([&]() noexcept { mock.call(2); });
                REQUIRE_CALL(mock, call(2)).IN_SEQUENCE(s);

                co_await std::suspend_always{};
                co_return;
            }()),
            ito::exceptions::empty_value
        );

        const auto never_run = loop.schedule([&]() noexcept { mock.call(3); });
    }
}

template<typename Fn>
concept schedule_accepts = requires(ito::loop& loop, Fn fn) { loop.schedule(std::move(fn)); };

TEST_CASE("schedule preserves the callable type unless erasure is requested")
{
    const auto callback = []() noexcept {
    };
    using callback_type = std::decay_t<decltype(callback)>;

    STATIC_REQUIRE(std::same_as<decltype(std::declval<ito::loop&>().schedule(callback)), ito::scheduled_callback<callback_type>>);
    STATIC_REQUIRE(std::same_as<decltype(std::declval<ito::loop&>().schedule(callback, ito::type_erased)), ito::scheduled_callback<>>);

    struct throwing_move
    {
        throwing_move()                     = default;
        throwing_move(const throwing_move&) = delete;
        // NOLINTNEXTLINE(cppcoreguidelines-noexcept-move-operations,performance-noexcept-move-constructor)
        throwing_move(throwing_move&&) { throw std::runtime_error{"callback move failed"}; }
        throwing_move& operator=(const throwing_move&) = delete;
        throwing_move& operator=(throwing_move&&)      = delete;
        ~throwing_move()                               = default;

        void operator()() noexcept { }
    };

    STATIC_REQUIRE_FALSE(schedule_accepts<throwing_move>);
    STATIC_REQUIRE(requires(ito::loop& loop, throwing_move&& fn) { loop.schedule(std::move(fn), ito::type_erased); });
    ito::loop loop{};
    REQUIRE_THROWS_AS(loop.schedule(throwing_move{}, ito::type_erased), std::runtime_error);
}

TEST_CASE("schedule only accepts callbacks that can't throw")
{
    // a callback has nobody awaiting it, so a throwing one is rejected at compile time rather than unwinding
    // whichever run_until_complete() happens to be running
    STATIC_REQUIRE(schedule_accepts<decltype([]() noexcept { })>);
    STATIC_REQUIRE_FALSE(schedule_accepts<decltype([]() { })>);
    STATIC_REQUIRE_FALSE(schedule_accepts<std::function<void()>>);

    // callbacks are stored move-only, so they can own move-only state instead of referencing it
    STATIC_REQUIRE(schedule_accepts<decltype([p = std::unique_ptr<int>{}]() noexcept { })>);

    // a raw coroutine handle is rejected: resuming can throw, and a frame is only ever queued through its promise's
    // node, which unlinks itself if the frame is destroyed while queued
    STATIC_REQUIRE_FALSE(schedule_accepts<std::coroutine_handle<>>);
}

TEST_CASE("posted callbacks share the ready queue and defer work posted during a tick")
{
    ito::loop        loop{};
    std::vector<int> order{};

    loop.post([&, value = std::make_unique<int>(1)]() noexcept {
        order.push_back(*value);
        loop.post([&]() noexcept { order.push_back(3); });
    });
    const auto scheduled = loop.schedule([&]() noexcept { order.push_back(2); });
    REQUIRE(order.empty());

    loop.run_until_complete([]() -> ito::coro<> {
        co_return;
    }());
    REQUIRE(order == std::vector{1, 2});

    loop.run_until_complete([]() -> ito::coro<> {
        co_return;
    }());
    REQUIRE(order == std::vector{1, 2, 3});
}

TEST_CASE("destroying the loop releases pending posted callbacks and leaves borrowed handles alive")
{
    auto token    = std::make_shared<int>(0);
    auto callback = [token]() noexcept {
        ++*token;
    };
    std::optional<ito::scheduled_callback<decltype(callback)>> scheduled{};
    {
        ito::loop loop{};
        loop.run_until_complete([&]() -> ito::coro<> {
            loop.post([token]() noexcept { ++*token; });
            co_return;
        }());
        scheduled.emplace(loop.schedule(std::move(callback)));
        REQUIRE(*token == 0);
        REQUIRE(token.use_count() == 3);
    }

    REQUIRE(*token == 0);
    REQUIRE(token.use_count() == 2);
    scheduled.reset();
    REQUIRE(token.use_count() == 1);
}

TEST_CASE("scheduled callbacks and what they capture")
{
    SECTION("a callback owning a promise resolves it")
    {
        // the coroutine can only finish if the callback resolved its future; otherwise the loop runs dry
        // and run_until_complete() throws empty_value
        ito::loop loop{};
        REQUIRE_NOTHROW(loop.run_until_complete([&]() -> ito::coro<> {
            auto [promise, future] = ito::async::promise<>::create();
            const auto resolve     = loop.schedule([p = std::move(promise)]() mutable noexcept { p.set_result(); });
            co_await std::move(future);
        }()));
    }

    SECTION("a callback is cancelled when its scheduled_callback dies before it runs")
    {
        ito::loop loop{};
        bool      ran = false;
        loop.run_until_complete([&]() -> ito::coro<> {
            const auto callback = loop.schedule([&]() noexcept { ran = true; });
            co_return; // `callback` dies with this coroutine's locals, before the loop reaches it
        }());

        loop.run_until_complete([]() -> ito::coro<> {
            co_return;
        }());
        REQUIRE_FALSE(ran);
    }

    auto token = std::make_shared<int>(0);

    SECTION("small callback stored inline")
    {
        SECTION("is destroyed right after it runs, while its scheduled_callback still lives")
        {
            ito::loop  loop{};
            const auto callback = loop.schedule([token]() noexcept { ++*token; }, ito::type_erased);
            loop.run_until_complete([]() -> ito::coro<> {
                co_return;
            }());

            REQUIRE(*token == 1);
            REQUIRE(token.use_count() == 1);
        }
        SECTION("is destroyed with its scheduled_callback if it never runs, even one that outlives the loop")
        {
            std::optional<ito::scheduled_callback<>> callback{};
            {
                ito::loop loop{};
                callback.emplace(loop.schedule([token]() noexcept { ++*token; }, ito::type_erased));
            }
            REQUIRE(*token == 0);
            REQUIRE(token.use_count() == 2);

            callback.reset();
            REQUIRE(token.use_count() == 1);
        }
    }

    SECTION("big callback stored on the heap")
    {
        std::array<int, 16> padding{};

        SECTION("is destroyed right after it runs, while its scheduled_callback still lives")
        {
            ito::loop  loop{};
            const auto callback = loop.schedule([token, padding]() noexcept { *token += 1 + padding.front(); }, ito::type_erased);
            loop.run_until_complete([]() -> ito::coro<> {
                co_return;
            }());

            REQUIRE(*token == 1);
            REQUIRE(token.use_count() == 1);
        }
        SECTION("is destroyed with its scheduled_callback if it never runs, even one that outlives the loop")
        {
            std::optional<ito::scheduled_callback<>> callback{};
            {
                ito::loop loop{};
                callback.emplace(loop.schedule([token, padding]() noexcept { *token += 1 + padding.front(); }, ito::type_erased));
            }
            REQUIRE(*token == 0);
            REQUIRE(token.use_count() == 2);

            callback.reset();
            REQUIRE(token.use_count() == 1);
        }
    }
}

TEST_CASE("scheduling order")
{
    ito::loop             loop{};
    call_mock             mock{};
    trompeloeil::sequence s{};

    SECTION("a finished task resumes its awaiter inline, ahead of work the task scheduled")
    {
        // held out here: the callback must outlive `child`, which finishes before it runs
        std::optional<ito::scheduled_callback<>> from_child{};
        auto                                     child = [&]() -> ito::coro<int> {
            from_child.emplace(loop.schedule([&]() noexcept { mock.call(2); }, ito::type_erased));
            co_return 1;
        };

        REQUIRE_CALL(mock, call(1)).IN_SEQUENCE(s);
        REQUIRE_CALL(mock, call(2)).IN_SEQUENCE(s);

        loop.run_until_complete([&]() -> ito::coro<> {
            auto task = loop.create_task(child());
            mock.call(co_await std::move(task));

            // give the callback queued by `child` a chance to run before this coroutine finishes
            auto [tick_promise, tick] = ito::async::promise<>::create();
            const auto resolve_tick   = loop.schedule([&]() noexcept { tick_promise.set_result(); });
            co_await std::move(tick);
        }());
    }
    SECTION("resolving a promise schedules its awaiter behind already-queued work, never inline")
    {
        REQUIRE_CALL(mock, call(1)).IN_SEQUENCE(s);
        REQUIRE_CALL(mock, call(2)).IN_SEQUENCE(s);
        REQUIRE_CALL(mock, call(3)).IN_SEQUENCE(s);

        loop.run_until_complete([&]() -> ito::coro<> {
            auto [promise, f] = ito::async::promise<>::create();
            std::optional<ito::scheduled_callback<>> nested{};
            const auto                               outer = loop.schedule([&]() noexcept {
                nested.emplace(loop.schedule([&]() noexcept { mock.call(2); }, ito::type_erased));
                promise.set_result();
                mock.call(1);
            });
            co_await std::move(f);
            mock.call(3);
        }());
    }
}

TEST_CASE("a timer that expires during a tick resumes on the next tick, after work queued during that tick")
{
    ito::loop             loop{};
    call_mock             mock{};
    trompeloeil::sequence s{};

    REQUIRE_CALL(mock, call(1)).IN_SEQUENCE(s);
    REQUIRE_CALL(mock, call(2)).IN_SEQUENCE(s);
    REQUIRE_CALL(mock, call(3)).IN_SEQUENCE(s);
    REQUIRE_CALL(mock, call(4)).IN_SEQUENCE(s);

    loop.run_until_complete([&]() -> ito::coro<> {
        const auto                               deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(20);
        std::optional<ito::scheduled_callback<>> nested{};
        const auto                               busy         = loop.schedule([&]() noexcept {
            while (std::chrono::steady_clock::now() < deadline)
            {
            }
            mock.call(1);
        });
        const auto                               queue_nested = loop.schedule([&]() noexcept {
            mock.call(2);
            nested.emplace(loop.schedule([&]() noexcept { mock.call(3); }, ito::type_erased));
        });
        co_await ito::async::sleep_until(deadline);
        mock.call(4);
    }());
}

TEST_CASE("the loop disallows blocking while work is queued for the next tick")
{
    ito::loop loop{};

    loop.run_until_complete([&]() -> ito::coro<> {
        auto [current_promise, current_hint] = ito::async::promise<blocking_hint>::create();
        auto [next_promise, next_hint]       = ito::async::promise<blocking_hint>::create();
        blocking_hint_probe current{std::move(current_promise)};
        blocking_hint_probe next{std::move(next_promise)};

        const auto enqueue_next = loop.schedule([&]() noexcept { ito::details::loop_internals::schedule(loop, next); });
        ito::details::loop_internals::schedule(loop, current);

        // Wait for the next-tick probe first so the current probe doesn't queue this coroutine behind it.
        const auto idle_hint = co_await std::move(next_hint);
        const auto busy_hint = co_await std::move(current_hint);
        REQUIRE_FALSE(busy_hint.has_value());
        REQUIRE(idle_hint == std::chrono::steady_clock::time_point{});
    }());
}

TEST_CASE("the loop limits blocking to the earliest pending timer when no ready work remains")
{
    using clock = std::chrono::steady_clock;
    ito::loop loop{};

    loop.run_until_complete([&]() -> ito::coro<> {
        const auto earliest    = clock::now() + std::chrono::hours{1};
        const auto latest      = earliest + std::chrono::hours{1};
        auto       sleep_until = [](clock::time_point deadline) -> ito::coro<> {
            co_await ito::async::sleep_until(deadline);
        };
        // Both tasks register their timers before the probe runs. Completing the test cancels both sleeps.
        const auto later   = loop.create_task(sleep_until(latest));
        const auto earlier = loop.create_task(sleep_until(earliest));

        auto [promise, future] = ito::async::promise<blocking_hint>::create();
        blocking_hint_probe probe{std::move(promise)};
        ito::details::loop_internals::schedule(loop, probe);

        const auto hint = co_await std::move(future);
        REQUIRE(hint == earliest);
    }());
}

TEST_CASE("run_until_complete stops as soon as its coroutine is done, leaving the rest of the tick queued")
{
    ito::loop             loop{};
    call_mock             mock{};
    trompeloeil::sequence s{};

    // held out here, so they outlive the coroutine and `queued_behind` can still run in the next run
    std::optional<ito::scheduled_callback<>> resolve{};
    std::optional<ito::scheduled_callback<>> queued_behind{};

    loop.run_until_complete([&]() -> ito::coro<> {
        auto [promise, future] = ito::async::promise<>::create();
        resolve.emplace(loop.schedule(
            [&]() noexcept {
                // queues this coroutine, then `queued_behind` after it, both for the next tick
                promise.set_result();
                queued_behind.emplace(loop.schedule([&]() noexcept { mock.call(1); }, ito::type_erased));
            },
            ito::type_erased
        ));
        co_await std::move(future);
    }());

    // the coroutine finished first in its tick, so `queued_behind` hasn't run; it runs first in the next run
    REQUIRE_CALL(mock, call(1)).IN_SEQUENCE(s);
    REQUIRE_CALL(mock, call(2)).IN_SEQUENCE(s);
    loop.run_until_complete([&]() -> ito::coro<> {
        mock.call(2);
        co_return;
    }());
}

TEST_CASE("a running callback may destroy scheduled callbacks")
{
    ito::loop loop{};
    auto      token = std::make_shared<int>(0);

    SECTION("its own: it keeps running, and its captures are released once it returns")
    {
        auto verify_self_destruction = [&](auto schedule) {
            std::function<void()> reset;
            auto                  callback = [&reset, token]() noexcept {
                reset();
                ++*token;
            };
            std::optional<decltype(schedule(std::move(callback)))> self{};
            reset = [&self] {
                self.reset();
            };
            self.emplace(schedule(std::move(callback)));
            loop.run_until_complete([]() -> ito::coro<> {
                co_return;
            }());

            REQUIRE_FALSE(self.has_value());
            REQUIRE(*token == 1);
            REQUIRE(token.use_count() == 1);
        };

        SECTION("typed handle")
        {
            verify_self_destruction([&loop](auto&& callback) { return loop.schedule(std::forward<decltype(callback)>(callback)); });
        }
        SECTION("type-erased handle")
        {
            verify_self_destruction([&loop](auto&& callback) {
                return loop.schedule(std::forward<decltype(callback)>(callback), ito::type_erased);
            });
        }
    }
    SECTION("one still queued behind it, which then never runs")
    {
        std::optional<ito::scheduled_callback<>> second{};
        const auto                               first = loop.schedule([&second]() noexcept { second.reset(); });
        second.emplace(loop.schedule([token]() noexcept { ++*token; }, ito::type_erased));
        loop.run_until_complete([]() -> ito::coro<> {
            co_return;
        }());

        REQUIRE(*token == 0);
        REQUIRE(token.use_count() == 1);
    }
}

TEST_CASE("moving a queued scheduled_callback keeps its place in the queue")
{
    ito::loop        loop{};
    std::vector<int> order{};

    const auto first           = loop.schedule([&order]() noexcept { order.push_back(1); });
    const auto middle_callback = [&order]() noexcept {
        order.push_back(2);
    };
    std::optional<decltype(loop.schedule(middle_callback))> second{loop.schedule(middle_callback)};
    const auto                                              third = loop.schedule([&order]() noexcept { order.push_back(3); });

    // moved after `third` was queued: it must still run between `first` and `third`
    const auto moved = std::move(*second);
    second.reset();

    loop.run_until_complete([]() -> ito::coro<> {
        co_return;
    }());
    REQUIRE(order == std::vector<int>{1, 2, 3});
}

TEST_CASE("destroying the loop releases pending spawned task and leaves borrowed handles alive")
{
    auto token    = std::make_shared<int>(0);
    auto callback = [token]() noexcept {
        ++*token;
    };
    std::optional<ito::scheduled_callback<decltype(callback)>> scheduled{};
    {
        ito::loop loop{};
        loop.run_until_complete([&]() -> ito::coro<> {
            loop.spawn([](std::shared_ptr<int> token) noexcept -> ito::coro<void> {
                ++*token;
                co_return;
            }(token));
            co_return;
        }());
        scheduled.emplace(loop.schedule(std::move(callback)));
        REQUIRE(*token == 0);
        REQUIRE(token.use_count() == 3);
    }

    REQUIRE(*token == 0);
    REQUIRE(token.use_count() == 2);
    scheduled.reset();
    REQUIRE(token.use_count() == 1);
}

TEST_CASE("destroying the loop releases a suspended spawned coroutine")
{
    auto token = std::make_shared<int>(0);
    {
        ito::loop loop{};
        SECTION("sleeping until a future deadline")
        {
            loop.spawn([](std::shared_ptr<int> token) -> ito::coro<> {
                ++*token;
                co_await ito::async::sleep_for(std::chrono::hours(1));
            }(token));
        }
        SECTION("waiting for an unresolved future")
        {
            loop.spawn([](std::shared_ptr<int> token) -> ito::coro<> {
                auto [promise, future] = ito::async::promise<void>::create();
                ++*token;
                co_await std::move(future);
            }(token));
        }
        SECTION("waiting for a queued child task")
        {
            loop.spawn([](std::shared_ptr<int> token) -> ito::coro<> {
                ++*token;
                co_await ito::loop::current().create_task([]() -> ito::coro<> {
                    co_return;
                }());
            }(token));
        }

        // The root runs after the spawned coroutine suspends and before any queued child starts.
        loop.run_until_complete([]() -> ito::coro<> {
            co_return;
        }());
        REQUIRE(*token == 1);
        REQUIRE(token.use_count() == 2);
    }

    REQUIRE(token.use_count() == 1);
}

TEST_CASE("a promise outliving the loop observes the loss of its spawned waiter")
{
    auto [promise, future] = ito::async::promise<void>::create();
    bool started           = false;
    {
        ito::loop loop{};
        loop.spawn([](ito::async::future<void> future, bool& started) -> ito::coro<> {
            started = true;
            co_await std::move(future);
        }(std::move(future), started));

        loop.run_until_complete([]() -> ito::coro<> {
            co_return;
        }());
        REQUIRE(started);
        REQUIRE_FALSE(promise.is_settled());
    }

    REQUIRE(promise.is_settled());
}

TEST_CASE("spawned coro could be awaited inside via future")
{
    auto      token = std::make_shared<int>();
    ito::loop loop{};
    loop.run_until_complete([&]() -> ito::coro<> {
        auto [p_before, f_before] = ito::async::promise<void>::create();
        auto [p_main, f_main]     = ito::async::promise<void>::create();
        auto [p_after, f_after]   = ito::async::promise<void>::create();

        auto coro = [&](auto) noexcept -> ito::coro<void> {
            p_before.set_result();
            co_await std::move(f_main);
            p_after.set_result();
        };
        loop.spawn(coro(token));

        co_await std::move(f_before);
        p_main.set_result();
        co_await std::move(f_after);

        co_return;
    }());

    REQUIRE(token.use_count() == 1);
}

TEST_CASE("spawned coro could be awaited inside via coro")
{
    ito::loop loop{};
    auto      token = std::make_shared<int>();
    loop.run_until_complete([&]() -> ito::coro<> {
        auto [p_before, f_before] = ito::async::promise<void>::create();
        auto [p_main, f_main]     = ito::async::promise<void>::create();
        auto [p_after, f_after]   = ito::async::promise<void>::create();

        auto coro = [&](auto) noexcept -> ito::coro<void> {
            p_before.set_result();

            auto inner = [&]() noexcept -> ito::coro<void> {
                co_await std::move(f_main);
                co_return;
            };
            co_await inner();
            p_after.set_result();
        };
        loop.spawn(coro(token));

        co_await std::move(f_before);
        p_main.set_result();
        co_await std::move(f_after);

        co_return;
    }());

    REQUIRE(token.use_count() == 1);
}
