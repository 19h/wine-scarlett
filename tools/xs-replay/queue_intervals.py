"""Place measured queue submissions and upload intervals on the frame clock."""
from bisect import bisect_right
from collections import defaultdict
from math import ceil, isfinite
import re

CAL = re.compile(rb"VKCAL q=([\da-fA-F]+) clock=\d+ cpu=(\d+) freq=(\d+) gpu=(\d+) ns=([\d.]+) err=(\d+) ticks=(\d+)")
SPAN = re.compile(rb"VKSPAN q=([\da-fA-F]+) seq=(\d+) cpu=(\d+) begin=(\d+) end=(\d+) n=(\d+) wait=\d+ signal=\d+"
                  rb"(?: up=(\d+) prefix=(\d+) extra=(\d+))?")
ZONE = re.compile(rb"\bCPUZONE XS_FT_(\w+) (\d+) (\d+)\b")
WINE = re.compile(rb"(\d+)\.\d{3}:[\da-fA-F]+:(?:warn|fixme|trace|err):")
OTHER = re.compile(rb"vkd3d:[\da-fA-F]+:(?:warn|fixme|trace|err):vkd3d:|WAIT_EDGE "
                   rb"|Warning: program compiled against libxml \d+ using older \d+\r?$")
PHASES = (b"UP_COLLECT", b"UP_LOCK", b"UP_HEAPS", b"UP_FULLSCAN", b"WW_QUERY", b"WW_BUFFER", b"WW_DESC", b"UP_TEX")


def merged(spans):
    result = []
    for a, b in sorted(spans):
        if result and result[-1][1] >= a:
            result[-1] = result[-1][0], max(result[-1][1], b)
        else:
            result.append((a, b))
    return result


def intersection(left, right):
    """Intersect two sorted unions without counting concurrent queues twice."""
    i = j = 0
    while i < len(left) and j < len(right):
        a, b = left[i]
        c, d = right[j]
        if max(a, c) < min(b, d):
            yield max(a, c), min(b, d)
        if b <= d:
            i += 1
        else:
            j += 1


class QueueTrace:
    def __init__(self):
        self.clocks = defaultdict(list)
        self.submissions = defaultdict(list)
        self.zones = defaultdict(list)
        self.rejoined = 0
        self.tagged = None

    def observe(self, lines):
        """Keep Wine lines intact for FRAME_T, even when they interrupt a Vulkan record."""
        pending = b""
        second = None
        for line in lines:
            yield line
            if b"CPUZONE XS_FT_" in line:
                match = ZONE.search(line)
                if not match or int(match[2]) > int(match[3]):
                    raise ValueError("Malformed upload timeline")
                if match[1] in PHASES or match[1] == b"UPLOADS":
                    self.zones[match[1]].append((int(match[2]), int(match[3])))

            # Older diagnostic builds used buffered stderr for Vulkan records.
            # A Wine line can start in a number or even in the middle of VKSPAN.
            if not pending and not line.startswith(b"V"):
                match = WINE.match(line)
                if match:
                    second = int(match[1])
                if b"VKSPAN " in line or b"VKCAL " in line or b"VKSPAN_SKIP " in line:
                    raise ValueError("Unexpected prefix on queue record")
                continue
            row = pending + line
            match = WINE.search(row)
            if match:
                digits = match[1]
                if second is None:
                    raise ValueError("No reference for an interrupted queue timestamp")
                candidates = [str(i).encode() for i in range(max(0, second - 1), second + 2)]
                suffix = [s for s in candidates if digits.endswith(s)]
                if len(suffix) != 1:
                    raise ValueError("Ambiguous interruption in a queue record")
                second = int(suffix[0])
                pending = row[:match.end(1) - len(suffix[0])]
            elif (match := OTHER.search(row)):
                pending = row[:match.start()]
            else:
                if pending:
                    self.rejoined += 1
                pending = b""
                self.add(row.rstrip())
            if pending and not (b"VKSPAN".startswith(pending) or b"VKCAL".startswith(pending)
                                or pending.startswith((b"VKSPAN", b"VKCAL"))):
                pending = b""
            if len(pending) > 512:
                raise ValueError("Unterminated queue record")
        if pending:
            raise ValueError("Truncated queue record")

    def add(self, row):
        if row.startswith(b"VKSPAN_SKIP"):
            raise ValueError("Missing GPU timing slot")
        if (m := CAL.fullmatch(row)):
            self.clocks[m[1]].append((int(m[2]), int(m[3]), int(m[4]), float(m[5]), int(m[6]), int(m[7])))
        elif (m := SPAN.fullmatch(row)):
            tagged = m[7] is not None
            if self.tagged is not None and tagged != self.tagged:
                raise ValueError("Inconsistent upload marker coverage")
            self.tagged = tagged
            seq, sent, begin, end, count = map(int, m.groups()[1:6])
            boundary = None
            if tagged:
                up, prefix, extra = map(int, m.groups()[6:])
                if extra or prefix > count or (not prefix and up) or (prefix and not begin <= up <= end):
                    raise ValueError("Invalid or noncontiguous upload prefix")
                if prefix and prefix == count and up != end:
                    raise ValueError("Incomplete upload-only interval")
                boundary = up if prefix else begin
            self.submissions[m[1]].append((seq, sent, begin, end, boundary))
        elif row.startswith((b"VKSPAN", b"VKCAL")):
            raise ValueError("Malformed queue record")

    def intervals(self, records, misses=None):
        first, last, hz = records[0][0], records[-1][1], records[0][2]
        if not hz or not self.submissions or self.submissions.keys() != self.clocks.keys():
            raise ValueError("Queue overlap needs FRAME_T QPC, VKCAL and VKSPAN for each queue")
        timed, pending = [], []
        self.prefixes, self.bodies = [], []
        ends = [r[1] for r in records] if misses is not None else None
        self.max_bracket = self.max_early = self.max_drift = 0
        for queue, rows in self.submissions.items():
            anchors = self.clocks[queue]
            cpu, rate, gpu, ns, error, width = zip(*anchors)
            if len(cpu) < 2 or set(rate) != {hz} or len(set(ns)) != 1 or not isfinite(ns[0]) or ns[0] <= 0:
                raise ValueError("Missing calibration pair or inconsistent clock rates")
            if any(a >= b for clock in (cpu, gpu) for a, b in zip(clock, clock[1:])):
                raise ValueError("Nonmonotonic clock calibration")
            uncertainty = [w * 5e5 / hz + e / 1000 for w, e in zip(width, error)]
            self.max_bracket = max(self.max_bracket, max(uncertainty))
            for i in range(len(cpu) - 1):
                expected_us = (gpu[i + 1] - gpu[i]) * ns[0] / 1000
                measured_us = (cpu[i + 1] - cpu[i]) * 1e6 / hz
                self.max_drift = max(self.max_drift, abs(measured_us - expected_us))

            def convert(t):
                # The absolute device epoch can exceed 2**60. Interpolate only
                # integer differences, rounding to the nearest frame clock tick.
                if t < gpu[0] or t > gpu[-1]:
                    raise ValueError("Uncalibrated GPU timestamp")
                i = min(len(cpu) - 2, bisect_right(gpu, t) - 1)
                dt = gpu[i + 1] - gpu[i]
                value = cpu[i] + ((t - gpu[i]) * (cpu[i + 1] - cpu[i]) + dt // 2) // dt
                return value, max(uncertainty[i:i + 2])

            # Results arrive on slot reuse. The last logged enqueue on *each*
            # queue must cover the last requested frame, even on quiet queues.
            if rows[-1][1] < last:
                raise ValueError("Frame range extends into the unreported queue tail")
            previous = cpu[0]
            for expected, (seq, sent, begin, end, boundary) in enumerate(rows, 1):
                if seq != expected or sent < previous or end < begin:
                    raise ValueError("Missing, reversed or out-of-order queue record")
                previous = sent
                if sent >= last:
                    continue
                b, _ = convert(end)
                if b <= first:
                    continue
                a, bracket = convert(begin)
                if sent - a > ceil(bracket * hz / 1e6):
                    raise ValueError("GPU start precedes enqueue outside the calibration bracket")
                self.max_early = max(self.max_early, sent - a)
                if b > a:
                    timed.append((a, b))
                    if misses is not None:
                        i = bisect_right(ends, a)
                        while i < len(records) and records[i][0] < b:
                            if i in misses:
                                duration = min(b, ends[i]) - max(a, records[i][0])
                                spans = misses[i].setdefault("submissions", [])
                                spans.append({"queue": queue.decode(), "sequence": seq,
                                              "overlap_ms": round(duration * 1000 / hz, 4)})
                            i += 1
                    if boundary is not None:
                        mid = a if boundary == begin else b if boundary == end else convert(boundary)[0]
                        if mid > a:
                            self.prefixes.append((a, mid))
                        if mid < b:
                            self.bodies.append((mid, b))
                if b > min(a, sent):
                    pending.append((min(a, sent), b))
        if min(rows[0][1] for rows in self.submissions.values()) > first:
            raise ValueError("Incomplete queue coverage")
        return merged(timed), merged(pending)

    def report(self, records, fps, overlap, cohorts, misses=None):
        timed, pending = self.intervals(records, misses)
        begin, end, rate = records[0][0], records[-1][1], records[0][2]
        uploads = list(intersection([(begin, end)], merged(self.zones[b"UPLOADS"])))
        if not uploads:
            raise ValueError("Queue overlap needs XS_FT_UPLOADS zones in the selected frames")
        gaps = []
        cursor = begin
        for start, stop in pending:
            if cursor < start:
                gaps.append((cursor, start))
            cursor = max(cursor, stop)
        if cursor < end:
            gaps.append((cursor, end))
        exposed = list(intersection(gaps, uploads))
        zones = {name.decode().lower(): merged(self.zones[name]) for name in PHASES if self.zones[name]}
        phases = {name: overlap(records, intersection(exposed, spans)) for name, spans in zones.items()}
        labelled = merged(span for spans in zones.values() for span in spans)
        classified = overlap(records, intersection(exposed, labelled))
        gpu = overlap(records, timed)
        submitted = overlap(records, pending)
        upload_time = overlap(records, uploads)
        uncovered = overlap(records, exposed)
        wall = [b - a for a, b, _ in records]
        # Keep the fractional frame budget exact until after the per-frame cap.
        excess = [max(0, ticks * fps - rate) for ticks in wall]
        unclassified = [u - c for u, c in zip(uncovered, classified)]
        waiting = [s - g for s, g in zip(submitted, gpu)]
        other = [w - s - u for w, s, u in zip(wall, submitted, uncovered)]
        if self.tagged:
            prefix = overlap(records, self.prefixes)
            body = overlap(records, self.bodies)
            # Another queue may be executing ordinary command lists while
            # this one uploads. Only remove time outside the union of bodies.
            exclusive = [g - b for g, b in zip(gpu, body)]
            combined = [u + e for u, e in zip(uncovered, exclusive)]

        if misses is not None:
            for i, row in misses.items():
                for name, values in (("timed", gpu), ("pending_only", waiting),
                                     ("uncovered_upload", uncovered), ("uncovered_other", other)):
                    row[name + "_ms"] = round(values[i] * 1000 / rate, 4)

        def summary(indices):
            def mean(values):
                return round(sum(values[i] for i in indices) * 1000 / (rate * len(indices)), 4)

            def excess_ms(values):
                # Reducing a phase in a fast frame cannot recover a missed
                # deadline in another. Phases can overlap, so test each alone.
                total = sum(min(excess[i], values[i] * fps) for i in indices)
                return round(total * 1000 / (rate * fps), 4)

            limits = {name: excess_ms(values) for name, values in phases.items()}
            limits["unclassified"] = excess_ms(unclassified)
            deadline = {"total": excess_ms(wall), "uncovered_upload": excess_ms(uncovered),
                        "uncovered_phases": dict(sorted(limits.items(), key=lambda item: -item[1]))}
            result = {"count": len(indices), "timed_ms": mean(gpu), "deadline_excess_ms": deadline,
                      "pending_only_ms": mean(waiting), "upload_zone_ms": mean(upload_time),
                      "uncovered_upload_ms": mean(uncovered), "uncovered_other_ms": mean(other),
                      "uncovered_phases_ms": {name: mean(values) for name, values in phases.items()},
                      "late_without_uncovered_upload": sum((wall[i] - uncovered[i]) * fps > rate for i in indices)}
            if self.tagged:
                deadline["uncovered_and_prefix_only"] = excess_ms(combined)
                result["tagged_uploads"] = {
                    "prefix_ms": mean(prefix), "prefix_only_ms": mean(exclusive), "other_timed_ms": mean(body),
                    "late_without_uncovered_and_prefix_only": sum(
                        (wall[i] - combined[i]) * fps > rate for i in indices)}
            return result

        return {"queues": len(self.clocks), "rejoined": self.rejoined,
                "max_calibration_bracket_us": round(self.max_bracket, 3),
                "max_clock_correction_us": round(self.max_drift, 3),
                "max_early_start_us": round(self.max_early * 1e6 / rate, 3),
                **{name: summary(indices) for name, indices in cohorts.items()}}
