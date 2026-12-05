#!/bin/sh
# Install FilmBox 1.0.1 (Native C++20 Fujifilm retro camera) + curated LUTs on Cardputer Zero.
# Run ON the device, from the repository root directory.
set -e
SRC=$(cd "$(dirname "$0")" && pwd)
BIN="$SRC/native/build/filmbox-native"
SYS_SHARE=/usr/share/filmbox
SYS_LUTDIR="$SYS_SHARE/luts"
USER_LUTDIR="$HOME/.config/filmbox/luts"

echo "== 1/4 build FilmBox Native 1.0.1 (if not already built)"
if [ ! -x "$BIN" ]; then
  (cd "$SRC/native" && chmod +x build.sh && ./build.sh)
fi

echo "== 2/4 install /usr/bin/filmbox and assets"
sudo mkdir -p /usr/bin "$SYS_LUTDIR" "$SYS_SHARE/config"
if [ -f /usr/bin/filmbox ] && [ ! -f /usr/bin/filmbox.bak-pre100 ]; then
  sudo cp /usr/bin/filmbox /usr/bin/filmbox.bak-pre100
fi
sudo install -m 755 "$BIN" /usr/bin/filmbox
if [ -f "$SRC/native/config/low-memory.yaml" ]; then
  sudo install -m 644 "$SRC/native/config/low-memory.yaml" "$SYS_SHARE/config/low-memory.yaml"
fi
if [ -f "$SRC/shutter.wav" ]; then
  sudo install -m 644 "$SRC/shutter.wav" "$SYS_SHARE/shutter.wav"
fi
for f in LICENSE NOTICE; do
  if [ -f "$SRC/native/$f" ]; then
    sudo install -m 644 "$SRC/native/$f" "$SYS_SHARE/$f"
  fi
done

if [ -d /usr/share/APPLaunch/applications ]; then
  sudo mkdir -p /usr/share/APPLaunch/share/images
  if [ -f "$SRC/icon-100.png" ]; then
    sudo install -m 644 "$SRC/icon-100.png" /usr/share/APPLaunch/share/images/filmbox.png
  fi
  cat <<'EOF' | sudo tee /usr/share/APPLaunch/applications/filmbox.desktop >/dev/null
[Desktop Entry]
Type=Application
Name=FilmBox
Comment=Fujifilm retro pixel camera: film LUTs, 8MP, H.264+AAC, QR share
Exec=/usr/bin/filmbox ui
Icon=share/images/filmbox.png
Terminal=false
Categories=Graphics;
StartupNotify=false
EOF
fi

echo "== 3/4 install curated LUT pack"
sudo rm -f "$SYS_LUTDIR"/*.cube 2>/dev/null || true
sudo cp "$SRC"/luts/*.cube "$SYS_LUTDIR"/ 2>/dev/null || true
mkdir -p "$USER_LUTDIR"
COUNT=$(ls -1 "$SYS_LUTDIR"/*.cube 2>/dev/null | wc -l)
echo "   $COUNT built-in LUTs in $SYS_LUTDIR (custom LUTs in $USER_LUTDIR)"

echo "== 4/4 runtime dependencies"
for pkg in alsa-utils ffmpeg libturbojpeg0 libegl1 libgles2; do
  if dpkg -s "$pkg" >/dev/null 2>&1; then
    echo "   $pkg ok"
  else
    sudo apt-get install -y "$pkg" >/dev/null 2>&1 && echo "   $pkg installed" \
      || echo "   $pkg MISSING - install later: sudo apt install $pkg"
  fi
done

pkill -x filmbox 2>/dev/null || true
pkill -x filmbox-native 2>/dev/null || true
pkill -f '/usr/lib/filmbox/filmbox.py' 2>/dev/null || true
echo
echo "Done. Reopen FilmBox from APPLaunch (or run: filmbox ui)."
echo "  5/L = Film Picker   , / = Prev/Next LUT   T = Sub-LCD/OVF   W = Wi-Fi QR+LUT Upload   9 = Gallery"
