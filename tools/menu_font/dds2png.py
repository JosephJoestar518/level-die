"""Uncompressed 32-bit DDS (the HD pack's format) to PNG, standard library only.

    python dds2png.py <out dir> <file.dds> [...]
"""
import os
import struct
import sys
import zlib


def read_dds(path):
    data = open(path, 'rb').read()
    assert data[:4] == b'DDS ', path
    height, width = struct.unpack_from('<II', data, 12)
    bits, rmask, gmask, bmask, amask = struct.unpack_from('<IIIII', data, 88)
    assert bits == 32, (path, bits)
    shifts = [(m & -m).bit_length() - 1 if m else None for m in (rmask, gmask, bmask, amask)]
    pixels = memoryview(data)[128:128 + width * height * 4]
    out = bytearray(width * height * 4)
    if (rmask, gmask, bmask, amask) == (0xFF, 0xFF00, 0xFF0000, 0xFF000000):
        out[:] = pixels
    else:  # BGRA and the like
        words = struct.unpack('<%dI' % (width * height), pixels)
        for i, w in enumerate(words):
            for c, (mask, shift) in enumerate(zip((rmask, gmask, bmask, amask), shifts)):
                out[i * 4 + c] = ((w & mask) >> shift) if mask else 255
    return width, height, bytes(out)


def write_png(path, width, height, rgba):
    raw = b''.join(b'\x00' + rgba[y * width * 4:(y + 1) * width * 4] for y in range(height))

    def chunk(kind, body):
        return struct.pack('>I', len(body)) + kind + body + struct.pack('>I', zlib.crc32(kind + body) & 0xFFFFFFFF)

    png = b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', width, height, 8, 6, 0, 0, 0))
    png += chunk(b'IDAT', zlib.compress(raw, 6)) + chunk(b'IEND', b'')
    open(path, 'wb').write(png)


if __name__ == '__main__':
    out_dir = sys.argv[1]
    os.makedirs(out_dir, exist_ok=True)
    for path in sys.argv[2:]:
        w, h, rgba = read_dds(path)
        name = os.path.splitext(os.path.basename(path))[0] + '.png'
        write_png(os.path.join(out_dir, name), w, h, rgba)
        print(name, w, h)
