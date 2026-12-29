"""Regression checks for the offline recorder analysis and CLI."""

import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import report


def event(t, kind, task=1, thread=1, value=0):
    return {"cat": "xpp.runtime", "args": {
        "kind": kind, "task_id": hex(task), "thread_id": hex(thread),
        "timestamp_ns": t, "subject": hex(task), "value": value,
    }}


def scoped(t, kind, span, *, trace=7, subject=0, operation="", **kwargs):
    entry = event(t, kind, **kwargs)
    args = entry["args"]
    args.update(trace_id=hex(trace), span_id=hex(span))
    if subject:
        args["subject"] = hex(subject)
    else:
        del args["subject"]
    if operation:
        args["operation"] = operation
    return entry


class ReportTest(unittest.TestCase):
    def test_wake_in_poll_steal_and_migration(self):
        events = [
            event(0, "task.submit", value=2**64 - 1),
            event(1, "task.enqueue"), event(3, "task.steal", thread=2),
            event(4, "task.enqueue", thread=2), event(5, "task.poll.begin", thread=2),
            event(6, "task.wake"), event(8, "task.poll.end", thread=2),
            event(9, "task.enqueue"), event(10, "task.poll.begin"),
            event(11, "task.poll.end"), event(21, "task.wake"), event(22, "task.enqueue"),
            event(24, "task.poll.begin"), event(29, "task.poll.end", value=2),
            event(30, "task.finish"),
        ]
        data = report.analyze(events[::-1])
        task, = data["tasks"]
        self.assertEqual((task["queue"], task["run"], task["wait"]), (10, 9, 10))
        self.assertEqual((task["polls"], task["migrations"], task["steals"]), (3, 1, 1))
        self.assertEqual(task["parent"], "0xffffffffffffffff")
        self.assertFalse(task["partial"])

    def test_finish_and_publication_in_either_order(self):
        for publish in (None, 1, 5, 25):
            with self.subTest(publish=publish):
                entries = [
                    event(0, "task.submit"), event(1, "task.poll.begin"),
                    event(2, "task.poll.end", value=2), event(10, "task.finish"),
                    event(0, "task.submit", task=2), event(20, "task.finish", task=2, value=1),
                ]
                if publish is not None:
                    entries.append(event(publish, "task.publish"))
                data = report.analyze({"traceEvents": entries, "flightRecorder": {"end_ns": 100}})
                task = next(task for task in data["tasks"] if task["id"] == "0x1")
                expected = max(10, publish or 0)
                self.assertEqual(task["span"], expected)
                self.assertEqual(task["segments"][-1], ("finalize", 2, expected))
                self.assertEqual(task["queue"] + task["run"] + task["wait"] + task["finalize"],
                                 expected)
                self.assertFalse(task["partial"])
                self.assertFalse(task["cancelled"])
                self.assertEqual(data["tasks"][0]["id"], "0x1" if expected > 20 else "0x2")

    def test_cancellation_keeps_an_active_poll_but_stops_waiting(self):
        for cancel, expected in [(5, (1, 5, 0, 3)), (8, (1, 5, 2, 1))]:
            with self.subTest(cancel=cancel):
                entries = [
                    event(0, "task.submit"), event(1, "task.poll.begin", thread=2),
                    event(cancel, "task.cancel"), event(6, "task.poll.end", thread=2),
                    event(9, "task.finish", value=1),
                ]
                task, = report.analyze(entries)["tasks"]
                self.assertTrue(task["cancelled"])
                self.assertFalse(task["partial"])
                self.assertEqual((task["queue"], task["run"], task["wait"], task["finalize"]),
                                 expected)

        queued = [event(0, "task.submit"), event(1, "task.cancel"),
                  event(2, "task.enqueue"), event(5, "task.finish", value=1)]
        task, = report.analyze(queued)["tasks"]
        self.assertEqual((task["queue"], task["finalize"]), (1, 4))

    def test_worker_intervals_and_truncated_window(self):
        entries = [
            event(0, "task.submit"), event(1, "task.poll.begin"),
            event(2, "task.poll.begin", task=2), event(4, "task.poll.end", task=2, value=2),
            event(6, "task.poll.end", value=2), event(7, "worker.park"),
            event(8, "io.poll.begin"), event(10, "io.poll.end"), event(13, "worker.unpark"),
        ]
        data = report.analyze({"traceEvents": entries, "flightRecorder": {
            "begin_ns": 1, "end_ns": 12, "dropped": 1,
        }}, limit=1)
        worker, = data["workers"]
        self.assertEqual((worker["run"], worker["idle"]), (5, 5))
        self.assertTrue(worker["partial"])
        self.assertEqual((data["task_count"], len(data["tasks"])), (2, 1))
        self.assertTrue(data["tasks"][0]["partial"])
        self.assertEqual(data["dropped"], 1)

    def test_triggering_task_survives_the_report_limit(self):
        for trigger, kind in [("slow_poll", "task.poll.end"),
                              ("slow_request", "http.response.end"),
                              ("slow_request", "service.end"),
                              ("late_timer", "timer.fire")]:
            with self.subTest(trigger=trigger):
                subject = 2 if trigger == "slow_poll" else 2**64 - 1
                cause = event(5, kind, task=2, value=2)
                cause["args"]["subject"] = hex(subject)
                entries = [event(1, "task.submit"), event(3, "task.submit", task=2),
                           event(4, "task.poll.begin", task=2), cause,
                           event(6, "task.finish", task=2), event(20, "task.finish")]
                data = report.analyze({"traceEvents": entries, "flightRecorder": {
                    "trigger": trigger, "subject": hex(subject), "trigger_ns": 5,
                }}, limit=1)
                self.assertEqual(data["task_count"], 2)
                self.assertEqual(data["trigger_task"], "0x2")
                self.assertEqual(data["tasks"][0]["id"], "0x2")

    def test_timestamps_above_double_precision_and_empty_input(self):
        start = 2**60
        events = [event(start, "task.submit"), event(start + 1, "task.poll.begin")]
        data = report.analyze({"traceEvents": events, "flightRecorder": {"end_ns": start + 4}})
        task, = data["tasks"]
        self.assertEqual((task["queue"], task["run"]), (1, 3))
        self.assertTrue(task["partial"])
        self.assertEqual(report.analyze([])["tasks"], [])
        with self.assertRaises(ValueError):
            report.analyze({"traceEvents": [], "flightRecorder": {"begin_ns": 9, "end_ns": 3}})

    def test_cli_embeds_safe_json(self):
        data = {"traceEvents": [event(7, "task.submit")],
                "flightRecorder": {"trigger": "</script><script>alert(1)</script>"}}
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "trace.json"
            source.write_text(json.dumps(data), encoding="utf-8")
            dest = source.with_suffix(".html")
            subprocess.run([sys.executable, "-B", report.__file__, source, "-o", dest], check=True)
            html = dest.read_text(encoding="utf-8")
            self.assertNotIn("{{DATA}}", html)
            self.assertNotIn("<script>alert", html)
            embedded = html.split('id="data">', 1)[1].split("</script>", 1)[0]
            self.assertEqual(json.loads(embedded)["trigger"], data["flightRecorder"]["trigger"])

    def test_causal_order_and_local_clocks_with_reused_process_ids(self):
        high, low = 2**64 - 2, 2**64 - 1
        parent, child = 2**63 + 1, 2**63 + 2

        def snapshot(service, start, span, caller, role, run):
            def record(offset, kind, **kwargs):
                return scoped(start + offset, kind, span, task=low, thread=high, **kwargs)

            entries = [
                record(0, "task.submit"),
                record(1, "span.begin", subject=caller, value=role, operation=service),
                record(2, "trace.bind", subject=high, value=low),
                record(3, "task.poll.begin"),
                record(4, "tcp.read", subject=high, value=128),
                record(5, "service.begin", subject=low, value=low),
                record(3 + run, "task.poll.end", value=2),
                record(4 + run, "task.finish"),
                record(5 + run, "span.end", value=200),
            ]
            return {"traceEvents": entries[::-1],
                    "flightRecorder": {"service": service, "instance": service + "-1"}}

        client = snapshot("client", 2**62, parent, 0, 1, 3)
        server = snapshot("server", 0, child, parent, 2, 9)
        data = report.analyze_many([("a", server), ("b", client)])
        trace, = data["traces"]
        self.assertEqual(trace["id"], "fffffffffffffffeffffffffffffffff")
        root, leaf = trace["spans"]
        self.assertEqual((root["process"], root["depth"], root["duration"]), (1, 0, 7))
        self.assertEqual((leaf["process"], leaf["depth"], leaf["duration"]), (0, 1, 13))
        self.assertEqual(root["id"], "8000000000000001")
        self.assertEqual(leaf["parent"], root["id"])
        self.assertEqual((root["role"], leaf["role"]), ("http.client", "http.server"))
        self.assertEqual(leaf["status"], "200")
        for span, run in [(root, 3), (leaf, 9)]:
            process = data["processes"][span["process"]]
            task, = process["tasks"]
            self.assertEqual(process["service"], span["operation"])
            self.assertEqual(span["tasks"], [hex(low)])
            self.assertEqual(span["threads"], [hex(high)])
            self.assertEqual((task["queue"], task["run"], task["finalize"]), (3, run, 1))
            self.assertEqual(process["workers"][0]["run"], run)
            read, call = span["events"]
            self.assertEqual((read["kind"], read["offset"], read["subject"]),
                             ("tcp.read", 4, hex(high)))
            self.assertEqual((call["kind"], call["task"], call["value"]),
                             ("service.begin", hex(low), str(low)))

    def test_both_trace_words_and_span_scope_matter(self):
        word = 2**63
        entries = []
        for span, high, low in [(1, word, word), (2, word + 1, word),
                                (3, word, word + 1), (4, 0, word), (5, word, 0)]:
            entries.extend([scoped(1, "trace.bind", span, subject=high, value=low),
                            scoped(2, "span.begin", span, subject=1 if span > 1 else 0)])
        traces = report.analyze(entries)["traces"]
        self.assertEqual([trace["id"] for trace in traces], [
            "80000000000000008000000000000000", "80000000000000018000000000000000",
            "80000000000000008000000000000001", "00000000000000008000000000000000",
            "80000000000000000000000000000000",
        ])
        for trace in traces[1:]:
            span, = trace["spans"]
            self.assertIn("Missing parent", span["problems"])
            self.assertIn("Missing end", span["problems"])
            self.assertIsNone(span["duration"])

    def test_partial_captures_do_not_pair_across_inputs(self):
        first = [scoped(1, "trace.bind", 1, value=8), scoped(2, "span.begin", 1)]
        second = [scoped(6, "trace.bind", 1, value=8), scoped(7, "span.end", 1),
                  scoped(7, "trace.bind", 2, value=8), scoped(8, "span.begin", 2, subject=1)]
        unbound = {"traceEvents": first, "flightRecorder": {"begin_ns": 2}}
        data = report.analyze_many([("same", first), ("same", second), ("same", unbound)])
        self.assertEqual([p["instance"] for p in data["processes"]],
                         ["same #1", "same #2", "same #3"])
        bound, local = data["traces"]
        start, end, child = bound["spans"]
        self.assertIsNone(start["duration"])
        self.assertIsNone(end["duration"])
        self.assertIn("Missing begin", end["problems"])
        self.assertIn("Ambiguous parent", child["problems"])
        self.assertIsNone(local["id"])
        self.assertIn("Missing binding", local["spans"][0]["problems"])

    def test_cycle_and_long_parent_chain_are_flat_and_finite(self):
        entries = []
        for span in range(1100, 0, -1):
            entries.extend([scoped(0, "trace.bind", span, value=1),
                            scoped(1, "span.begin", span, subject=span - 1 or 2)])
        data = report.analyze(entries)
        spans = data["traces"][0]["spans"]
        self.assertEqual(len({span["id"] for span in spans}), 1100)
        self.assertIn("Parent cycle", spans[0]["problems"])
        self.assertGreater(max(span["depth"] for span in spans), 1000)
        report.render(data)

    def test_limits_keep_trigger_and_bound_event_details(self):
        entries = [
            scoped(0, "trace.bind", 1, value=1), scoped(1, "task.submit", 1),
            scoped(2, "trace.bind", 2, task=1, value=1),
            scoped(3, "task.submit", 2, task=2), scoped(4, "task.poll.begin", 2, task=2),
            scoped(5, "task.poll.end", 2, task=2, value=2), scoped(6, "task.finish", 2, task=2),
        ]
        entries.extend(scoped(7 + i, "http.request.begin", 2, task=2)
                       for i in range(report.MAX_SPAN_EVENTS + 1))
        payload = {"traceEvents": entries, "flightRecorder": {
            "trigger": "slow_poll", "subject": "0x2", "trigger_ns": 5,
        }}
        data = report.analyze(payload, limit=1)
        self.assertEqual((data["span_count"], data["shown_spans"]), (2, 1))
        span, = data["traces"][0]["spans"]
        self.assertTrue(span["triggered"])
        self.assertEqual(span["task_count"], 2)
        self.assertEqual(span["tasks"], [data["trigger_task"]])
        self.assertEqual(span["event_count"], report.MAX_SPAN_EVENTS + 1)
        self.assertEqual(len(span["events"]), report.MAX_SPAN_EVENTS)
        self.assertEqual(report.analyze(payload, limit=0)["shown_spans"], 2)

    def test_service_trigger_survives_detail_limit_without_a_task(self):
        entries = [scoped(0, "trace.bind", 1, value=1), scoped(1, "trace.bind", 2, value=2)]
        entries.extend(scoped(2, "tcp.read", 2) for _ in range(report.MAX_SPAN_EVENTS))
        entries.append(scoped(3, "service.end", 2, task=0, subject=42, value=3))
        data = report.analyze({"traceEvents": entries, "flightRecorder": {
            "trigger": "slow_request", "subject": 42, "trigger_ns": 3,
        }}, limit=1)
        span, = data["traces"][0]["spans"]
        self.assertTrue(span["triggered"])
        self.assertEqual(len(span["events"]), report.MAX_SPAN_EVENTS)
        self.assertEqual(span["events"][-1]["kind"], "service.end")
        self.assertIsNone(span["events"][-1]["task"])

    def test_legacy_span_ids_alone_keep_task_view(self):
        entries = [scoped(0, "task.submit", 9), scoped(2, "task.finish", 9)]
        data = report.analyze(entries)
        self.assertNotIn("traces", data)
        self.assertEqual(data["tasks"][0]["trace"], "0x7")
        multi = report.analyze_many([("old", entries), ("empty", [])])
        self.assertNotIn("traces", multi)
        self.assertEqual([p["task_count"] for p in multi["processes"]], [1, 0])

    def test_multi_input_cli_escapes_labels_and_protects_each_input(self):
        unsafe = "</script><script>alert(1)</script>"
        payload = {"flightRecorder": {"service": unsafe, "instance": unsafe}, "traceEvents": [
            scoped(0, "trace.bind", 1, value=3), scoped(1, "span.begin", 1, operation=unsafe),
        ]}
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            first, second, dest = root / "a.json", root / "b.json", root / "r.html"
            first.write_text("[]", encoding="utf-8")
            second.write_text(json.dumps(payload), encoding="utf-8")
            command = [sys.executable, "-B", report.__file__, first, second, "-o"]
            subprocess.run(command + [dest, "--limit", "1"], check=True)
            html = dest.read_text(encoding="utf-8")
            self.assertNotIn("<script>alert", html)
            data = json.loads(html.split('id="data">', 1)[1].split("</script>", 1)[0])
            self.assertEqual(data["processes"][1]["service"], unsafe)
            self.assertEqual(data["traces"][0]["spans"][0]["operation"], unsafe)
            failed = subprocess.run(command + [second], capture_output=True)
            self.assertEqual(failed.returncode, 2)
            self.assertEqual(json.loads(second.read_text(encoding="utf-8")), payload)


if __name__ == "__main__":
    unittest.main()
