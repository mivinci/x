#!/usr/bin/env python3
"""Build an offline trace, task and worker report from XPP Perfetto snapshots."""

import argparse
import json
from collections import defaultdict
from itertools import islice
from pathlib import Path
from typing import NamedTuple

MAX_SEGMENTS = 96
MAX_SPAN_EVENTS = 32
SPAN_ROLES = ("internal", "http.client", "http.server", "grpc.client", "grpc.server", "sql.client")
SPAN_EVENTS = ("io.", "tcp.", "tls.", "http.", "grpc.", "service.", "work.", "sync.", "timer.")
TRIGGER_EVENTS = {
    "slow_poll": ("task.poll.end",),
    "slow_request": ("http.request.end", "http.response.end", "service.end"),
    "late_timer": ("timer.fire",),
}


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
    span: int = 0
    operation: str = ""


def compact_event(entry):
    """Discard the Perfetto envelope as JSON loads, before sorting the snapshot."""
    if not isinstance(entry, dict) or entry.get("cat", "xpp.runtime") != "xpp.runtime":
        return entry
    args = entry.get("args")
    if not isinstance(args, dict) or "kind" not in args or "timestamp_ns" not in args:
        return entry
    if not isinstance(args["kind"], str):
        raise ValueError("invalid runtime event kind")
    operation = args.get("operation", "")
    return Event(number(args["timestamp_ns"]), args["kind"],
                 number(args.get("thread_id", entry.get("tid", 0))),
                 number(args.get("task_id", 0)), number(args.get("value", 0)),
                 number(args.get("trace_id", 0)), number(args.get("subject", 0)),
                 number(args.get("span_id", 0)), operation if isinstance(operation, str) else "")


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


class Span:
    """Collect one local (trace, span) pair, including records preceding its binding."""

    def __init__(self):
        self.trace = None
        self.begin = self.end = None
        self.duplicate = False
        self.tasks = {}
        self.threads = set()
        self.events = []
        self.event_count = 0

    def event(self, event, origin, triggered):
        if event.task:
            self.tasks[event.task] = None
        if event.thread:
            self.threads.add(event.thread)
        if event.kind == "trace.bind":
            # A zero high word may be omitted. Conflicting bindings must never
            # make this local span a bridge between unrelated distributed traces.
            trace = f"{event.subject:016x}{event.value:016x}"
            if not (event.subject or event.value) or self.trace not in (None, trace):
                self.trace = ""
            else:
                self.trace = trace
        elif event.kind == "span.begin":
            self.duplicate |= self.begin is not None
            self.begin = event
        elif event.kind == "span.end":
            self.duplicate |= self.end is not None
            self.end = event
        elif event.kind.startswith(SPAN_EVENTS):
            self.event_count += 1
            if triggered and len(self.events) == MAX_SPAN_EVENTS:
                self.events.pop()
            if len(self.events) < MAX_SPAN_EVENTS:
                self.events.append(dict(offset=event.at - origin, kind=event.kind,
                                        task=hex(event.task) if event.task else None,
                                        thread=hex(event.thread), subject=hex(event.subject),
                                        value=str(event.value)))

    def result(self, process, local, span_id, limit, visible_tasks):
        problems = []
        if not self.trace:
            problems.append("Missing binding" if self.trace is None else "Invalid binding")
        role = parent = status = duration = None
        if self.begin:
            code = self.begin.value
            role = SPAN_ROLES[code] if code < len(SPAN_ROLES) else f"role {code}"
            if self.begin.subject:
                parent = f"{self.begin.subject:016x}"
        else:
            problems.append("Missing begin")
        if self.end:
            status = str(self.end.value)
        else:
            problems.append("Missing end")
        if self.duplicate:
            problems.append("Duplicate boundary")
        elif self.begin and self.end:
            if self.end.at >= self.begin.at:
                duration = self.end.at - self.begin.at
            else:
                problems.append("End before begin")
        tasks = [hex(task) for task in self.tasks]
        if limit and len(tasks) > limit:
            # A marker can refer to a different task than the triggering poll.
            # Keep every link that can still open a retained task.
            tasks.sort(key=lambda task: task not in visible_tasks)
            del tasks[limit:]
        return dict(process=process, local_trace=hex(local), id=f"{span_id:016x}",
                    parent=parent, role=role, operation=self.begin.operation if self.begin else "",
                    status=status, duration=duration, problems=problems,
                    tasks=tasks, task_count=len(self.tasks),
                    threads=[hex(thread) for thread in sorted(self.threads)],
                    events=self.events, event_count=self.event_count)


def span_tree(spans):
    """Order by parentage only. Keep the wire format flat even for very deep traces."""
    by_id = defaultdict(list)
    for index, span in enumerate(spans):
        by_id[span["id"]].append(index)
    parents = [None] * len(spans)
    for index, span in enumerate(spans):
        if not span["parent"]:
            continue
        matches = by_id[span["parent"]]
        if len(matches) == 1:
            parents[index] = matches[0]
        else:
            span["problems"].append("Ambiguous parent" if matches else "Missing parent")

    # Break one edge per cycle, including self-links. Every span remains visible.
    seen = set()
    for index in range(len(spans)):
        path = set()
        while index is not None and index not in seen:
            path.add(index)
            seen.add(index)
            index = parents[index]
        if index in path:
            spans[index]["problems"].append("Parent cycle")
            parents[index] = None

    children = defaultdict(list)
    for index, parent in enumerate(parents):
        children[parent].append(index)
    ordered = []
    stack = [(index, 0) for index in reversed(children[None])]
    while stack:
        index, depth = stack.pop()
        spans[index]["depth"] = depth
        ordered.append(spans[index])
        stack.extend((child, depth + 1) for child in reversed(children[index]))
    return ordered


def analyze_snapshot(payload, limit, process, name, traces):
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
    span_keys = {}
    trigger_event = None
    trigger = meta.get("trigger", "manual")
    if not isinstance(trigger, str):
        raise ValueError("invalid trigger")
    trigger_at = number(meta.get("trigger_ns", end))
    subject = number(meta.get("subject", 0))
    trigger_task = subject if trigger == "slow_poll" else 0
    count = 0
    max_late = None
    for event in events:
        if event.at < begin or event.at > end:
            continue
        at, kind, tid, task_id, value, trace, source, span, _ = event
        count += 1
        thread = hex(tid)
        # Older recordings also carry span IDs but have no lifecycle records.
        if span and kind in ("trace.bind", "span.begin", "span.end"):
            span_keys[trace, span] = None
        if kind.startswith("task.") and task_id:
            if task_id not in tasks:
                tasks[task_id] = Task(task_id, at)
            tasks[task_id].event(at, kind, thread, value, trace)
        if kind.startswith(("worker.", "io.poll.", "task.poll.")):
            workers[thread].event(at, kind, task_id, value)
        if kind == "timer.fire":
            max_late = max(max_late or 0, value)
        if at == trigger_at and kind in TRIGGER_EVENTS.get(trigger, ()):
            if (task_id if trigger == "slow_poll" else source) == subject:
                trigger_task = task_id
                trigger_event = event

    # Limits apply per input. Worker totals cover the whole snapshot.
    by_cost = sorted(tasks.values(), key=lambda task: task.observed_end(end) - task.first,
                     reverse=True)
    shown = by_cost[:limit] if limit else by_cost
    focus = tasks.get(trigger_task)
    if focus and focus not in shown:
        shown[-1] = focus
    data = dict(trigger=trigger, subject=hex(subject), trigger_task=focus.id if focus else None,
                trigger_duration=number(meta.get("duration_ns", 0)), sample_rate=rate,
                duration=end - begin, events=count,
                expected=number(meta.get("records", count)), dropped=number(meta.get("dropped", 0)),
                overwritten=number(meta.get("overwritten", 0)), max_late=max_late,
                workers=[worker.result(tid, end) for tid, worker in sorted(workers.items())],
                task_count=len(tasks), tasks=[task.result(end) for task in shown])
    for field in ("service", "instance"):
        if isinstance(meta.get(field), str) and meta[field]:
            data[field] = meta[field]
    if name and "instance" not in data:
        data["instance"] = f"{name} #{process + 1}"
    if span_keys:
        trigger_span = (trigger_event.trace, trigger_event.span) if trigger_event else None
        keys = list(islice(span_keys, limit or None))
        if trigger_span in span_keys and trigger_span not in keys:
            keys[-1] = trigger_span
        spans = {key: Span() for key in keys}
        for event in events:
            if event.span and begin <= event.at <= end:
                span = spans.get((event.trace, event.span))
                if span:
                    span.event(event, begin, event is trigger_event)
        visible_tasks = {task.id for task in shown}
        for (local, span_id), span in spans.items():
            # Unbound records are local even if another input has identical IDs.
            key = span.trace or (process, local)
            result = span.result(process, local, span_id, limit, visible_tasks)
            if (local, span_id) == trigger_span:
                result["triggered"] = True
            traces[key].append(result)
        data.update(span_count=len(span_keys), shown_spans=len(spans))
    return data


def analyze_many(snapshots, limit=4096):
    """Analyze (input name, payload) pairs, retaining only summaries between inputs."""
    processes = []
    traces = defaultdict(list)
    for name, payload in snapshots:
        processes.append(analyze_snapshot(payload, limit, len(processes), name, traces))
        del payload
    if not processes:
        raise ValueError("expected at least one snapshot")
    data = processes[0] if len(processes) == 1 else dict(processes=processes)
    if traces:
        data["traces"] = [dict(id=key if isinstance(key, str) else None, spans=span_tree(spans))
                          for key, spans in traces.items()]
    return data


def analyze(payload, limit=4096):
    return analyze_many([("", payload)], limit)


def render(data):
    # Escape the raw-text script terminator before embedding user-supplied data.
    encoded = json.dumps(data, ensure_ascii=True, separators=(",", ":"), allow_nan=False)
    template = Path(__file__).with_name("report.html").read_text(encoding="utf-8")
    return template.replace("{{DATA}}", encoded.replace("<", "\\u003c"))


def load_snapshots(paths):
    for path in paths:
        with path.open(encoding="utf-8") as stream:
            yield path.name, json.load(stream, object_hook=compact_event)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("input", type=Path, nargs="+")
    parser.add_argument("-o", "--output", required=True, type=Path)
    parser.add_argument("--limit", type=int, default=4096,
                        help="maximum tasks and spans per snapshot, keeping the trigger "
                             "and longest tasks (default 4096, 0 for all)")
    args = parser.parse_args()
    if args.limit < 0:
        parser.error("limit must be nonnegative")
    try:
        if args.output.exists() and any(args.output.samefile(path) for path in args.input):
            parser.error("choose an output path different from the snapshot")
        data = analyze_many(load_snapshots(args.input), args.limit)
        args.output.write_text(render(data), encoding="utf-8")
    except (OSError, ValueError, TypeError) as error:
        parser.exit(1, f"report.py: {error}\n")


if __name__ == "__main__":
    main()
