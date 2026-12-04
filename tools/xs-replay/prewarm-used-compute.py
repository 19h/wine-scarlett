#!/usr/bin/env python3
"""Replay distinct compute PSOs from a used-compute capture."""

import argparse
from collections import defaultdict
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys


def wine_path(path):
    return "Z:" + str(path.resolve()).replace("/", "\\")


def read_capture(corpus, prefixes):
    groups = defaultdict(dict)
    verified = set()
    matched = set()
    failed = False
    with (corpus / "used-compute.jsonl").open(encoding="utf-8") as manifest:
        for line_num, line in enumerate(manifest, 1):
            try:
                row = json.loads(line)
                shader_hash = row["sha256"]
                if not re.fullmatch(r"[0-9a-f]{64}", shader_hash):
                    raise ValueError("invalid shader hash")
                matches = {prefix for prefix in prefixes if shader_hash.startswith(prefix)}
                if prefixes and not matches:
                    continue
                matched.update(matches)
                root_hash = row["rs"]
                node_mask = row["node_mask"]
                flags = row["flags"]
                has_root = row["has_root"]
                if not re.fullmatch(r"[0-9a-f]{16}", root_hash):
                    raise ValueError("invalid root signature hash")
                if type(has_root) is not bool:
                    raise ValueError("invalid root signature flag")
                for value in (node_mask, flags):
                    if type(value) is not int or not 0 <= value <= 0xFFFFFFFF:
                        raise ValueError("invalid pipeline options")

                shader = corpus / "blobs" / (shader_hash + ".bin")
                if shader_hash not in verified:
                    if hashlib.sha256(shader.read_bytes()).hexdigest() != shader_hash:
                        raise ValueError(f"{shader} does not match the recorded hash")
                    verified.add(shader_hash)
                root_arg = "-"
                if has_root:
                    root = corpus / "rs" / (root_hash + ".bin")
                    if not root.is_file():
                        raise ValueError(f"missing root signature {root}")
                    root_arg = wine_path(root)
                groups[root_arg, node_mask, flags][shader_hash] = wine_path(shader)
            except (TypeError, KeyError, ValueError, OSError) as exc:
                print(f"used-compute.jsonl line {line_num}: {exc}", file=sys.stderr)
                failed = True
    for prefix in sorted(set(prefixes) - matched):
        print(f"No captured compute pipeline has SHA-256 prefix {prefix}", file=sys.stderr)
        failed = True
    return groups, failed


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--wine", required=True, type=Path)
    parser.add_argument("--warmer", required=True, type=Path)
    parser.add_argument("--cache", required=True, type=Path)
    parser.add_argument("--only", action="append", default=[], metavar="SHA256_PREFIX",
                        help="warm only shaders with these SHA-256 prefixes")
    parser.add_argument("corpus", type=Path)
    args = parser.parse_args()
    try:
        if any(not re.fullmatch(r"[0-9a-f]{8,64}", prefix) for prefix in args.only):
            raise ValueError("--only expects 8 to 64 lowercase hexadecimal characters")
        groups, failed = read_capture(args.corpus, args.only)
        if not groups:
            raise ValueError("used-compute.jsonl contains no pipelines")
        for tool in (args.wine, args.warmer):
            if not tool.is_file():
                raise ValueError(f"missing tool {tool}")
        args.cache.parent.mkdir(parents=True, exist_ok=True)
        env = dict(os.environ, XS_PRECOMPILE="1", XS_VK_PIPELINE_CACHE="1",
                   XS_VK_PIPELINE_CACHE_PATH=wine_path(args.cache))
        env.pop("XS_VK_PIPELINE_CACHE_READ_ONLY", None)
        env.pop("XS_CORPUS_DIR", None)
        for (root, node_mask, flags), shaders in groups.items():
            env.update(XS_WARM_COMPUTE_NODE_MASK=str(node_mask), XS_WARM_COMPUTE_FLAGS=str(flags))
            # Keep each invocation comfortably under Wine's command-line limit.
            batch = []
            batch_size = 0
            for shader in shaders.values():
                if batch and batch_size + len(shader) >= 16000:
                    result = subprocess.run([str(args.wine.resolve()), str(args.warmer.resolve()), root, *batch],
                                            env=env, check=False)
                    failed |= result.returncode != 0
                    batch = []
                    batch_size = 0
                batch.append(shader)
                batch_size += len(shader) + 3
            result = subprocess.run([str(args.wine.resolve()), str(args.warmer.resolve()), root, *batch],
                                    env=env, check=False)
            failed |= result.returncode != 0
        if not args.cache.is_file() or not args.cache.stat().st_size:
            raise ValueError(f"Wine did not create a pipeline cache at {args.cache}")
    except (ValueError, OSError) as exc:
        print(exc, file=sys.stderr)
        return 1
    return int(failed)


if __name__ == "__main__":
    sys.exit(main())
