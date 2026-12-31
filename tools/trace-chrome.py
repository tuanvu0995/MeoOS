#!/usr/bin/env python3
"""/proc/trace of a TRACE=1 build (include/schedstat.h) as a Chrome trace, for chrome://tracing or ui.perfetto.dev.
    tools/trace-chrome.py <proc-trace.txt> [out.json]
One track per core shows which task ran; wake-ups, presents, frame answers and input are instants, and the display
server's frames are slices of a track of their own."""
import json
import sys

KINDS = {1: "switch", 2: "wake", 3: "compose", 4: "present", 5: "frame", 6: "input"}


def convert(lines):
    names, events, running, compose = {}, [], {}, None
    for line in lines:
        f = line.split()
        if not f or f[0] == "#":
            continue
        if f[0] == "task" and len(f) >= 3:
            names[int(f[1])] = f[2]
            continue
        if len(f) != 5 or not f[0].isdigit():
            continue
        us, cpu, kind, a, b = (int(x) for x in f)
        name = lambda t: "%s (%d)" % (names.get(t, "task"), t)
        if kind == 1:
            if cpu in running:
                start, task = running[cpu]
                events.append({"name": name(task), "ph": "X", "ts": start, "dur": us - start, "pid": 1, "tid": cpu})
            running[cpu] = (us, a)
        elif kind == 2:
            events.append({"name": "wake " + name(a), "ph": "i", "s": "t", "ts": us, "pid": 1, "tid": cpu,
                           "args": {"by": name(b)}})
        elif kind == 3:
            if a:
                compose = us
            elif compose is not None:
                events.append({"name": "frame", "ph": "X", "ts": compose, "dur": us - compose, "pid": 2, "tid": 0,
                               "args": {"area": b}})
                compose = None
        else:
            events.append({"name": "%s %d" % (KINDS.get(kind, "event"), a), "ph": "i", "s": "t", "ts": us,
                           "pid": 2, "tid": kind, "args": {"b": b}})
    meta = [{"name": "process_name", "ph": "M", "pid": 1, "args": {"name": "cores"}},
            {"name": "process_name", "ph": "M", "pid": 2, "args": {"name": "display"}}]
    meta += [{"name": "thread_name", "ph": "M", "pid": 1, "tid": c, "args": {"name": "cpu%d" % c}} for c in running]
    return json.dumps({"traceEvents": meta + events, "displayTimeUnit": "ms"})


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    with open(sys.argv[1]) as f:
        text = convert(f.read().splitlines())
    if len(sys.argv) > 2:
        with open(sys.argv[2], "w") as f:
            f.write(text)
    else:
        print(text)


if __name__ == "__main__":
    main()
