#include <asio/co_spawn.hpp>
#include <asio/io_context.hpp>
#include <asio/post.hpp>
#include <asio/use_awaitable.hpp>
#include <benchmark/benchmark.h>
#include <ito/loop.hpp>

#include <coroutine>
#include <cstddef>
#include <exception>
#include <utility>
#include <vector>

namespace
{
    // Amortize frame creation and loop startup over repeated suspends of each worker.
    constexpr int rounds = 4096;

    struct ito_post
    {
        ito::loop& loop;

        bool await_ready() const noexcept { return false; }
        void await_suspend(std::coroutine_handle<ito::coro<>::promise_type> handle) const noexcept
        {
            ito::details::loop_internals::schedule(loop, handle.promise());
        }
        void await_resume() const noexcept { }
    };

    ito::coro<> ito_worker(ito::loop& loop)
    {
        for (int i = 0; i < rounds; ++i) co_await ito_post{.loop = loop};
    }

    ito::coro<> ito_batch(ito::loop& loop, int workers)
    {
        std::vector<ito::task<void>> tasks;
        tasks.reserve(static_cast<std::size_t>(workers));
        for (int i = 0; i < workers; ++i) tasks.push_back(loop.create_task(ito_worker(loop)));
        for (auto& task : tasks) co_await std::move(task);
    }

    asio::awaitable<void> asio_worker()
    {
        const auto executor = co_await asio::this_coro::executor;
        for (int i = 0; i < rounds; ++i) co_await asio::post(executor, asio::use_awaitable);
    }
} // namespace

// Compare an internal ito ready-queue enqueue with Asio's public coroutine post.
static void bm_coroutine_dispatch_ito(benchmark::State& state)
{
    const auto workers = static_cast<int>(state.range(0));
    ito::loop  loop;
    for (auto _ : state) loop.run_until_complete(ito_batch(loop, workers));
    state.SetItemsProcessed(state.iterations() * workers * rounds);
}
BENCHMARK(bm_coroutine_dispatch_ito)->Arg(1)->Arg(8)->Arg(64);

static void bm_coroutine_dispatch_asio(benchmark::State& state)
{
    const auto       workers = static_cast<int>(state.range(0));
    asio::io_context context{1};
    for (auto _ : state)
    {
        context.restart();
        for (int i = 0; i < workers; ++i)
            asio::co_spawn(context, asio_worker(), [](std::exception_ptr error) {
                if (error)
                    std::rethrow_exception(error);
            });
        context.run();
    }
    state.SetItemsProcessed(state.iterations() * workers * rounds);
}
BENCHMARK(bm_coroutine_dispatch_asio)->Arg(1)->Arg(8)->Arg(64);
