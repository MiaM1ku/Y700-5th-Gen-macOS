#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Recover the fixed framebuffer mailbox and save only a CRC-verified grayscale or RGB332 frame."""
import argparse
import json
from pathlib import Path
import struct
import tempfile
import zlib

REGION_BYTES = 0xA0000
COPIES = 17
STRIDE = 0x9000
RECORD_OFFSET = 0x200
FORMATS = {1: 'GRAY8', 2: 'GRAY8_RLE', 3: 'RGB332', 4: 'RGB332_RLE'}
HEADER = struct.Struct('<8s6I2Q4I')


def vote(normal, complement, label):
    """Count only bits where a stored value and its complement disagree."""
    output = bytearray(len(normal[0]))
    erased = [0] * COPIES
    valid_histogram = [0] * (COPIES + 1)
    for index in range(len(output)):
        values = [copy[index] for copy in normal]
        valid = [value ^ complement[copy][index] for copy, value in enumerate(values)]
        for copy, mask in enumerate(valid):
            erased[copy] += 8 - mask.bit_count()
        result = 0
        for bit in range(8):
            count = sum((mask >> bit) & 1 for mask in valid)
            ones = sum(((value & mask) >> bit) & 1 for value, mask in zip(values, valid))
            if count == 0:
                raise ValueError(f'{label} has no valid votes at byte {index}, bit {bit}')
            if 2 * ones == count:
                raise ValueError(f'{label} has tied votes at byte {index}, bit {bit}')
            valid_histogram[count] += 1
            if 2 * ones > count:
                result |= 1 << bit
        output[index] = result
    return bytes(output), {'erased_bits_per_pair': erased, 'valid_vote_histogram': valid_histogram}


def read_copies(snapshot, offset, length):
    return [snapshot[copy * STRIDE + RECORD_OFFSET + offset:
                     copy * STRIDE + RECORD_OFFSET + offset + length]
            for copy in range(COPIES)]


def decode_rle(payload, pixel_count):
    """Expand count/value pairs only after the encoded payload CRC passed."""
    if len(payload) % 2:
        raise ValueError('RLE payload has odd length')
    pixels = bytearray()
    for index in range(0, len(payload), 2):
        count, value = payload[index:index + 2]
        if count == 0:
            raise ValueError('RLE payload has zero count')
        if len(pixels) + count > pixel_count:
            raise ValueError('RLE payload exceeds expected pixels')
        pixels.extend(bytes([value]) * count)
    if len(pixels) != pixel_count:
        raise ValueError('RLE payload has fewer than expected pixels')
    return bytes(pixels)


def decode(snapshot, boot_tag=None):
    if len(snapshot) != REGION_BYTES:
        raise ValueError(f'snapshot is {len(snapshot)} bytes, expected {REGION_BYTES}')
    headers = read_copies(snapshot, 0, HEADER.size)
    header, header_votes = vote(headers, read_copies(snapshot, HEADER.size, HEADER.size), 'header')
    fields = HEADER.unpack(header)
    (magic, version, header_bytes, width, height, payload_bytes, payload_crc,
     actual_tag, ticks, row_bytes, pixel_format, copies, header_crc) = fields
    if zlib.crc32(header[:60]) != header_crc:
        raise ValueError('header CRC32 mismatch after complementary-pair vote')
    if (magic, version) not in ((b'BALDURFB2', 2), (b'BALDURFB3', 3)) or header_bytes != HEADER.size:
        raise ValueError('unsupported framebuffer record')
    if pixel_format not in (FORMATS if version == 3 else (1,)) or copies != COPIES or not (1 <= width <= 1024 and 1 <= height <= 1024):
        raise ValueError('invalid framebuffer format or geometry')
    if row_bytes != width or payload_bytes == 0:
        raise ValueError('invalid framebuffer row or payload size')
    if pixel_format in (1, 3) and payload_bytes != width * height:
        raise ValueError('invalid raw framebuffer payload size')
    if 2 * (HEADER.size + payload_bytes) > STRIDE - RECORD_OFFSET:
        raise ValueError('framebuffer payload exceeds its slot')
    if boot_tag is not None and actual_tag != boot_tag:
        raise ValueError(f'boot tag mismatch: got {actual_tag:#x}, expected {boot_tag:#x}')
    payloads = read_copies(snapshot, 2 * HEADER.size, payload_bytes)
    complements = read_copies(snapshot, 2 * HEADER.size + payload_bytes, payload_bytes)
    payload, payload_votes = vote(payloads, complements, 'payload')
    if zlib.crc32(payload) != payload_crc:
        raise ValueError('payload CRC32 mismatch after complementary-pair vote')
    pixels = decode_rle(payload, width * height) if pixel_format in (2, 4) else payload
    report = {
        'width': width, 'height': height, 'row_bytes': row_bytes, 'format': FORMATS[pixel_format],
        'version': version, 'decoded_bytes': len(pixels),
        'payload_bytes': payload_bytes, 'boot_tag': f'{actual_tag:#x}', 'capture_ticks': ticks,
        'header_crc32': f'{header_crc:08x}', 'payload_crc32': f'{payload_crc:08x}',
        'header_votes': header_votes, 'payload_votes': payload_votes,
    }
    return pixels, report


def save_png(pixels, report, destination):
    from PIL import Image
    destination = Path(destination)
    destination.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='.frame-', dir=destination.parent) as temporary:
        temporary_png = Path(temporary) / 'frame.png'
        size = (report['width'], report['height'])
        if report['format'] in ('RGB332', 'RGB332_RLE'):
            frame = Image.frombytes('P', size, pixels)
            palette = []
            for value in range(256):
                red, green, blue = value >> 5, (value >> 2) & 7, value & 3
                palette.extend(((red * 255 + 3) // 7, (green * 255 + 3) // 7, blue * 85))
            frame.putpalette(palette)
            frame = frame.convert('RGB')
        else:
            frame = Image.frombytes('L', size, pixels)
        frame.save(temporary_png)
        temporary_png.replace(destination)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('snapshot', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('--boot-tag', required=True, type=lambda value: int(value, 0))
    args = parser.parse_args()
    try:
        pixels, report = decode(args.snapshot.read_bytes(), args.boot_tag)
    except (OSError, ValueError) as error:
        parser.exit(2, f'frame rejected: {error}\n')
    save_png(pixels, report, args.output)
    report['output'] = str(args.output.resolve())
    print(json.dumps(report, indent=2))


if __name__ == '__main__':
    main()
