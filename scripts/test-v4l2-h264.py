#!/usr/bin/env python3
"""Verify H.264 OUTPUT and MM21 CAPTURE on a V4L2 mem2mem decoder."""

import argparse
import ctypes as C
import fcntl
import mmap
import os
import re
import select
import time
from pathlib import Path

CAPTURE, OUTPUT, MMAP = 9, 10, 1
U32 = C.c_uint32


class Plane(C.Structure):
    _fields_ = [('bytesused', U32), ('length', U32), ('mem_offset', C.c_uint64),
                ('data_offset', U32), ('reserved', U32 * 11)]


class Buffer(C.Structure):
    _fields_ = [('index', U32), ('type', U32), ('bytesused', U32), ('flags', U32),
                ('field', U32), ('timestamp', C.c_long * 2), ('timecode', C.c_ubyte * 16),
                ('sequence', U32), ('memory', U32), ('planes', C.POINTER(Plane)),
                ('length', U32), ('reserved2', U32), ('request_fd', C.c_int)]


class Format(C.Structure):
    _fields_ = [('type', U32), ('payload', C.c_uint64 * 25)]


class RequestBuffers(C.Structure):
    _fields_ = [('count', U32), ('type', U32), ('memory', U32),
                ('capabilities', U32), ('flags', U32)]


def ioctl(fd, number, value, direction=3):
    request = (direction << 30) | (C.sizeof(value) << 16) | (ord('V') << 8) | number
    fcntl.ioctl(fd, request, value)


def set_format(fd, kind, width, height, fourcc):
    fmt = Format(type=kind)
    words = (U32 * 50).from_buffer(fmt.payload)
    words[:3] = width, height, int.from_bytes(fourcc, 'little')
    ioctl(fd, 5, fmt)
    if tuple(words[:3]) != (width, height, int.from_bytes(fourcc, 'little')):
        raise RuntimeError(f'decoder refused {width}x{height} {fourcc.decode()}')
    return words[6]  # bytesperline, plane 0


def descriptor(kind, index, count):
    planes = (Plane * count)()
    return Buffer(index=index, type=kind, memory=MMAP, planes=planes, length=count), planes


def map_queue(fd, kind, count, num_planes):
    request = RequestBuffers(count=count, type=kind, memory=MMAP)
    ioctl(fd, 8, request)
    if request.count < count:
        raise RuntimeError(f'queue {kind} returned only {request.count} buffers')
    mappings = []
    for index in range(count):
        buffer, planes = descriptor(kind, index, num_planes)
        ioctl(fd, 9, buffer)
        mappings.append([mmap.mmap(fd, plane.length, offset=plane.mem_offset)
                         for plane in planes])
    return mappings


def queue(fd, kind, index, buffers, used=0):
    buffer, planes = descriptor(kind, index, len(buffers))
    for plane, mapping in zip(planes, buffers):
        plane.length = len(mapping)
    planes[0].bytesused = used
    ioctl(fd, 15, buffer)


def untile(data, stride, width, height, tile_h):
    result = bytearray(width * height)
    for y in range(height):
        tiles = (y // tile_h) * (stride // 16)
        for x in range(0, width, 16):
            offset = (tiles + x // 16) * 16 * tile_h + (y % tile_h) * 16
            count = min(16, width - x)
            result[y * width + x:y * width + x + count] = data[offset:offset + count]
    return result


def decode(fd, units, width, height):
    set_format(fd, OUTPUT, width, height, b'H264')
    stride = set_format(fd, CAPTURE, width, height, b'MM21')
    output = map_queue(fd, OUTPUT, len(units), 1)
    capture = map_queue(fd, CAPTURE, len(units), 2)
    try:
        for index, unit in enumerate(units):
            output[index][0][:len(unit)] = unit
            queue(fd, OUTPUT, index, output[index], len(unit))
            queue(fd, CAPTURE, index, capture[index])
        ioctl(fd, 18, U32(OUTPUT), 1)
        ioctl(fd, 18, U32(CAPTURE), 1)

        poll = select.poll()
        poll.register(fd, select.POLLIN | select.POLLERR)
        deadline = time.monotonic() + 20
        for index in range(len(units)):
            buffer, planes = descriptor(CAPTURE, 0, 2)
            while True:
                try:
                    ioctl(fd, 17, buffer)
                    break
                except BlockingIOError:
                    if time.monotonic() >= deadline:
                        raise RuntimeError(f'timed out receiving frame {index}') from None
                    poll.poll(100)
            if buffer.flags & 0x40 or buffer.sequence != index:
                raise RuntimeError(f'invalid frame {index}, flags {buffer.flags:#x}')
            y, uv = (mapping[plane.data_offset:plane.bytesused]
                     for plane, mapping in zip(planes, capture[buffer.index]))
            y = untile(y, stride, width, height, 32)
            uv = untile(uv, stride, width, height // 2, 16)
            yield bytes(y + uv[::2] + uv[1::2])
    finally:
        for mappings in output + capture:
            for plane in mappings:
                plane.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('device')
    parser.add_argument('clip', type=Path, help='Annex B H.264 with access unit delimiters')
    parser.add_argument('reference', type=Path, help='expected raw I420')
    parser.add_argument('--width', type=int, default=128)
    parser.add_argument('--height', type=int, default=96)
    args = parser.parse_args()
    if C.sizeof(Buffer) != 88 or C.sizeof(Plane) != 64:
        parser.error('this test requires a 64-bit Linux V4L2 ABI')
    if min(args.width, args.height) <= 0 or args.width % 2 or args.height % 2:
        parser.error('the I420 dimensions must be positive and even')
    clip = args.clip.read_bytes()
    starts = [match.start() for match in re.finditer(rb'\x00\x00(?:\x00)?\x01\x09', clip)]
    if not starts or starts[0]:
        parser.error('the clip must begin with an access unit delimiter')
    units = [clip[a:b] for a, b in zip(starts, starts[1:] + [len(clip)])]
    reference = args.reference.read_bytes()
    frame_size = args.width * args.height * 3 // 2
    if len(reference) != frame_size * len(units):
        parser.error('the I420 reference must contain one frame per access unit')

    fd = os.open(args.device, os.O_RDWR | os.O_NONBLOCK)
    try:
        for index, image in enumerate(decode(fd, units, args.width, args.height)):
            if image != reference[index * frame_size:(index + 1) * frame_size]:
                raise RuntimeError(f'frame {index} differs from the reference')
            print(f'Frame {index + 1}/{len(units)} matches the I420 reference', flush=True)
    finally:
        os.close(fd)


if __name__ == '__main__':
    main()
