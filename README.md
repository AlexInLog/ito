# ito

[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](LICENSE) [![Quality Gate Status](https://sonarcloud.io/api/project_badges/measure?project=AlexInLog_ito&metric=alert_status)](https://sonarcloud.io/summary/new_code?id=AlexInLog_ito) [![Coverage](https://sonarcloud.io/api/project_badges/measure?project=AlexInLog_ito&metric=coverage)](https://sonarcloud.io/summary/new_code?id=AlexInLog_ito) [![CodSpeed Badge](https://img.shields.io/endpoint?url=https://app.codspeed.io//badge.json)](https://app.codspeed.io//AlexInLog/ito?utm_source=badge)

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
- `loop.schedule(callback)` — queues a plain callback to run on the next tick and returns an
  `ito::scheduled_callback`. Destroying that handle before the callback runs cancels it, so keep it alive until
  then; the compiler warns if you discard it. Callbacks must be `noexcept` (enforced at compile time): nothing awaits
  a callback, so there's nowhere to deliver its exception, and errors belong in coroutines and promises instead.
  Because a callback dies with its handle, it may reference whatever outlives the handle, such as the locals of the
  coroutine that holds it. Resolving a promise from a callback is the typical use:

  ```cpp
  auto [promise, future] = ito::async::promise<int>::create();
  const auto resolve     = loop.schedule([&]() noexcept { promise.set_result(42); });
  const int  value       = co_await std::move(future);
  ```

What's *not* here yet (see [Roadmap](#roadmap)): multi-threading, work-stealing, I/O, cooperative cancellation.

### Scheduling order

- `ito::loop` runs in ticks. At the start of a tick it moves every timer whose deadline has passed onto the ready
  queue, then runs exactly the entries that were queued at that point. Anything scheduled while the tick runs
  (`schedule`, `create_task`, resumes) waits for the next tick, in FIFO order.
- When a `coro<T>` or `task<T>` finishes, the coroutine awaiting it resumes right away, without a trip through the
  queue.
- Resolving or destroying a `promise<T>` never resumes the coroutine awaiting its `future<T>` inside that call: the
  resume is queued behind whatever is already scheduled.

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
- [ ] `io_uring`-based reactor for async I/O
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

Benchmarks live in `benchmarks/` and run via Google Benchmarks but patched by [codspeed.io](https://codspeed.io/). CI tracks results over time and posts
regressions as PR comments. Historical results at [codspeed](https://app.codspeed.io/AlexInLog/ito)

The `bm_coroutine_dispatch` benchmarks compare ito's internal ready queue with standalone Asio's
`co_await asio::post` at 1, 8, and 64 coroutines. Conan supplies Asio for benchmark builds.

```bash
cmake --preset benchmarks
cmake --build --preset build --target ito_benchmarks
./build/bin/ito_benchmarks --benchmark_filter=bm_coroutine_dispatch
```

On Linux with liburing installed, `ito_example_tcp_server` accepts `ito` (the default), `asio`, or `raw`.
The coroutine variants both use io_uring on one event-loop thread. Run one server at a time on port 8888.

```bash
cmake --preset release -DITO_BUILD_EXAMPLES=ON
cmake --build --preset build --target ito_example_tcp_server
./build/bin/ito_example_tcp_server asio
```

The `ito` driver can wait for a completion when it is the only ready node and there are no pending
timers. Use `ito-poll` to compare against continuous polling. Use `ito-stats` to count pump passes,
empty passes, drained completions, and calls to the wait path. Each stats line covers one group of
overlapping client connections, from the first accept to the last disconnect.

Compare `ito` with `ito-cq-first` to test draining already-visible completions without requesting
a wait. Both use the same ring setup flags. In `ito-stats` and `ito-cq-first-stats`,
`cq_ready_at_wait` counts passes eligible to wait that already had a visible completion.

Compare `ito` with `ito-split` to test scheduling SQE submission separately from CQE draining
and waiting. Use `ito-split-stats` to inspect the completion pump counters.

Compare `ito` with `ito-msg` to test `RECVMSG` and `SENDMSG` with a single buffer per SQE.

Compare `ito` with `ito-late` to test checking whether the driver may block at dispatch time.
`ito-late-stats` reports `extra_wait_hints`, the number of times the loop allowed a node to wait
when the tick-start check would have withheld permission.

`ito-combined` enables separate SQE submission, single-buffer `RECVMSG` and `SENDMSG`, and the
dispatch-time wait check together. Use `ito-combined-stats` to inspect the pump counters.

`ito-drain-first` drains available CQEs before submitting pending SQEs. The continuations it queues
run after submission. Use `ito-drain-first-stats` for pump counters.

`ito-peek` and `ito-split-peek` read CQEs using `io_uring_peek_cqe()` and
`io_uring_cqe_seen()` with a cap of 128 CQEs per pass. Compare them with `ito` and `ito-split`
respectively to isolate how the CQ is read.

Compare `ito-combined-peek` and `ito-fifo` to isolate ready-queue dispatch. Both use separate
submission, per-CQE peeking, single-buffer message SQEs, and a wait check at dispatch.
`ito-fifo` dispatches one node at a time when there are no pending timers.

### Automated TCP loopback comparison

On Linux with liburing, Python 3, and `taskset`, build the client and server in a dedicated build
directory, then run the comparison from the repository root.

```bash
cmake --preset benchmarks -B build/tcp-loopback -DITO_BUILD_EXAMPLES=ON
cmake --build build/tcp-loopback --target ito_tcp_loopback_client ito_example_tcp_server
python3 benchmarks/run_tcp_loopback.py --bin-dir build/tcp-loopback/bin
```

The runner starts each server on an ephemeral loopback port. Each persistent connection sends a
one-byte request and validates the full reply before sending again. The default compares `ito`,
`ito-combined`, and `asio` at 1 and 64 connections across three rounds, rotating the startup order.
Each run warms up for one second and measures for five seconds. The output includes per-run
throughput, p99 round-trip latency, server CPU per reply from `/proc`, and client CPU utilization.
Median rows summarize each metric across runs.

Use `--modes ito ito` for an A/A check and `--cpus 2 4` to select server and client logical CPUs on
distinct physical cores. The actual CPU IDs depend on your machine.

## License

[MIT](LICENSE)
