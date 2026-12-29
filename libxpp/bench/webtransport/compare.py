#!/usr/bin/env python3
# Copyright 2026 The libx++ Authors. All rights reserved.
# Use of this source code is governed by a MIT license that can be
# found in the LICENSE file.

"""Run isolated WebTransport echo servers against the same verifying Go client."""

import argparse
import json
import math
import os
import re
import select
import signal
import statistics
import subprocess
import sys
import time
from pathlib import Path
from typing import NamedTuple


class Case(NamedTuple):
    mode: str
    streams: int  # Total window across all connections.
    size: int
    sessions: int = 1


CASES = {
    "bidi": Case("bidi", 1, 1024),
    "bidi-8": Case("bidi", 8, 1024),
    "bidi-4x2": Case("bidi", 8, 1024, sessions=4),
    "bidi-8x1": Case("bidi", 8, 1024, sessions=8),
    "bidi-8x8": Case("bidi", 64, 1024, sessions=8),
    "bidi-32x2": Case("bidi", 64, 1024, sessions=32),
    "uni": Case("uni", 1, 16384),
    "datagram": Case("datagram", 1, 1024),
}


def address(server):
    deadline = time.monotonic() + 10
    line = b""
    while b"\n" not in line and len(line) < 128:
        if not select.select([server.stdout], [], [], max(0, deadline - time.monotonic()))[0]:
            raise TimeoutError("no listening address")
        data = os.read(server.stdout.fileno(), 128)
        if not data:
            break
        line += data
    match = re.match(rb"listening on 127\.0\.0\.1:([0-9]{1,5})\r?\n", line, re.I)
    if not match or not 0 < int(match[1]) <= 65535:
        raise RuntimeError(f"invalid listening address {line!r}")
    return f"https://localhost:{int(match[1])}/echo"


def stop(server):
    server.stdout.close()
    if server.poll() is not None:
        raise RuntimeError(f"{server.args[0]} exited early with {server.returncode}")
    server.terminate()
    deadline = time.monotonic() + 8
    while time.monotonic() < deadline:
        # Reap only this server, excluding the load generator's CPU and RSS.
        pid, status, usage = os.wait4(server.pid, os.WNOHANG)
        if pid:
            server.returncode = os.waitstatus_to_exitcode(status)
            if server.returncode not in (0, -signal.SIGTERM):
                raise RuntimeError(f"{server.args[0]} exited with {server.returncode}")
            return usage
        time.sleep(0.01)
    server.kill()
    server.wait(timeout=5)
    raise TimeoutError(f"{server.args[0]} did not shut down")


def validate(result, count, streams, size, sessions=1):
    if (result["count"], result["concurrency"], result["size"]) != (count, streams, size):
        raise RuntimeError(f"unexpected workload: {result}")
    scalars = result.copy()
    if sessions > 1:
        if (result["sessions"], result["streams_per_session"]) != (sessions, streams // sessions):
            raise RuntimeError(f"unexpected session layout: {result}")
        connect = scalars.pop("connect_us_by_session")
        if len(connect) != sessions or not all(math.isfinite(t) and t > 0 for t in connect):
            raise RuntimeError(f"invalid connection times: {result}")
    latencies = [result[k] for k in ("p50_us", "p95_us", "p99_us", "p999_us")]
    if latencies != sorted(latencies) or not all(
            math.isfinite(v) and v >= 0 for v in scalars.values()):
        raise RuntimeError(f"invalid measurement: {result}")
    rate = result["ops_per_s"]
    if not math.isclose(rate * result["elapsed_s"], count) or not math.isclose(
            result["mib_per_s"], rate * size / (1 << 20)):
        raise RuntimeError(f"inconsistent throughput: {result}")


def run(args, name, binary, workers, case=None):
    if name in ("XPP", "base"):
        command = [binary, args.cert, args.key, "0", "--workers", str(workers),
                   "--origin", "https://localhost"]
    else:
        command = [binary, "0", str(workers), args.cert, args.key]
    peak = None
    server = subprocess.Popen(command, stdout=subprocess.PIPE)
    try:
        url = address(server)
        client = [args.go, "--check" if case is None else "--measure", url, args.ca]
        if case is not None:
            mode, streams, size, sessions = CASES[case]
            client.extend([mode, str(streams), str(args.count), str(size)])
            if sessions > 1:
                client.extend(["--sessions", str(sessions)])
        output = subprocess.check_output(client, timeout=120, env=dict(os.environ, GOMAXPROCS="4"))
        result = json.loads(output)
        if sys.platform.startswith("linux"):
            # wait4 can include the launcher's pre-exec RSS. Sample this
            # server's own address-space high-water mark while it is alive.
            status = Path(f"/proc/{server.pid}/status").read_text()
            match = re.search(r"^VmHWM:\s+(\d+) kB$", status, re.MULTILINE)
            if not match:
                raise RuntimeError("missing resident high-water mark")
            peak = int(match[1]) / 1024
    finally:
        usage = stop(server)
    if case is None:
        if not all(result[k] == 1 for k in ("bidi", "uni", "datagram")):
            raise RuntimeError(f"incomplete check: {result}")
        return
    validate(result, args.count, streams, size, sessions)
    if sessions > 1:
        result["connect_us"] = statistics.median(result["connect_us_by_session"])
    if peak is None:
        peak = usage.ru_maxrss / (1048576 if sys.platform == "darwin" else 1024)
    result.update(runtime=name, workers=workers, case=case, sessions=sessions, warmup=streams,
                  cpu_us=(usage.ru_utime + usage.ru_stime) * 1e6 / args.count,
                  rss_mib=peak)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for flag in ("xpp", "go", "tokio", "cert", "key", "ca"):
        parser.add_argument("--" + flag, type=Path, required=True)
    parser.add_argument("--baseline", type=Path, help="also run a previous XPP echo binary as base")
    parser.add_argument("--workers", type=int, nargs="+", default=[1, 4])
    parser.add_argument("--cases", choices=CASES, nargs="+",
                        default=["bidi", "bidi-8", "uni", "datagram"],
                        help="bidi-NxM uses N connections with M streams each")
    parser.add_argument("--repeat", type=int, default=5)
    parser.add_argument("--count", type=int, default=8192, help="total timed echoes per run")
    parser.add_argument("--check-only", action="store_true")
    args = parser.parse_args()
    if min(args.workers) <= 0 or args.repeat <= 0:
        parser.error("use positive worker counts and repetitions")
    for name in args.cases:
        case = CASES[name]
        if not case.streams <= args.count <= 10_000_000:
            parser.error(f"{name} requires {case.streams} <= --count <= 10000000")
        if case.sessions > 1 and args.count % case.streams:
            parser.error(f"{name} requires --count to be a multiple of {case.streams}")
    servers = [("XPP", args.xpp), ("Go", args.go), ("Tokio", args.tokio)]
    if args.baseline:
        servers.insert(1, ("base", args.baseline))
    for workers in args.workers:
        for name, binary in servers:
            run(args, name, binary, workers)
            print(f"{name}, {workers} workers: echo check passed", file=sys.stderr)
    if args.check_only:
        return
    for case in args.cases:
        for workers in args.workers:
            for repeat in range(1, args.repeat + 1):
                for name, binary in servers:
                    record = run(args, name, binary, workers, case)
                    print(json.dumps(dict(record, repeat=repeat), allow_nan=False), flush=True)
                servers = servers[1:] + servers[:1]


if __name__ == "__main__":
    main()
