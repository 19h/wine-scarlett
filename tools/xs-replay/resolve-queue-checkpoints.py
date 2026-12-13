#!/usr/bin/env python3
"""Join NV list boundaries with physical queue submission attempts from one process."""
import argparse
import collections
import json
import re

EVENT = re.compile(r"\b(QUEUE_REPORT|QUEUE_WINDOW|QUEUE_HISTORY|CHECKPOINT) (.*)")
FIELD = re.compile(r"(\w+)=([\w-]+)")


def read_reports(lines):
    reports = {}
    queues = collections.defaultdict(lambda: {"entries": {}, "markers": []})
    for line in lines:
        match = EVENT.search(line)
        if not match:
            continue
        kind, payload = match.groups()
        data = dict(FIELD.findall(payload))
        if "report" not in data:
            continue
        report = int(data["report"])
        if kind == "QUEUE_REPORT":
            if report in reports:
                raise ValueError("Repeated report ID. Supply a log from one process.")
            reports[report] = data
            continue
        queue = queues[report, data["queue"]]
        if kind == "QUEUE_WINDOW":
            queue["first"], queue["count"] = int(data["first"]), int(data["count"])
        elif kind == "CHECKPOINT":
            queue["markers"].append((data["stage"], int(data["marker"], 0)))
        else:
            pos = int(data["pos"])
            queue["entries"][pos] = dict(pos=pos, batch=int(data["batch"]), index=data["index"],
                                         host_list=data["list"], begin=int(data["begin"], 0))
    return reports, queues


def resolve(lines):
    reports, queues = read_reports(lines)
    for number, report in sorted(reports.items()):
        if report["mode"] != "list":
            continue
        reason = "loss" if report["reason"] == "-4" else "timeout"
        base = dict(report=number, device=report["device"], reason=reason)
        names = sorted(name for serial, name in queues if serial == number)
        if not names:
            yield dict(base, status="missing history")
        for name in names:
            queue = queues[number, name]
            entries = queue["entries"]
            first, count = queue.get("first"), queue.get("count")
            complete = first is not None and len(entries) == count and all(
                    first <= pos < first + count for pos in entries)
            context = dict(base, queue=name, window_complete=complete, evicted=first,
                           retained=len(entries), last_attempt=entries.get(max(entries, default=-1)))
            if not queue["markers"]:
                yield dict(context, status="CPU history only" if reason == "timeout" else "no marker")
            for stage, marker in queue["markers"]:
                matches = sorted(pos for pos, entry in entries.items()
                                 if marker and entry["begin"] == marker & ~1)
                result = dict(context, stage=stage, marker=hex(marker), candidates=len(matches))
                if not matches:
                    yield dict(result, status="unresolved")
                    continue
                result.update(boundary="end" if marker & 1 else "begin",
                              earliest=entries[matches[0]], latest=entries[matches[-1]])
                if len(matches) > 1:
                    yield dict(result, status="ambiguous replay")
                else:
                    pos = matches[0]
                    yield dict(result, status="one retained match", previous=entries.get(pos - 1),
                               following=entries.get(pos + 1))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log")
    args = parser.parse_args()
    with open(args.log, errors="replace") as stream:
        results = list(resolve(stream))
    if not results:
        parser.error("No list reports. Use VKD3D_QUEUE_CHECKPOINTS=1 without XS_CHECKPOINTS.")
    for result in results:
        print(json.dumps(result))
