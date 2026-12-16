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


def report(log):
    queues = QueueTrace()
    records, spans = budget["read"](queues.observe(log.encode().splitlines(True)), 1, 10, None)
    return budget["summarize"](records, spans, 1, 10, None, queue=queues)


class TimingTests(unittest.TestCase):
    def test_partition(self):
        result = report(trace())
        q = result["queue_overlap"]
        self.assertEqual(result["frames"]["over_budget"], 1)
        self.assertEqual(result["windows"]["over_budget"], 1)
        self.assertEqual(q["queues"], 2)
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

    def test_interleaved(self):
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
