# linux-setup

Kumpulan setelan Linux (Debian 13 + XFCE/X11) supaya laptop langsung nyaman dipakai:
gestur touchpad, kontrol brightness/volume, pindah jendela, pencarian aplikasi ala
Windows, dan tombol volume.

Diuji di Lenovo IdeaPad 82HS, Debian 13 (trixie), XFCE 4.20, touchpad multitouch
5 jari (MSFT0001:00 04F3:3140).

## Fitur

| Fitur | Cara pakai |
|---|---|
| Brightness | Tahan `Ctrl`+`Shift`, geser 2 jari di **sisi kiri** (atas naik, bawah turun) |
| Volume | Tahan `Ctrl`+`Shift`, geser 2 jari di **sisi kanan** |
| Pindah jendela | 5 jari, geser ke arah mana saja (dengan Compiz: jendela bergoyang jelly) |
| Efek jendela (Compiz) | Jendela **jelly** saat digeser (5 jari atau bilah judul), animasi **Magic Lamp** saat minimize, tombol bulat macOS (WhiteSur). Video/game layar penuh tidak diproses efek |
| Dock bawah (Plank) | Ikon **membesar saat di-hover** seperti macOS (zoom 160%), sembunyi otomatis bila tertutup jendela. Atur: `Ctrl`+klik kanan dock → Preferences |
| Ukuran jendela | `Alt`+`Atas` / `Alt`+`Bawah` |
| Lebar jendela | `Alt`+`Kanan` / `Alt`+`Kiri` |
| Tampilkan desktop | 3 jari ke bawah: minimize semua jendela di workspace ini saja (workspace lain tidak ikut); ulangi = pulihkan |
| App switcher | 3 jari ke atas: switcher tetap terbuka; geser 3 jari kanan/kiri = pilih, `Enter`/`Space` = buka, `Esc` atau klik = tutup (otomatis tutup setelah 5 menit). Jendela yang diminimize ikut tampil di daftar |
| Pindah aplikasi | 3 jari ke kiri = berikutnya, ke kanan = sebelumnya (terus geser = lanjut ke aplikasi berikutnya) |
| Pindah workspace | 4 jari ke kiri = berikutnya, ke kanan = sebelumnya |
| Zoom (pinch) | 2 jari melebar/merapat. Di Firefox = zoom visual (level zoom tidak berubah); di aplikasi lain = `Ctrl`+scroll |
| Screenshot | `Ctrl`+`Shift`+`S` atau `PrtSc`: drag area, lepas, langsung masuk clipboard (tanpa tombol OK) |
| Riwayat clipboard | `Super`+`V`: muncul di dekat mouse (teks dan gambar) |
| Emoji | `Super`+`;` atau `Super`+`.`: pilih emoji (bisa berkali-kali), otomatis ditempel; `Esc` atau klik di luar = tutup, tekan lagi = toggle. Di terminal tidak jalan (`Ctrl`+`V`) |
| Back / Forward browser | Flick 2 jari cepat ke kanan = Back, ke kiri = Forward (hanya di jendela browser). Dimatikan selama halaman sedang di-zoom, supaya geser/panning tidak salah terbaca |
| Cari aplikasi | Tap tombol **Super/Windows**, ketik nama, `Enter` |
| Tombol volume | `F2`/`F3`/`Mute` langsung mengatur volume (Fn lock dimatikan) |
| Copy/paste terminal | **Shift+drag** untuk menyeleksi, `Ctrl`+`Shift`+`C` copy, `Ctrl`+`Shift`+`V` paste |
| Nama jendela | `Alt`+`F2`: ganti nama jendela aktif (kosongkan = nama asli). Nama tampil di bawah thumbnail `Alt`+`Tab` dan bertahan walau aplikasi mengganti judulnya |

## Copy/paste di terminal

- Aplikasi TUI seperti opencode menangkap mouse. Tahan **Shift** saat drag untuk
  menyeleksi teks.
- Copy: `Ctrl`+`Shift`+`C` (bukan `Ctrl`+`C`). Paste: `Ctrl`+`Shift`+`V` atau klik tengah.
- `xfce4-clipman` otomatis jalan supaya clipboard tersimpan walau terminal ditutup.
- Terminal baru: seleksi langsung otomatis copy (`MiscCopyOnSelect=TRUE`).

## Syarat

- Sesi **X11** (XFCE). Wayland belum didukung.
- Touchpad multitouch minimal 5 jari untuk pindah jendela.
- Debian/Ubuntu dengan `apt`. Paket yang dipasang otomatis bila belum ada:
  `python3-evdev`, `python3-xlib`, `python3-gi`, `xdotool`, `xinput`,
  `pulseaudio-utils`, `acl`, `libinput-tools`, `wmctrl`, `x11-utils`, `xcape`.

## Instalasi

```bash
git clone https://github.com/falahdrrhmn1/linux-setup.git
cd linux-setup
./install.sh
```

Setelah selesai, semua fitur langsung aktif dan otomatis jalan setiap login/restart.

## Yang dipasang

- **TouchTamer**: program di `~/.local/share/touchtamer`, autostart
  `~/.config/autostart/touchtamer.desktop`, entri menu, dan perintah `touchtamer`.
- **Gestur 3/4 jari**: `/usr/local/bin/touchpad-gestures.py` + service systemd
  `touchpad-gestures` (enabled).
- **Izin touchpad**: `/etc/udev/rules.d/99-touchtamer.rules`.
- **Super search**: `~/.local/bin/super-search` + autostart, memakai `xcape` dan
  shortcut `XF86Search`.
- **Touchpad**: `/etc/X11/xorg.conf.d/40-libinput-touchpad.conf`
  (tap-to-click, klik kanan 2 jari, natural scrolling).
- **Firefox**: `MOZ_USE_XINPUT2=1` di semua cara membuka Firefox (menu, ikon Desktop,
  tombol "Web Browser" di panel, link dari aplikasi lain, dan `~/.xsessionrc` untuk
  semua program setelah login ulang) + pref `apz.allow_zooming` dan
  `apz.gtk.touchpad_pinch.enabled` di setiap profil. Tanpa variabel itu Firefox di X11
  tidak menerima pinch.
- **Folder selalu di Nemo**: `file-manager/install.sh` memasang `fm1-nemo`, penjaga nama D-Bus
  `org.freedesktop.FileManager1` supaya folder tidak terbuka di Thunar. Thunar tetap dipakai untuk ikon aplikasi.
- **Blur lebih kuat**: `compiz/blur` adalah plugin `blur` compiz 0.8.18 dengan Gaussian sungguhan (sigma 12 px, bawaan ±2,7 px).
  Pasang: `make -C compiz/blur install`, lalu login ulang. Batal: `make -C compiz/blur uninstall`.
- **OSD volume & kecerahan**: `touchpad/touchtamer-c` (versi C yang dipakai sekarang; gestur, NumPad, OSD untuk tombol Fn).
  Pasang: `make`, lalu `sudo install -m755 touchtamer /usr/local/bin/`. Popup lama XFCE dimatikan lewat xfconf:
  `xfconf-query -c xfce4-power-manager -p /xfce4-power-manager/show-brightness-popup -n -t bool -s false`.
- **Menu sistem panel**: `panel/sysmenu` (Wi-Fi, Bluetooth, volume, Battery Saver). Tile Bluetooth butuh
  `sudo systemctl enable --now bluetooth`.
- **TWS/headset Bluetooth**: `sudo apt install pulseaudio-module-bluetooth`, salin `system/50-bluetooth.pa` ke
  `/etc/pulse/default.pa.d/`. Pasangkan lewat menu sistem panel: panah di tile Bluetooth.
- **Sidik jari setelah sleep**: `fingerprint/fpm-ensure` → `/usr/local/sbin/`, `fingerprint/fpm-resume` →
  `/usr/lib/systemd/system-sleep/` (755), `fingerprint/fpunlock.c` → `/usr/local/bin/fpunlock` (perintah build di komentar atas).
- **Audio tidur saat diam**: `system/speech-tanpa-dummy.conf` (drop-in user `speech-dispatcher.service`).
- **Mode daya**: `mode-daya penuh|hemat|ganti|status` (TLP). Penuh = tanpa batas, hemat = hemat baterai;
  charger dicabut → hemat, dicolok → penuh, pilihan manual berlaku di antaranya. Pasang: `system/mode-daya` → `/usr/local/bin/` (755),
  `system/96-ac-performa.conf` → `/etc/tlp.d/`, `system/mode-daya-charger.service` →
  `/etc/systemd/system/` (enable), `system/86-mode-daya.rules` → `/etc/udev/rules.d/`.
- **Fn lock**: service `fnlock` (enabled) supaya `F2`/`F3` tetap tombol volume.
- **XFCE**: zoom desktop dimatikan, hotkey volume, natural scrolling, kecepatan scroll
  touchpad (`ScrollPixelDistance`), dan `vblank_mode=glx` di xfwm4 (scroll lebih responsif).
- **Nama jendela**: xfwm4 hasil patch di `/usr/local/bin/xfwm4` (paket apt tidak
  diubah) + `~/.local/bin/rename-window` + shortcut `Alt+F2` + fungsi `nama` di
  `~/.bashrc`. Nama disimpan di `_NET_WM_VISIBLE_NAME` supaya tidak ditimpa aplikasi.

## Pengaturan

- TouchTamer: `~/.config/touchtamer/TouchTamer.ini`. Setelah diubah, jalankan ulang:
  ```bash
  pkill -f touchtamer.py
  touchtamer
  ```
- Gestur 3/4 jari, pinch, dan flick Back/Forward: `touchpad/src/touchpad-gestures.py`
  (ambang `START_PX`, `H_STEP_PX`, `COOLDOWN`, `COMMIT_DELAY`, `FIVE_HOLD`, `PINCH_STEP`,
  `NAV_DIST`, `NAV_TIME`, `ZOOM_LOCK`, `NAV_FINGER_RIGHT_IS_BACK`). Setelah diubah:
  ```bash
  sudo install -m 755 touchpad/src/touchpad-gestures.py /usr/local/bin/touchpad-gestures.py
  sudo systemctl restart touchpad-gestures
  ```
- Kecepatan scroll touchpad: `Option "ScrollPixelDistance"` di
  `/etc/X11/xorg.conf.d/40-libinput-touchpad.conf` (lebih besar = lebih lambat);
  coba langsung: `xinput set-prop <id> "libinput Scrolling Pixel Distance" 36`.
- Log:
  ```bash
  tail -f ~/.cache/touchtamer/TouchTamer.log     # set debug=1 dulu
  cat ~/.cache/touchtamer/touchtamer.err
  journalctl -u touchpad-gestures -f
  ```

## Menghapus

```bash
./uninstall.sh
```

Setelan XFCE (zoom, hotkey volume, xorg touchpad) sengaja dibiarkan.

## Troubleshooting

| Masalah | Cek |
|---|---|
| Gestur tidak jalan | Pastikan sesi X11: `echo $XDG_SESSION_TYPE` |
| 3/4/5 jari diam | `systemctl status touchpad-gestures`, lalu `libinput debug-events` |
| Brightness tidak berubah | Hanya layar bawaan; cek `/sys/class/backlight/` |
| Volume tidak berubah | `pactl get-sink-volume @DEFAULT_SINK@` |
| Layar ikut nge-zoom | `xfconf-query -c xfwm4 -p /general/zoom_desktop -s false` |
| Super tidak membuka pencarian | `pgrep -x xcape`; cek `xfconf-query -c xfce4-keyboard-shortcuts -p /commands/custom/XF86Search` |
| Pinch Firefox tidak zoom | Cek proses punya variabelnya: `tr '\0' '\n' < /proc/$(pgrep -x firefox-esr \| head -1)/environ \| grep XINPUT2`. Tutup **semua** jendela Firefox lalu buka lagi. Jalankan `./firefox/setup-firefox.sh` ulang bila perlu |
| Flick Back/Forward tidak jalan | `journalctl -u touchpad-gestures -f`, lalu flick: log menjelaskan alasannya (`too-slow`, `not-straight`, `page is zoomed`). Pastikan jendela aktif browser |
| TouchTamer diam setelah error | Baca `~/.cache/touchtamer/touchtamer.err` |
| Alt+Tab tanpa judul / nama hilang | Pastikan yang jalan xfwm4 patch: `command -v xfwm4` harus `/usr/local/bin/xfwm4`. Pasang ulang: `./window-titles/setup-window-titles.sh` |

## Struktur repo

```
linux-setup/
├── install.sh                 # pasang semua
├── uninstall.sh               # lepas semua
├── touchpad/                  # TouchTamer + gestur 3/4 jari
│   ├── install.sh
│   ├── uninstall.sh
│   ├── bin/TouchTamer.ini
│   └── src/
│       ├── gesture.py
│       ├── touchtamer.py
│       └── touchpad-gestures.py
├── super-search/              # tap Super -> cari aplikasi
│   ├── install.sh
│   ├── super-search
│   └── super-search.desktop.in
├── xfce/
│   ├── 40-libinput-touchpad.conf
│   └── setup-xfce.sh
├── firefox/                   # pinch-to-zoom Firefox di X11 (XInput2 + pref APZ)
│   ├── setup-firefox.sh
│   └── uninstall.sh
├── dock/                      # dock Plank ala macOS (zoom saat hover)
│   ├── setup-dock.sh
│   ├── uninstall.sh
│   └── launchers/
├── compiz/                    # jendela jelly + magic lamp (pengganti xfwm4)
│   ├── setup-compiz.sh
│   ├── uninstall.sh
│   ├── Default.ini
│   └── bin/ (compiz-coba, balik-xfwm4)
├── window-titles/             # nama jendela di alt+tab + rename Alt+F2
│   ├── setup-window-titles.sh
│   ├── uninstall.sh
│   ├── rename-window
│   └── xfwm4-4.20-window-titles.patch
├── terminal-font/             # Tilix pakai Comic Sans MS versi monospace
│   ├── install.sh             # unduh corefonts, buat "Comic Sans MS Mono", pasang
│   ├── make-mono.py           # samakan lebar huruf (butuh python3-fonttools)
│   └── font-terminal          # font-terminal default|comic [ukuran]|hapus|status
├── file-manager/             # fm1-nemo: folder selalu dibuka Nemo
└── system/
    ├── fnlock.service
    ├── mode-daya-charger.service, 86-mode-daya.rules   # mode ikut charger
    ├── mode-daya             # pindah mode daya penuh/hemat
    └── 96-ac-performa.conf   # nilai TLP untuk kedua mode
```

Lisensi MIT.
