#!/usr/bin/env python3
"""Precompile compute and mesh pipelines dumped by XS_CORPUS_DIR.

The dump is written while the title compiles a pipeline, before that compile
finishes. Run this on the same GPU and driver as the game. Select the driver's
normal disk cache or an explicit application Vulkan pipeline cache.
"""

import argparse
from collections import defaultdict
import hashlib
import json
import os
from pathlib import Path
import re
import struct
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


def read_capture(corpus, tags, world_only=False, mesh_plan=False, *, loading_only=False):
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
                if world_only or loading_only:
                    level = row.get("world")
                    if type(level) is not int or level not in (0, 1, 2):
                        raise ValueError("--world-only needs a capture with a valid world level")
                    if (level == 2) != world_only:
                        continue
                kind = row["kind"]
                if mesh_plan:
                    if kind == "cs":
                        continue
                    if type(row.get("preload")) is not bool:
                        raise ValueError("--mesh-plan requires a capture with mesh preload eligibility")
                    if not row["preload"]:
                        skipped += 1
                        continue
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
                    root = root_path if mesh_plan else wine_path(root_path)
                elif mesh_plan:
                    raise ValueError("mesh preload requires an explicit root")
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
                    key = (root, mesh_digest, pixel_digest, state_digest)
                    if key in seen:
                        continue
                    seen.add(key)
                    if mesh_plan:
                        mesh.append((root, state_path, mesh_path, pixel_path))
                    else:
                        mesh.append((root, wine_path(state_path), wine_path(mesh_path),
                                     wine_path(pixel_path) if pixel_path else None))
            except (TypeError, KeyError, ValueError, OSError) as exc:
                raise ValueError(f"used-pso.jsonl line {line_num}: {exc}") from exc
    return compute, mesh, skipped


def run_batch(wine, warmer, env, args):
    result = subprocess.run([str(wine), str(warmer), *args], env=env, check=False)
    return result.returncode != 0


def mesh_batches(mesh):
    """Keep the original order and bound each Wine command line."""
    batch = []
    size = 0
    for root, state, shader, pixel in mesh:
        entry = [state, shader, pixel or "-"]
        added = sum(len(arg) + 3 for arg in entry)
        if batch and (root != batch[1] or size + added >= 16000):
            yield batch
            batch = []
        if not batch:
            batch = ["mesh-batch", root]
            size = len(root) + 16
        batch.extend(entry)
        size += added
    if batch:
        yield batch


def canonical_mesh_state(path):
    fixed = bytearray(path.read_bytes())
    if len(fixed) != 500 or struct.unpack_from("<I", fixed)[0] != 1:
        raise ValueError(f"{path} has an unknown state layout")
    if struct.unpack_from("<I", fixed, 4)[0] > 1 or struct.unpack_from("<I", fixed, 12)[0] > 8:
        raise ValueError(f"{path} has an invalid graphics state")
    # XS_OBSERVED_GFX_VERSION 1. Only the ABI padding after each byte-sized
    # render-target write mask and before FrontFace can be ignored.
    for i in range(8):
        fixed[121 + 40 * i:124 + 40 * i] = bytes(3)
    fixed[466:468] = bytes(2)
    return bytes(fixed)


def mesh_identity(job):
    root, state, mesh, pixel = job
    # read_capture has verified the full SHA-256 names of the shader blobs.
    # Root names are shorter fingerprints and state blobs include ABI padding.
    return (root.read_bytes(), canonical_mesh_state(state), mesh.stem, pixel.stem if pixel else "")


def write_mesh_plan(path, jobs):
    """Pack verified guest inputs, never host handles, addresses or compiled driver data."""
    body = bytearray()
    seen = set()
    for root, state, mesh, pixel in jobs:
        fixed = canonical_mesh_state(state)
        parts = []
        for src in (root, mesh, pixel):
            if src is None:
                parts.append(b"")
                continue
            data = src.read_bytes()
            if len(data) < 32 or len(data) % 4 or data[:4] != b"DXBC":
                raise ValueError(f"{src} is not a DWORD-aligned DXBC container")
            declared, count = struct.unpack_from("<II", data, 24)
            if declared != len(data) or not 1 <= count <= (len(data) - 32) // 4:
                raise ValueError(f"{src} has invalid container bounds")
            parts.append(data)
        # Captures have separate directories and may reuse root filenames.
        # Keep the first occurrence of each complete pipeline in input order.
        key = (fixed, *parts)
        if key in seen:
            continue
        seen.add(key)
        if len(seen) > 256:
            raise ValueError("mesh plan exceeds 256 records, narrow the capture with --world-only")
        if 48 + len(body) + 512 + sum(map(len, parts)) > 16 * 1024 * 1024:
            raise ValueError("mesh plan exceeds 16 MiB")
        body.extend(struct.pack("<III", *map(len, parts)))
        body.extend(fixed)
        for part in parts:
            body.extend(part)
    if not seen:
        raise ValueError("no eligible mesh records for this plan")
    header = struct.pack("<8sII32s", b"XSMESH01", len(seen), len(body), hashlib.sha256(body).digest())
    with path.open("xb") as output:
        output.write(header)
        output.write(body)
    return len(seen)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--wine", type=Path)
    parser.add_argument("--warmer", type=Path)
    target = parser.add_mutually_exclusive_group(required=True)
    target.add_argument("--mesh-plan", type=Path,
                        help="pack an opt-in XS_MESH_PRELOAD_PATH file without running Wine")
    target.add_argument("--cache", type=Path, help="write a monolithic Vulkan pipeline cache")
    target.add_argument("--driver-cache", action="store_true",
                        help="use the normal driver cache and the current cache environment")
    parser.add_argument("--world-only", action="store_true",
                        help="only pipelines first observed after entering the 3D world")
    parser.add_argument("--exclude-loading", type=Path, action="append", default=[], metavar="CORPUS",
                        help="omit mesh pipelines observed at levels 0 or 1 in a warm capture (repeatable)")
    parser.add_argument("--tag", action="append", default=[], metavar="HHHHHHHH",
                        help="only shaders whose container bytes 4-7 match this tag")
    parser.add_argument("corpus", type=Path, nargs="+",
                        help="capture directory, or ordered capture directories for --mesh-plan")
    args = parser.parse_args()
    tags = {tag.lower() for tag in args.tag}
    try:
        if any(not re.fullmatch(r"[0-9a-f]{8}", tag) for tag in tags):
            raise ValueError("--tag expects 8 lowercase hexadecimal characters")
        if args.exclude_loading and (args.mesh_plan is None or not args.world_only):
            raise ValueError("--exclude-loading requires --mesh-plan and --world-only")
        if args.mesh_plan is not None:
            mesh = []
            skipped = 0
            loading = set()
            for corpus in args.exclude_loading:
                _, jobs, _ = read_capture(corpus, tags, mesh_plan=True, loading_only=True)
                loading.update(map(mesh_identity, jobs))
            for corpus in args.corpus:
                _, jobs, rejected = read_capture(corpus, tags, args.world_only, True)
                mesh.extend(job for job in jobs if not loading or mesh_identity(job) not in loading)
                skipped += rejected
            count = write_mesh_plan(args.mesh_plan, mesh)
            print(f"packed {count} mesh pipelines, skipped {skipped} ineligible records")
            return 0
        if len(args.corpus) != 1:
            raise ValueError("multiple captures require --mesh-plan")
        for tool in (args.wine, args.warmer):
            if not tool or not tool.is_file():
                raise ValueError("warming requires --wine and --warmer pointing to existing files")
        compute, mesh, skipped = read_capture(args.corpus[0], tags, args.world_only)
        if not compute and not mesh:
            raise ValueError("used-pso.jsonl has no pipelines to compile"
                             + (f" ({skipped} mesh pipelines skipped)" if skipped else ""))
        env = dict(os.environ, XS_PRECOMPILE="1")
        if args.driver_cache:
            env["XS_VK_PIPELINE_CACHE"] = "0"
            env.pop("XS_VK_PIPELINE_CACHE_PATH", None)
        else:
            args.cache.parent.mkdir(parents=True, exist_ok=True)
            env.update(XS_VK_PIPELINE_CACHE="1", XS_VK_PIPELINE_CACHE_PATH=wine_path(args.cache))
        env.pop("XS_VK_PIPELINE_CACHE_READ_ONLY", None)
        env.pop("XS_CORPUS_DIR", None)
        env.pop("XS_MESH_PRELOAD_PATH", None)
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
        if args.driver_cache:
            for argv in mesh_batches(mesh):
                failed |= run_batch(args.wine.resolve(), args.warmer.resolve(), env, argv)
        else:
            for root, state, mesh_shader, pixel in mesh:
                argv = ["mesh", root, state, mesh_shader]
                if pixel:
                    argv.append(pixel)
                failed |= run_batch(args.wine.resolve(), args.warmer.resolve(), env, argv)
        if args.cache and (not args.cache.is_file() or not args.cache.stat().st_size):
            raise ValueError(f"Wine did not create a pipeline cache at {args.cache}")
        if skipped:
            print(f"skipped {skipped} mesh pipelines with an input layout", file=sys.stderr)
    except (ValueError, OSError) as exc:
        print(exc, file=sys.stderr)
        return 1
    return int(failed)


if __name__ == "__main__":
    sys.exit(main())
