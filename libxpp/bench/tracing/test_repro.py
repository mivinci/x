#!/usr/bin/env python3
# Copyright 2026 The libx++ Authors. All rights reserved.
# Use of this source code is governed by a MIT license that can be
# found in the LICENSE file.

"""Capture an RPC timeout on loopback and reproduce its outcome in simulation."""

import argparse
import runpy
import subprocess
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

from test_distributed import REPORT, check, service


def run(command, code, prefix):
    result = subprocess.run(command, capture_output=True, text=True, timeout=15)
    check(result.returncode == code and result.stdout.startswith(prefix),
          f"{command}: exit {result.returncode}\n{result.stdout}{result.stderr}")
    print(result.stdout + result.stderr, end="")
    return result.stdout


def capture(binary, output):
    with ThreadPoolExecutor(1) as pool:
        with service(pool, [binary, "--leak-on-cancel"], output, "inventory") as inventory:
            with service(pool, [binary], output, "gateway", "http://" + inventory) as gateway:
                run([binary, "caller", output / "caller.json", "http://" + gateway],
                    1, "grpc_status=8")
    report = runpy.run_path(str(REPORT))
    snapshots = [output / f"{role}.json" for role in ("caller", "gateway", "inventory")]
    data = report["analyze_many"](report["load_snapshots"](snapshots))
    check(all(not p["dropped"] and not p["overwritten"] for p in data["processes"]),
          "Capture lost flight records")
    check(len(data["traces"]) == 1, "Expected one distributed trace")
    trace = data["traces"][0]
    spans = trace["spans"]
    check(len(spans) == 8 and all(not s["problems"] for s in spans),
          "Incomplete RPC trace")
    gateway_calls = [(s["operation"], s["status"]) for s in spans
                     if s["role"] == "grpc.client" and s["depth"] == 2]
    check(gateway_calls == [("/repro.Inventory/Reserve", "4"),
                            ("/repro.Inventory/WaitForCleanup", "0"),
                            ("/repro.Inventory/Reserve", "8")],
          f"Unexpected gateway calls: {gateway_calls}")
    (output / "report.html").write_text(report["render"](data), encoding="utf-8")
    print(f"trace={trace['id']}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--capture", type=Path, required=True)
    parser.add_argument("--repro", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True, help="New artifact directory")
    args = parser.parse_args()
    args.output.mkdir()
    capture(args.capture.resolve(), args.output)

    repro = args.repro.resolve()
    fault = [repro, args.output / "fault.xsim", "--leak-on-cancel"]
    recorded = run(fault, 1, "grpc_status=8")
    replayed = run([*fault, "--replay"], 1, "grpc_status=8")
    check(recorded == replayed, "Strict replay changed the failure")
    run([repro, args.output / "fixed.xsim"], 0, "admitted=B")
    run([*fault, "--replay", "--timeout-ms", "102"], 3, "")


if __name__ == "__main__":
    main()
