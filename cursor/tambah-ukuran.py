#!/usr/bin/env python3
"""Tambah ukuran baru ke tema Xcursor: tambah-ukuran.py <folder cursors> <ukuran>

Gambar diperkecil dari ukuran terbesar yang ada; ukuran asli tidak diubah.
"""
import os
import struct
import sys

from PIL import Image

IMG = 0xFFFD0002


def baca(p):
    d = open(p, "rb").read()
    if d[:4] != b"Xcur":
        return None
    hasil = []
    for i in range(struct.unpack_from("<I", d, 12)[0]):
        t, s, o = struct.unpack_from("<III", d, 16 + 12 * i)
        if t == IMG:
            w, h, xh, yh, delay = struct.unpack_from("<5I", d, o + 16)
            hasil.append((s, w, h, xh, yh, delay, d[o + 36:o + 36 + 4 * w * h]))
    return hasil


def tulis(p, gambar):
    gambar = sorted(gambar, key=lambda g: g[0])  # stabil: urutan animasi terjaga
    pos = 16 + 12 * len(gambar)
    toc = isi = b""
    for s, w, h, xh, yh, delay, px in gambar:
        toc += struct.pack("<III", IMG, s, pos)
        c = struct.pack("<9I", 36, IMG, s, 1, w, h, xh, yh, delay) + px
        isi += c
        pos += len(c)
    with open(p + ".new", "wb") as f:
        f.write(b"Xcur" + struct.pack("<III", 16, 0x10000, len(gambar)) + toc + isi)
    os.replace(p + ".new", p)


def kanvas(gambar, u):
    """Lebar kanvas untuk ukuran u, interpolasi dari ukuran tetangga."""
    k = sorted({g[0]: g[1] for g in gambar}.items())
    for (a, wa), (b, wb) in zip(k, k[1:]):
        if a <= u <= b:
            return round(wa + (wb - wa) * (u - a) / (b - a))
    a, wa = k[0] if u < k[0][0] else k[-1]
    return round(wa * u / a)


folder, u = sys.argv[1], int(sys.argv[2])
n = 0
for nama in sorted(os.listdir(folder)):
    p = os.path.join(folder, nama)
    if os.path.islink(p) or not os.path.isfile(p):
        continue
    g = baca(p)
    if not g or any(x[0] == u for x in g):
        continue
    besar, lebar = max(x[0] for x in g), kanvas(g, u)
    baru = []
    for s, w, h, xh, yh, delay, px in g:
        if s != besar:
            continue
        f = lebar / w
        tinggi = round(h * f)
        # piksel Xcursor sudah premultiplied; HAMMING tidak menghasilkan nilai negatif
        im = Image.merge("RGBA", Image.frombytes("RGBX", (w, h), px).split())
        kanal = [c.resize((lebar, tinggi), Image.Resampling.HAMMING) for c in im.split()]
        baru.append((u, lebar, tinggi, int(xh * f + .5), int(yh * f + .5), delay,
                     Image.merge("RGBA", kanal).tobytes()))
    tulis(p, g + baru)
    n += 1
print(f"ukuran {u} ditambahkan ke {n} berkas")
