"""Check echo semantics and run the workload against both reference servers."""

import argparse
import select
import socket
import subprocess
from concurrent.futures import ThreadPoolExecutor


WORKLOADS = ((1, 64), (16, 4096), (128, 64))


def check_backpressure(port):
    payload = bytes(range(256)) * (8 * 1024 * 1024 // 256)
    with socket.create_connection(("127.0.0.1", port), timeout=5) as peer:
        peer.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 65536)

        def send_then_half_close():
            peer.sendall(payload)
            peer.shutdown(socket.SHUT_WR)

        with ThreadPoolExecutor(max_workers=1) as executor:
            writer = executor.submit(send_then_half_close)
            if not select.select([peer], [], [], 5)[0]:
                raise RuntimeError("server did not start echoing")
            # Another connection must make progress while this reader is paused.
            with socket.create_connection(("127.0.0.1", port), timeout=5) as probe:
                probe.sendall(b"x")
                if probe.recv(1) != b"x":
                    raise RuntimeError("independent connection did not echo")
            remaining = memoryview(payload)
            while remaining:
                chunk = peer.recv(min(len(remaining), 65536))
                if not chunk or chunk != remaining[:len(chunk)]:
                    raise RuntimeError("bulk echo was truncated or corrupted")
                remaining = remaining[len(chunk):]
            writer.result()
            if peer.recv(1):
                raise RuntimeError("unexpected data after bulk echo")


def smoke(executable, server_executable, mode):
    measurements = {}
    with subprocess.Popen(
        [server_executable, mode, "0"], stdout=subprocess.PIPE, text=True
    ) as server:
        try:
            if not select.select([server.stdout], [], [], 5)[0]:
                raise RuntimeError("server did not announce its port")
            port = server.stdout.readline().strip()
            if not port:
                raise RuntimeError(f"{mode} exited without announcing its port")
            with socket.create_connection(("127.0.0.1", int(port)), timeout=5) as peer:
                for fragment in (b"abc", b"def" * 3000):
                    peer.sendall(fragment)
                    remaining = memoryview(bytearray(len(fragment)))
                    received = remaining
                    while remaining:
                        count = peer.recv_into(remaining)
                        if count == 0:
                            raise RuntimeError("server closed before completing echo")
                        remaining = remaining[count:]
                    if received != fragment:
                        raise RuntimeError("echo content mismatch")
                peer.shutdown(socket.SHUT_WR)
                if peer.recv(1):
                    raise RuntimeError("unexpected data after echo")

            if mode in ("server-epoll", "server-asio", "server-ito-epoll"):
                check_backpressure(int(port))

            for connections, size in WORKLOADS:
                result = subprocess.run(
                    [executable, "client", "127.0.0.1", port, str(connections),
                     str(size), "1", str(server.pid)],
                    check=True,
                    stdout=subprocess.PIPE,
                    text=True,
                    timeout=15,
                )
                metrics = dict(field.split("=", 1) for field in result.stdout.split())
                if int(metrics["echoes"]) <= 0 or not 0 < float(metrics["p50_us"]) <= float(metrics["p99_us"]):
                    raise RuntimeError("invalid echo or latency metrics")
                if float(metrics["server_cpu_us/echo"]) < 0:
                    raise RuntimeError("negative server CPU time")
                measurements[connections, size] = metrics
        finally:
            server.terminate()
    return measurements


def print_comparison(measurements):
    columns = "".join(f" {label:>14}" for label in measurements)
    header = f"{'Workload':<18} {'Metric':<23}{columns}"
    print(header)
    print("-" * len(header))
    for connections, size in WORKLOADS:
        workload = f"{connections} x {size} B"
        for key, label, number_format in (
            ("echoes/s", "Echoes/s", ",.0f"),
            ("p50_us", "p50 RTT (us)", ",.2f"),
            ("p99_us", "p99 RTT (us)", ",.2f"),
            ("server_cpu_us/echo", "Server CPU (us/echo)", ",.2f"),
        ):
            values = "".join(
                f" {float(results[connections, size][key]):>14{number_format}}"
                for results in measurements.values()
            )
            print(f"{workload:<18} {label:<23}{values}")
            workload = ""
        print()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", help="path to ito_tcp_bench")
    parser.add_argument("--asio-uring", help="path to ito_tcp_bench_uring")
    args = parser.parse_args()

    servers = [
        ("Blocking", args.executable, "server"),
        ("epoll", args.executable, "server-epoll"),
        ("ito epoll", args.executable, "server-ito-epoll"),
        ("Asio epoll", args.executable, "server-asio"),
    ]
    if args.asio_uring:
        servers.append(("Asio io_uring", args.asio_uring, "server-asio"))
    print_comparison({
        label: smoke(args.executable, server, mode) for label, server, mode in servers
    })
