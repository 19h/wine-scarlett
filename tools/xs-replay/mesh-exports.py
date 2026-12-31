#!/usr/bin/env python3
"""Check the exports of single-dispatch mesh captures, without GPU replay."""

import argparse
import collections
import json
import math
from pathlib import Path
import struct
import sys


def read(path, role, event):
    with path.open("rb") as stream:
        header = json.loads(stream.readline(1024))
        data = stream.read()
    if (header["version"] != 1 or header["role"] != role or header["size"] != len(data)
            or header["event"] != event or header["slot"] or header["table"]):
        raise ValueError(f"mismatched {role} readback")
    return data


def check(path):
    event = int(path.name.split("-")[1])
    args = read(path.with_name(f"pass-{event}-args-0-0.bin"), "args", event)
    if len(args) != 12:
        raise ValueError("expected one 12-byte DispatchMesh record")
    limits = struct.unpack("<3I", args)
    data = read(path, "mesh", event)
    enabled, count = struct.unpack_from("<2I", data)
    if enabled != 1 or (len(data) - 8) % 32 or count > (len(data) - 8) // 32:
        raise ValueError(f"incomplete export stream ({count} attempted records)")

    vertices, triangles = {}, {}
    for offset in range(8, 8 + 32 * count, 32):
        tag, x, y, z = struct.unpack_from("<4I", data, offset)
        group = (x, y, z)
        if any(v >= limit for v, limit in zip(group, limits)):
            raise ValueError(f"group {group} outside dispatch {limits}")
        key = group, tag & 0x7fffffff
        if tag >> 31:
            if key in triangles:
                raise ValueError(f"ambiguous repeated primitive export {key}")
            triangles[key] = struct.unpack_from("<3I", data, offset + 16)
        else:
            if key in vertices:
                raise ValueError(f"ambiguous repeated position export {key}")
            vertices[key] = struct.unpack_from("<4f", data, offset + 16)

    stats = collections.Counter(draws=1, positions=len(vertices), primitives=len(triangles))
    for (group, lane), tri in triangles.items():
        points = [vertices.get((group, i)) for i in tri]
        if None in points:
            stats["missing_positions"] += 1
        elif not all(math.isfinite(v) for p in points for v in p):
            stats["nonfinite"] += 1
        elif len(set(tri)) == 3 and len(set(points)) < 3:
            # Intentional culled or coincident geometry is legal. Report it separately.
            stats["coincident"] += 1
    return stats


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("paths", type=Path, nargs="+", help="pass-*-mesh-0-0.bin files")
    args = parser.parse_args()
    total = collections.Counter()
    for path in args.paths:
        try:
            total.update(check(path))
        except (ValueError, KeyError, TypeError, IndexError, OSError, struct.error) as exc:
            print(f"{path}: {exc}", file=sys.stderr)
            return 1
    print(json.dumps(total, sort_keys=True))
    return not total["primitives"] or bool(total["missing_positions"] or total["nonfinite"])


if __name__ == "__main__":
    sys.exit(main())
