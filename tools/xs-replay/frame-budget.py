#!/usr/bin/env python3
"""Measure a contiguous interval of single-frame FRAME_T records without trimming stalls."""
import argparse
import json
import re
from math import ceil

FRAME = re.compile(rb"\bFRAME_T f=(\d+) frames=(\d+) in3d=(\d+) wall=(\d+\.\d)ms\b")
CONTINUATION = re.compile(rb"\bFRAME_T2 f=(\d+)\b")
CLOCK = re.compile(rb" qpc=(\d+)\.\.(\d+)@(\d+)\b")
ZONE = re.compile(rb"\bCPUZONE (\w+) (\d+) (\d+)\b")
UPLOAD = re.compile(rb" (uploads|up_collect|up_lock|up_heaps|up_fullscan|up_ww|up_tex|up_tex_gpu"
                    rb"|ww_query|ww_buffer|ww_desc|devlock_wait|pso_wait|pso_compile)=(\d+\.\d+)\((\d+)\)")
VOLUME = re.compile(rb" upload=(\d+\.\d+)MiB\(tex (\d+\.\d+)\)")


def read(lines, first, last, zone, uploads=None):
    records, spans = [], []
    continued = set()
    expected = first
    for line in lines:
        if zone and b"CPUZONE " in line:
            for name, start, end in ZONE.findall(line):
                if name == zone:
                    a, b = int(start), int(end)
                    if b < a:
                        raise ValueError("Reversed CPU zone")
                    spans.append((a, b))
        if uploads is not None and b"FRAME_T2 " in line:
            more = CONTINUATION.search(line)
            if more and first <= int(more[1]) <= last:
                index = int(more[1]) - first
                if index >= len(uploads) or index in continued:
                    raise ValueError(f"Unexpected FRAME_T2 record at {first + index}")
                continued.add(index)
                uploads[index] = uploads[index].rstrip() + line[more.end():].rstrip()
        if b"FRAME_T " not in line:
            continue
        match = FRAME.search(line)
        if not match:
            raise ValueError("Malformed FRAME_T record")
        frame, count, world = map(int, match.groups()[:3])
        if not first <= frame <= last:
            continue
        if frame != expected or count != 1 or world != 2:
            raise ValueError(f"Expected single world frame {expected}, got {match[0].decode()}")
        expected += 1
        if uploads is not None:
            uploads.append(line[match.end():])
        tenths = int(match[4].replace(b".", b""))
        clock = CLOCK.match(line, match.end())
        if clock:
            a, b, hz = map(int, clock.groups())
            if not hz or b <= a or abs((b - a) * 10000 - tenths * hz) * 2 > hz:
                raise ValueError(f"Invalid frame clock or wall time at {frame}")
            if records and (records[-1][1] != a or records[-1][2] != hz):
                raise ValueError(f"Discontinuous frame clock at {frame}")
            records.append((a, b, hz))
        else:
            if b"qpc=" in line or (records and records[-1][2] is not None):
                raise ValueError(f"Missing or malformed frame clock at {frame}")
            records.append((0, tenths, None))
    if expected != last + 1:
        raise ValueError(f"Incomplete interval, expected frame {expected}")
    if zone and (not spans or records[0][2] is None):
        raise ValueError("Zone analysis needs XS_FRAME_CLOCK and matching CPUZONE records")
    if uploads is not None:
        for i, line in enumerate(uploads):
            phases = {name.decode(): (float(ms), int(calls)) for name, ms, calls in UPLOAD.findall(line)}
            volume = VOLUME.search(line)
            uploads[i] = phases, tuple(map(float, volume.groups())) if volume else None
    return records, spans


def overlap(records, spans):
    """Clip the union of the selected zones to each half-open frame interval."""
    merged = []
    for a, b in sorted(spans):
        if merged and a <= merged[-1][1]:
            merged[-1] = merged[-1][0], max(b, merged[-1][1])
        else:
            merged.append((a, b))
    result = []
    index = 0
    for start, end, _ in records:
        ticks = 0
        while index < len(merged) and merged[index][0] < end:
            a, b = merged[index]
            ticks += max(0, min(b, end) - max(a, start))
            if b > end:
                break
            index += 1
        result.append(ticks)
    return result


def upload_summary(uploads, indices, names):
    """FRAME_T omits unused counters. Nested phases and worker times are not additive."""
    n = len(indices)
    phases = {}
    for name in names:
        times, calls = zip(*(uploads[i][0].get(name, (0.0, 0)) for i in indices))
        phases[name] = {"mean_ms": round(sum(times) / n, 3), "p95_ms": sorted(times)[ceil(.95 * n) - 1],
                        "mean_calls": round(sum(calls) / n, 3)}
    result = {"count": n, "phases": phases}
    sizes = [uploads[i][1] for i in indices if uploads[i][1] is not None]
    if len(sizes) == n:
        result["mean_mib"] = round(sum(s[0] for s in sizes) / n, 3)
        result["mean_texture_mib"] = round(sum(s[1] for s in sizes) / n, 3)
    return result


def summarize(records, spans, first, fps, zone, uploads=None, queue=None, list_misses=False):
    hz = records[0][2]
    rate = hz or 10000
    ticks = [b - a for a, b, _ in records]
    n = len(ticks)
    if n < fps or not sum(ticks):
        raise ValueError("Need at least one target-sized window and positive elapsed time")

    # Legacy logs round every interval to 0.1 ms. Charge half a unit of
    # uncertainty per frame, even when comparing a whole window.
    def classify(samples, width):
        limit = 2 * width * rate
        error = 0 if hz else width * fps
        late = sum(2 * t * fps - error > limit for t in samples)
        uncertain = sum(2 * t * fps - error <= limit < 2 * t * fps + error for t in samples)
        return {"count": len(samples), "over_budget": late, "ambiguous": uncertain}

    def ms(t):
        return round(t * 1000 / rate, 4)

    rolling = [sum(ticks[:fps])]
    for i in range(fps, n):
        rolling.append(rolling[-1] + ticks[i] - ticks[i - fps])
    slow = sorted(range(n), key=ticks.__getitem__, reverse=True)
    tail = slow[:ceil(n / 100)]
    worst = rolling.index(max(rolling))
    result = {
        "first": first, "last": first + n - 1, "target_fps": fps,
        "clock": "qpc" if hz else "rounded_ms",
        "mean_fps": round(n * rate / sum(ticks), 3),
        "frames": classify(ticks, 1),
        "windows": classify(rolling, fps),
        "worst_window": {"first": first + worst, "last": first + worst + fps - 1,
                         "ms": ms(rolling[worst])},
        "slowest_frames": [{"frame": first + i, "ms": ms(ticks[i])} for i in slow[:5]],
        "slowest_percent": {"count": len(tail), "mean_ms": ms(sum(ticks[i] for i in tail) / len(tail))},
    }
    misses = None
    if list_misses:
        if not hz:
            raise ValueError("--misses requires XS_FRAME_CLOCK=1 for exact deadlines")
        misses = {}
        for i, t in enumerate(ticks):
            if t * fps <= rate:
                continue
            row = {"frame": first + i, "ticks": t, "ms": ms(t), "excess_ms": ms((t * fps - rate) / fps)}
            if uploads is not None:
                row["counters_ms"] = {name: v[0] for name, v in uploads[i][0].items()}
            misses[i] = row
        result["misses"] = list(misses.values())
        result["ticks_per_second"] = rate
        result["minimum_fps"] = round(rate / max(ticks), 6)
    if queue is not None:
        result["queue_overlap"] = queue.report(records, fps, overlap, {
            "all": range(n), "slowest_percent": tail, "worst_window": range(worst, worst + fps)}, misses)
    if zone:
        covered = overlap(records, spans)
        result["zone"] = {"name": zone.decode(), "total_ms": ms(sum(covered)),
                          "frames_touched": sum(t > 0 for t in covered),
                          "slowest_percent_touched": sum(covered[i] > 0 for i in tail)}
    if uploads is not None:
        names = sorted({key for counters, _ in uploads for key in counters})
        if len(uploads) != n or "uploads" not in names:
            raise ValueError("Upload analysis needs FRAME_T upload counters in the selected interval")
        result["uploads"] = {
            "all": upload_summary(uploads, range(n), names),
            "slowest_percent": upload_summary(uploads, tail, names),
            "worst_window": upload_summary(uploads, range(worst, worst + fps), names),
        }
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=argparse.FileType("rb"))
    parser.add_argument("--frames", type=int, nargs=2, required=True, metavar=("FIRST", "LAST"))
    parser.add_argument("--fps", type=int, default=30)
    parser.add_argument("--zone", help="Intersect CPUZONE NAME START END records in the same QPC domain")
    parser.add_argument("--uploads", action="store_true", help="Report nested upload counters by wall-time cohort")
    parser.add_argument("--queue-overlap", action="store_true",
                        help="Intersect upload zones with calibrated VKCAL/VKSPAN queue coverage")
    parser.add_argument("--misses", action="store_true", help="List every late QPC frame with optional counters and queue spans")
    parser.add_argument("--check", action="store_true", help="Exit 1 on any missed or ambiguous deadline")
    args = parser.parse_args()
    first, last = args.frames
    if first < 0 or first > last or args.fps < 1:
        parser.error("Expected an inclusive frame range and a positive integer frame rate")
    zone = args.zone.encode() if args.zone else None
    try:
        uploads = [] if args.uploads else None
        queue = None
        lines = args.log
        if args.queue_overlap:
            from queue_intervals import QueueTrace
            queue = QueueTrace()
            lines = queue.observe(lines)
        records, spans = read(lines, first, last, zone, uploads)
        result = summarize(records, spans, first, args.fps, zone, uploads, queue, args.misses)
    except ValueError as error:
        parser.error(str(error))
    print(json.dumps(result, indent=2))
    if args.check and (result["frames"]["over_budget"] or result["frames"]["ambiguous"]):
        raise SystemExit(1)


if __name__ == "__main__":
    main()
