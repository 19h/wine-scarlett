#!/usr/bin/env python3
"""Check an F7 water draw without booting Wine or replaying the frame.

The test consumes the indirect draw and the vertex shader's real position
exports. Rasterize the strip on the CPU, sample the captured depth and check
the two sides of every strip join. Accept a pass-N-vertices-0-0.bin file or
a frame index. Requires NumPy. No title data is distributed with this tool.
"""
import argparse
import json
from pathlib import Path
import re
import struct
import sys

import numpy as np


def require(ok, message):
    if not ok:
        raise ValueError(message)


def read(path):
    with path.open("rb") as stream:
        header = json.loads(stream.readline(1024))
        data = stream.read()
    require(header["version"] == 1 and header["size"] == len(data), f"Invalid readback {path}")
    require(path.name == "pass-{event}-{role}-{table}-{slot}.bin".format(**header),
            "Readback does not match the requested event")
    return header, data


def grid_transfer(fine, coarse):
    """Reconstruct the central 64² feedback patch from the fine grid.

    The two grids in this capture layout cover the same center. With the
    observed 8:1 spacing, a coarse cell center falls halfway between the
    four central fine samples in each 8x8 tile. Compare all four channels.
    """
    require(fine.shape == (512, 512, 4) and coarse.shape == (256, 256, 4),
            "Expected the 512 to 256 simulation grid pair")
    expected = sum(fine[y::8, x::8].astype(float) for y in (3, 4) for x in (3, 4)) / 4
    actual = coarse[96:160, 96:160]
    require(np.isfinite(expected).all() and np.isfinite(actual).all(), "Nonfinite simulation state")
    bad = ~np.isclose(expected, actual, rtol=2e-6, atol=2e-6)
    return dict(cells=4096, mismatched_cells=int(bad.any(axis=2).sum()),
                max_error=np.abs(expected - actual).max(axis=(0, 1)).tolist(), ok=not bad.any())


def check_grid(path):
    def rgba(file, size):
        h, data = read(file)
        require(h["format"] == 2 and h["width"] == h["height"] == size
                and h["pitch"] == size * 16, "Unexpected grid texture layout")
        return np.frombuffer(data, "<f4").reshape(size, size, 4)

    source = path.with_name(path.name.replace("rt-0-0", "in-0-1"))
    return dict(file=path.name, **grid_transfer(rgba(source, 512), rgba(path, 256)))


def check_chain(root, events):
    """Match a single update by recording frame, view and resource, then compare bytes."""
    def binding(event, role, slot, fmt):
        return next((item for item in event["copies"] if item["role"] == role and item["table"] == 0
                     and item["slot"] == slot and item["format"] == fmt
                     and item["width"] == item["height"] == 256), None)

    def match(a, b):
        require(a and b and a["resource"] == b["resource"] and a["va"] == b["va"],
                "Different or missing water resources")
        x, y = (read(root / item["file"]) for item in (a, b))
        require(x[0]["resource"] == y[0]["resource"] == a["resource"] and x[1] == y[1],
                f"Contents changed between {a['file']} and {b['file']}")

    count = 0
    for frame in sorted({p["frame"] for p in events}):
        group = sorted((p for p in events if p["frame"] == frame), key=lambda p: p["event"])
        grids = [p for p in group if p["op"] == "draw" and binding(p, "rt", 0, 2)]
        draws = [p for p in group if p["op"] == "indirect" and binding(p, "in", 27, 41)]
        if not grids or not draws:
            continue
        require(len(grids) == len(draws) == 1, "Ambiguous water update")
        start, end = grids[0], draws[0]
        middle = [p for p in group if start["event"] < p["event"] < end["event"]]
        pre = [p for p in middle if binding(p, "in", 10, 2)]
        post = [p for p in middle if binding(p, "out", 1, 2)]
        extract = [p for p in middle if binding(p, "out", 7, 41)]
        require(len(pre) == len(post) == len(extract) == 1, "Missing or ambiguous simulation passes")
        require(pre[0]["event"] < post[0]["event"] < extract[0]["event"], "Unexpected simulation order")
        grid = binding(start, "rt", 0, 2)
        match(grid, binding(pre[0], "in", 10, 2))
        match(grid, binding(extract[0], "in", 2, 2))
        match(binding(post[0], "out", 1, 2), binding(extract[0], "in", 1, 2))
        match(binding(extract[0], "out", 7, 41), binding(end, "in", 27, 41))
        count += 1
    require(count, "No complete water update in one recorded frame")
    return count


def positions(data, args):
    count, instances, vertex, base = struct.unpack("<4I", args)
    require(count == 158 and instances > 0, "Expected one 8-row water strip per instance")
    enabled, n = struct.unpack_from("<2I", data)
    require(enabled == 1 and 0 < n <= (len(data) - 8) // 24, "Disabled, empty or overflowed vertex probe")
    records = np.frombuffer(data, "<u4", count=n * 6, offset=8).reshape(-1, 6)
    require(n >= instances * count, "Incomplete vertex export")
    key = ((records[:, 1].astype(np.int64) - base) * count + records[:, 0] - vertex)
    require(np.all((records[:, 0] >= vertex) & (records[:, 0] < vertex + count))
            and key.min() >= 0 and key.max() < count * instances, "Out-of-range vertex ID")
    require(np.all(np.bincount(key)), "Missing vertex invocation")
    clip = np.empty((instances * count, 4), dtype="<u4")
    clip[key] = records[:, 2:]
    require(np.array_equal(clip[key], records[:, 2:]), "Inconsistent duplicate invocation")
    clip = clip.view("<f4").reshape(instances, count, 4)
    # A guest may deliberately export the all-ones NaN sentinel to cull vertices.
    culled = (clip.view("<u4") == 0xffffffff).all(axis=2)
    require(np.all(np.isfinite(clip).all(axis=2) | culled), "Nonfinite position")
    split = np.arange(18, 158, 20)
    bits = clip.view("<u4")
    require(np.array_equal(bits[:, split], bits[:, split - 1])
            and np.array_equal(bits[:, split + 1], bits[:, split + 2]), "Broken strip restart")
    rows = bits[:, np.arange(8)[:, None] * 20 + np.arange(18)].reshape(instances, 8, 9, 2, 4)
    require(np.array_equal(rows[:, :-1, :, 1], rows[:, 1:, :, 0]), "Split shared water edge")
    return clip, int(culled.sum())


def rasterize(clip, width, height, step):
    """Sample pixel centers, in reversed Z. Omit near-plane crossings."""
    ys = np.arange(step // 2, height, step)
    xs = np.arange(step // 2, width, step)
    depth = np.zeros((len(ys), len(xs)), dtype=np.float32)
    # Two real triangles per quad. Winding alternates. Cull neither side.
    tri = (np.arange(8)[:, None, None] * 20 + np.arange(16)[None, :, None]
           + np.arange(3)[None, None, :]).reshape(-1, 3)
    for start in range(0, len(clip), 64):
        v = clip[start:start + 64, tri].reshape(-1, 3, 4)
        v = v[np.all(v[:, :, 3] > 0, axis=1)].astype(float)
        v = v[:, :, :3] / v[:, :, 3:]
        x = ((v[:, :, 0] + 1) * width / 2 - step // 2 - .5) / step
        y = ((1 - v[:, :, 1]) * height / 2 - step // 2 - .5) / step
        x0 = np.ceil(x.min(1)).clip(0, len(xs)).astype(int)
        x1 = np.floor(x.max(1)).clip(-1, len(xs) - 1).astype(int)
        y0 = np.ceil(y.min(1)).clip(0, len(ys)).astype(int)
        y1 = np.floor(y.max(1)).clip(-1, len(ys) - 1).astype(int)
        nx = np.maximum(0, x1 - x0 + 1)
        size = nx * np.maximum(0, y1 - y0 + 1)
        area = ((x[:, 1] - x[:, 0]) * (y[:, 2] - y[:, 0])
                - (x[:, 2] - x[:, 0]) * (y[:, 1] - y[:, 0]))
        size[np.abs(area) < 1.e-10] = 0
        # Bound temporary allocation even for a severely distorted capture.
        ends = size.cumsum()
        require(ends[-1] <= 50_000_000, "Pathological overdraw")
        for pos in range(0, ends[-1], 200000):
            flat = np.arange(pos, min(pos + 200000, ends[-1]))
            i = ends.searchsorted(flat, side="right")
            k = flat - ends[i] + size[i]
            px = x0[i] + k % nx[i]
            py = y0[i] + k // nx[i]
            dx, dy = px - x[i, 0], py - y[i, 0]
            a = (dx * (y[i, 2] - y[i, 0]) - dy * (x[i, 2] - x[i, 0])) / area[i]
            b = (dy * (x[i, 1] - x[i, 0]) - dx * (y[i, 1] - y[i, 0])) / area[i]
            z = (1 - a - b) * v[i, 0, 2] + a * v[i, 1, 2] + b * v[i, 2, 2]
            hit = (a >= 0) & (b >= 0) & (a + b <= 1) & (z > 0) & (z <= 1)
            np.maximum.at(depth, (py[hit], px[hit]), z[hit])
    return depth


def check(path, step, save):
    def part(role):
        return read(path.with_name(path.name.replace("vertices-0-0", role)))

    clip, culled = positions(read(path)[1], part("args-0-0")[1])
    h, data = part("depth-0-0")
    require(h["format"] in (39, 40, 41), "Expected float depth")
    predicted = rasterize(clip, h["width"], h["height"], step)
    if save:
        np.save(save / (path.stem + "-depth.npy"), predicted)
    observed = np.frombuffer(data, "<f4").reshape(h["height"], h["pitch"] // 4)[:, :h["width"]]
    observed = observed[step // 2::step, step // 2::step]
    cov, data = part("out-1-6")
    require(cov["format"] == 42 and cov["width"] == h["width"] and cov["height"] == h["height"],
            "Expected R32_UINT water coverage at depth resolution")
    count = np.frombuffer(data, "<u4").reshape(h["height"], cov["pitch"] // 4)[:, :h["width"]]
    water = count[step // 2::step, step // 2::step] > 0
    hits = water & (predicted > 0)
    require(hits.sum() >= 50, "Insufficient visible water for a depth comparison")
    rel = np.abs(observed[hits] / predicted[hits] - 1)
    require(np.isfinite(rel).all(), "Nonfinite depth comparison")
    # Height input to the displacement gathers, before vertex interpolation.
    # Record the observed range, without changing, clipping or replacing it.
    info, data = part("in-0-27")
    require(info["format"] == 41, "Expected R32_FLOAT height texture")
    height = np.frombuffer(data, "<f4").reshape(info["height"], info["pitch"] // 4)[:, :info["width"]]
    require(np.isfinite(height).all(), "Nonfinite input height")
    result = dict(file=path.name, instances=len(clip), culled=culled,
                  samples=int(hits.sum()), coverage=float(hits.sum() / water.sum()),
                  median_relative_depth_error=float(np.median(rel)),
                  p99_relative_depth_error=float(np.quantile(rel, .99)),
                  height_min=float(height.min()), height_max=float(height.max()),
                  height_jump=float(max(np.abs(np.diff(height, axis=i)).max() for i in (0, 1))))
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("inputs", nargs="+", type=Path)
    parser.add_argument("--step", type=int, default=8, help="sample spacing in internal pixels")
    parser.add_argument("--save", type=Path, help="directory for rasterized depth arrays")
    parser.add_argument("--check-grid", action="store_true",
                        help="also require and check the fine-to-coarse feedback draw in each frame index")
    parser.add_argument("--check-chain", action="store_true",
                        help="also check the grid and four same-frame producer/consumer pairs")
    parser.add_argument("--max-height", type=float, help="absolute height limit for the test scene")
    parser.add_argument("--min-coverage", type=float, default=.99)
    parser.add_argument("--max-depth-error", type=float, default=.01, help="99th percentile relative depth error")
    args = parser.parse_args()
    require(args.step > 0, "Invalid sampling step")
    failed = False
    for path in args.inputs:
        try:
            require(path.suffix == ".json" or not (args.check_grid or args.check_chain),
                    "Grid and chain options require a frame index")
            if path.suffix == ".json":
                events = json.loads(path.read_text())["passes"]
                paths = [path.with_name(item["file"]) for p in events for item in p["copies"]
                         if item["role"] == "vertices"]
                if args.check_chain:
                    updates = check_chain(path.parent, events)
                    print(json.dumps(dict(file=path.name, updates=updates, matched_pairs=updates * 4)))
                if args.check_grid or args.check_chain:
                    grids = [item for p in events if p["op"] == "draw" and p["arguments"] == [6, 1, 0]
                             for item in p["copies"] if item["role"] == "rt" and item["slot"] == 0
                             and item["format"] == 2 and item["width"] == item["height"] == 256]
                    require(grids, f"No simulation grid transfer in {path}")
                    paths = [path.with_name(item["file"]) for item in grids] + paths
                    require(len(paths) > len(grids), f"No instrumented draw in {path}")
            else:
                paths = [path]
            require(paths, f"No instrumented draw in {path}")
            for item in paths:
                if re.fullmatch(r"pass-\d+-rt-0-0.bin", item.name):
                    result = check_grid(item)
                    failed |= not result["ok"]
                    print(json.dumps(result, allow_nan=False))
                    continue
                require(re.fullmatch(r"pass-\d+-vertices-0-0.bin", item.name), "Invalid vertex filename")
                result = check(item, args.step, args.save)
                result["ok"] = (result["coverage"] >= args.min_coverage
                                and result["p99_relative_depth_error"] <= args.max_depth_error
                                and (args.max_height is None or max(abs(result["height_min"]),
                                     abs(result["height_max"])) <= args.max_height))
                failed |= not result["ok"]
                print(json.dumps(result, allow_nan=False))
        except (OSError, KeyError, ValueError, struct.error) as error:
            print(f"{path}: {error}", file=sys.stderr)
            failed = True
    return int(failed)


if __name__ == "__main__":
    sys.exit(main())
