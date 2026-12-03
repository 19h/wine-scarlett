#!/usr/bin/env python3
"""Inspect initial contents and buffer memory in a RenderDoc 1.47 Vulkan capture."""

import argparse
import ctypes
import struct
from pathlib import Path


BLOCK_SIZE = 1024 * 1024
SECTION_HEADER = struct.Struct("<IIQQQII")
INITIAL_CONTENTS = 3
CAPTURE_SCOPE = 5
DEVICE_MEMORY = 5
IMAGE = 8
BIND_BUFFER_MEMORY = 1042
BIND_BUFFER_MEMORY_2 = 1102
COPY_BUFFER = 1064
COPY_BUFFER_2 = 1153


def read_exact(source, size):
    data = source.read(size)
    if len(data) != size:
        raise ValueError(f"Truncated RDC at file offset {source.tell()}")
    return data


class FrameSection:
    def __init__(self, source):
        magic, version, header_size = struct.unpack("<QII", read_exact(source, 16))
        if (magic, version) != (0x434f4452, 0x102) or header_size < 16:
            raise ValueError("Unsupported RDC header")
        source.seek(header_size)
        binary, kind, compressed_size, self.size, version, flags, name_length = (
            SECTION_HEADER.unpack(read_exact(source, SECTION_HEADER.size))
        )
        if (binary, kind, version, flags) != (0, 1, 0x20, 2):
            raise ValueError("Expected an LZ4-compressed RenderDoc 1.47 Vulkan frame section")
        source.seek(name_length, 1)
        self.source = source
        self.end = source.tell() + compressed_size
        self.position = 0
        self.block_offset = 0
        self.block_size = 0
        self.block = ctypes.create_string_buffer(BLOCK_SIZE)
        self.previous_block = ctypes.create_string_buffer(BLOCK_SIZE)
        self.lz4 = ctypes.CDLL("liblz4.so.1")
        self.decode = self.lz4.LZ4_decompress_safe_usingDict
        self.decode.argtypes = [ctypes.c_char_p, ctypes.c_void_p, ctypes.c_int,
                                ctypes.c_int, ctypes.c_void_p, ctypes.c_int]
        self.decode.restype = ctypes.c_int

    def refill(self):
        if self.end - self.source.tell() < 4:
            raise ValueError("Truncated RDC LZ4 stream")
        size, = struct.unpack("<I", read_exact(self.source, 4))
        if not 0 < size <= min(self.end - self.source.tell(), BLOCK_SIZE + 4128):
            raise ValueError("Invalid RDC LZ4 block length")
        data = read_exact(self.source, size)
        self.block, self.previous_block = self.previous_block, self.block
        dict_size = min(self.block_size, 65536)
        dictionary = ctypes.byref(self.previous_block, self.block_size - dict_size)
        self.block_size = self.decode(data, self.block, size, BLOCK_SIZE, dictionary, dict_size)
        if self.block_size <= 0 or self.block_size > self.size - self.position:
            raise ValueError("Invalid RDC LZ4 block")
        self.block_offset = 0

    def take(self, size, collect=True):
        if not 0 <= size <= self.size - self.position:
            raise ValueError(f"Invalid frame section extent at {self.position}")
        data = bytearray() if collect else None
        while size:
            if self.block_offset == self.block_size:
                self.refill()
            used = min(size, self.block_size - self.block_offset)
            if collect:
                data += self.block[self.block_offset:self.block_offset + used]
            self.block_offset += used
            self.position += used
            size -= used
        return data

    def seek_forward(self, offset):
        self.take(offset - self.position, collect=False)

    def align(self):
        self.take(-self.position % 64, collect=False)

    def next_chunk(self):
        flags = int.from_bytes(self.take(4), "little")
        kind = flags & 0xffff
        if not kind or flags >> 21:
            raise ValueError(f"Invalid chunk header at {self.position - 4}")
        if flags & 0x10000:
            frames = int.from_bytes(self.take(4), "little")
            self.take(frames * 8, collect=False)
        self.take(((flags >> 17) & 7).bit_count() * 8, collect=False)
        size = int.from_bytes(self.take(8 if flags & 0x100000 else 4), "little")
        return kind, self.position + size


def write_slice(frame, chunk_end, resource_kind, offset, size, path):
    if resource_kind not in (DEVICE_MEMORY, IMAGE):
        raise ValueError(f"Unsupported resource type {resource_kind} for {path}")
    sparse, expected, stored = struct.unpack("<BQQ", frame.take(17))
    frame.align()
    if sparse or expected != stored or frame.position + stored > chunk_end:
        raise ValueError(f"Unsupported initial contents encoding for {path}")
    if size is None:
        size = stored
    if offset + size > stored:
        raise ValueError(f"Requested bytes {offset}+{size} exceed the resource's {stored} bytes")
    frame.take(offset, collect=False)
    target = path.open("xb")
    try:
        with target:
            while size:
                used = min(size, BLOCK_SIZE)
                target.write(frame.take(used))
                size -= used
    except BaseException:
        path.unlink(missing_ok=True)
        raise


def extract(capture, requests):
    pending = requests.copy()
    with capture.open("rb") as source:
        frame = FrameSection(source)
        while pending and frame.position < frame.size:
            kind, end = frame.next_chunk()
            if kind == CAPTURE_SCOPE:
                break
            if kind == INITIAL_CONTENTS:
                resource_kind, resource = struct.unpack("<IQ", frame.take(12))
                if resource in pending:
                    offset, size, path = pending.pop(resource)
                    write_slice(frame, end, resource_kind, offset, size, path)
            frame.seek_forward(end)
            frame.align()
    if pending:
        raise ValueError("No initial contents for resource IDs " + ", ".join(map(str, pending)))


def read_buffer_copy(frame, end, kind, resources, offset):
    copy2 = kind == COPY_BUFFER_2
    header_size = 41 if copy2 else 36
    region_size = 29 if copy2 else 24
    if end - frame.position < header_size:
        raise ValueError(f"Truncated buffer copy at capture offset {offset}")
    header = frame.take(header_size)
    if copy2 and header[12]:
        raise ValueError(f"Extended VkCopyBufferInfo2 at capture offset {offset}")
    command, = struct.unpack_from("<Q", header)
    source, destination, count, array_size = struct.unpack_from("<QQIQ", header, 13 if copy2 else 8)
    if count != array_size or count * region_size > end - frame.position:
        raise ValueError(f"Invalid buffer copy regions at capture offset {offset}")
    if source not in resources and destination not in resources:
        return
    for _ in range(count):
        data = frame.take(region_size)
        if copy2 and data[4]:
            raise ValueError(f"Extended VkBufferCopy2 at capture offset {offset}")
        source_offset, destination_offset, size = struct.unpack_from("<QQQ", data, 5 if copy2 else 0)
        yield offset, command, source, destination, source_offset, destination_offset, size


def buffer_copies(capture, resources):
    with capture.open("rb") as source:
        frame = FrameSection(source)
        start = None
        while frame.position < frame.size:
            offset = frame.position
            kind, end = frame.next_chunk()
            if start is not None and kind in (COPY_BUFFER, COPY_BUFFER_2):
                yield from read_buffer_copy(frame, end, kind, resources, offset - start)
            frame.seek_forward(end)
            frame.align()
            if kind == CAPTURE_SCOPE:
                start = frame.position
    if start is None:
        raise ValueError("No frame scope in capture")


def read_buffer_bindings(frame, end, kind):
    if kind == BIND_BUFFER_MEMORY:
        if end - frame.position < 32:
            raise ValueError("Truncated buffer memory binding")
        _, buffer, memory, offset = struct.unpack("<4Q", frame.take(32))
        yield buffer, memory, offset
        return

    if end - frame.position < 20:
        raise ValueError("Truncated buffer memory binding header")
    _, count, array_size = struct.unpack("<QIQ", frame.take(20))
    if count != array_size or count * 29 > end - frame.position:
        raise ValueError("Invalid buffer memory binding array")
    for _ in range(count):
        record = frame.take(29)
        if record[4]:
            raise ValueError("Extended VkBindBufferMemoryInfo")
        yield struct.unpack_from("<3Q", record, 5)


def buffer_bindings(capture, resources):
    remaining = set(resources)
    with capture.open("rb") as source:
        frame = FrameSection(source)
        while frame.position < frame.size:
            kind, end = frame.next_chunk()
            if kind == CAPTURE_SCOPE:
                return
            if kind in (BIND_BUFFER_MEMORY, BIND_BUFFER_MEMORY_2):
                for buffer, memory, offset in read_buffer_bindings(frame, end, kind):
                    if buffer in remaining:
                        remaining.remove(buffer)
                        yield buffer, memory, offset
                if not remaining:
                    return
            frame.seek_forward(end)
            frame.align()
    raise ValueError("No frame scope in capture")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("capture", type=Path)
    modes = parser.add_mutually_exclusive_group(required=True)
    modes.add_argument("--extract", nargs=2, action="append", metavar=("ID[:OFFSET:SIZE]", "OUTPUT"))
    modes.add_argument("--buffer-copies", nargs="+", type=int, metavar="ID")
    modes.add_argument("--buffer-bindings", nargs="+", type=int, metavar="ID")
    args = parser.parse_args()
    if args.buffer_copies or args.buffer_bindings:
        resources = set(args.buffer_copies or args.buffer_bindings)
        if any(not 0 < resource < 1 << 64 for resource in resources):
            parser.error("Expected positive Vulkan resource IDs")
        if args.buffer_copies:
            header = "offset\tcommand\tsource\tdestination\tsource_offset\tdestination_offset\tsize"
            records = buffer_copies(args.capture, resources)
        else:
            header = "buffer\tmemory\tmemory_offset"
            records = buffer_bindings(args.capture, resources)
        try:
            print(header)
            for record in records:
                print(*record, sep="\t")
        except (OSError, ValueError) as error:
            parser.exit(1, f"{error}\n")
        return

    requests = {}
    outputs = set()
    for spec, output in args.extract:
        try:
            fields = list(map(int, spec.split(":")))
            if len(fields) == 1:
                resource, offset, size = fields[0], 0, None
            else:
                resource, offset, size = fields
                if offset < 0 or size <= 0:
                    raise ValueError
            if resource <= 0 or resource in requests:
                raise ValueError
        except ValueError:
            parser.error(f"Invalid or duplicate resource request {spec!r}")
        path = Path(output).resolve()
        if path in outputs or path.exists():
            parser.error(f"Output already exists or was requested twice: {path}")
        outputs.add(path)
        requests[resource] = (offset, size, path)
    try:
        extract(args.capture, requests)
    except (OSError, ValueError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
