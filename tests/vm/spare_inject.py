#!/usr/bin/env python3
"""spare_inject.py IMAGE MARKER - simulate a packet relocated by the drive on a
sparable UDF image (2048-byte blocks): the packet holding the first block that
starts with MARKER is copied to a free spare packet, recorded in every copy of
the sparing table, and its original place is overwritten with garbage. A reader
that follows the sparing table still reads the file correctly."""
import struct, sys

BS = 2048

def crc_itu(data):
    crc = 0
    for byte in data:
        crc ^= byte << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    return crc

def fix_tag(buf, off):
    crclen = struct.unpack_from('<H', buf, off + 10)[0]
    struct.pack_into('<H', buf, off + 8, crc_itu(buf[off + 16:off + 16 + crclen]))
    buf[off + 4] = sum(buf[off + i] for i in range(16) if i != 4) & 0xFF

img, marker = sys.argv[1], sys.argv[2].encode()
with open(img, 'r+b') as f:
    data = bytearray(f.read())
    avdp = 256 * BS
    vds_loc = struct.unpack_from('<I', data, avdp + 20)[0]
    pstart = None
    lvd = None
    for i in range(64):
        o = (vds_loc + i) * BS
        tid = struct.unpack_from('<H', data, o)[0]
        if tid == 5:
            pstart = struct.unpack_from('<I', data, o + 188)[0]
        elif tid == 6:
            lvd = o
        elif tid == 8:
            break
    nmaps = struct.unpack_from('<I', data, lvd + 268)[0]
    m = lvd + 440
    for _ in range(nmaps):
        if data[m] == 2 and data[m + 5:m + 28] == b'*UDF Sparable Partition':
            break
        m += data[m + 1]
    else:
        sys.exit('no sparable partition map')
    packet = struct.unpack_from('<H', data, m + 40)[0]
    ntables = data[m + 42]
    tsize = struct.unpack_from('<I', data, m + 44)[0]
    tlocs = [struct.unpack_from('<I', data, m + 48 + 4 * t)[0] for t in range(ntables)]

    blk = next(b for b in range(pstart, len(data) // BS) if data[b * BS:b * BS + len(marker)] == marker)
    orig = (blk - pstart) // packet * packet            # partition-relative packet start

    t0 = tlocs[0] * BS
    n = struct.unpack_from('<H', data, t0 + 48)[0]
    slot = next(i for i in range(n) if struct.unpack_from('<I', data, t0 + 56 + 8 * i)[0] == 0xFFFFFFFF)
    spare = struct.unpack_from('<I', data, t0 + 56 + 8 * slot + 4)[0]

    src = (pstart + orig) * BS
    data[spare * BS:(spare + packet) * BS] = data[src:src + packet * BS]
    data[src:src + packet * BS] = b'\xEE' * (packet * BS)
    for loc in tlocs:
        o = loc * BS
        struct.pack_into('<I', data, o + 56 + 8 * slot, orig)
        fix_tag(data, o)
    f.seek(0)
    f.write(data)
print(f'packet {orig} (block {pstart + orig}) relocated to spare block {spare}; original overwritten')
