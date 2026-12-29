# ito

[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](LICENSE) [![Quality Gate Status](https://sonarcloud.io/api/project_badges/measure?project=AlexInLog_ito&metric=alert_status)](https://sonarcloud.io/summary/new_code?id=AlexInLog_ito) [![Coverage](https://sonarcloud.io/api/project_badges/measure?project=AlexInLog_ito&metric=coverage)](https://sonarcloud.io/summary/new_code?id=AlexInLog_ito)

A C++20 async runtime, aiming for an `asyncio`-style API with a work-stealing scheduler and an `io_uring`-based reactor.

> [!IMPORTANT]
> **Status: early stage.** The public API is unstable and internals described in the roadmap below are not implemented yet. See [Current state](#current-state) for what actually exists today.

## Why

Most C++ coroutine libraries either expose raw, easy-to-misuse primitives, or hide everything behind a heavyweight framework. `ito` is an attempt to land in between: a small, explicit `coro<T>` type with predictable ownership rules, built up incrementally into a real multi-threaded runtime.

## Current state

What exists right now:

- `ito::coro<T>` — a lazily-started, single-owner coroutine type (`initial_suspend` = always suspend). Supports `T = void` and move-only result types.
- `ito::loop` — runs the coroutines and tasks scheduled onto it.
- Exception propagation from the coroutine body to the caller via `ito::exceptions::*`.
- Chaining: a `coro<T>` can `co_await` another `coro<U>`.
- `ito::async::promise<T>`/`ito::async::future<T>` — `std::promise`/`std::future`-style split: `promise<T>::create()`
  returns a connected pair, `promise<T>` is the write side (`set_result`/`set_exception`), `future<T>` is the
  single-consumption, `co_await`-able read side.
- `ito::task<T>` — created via `loop.create_task(coro)`, starts running independently of when (or whether) it's
  `co_await`ed; destroying it before it's awaited cancels it. A task that hasn't started never runs; a task suspended
  on a `future` or a sleep has its coroutine frame destroyed at that suspension point, so locals are destroyed but
  nothing after the `co_await` runs. There's no cooperative cancellation signal yet, so the task can't observe or
  react to being cancelled. An exception thrown inside a task is rethrown by `co_await`; if the task is destroyed
  without being awaited, the exception is dropped silently.
- `ito::async::sleep_for`/`ito::async::sleep_until` — suspend a coroutine until a duration elapses or a
  `steady_clock` deadline is reached, backed by a timer queue on `ito::loop`.
- A `future<T>` or a sleep can only be awaited from an ito coroutine (`coro<T>`, or a task's body): waking it queues
  the awaiting coroutine's own node, which other coroutine types don't have. Awaiting one from a different coroutine
  type is a compile error.
- `loop.schedule(callback)` — queues a callback for the next tick and returns a `scheduled_callback<F>` that
  stores the callable inline, regardless of capture size. The loop allocates no storage for it. The callable must
  be nothrow-invocable and nothrow-movable. If you only need to keep the callback alive, bind it with
  `const auto _ = loop.schedule(callback);`. Destroying the handle before invocation cancels the callback.

  ```cpp
  auto [promise, future] = ito::async::promise<int>::create();
  const auto resolve     = loop.schedule([&]() noexcept { promise.set_result(42); });
  const int  value       = co_await std::move(future);
  ```

- `loop.schedule(callback, ito::type_erased)` — returns a `scheduled_callback<>` for storage alongside
  callbacks of different types or for callables whose move may throw. Large, over-aligned, or potentially
  throwing-move callables use heap storage.
- `loop.post(callback)` — allocates a loop-owned callback and returns no handle. Prefer `schedule(callback)`
  when the caller can keep a handle. The loop releases posted captures after invocation or discards the callback
  during teardown. Captured references must stay valid for the callback's lifetime.

What's *not* here yet (see [Roadmap](#roadmap)): multi-threading, work-stealing, I/O, cooperative cancellation.

### Scheduling order

- `ito::loop` runs in ticks. At the start of a tick it moves every timer whose deadline has passed onto the ready
  queue, then runs exactly the entries that were queued at that point. Anything scheduled while the tick runs
  (`schedule`, `post`, `create_task`, resumes) waits for the next tick, in FIFO order.
- When a `coro<T>` or `task<T>` finishes, the coroutine awaiting it resumes right away, without a trip through the
  queue.
- Resolving or destroying a `promise<T>` never resumes the coroutine awaiting its `future<T>` inside that call: the
  resume is queued behind whatever is already scheduled.

### Future waiter lifetime

Await a pending future on a running ito loop. Keep that loop alive until the promise queues the resume or
you cancel the waiter by destroying its owning task. This also applies when the task awaits a child coroutine
that waits on the future. Declaring the loop before the task handle gives them the required destruction order.

On the same thread, you can resolve or destroy the promise between `run_until_complete()` calls. The next run
of that loop can then deliver the result, exception, or `broken_future`. Destroying the loop with a pending
future waiter violates the lifetime contract. Later promise resolution or destruction can access a dangling
loop pointer.

### Runtime checks

`ITO_DEBUG=1` enables ito assertions and tracks pending future waiters so loop teardown can detect lifetime
violations. It defaults to `0` when `NDEBUG` is defined and `1` otherwise. To enable checks in an optimized
build, add `-DITO_DEBUG=1` to the compiler flags or use `target_compile_definitions(my_app PRIVATE ITO_DEBUG=1)`.
Use the same value in every translation unit that includes ito because it changes the layout of `ito::loop`.

### Example

```cpp
#include <ito/coro.hpp>
#include <ito/loop.hpp>

ito::coro<int> compute()
{
    co_return 42;
}

ito::coro<std::string> greet()
{
    const int value = co_await compute();
    co_return "answer: " + std::to_string(value);
}

int main()
{
    ito::loop   loop;
    std::string result = loop.run_until_complete(greet());
    // result == "answer: 42"
}
```

`loop.create_task` queues a coroutine to start running on the next scheduler tick, whether or not you ever `co_await` it, as long as the task stays alive; destroying it before it's awaited cancels it:

```cpp
#include <ito/coro.hpp>
#include <ito/loop.hpp>
#include <ito/task.hpp>

int main()
{
    ito::loop loop;
    int       result = loop.run_until_complete([&loop]() -> ito::coro<int> {
        auto task = loop.create_task(compute());
        // `task` is queued, not running yet: it starts once this coroutine
        // suspends, which is what `co_await` below does
        co_return co_await std::move(task);
    }());
    // result == 42
}
```

A coroutine lambda's captures live in the lambda object, not in the coroutine, so don't pass a capturing lambda
straight to `create_task` as a temporary: `loop.create_task([&]() -> ito::coro<> { ... }())` destroys the lambda,
and with it the captures, before the task runs. Name the lambda so it outlives the task, or pass what the body needs
as parameters. Calling one inline in `run_until_complete(...)` is fine, since the run finishes before that statement
does. clang-tidy's `cppcoreguidelines-avoid-capturing-lambda-coroutines` flags capturing coroutine lambdas, if you
want a check for this in your own code; it can't tell the safe form from the unsafe one, so expect it to flag both.

`ito::async::sleep_for`/`sleep_until` suspend the calling coroutine without blocking other queued work; the loop
resumes it once its deadline is reached:

```cpp
#include <ito/async/sleep.hpp>
#include <ito/coro.hpp>
#include <ito/loop.hpp>

#include <chrono>

int main()
{
    ito::loop loop;
    loop.run_until_complete([]() -> ito::coro<> {
        co_await ito::async::sleep_for(std::chrono::milliseconds(10));
        co_return;
    }());
}
```

### More examples

[`examples/`](examples) has two small programs:

- `sleep_sort.cpp` sorts numbers by turning each one into a task that sleeps in proportion to its value.
- `downloads.cpp` draws progress bars for a few fake downloads running at once, and cancels the one that's still
  running at the deadline by destroying its task.

The presets that build the tests (`lint`, `release-tests`, `debug-tests`, the sanitizer presets) also build the
examples and run them as tests: each one checks its own result and exits non-zero if it's wrong.

## Roadmap

- [ ] Work-stealing multi-threaded scheduler
- [ ] `epoll/io_uring`-based reactor for async I/O
- [x] Timers / sleep
- [ ] Cancellation
- [ ] Structured concurrency helpers (`join`, `select`, task groups)

## Building

`ito` is header-only; dependencies are managed with [Conan](https://conan.io/) and fetched automatically through `cmake-conan` on first configure.

```bash
cmake --preset release
cmake --build --preset build
```

For local development, `lint` runs the same build with clang-tidy + cppcheck enabled:

```bash
cmake --preset lint
cmake --build --preset build
```

`tests/.clang-tidy` turns off two checks for the tests: `cppcoreguidelines-avoid-capturing-lambda-coroutines`, which
stays on for the library (see the `create_task` note above), and `clang-analyzer-core.StackAddressEscape`, which
reports a false positive on futures returned while their promise is still a local.

Useful CMake options:

| Option                | Default | Description                     |
|------------------------|---------|----------------------------------|
| `ITO_BUILD_TESTS`      | `OFF`   | Build the test suite            |
| `ITO_BUILD_BENCHMARKS` | `OFF`   | Build the benchmark suite       |
| `ITO_BUILD_EXAMPLES`   | `OFF`   | Build the examples              |

Requires a C++20-capable compiler.

## Testing

Tests use [Catch2](https://github.com/catchorg/Catch2) and [trompeloeil](https://github.com/rollbear/trompeloeil), and cover coroutine lifetime, result move/copy semantics, exception propagation, and timer/sleep scheduling. Allocation-failure paths are tested in a separate executable, `ito_alloc_failure_tests`, which replaces the global `operator new`; it isn't built under TSan, LSan or MSan, whose runtimes define their own.

```bash
ctest --preset tests
```

Sanitizer builds (ASan, TSan, LSan, UBSan, MSan) are available as configure presets (`sanitize-asan`, `sanitize-tsan`,
`sanitize-lsan`, `sanitize-ubsan`, `sanitize-msan`) for local and CI use — use the `sanitize` test preset with them:

```bash
cmake --preset sanitize-asan
cmake --build --preset build
ctest --preset sanitize
```

## Benchmarks

Build and run the Google Benchmark suite locally with Conan 2, CMake and Ninja.

```sh
cmake --preset benchmarks
cmake --build --preset build --target ito_benchmarks
./build/bin/ito_benchmarks --benchmark_filter='bm_(call|start).*'
```

The **Performance** workflow builds the proposed merge and its exact `main` base for each PR. On a
`main` push it compares each new first-parent commit with its parent. Both versions use Release
builds and the same runner, in baseline → candidate → candidate → baseline order. Each process
runs three repetitions per benchmark. The Actions summary reports the median of the two paired
percentage changes for CPU and wall time. A CPU change is flagged when both pairs agree outside
the 5% band. Flags are advisory. A failure to build or measure still fails the job.

The [performance dashboard](https://alexinlog.github.io/ito/) opens with every benchmark in one
searchable table, showing its latest CPU timing and a graph of recent changes. Click a benchmark
to expand its CPU and wall-time history with runner and commit filters and links to workflow runs.
Absolute timings are grouped by CPU model, runner OS, compiler and benchmark library.
Use **Change vs parent** to compare same-runner deltas across commits. Shared hosts still vary
within a run. Changes to benchmark code can affect the measurements. If the benchmark library
changes, the report keeps absolute timings and omits paired deltas. Raw repetitions are available
in the Actions artifacts for each attempt for 30 days.

After a PR benchmark run, **Performance PR report** updates one comment with a link to the Actions
run. If the results were archived, the comment also shows the result counts, the largest flagged
CPU changes, and a stable link to the interactive report. That link serves the latest successful
report for the PR after Pages deploys it, including when a later workflow publishes the site.
The report supports name, group, and result filters, CPU and wall-time views, and sorting.
Trusted code on `main` computes the published deltas from the PR run's per-batch timings.

## License

[MIT](LICENSE)
