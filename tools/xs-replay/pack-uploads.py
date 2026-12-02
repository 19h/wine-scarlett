"""Store duplicate GFXReconstruct upload blocks once in a replayable asset file."""

import argparse
import hashlib
import os
import struct
import sys
from pathlib import Path


FILE_HEADER = struct.Struct('<4sIII')
BLOCK_HEADER = struct.Struct('<QI')
METADATA = 3
COMPRESSED = 1 << 31
FILL_MEMORY = (1 << 16) | 2
EXECUTE_BLOCKS = (1 << 16) | 34
REFERENCE = struct.Struct('<IQIqI')
FILL_TAG = struct.pack('<I', FILL_MEMORY)
THREAD_ID = struct.Struct('<Q')
UPLOAD_PREFIX_SIZE = BLOCK_HEADER.size + len(FILL_TAG)
CHUNK_SIZE = 1024 * 1024
MIN_UPLOAD_SIZE = 16 * 1024
MAX_UPLOAD_SIZE = 512 * CHUNK_SIZE


def file_header(source):
    raw = source.read(FILE_HEADER.size)
    if len(raw) != FILE_HEADER.size:
        raise ValueError('Missing GFXReconstruct header')
    magic, major, minor, count = FILE_HEADER.unpack(raw)
    if magic != b'GFXR' or (major, minor) != (0, 1) or count > 32:
        raise ValueError('Expected GFXReconstruct trace format 0.1')
    options = source.read(count * 8)
    if len(options) != count * 8:
        raise ValueError('Incomplete GFXReconstruct file options')
    return raw + options


def copy_bytes(source, target, size):
    while size:
        chunk = source.read(min(size, CHUNK_SIZE))
        if not chunk:
            break
        target.write(chunk)
        size -= len(chunk)
    return size == 0


def asset_path(trace):
    return trace.with_suffix('.uploads.gfxa')


def identical_at(assets, offset, block):
    # pread preserves the append position of the buffered writer.
    assets.flush()
    return all(os.pread(assets.fileno(), min(CHUNK_SIZE, len(block) - i), offset + i)
               == block[i:i + CHUNK_SIZE] for i in range(0, len(block), CHUNK_SIZE))


def pack(source, trace, assets, asset_name, max_bytes):
    def require_room(size):
        if max_bytes and trace.tell() + assets.tell() + size > max_bytes:
            raise ValueError(f'Packed trace and assets reached the {max_bytes:,}-byte limit')

    header = file_header(source)
    require_room(2 * len(header))
    trace.write(header)
    assets.write(header)
    offsets = {}
    duplicate_bytes = 0
    uploads = 0
    complete = True
    while raw := source.read(BLOCK_HEADER.size):
        if len(raw) != BLOCK_HEADER.size:
            require_room(len(raw))
            trace.write(raw)
            complete = False
            break
        size, kind = BLOCK_HEADER.unpack(raw)
        tag = b''
        if kind & ~COMPRESSED == METADATA and MIN_UPLOAD_SIZE <= size <= MAX_UPLOAD_SIZE:
            tag = source.read(4)
        if tag != FILL_TAG:
            require_room(len(raw) + size)
            trace.write(raw + tag)
            if not copy_bytes(source, trace, size - len(tag)):
                complete = False
                break
            continue

        prefix = raw + tag
        block = bytearray(len(raw) + size)
        block[:len(prefix)] = prefix
        payload = memoryview(block)[len(prefix):]
        received = source.readinto(payload)
        if received != len(payload):
            length = len(prefix) + received
            require_room(length)
            trace.write(memoryview(block)[:length])
            complete = False
            break

        # Vulkan replay ignores the upload thread. Keep it in the reference for expansion.
        thread_id, = THREAD_ID.unpack_from(payload)
        THREAD_ID.pack_into(payload, 0, 0)
        digest = hashlib.sha256(block).digest()
        offset = offsets.get(digest)
        reference_size = BLOCK_HEADER.size + REFERENCE.size + len(asset_name)
        if offset is not None and identical_at(assets, offset, block):
            require_room(reference_size)
            duplicate_bytes += len(block)
        else:
            require_room(reference_size + len(block))
            offset = assets.tell()
            assets.write(block)
            offsets[digest] = offset

        trace.write(BLOCK_HEADER.pack(REFERENCE.size + len(asset_name), METADATA))
        trace.write(REFERENCE.pack(EXECUTE_BLOCKS, thread_id, 1, offset, len(asset_name)))
        trace.write(asset_name)
        uploads += 1

    print(f'{uploads:,} uploads, {len(offsets):,} unique blocks, {duplicate_bytes:,} duplicate bytes saved',
          file=sys.stderr)
    return complete


def expand(source, assets, target, asset_name):
    header = file_header(source)
    if file_header(assets) != header:
        raise ValueError('Upload asset file has a different GFXReconstruct header')
    target.write(header)
    while raw := source.read(BLOCK_HEADER.size):
        if len(raw) != BLOCK_HEADER.size:
            target.write(raw)
            break
        size, kind = BLOCK_HEADER.unpack(raw)
        if kind == METADATA and size == REFERENCE.size + len(asset_name):
            data = source.read(size)
            if len(data) == size:
                tag, thread_id, count, offset, length = REFERENCE.unpack_from(data)
                if (tag, count, length, data[REFERENCE.size:]) == (EXECUTE_BLOCKS, 1, len(asset_name), asset_name):
                    assets.seek(offset)
                    upload = assets.read(UPLOAD_PREFIX_SIZE + THREAD_ID.size)
                    if len(upload) != UPLOAD_PREFIX_SIZE + THREAD_ID.size:
                        raise ValueError('Incomplete upload in asset file')
                    upload_size, upload_kind = BLOCK_HEADER.unpack_from(upload)
                    upload_tag, = struct.unpack_from('<I', upload, BLOCK_HEADER.size)
                    if upload_kind & ~COMPRESSED != METADATA or upload_tag != FILL_MEMORY or upload_size < 36:
                        raise ValueError('Invalid upload in asset file')
                    target.write(upload[:UPLOAD_PREFIX_SIZE])
                    target.write(THREAD_ID.pack(thread_id))
                    if not copy_bytes(assets, target, upload_size - len(FILL_TAG) - THREAD_ID.size):
                        raise ValueError('Incomplete upload in asset file')
                    continue
            target.write(raw + data)
        else:
            target.write(raw)
            if not copy_bytes(source, target, size):
                break


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest='operation', required=True)
    encode = commands.add_parser('pack', help='Read a regular trace or a named pipe')
    encode.add_argument('source', type=Path)
    encode.add_argument('trace', type=Path)
    encode.add_argument('--max-bytes', type=int, default=0, help='Combined trace and asset file size limit')
    encode.add_argument('--allow-incomplete', action='store_true', help='Preserve a truncated final block')
    decode = commands.add_parser('expand', help='Restore the original stream on stdout')
    decode.add_argument('trace', type=Path)
    args = parser.parse_args()
    assets = asset_path(args.trace)
    name = os.fsencode(assets.name)
    try:
        if args.operation == 'expand':
            with args.trace.open('rb') as trace, assets.open('rb') as stream:
                expand(trace, stream, sys.stdout.buffer, name)
        else:
            with args.trace.open('xb') as trace, assets.open('x+b') as stream, args.source.open('rb') as source:
                complete = pack(source, trace, stream, name, args.max_bytes)
                if not complete and not args.allow_incomplete:
                    raise ValueError('Capture ended inside a block')
    except (OSError, ValueError) as error:
        parser.exit(1, f'{error}\n')


if __name__ == '__main__':
    main()
