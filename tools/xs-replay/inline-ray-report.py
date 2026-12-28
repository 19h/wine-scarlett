"""Summarize live XS query counters and indirect material work. No replay required."""
import argparse
from collections import Counter, defaultdict
import json
from pathlib import Path
import re


def resolve_tags(corpus):
    identities = defaultdict(set)
    materials = set()
    for path in (corpus / "blobs").glob("*.bin"):
        blob = path.read_bytes()
        if len(blob) < 8:
            continue
        tag = blob[4:8].hex()
        identities[tag].add(path.stem)
        if b"CS_RaytracingResolve" in blob:
            materials.add(tag)
    # EIPK only carries the first four bytes of the hash.
    return {tag for tag in materials if len(identities[tag]) == 1}


def report(log, corpus):
    materials = resolve_tags(corpus)
    active, frames, translated = set(), set(), set()
    totals, latest = Counter(), {}
    first = last = None
    with log.open(errors="replace") as stream:
        for line in stream:
            if " RT_GPU " in line:
                values = {k: int(v) for k, v in re.findall(r"(\w+)=(\d+)", line.split(" RT_GPU ")[1])}
                if "f" not in values or "hit" not in values:
                    continue
                last = values.pop("f")
                for key, value in values.items():
                    totals[key] += (value - latest.get(key, 0)) & 0xffffffff
                latest = values
                if values["hit"] and first is None:
                    first = last
            elif " EIPK f=" in line:
                fields = line.split(" EIPK f=")[1].split()
                for record in fields[1:]:
                    parts = record.split(":")
                    if len(parts) != 6 or parts[0] not in ("2", "105"):
                        continue
                    tag = parts[1].split("/")[0]
                    if tag not in materials or not all(v.isdigit() for v in parts[2:5]):
                        continue
                    count, zero, x = map(int, parts[2:5])
                    totals["resolve_records"] += count
                    totals["resolve_nonzero_x"] += count - zero
                    if x:
                        active.add(tag)
                        frames.add(fields[0])
            elif " RT_UNHANDLED " in line:
                tag = re.search(r"tag=(\w+)", line)
                if tag and tag[1] in materials:
                    translated.add(tag[1])
            elif " RT_REJECT " in line:
                totals["reported_rejections"] += 1
            elif " RT_INST " in line and "missing=0" not in line:
                totals["reported_incomplete_instance_sets"] += 1
    return dict(first_hit_sample=first, last_sample=last, counters=dict(totals),
                material_tags=len(materials), material_tags_with_nonzero_x=len(active),
                frames_with_nonzero_material_x=len(frames), reported_material_gaps=sorted(translated))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("corpus", type=Path)
    args = parser.parse_args()
    print(json.dumps(report(args.log, args.corpus), indent=2))
