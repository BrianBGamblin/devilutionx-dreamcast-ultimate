"""scramble.py - scramble a Dreamcast program for booting from a CD-R (1ST_READ.BIN).

    python scramble.py <program.bin> <1ST_READ.BIN>

The console's boot ROM unscrambles a CD-R's boot file; this is the same order as KallistiOS's
utils/scramble (by Marcus Comstedt): 32-byte slices shuffled in 2 MB chunks, then smaller ones.
"""
import sys

MAXCHUNK = 2048 * 1024


def scramble(data):
    seed = len(data) & 0xFFFF

    def rand():
        nonlocal seed
        seed = (seed * 2109 + 9273) & 0x7FFF
        return (seed + 0xC000) & 0xFFFF

    out = bytearray()
    pos = 0
    size = len(data)
    chunk = MAXCHUNK
    while chunk >= 32:
        while size >= chunk:
            slices = chunk // 32
            idx = list(range(slices))
            for i in range(slices - 1, -1, -1):
                x = (rand() * i) >> 16
                idx[i], idx[x] = idx[x], idx[i]
                out += data[pos + 32 * idx[i]:pos + 32 * idx[i] + 32]
            size -= chunk
            pos += chunk
        chunk >>= 1
    out += data[pos:]
    return bytes(out)


if __name__ == '__main__':
    with open(sys.argv[1], 'rb') as f:
        data = f.read()
    with open(sys.argv[2], 'wb') as f:
        f.write(scramble(data))
