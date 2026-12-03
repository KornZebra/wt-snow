#!/usr/bin/env python3
"""Build a multi-size .ico from the 16x16 snowman.png.

Pure stdlib: manual PNG decode (zlib) -> nearest-neighbour upscale -> PNG encode
-> ICO container with PNG-compressed entries (supported since Windows Vista).
"""
import struct
import sys
import zlib

SRC = ''        # set in main(); kept module-level so the helpers stay importable
DST = ''
SIZES = [16, 20, 24, 32, 40, 48, 64]


def paeth(a, b, c):
    p = a + b - c
    pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    if pb <= pc:
        return b
    return c


def read_png(path):
    d = open(path, 'rb').read()
    if d[:8] != b'\x89PNG\r\n\x1a\n':
        raise SystemExit('not a png')
    pos = 8
    w = h = bd = ct = None
    idat = b''
    plte = b''
    trns = b''
    while pos < len(d):
        ln = struct.unpack('>I', d[pos:pos + 4])[0]
        typ = d[pos + 4:pos + 8]
        data = d[pos + 8:pos + 8 + ln]
        pos += 12 + ln
        if typ == b'IHDR':
            w, h, bd, ct, _c, _f, inter = struct.unpack('>IIBBBBB', data)
            if inter:
                raise SystemExit('interlaced png unsupported')
        elif typ == b'IDAT':
            idat += data
        elif typ == b'PLTE':
            plte = data
        elif typ == b'tRNS':
            trns = data
        elif typ == b'IEND':
            break
    if bd != 8:
        raise SystemExit('bit depth %d unsupported' % bd)

    raw = zlib.decompress(idat)
    channels = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}[ct]
    stride = w * channels
    out = bytearray(stride * h)
    prev = bytearray(stride)
    p = 0
    for y in range(h):
        ft = raw[p]
        p += 1
        line = bytearray(raw[p:p + stride])
        p += stride
        if ft == 1:
            for i in range(channels, stride):
                line[i] = (line[i] + line[i - channels]) & 0xFF
        elif ft == 2:
            for i in range(stride):
                line[i] = (line[i] + prev[i]) & 0xFF
        elif ft == 3:
            for i in range(stride):
                a = line[i - channels] if i >= channels else 0
                line[i] = (line[i] + ((a + prev[i]) >> 1)) & 0xFF
        elif ft == 4:
            for i in range(stride):
                a = line[i - channels] if i >= channels else 0
                c = prev[i - channels] if i >= channels else 0
                line[i] = (line[i] + paeth(a, prev[i], c)) & 0xFF
        elif ft != 0:
            raise SystemExit('bad filter %d' % ft)
        out[y * stride:(y + 1) * stride] = line
        prev = line

    rgba = bytearray(w * h * 4)
    for y in range(h):
        for x in range(w):
            i = y * stride + x * channels
            o = (y * w + x) * 4
            if ct == 6:
                rgba[o:o + 4] = out[i:i + 4]
            elif ct == 2:
                rgba[o] = out[i]
                rgba[o + 1] = out[i + 1]
                rgba[o + 2] = out[i + 2]
                rgba[o + 3] = 255
            elif ct == 0:
                v = out[i]
                rgba[o] = rgba[o + 1] = rgba[o + 2] = v
                rgba[o + 3] = 255
            elif ct == 3:
                idx = out[i]
                rgba[o] = plte[idx * 3]
                rgba[o + 1] = plte[idx * 3 + 1]
                rgba[o + 2] = plte[idx * 3 + 2]
                rgba[o + 3] = trns[idx] if idx < len(trns) else 255
            elif ct == 4:
                v = out[i]
                rgba[o] = rgba[o + 1] = rgba[o + 2] = v
                rgba[o + 3] = out[i + 1]
    return w, h, rgba


def scale_nn(w, h, rgba, nw, nh):
    out = bytearray(nw * nh * 4)
    for y in range(nh):
        sy = min(h - 1, y * h // nh)
        for x in range(nw):
            sx = min(w - 1, x * w // nw)
            si = (sy * w + sx) * 4
            di = (y * nw + x) * 4
            out[di:di + 4] = rgba[si:si + 4]
    return out


def png_encode(w, h, rgba):
    raw = bytearray()
    for y in range(h):
        raw.append(0)                      # filter type: none
        raw += rgba[y * w * 4:(y + 1) * w * 4]

    def chunk(tag, data):
        return (struct.pack('>I', len(data)) + tag + data +
                struct.pack('>I', zlib.crc32(tag + data) & 0xFFFFFFFF))

    return (b'\x89PNG\r\n\x1a\n' +
            chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 6, 0, 0, 0)) +
            chunk(b'IDAT', zlib.compress(bytes(raw), 9)) +
            chunk(b'IEND', b''))


def main():
    global SRC, DST
    SRC = sys.argv[1]
    DST = sys.argv[2]
    w, h, rgba = read_png(SRC)
    print('source: %dx%d' % (w, h))

    blobs = []
    for s in SIZES:
        if s <= w:
            continue                       # never downscale the source below 1:1
        blobs.append((s, png_encode(s, s, scale_nn(w, h, rgba, s, s))))
    blobs.insert(0, (w, png_encode(w, h, rgba)))   # native size first
    blobs.sort(key=lambda t: t[0])

    head = struct.pack('<HHH', 0, 1, len(blobs))
    offset = 6 + 16 * len(blobs)
    dirs = b''
    body = b''
    for s, png in blobs:
        dim = 0 if s >= 256 else s      # 0 means 256 in ICO
        dirs += struct.pack('<BBBBHHII', dim, dim, 0, 0, 1, 32, len(png), offset)
        offset += len(png)
        body += png

    open(DST, 'wb').write(head + dirs + body)
    print('wrote %s with sizes %s' % (DST, ','.join(str(s) for s, _ in blobs)))


# 允许作为模块 import（只取 read_png / scale_nn / png_encode 复用）
if __name__ == '__main__':
    main()
