#!/usr/bin/env python3
# Copyright 2026 The libx++ Authors. All rights reserved.
# Use of this source code is governed by a MIT license that can be
# found in the LICENSE file.

"""Run prebuilt PostgreSQL clients sequentially with XPP_SQL_BENCH_URL.

Throughput and percentiles cover the timed interval. Process CPU and allocations
include setup and cleanup and are divided by all queries, including warmup.
"""

import argparse
import json
import math
import os
import subprocess
import sys
import tempfile
from pathlib import Path


def validate(output, runtime, workers, requests, warmup, rows, prefetch):
    if len(output.splitlines()) != 1:
        raise ValueError("expected a single JSON line")
    try:
        result = json.loads(output)
    except ValueError:
        raise ValueError("invalid JSON") from None
    if not isinstance(result, dict) or result.get("runtime") != runtime:
        raise ValueError("unexpected runtime")
    expected = {
        "workers": workers,
        "requests": workers * requests,
        "warmup": workers * warmup,
        "rows_per_query": rows,
        "checksum": workers * requests * rows * (requests + rows) // 2,
    }
    if runtime in ("XPP", "libpq"):
        expected["prefetch_rows"] = prefetch
    for field, value in expected.items():
        if type(result.get(field)) is not int or result[field] != value:
            raise ValueError(f"unexpected {field}")
    elapsed = result.get("elapsed_ns")
    if type(elapsed) is not int or elapsed <= 0:
        raise ValueError("invalid elapsed_ns")
    record = dict(expected, runtime=runtime, elapsed_ns=elapsed)
    previous = 0
    for field in ("p50_us", "p95_us", "p99_us"):
        value = result.get(field)
        if type(value) not in (float, int) or not math.isfinite(value) or value < previous:
            raise ValueError(f"invalid {field}")
        record[field] = value
        previous = value
    return record


def run(binary, runtime, workers, args, alloc_log=None):
    command = [binary.absolute(), "--workers", str(workers), "--requests", str(args.requests),
               "--warmup", str(args.warmup), "--rows", str(args.rows)]
    if runtime in ("XPP", "libpq"):
        command.extend(["--prefetch", str(args.prefetch)])
    env = None
    if alloc_log:
        env = dict(os.environ, XPP_BENCH_ALLOC_LOG=str(alloc_log),
                   DYLD_INSERT_LIBRARIES=str(args.alloc_dylib.resolve()))
    # Collect this client's own high-water mark. RUSAGE_CHILDREN keeps the
    # maximum across earlier clients, which would bias later measurements.
    with subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                          env=env) as child:
        output = child.stdout.read()
        _, status, usage = os.wait4(child.pid, 0)
        child.returncode = os.waitstatus_to_exitcode(status)
    if child.returncode:
        raise ValueError(f"client exited with status {child.returncode}")
    result = validate(output, runtime, workers, args.requests, args.warmup, args.rows, args.prefetch)
    total = result["requests"] + result["warmup"]
    if alloc_log:
        calls, size = map(int, alloc_log.read_text().split())
        if calls <= 0 or size <= 0:
            raise ValueError("missing allocation counts")
        return dict(runtime=runtime, workers=workers, requests=result["requests"],
                    warmup=result["warmup"], rows_per_query=args.rows, prefetch_rows=args.prefetch,
                    checksum=result["checksum"],
                    allocations=calls / total, allocated_bytes=size / total)
    result.update(
        throughput_rps=result["requests"] * 1e9 / result["elapsed_ns"],
        cpu_us=(usage.ru_utime + usage.ru_stime) * 1e6 / total,
        peak_rss_bytes=usage.ru_maxrss * (1 if sys.platform == "darwin" else 1024),
    )
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("xpp", "go", "tokio"):
        parser.add_argument("--" + name, type=Path, required=name == "xpp")
    parser.add_argument("--libpq", type=Path, metavar="PATH", help="include xpp_sql_libpq_bench")
    parser.add_argument("--alloc-dylib", type=Path,
                        help="measure native allocations separately on macOS using http/allocations.c")
    parser.add_argument("--workers", default="1,4", help="comma-separated connection counts")
    parser.add_argument("--requests", type=int, default=2048, help="timed queries per connection")
    parser.add_argument("--warmup", type=int, default=128, help="warmup queries per connection")
    parser.add_argument("--rows", type=int, choices=(1, 64), default=1,
                        help="fetch one scalar or stream 64 rows per query")
    parser.add_argument("--prefetch", type=int, default=1,
                        help="native libpq batch size for XPP and libpq only (libpq 17+)")
    parser.add_argument("--repeat", type=int, default=5)
    args = parser.parse_args()
    try:
        counts = [int(value) for value in args.workers.split(",")]
    except ValueError:
        parser.error("--workers requires comma-separated integers")
    if min(counts) < 1 or args.requests < 1 or args.warmup < 1 or args.repeat < 1:
        parser.error("workers, requests, warmup and repeat must be positive")
    if not 1 <= args.prefetch <= args.rows:
        parser.error("prefetch must be between 1 and the number of rows")
    if not os.environ.get("XPP_SQL_BENCH_URL"):
        parser.error("set XPP_SQL_BENCH_URL to a local PostgreSQL URL")

    clients = [("XPP", args.xpp)]
    if args.alloc_dylib:
        if sys.platform != "darwin" or not args.alloc_dylib.is_file():
            parser.error("--alloc-dylib requires a macOS allocation counter dylib")
        if not args.libpq or args.go or args.tokio:
            parser.error("allocation runs use --xpp and --libpq only")
    elif args.go and args.tokio:
        clients.extend([("Go", args.go), ("Tokio", args.tokio)])
    else:
        parser.error("timing runs require --go and --tokio")
    if args.libpq is not None:
        clients.append(("libpq", args.libpq))
    for workers in counts:
        for rep in range(args.repeat):
            offset = rep % len(clients)
            for runtime, binary in clients[offset:] + clients[:offset]:
                try:
                    if args.alloc_dylib:
                        with tempfile.TemporaryDirectory() as tmp:
                            result = run(binary, runtime, workers, args, Path(tmp) / "allocations")
                    else:
                        result = run(binary, runtime, workers, args)
                    print(json.dumps(dict(result, repeat=rep + 1), allow_nan=False), flush=True)
                except (OSError, ValueError, OverflowError) as exc:
                    sys.exit(f"{runtime}, {workers} workers, repeat {rep + 1}: {exc}")


if __name__ == "__main__":
    main()
