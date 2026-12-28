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


if __name__ == "__main__":
    unittest.main()
