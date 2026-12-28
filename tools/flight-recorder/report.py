#!/usr/bin/env python3
"""Build an offline task and worker timeline from an XPP Perfetto snapshot."""

import argparse
import json
from collections import defaultdict
from pathlib import Path
from typing import NamedTuple

MAX_SEGMENTS = 96


def number(value):
    """IDs are hexadecimal strings. Keep nanoseconds and parent IDs as integers."""
    if isinstance(value, str):
        value = int(value, 16 if value.startswith("0x") else 10)
    if type(value) is not int or value < 0 or value >= 1 << 64:
        raise ValueError("expected an unsigned 64-bit value")
    return value


class Event(NamedTuple):
    at: int
    kind: str
    thread: int
    task: int
    value: int
    trace: int
    subject: int


def compact_event(entry):
    """Discard the Perfetto envelope as JSON loads, before sorting the snapshot."""
    if not isinstance(entry, dict) or entry.get("cat", "xpp.runtime") != "xpp.runtime":
        return entry
    args = entry.get("args")
    if not isinstance(args, dict) or "kind" not in args or "timestamp_ns" not in args:
        return entry
    if not isinstance(args["kind"], str):
        raise ValueError("invalid runtime event kind")
    return Event(number(args["timestamp_ns"]), args["kind"],
                 number(args.get("thread_id", entry.get("tid", 0))),
                 number(args.get("task_id", 0)), number(args.get("value", 0)),
                 number(args.get("trace_id", 0)), number(args.get("subject", 0)))


class Task:
    """One phase at a time. Multiple enqueues can belong to a single queue wait."""

    def __init__(self, task_id, at):
        self.id = hex(task_id)
        self.first = self.since = self.last = at
        self.parent = self.trace = None
        self.submitted = self.finished = self.partial = False
        self.phase = None
        self.woken = self.cancelled = False
        self.threads = set()
        self.last_thread = None
        self.polls = self.migrations = self.steals = self.exhaustions = 0
        self.totals = {"queue": 0, "run": 0, "wait": 0, "finalize": 0}
        self.segments = []
        self.trimmed = False

    def transition(self, phase, at):
        if self.phase and at > self.since:
            self.totals[self.phase] += at - self.since
            if len(self.segments) < MAX_SEGMENTS:
                self.segments.append((self.phase, self.since - self.first, at - self.first))
            else:
                self.trimmed = True
        self.since = at
        self.phase = phase

    def event(self, at, kind, thread, value, trace):
        self.last = at
        if trace and not self.trace:
            self.trace = hex(trace)
        if kind == "task.submit":
            self.submitted = True
            self.parent = hex(value) if value else None
            self.transition("queue", at)
        elif kind in ("task.enqueue", "task.wake"):
            if self.phase == "run":
                # A wake in poll only makes a subsequent pending result runnable.
                self.woken = True
            elif self.phase not in ("queue", "finalize"):
                self.transition("queue", at)
        elif kind == "task.poll.begin":
            if self.phase != "queue":
                self.partial = True
            if self.last_thread is not None and self.last_thread != thread:
                self.migrations += 1
            self.threads.add(thread)
            self.last_thread = thread
            self.woken = False
            self.polls += 1
            self.transition("run", at)
        elif kind == "task.poll.end":
            if self.phase != "run" or thread != self.last_thread:
                self.partial = True
            # xPoll_Pending, xPoll_Yield and xPoll_Ready are 0, 1 and 2.
            if self.cancelled or value == 2:
                self.transition("finalize", at)
            elif value == 1 or self.woken:
                self.transition("queue", at)
            else:
                self.transition("wait", at)
        elif kind == "task.steal":
            self.steals += 1
        elif kind == "task.budget.exhausted":
            self.exhaustions += 1
        elif kind == "task.cancel":
            self.cancelled = True
            # Cancellation cannot preempt an in-flight poll.
            if self.phase not in ("run", "finalize"):
                self.transition("finalize", at)
        elif kind == "task.finish":
            self.finished = True
            self.cancelled = bool(value)
            if self.phase == "run":
                self.partial = True
            if self.phase != "finalize":
                self.transition("finalize", at)

    def observed_end(self, end):
        # A result can be published before finish, or afterwards when a
        # structured scope has waited for its children to clean up.
        return self.last if self.finished or not self.phase else end

    def result(self, end):
        self.last = self.observed_end(end)
        self.transition(None, self.last)
        return dict(id=self.id, parent=self.parent, trace=self.trace, polls=self.polls,
                    threads=sorted(self.threads), migrations=self.migrations, steals=self.steals,
                    budget=self.exhaustions, span=self.last - self.first, segments=self.segments,
                    partial=self.partial or not (self.submitted and self.finished),
                    cancelled=self.cancelled, trimmed=self.trimmed, **self.totals)


class Interval:
    """Union of nested intervals, e.g. a backend poll inside a worker park."""

    def __init__(self):
        self.open = set()
        self.start = self.total = 0
        self.partial = False

    def mark(self, key, entering, at):
        if entering:
            if not self.open:
                self.start = at
            if key in self.open:
                self.partial = True
            self.open.add(key)
        elif key in self.open:
            self.open.remove(key)
            if not self.open:
                self.total += at - self.start
        else:
            self.partial = True

    def duration(self, end):
        return self.total + (end - self.start if self.open else 0)


class Worker:
    def __init__(self):
        self.running = Interval()
        self.waiting = Interval()
        self.spinning = Interval()
        self.polls = self.stolen = 0
        self.peak = None

    def event(self, at, kind, task, value):
        if kind in ("task.poll.begin", "task.poll.end"):
            self.running.mark(task, kind == "task.poll.begin", at)
            self.polls += int(kind == "task.poll.begin")
        elif kind in ("worker.park", "worker.unpark"):
            self.waiting.mark("park", kind == "worker.park", at)
        elif kind in ("io.poll.begin", "io.poll.end"):
            self.waiting.mark("io", kind == "io.poll.begin", at)
        elif kind in ("worker.spin.begin", "worker.spin.end"):
            self.spinning.mark("spin", kind == "worker.spin.begin", at)
        elif kind == "worker.steal":
            self.stolen += value
        elif kind == "worker.queue":
            self.peak = max(value, self.peak or 0)

    def result(self, thread, end):
        return dict(id=thread, run=self.running.duration(end), idle=self.waiting.duration(end),
                    spin=self.spinning.duration(end), polls=self.polls, stolen=self.stolen,
                    peak=self.peak, partial=any(x.partial or x.open for x in
                                               (self.running, self.waiting, self.spinning)))


def analyze(payload, limit=4096):
    if isinstance(payload, list):
        entries, meta = payload, {}
    elif isinstance(payload, dict):
        entries, meta = payload.get("traceEvents"), payload.get("flightRecorder", {})
    else:
        raise ValueError("expected a trace object or array")
    if not isinstance(entries, list) or not isinstance(meta, dict):
        raise ValueError("invalid traceEvents or flightRecorder")
    events = [item for item in map(compact_event, entries) if isinstance(item, Event)]
    events.sort(key=lambda event: event.at)
    begin = number(meta.get("begin_ns", events[0].at if events else 0))
    end = number(meta.get("end_ns", events[-1].at if events else begin))
    if end < begin:
        raise ValueError("snapshot ends before it starts")
    rate = meta.get("sample_rate", 1)
    if type(rate) not in (float, int) or not 0 <= rate <= 1:
        raise ValueError("invalid sample rate")

    tasks, workers = {}, defaultdict(Worker)
    trigger = meta.get("trigger", "manual")
    trigger_at = number(meta.get("trigger_ns", end))
    subject = number(meta.get("subject", 0))
    trigger_task = subject if trigger == "slow_poll" else 0
    count = 0
    max_late = None
    for at, kind, tid, task_id, value, trace, source in events:
        if at < begin or at > end:
            continue
        count += 1
        thread = hex(tid)
        if kind.startswith("task.") and task_id:
            if task_id not in tasks:
                tasks[task_id] = Task(task_id, at)
            tasks[task_id].event(at, kind, thread, value, trace)
        if kind.startswith(("worker.", "io.poll.", "task.poll.")):
            workers[thread].event(at, kind, task_id, value)
        if kind == "timer.fire":
            max_late = max(max_late or 0, value)
        if source == subject and at == trigger_at and task_id:
            if ((trigger == "slow_request"
                 and kind in ("http.request.end", "http.response.end", "service.end"))
                    or (trigger == "late_timer" and kind == "timer.fire")):
                trigger_task = task_id

    # Limit only the embedded task list. Worker totals cover the whole snapshot.
    by_cost = sorted(tasks.values(), key=lambda task: task.observed_end(end) - task.first,
                     reverse=True)
    shown = by_cost[:limit] if limit else by_cost
    focus = tasks.get(trigger_task)
    if focus and focus not in shown:
        shown[-1] = focus
    return dict(trigger=trigger, subject=hex(subject), trigger_task=focus.id if focus else None,
                trigger_duration=number(meta.get("duration_ns", 0)), sample_rate=rate,
                duration=end - begin, events=count,
                expected=number(meta.get("records", count)), dropped=number(meta.get("dropped", 0)),
                overwritten=number(meta.get("overwritten", 0)), max_late=max_late,
                workers=[worker.result(tid, end) for tid, worker in sorted(workers.items())],
                task_count=len(tasks), tasks=[task.result(end) for task in shown])


def render(data):
    # Escape the raw-text script terminator before embedding user-supplied data.
    encoded = json.dumps(data, ensure_ascii=True, separators=(",", ":"), allow_nan=False)
    template = Path(__file__).with_name("report.html").read_text(encoding="utf-8")
    return template.replace("{{DATA}}", encoded.replace("<", "\\u003c"))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("input", type=Path)
    parser.add_argument("-o", "--output", required=True, type=Path)
    parser.add_argument("--limit", type=int, default=4096,
                        help="keep the triggering task and the longest tasks (default 4096, 0 for all)")
    args = parser.parse_args()
    if args.limit < 0:
        parser.error("limit must be nonnegative")
    if args.input.resolve() == args.output.resolve():
        parser.error("choose an output path different from the snapshot")
    try:
        with args.input.open(encoding="utf-8") as stream:
            data = analyze(json.load(stream, object_hook=compact_event), args.limit)
        args.output.write_text(render(data), encoding="utf-8")
    except (OSError, ValueError, TypeError) as error:
        parser.exit(1, f"report.py: {error}\n")


if __name__ == "__main__":
    main()
