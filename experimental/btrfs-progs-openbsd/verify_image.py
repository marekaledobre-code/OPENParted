#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Read-only, independent checks of the single-device Btrfs test image."""
import os
import struct
import sys
import uuid


def u16(b, o):
    return struct.unpack_from('<H', b, o)[0]


def u32(b, o):
    return struct.unpack_from('<I', b, o)[0]


def u64(b, o):
    return struct.unpack_from('<Q', b, o)[0]


def crc32c(data):
    crc = 0xffffffff
    for byte in data:
        crc ^= byte
        for _ in range(8):
            crc = (crc >> 1) ^ (0x82f63b78 if crc & 1 else 0)
    return crc ^ 0xffffffff


def check_block(block, logical, owner, fsid):
    assert len(block) == 16384
    assert block[32:48] == fsid
    assert u64(block, 48) == logical
    assert u64(block, 88) == owner
    assert u32(block, 0) == crc32c(block[32:])
    return u32(block, 96)


def main(path):
    size = os.stat(path).st_size
    with open(path, 'rb') as f:
        f.seek(65536)
        sb = f.read(4096)
        assert len(sb) == 4096
        assert sb[0x40:0x48] == b'_BHRfS_M'
        assert u64(sb, 0x30) == 65536
        assert u64(sb, 0x70) == size
        assert u64(sb, 0x88) == 1
        assert u32(sb, 0x90) == 4096 and u32(sb, 0x94) == 16384
        assert u16(sb, 0xc4) == 0  # CRC32C
        assert u32(sb, 0) == crc32c(sb[32:])
        fsid = sb[32:48]
        root = u64(sb, 0x50)
        chunk_root = u64(sb, 0x58)
        nsys = u32(sb, 0xa0)
        assert 0 < nsys <= 2048
        # The system chunk array starts at 0x32b in this packed v7.1 layout.
        sys_array = sb[0x32b:0x32b + nsys]
        assert len(sys_array) == nsys
        assert u64(sys_array, 0) == 256 and sys_array[8] == 228
        sys_logical = u64(sys_array, 9)
        sys_length = u64(sys_array, 17)
        nstripes = u16(sys_array, 17 + 44)
        assert nstripes == 2
        sys_physical = [u64(sys_array, 17 + 48 + 32 * i + 8) for i in range(nstripes)]
        assert sys_logical <= chunk_root < sys_logical + sys_length
        for phys_base in sys_physical:
            physical = phys_base + chunk_root - sys_logical
            assert physical + 16384 <= size
            f.seek(physical)
            chunk = f.read(16384)
            nitems = check_block(chunk, chunk_root, 3, fsid)
            assert nitems >= 2
            mappings = []
            for i in range(nitems):
                item = 101 + 25 * i
                if chunk[item + 8] != 228:
                    continue
                logical = u64(chunk, item + 9)
                data = 101 + u32(chunk, item + 17)
                length = u64(chunk, data)
                ns = u16(chunk, data + 44)
                physicals = [u64(chunk, data + 48 + 32 * j + 8) for j in range(ns)]
                mappings.append((logical, length, physicals))
            metadata = next((m for m in mappings if m[0] <= root < m[0] + m[1]), None)
            assert metadata is not None
            for base in metadata[2]:
                physical_root = base + root - metadata[0]
                assert physical_root + 16384 <= size
                f.seek(physical_root)
                tree = f.read(16384)
                assert check_block(tree, root, 1, fsid) >= 1
        print('VERIFY_IMAGE PASS uuid=%s bytes=%d chunk_copies=%d root_copies=%d' %
              (uuid.UUID(bytes=fsid), size, len(sys_physical), len(metadata[2])))


if __name__ == '__main__':
    main(sys.argv[1])
