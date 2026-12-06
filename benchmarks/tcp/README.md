# TCP echo benchmark

Build on Linux with the `tcp-benchmarks` preset. The
`ITO_BUILD_TCP_BENCHMARKS` option defaults to `OFF` and can be enabled
independently of the Google Benchmark suite.
It resolves standalone Asio 1.36.0 through Conan.

```sh
cmake --preset tcp-benchmarks
cmake --build --preset build --target ito_tcp_bench
python3 benchmarks/tcp/smoke.py build/bin/ito_tcp_bench
```

The smoke run starts each reference server on an ephemeral loopback port,
checks the byte stream and EOF, and exercises 1, 16, and 128 connections.
It prints a side-by-side table of throughput, p50/p99 RTT, and server CPU
time per echo. Each measurement uses a one-second window.

### Asio epoll versus io_uring

When CMake finds `liburing` via pkg-config, it also exposes
`ito_tcp_bench_uring`. This target builds the same single-threaded Asio
server with io_uring selected and epoll disabled. Run both with the same
client to add an `Asio io_uring` column. The kernel must allow io_uring.

```sh
cmake --build --preset build --target ito_tcp_bench ito_tcp_bench_uring
python3 benchmarks/tcp/smoke.py build/bin/ito_tcp_bench \
    --asio-uring build/bin/ito_tcp_bench_uring
```

To run just the Asio io_uring server, use
`build/bin/ito_tcp_bench_uring server-asio 9000`.

### Equal CPU budget and mostly idle connections

Use `lscpu -e=CPU,CORE,SOCKET` to select a server CPU and client CPUs on
separate physical cores. Adjust the CPU IDs below for your machine. The runner
uses Linux `taskset` and Python 3.11 or newer.

```sh
python3 benchmarks/tcp/compare.py build/bin/ito_tcp_bench \
    --asio-uring build/bin/ito_tcp_bench_uring \
    --server-cpu 0 --client-cpus 2,4,6 --seconds 10
```

- **Saturation** uses 128 persistent connections with one request in flight
  per connection. The server gets one logical CPU, including all workers in
  the blocking implementation.
- **Fixed load** holds 256 connections open by default and spreads 1,000
  scheduled requests per second across 16 of them. The others stay idle
  during the measurement. Use `--connections`, `--active-connections`,
  `--rate`, and `--burst` to vary connection count and arrival pattern.
  The runner verifies that all peers still respond after the window. It
  counts busy-peer slots and replies past the window as misses. Reply p99
  includes client dispatch delay, reported separately as p99 send delay.
  Server CPU is a percentage of one core. Thread count, RSS, and VSZ are
  snapshots after connection setup. VSZ includes reserved address space.

Use `--workload saturation` or `--workload fixed` to run one comparison.
Large connection counts can hit the host's descriptor or thread limits.
The runner reports server failures alongside completed runs.

### Manual runs

For comparisons, start the reference server in its own terminal.

```sh
build/bin/ito_tcp_bench server 9000
# Or start the epoll reference server on the same port.
build/bin/ito_tcp_bench server-epoll 9000
# Or start ito's coroutine epoll server.
build/bin/ito_tcp_bench server-ito-epoll 9000
# Or start the Asio coroutine server.
build/bin/ito_tcp_bench server-asio 9000
```

Run the workload matrix from another terminal. Pass the local server PID as an
optional final argument to also report server CPU time per completed echo.

```sh
build/bin/ito_tcp_bench client 127.0.0.1 9000 1 64 5
for connections in 16 128; do
    for size in 64 4096; do
        build/bin/ito_tcp_bench client 127.0.0.1 9000 "$connections" "$size" 5
    done
done
```

Use the same client with any IPv4 TCP server that echoes the input byte stream
unchanged and sets TCP_NODELAY on accepted connections. All servers bind to
loopback. The blocking server uses one thread per connection. The
single-threaded raw epoll server uses level-triggered readiness and one 4 KiB
buffer per connection. It watches for writes only while an echo is pending.
The ito server runs one coroutine per connection, with the same 4 KiB buffer.
Its edge-triggered driver currently polls with a zero timeout on each loop
tick, including when all connections are idle.
The Asio server runs one `io_context` on the main thread, with a coroutine
per connection and a 4 KiB buffer in each coroutine.
The client uses one blocking worker per connection. Each sends a request and
reads and verifies its entire echo before sending the next request. Payloads
range from 1 to 4096 bytes.

The client connects before a one-second warmup. It counts RTTs wholly inside
the measurement window and reports echoes per second and pooled p50/p99 RTT.
RTT includes the client socket calls and byte verification. The optional CPU
metric uses Linux process user and system ticks sampled near the window
boundaries. Use longer runs if tick granularity or sampling jitter matters.

For backend comparisons, use the same build settings, workload, and CPU
placement across runs. Record the CPU and kernel, repeat runs, and check
whether the load generator saturates its CPU allocation before interpreting
throughput as server capacity.
