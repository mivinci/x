#!/usr/bin/env python3
# Copyright 2026 The libx++ Authors. All rights reserved.
# Use of this source code is governed by a MIT license that can be
# found in the LICENSE file.

"""Run each server in isolation. Write one checked JSON record per process."""

import argparse
import contextlib
import json
import math
import os
import re
import select
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import NamedTuple


class Case(NamedTuple):
    workload: str
    count: int
    connections: int = 16
    streams: int = 1
    tls: bool = False
    short: bool = False
    proxy: bool = False


CASES = {
    "h1": Case("1024", 32768),
    "connect": Case("ping", 2048, short=True),
    "tls": Case("ping", 512, tls=True, short=True),
    "https": Case("1024", 16384, tls=True),
    "h2-hot": Case("1024", 16384, 1, 32, True),
    "h2-compute": Case("compute", 4096, 1, 32, True),
    "h2-many": Case("1024", 16384, 8, 4, True),
    "mixed": Case("mixed", 16384, 1, 32, True),
    "proxy-1k": Case("1024", 16384, proxy=True),
    "proxy-64k": Case("65536", 2048, proxy=True),
    "proxy-1m": Case("1048576", 128, proxy=True),
    "proxy-post": Case("post", 2048, proxy=True),
    "proxy-h2": Case("1024", 8192, 1, 32, True, proxy=True),
}


@contextlib.contextmanager
def serve(binary, workers, tls=None, upstream=None, *, http3=False, alloc_log=None):
    args = [binary, "0", str(workers), *(tls or [])]
    env = os.environ.copy()
    env.pop("XPP_BENCH_UPSTREAM", None)
    env.pop("XPP_BENCH_HTTP3", None)
    env.pop("XPP_BENCH_ALLOC_LOG", None)
    if alloc_log:
        env["XPP_BENCH_ALLOC_LOG"] = str(alloc_log)
    if http3:
        env["XPP_BENCH_HTTP3"] = "1"
    if upstream:
        env["XPP_BENCH_UPSTREAM"] = upstream
    process = subprocess.Popen(args, stdout=subprocess.PIPE, env=env, text=True)
    usage = {}
    try:
        if not select.select([process.stdout], [], [], 15)[0]:
            raise TimeoutError(f"{binary} did not announce its port")
        line = process.stdout.readline()
        match = re.search(r":([0-9]+)\s*$", line)
        if not match:
            raise RuntimeError(f"{binary} startup failed: {line!r}")
        scheme = "https" if tls else "http"
        yield f"{scheme}://127.0.0.1:{match[1]}", usage
        if sys.platform.startswith("linux"):
            # wait4 can inherit the Python launcher's pre-exec RSS. VmHWM
            # accounts for the server's address space since exec instead.
            status = Path(f"/proc/{process.pid}/status").read_text()
            peak = re.search(r"^VmHWM:\s+(\d+) kB$", status, re.MULTILINE)
            if not peak:
                raise RuntimeError("server did not report a resident high-water mark")
            usage["RSS"] = int(peak[1]) / 1024
    finally:
        # wait4 accounts only for this server, excluding the load generator and origin.
        try:
            os.kill(process.pid, 15)
        except ProcessLookupError:
            pass
        deadline = time.monotonic() + 10
        while True:
            pid, status, stats = os.wait4(process.pid, os.WNOHANG)
            if pid:
                break
            if time.monotonic() > deadline:
                os.kill(process.pid, 9)
                _, status, stats = os.wait4(process.pid, 0)
                break
            time.sleep(0.01)
        process.returncode = os.waitstatus_to_exitcode(status)
        process.stdout.close()
        if process.returncode != 0:
            raise RuntimeError(f"{args} exited with {process.returncode}")
        usage["CPU"] = stats.ru_utime + stats.ru_stime
        if "RSS" not in usage:
            usage["RSS"] = stats.ru_maxrss / (1048576 if sys.platform == "darwin" else 1024)


def run(args, binary, workers, case, upstream, *, alloc_log=None):
    tls = [args.cert, args.key] if case.tls else None
    with serve(binary, workers, tls, upstream, alloc_log=alloc_log) as (url, usage):
        count = max(case.connections * case.streams, round(case.count * args.scale))
        flags = [args.load, "-url", url, "-case", case.workload, "-n", str(count),
                 "-c", str(case.connections), "-m", str(case.streams)]
        if case.tls:
            flags.extend(["-ca", args.cert])
        if case.streams > 1:
            flags.append("-h2")
        if case.short:
            flags.append("-short")
        output = subprocess.check_output(flags, env=dict(os.environ, GOMAXPROCS="4"), timeout=90)
        data = json.loads(output)
    data.update(usage)
    data["Warmup"] = 4 * case.connections * case.streams
    data["CPU_us"] = data["CPU"] * 1e6 / (data["Warmup"] + count)
    data["ReusePct"] = 100 * (1 - data["Connections"] / (data["Warmup"] + count))
    data["ErrorPct"] = 100 * data["Errors"] / count
    if alloc_log:
        calls, size = map(int, alloc_log.read_text().split())
        if calls <= 0 or size <= 0:
            raise ValueError(f"missing allocation counts from {binary}")
        data["Allocations"] = calls / (data["Warmup"] + count)
        data["AllocatedBytes"] = size / (data["Warmup"] + count)
    return data


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ["load", "xpp", "go", "hyper", "cert", "key"]:
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--workers", nargs="+", type=int, default=[1, 2, 4, 8])
    parser.add_argument("--cases", nargs="+", choices=list(CASES), default=list(CASES))
    parser.add_argument("--repeat", type=int, default=5)
    parser.add_argument("--scale", type=float, default=1.0)
    parser.add_argument("--short-pause", type=float, default=2.0 if sys.platform == "darwin" else 0,
                        help="seconds between short-connection processes, outside timing")
    parser.add_argument("--allocations", action="store_true",
                        help="require instrumented servers and collect allocation counts")
    args = parser.parse_args()
    if min(args.workers) <= 0 or args.repeat < 1 or not math.isfinite(args.scale) or args.scale <= 0:
        parser.error("workers, repeat and scale must be positive")
    if not math.isfinite(args.short_pause) or args.short_pause < 0:
        parser.error("short-pause must be nonnegative")
    servers = [("XPP", args.xpp), ("Go", args.go), ("Tokio", args.hyper)]
    for name in args.cases:
        case = CASES[name]
        # All proxies use the same independent origin with four Go workers.
        origin = serve(args.go, 4) if case.proxy else contextlib.nullcontext((None, None))
        with origin as (upstream, _):
            for workers in args.workers:
                for rep in range(args.repeat):
                    offset = rep % len(servers)
                    for runtime, binary in servers[offset:] + servers[:offset]:
                        if args.allocations:
                            with tempfile.TemporaryDirectory() as tmp:
                                record = run(args, binary, workers, case, upstream,
                                             alloc_log=Path(tmp) / "allocations")
                        else:
                            record = run(args, binary, workers, case, upstream)
                        record.update(runtime=runtime, workers=workers, case=name, repeat=rep + 1,
                                      concurrency=case.connections * case.streams)
                        print(json.dumps(record), flush=True)
                        # Thousands of closes per process can exhaust the local
                        # ephemeral port range before TIME_WAIT sockets expire.
                        if case.short and args.short_pause:
                            time.sleep(args.short_pause)


if __name__ == "__main__":
    main()
