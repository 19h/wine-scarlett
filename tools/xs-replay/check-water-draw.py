#!/usr/bin/env python3
"""Exercise the software water strip test with a synthetic planar grid."""
from pathlib import Path
import runpy
import struct
from unittest.mock import patch
import numpy as np

water = runpy.run_path(str(Path(__file__).with_name("water-draw.py")))
ids = []
for y in range(8):
    row = [(x, y + delta) for x in range(9) for delta in range(2)]
    if ids:
        ids.extend((ids[-1], row[0]))
    ids.extend(row)
args = struct.pack("<4I", len(ids), 1, 0, 0)
records = [struct.pack("<II4f", i, 0, x / 4 - 1, y / 4 - 1, .25, 1)
           for i, (x, y) in enumerate(ids)]


def probe(rows):
    return struct.pack("<II", 1, len(rows)) + b"".join(rows)


def reject(data):
    try:
        water["positions"](data, args)
    except ValueError:
        return
    raise AssertionError("Invalid probe accepted")


vertices, dropped = water["positions"](probe(records[::-1] + records[:10]), args)
assert not dropped
for step in (1, 4, 8):
    depth = water["rasterize"](vertices, 128, 72, step)
    assert depth.size and np.all(depth == .25)
reject(probe(records[:-1]))
reject(probe(records)[:-24])
bad = records.copy()
bad[20] = struct.pack("<II4f", 20, 0, .1, .2, .3, 1)
reject(probe(bad))
reject(probe(records + [bad[20]]))
fine = np.ones((512, 512, 4), dtype="<f4")
fine[3, 4, 1] = 2
coarse = np.ones((256, 256, 4), dtype="<f4")
coarse[96, 96, 1] = 1.25
assert water["grid_transfer"](fine, coarse)["ok"]
coarse[96:160, 96:160, 0] = 0
broken = water["grid_transfer"](fine, coarse)
assert not broken["ok"] and broken["mismatched_cells"] == 4096


def event(n, op, *bindings):
    copies = [dict(role=role, table=0, slot=slot, width=256, height=256, format=fmt,
                   resource=res, va=res, file=f"pass-{n}-{role}-0-{slot}.bin")
              for role, slot, fmt, res in bindings]
    return dict(event=n, op=op, frame=100, copies=copies)


chain = [event(1, "draw", ("rt", 0, 2, "a")),
         event(3, "dispatch", ("in", 10, 2, "a")),
         event(4, "dispatch", ("out", 1, 2, "b")),
         event(7, "dispatch", ("in", 2, 2, "a"), ("in", 1, 2, "b"), ("out", 7, 41, "c")),
         event(9, "indirect", ("in", 27, 41, "c"))]
files = {item["file"]: (item, item["resource"].encode()) for ev in chain for item in ev["copies"]}
check_chain = water["check_chain"]


def reject_chain(events):
    try:
        check_chain(Path("."), events)
    except ValueError:
        return
    raise AssertionError("Invalid producer/consumer chain accepted")


with patch.dict(check_chain.__globals__, read=lambda p: files[p.name]):
    assert check_chain(Path("."), chain[::-1]) == 1
    reject_chain(chain[:1] + chain[2:])
    reject_chain(chain[:-1] + [dict(chain[-1], frame=101)])
    last = chain[-1]["copies"][0]
    files[last["file"]] = last, b"x"
    reject_chain(chain)
print("Water grid, handoff and strip checks passed.")
