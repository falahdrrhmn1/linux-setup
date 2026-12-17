#!/bin/sh
# Kursor ala macOS Tahoe (hitam) untuk XFCE, tanpa sudo.
#   setup-cursor.sh [ukuran] pasang + aktifkan (bawaan 28, ukuran bebas)
#   setup-cursor.sh default  kembali ke Adwaita
# Sumber: https://github.com/vinceliuice/MacTahoe-icon-theme (GPL-3.0)
set -eu
COMMIT=839848b9a8a38a92a6936e30c4abe35cc6f2546d
NAME=MacTahoe-cursors
DEST="${XDG_DATA_HOME:-$HOME/.local/share}/icons/$NAME"

aktifkan() {
    xfconf-query -c xsettings -p /Gtk/CursorThemeName -n -t string -s "$1"
    xfconf-query -c xsettings -p /Gtk/CursorThemeSize -n -t int -s "$2"
    sleep 1
    python3 "$(dirname "$0")/segarkan-kursor.py"   # aplikasi yang sedang terbuka ikut berubah
}

if [ "${1:-}" = default ]; then aktifkan Adwaita 0; exit 0; fi

UKURAN=${1:-28}
if [ ! -d "$DEST" ]; then
    T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
    git init -q "$T"
    git -C "$T" remote add origin https://github.com/vinceliuice/MacTahoe-icon-theme.git
    git -C "$T" sparse-checkout set cursors
    git -C "$T" fetch -q --depth 1 --filter=blob:none origin "$COMMIT"
    git -C "$T" checkout -q FETCH_HEAD
    mkdir -p "$(dirname "$DEST")"
    rm -rf "$DEST.new"
    cp -r "$T/cursors/dist" "$DEST.new"
    cp "$T/cursors/LICENSE" "$DEST.new/"
    echo "Inherits=Adwaita" >> "$DEST.new/index.theme"   # cadangan bentuk yang tak ada
    mv "$DEST.new" "$DEST"
fi
python3 "$(dirname "$0")/tambah-ukuran.py" "$DEST/cursors" "$UKURAN"
# libXcursor Debian hanya mencari di ~/.icons dan /usr/share/icons
mkdir -p "$HOME/.icons"
ln -sfn "$DEST" "$HOME/.icons/$NAME"
# bolak-balik supaya aplikasi GTK memuat ulang walau nilainya sudah sama
xfconf-query -c xsettings -p /Gtk/CursorThemeName -n -t string -s Adwaita
sleep 1
aktifkan "$NAME" "$UKURAN"
