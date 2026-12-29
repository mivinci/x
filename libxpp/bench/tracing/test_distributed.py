#!/usr/bin/env python3
# Copyright 2026 The libx++ Authors. All rights reserved.
# Use of this source code is governed by a MIT license that can be
# found in the LICENSE file.

"""Check W3C propagation across three XPP processes and their combined offline report."""

import argparse
import re
import runpy
import subprocess
import threading
from concurrent.futures import ThreadPoolExecutor, as_completed
from contextlib import ExitStack, closing, contextmanager
from http.client import HTTPConnection
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from tempfile import TemporaryDirectory


REPORT = Path(__file__).resolve().parents[3] / "tools/flight-recorder/report.py"
SERVICES = ("gateway", "http", "grpc")
# Drop tracestate on the second GET over the same connection. The concurrent
# pair deliberately shares the low 64 bits to catch truncated trace identities.
SEQUENTIAL = (
    ("4bf92f3577b34da6a3ce929d0e0e4736", "00f067aa0ba902b7", "rojo=1,congo=2"),
    ("0000000000000000123456789abcdef0", "123456789abcdef0", ""),
)
CONCURRENT = (
    ("1111111111111111fedcba9876543210", "1111111111111111", "vendor=left"),
    ("2222222222222222fedcba9876543210", "2222222222222222", "vendor=right"),
)


def check(condition, detail):
    if not condition:
        raise AssertionError(detail)


class Peer(BaseHTTPRequestHandler):
    """Echo exactly what arrived on each outbound HTTP/1 connection."""

    def do_GET(self):
        parents = self.headers.get_all("traceparent", [])
        states = self.headers.get_all("tracestate", [])
        gate = self.server.gate
        if len(parents) != 1 or len(states) > 1 or states == [""]:
            gate.abort()
            self.send_error(400, "Missing or duplicate trace headers")
            return
        # No branch can finish until both services have called back for every
        # request in this batch. Serial fan-out or serialized requests time out.
        try:
            gate.wait()
        except threading.BrokenBarrierError:
            self.send_error(504, "Incomplete fan-out")
            return
        body = f"{self.path} {parents[0]} {''.join(states)}\n".encode("ascii")
        self.send_response(200)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *args):
        pass


@contextmanager
def service(pool, executable, directory, name, *urls):
    command = [*executable, name, directory / f"{name}.json", *urls]
    with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          text=True) as process:
        try:
            line = pool.submit(process.stdout.readline, 128).result(timeout=10)
            ready = re.fullmatch(r"Listening on 127\.0\.0\.1:(\d{1,5})\n", line)
            check(ready and 0 < int(ready[1]) <= 65535, f"{name} startup failed: {line!r}")
            yield "127.0.0.1:" + ready[1]
        finally:
            # Close admission and wait for the snapshot before stopping dependencies.
            process.stdin.close()
            try:
                process.wait(timeout=10)
            except subprocess.TimeoutExpired:
                process.kill()
                raise
        check(process.returncode == 0, f"{name} exited with {process.returncode}")


def request(client, case):
    trace, parent, state = case
    headers = {"traceparent": f"00-{trace}-{parent}-01"}
    if state:
        headers["tracestate"] = state
    client.request("GET", "/", headers=headers)
    with client.getresponse() as response:
        body = response.read().decode("ascii")
        check(response.version == 11 and response.status == 200, (trace, response.status, body))
    lines = body.splitlines()
    check(len(lines) == 5, f"{trace} missing server context or peer response: {body!r}")

    def span_id(field):
        match = re.fullmatch(rf"00-{trace}-([0-9a-f]{{16}})-01", field)
        check(match and int(match[1], 16), f"{trace} invalid traceparent: {field!r}")
        return match[1]

    def fields(line):
        source, received, actual_state = line.split(" ", 2)
        check(actual_state == state, f"{trace} expected tracestate {state!r}, got {line!r}")
        return source, span_id(received)

    active, received = fields(lines[0])
    check(received == parent, f"{trace} gateway received parent {received}, expected {parent}")
    gateway = span_id(active)
    # Each value is (span ID, parent ID, depth in the recorded subtree). The
    # Python caller's own span is outside all three snapshots.
    spans = {("gateway", "http.server"): (gateway, parent, 0)}
    for name, offset in (("http", 1), ("grpc", 3)):
        active, caller = fields(lines[offset])
        server = span_id(active)
        path, outgoing = fields(lines[offset + 1])
        check(path == "/" + name, f"{trace} unexpected peer path {path}")
        spans["gateway", name + ".client"] = caller, gateway, 1
        spans[name, name + ".server"] = server, caller, 2
        spans[name, "http.client"] = outgoing, server, 3
    ids = {span for span, _, _ in spans.values()}
    check(len(ids) == len(spans) and parent not in ids, f"{trace} reused a span ID: {spans}")
    return trace, spans


def exercise(binary, directory, collector=None):
    executable = [binary]
    if collector:
        executable.extend(["--otlp", collector])
    expected = {}
    with ExitStack() as stack:
        peer = stack.enter_context(ThreadingHTTPServer(("127.0.0.1", 0), Peer))
        server = threading.Thread(target=peer.serve_forever)
        server.start()
        stack.callback(server.join)
        stack.callback(peer.shutdown)
        pool = stack.enter_context(ThreadPoolExecutor(len(CONCURRENT)))
        origin = f"http://127.0.0.1:{peer.server_port}"
        http = stack.enter_context(service(pool, executable, directory, "http", origin + "/http"))
        grpc = stack.enter_context(service(pool, executable, directory, "grpc", origin + "/grpc"))
        gateway = stack.enter_context(service(pool, executable, directory, "gateway",
                                              "http://" + http, "http://" + grpc))
        clients = [stack.enter_context(closing(HTTPConnection(gateway, timeout=15)))
                   for _ in CONCURRENT]
        batches = [(case,) for case in SEQUENTIAL] + [CONCURRENT]
        for cases in batches:
            peer.gate = threading.Barrier(2 * len(cases), timeout=5)
            try:
                pending = [pool.submit(request, client, case)
                           for client, case in zip(clients, cases)]
                for future in as_completed(pending, timeout=20):
                    trace, spans = future.result()
                    expected[trace] = spans
            except BaseException:
                peer.gate.abort()
                pool.shutdown(wait=True)
                raise
    return expected


def check_report(directory, expected):
    report = runpy.run_path(str(REPORT))
    paths = [directory / f"{name}.json" for name in SERVICES]
    data = report["analyze_many"](report["load_snapshots"](paths))
    (directory / "report.html").write_text(report["render"](data), encoding="utf-8")
    processes = data["processes"]
    check(tuple(p["service"] for p in processes) == SERVICES, "Wrong snapshot service names")
    for process in processes:
        check(not process["dropped"] and not process["overwritten"],
              f"{process['service']} lost flight records")
    tasks = [{task["id"] for task in process["tasks"]} for process in processes]
    names = {"grpc.server": "/tracing.Probe/Inspect", "grpc.client": "/tracing.Probe/Inspect",
             "http.server": "GET /", "http.client": "GET"}
    seen = set()
    for trace in data.get("traces", []):
        trace_id = trace["id"]
        check(trace_id in expected, f"Unbound, duplicate or unexpected trace {trace_id}")
        spans = expected.pop(trace_id)
        local = set()
        for span in trace["spans"]:
            key = processes[span["process"]]["service"], span["role"]
            local.add((key[0], span["local_trace"]))
            observed = span["id"], span["parent"], span["depth"]
            wanted = spans.pop(key, None)
            check(observed == wanted, f"{trace_id} {key}: expected {wanted}, got {observed}")
            check(span["operation"] == names[span["role"]],
                  f"{trace_id} {key}: unexpected operation {span['operation']!r}")
            check(tasks[span["process"]].intersection(span["tasks"]),
                  f"{trace_id} {key}: no link to a local task")
            problems = ["Missing parent"] if key == ("gateway", "http.server") else []
            check(span["problems"] == problems, f"{trace_id} {key}: {span['problems']}")
            status = "200" if span["role"].startswith("http.") else "0"
            check(span["duration"] is not None and span["status"] == status,
                  f"{trace_id} {key}: {span['problems']}, status {span['status']}")
        check(not spans, f"{trace_id} missing spans: {spans}")
        check(len(local) == len(SERVICES) and local.isdisjoint(seen),
              f"{trace_id} split or reused a process-local trace: {local}")
        seen.update(local)
    check(not expected, f"Missing traces: {list(expected)}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--xpp", type=Path, required=True, help="xpp_distributed_tracing binary")
    parser.add_argument("--output", type=Path, help="Keep the three snapshots and report.html here")
    parser.add_argument("--otlp", help="Send the same spans to this OTLP/HTTP collector")
    args = parser.parse_args()
    with ExitStack() as stack:
        directory = args.output or Path(stack.enter_context(TemporaryDirectory()))
        directory.mkdir(parents=True, exist_ok=True)
        expected = exercise(args.xpp.resolve(), directory, args.otlp)
        check_report(directory, expected)
        print("Distributed tracing passed for sequential and concurrent HTTP and gRPC calls")


if __name__ == "__main__":
    main()
