#!/usr/bin/env python3
# Copyright 2026 The libx++ Authors. All rights reserved.
# Use of this source code is governed by a MIT license that can be
# found in the LICENSE file.

"""Measure task handoffs in a full HTTP server Flight Recorder snapshot."""

import argparse
import json
import sys
from collections import Counter
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tools" / "flight-recorder"))
from report import compact_event


def analyze(path):
    with path.open() as source:
        data = json.load(source, object_hook=compact_event)
    meta = data["flightRecorder"]
    events = data["traceEvents"]
    if (len(events) != meta["records"] or meta["overwritten"] or meta["dropped"]
            or meta["sample_rate"] != 1):
        raise ValueError("handoff counts require an unsampled, complete recording")
    events.sort(key=lambda event: event.at)
    starts = [event for event in events if event.kind == "http.response.begin"]
    ends = [event for event in events if event.kind == "http.response.end"]
    opened = Counter((e.subject, e.thread) for e in starts)
    closed = Counter((e.subject, e.thread) for e in ends)
    if not starts or opened != closed or any(n != 1 for n in opened.values()):
        raise ValueError("HTTP responses must begin and end once on their owner thread")
    # Exclude worker startup and final shutdown. Count the last enqueue of
    # each task before a poll once, even if the task was stolen repeatedly.
    pending = {}
    transfers = 0
    polls = 0
    active = Counter()
    peaks = Counter()
    queue = Counter()
    for event in events:
        if not starts[0].at <= event.at <= ends[-1].at:
            continue
        if event.kind == "task.enqueue":
            pending[event.subject] = event.thread
        elif event.kind == "task.poll.begin":
            enqueue_thread = pending.pop(event.subject, None)
            if enqueue_thread is not None:
                polls += 1
                transfers += enqueue_thread != event.thread
        elif event.kind == "http.response.begin":
            active[event.thread] += 1
            peaks[event.thread] = max(peaks[event.thread], active[event.thread])
        elif event.kind == "http.response.end":
            active[event.thread] -= 1
        elif event.kind == "worker.queue":
            queue[event.subject] = max(queue[event.subject], event.value)
    return dict(Responses=len(starts), Handoffs=transfers, HandoffsPerRequest=transfers / len(starts),
                MatchedEnqueues=polls, ResponseWorkers=len(peaks), PeakRequests=max(peaks.values()),
                PeakLocalQueue=max(queue.values(), default=None),
                ResponsesByThread=Counter(e.thread for e in starts),
                PeakRequestsByThread=peaks, PeakLocalQueueByThread=queue)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("snapshot", type=Path)
    print(json.dumps(analyze(parser.parse_args().snapshot)))
