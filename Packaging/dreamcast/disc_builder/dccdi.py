"""dccdi.py - turn a Dreamcast data-session ISO (made for MSINFO 0,11702) into an audio/data .cdi.

Writes the same bytes as cdi4dc 0.4b by SiZiOUS (img4dc, GPL): an empty first-session audio
track, the gap tracks, the ISO as mode 2 form 1 sectors with EDC/ECC, and the DiscJuggler header.
The EDC/ECC work is done with numpy, a batch of sectors at a time.
"""
import os
import struct

import numpy as np

ISO_SECTOR = 2048
CDI_SECTOR = 2336
BATCH = 4096


def _table(pairs, size):
    buf = bytearray(size)
    for offset, value in pairs:
        buf[offset] = value
    return bytes(buf)


GAP1 = _table([(0x002, 0x20), (0x006, 0x20), (0x91c, 0x3f), (0x91d, 0x13), (0x91e, 0xb0), (0x91f, 0xbe)], CDI_SECTOR)
GAP2 = _table([
    (0x008, 0x54), (0x009, 0x44), (0x00a, 0x49), (0x00b, 0x01), (0x00c, 0x50), (0x00d, 0x01), (0x00e, 0x02),
    (0x00f, 0x02), (0x010, 0x02), (0x011, 0x80), (0x012, 0xff), (0x013, 0xff), (0x014, 0xff), (0x808, 0x78),
    (0x809, 0x62), (0x80a, 0x21), (0x80b, 0x6d), (0x818, 0x93), (0x819, 0x78), (0x81a, 0x85), (0x81b, 0xf5),
    (0x81c, 0x60), (0x81d, 0xf5), (0x81e, 0xf7), (0x81f, 0xf7), (0x820, 0xf7), (0x821, 0x0b), (0x822, 0xaa),
    (0x823, 0xaa), (0x824, 0xaa), (0x85e, 0x88), (0x85f, 0xa6), (0x860, 0x63), (0x861, 0xb7), (0x86e, 0xc7),
    (0x86f, 0x3c), (0x870, 0xcc), (0x871, 0xf4), (0x872, 0x30), (0x873, 0xf4), (0x874, 0xf5), (0x875, 0xf5),
    (0x876, 0xf5), (0x877, 0x8b), (0x878, 0x55), (0x879, 0x55), (0x87a, 0x55), (0x8b4, 0xf0), (0x8b5, 0xc4),
    (0x8b6, 0x42), (0x8b7, 0xda), (0x8c6, 0x63), (0x8c7, 0xb7), (0x8c8, 0xd0), (0x8c9, 0xf7), (0x8ca, 0x59),
    (0x8cb, 0x26), (0x8cc, 0xea), (0x8cd, 0x66), (0x8d0, 0xd1), (0x8d2, 0xf3), (0x8d3, 0x15), (0x8d4, 0x4d),
    (0x8d5, 0xf5), (0x8d6, 0xf8), (0x8d7, 0x31), (0x8d8, 0x7e), (0x8d9, 0x2f), (0x8da, 0x6b), (0x8db, 0xcc),
    (0x8dc, 0x41), (0x8dd, 0x80), (0x8de, 0xe0), (0x8df, 0xf2), (0x8e0, 0x23), (0x8e1, 0x40), (0x8fa, 0x42),
    (0x8fb, 0xda), (0x8fc, 0xcb), (0x8fd, 0x22), (0x8fe, 0x93), (0x8ff, 0x5a), (0x900, 0x1a), (0x901, 0xa2),
    (0x904, 0x7b), (0x906, 0x0c), (0x907, 0xbf), (0x908, 0x10), (0x909, 0xab), (0x90a, 0x05), (0x90b, 0xb2),
    (0x90c, 0xe9), (0x90d, 0xaf), (0x90e, 0xdc), (0x90f, 0xcf), (0x910, 0x4e), (0x911, 0x0d), (0x912, 0x6e),
    (0x913, 0xcf), (0x914, 0x77), (0x915, 0x04)], CDI_SECTOR)
AUDIO_TRACK_INFO = _table([
    (0x00, 0x02), (0x02, 0x96), (0x06, 0x2e), (0x07, 0x01), (0x24, 0xc4), (0x25, 0x01), (0x38, 0x02),
    (0x41, 0xc4), (0x42, 0x01), (0x5a, 0xff), (0x5b, 0xff), (0x5c, 0xff), (0x5d, 0xff), (0x5e, 0xff),
    (0x5f, 0xff), (0x60, 0xff), (0x61, 0xff), (0x62, 0x01), (0x66, 0x80), (0x6a, 0x02), (0x6e, 0x10),
    (0x72, 0x44), (0x73, 0xac), (0xa0, 0xff), (0xa1, 0xff), (0xa2, 0xff), (0xa3, 0xff), (0xbd, 0x01)], 195)
DATA_TRACK_INFO = _table([
    (0x00, 0x02), (0x02, 0x96), (0x06, 0x9c), (0x07, 0x04), (0x10, 0x02), (0x18, 0x01), (0x20, 0xb6),
    (0x21, 0x2d), (0x38, 0x01), (0x3c, 0x04), (0x5a, 0xff), (0x5b, 0xff), (0x5c, 0xff), (0x5d, 0xff),
    (0x5e, 0xff), (0x5f, 0xff), (0x60, 0xff), (0x61, 0xff), (0x62, 0x01), (0x66, 0x80), (0x6a, 0x02),
    (0x6e, 0x10), (0x72, 0x44), (0x73, 0xac), (0xa0, 0xff), (0xa1, 0xff), (0xa2, 0xff), (0xa3, 0xff),
    (0xb0, 0x02), (0xb8, 0xb6), (0xb9, 0x2d)], 195)
TRACK_MARK = bytes([0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF]) * 2
HEAD_NEXT = _table([(0x0b, 0x02), (0x16, 0x80), (0x17, 0x40), (0x18, 0x7e), (0x19, 0x05), (0x1d, 0x98)], 31)
HEAD_END = _table([(0x01, 0x01), (0x05, 0x01), (0x26, 0x06), (0x29, 0x80)], 42)


def _gf_tables():
    f_lut = np.zeros(256, np.uint8)
    b_lut = np.zeros(256, np.uint8)
    for i in range(256):
        j = (i << 1) ^ (0x11D if i & 0x80 else 0)
        f_lut[i] = j
        b_lut[i ^ j] = i
    edc = np.zeros(256, np.uint32)
    for i in range(256):
        e = i
        for _ in range(8):
            e = (e >> 1) ^ (0xD8018001 if e & 1 else 0)
        edc[i] = e
    return f_lut, b_lut, edc


F_LUT, B_LUT, EDC_LUT = _gf_tables()


def _ecc_index(major_count, minor_count, major_mult, minor_inc):
    size = major_count * minor_count
    idx = np.zeros((major_count, minor_count), np.int64)
    for major in range(major_count):
        index = (major >> 1) * major_mult + (major & 1)
        for minor in range(minor_count):
            idx[major, minor] = index
            index += minor_inc
            if index >= size:
                index -= size
    return idx


P_INDEX = _ecc_index(86, 24, 2, 86)
Q_INDEX = _ecc_index(52, 43, 86, 88)


def _ecc_block(src, index):
    vals = src[:, index]
    a = np.zeros(vals.shape[:2], np.uint8)
    b = np.zeros(vals.shape[:2], np.uint8)
    for minor in range(vals.shape[2]):
        a = F_LUT[a ^ vals[:, :, minor]]
        b ^= vals[:, :, minor]
    a = B_LUT[F_LUT[a] ^ b]
    return np.concatenate([a, a ^ b], axis=1)


def encode_sectors(data):
    """data: (n, 2048) uint8 array -> (n, 2336) uint8: zero subheader, data, EDC, ECC P and Q,
    then 8 zero bytes, as cdi4dc lays them out (its stream starts 8 bytes early)."""
    n = data.shape[0]
    sec = np.zeros((n, 2352), np.uint8)
    sec[:, 24:2072] = data
    crc = np.zeros(n, np.uint32)
    for i in range(16, 2072):
        crc = EDC_LUT[(crc ^ sec[:, i]) & 0xFF] ^ (crc >> np.uint32(8))
    sec[:, 2072:2076] = crc.astype('<u4').view(np.uint8).reshape(n, 4)
    sec[:, 2076:2248] = _ecc_block(sec[:, 12:2076], P_INDEX)
    sec[:, 2248:2352] = _ecc_block(sec[:, 12:2248], Q_INDEX)
    out = np.zeros((n, CDI_SECTOR), np.uint8)
    out[:, :2328] = sec[:, 24:2352]
    return out


def _header_start(name):
    raw = name.encode('latin-1', 'replace')
    return TRACK_MARK + struct.pack('<HHB', 0x00AB, 0x0210, len(raw)) + raw + HEAD_NEXT


def iso_to_cdi(iso_path, cdi_path, progress=None, header_name=None):
    """header_name: the file name written into the header (cdi4dc writes the full output path)."""
    with open(iso_path, 'rb') as iso:
        iso.seek(0x8028)
        volume = iso.read(32).decode('latin-1')
        iso.seek(0, 2)
        sectors = iso.tell() // ISO_SECTOR
        iso.seek(0)
        with open(cdi_path, 'wb') as cdi:
            cdi.write(bytes(352800 + 710304))
            cdi.write(GAP1 * 75 + GAP2 * 75)
            cdi.write(bytes(8))
            done = 0
            while done < sectors:
                count = min(BATCH, sectors - done)
                data = np.frombuffer(iso.read(count * ISO_SECTOR), np.uint8).reshape(count, ISO_SECTOR)
                cdi.write(encode_sectors(data).tobytes())
                done += count
                if progress:
                    progress(done, sectors)
            blocks = sectors + 2
            while blocks < 302:
                cdi.write(bytes(CDI_SECTOR))
                blocks += 1
            cdi.seek(cdi.tell() - 8)
            cdi.write(GAP1 * 2)
            head_at = cdi.tell()
            name = header_name or os.path.abspath(cdi_path)
            total = (301 + 11702 + (blocks - 1)) - 150
            data_info = bytearray(DATA_TRACK_INFO)
            struct.pack_into('<I', data_info, 0x06, blocks)
            struct.pack_into('<I', data_info, 0x24, blocks + 150)
            struct.pack_into('<I', data_info, 0x41, blocks + 150)
            head = struct.pack('<HHI', 2, 1, 0)
            head += _header_start(name) + AUDIO_TRACK_INFO
            head += _header_start(name) + bytes(data_info)
            head += _header_start(name) + struct.pack('<IB', total, len(volume)) + volume.encode('latin-1') + HEAD_END
            cdi.write(head)
            cdi.write(struct.pack('<I', cdi.tell() + 4 - head_at))
    return sectors
