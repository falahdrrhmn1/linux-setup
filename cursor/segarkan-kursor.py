#!/usr/bin/env python3
"""Ganti kursor di semua aplikasi yang sedang terbuka, tanpa restart/logout.

Memakai XFixesChangeCursorByName: server X mengganti setiap kursor bernama X
yang sudah dimuat aplikasi dengan versi dari tema yang aktif. Sekali jalan.
"""
import ctypes as C
import os
import subprocess
import sys


def xfconf(prop):
    return subprocess.check_output(["xfconf-query", "-c", "xsettings", "-p", prop], text=True).strip()


tema = xfconf("/Gtk/CursorThemeName")
ukuran = int(xfconf("/Gtk/CursorThemeSize")) or 24
X, F, R = C.CDLL("libX11.so.6"), C.CDLL("libXfixes.so.3"), C.CDLL("libXcursor.so.1")
X.XOpenDisplay.restype = C.c_void_p
R.XcursorLibraryLoadCursor.restype = C.c_ulong
F.XFixesChangeCursorByName.argtypes = [C.c_void_p, C.c_ulong, C.c_char_p]
F.XFixesChangeCursorByName.restype = None
d = X.XOpenDisplay(None)
if not d:
    sys.exit("tidak bisa membuka display X")
d = C.c_void_p(d)
a, b = C.c_int(), C.c_int()
F.XFixesQueryExtension(d, C.byref(a), C.byref(b))
F.XFixesQueryVersion(d, C.byref(a), C.byref(b))
R.XcursorSetTheme(d, tema.encode())
R.XcursorSetDefaultSize(d, ukuran)

nama = set()
for dasar in (os.path.expanduser("~/.local/share/icons"), "/usr/share/icons"):
    for t in (tema, "Adwaita"):
        p = os.path.join(dasar, t, "cursors")
        if os.path.isdir(p):
            nama.update(os.listdir(p))
n = 0
for s in sorted(nama):
    c = R.XcursorLibraryLoadCursor(d, s.encode())
    if c:
        F.XFixesChangeCursorByName(d, c, s.encode())
        n += 1
X.XSync(d, 0)
X.XCloseDisplay(d)
print(f"{n} bentuk kursor disegarkan ke {tema} {ukuran}")
