"""Compare TCP echo servers with the same one-CPU budget."""

import argparse
import asyncio
import math
import os
import select
import subprocess
from contextlib import contextmanager
from pathlib import Path
from shlex import join

PAYLOAD = bytes(range(64))


@contextmanager
def server_on(cpu, executable, mode):
    command = ["taskset", "-c", str(cpu), executable, mode, "0"]
    with subprocess.Popen(command, stdout=subprocess.PIPE, text=True) as server:
        try:
            if not select.select([server.stdout], [], [], 5)[0]:
                raise RuntimeError(f"server did not announce its port: {join(command)}")
            port = server.stdout.readline().strip()
            if not port:
                raise RuntimeError(f"server exited before announcing its port: {join(command)}")
            yield server.pid, int(port)
        finally:
            server.terminate()
            try:
                server.wait(timeout=5)
            except subprocess.TimeoutExpired:
                server.kill()
                server.wait()


def saturation(args, pid, port):
    result = subprocess.check_output(
        [args.executable, "client", "127.0.0.1", str(port),
         str(args.saturation_connections), str(len(PAYLOAD)), str(args.seconds), str(pid)],
        text=True,
        timeout=args.seconds + 15,
    )
    return dict(field.split("=", 1) for field in result.split())


def server_usage(pid):
    proc = Path("/proc") / str(pid)
    stat = (proc / "stat").read_text().rsplit(")", 1)[1].split()
    ticks = int(stat[11]) + int(stat[12])
    status = dict(line.split(":", 1) for line in (proc / "status").read_text().splitlines())
    return ticks, *(int(status[key].split()[0]) for key in ("Threads", "VmRSS", "VmSize"))


async def exchange(peer, payload):
    reader, writer = peer
    async with asyncio.timeout(5):
        writer.write(payload)
        await writer.drain()
        if await reader.readexactly(len(payload)) != payload:
            raise RuntimeError("echo content mismatch")


async def fixed_load(args, pid, port):
    peers = []
    try:
        # Probe each peer before and after the window to verify that the idle
        # connections were accepted and remained open throughout the run.
        for _ in range(args.connections):
            async with asyncio.timeout(5):
                peer = await asyncio.open_connection("127.0.0.1", port)
            peers.append(peer)
            await exchange(peer, PAYLOAD)

        loop = asyncio.get_running_loop()
        pending = set()
        latencies = []
        dispatch_delays = []
        slots = args.rate * args.seconds
        before, threads, rss_kib, virtual_kib = server_usage(pid)
        start = loop.time()
        end = start + args.seconds

        async def request(index, scheduled, payload):
            try:
                dispatched = loop.time()
                if dispatched >= end:
                    return
                dispatch_delays.append((dispatched - scheduled) * 1e6)
                await exchange(peers[index], payload)
                received = loop.time()
                if received <= end:
                    latencies.append((received - scheduled) * 1e6)
            finally:
                pending.remove(index)

        async with asyncio.TaskGroup() as tasks:
            for slot in range(slots):
                scheduled = start + (slot // args.burst) * args.burst / args.rate
                delay = scheduled - loop.time()
                if delay > 0:
                    await asyncio.sleep(delay)
                if loop.time() >= end:
                    break
                index = slot % args.active_connections
                if index in pending:
                    continue
                pending.add(index)
                payload = slot.to_bytes(8, "little") + PAYLOAD[8:]
                tasks.create_task(request(index, scheduled, payload))

            await asyncio.sleep(max(0, end - loop.time()))
            after, *_ = server_usage(pid)

        for peer in peers:
            await exchange(peer, PAYLOAD)

        def p99(samples):
            return sorted(samples)[math.ceil(len(samples) * 0.99) - 1] if samples else math.nan

        return (slots, len(latencies), p99(latencies), p99(dispatch_delays),
                (after - before) / os.sysconf("SC_CLK_TCK") / args.seconds * 100,
                threads, rss_kib / 1024, virtual_kib / 1024)
    finally:
        for _, writer in peers:
            writer.close()
        await asyncio.gather(*(writer.wait_closed() for _, writer in peers), return_exceptions=True)


def positive_int(value):
    number = int(value)
    if number < 1:
        raise argparse.ArgumentTypeError("expected a positive integer")
    return number


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", help="path to ito_tcp_bench")
    parser.add_argument("--asio-uring", help="path to ito_tcp_bench_uring")
    parser.add_argument("--server-cpu", type=int, required=True)
    parser.add_argument("--client-cpus", required=True, help="comma-separated CPU IDs")
    parser.add_argument("--workload", choices=("both", "saturation", "fixed"), default="both")
    parser.add_argument("--seconds", type=positive_int, default=10)
    parser.add_argument("--saturation-connections", type=positive_int, default=128)
    parser.add_argument("--connections", type=positive_int, default=256, help="open connections at fixed load")
    parser.add_argument("--active-connections", type=positive_int, default=16)
    parser.add_argument("--rate", type=positive_int, default=1000, help="scheduled requests per second")
    parser.add_argument("--burst", type=positive_int, default=1, help="requests scheduled together")
    args = parser.parse_args()

    try:
        client_cpus = {int(value) for value in args.client_cpus.split(",")}
    except ValueError:
        parser.error("--client-cpus must contain comma-separated CPU IDs")
    if args.server_cpu in client_cpus or (client_cpus | {args.server_cpu}) - os.sched_getaffinity(0):
        parser.error("server and client CPUs must be disjoint and available")
    if args.active_connections > args.connections or args.burst > min(args.rate, args.active_connections):
        parser.error("require burst <= rate and burst <= active connections <= connections")
    if args.seconds > 3600 or args.saturation_connections > 1024:
        parser.error("maximum duration is 3600 seconds and saturation supports up to 1024 connections")

    servers = [
        ("Blocking", args.executable, "server"),
        ("Raw epoll", args.executable, "server-epoll"),
        ("ito epoll", args.executable, "server-ito-epoll"),
        ("Asio epoll", args.executable, "server-asio"),
    ]
    if args.asio_uring:
        servers.append(("Asio io_uring", args.asio_uring, "server-asio"))

    os.sched_setaffinity(0, client_cpus)
    print(f"Server CPU {args.server_cpu} | client CPUs {args.client_cpus} | {args.seconds} s per run", flush=True)
    failed = False
    for workload in ("saturation", "fixed"):
        if args.workload not in ("both", workload):
            continue
        if workload == "saturation":
            print(f"\nSaturation | {args.saturation_connections} connections | 64 B", flush=True)
            print(f"{'Server':<16} {'Echoes/s':>12} {'p99 RTT us':>12} {'CPU us/echo':>12}", flush=True)
        else:
            print(f"\nFixed load | {args.connections} open | {args.active_connections} active | "
                  f"{args.rate} req/s | burst {args.burst} | 64 B", flush=True)
            print(f"{'Server':<16} {'On time':>10} {'Missed':>9} {'p99 us':>10} {'p99 send us':>12} "
                  f"{'CPU %':>8} {'Threads':>8} {'RSS MiB':>9} {'VSZ MiB':>9}", flush=True)
        for label, executable, mode in servers:
            try:
                with server_on(args.server_cpu, executable, mode) as (pid, port):
                    if workload == "saturation":
                        result = saturation(args, pid, port)
                        row = (f"{float(result['echoes/s']):>12,.0f} {float(result['p99_us']):>12,.2f} "
                               f"{float(result['server_cpu_us/echo']):>12,.2f}")
                    else:
                        offered, completed, p99, dispatch, cpu, threads, rss, virtual = asyncio.run(fixed_load(args, pid, port))
                        row = (f"{completed:>10,} {offered - completed:>9,} {p99:>10,.2f} {dispatch:>12,.2f} "
                               f"{cpu:>8.1f} {threads:>8,} {rss:>9.2f} {virtual:>9.2f}")
            except (OSError, RuntimeError, EOFError, subprocess.SubprocessError, ExceptionGroup) as error:
                causes = error.exceptions if isinstance(error, ExceptionGroup) else (error,)
                row = "FAILED (" + ", ".join(f"{type(cause).__name__}: {cause}" for cause in causes) + ")"
                failed = True
            print(f"{label:<16} {row}", flush=True)
    return int(failed)


if __name__ == "__main__":
    raise SystemExit(main())
