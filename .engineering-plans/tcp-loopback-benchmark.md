# TCP loopback benchmark

## Agreed first checkpoint

Reuse the current TCP server implementations with one byte in flight per connection and a fixed reply. Add a Linux C++ load generator and a runner that starts servers, applies CPU affinity, warms connections, measures, and reports individual runs and medians. Preserve the standalone server's default port and behavior. Verify the build, repeatability against the same implementation, and failure handling. Test malformed replies and child cleanup as part of the harness checks.

Codex owns the implementation and local verification. The user can supply host measurements if the sandbox prevents live sockets or io_uring. Decide which runtime differences to investigate after checking the repeatability floor.

## Checkpoint result

- Added `--loopback` to the existing TCP example, a C++ epoll client, and a Python runner. The runner starts and reaps each child, rotates mode order, pins distinct physical cores, and prints per-run and median results. Server CPU time comes from Linux process counters.
- Built both targets using cached Conan Asio and the existing benchmark dependencies. With local loopback access, all three real server modes completed a smoke run. A temporary server verified fragmented replies, rejection of malformed replies, and child cleanup on success and failure.
- The default-duration A/A run used CPU 0 and CPU 2. At one connection, median throughput was 125,128 versus 124,498 replies/s and individual runs ranged from 117,580 to 133,230. At 64 connections, medians were 317,448 versus 317,704 and individual runs ranged from 299,243 to 319,225. The harness works, and this sample does not establish repeatability at a 1% effect size.
- Next boundary: use the runner on the user's host to establish the local A/A variation before drawing conclusions from small mode differences.
