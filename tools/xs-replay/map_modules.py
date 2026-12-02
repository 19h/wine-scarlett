#!/usr/bin/env python3
"""Pair captured shader modules with Wine compiler inputs by exact host bytes."""

import argparse
from collections import defaultdict
import hashlib
import json
from pathlib import Path
import re
import shutil
import sys


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def index_modules(capture_dir, cache_dirs, corpus):
    rows = {}
    with (corpus / "manifest.jsonl").open() as manifest:
        for line in manifest:
            row = json.loads(line)
            rows[row["key"]] = row

    candidates = defaultdict(set)
    for cache in cache_dirs:
        for module in cache.glob("*.spv"):
            if module.stem in rows:
                candidates[digest(module)].add(module.stem)

    records = {}
    unmapped = []
    ambiguous = {}
    selected = set()
    for module in sorted(capture_dir.iterdir()):
        if not re.fullmatch(r"sh[0-9]+", module.name) or not module.is_file():
            continue
        sha = digest(module)
        keys = candidates.get(sha, set())
        if len(keys) == 1:
            key, = keys
            records[module.name] = {"key": key, "original": str(module), "sha256": sha}
            selected.add(key)
        elif keys:
            ambiguous[module.name] = sorted(keys)
        else:
            unmapped.append(module.name)
    return records, ambiguous, unmapped, [rows[key] for key in sorted(selected)]


def copy_inputs(source, target, rows):
    target.mkdir()
    (target / "blobs").mkdir()
    (target / "rs").mkdir()
    for row in rows:
        if not re.fullmatch(r"[0-9a-f]{64}", row["sha256"]) or not re.fullmatch(r"[0-9a-f]{1,16}", row["rs"]):
            raise ValueError(f"Invalid blob or root signature hash for {row['key']}")
        names = [Path("blobs") / (row["sha256"] + ".bin")]
        if row["rs_bytes"]:
            names.append(Path("rs") / (row["rs"].zfill(16) + ".bin"))
        for name in names:
            if not (target / name).is_file():
                shutil.copyfile(source / name, target / name)
    # xs_shaderc reads this exact field order.
    fields = ("sha256", "key", "stage", "a8", "rs", "rs_bytes")
    with (target / "manifest.jsonl").open("w") as manifest:
        for row in rows:
            manifest.write(json.dumps({field: row[field] for field in fields}, separators=(",", ":")) + "\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("scene", type=Path)
    parser.add_argument("--extracted", required=True, type=Path, help="directory inside the scene containing sh files")
    parser.add_argument("--corpus", required=True, type=Path)
    parser.add_argument("--cache", required=True, action="append", type=Path, help="one or more directories of baseline SPIR-V")
    args = parser.parse_args()
    scene = args.scene.resolve()
    capture_dir = args.extracted.resolve()
    try:
        capture_dir.relative_to(scene)
        records, ambiguous, unmapped, rows = index_modules(capture_dir, args.cache, args.corpus)
        report = {"mapped": len(records), "ambiguous": ambiguous, "unmapped": unmapped}
        (scene / "module-coverage.json").write_text(json.dumps(report, indent=2) + "\n")
        if not records:
            raise ValueError("No captured shaders matched the chosen cache and corpus")
        for record in records.values():
            record["original"] = str(Path(record["original"]).relative_to(scene))
        target = scene / "compiler-input"
        copy_inputs(args.corpus, target, rows)
        print(json.dumps({"modules": records, "corpus": target.name}, indent=2))
    except (OSError, KeyError, ValueError) as exc:
        sys.exit(f"Module indexing failed: {exc}")


if __name__ == "__main__":
    main()
