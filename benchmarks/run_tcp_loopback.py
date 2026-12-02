#!/usr/bin/env python3
"""Compare TCP server modes on persistent loopback connections."""

import argparse
import os
from pathlib import Path
import select
import statistics
import subprocess
import sys


def positive_int(value):
    number = int(value)
    if number <= 0:
        raise argparse.ArgumentTypeError("expected a positive integer")
    return number


def affinity_pair(requested):
    allowed = os.sched_getaffinity(0)
    siblings = {
        cpu: Path(f"/sys/devices/system/cpu/cpu{cpu}/topology/thread_siblings_list")
        .read_text()
        .strip()
        for cpu in sorted(allowed)
    }
    if requested:
        server, client = requested
        if server not in allowed or client not in allowed:
            raise ValueError("both CPUs must be available in the current affinity mask")
        if siblings[server] == siblings[client]:
            raise ValueError("server and client must use distinct physical cores")
        return server, client

    server = min(allowed)
    for client in sorted(allowed):
        if siblings[server] != siblings[client]:
            return server, client
    raise ValueError("the benchmark requires two available physical cores")


def run_case(args, mode, connections, server_cpu, client_cpu):
    command = [
        "taskset", "-c", str(server_cpu),
        str(args.bin_dir / "ito_example_tcp_server"), mode, "--loopback",
    ]
    with subprocess.Popen(command, stdout=subprocess.PIPE, text=True) as server:
        try:
            if not select.select([server.stdout], [], [], 5)[0]:
                raise RuntimeError(f"{mode}: timed out waiting for the listening port")

            announcement = server.stdout.readline().split()
            if len(announcement) != 2 or announcement[0] != "listening":
                raise RuntimeError(f"{mode}: failed to announce a listening port")

            result = subprocess.run(
                [
                    "taskset", "-c", str(client_cpu),
                    str(args.bin_dir / "ito_tcp_loopback_client"),
                    announcement[1], str(connections), str(args.warmup_ms),
                    str(args.measure_ms), str(server.pid),
                ],
                stdout=subprocess.PIPE,
                text=True,
                check=True,
                timeout=(args.warmup_ms + args.measure_ms) / 1000 + 10,
            )
            if server.poll() is not None:
                raise RuntimeError(f"{mode}: server exited during the run")
            throughput, p99, server_cpu_per_reply, client_utilization = map(
                float, result.stdout.split()
            )
            return throughput, p99, server_cpu_per_reply, client_utilization
        finally:
            if server.poll() is None:
                server.terminate()
            try:
                server.wait(timeout=2)
            except subprocess.TimeoutExpired:
                server.kill()
                server.wait()


def print_row(label, connections, values):
    throughput, p99, cpu, client_utilization = values
    print(
        f"{label:<24} {connections:>6} {throughput:>12,.0f} {p99:>9.0f}"
        f" {cpu:>12.3f} {client_utilization:>10.1f}",
        flush=True,
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bin-dir", type=Path, default=Path("build/bin"))
    parser.add_argument("--modes", nargs="+", default=["ito", "ito-combined", "asio"])
    parser.add_argument("--connections", nargs="+", type=positive_int, default=[1, 64])
    parser.add_argument("--repeat", type=positive_int, default=3)
    parser.add_argument("--warmup-ms", type=positive_int, default=1000)
    parser.add_argument("--measure-ms", type=positive_int, default=5000)
    parser.add_argument("--cpus", nargs=2, type=int, metavar=("SERVER", "CLIENT"))
    args = parser.parse_args()
    args.bin_dir = args.bin_dir.resolve()

    try:
        server_cpu, client_cpu = affinity_pair(args.cpus)
        print(f"Server CPU {server_cpu}, client CPU {client_cpu}", flush=True)
        print(
            f"{'Mode / run':<24} {'Conns':>6} {'Replies/s':>12} {'p99 µs':>9}"
            f" {'CPU µs/reply':>12} {'Client %':>10}",
            flush=True,
        )

        for connections in args.connections:
            results = [[] for _ in args.modes]
            for run in range(args.repeat):
                for offset in range(len(args.modes)):
                    index = (run + offset) % len(args.modes)
                    mode = args.modes[index]
                    values = run_case(args, mode, connections, server_cpu, client_cpu)
                    results[index].append(values)
                    print_row(f"{mode} [{index + 1}.{run + 1}]", connections, values)

            for index, (mode, runs) in enumerate(zip(args.modes, results), 1):
                medians = [statistics.median(metric) for metric in zip(*runs)]
                print_row(f"{mode} [{index}] median", connections, medians)
    except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as error:
        print(f"TCP benchmark failed: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
