#!/usr/bin/env python3
"""Compare Wine frame intervals, Wayland attachments and compositor feedback during DLSS-G."""
import argparse
from collections import Counter, defaultdict
import json
from pathlib import Path
import re


ATTACH = re.compile(r"\[(\d+):(\d+):([\d.]+)\].*?-> wl_surface#(\d+)\.attach\(wl_buffer#")
REQUEST = re.compile(r"wp_presentation#\d+\.feedback\(wl_surface#(\d+), new id wp_presentation_feedback#(\d+)")
ANSWER = re.compile(r"wp_presentation_feedback#(\d+)\.(presented|discarded)\(([^)]*)\)")
FRAME = re.compile(r"FRAME_T f=\d+ frames=1 in3d=2 wall=([\d.]+)ms")


def intervals(samples):
    values = sorted(samples)
    if not values:
        return None
    return dict(intervals=len(values), fps=round(1000 * len(values) / sum(values), 2) if sum(values) else None,
                under_5ms=sum(v < 5 for v in values), over_30ms=sum(v > 30 for v in values),
                **{f"p{p}_ms": round(values[(len(values) - 1) * p // 100], 3) for p in (10, 50, 90, 99)})


def analyze(lines):
    last, pending = {}, {}
    deltas = defaultdict(list)
    windows, band = defaultdict(list), defaultdict(list)
    counts, discarded, errors = Counter(), Counter(), Counter()
    enabled = False
    segment = 0

    def observe(kind, surface, timestamp):
        key = kind, surface
        if key in last and timestamp >= last[key]:
            delta = (timestamp - last[key]) * 1000
            deltas[key].append(delta)
            # Classify whole runs of intervals. Filtering individual deltas
            # by FPS would discard precisely the bursts we want to measure.
            window = windows[key]
            window.append(delta)
            if len(window) == 50:
                if 50000 / 55 <= sum(window) <= 50000 / 45:
                    band[key].extend(window)
                window.clear()
        else:
            windows[key].clear()
        last[key] = timestamp

    for line in lines:
        if match := re.search(r"\b(NvAPI_\w+)\(.*?failed error (-?\d+)", line):
            errors[f"{match[1]}={match[2]}"] += 1
        if match := re.search(r"slDLSSGSetOptions\(mode=(ON|OFF).*?-> 0\b", line):
            if enabled != (match[1] == "ON"):
                segment += 1
                last.clear()
                pending.clear()
                enabled = not enabled
        if not enabled:
            continue
        if match := FRAME.search(line):
            deltas["render"].append(float(match[1]))
        elif match := ATTACH.search(line):
            counts[match[4]] += 1
            observe("attach", match[4], int(match[1]) * 3600 + int(match[2]) * 60 + float(match[3]))
        elif match := REQUEST.search(line):
            pending[match[2]] = match[1]
        elif match := ANSWER.search(line):
            surface = pending.pop(match[1], None)
            if surface is None:
                continue
            if match[2] == "discarded":
                discarded[surface] += 1
            elif stamp := re.match(r"(\d+),\s*(\d+),\s*(\d+),", match[3]):
                observe("shown", surface, (int(stamp[1]) << 32) + int(stamp[2]) + int(stamp[3]) * 1e-9)

    surface = counts.most_common(1)[0][0] if counts else None
    shown = intervals(deltas["shown", surface])
    return dict(fg_periods=(segment + 1) // 2, surface=surface, rendered=intervals(deltas["render"]),
                attached=intervals(deltas["attach", surface]), displayed=shown,
                attached_45_55=intervals(band["attach", surface]),
                displayed_45_55=intervals(band["shown", surface]),
                discarded=discarded[surface] if shown or discarded[surface] else None, nvapi_errors=errors)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("logs", nargs="+", type=Path)
    for log in parser.parse_args().logs:
        with log.open(errors="replace") as stream:
            print(json.dumps(dict(log=str(log), **analyze(stream))))
