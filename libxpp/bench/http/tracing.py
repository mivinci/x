#!/usr/bin/env python3
# Copyright 2026 The libx++ Authors. All rights reserved.
# Use of this source code is governed by a MIT license that can be
# found in the LICENSE file.

"""Compare XPP tracing modes on 1 KiB GETs with the common Go load client.

The client sends parentless requests to exercise root sampling.
Write one JSON line per fresh server. Timing reports requests/s (RPS), latency
(P50, P95, P99, P999) and CPU_us in microseconds, and peak RSS in MiB. Missing
percentiles are null. Repeat with --alloc-dylib on macOS to collect allocation
calls and requested bytes per request in a separate pass. CPU and allocation
totals cover the server lifetime and are divided by Count + Warmup. Match the
two passes by case, workers, repeat and mode.
"""

import argparse
import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path

from compare import serve


MODES = ("off", "local", "propagation-only", "1%", "100%")
# Keep 32 requests in flight for both protocols. Multiplex H2 across workers.
CASES = {"h1": (32, 1), "h2": (8, 4)}


def run(args, client_env, name, workers, mode, alloc_log=None):
    connections, streams = CASES[name]
    tls = [args.cert, args.key] if name == "h2" else None
    binary = args.off if mode == "off" else args.on
    os.environ["XPP_BENCH_TRACING"] = mode
    with serve(binary, workers, tls, alloc_log=alloc_log) as (url, usage):
        flags = [args.load, "-url", url, "-case", "1024", "-n", str(args.requests),
                 "-c", str(connections), "-m", str(streams)]
        if tls:
            flags.extend(["-ca", args.cert, "-h2"])
        output = subprocess.check_output(flags, env=client_env, timeout=90)
        data = json.loads(output)
    if data["Errors"] or data["Count"] != args.requests or data["Connections"] != connections:
        raise ValueError(f"unexpected load result for {name} {mode}: {data}")

    width = connections * streams
    warmup = 4 * width  # load/main.go warms every slot before releasing the start barrier.
    total = data["Count"] + warmup
    record = dict(runtime="XPP", case=name, workers=workers, mode=mode, concurrency=width,
                  streams=streams, Connections=connections, Count=data["Count"], Warmup=warmup,
                  Errors=data["Errors"])
    if alloc_log:
        if not alloc_log.is_file():
            raise RuntimeError(f"no allocation log from {binary}, check the allocation hook")
        calls, size = map(int, alloc_log.read_text().split())
        if calls <= 0 or size <= 0:
            raise ValueError(f"missing allocation counts from {binary}")
        record.update(run="allocations", AllocationCalls=calls, AllocationBytes=size,
                      Allocations=calls / total, AllocatedBytes=size / total)
    else:
        record.update(usage, run="timing", Elapsed=data["Elapsed"], RPS=data["RPS"],
                      CPU_us=usage["CPU"] * 1e6 / total)
        for key in ("P50", "P95", "P99", "P999"):
            record[key] = data.get(key)
    return record


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--load", type=Path, required=True, help="built load/main.go")
    parser.add_argument("--off", type=Path, required=True, help="X_TRACING=OFF echo server")
    parser.add_argument("--on", type=Path, required=True, help="X_TRACING=ON echo server")
    parser.add_argument("--cert", type=Path, help="H2 certificate for 127.0.0.1")
    parser.add_argument("--key", type=Path, help="H2 private key")
    parser.add_argument("--workers", nargs="+", type=int, default=[1, 4],
                        help="server worker counts (default 1 and 4)")
    parser.add_argument("--cases", nargs="+", choices=CASES, default=list(CASES),
                        help="plaintext H1 (32 connections), TLS H2 (8 connections x 4 streams)")
    parser.add_argument("--repeat", type=int, default=5, help="rounds per case (default 5)")
    parser.add_argument("--requests", type=int, default=65536,
                        help="timed requests per server (default 65536)")
    instrument = parser.add_mutually_exclusive_group()
    instrument.add_argument("--alloc-dylib", type=Path,
                            help="macOS allocation pass with the allocations.c dylib")
    instrument.add_argument("--allocations", action="store_true",
                            help="allocation pass with link-time counters (Linux --wrap)")
    args = parser.parse_args()
    if min(args.workers) < 1 or args.repeat < 1 or args.requests < 32:
        parser.error("use positive workers and repeat, and at least 32 requests")
    if "h2" in args.cases and not (args.cert and args.key):
        parser.error("h2 requires --cert and --key")
    if args.alloc_dylib and (sys.platform != "darwin" or not args.alloc_dylib.is_file()):
        parser.error("--alloc-dylib requires a macOS allocation counter dylib")
    args.off = args.off.resolve()
    args.on = args.on.resolve()
    args.load = args.load.resolve()
    if args.off == args.on:
        parser.error("--off and --on require distinct X_TRACING builds")

    # serve() copies the environment at launch. Keep the Go client independent
    # of the server's recorder settings and dyld interposition.
    for key in ("XPP_BENCH_FLIGHT_SAMPLE", "XPP_BENCH_FLIGHT_PATH", "XPP_BENCH_DISPATCH",
                "XPP_BENCH_TRACING", "XPP_BENCH_ALLOC_LOG", "DYLD_INSERT_LIBRARIES"):
        os.environ.pop(key, None)
    client_env = dict(os.environ, GOMAXPROCS="4")
    if args.alloc_dylib:
        os.environ["DYLD_INSERT_LIBRARIES"] = str(args.alloc_dylib.resolve())

    for name in args.cases:
        for workers in args.workers:
            for rep in range(args.repeat):
                offset = rep % len(MODES)
                for mode in MODES[offset:] + MODES[:offset]:
                    if args.alloc_dylib or args.allocations:
                        with tempfile.TemporaryDirectory() as tmp:
                            record = run(args, client_env, name, workers, mode,
                                         Path(tmp) / "allocations")
                    else:
                        record = run(args, client_env, name, workers, mode)
                    record["repeat"] = rep + 1
                    print(json.dumps(record, allow_nan=False), flush=True)


if __name__ == "__main__":
    main()
