#!/usr/bin/env bash
# Folder di desktop dan "Open in folder" selalu dibuka Nemo; Thunar tetap melayani ikon aplikasi.
# Butuh: gcc, make, libglib2.0-dev, dan Nemo yang menyediakan layanan D-Bus org.Nemo. Tanpa root.
set -euo pipefail
cd "$(dirname "$0")"
make
U="$HOME/.config/systemd/user"
mkdir -p "$HOME/.local/bin" "$U/thunar.service.d"
install -m755 fm1-nemo "$HOME/.local/bin/fm1-nemo.new"
mv "$HOME/.local/bin/fm1-nemo.new" "$HOME/.local/bin/fm1-nemo"
install -m644 fm1-nemo.service "$U/"
install -m644 thunar-fm1-nemo.conf "$U/thunar.service.d/fm1-nemo.conf"
make clean
systemctl --user daemon-reload
systemctl --user enable --now fm1-nemo.service
echo "Selesai. Kalau Thunar sedang jalan: tutup jendelanya lalu jalankan 'thunar -q', atau login ulang."
