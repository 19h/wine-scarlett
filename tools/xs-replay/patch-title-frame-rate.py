#!/usr/bin/env python3
"""Create a separate benchmark copy of Scarlett title build 930.048.020-vb_sub_story."""

import argparse
import hashlib
from pathlib import Path
import stat
import struct


TITLE_TIMESTAMP = 0x6AF783D4
FRAME_RATE_LOADS = (
    (0x1E0FC62, 56, "9a390e396e2db6d5849327af8502ea08ea5421fbcaa4c3b834fb2c4d979b6cd2"),
    (0x224359A, 58, "742c6c4f1ae9012276a7ff5502bae39eb7fdbbd3efde3206b3d6a69079ca2a72"),
)
SIMULATION_RATE = (0x2241FDB, 25, "fd4a1174ce201b51d63dce679dd187d463339f225252d56d221ec97217cfb62a")


def patch_image(image, rate):
    if not 1 <= rate <= 1000:
        raise ValueError("The frame rate must be between 1 and 1000.")
    if image[:2] != b"MZ":
        raise ValueError("Expected the Scarlett executable.")
    pe, = struct.unpack_from("<I", image, 0x3C)
    signature, machine, sections, timestamp = struct.unpack_from("<4sHHI", image, pe)
    optional_size, = struct.unpack_from("<H", image, pe + 20)
    text = pe + 24 + optional_size
    name, virtual_size, text_rva, raw_size, raw_offset = struct.unpack_from("<8sIIII", image, text)
    if (signature, machine, timestamp, name, text_rva, raw_offset) != (
            b"PE\0\0", 0x8664, TITLE_TIMESTAMP, b".text\0\0\0", 0x1000, 0x400) or not sections:
        raise ValueError("The executable does not have the supported Scarlett image layout.")

    offsets = []
    for rva, length, expected in (*FRAME_RATE_LOADS, SIMULATION_RATE):
        relative = rva - text_rva
        offset = raw_offset + relative
        if (relative + length > min(virtual_size, raw_size)
                or hashlib.sha256(image[offset:offset + length]).hexdigest() != expected):
            raise ValueError(f"The frame-rate instructions at RVA {rva:#x} do not match.")
        offsets.append(offset)

    # Both graphics-settings paths derive the cap in microseconds from EAX.
    set_rate = b"\xb8" + struct.pack("<I", rate) + b"\x90"
    for offset in offsets[:2]:
        image[offset:offset + len(set_rate)] = set_rate

    # Always take the numeric simulation-rate path, including when the
    # original setting is zero. Keep its settings getter and conversion.
    simulation = offsets[2]
    image[simulation + 7:simulation + 9] = b"\x66\x90"
    image[simulation + 14:simulation + 14 + len(set_rate)] = set_rate


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--fps", type=int, required=True)
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    try:
        image = bytearray(args.source.read_bytes())
        patch_image(image, args.fps)
        with args.output.open("xb") as output:
            output.write(image)
        args.output.chmod(stat.S_IMODE(args.source.stat().st_mode))
    except (OSError, ValueError, struct.error) as error:
        parser.error(str(error))
    print(f"Use XS_FRAME_INTERVAL_US={round(1_000_000 / args.fps)} with this copy.")


if __name__ == "__main__":
    main()
