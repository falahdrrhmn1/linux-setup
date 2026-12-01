#!/bin/sh
# Pasang Comic Sans MS Mono untuk Tilix. Font Microsoft tidak disimpan di repo
# (lisensi corefonts), jadi diunduh dari paket resmi corefonts lalu dibuat monospace.
set -e
H=$(cd "$(dirname "$0")" && pwd)
F=$HOME/.local/share/fonts/comic-sans
T=$(mktemp -d)
command -v 7z >/dev/null || sudo apt-get install -y 7zip
python3 -c "import fontTools" 2>/dev/null || sudo apt-get install -y python3-fonttools
curl -fsSLo "$T/comic32.exe" https://downloads.sourceforge.net/corefonts/comic32.exe
echo "9c6df3feefde26d4e41d4a4fe5db2a89f9123a772594d7f59afd062625cd204e  $T/comic32.exe" | sha256sum -c -
7z x -y -o"$T/x" "$T/comic32.exe" >/dev/null
mkdir -p "$F" "$HOME/.local/bin"
cp "$T/x/Comic.TTF" "$F/comic.ttf"; cp "$T/x/Comicbd.TTF" "$F/comicbd.ttf"
cp "$H/make-mono.py" "$F/"; python3 -I "$F/make-mono.py"
cp "$H/font-terminal" "$HOME/.local/bin/"; chmod +x "$HOME/.local/bin/font-terminal"
fc-cache -f "$HOME/.local/share/fonts" >/dev/null
rm -rf "$T"
"$HOME/.local/bin/font-terminal" comic
echo "Restart Tilix (tutup semua tab) agar font terbaca: pkill -f 'tilix --gapplication-service'"
