#!/usr/bin/env python3
# Copyright 2026 The libx++ Authors. All rights reserved.
# Use of this source code is governed by a MIT license that can be
# found in the LICENSE file.

"""Check gRPC interop, then write one JSON line per isolated unary server run."""

import argparse
import json
import math
import os
import re
import select
import signal
import subprocess
import sys
import time
from pathlib import Path


def address(server):
    # A partial line must not turn the startup timeout into a blocking readline.
    deadline = time.monotonic() + 15
    line = b""
    while b"\n" not in line and len(line) < 128:
        if not select.select([server.stdout], [], [], max(0, deadline - time.monotonic()))[0]:
            raise TimeoutError(f"{server.args} did not announce its port")
        chunk = os.read(server.stdout.fileno(), 128)
        if not chunk:
            break
        line += chunk
    match = re.match(rb"listening on (127\.0\.0\.1:(\d{1,5}))\n", line)
    if not match or not 1 <= int(match[2]) <= 65535:
        raise RuntimeError(f"{server.args} startup failed: {line!r}")
    return match[1].decode()


def stop(server):
    server.stdout.close()
    if server.poll() is not None:
        raise RuntimeError(f"{server.args} exited early with {server.returncode}")
    os.kill(server.pid, signal.SIGTERM)
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        # Reap only the server. Popen.wait() would discard its resource usage.
        pid, status, usage = os.wait4(server.pid, os.WNOHANG)
        if pid:
            server.returncode = os.waitstatus_to_exitcode(status)
            if server.returncode not in (0, -signal.SIGTERM):
                raise RuntimeError(f"{server.args} exited with {server.returncode}")
            return usage
        time.sleep(0.01)
    server.kill()
    server.wait(timeout=5)
    raise TimeoutError(f"{server.args} did not stop on SIGTERM")


def run(binary, workers, client, load=None, tonic=False, xpp_client=None):
    server = subprocess.Popen([binary, "0", str(workers)], stdout=subprocess.PIPE)
    try:
        addr = address(server)
        env = dict(os.environ, GOMAXPROCS="4", no_proxy="127.0.0.1")
        if not load:
            flags = ["--tonic"] if tonic else []
            if client:
                subprocess.run([client, "check", addr, *flags], env=env, check=True, timeout=15)
            if xpp_client:
                subprocess.run([xpp_client, "http://" + addr, *flags], env=env, check=True, timeout=15)
            return

        command = [client, "load", addr, *map(str, load)]
        output = subprocess.check_output(command, env=env, timeout=90)
        peak = None
        if sys.platform.startswith("linux"):
            # Linux wait4 can include the launcher's pre-exec high-water mark.
            status = Path(f"/proc/{server.pid}/status").read_text()
            match = re.search(r"^VmHWM:\s+(\d+) kB$", status, re.MULTILINE)
            if not match:
                raise RuntimeError(f"missing resident high-water mark for {binary}")
            peak = int(match[1]) * 1024
    except subprocess.SubprocessError as error:
        raise RuntimeError(f"{binary} ({workers} workers): {error}") from error
    finally:
        usage = stop(server)

    if peak is None:
        peak = usage.ru_maxrss * (1 if sys.platform == "darwin" else 1024)
    connections, streams, count, size = load
    data = json.loads(output)
    if (data["count"] != count or data["connections"] != connections or data["errors"] != 0
            or data["elapsed"] <= 0 or not math.isclose(data["rps"], count / data["elapsed"])
            or not 0 < data["p50_us"] <= data["p95_us"] <= data["p99_us"] <= data["p999_us"]
            or data["p999_us"] > data["elapsed"] * 1e6):
        raise ValueError(f"inconsistent result for {server.args} and {command}: {data}")
    data.update(workers=workers, streams=streams, bytes=size, warmup=connections * streams,
                cpu_s=usage.ru_utime + usage.ru_stime, peak_rss_bytes=peak,
                binary_bytes=os.stat(binary).st_size)
    return data


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--xpp", type=os.path.abspath, required=True, help="XPP server")
    parser.add_argument("--go", type=os.path.abspath, help="grpc-go server")
    parser.add_argument("--tonic", type=os.path.abspath, help="tonic server")
    parser.add_argument("--client", type=os.path.abspath, help="grpc-go load and interop client")
    parser.add_argument("--xpp-client", type=os.path.abspath, help="generated XPP interop client")
    parser.add_argument("--check-only", action="store_true",
                        help="run the supplied clients against each server and skip timing")
    parser.add_argument("--workers", default="1,4",
                        help="comma-separated worker counts (default %(default)s)")
    parser.add_argument("--repeat", type=int, default=5,
                        help="runs per configuration (default %(default)s)")
    parser.add_argument("--requests", type=int, default=4096,
                        help="timed calls per run (default %(default)s)")
    parser.add_argument("--large-requests", type=int,
                        help="requests at 64 KiB or larger (default 1/8, at least one per stream)")
    parser.add_argument("--cases", nargs="+", metavar="CONNECTIONSxSTREAMSxBYTES",
                        default=["1x1x64", "1x32x64", "8x4x64", "8x4x65536"],
                        help="unary loads (default %(default)s)")
    args = parser.parse_args()
    if not args.check_only and not (args.go and args.tonic and args.client):
        parser.error("timed runs need --go, --tonic and --client")
    if not (args.client or args.xpp_client):
        parser.error("supply --client or --xpp-client")
    try:
        workers = [int(value) for value in args.workers.split(",")]
        cases = [tuple(map(int, case.split("x"))) for case in args.cases]
    except ValueError:
        parser.error("expected integer worker counts and cases like 8x4x65536")
    if min(workers) < 1 or args.repeat < 1 or args.requests < 1:
        parser.error("workers, repeat and requests must be positive")
    if args.large_requests is not None and args.large_requests < 1:
        parser.error("large-requests must be positive")
    loads = []
    for case in cases:
        if len(case) != 3 or min(case[:2]) < 1 or case[2] < 0:
            parser.error("cases need positive connections and streams and nonnegative bytes")
        connections, streams, size = case
        count = args.requests
        if size >= 65536:
            count = args.large_requests
            if count is None:
                count = max(connections * streams, args.requests // 8)
        if count < connections * streams:
            parser.error("each case needs at least one request per concurrent stream")
        loads.append((connections, streams, count, size))

    servers = [("XPP", args.xpp)]
    if args.go:
        servers.append(("Go", args.go))
    if args.tonic:
        servers.append(("Tokio", args.tonic))
    # Interop exercises streaming and cancellation in separate processes before timing.
    for worker in workers:
        for runtime, binary in servers:
            run(binary, worker, args.client, tonic=runtime == "Tokio", xpp_client=args.xpp_client)
            print(f"{runtime} ({worker} workers) interop passed", file=sys.stderr)
    if args.check_only:
        return

    for load in loads:
        for worker in workers:
            for rep in range(args.repeat):
                for runtime, binary in servers:
                    record = run(binary, worker, args.client, load)
                    record.update(runtime=runtime, repeat=rep + 1)
                    print(json.dumps(record, allow_nan=False), flush=True)
                servers = servers[1:] + servers[:1]


def terminate(signum, frame):
    # Unwind the active client and server when the harness is stopped externally.
    raise SystemExit(128 + signum)


if __name__ == "__main__":
    signal.signal(signal.SIGTERM, terminate)
    try:
        main()
    except (OSError, RuntimeError, ValueError) as error:
        sys.exit(str(error))
