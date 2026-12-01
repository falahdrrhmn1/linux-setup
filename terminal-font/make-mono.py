#!/usr/bin/env python3
"""Buat "Comic Sans MS Mono": Comic Sans MS dengan lebar semua huruf disamakan
agar rapi di terminal. Butuh: sudo apt install python3-fonttools"""
import os, statistics
from fontTools.ttLib import TTFont
from fontTools.ttLib.tables import ttProgram
from fontTools.pens.ttGlyphPen import TTGlyphPen
from fontTools.pens.transformPen import TransformPen
from fontTools.pens.boundsPen import BoundsPen

D = os.path.dirname(os.path.abspath(__file__))
FAMILY = "Comic Sans MS Mono"
SRC = {"comic.ttf": "Regular", "comicbd.ttf": "Bold"}


def target_width(f):
    cm, hm = f.getBestCmap(), f["hmtx"]
    return int(statistics.median(hm[cm[c]][0] for c in range(ord("a"), ord("z") + 1)))


def build(src, style, W):
    f = TTFont(os.path.join(D, src))
    gs, glyf, hm = f.getGlyphSet(), f["glyf"], f["hmtx"]
    new = {}
    for name in f.getGlyphOrder():
        adv, _ = hm[name]
        if adv == 0:
            new[name] = None
            continue
        bp = BoundsPen(gs)
        gs[name].draw(bp)
        if bp.bounds is None:  # spasi / glyph kosong: cukup ubah lebarnya
            hm[name] = (W, 0)
            new[name] = None
            continue
        sx = W / adv if adv > W else 1.0  # huruf lebar dirampingkan
        dx = (W - adv * sx) / 2           # huruf sempit ditengahkan
        tp = TTGlyphPen(gs)
        gs[name].draw(TransformPen(tp, (sx, 0, 0, 1, dx, 0)))
        g = tp.glyph()
        new[name] = (g, W, None)
    for name, v in new.items():
        if v is None:
            continue
        g, w, _ = v
        g.program = ttProgram.Program(); g.program.fromBytecode(b"")
        glyf[name] = g
        g.recalcBounds(glyf)
        hm[name] = (w, getattr(g, "xMin", 0))
    for t in ("fpgm", "prep", "cvt ", "hdmx", "LTSH", "VDMX", "kern", "GPOS"):
        if t in f:
            del f[t]
    for g in glyf.glyphs.values():
        if hasattr(g, "program"):
            g.program = ttProgram.Program(); g.program.fromBytecode(b"")
    f["post"].isFixedPitch = 1
    f["OS/2"].panose.bProportion = 9
    f["OS/2"].xAvgCharWidth = W
    f["hhea"].advanceWidthMax = W
    full = f"{FAMILY} {style}" if style != "Regular" else FAMILY
    ps = FAMILY.replace(" ", "") + "-" + style
    for r in f["name"].names:
        if r.nameID in (1, 16):
            r.string = FAMILY
        elif r.nameID in (2, 17):
            r.string = style
        elif r.nameID == 4:
            r.string = full
        elif r.nameID == 6:
            r.string = ps
        elif r.nameID == 3:
            r.string = ps + "-mono"
    out = os.path.join(D, "mono", src.replace(".ttf", "-mono.ttf"))
    os.makedirs(os.path.dirname(out), exist_ok=True)
    f.save(out)
    print("ok", out, "W =", W)


W = target_width(TTFont(os.path.join(D, "comic.ttf")))
for src, style in SRC.items():
    build(src, style, W)
