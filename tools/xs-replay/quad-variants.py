"""Summarize XS_VARIANT_TRACE=1 logs without treating worker time as frame time."""

import argparse
from collections import Counter, defaultdict
import json
from pathlib import Path
import re


def mesh_cost(records):
    pairs = defaultdict(list)
    worker_ms = failures = untimed = untimed_ms = 0
    for fields, timestamp in records:
        duration = int(fields["host"].removesuffix("ms"))
        worker_ms += duration
        failures += fields["ok"] != "1"
        if timestamp is None:
            untimed += 1
            untimed_ms += duration
            continue
        end = round(float(timestamp) * 1000)
        pairs[fields["h0"], fields["ps"]].append((end - duration, end))

    # A worker logs at completion. Estimate redundant concurrency as summed
    # worker time minus the union of intervals within each stage pair.
    overlap = 0
    for jobs in pairs.values():
        last = None
        for start, end in sorted(jobs):
            if last is None:
                last = start
            overlap += max(0, min(last, end) - start)
            last = max(last, end)
    return dict(jobs=len(records), failures=failures, host_worker_ms=worker_ms,
                untimed_jobs=untimed, untimed_host_worker_ms=untimed_ms,
                estimated_pair_overlap_ms=overlap if pairs else None)


def summarize(path):
    pending = {}
    parents = Counter()
    fingerprints = set()
    masks = Counter()
    mesh = defaultdict(list)
    ordinary = failed = unmatched = host_ms = longest = pre_world = 0
    with path.open(errors="replace") as log:
        for line in log:
            if " PSO_CLONE " in line:
                d = dict(re.findall(r"(\w+)=(\S+)", line))
                pending[d["child"]] = d
                parents[d["key"], d["base"]] += 1
                fingerprints.add(d["key"])
            elif " PSO_COST " in line:
                d = dict(re.findall(r"(\w+)=(\S+)", line))
                if d.get("kind") == "mesh":
                    stamp = re.match(r"^(\d+\.\d+):", line)
                    phase = "gameplay" if d["in3d"] == "2" else "startup"
                    mesh[phase].append((d, stamp[1] if stamp else None))
                if d["mask"] == "0":
                    ordinary += 1
                    continue
                parent = pending.pop(d["child"], None)
                if parent is None or parent["mask"] != d["mask"]:
                    unmatched += 1
                masks[d["mask"]] += 1
                pre_world += d["in3d"] == "0"
                failed += d["ok"] != "1"
                duration = int(d["host"].removesuffix("ms"))
                longest = max(longest, duration)
                host_ms += duration
    if not ordinary and not masks:
        raise ValueError(f"{path} has no PSO_COST records. Enable XS_VARIANT_TRACE=1 and warn+d3d12_xs.")
    return dict(log=str(path), parents=len(parents), fingerprints=len(fingerprints),
                mesh={phase: mesh_cost(records) for phase, records in mesh.items()},
                variants_per_parent=Counter(parents.values()), ordinary_jobs=ordinary,
                masked_jobs=sum(masks.values()), masked_before_world=pre_world,
                masked_by_encoding=masks, masked_failures=failed, pending=len(pending),
                unmatched=unmatched, masked_host_worker_ms=host_ms, longest_masked_host_ms=longest)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("logs", nargs="+", type=Path)
    for path in parser.parse_args().logs:
        print(json.dumps(summarize(path), sort_keys=True))
