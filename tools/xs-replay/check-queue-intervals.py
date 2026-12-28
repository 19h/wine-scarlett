#!/usr/bin/env python3
"""Exercise the frame budget reader with overlapping, delayed and broken queue records."""
from pathlib import Path
import runpy
import unittest

from queue_intervals import QueueTrace

budget = runpy.run_path(str(Path(__file__).with_name("frame-budget.py")))
BASE = 4_000_000_000
GPU = (1 << 61) + 77


def cpu(ms):
    return BASE + ms * 1000


def calibration(q, ms):
    return (f"VKCAL q={q} clock=0 cpu={cpu(ms)} freq=1000000 gpu={GPU + ms * 1000000} "
            f"ns=1.000000000 err=0 ticks=2\n")


def span(q, seq, sent, begin, end):
    return (f"VKSPAN q={q} seq={seq} cpu={cpu(sent)} begin={GPU + begin * 1000000} "
            f"end={GPU + end * 1000000} n=1 wait=0 signal=1\n")


def trace():
    log = "4000.000:000a:warn:xs:clock first\n"
    log += calibration("a", -100) + calibration("b", -100)
    for i in range(10):
        a, b = 100 * i + (20 if i else 0), 100 * i + 120
        log += (f"FRAME_T f={i + 1} frames=1 in3d=2 wall={b - a}.0ms "
                f"qpc={cpu(a)}..{cpu(b)}@1000000 uploads=0.0(0)\n")
    for phase, a, b in (("UPLOADS", 15, 90), ("UPLOADS", 75, 125),
                        ("WW_DESC", 45, 76), ("UP_TEX", 75, 99)):
        log += f"CPUZONE XS_FT_{phase} {cpu(a)} {cpu(b)}\n"
    # Queue b was issued first but starts after a's second submission.
    log += span("a", 1, -10, 0, 20) + span("a", 2, 30, 31, 40)
    log += span("b", 1, 10, 45, 60) + span("a", 3, 50, 53, 65)
    log += span("a", 4, 1025, 1030, 1060) + span("b", 2, 1025, 1028, 1029)
    return log + calibration("a", 1100) + calibration("b", 1100)


def tagged_trace():
    log = trace().replace("signal=1", "signal=1 up=0 prefix=0 extra=0")
    # Two leading uploads on a, then a 15 ms all-upload submission
    # on b overlapping 7 ms of ordinary work on a.
    for q, seq, sent, begin, end, count, prefix, mid in (
            ("a", 1, -10, 0, 20, 3, 2, 8), ("b", 1, 10, 45, 60, 1, 1, 60)):
        old = span(q, seq, sent, begin, end).rstrip() + " up=0 prefix=0 extra=0"
        new = old.replace("n=1 ", f"n={count} ").replace("up=0 prefix=0", f"up={GPU + mid * 1000000} prefix={prefix}")
        log = log.replace(old, new)
    return log


def report(log):
    queues = QueueTrace()
    records, spans = budget["read"](queues.observe(log.encode().splitlines(True)), 1, 10, None)
    return budget["summarize"](records, spans, 1, 10, None, queue=queues)


class TimingTests(unittest.TestCase):
    def test_deadlines(self):
        records = [(i * 454545, (i + 1) * 454545, 10000000) for i in range(22)]
        a, b, hz = records[-1]
        records[-1] = (a, b + 1, hz)
        result = budget["summarize"](records, [], 700, 22, None, list_misses=True)
        self.assertEqual([row["frame"] for row in result["misses"]], [721])
        self.assertEqual(result["frames"]["over_budget"], 1)
        with self.assertRaisesRegex(ValueError, "XS_FRAME_CLOCK"):
            budget["summarize"]([(0, 455, 0)] * 22, [], 700, 22, None, list_misses=True)

    def test_missed_submissions(self):
        queues = QueueTrace()
        lines = queues.observe(trace().encode().splitlines(True))
        records, spans = budget["read"](lines, 1, 10, None)
        result = budget["summarize"](records, spans, 1, 10, None, queue=queues, list_misses=True)
        row, = result["misses"]
        self.assertEqual(row["excess_ms"], 20)
        self.assertEqual(row["timed_ms"], 49)
        self.assertEqual(sum(s["overlap_ms"] for s in row["submissions"]), 56)
        self.assertEqual(row["pending_only_ms"] + row["uncovered_upload_ms"]
                         + row["uncovered_other_ms"] + row["timed_ms"], row["ms"])

    def test_partition(self):
        result = report(trace())
        q = result["queue_overlap"]
        self.assertEqual(result["frames"]["over_budget"], 1)
        self.assertEqual(result["windows"]["over_budget"], 1)
        self.assertEqual(q["queues"], 2)
        self.assertNotIn("tagged_uploads", q["all"])
        self.assertEqual(q["all"], q["worst_window"])
        self.assertEqual(q["all"]["upload_zone_ms"], 11)
        self.assertEqual(q["all"]["uncovered_upload_ms"], 6)
        self.assertEqual(q["all"]["uncovered_other_ms"], 89.5)
        self.assertEqual(q["all"]["late_without_uncovered_upload"], 0)
        first = q["slowest_percent"]
        self.assertEqual(first["timed_ms"], 49)
        self.assertEqual(first["pending_only_ms"], 16)
        self.assertEqual(first["uncovered_upload_ms"], 55)
        self.assertEqual(first["uncovered_phases_ms"], {"ww_desc": 11, "up_tex": 24})

    def test_tagged(self):
        q = report(tagged_trace())["queue_overlap"]
        self.assertEqual(q["slowest_percent"]["tagged_uploads"], {
            "prefix_ms": 23, "prefix_only_ms": 16, "other_timed_ms": 33,
            "late_without_uncovered_and_prefix_only": 0})
        self.assertEqual(q["all"]["tagged_uploads"]["prefix_only_ms"], 1.6)
        # With less CPU exposure the first frame misses its 100 ms
        # budget, but would fit after excluding the tagged prefix.
        log = tagged_trace().replace(f" {cpu(90)}\n", f" {cpu(75)}\n")
        log = log.replace(f" {cpu(125)}\n", f" {cpu(80)}\n")
        first = report(log)["queue_overlap"]["slowest_percent"]
        self.assertEqual(first["late_without_uncovered_upload"], 1)
        self.assertEqual(first["tagged_uploads"]["late_without_uncovered_and_prefix_only"], 0)

    def test_deadline_excess(self):
        # The first frame is 20 ms late. The 5 ms in the next frame and the
        # part of the 24 ms texture upload beyond the miss must not count.
        q = report(trace())["queue_overlap"]
        e = q["all"]["deadline_excess_ms"]
        self.assertEqual(e, {"total": 20, "uncovered_upload": 20,
                             "uncovered_phases": {"up_tex": 20, "unclassified": 20, "ww_desc": 11}})
        self.assertEqual(q["slowest_percent"]["deadline_excess_ms"], e)

        # The overlapping 1 ms belongs to both phases. Subtract the union
        # only once when calculating the time still missing a label.
        log = trace() + f"CPUZONE XS_FT_UP_LOCK {cpu(99)} {cpu(119)}\n"
        e = report(log)["queue_overlap"]["all"]["deadline_excess_ms"]
        self.assertEqual(e["uncovered_phases"], {"up_tex": 20, "up_lock": 20, "ww_desc": 11, "unclassified": 1})
        self.assertEqual(list(e["uncovered_phases"].values()), [20, 20, 11, 1])

        log = tagged_trace().replace(f" {cpu(90)}\n", f" {cpu(75)}\n")
        log = log.replace(f" {cpu(125)}\n", f" {cpu(80)}\n")
        e = report(log)["queue_overlap"]["all"]["deadline_excess_ms"]
        self.assertEqual(e["uncovered_upload"], 15)
        self.assertEqual(e["uncovered_and_prefix_only"], 20)

    def test_bad_prefix(self):
        for old, new in (("prefix=2", "prefix=4"), ("extra=0", "extra=1"),
                         ("up=0 prefix=0", "up=1 prefix=0"), ("prefix=1", "prefix=0"),
                         (str(GPU + 8_000_000), str(GPU - 1)), (str(GPU + 8_000_000), str(GPU + 20_000_001)),
                         (f"up={GPU + 60_000_000}", f"up={GPU + 59_000_000}"),
                         (" up=0 prefix=0 extra=0", ""), (" prefix=2", "")):
            with self.subTest(old=old, new=new), self.assertRaises(ValueError):
                report(tagged_trace().replace(old, new, 1))

    def test_interleaved_prefix(self):
        log = tagged_trace()
        record = next(line for line in log.splitlines() if "prefix=2" in line)
        debug = "4000.003:00ac:warn:xs:submit CPUZONE XS_FT_UP_TEX 11 22\n"
        for i in range(record.index(" up="), len(record)):
            with self.subTest(split=i):
                q = report(log.replace(record, record[:i] + debug + record[i:]))["queue_overlap"]
                self.assertEqual(q["rejoined"], 1)
                self.assertEqual(q["all"]["tagged_uploads"]["prefix_ms"], 2.3)

    def test_interleaved(self):
        warning = "Warning: program compiled against libxml 215 using older 209\n"
        log = tagged_trace().replace("extra=0", "extra=" + 2 * warning + "0", 1)
        self.assertEqual(report(log)["queue_overlap"]["rejoined"], 1)
        record = span("a", 1, -10, 0, 20)
        debug = "4000.003:00ac:warn:xs:submit CPUZONE XS_FT_UP_TEX 11 22\n"
        for i in range(1, len(record) - 1):
            with self.subTest(split=i):
                q = report(trace().replace(record, record[:i] + debug + record[i:]))["queue_overlap"]
                self.assertEqual(q["rejoined"], 1)
                self.assertEqual(q["all"]["uncovered_upload_ms"], 6)

    def test_invalid(self):
        old = span("a", 2, 30, 31, 40)
        for token, replacement in (
                (old, ""), (old, old + old), (old, span("a", 2, 30, 29, 40)),
                (old, span("a", 2, 30, 40, 35)), (old, old + "VKSPAN_SKIP q=b seq=3\n"),
                (old, "VKSPAN q=a seq=2 cpu=broken\n"), ("ticks=2", "ticks=invalid"),
                ("freq=1000000", "freq=2500000"), (calibration("a", 1100), ""),
                (calibration("b", 1100), calibration("b", -101)),
                (span("b", 2, 1025, 1028, 1029), ""),
                ("CPUZONE XS_FT_UPLOADS", "CPUZONE XS_FT_OTHER")):
            with self.subTest(token=token, replacement=replacement):
                with self.assertRaises(ValueError):
                    report(trace().replace(token, replacement))


if __name__ == "__main__":
    unittest.main()
