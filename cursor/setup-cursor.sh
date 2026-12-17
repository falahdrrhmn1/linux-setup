#!/bin/sh
# Kursor ala macOS Tahoe untuk XFCE, tanpa sudo dan tanpa restart.
#   setup-cursor.sh [ukuran] [warna]   pasang + aktifkan (bawaan: 28 campur)
#   setup-cursor.sh default            kembali ke Adwaita
# warna:
#   campur  panah hitam, semua bentuk lain putih
#   tangan  hanya tangan yang putih (seperti macOS asli), sisanya hitam
#   hitam   semua hitam
# Sumber: https://github.com/vinceliuice/MacTahoe-icon-theme (GPL-3.0)
set -eu
COMMIT=839848b9a8a38a92a6936e30c4abe35cc6f2546d
NAME=MacTahoe-cursors
DEST="${XDG_DATA_HOME:-$HOME/.local/share}/icons/$NAME"
SINI=$(cd "$(dirname "$0")" && pwd)

aktifkan() {
    xfconf-query -c xsettings -p /Gtk/CursorThemeName -n -t string -s "$1"
    xfconf-query -c xsettings -p /Gtk/CursorThemeSize -n -t int -s "$2"
    sleep 1
    python3 "$SINI/segarkan-kursor.py"   # aplikasi yang sedang terbuka ikut berubah
}

if [ "${1:-}" = default ]; then aktifkan Adwaita 0; exit 0; fi

UKURAN=${1:-28}
WARNA=${2:-$(cat "$DEST/.warna" 2>/dev/null || echo campur)}
TANGAN="pointer openhand dnd-move dnd-no-drop"
case $WARNA in
    campur) PUTIH="$TANGAN all-scroll bottom_left_corner bottom_right_corner bottom_side cell
        col-resize color-picker crosshair down-arrow draft fleur left-arrow left_side pencil
        right-arrow right_side row-resize size_bdiag size_fdiag size_hor size_ver text
        top_left_corner top_right_corner top_side up-arrow vertical-text zoom-in zoom-out" ;;
    tangan) PUTIH=$TANGAN ;;
    hitam) PUTIH= ;;
    *) echo "warna tidak dikenal: $WARNA (campur|tangan|hitam)" >&2; exit 1 ;;
esac

if [ "$(cat "$DEST/.warna" 2>/dev/null || true)" != "$WARNA" ]; then
    T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
    git init -q "$T"
    git -C "$T" remote add origin https://github.com/vinceliuice/MacTahoe-icon-theme.git
    git -C "$T" sparse-checkout set cursors
    git -C "$T" fetch -q --depth 1 --filter=blob:none origin "$COMMIT"
    git -C "$T" checkout -q FETCH_HEAD
    mkdir -p "$(dirname "$DEST")"
    rm -rf "$DEST.new"
    cp -r "$T/cursors/dist" "$DEST.new"
    for f in $PUTIH; do cp "$T/cursors/dist-dark/cursors/$f" "$DEST.new/cursors/$f"; done
    cp "$T/cursors/LICENSE" "$DEST.new/"
    echo "Inherits=Adwaita" >> "$DEST.new/index.theme"   # cadangan bentuk yang tak ada
    echo "$WARNA" > "$DEST.new/.warna"
    rm -rf "$DEST"
    mv "$DEST.new" "$DEST"
fi
python3 "$SINI/tambah-ukuran.py" "$DEST/cursors" "$UKURAN"
# libXcursor Debian hanya mencari di ~/.icons dan /usr/share/icons
mkdir -p "$HOME/.icons"
ln -sfn "$DEST" "$HOME/.icons/$NAME"
# bolak-balik supaya aplikasi GTK memuat ulang walau nilainya sudah sama
xfconf-query -c xsettings -p /Gtk/CursorThemeName -n -t string -s Adwaita
sleep 1
aktifkan "$NAME" "$UKURAN"
