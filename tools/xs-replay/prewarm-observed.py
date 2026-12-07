#!/usr/bin/env python3
"""Precompile compute and mesh pipelines dumped by XS_CORPUS_DIR.

The dump is written while the title compiles a pipeline, before that compile
finishes. Run this on the same GPU and driver as the game. The Vulkan pipeline
cache it writes is what the next launch reuses.
"""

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


def blob_tag(path):
    data = path.read_bytes()
    if len(data) < 8:
        raise ValueError(f"{path} is shorter than a shader container header")
    return data[4:8].hex()


def check_hash(path, digest):
    if hashlib.sha256(path.read_bytes()).hexdigest() != digest:
        raise ValueError(f"{path} does not match the recorded hash")


def read_capture(corpus, tags):
    compute = defaultdict(dict)
    mesh = []
    skipped = 0
    seen = set()
    with (corpus / "used-pso.jsonl").open(encoding="utf-8") as manifest:
        for line_num, line in enumerate(manifest, 1):
            if not line.strip():
                continue
            try:
                row = json.loads(line)
                kind = row["kind"]
                root_hash = row["rs"]
                has_root = row["has_root"]
                if kind not in ("cs", "mesh"):
                    raise ValueError("unknown kind")
                if not re.fullmatch(r"[0-9a-f]{16}", root_hash) or type(has_root) is not bool:
                    raise ValueError("invalid root signature")
                root = "-"
                if has_root:
                    root_path = corpus / "rs" / (root_hash + ".bin")
                    if not root_path.is_file():
                        raise ValueError(f"missing root signature {root_path}")
                    root = wine_path(root_path)
                if kind == "cs":
                    digest = row["cs"]
                    if not re.fullmatch(r"[0-9a-f]{64}", digest):
                        raise ValueError("invalid compute hash")
                    shader = corpus / "blobs" / (digest + ".bin")
                    check_hash(shader, digest)
                    if tags and blob_tag(shader) not in tags:
                        continue
                    node_mask = row["node_mask"]
                    flags = row["flags"]
                    for value in (node_mask, flags):
                        if type(value) is not int or not 0 <= value <= 0xFFFFFFFF:
                            raise ValueError("invalid pipeline options")
                    compute[(root, node_mask, flags)][digest] = wine_path(shader)
                else:
                    mesh_digest = row["ms"]
                    pixel_digest = row.get("ps") or ""
                    state_digest = row["state"]
                    if not re.fullmatch(r"[0-9a-f]{64}", mesh_digest):
                        raise ValueError("invalid mesh hash")
                    if pixel_digest and not re.fullmatch(r"[0-9a-f]{64}", pixel_digest):
                        raise ValueError("invalid pixel hash")
                    if not re.fullmatch(r"[0-9a-f]{64}", state_digest):
                        raise ValueError("invalid graphics state hash")
                    mesh_path = corpus / "blobs" / (mesh_digest + ".bin")
                    check_hash(mesh_path, mesh_digest)
                    pixel_path = None
                    if pixel_digest:
                        pixel_path = corpus / "blobs" / (pixel_digest + ".bin")
                        check_hash(pixel_path, pixel_digest)
                    state_path = corpus / "state" / (state_digest + ".bin")
                    check_hash(state_path, state_digest)
                    if tags and blob_tag(mesh_path) not in tags and not (
                            pixel_path and blob_tag(pixel_path) in tags):
                        continue
                    if row.get("replay") is False or row.get("input_elems", 0):
                        skipped += 1
                        print(f"skip mesh {mesh_digest[:16]} input_elems={row.get('input_elems', 0)}",
                              file=sys.stderr)
                        continue
                    key = (mesh_digest, pixel_digest, state_digest)
                    if key in seen:
                        continue
                    seen.add(key)
                    mesh.append((root, wine_path(state_path), wine_path(mesh_path),
                                 wine_path(pixel_path) if pixel_path else None))
            except (TypeError, KeyError, ValueError, OSError) as exc:
                raise ValueError(f"used-pso.jsonl line {line_num}: {exc}") from exc
    return compute, mesh, skipped


def run_batch(wine, warmer, env, args):
    result = subprocess.run([str(wine), str(warmer), *args], env=env, check=False)
    return result.returncode != 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--wine", required=True, type=Path)
    parser.add_argument("--warmer", required=True, type=Path)
    parser.add_argument("--cache", required=True, type=Path)
    parser.add_argument("--tag", action="append", default=[], metavar="HHHHHHHH",
                        help="only shaders whose container bytes 4-7 match this tag")
    parser.add_argument("corpus", type=Path)
    args = parser.parse_args()
    tags = {tag.lower() for tag in args.tag}
    try:
        if any(not re.fullmatch(r"[0-9a-f]{8}", tag) for tag in tags):
            raise ValueError("--tag expects 8 lowercase hexadecimal characters")
        for tool in (args.wine, args.warmer):
            if not tool.is_file():
                raise ValueError(f"missing tool {tool}")
        compute, mesh, skipped = read_capture(args.corpus, tags)
        if not compute and not mesh:
            raise ValueError("used-pso.jsonl has no pipelines to compile"
                             + (f" ({skipped} mesh pipelines skipped)" if skipped else ""))
        args.cache.parent.mkdir(parents=True, exist_ok=True)
        env = dict(os.environ, XS_PRECOMPILE="1", XS_VK_PIPELINE_CACHE="1",
                   XS_VK_PIPELINE_CACHE_PATH=wine_path(args.cache))
        env.pop("XS_VK_PIPELINE_CACHE_READ_ONLY", None)
        env.pop("XS_CORPUS_DIR", None)
        failed = False
        for (root, node_mask, flags), shaders in compute.items():
            env["XS_WARM_COMPUTE_NODE_MASK"] = str(node_mask)
            env["XS_WARM_COMPUTE_FLAGS"] = str(flags)
            batch = []
            batch_size = 0
            for shader in shaders.values():
                if batch and batch_size + len(shader) >= 16000:
                    failed |= run_batch(args.wine.resolve(), args.warmer.resolve(), env,
                                        ["cs", root, *batch])
                    batch = []
                    batch_size = 0
                batch.append(shader)
                batch_size += len(shader) + 3
            failed |= run_batch(args.wine.resolve(), args.warmer.resolve(), env, ["cs", root, *batch])
        for root, state, mesh_shader, pixel in mesh:
            argv = ["mesh", root, state, mesh_shader]
            if pixel:
                argv.append(pixel)
            failed |= run_batch(args.wine.resolve(), args.warmer.resolve(), env, argv)
        if not args.cache.is_file() or not args.cache.stat().st_size:
            raise ValueError(f"Wine did not create a pipeline cache at {args.cache}")
        if skipped:
            print(f"skipped {skipped} mesh pipelines with an input layout", file=sys.stderr)
    except (ValueError, OSError) as exc:
        print(exc, file=sys.stderr)
        return 1
    return int(failed)


if __name__ == "__main__":
    sys.exit(main())
