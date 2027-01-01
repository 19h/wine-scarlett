#!/usr/bin/env python3
"""Exercise FSSM mesh plane exports through xs_shaderc. No game files needed."""

import argparse
import hashlib
import json
from pathlib import Path
import re
import struct
import subprocess


def cases():
    # Disabled, low, high only, both vectors with misc, cull only,
    # missing export, and a high plane without its source vector.
    for ctrl in (0, 0x400001, 0x40000f, 0x800080, 0xe02481, 0x400500, 0x400802, 0x400581):
        code = []
        target = 13
        if ctrl & 1 << 21:
            target += 1
        for group in range(2):
            if ctrl != 0x400802 and ctrl & 1 << (22 + group):
                channels = ((ctrl | ctrl >> 8) >> (4 * group)) & 15
                # Read v0 (lane index) in every channel so the real exports
                # are distinguishable from constant zero initialization.
                code.extend([0xf8000000 | target << 4 | channels, 0])
                target += 1
        # EXP POS0 (done), S_ENDPGM
        code.extend([0xf80008cf, 0x03020100, 0xbf810000])
        blob = bytearray(0x610)
        struct.pack_into("<4sI", blob, 0, b"FSSM", 6)
        struct.pack_into("<Q", blob, 0x10 + 0x48, 0x80)
        struct.pack_into("<QQ", blob, 0x90, 0x600, len(code) * 4)
        struct.pack_into("<I", blob, 0x90 + 0x14, 1 << 5)
        stage = 0x90 + 0x54
        struct.pack_into("<I", blob, stage + 0x194, ctrl)
        struct.pack_into("<HHHBB", blob, stage + 0x448, 32, 32, 32, 0, 2)
        blob.extend(struct.pack(f"<{len(code)}I", *code))
        sha = hashlib.sha256(blob).hexdigest()
        yield ctrl, blob, dict(sha256=sha, key=sha[:32], stage=7, a8=1 << 31, rs="0" * 16, rs_bytes=0)


def generate(root):
    (root / "blobs").mkdir(parents=True, exist_ok=True)
    with (root / "manifest.jsonl").open("x") as manifest:
        for _, blob, record in cases():
            (root / "blobs" / (record["sha256"] + ".bin")).write_bytes(blob)
            print(json.dumps(record, separators=(",", ":")), file=manifest)


def check(root):
    for ctrl, _, record in cases():
        path = root / "spv" / (record["key"] + ".spv")
        subprocess.run(["spirv-val", "--target-env", "vulkan1.3", path], check=True)
        text = subprocess.check_output(["spirv-dis", path], text=True)
        # Match stores into the nested arrays of the per-vertex output block.
        members = dict(re.findall(r"OpMemberDecorate %\S+ (\d+) BuiltIn ((?:Clip|Cull)Distance)", text))
        writes = re.findall(r"(%\S+) = OpAccessChain %_ptr_Output_float %\S+ %\S+ %uint_(\d+) %uint_(\d+)", text)
        stores = re.findall(r"OpStore (%\S+) (%\S+)", text)
        planes = {ptr: (members[member], int(i)) for ptr, member, i in writes if member in members}
        for shift, name in ((0, "ClipDistance"), (8, "CullDistance")):
            count = (ctrl >> shift & 255).bit_count()
            actual = {planes[ptr][1] for ptr, _ in stores if ptr in planes and planes[ptr][0] == name}
            if actual != set(range(count)) or (name in members.values()) != bool(count):
                raise ValueError(f"{ctrl:#x} {name} expected {count} planes, got {actual}")
            channels = [bit for bit in range(8) if ctrl & 1 << (shift + bit)]
            for i, channel in enumerate(channels):
                values = [value for ptr, value in stores if planes.get(ptr) == (name, i)]
                exported = ctrl != 0x400802 and bool(ctrl & 1 << (22 + channel // 4))
                if (values[-1] != "%float_0") != exported:
                    raise ValueError(f"{ctrl:#x} {name}[{i}] unexpected final store {values}")
        print(f"PASS {ctrl:#08x}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("generate", "check"))
    parser.add_argument("directory", type=Path)
    args = parser.parse_args()
    (generate if args.action == "generate" else check)(args.directory)
