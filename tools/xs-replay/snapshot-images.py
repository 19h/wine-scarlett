"""Inspect captured Vulkan image initialization packets without starting Vulkan."""

import argparse
import json
import struct
import subprocess
from pathlib import Path

import numpy as np
from PIL import Image, ImageDraw


# GFXReconstruct's Vulkan trace format 0.1 uses little-endian structs packed to four bytes.
BLOCK_HEADER = struct.Struct('<QI')
IMAGE_HEADER = struct.Struct('<IQQQQIII')
METADATA = 3
COMPRESSED = 1 << 31
VULKAN_INIT_IMAGE = (1 << 16) | 8

FORMATS = {
    'VK_FORMAT_R8G8B8A8_UNORM': 'RGBA',
    'VK_FORMAT_R8G8B8A8_SRGB': 'RGBA',
    'VK_FORMAT_B8G8R8A8_UNORM': 'BGRA',
    'VK_FORMAT_B8G8R8A8_SRGB': 'BGRA',
    'VK_FORMAT_A2B10G10R10_UNORM_PACK32': 'A2B10',
    'VK_FORMAT_R16G16B16A16_SFLOAT': 'RGBA16F',
    'VK_FORMAT_D32_SFLOAT': 'D32F',
    'VK_FORMAT_D32_SFLOAT_S8_UINT': 'D32F',
    'VK_FORMAT_R32_SFLOAT': 'D32F',
}


def image_inventory(converter, trace):
    process = subprocess.Popen([converter, '--format', 'jsonl', '--output', 'stdout',
                                '--frame-range', '0', '--log-level', 'error', trace],
                               stdout=subprocess.PIPE, text=True)
    with process.stdout:
        images = {}
        swapchains = {}
        for line in process.stdout:
            row = json.loads(line).get('function', {})
            name, args = row.get('name'), row.get('args', {})
            match name:
                case 'vkCreateSwapchainKHR':
                    info = args['pCreateInfo']
                    swapchains[args['pSwapchain']] = (info['imageExtent']['width'],
                                                     info['imageExtent']['height'], info['imageFormat'])
                case 'vkGetSwapchainImagesKHR':
                    extent = swapchains.get(args['swapchain'])
                    if extent:
                        for handle in args['pSwapchainImages'] or []:
                            images[handle] = extent
                case 'vkCreateImage':
                    info = args['pCreateInfo']
                    extent = info['extent']
                    if info['arrayLayers'] == extent['depth'] == 1:
                        images[args['pImage']] = extent['width'], extent['height'], info['format']
    if process.wait():
        raise ValueError('GFXReconstruct could not decode the snapshot inventory')
    return images


def snapshot_images(trace, images):
    with trace.open('rb') as stream:
        version = stream.read(16)
        if len(version) != 16 or version[:4] != b'GFXR':
            raise ValueError('Expected a GFXReconstruct trace')
        major, minor, options = struct.unpack_from('<III', version, 4)
        if (major, minor) != (0, 1):
            raise ValueError('Expected GFXReconstruct trace format 0.1')
        compression = dict(struct.unpack('<II', stream.read(8)) for _ in range(options)).get(1, 0)
        if compression not in (0, 3):
            raise ValueError('Expected an uncompressed or Zstandard trace')
        end = trace.stat().st_size
        while raw := stream.read(BLOCK_HEADER.size):
            if len(raw) != BLOCK_HEADER.size:
                break
            size, kind = BLOCK_HEADER.unpack(raw)
            next_block = stream.tell() + size
            if next_block > end:
                break
            if kind & ~COMPRESSED == METADATA and size >= IMAGE_HEADER.size:
                tag, _, _, handle, length, aspect, _, levels = IMAGE_HEADER.unpack(stream.read(IMAGE_HEADER.size))
                if tag == VULKAN_INIT_IMAGE and handle in images and length and levels and aspect in (1, 2):
                    if IMAGE_HEADER.size + levels * 8 >= size:
                        raise ValueError(f'Bad mip level table for Vulkan image {handle}')
                    level_size = struct.unpack('<Q', stream.read(8))[0]
                    stream.seek((levels - 1) * 8, 1)
                    payload = stream.read(next_block - stream.tell())
                    if kind & COMPRESSED:
                        payload = subprocess.run(['zstd', '-dc'], input=payload, capture_output=True, check=True).stdout
                    if len(payload) != length or level_size > length:
                        raise ValueError(f'Bad image size for Vulkan image {handle}')
                    yield handle, payload[:level_size]
            stream.seek(next_block)


def preview(data, width, height, encoding):
    if encoding in ('RGBA', 'BGRA'):
        return Image.frombytes('RGBA', (width, height), data, 'raw', encoding).convert('RGB')
    if encoding == 'A2B10':
        words = np.frombuffer(data, dtype='<u4').reshape(height, width)
        rgb = np.stack([(words >> shift) & 1023 for shift in (0, 10, 20)], axis=-1).astype(np.float32) / 1023
    elif encoding == 'RGBA16F':
        rgb = np.frombuffer(data, dtype='<f2').reshape(height, width, 4)[..., :3].astype(np.float32)
        rgb = np.maximum(0, np.nan_to_num(rgb, nan=0.0, posinf=0.0))
        rgb = (rgb / (1 + rgb)) ** (1 / 2.2)
    else:
        depth = np.frombuffer(data, dtype='<f4').reshape(height, width)
        depth = np.maximum(np.nan_to_num(depth, nan=0.0, posinf=0.0), 1e-8)
        rgb = (np.log10(depth) + 8) / 8
    return Image.fromarray(np.uint8(np.clip(rgb, 0, 1) * 255)).convert('RGB')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('trace', type=Path)
    parser.add_argument('converter', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('--ids', nargs='+', type=int)
    args = parser.parse_args()
    candidates = image_inventory(args.converter, args.trace)
    requested = set(args.ids or [])
    selected = {handle: (width, height, FORMATS[format_name])
                for handle, (width, height, format_name) in candidates.items()
                if format_name in FORMATS and (handle in requested if requested else
                                               width >= 1280 and height >= 720 and 1.65 < width / height < 1.95)}
    args.output.mkdir(parents=True, exist_ok=True)
    tiles = []
    for handle, data in snapshot_images(args.trace, selected):
        width, height, encoding = selected[handle]
        if len(data) != width * height * (8 if encoding == 'RGBA16F' else 4):
            continue
        picture = preview(data, width, height, encoding)
        if requested:
            picture.save(args.output / f'{handle}.png')
            (args.output / f'{handle}.bin').write_bytes(data)
        thumbnail = picture.resize((224, 126), Image.Resampling.BOX)
        tiles.append((handle, encoding, thumbnail))
    if not tiles:
        raise ValueError('No matching Vulkan images were initialized in this trace')
    missing = requested.difference(handle for handle, _, _ in tiles)
    if missing:
        raise ValueError(f'No supported initialization data for images {sorted(missing)}')
    canvas = Image.new('RGB', (5 * 228, ((len(tiles) + 4) // 5) * 148), '#202020')
    pen = ImageDraw.Draw(canvas)
    for index, (handle, encoding, image) in enumerate(tiles):
        x, y = index % 5 * 228, index // 5 * 148
        canvas.paste(image, (x, y))
        pen.text((x + 4, y + 128), f'{handle}  {encoding}', fill='white')
    canvas.save(args.output / 'snapshot-images.png')


if __name__ == '__main__':
    main()
