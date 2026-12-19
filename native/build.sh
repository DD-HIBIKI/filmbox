#!/bin/sh
set -eu
cd "$(dirname "$0")"

SYSROOT="${FB_SYSROOT:-$HOME/.cache/filmbox-sysroot}"
BUILD_DIR="${FB_BUILD_DIR:-build}"
DO_BOOTSTRAP=0
TESTS_ONLY=0

for arg in "$@"; do
  case "$arg" in
    --bootstrap-sysroot) DO_BOOTSTRAP=1 ;;
    --tests-only) TESTS_ONLY=1 ;;
    -h|--help)
      echo "Usage: ./build.sh [--bootstrap-sysroot] [--tests-only]"
      echo "  --bootstrap-sysroot  Download libcamera-dev/libturbojpeg0-dev/EGL/GLES dev into \$FB_SYSROOT without sudo"
      echo "  --tests-only         Build and run portable C++20 unit tests only"
      exit 0
      ;;
  esac
done

command -v g++ >/dev/null || { echo "Missing g++" >&2; exit 1; }

repair_sysroot_links() {
  LIBDIR="$SYSROOT/usr/lib/aarch64-linux-gnu"
  [ -d "$LIBDIR" ] || return 0
  for link in "$LIBDIR"/*.so; do
    [ -L "$link" ] || continue
    if [ ! -e "$link" ]; then
      tgt="$(readlink "$link")"
      case "$tgt" in
        /*) ;;
        *)
          if [ -e "/usr/lib/aarch64-linux-gnu/$tgt" ]; then
            ln -sf "/usr/lib/aarch64-linux-gnu/$tgt" "$link"
          fi
          ;;
      esac
    fi
  done
}

if [ "$DO_BOOTSTRAP" -eq 1 ]; then
  echo "Bootstrapping userspace dev sysroot at $SYSROOT (no sudo)..."
  mkdir -p "$SYSROOT/debs"
  (
    cd "$SYSROOT/debs"
    apt-get download libcamera-dev libturbojpeg0-dev libjpeg62-turbo-dev libegl-dev libgles-dev libgl-dev libglx-dev libglvnd-dev 2>/dev/null || true
    for deb in *.deb; do
      [ -f "$deb" ] && dpkg-deb -x "$deb" "$SYSROOT"
    done
  )
  for pc in "$SYSROOT"/usr/lib/aarch64-linux-gnu/pkgconfig/*.pc "$SYSROOT"/usr/share/pkgconfig/*.pc; do
    [ -f "$pc" ] || continue
    sed -i "s|^prefix=/usr$|prefix=$SYSROOT/usr|" "$pc"
    sed -i "s|^includedir=/usr/|includedir=$SYSROOT/usr/|" "$pc"
    sed -i "s|^libdir=/usr/|libdir=$SYSROOT/usr/|" "$pc"
  done
  repair_sysroot_links
  echo "Sysroot ready at $SYSROOT"
fi

repair_sysroot_links

EXTRA_PC=""
if [ -d "$SYSROOT/usr/lib/aarch64-linux-gnu/pkgconfig" ]; then
  EXTRA_PC="$SYSROOT/usr/lib/aarch64-linux-gnu/pkgconfig:$SYSROOT/usr/share/pkgconfig"
  export PKG_CONFIG_PATH="${EXTRA_PC}${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
fi

mkdir -p "$BUILD_DIR"

# Prefer CMake if installed; otherwise compile directly with g++ + pkg-config (works on stock CPZ).
if command -v cmake >/dev/null && [ "${FB_FORCE_DIRECT:-0}" != "1" ]; then
  if [ "$TESTS_ONLY" -eq 1 ]; then
    cmake -S . -B "$BUILD_DIR" -DCMAKE_BUILD_TYPE=Release -DFB_HOST_TESTS_ONLY=ON
  else
    cmake -S . -B "$BUILD_DIR" -DCMAKE_BUILD_TYPE=Release -DFB_HOST_TESTS_ONLY=OFF
  fi
  cmake --build "$BUILD_DIR" --parallel 1
  ctest --test-dir "$BUILD_DIR" --output-on-failure
  exit 0
fi

echo "Building directly with g++ (cmake not installed or FB_FORCE_DIRECT=1)..."
CXXFLAGS="-std=c++20 -O2 -Wall -Wextra -Wpedantic -Isrc"
CXXFLAGS_FAST="-std=c++20 -O3 -Wall -Wextra -Wpedantic -Isrc"

needs_rebuild() {
  out="$1"
  shift
  [ -f "$out" ] || return 0
  for dep in "$@"; do
    [ "$dep" -nt "$out" ] && return 0
  done
  return 1
}

# Compile core LUT/CPU object first (reused by lut_tests and filmbox-native)
if needs_rebuild "$BUILD_DIR/fb_lut.o" src/fb_lut.cpp src/fb_lut.hpp src/fb_geometry.hpp src/fb_settings.hpp src/fb_log.hpp; then
  echo "  CXX src/fb_lut.cpp"
  g++ $CXXFLAGS_FAST -c src/fb_lut.cpp -o "$BUILD_DIR/fb_lut.o"
fi
if needs_rebuild "$BUILD_DIR/fb_film_cpu.o" src/fb_film_cpu.cpp src/fb_film_cpu.hpp src/fb_lut.hpp src/fb_geometry.hpp; then
  echo "  CXX src/fb_film_cpu.cpp"
  g++ $CXXFLAGS_FAST -c src/fb_film_cpu.cpp -o "$BUILD_DIR/fb_film_cpu.o"
fi

# Always build & run portable unit tests
for t in settings_tests geometry_tests canvas_tests qr_tests hdr_tests imu_tests live_tests; do
  if needs_rebuild "$BUILD_DIR/$t" "tests/${t}.cpp" src/fb_audio.hpp src/fb_date_stamp.hpp src/fb_hdr.hpp src/fb_imu.hpp src/fb_live.hpp src/fb_settings.hpp src/fb_geometry.hpp src/fb_canvas.hpp src/fb_ui.hpp src/fb_debounce.hpp src/fb_log.hpp src/fb_os.hpp src/fb_qr.hpp src/font.inc; then
    echo "  CXX $t"
    g++ $CXXFLAGS "tests/${t}.cpp" -lpthread -o "$BUILD_DIR/$t"
  fi
  "$BUILD_DIR/$t"
done
if needs_rebuild "$BUILD_DIR/lut_tests" tests/lut_tests.cpp "$BUILD_DIR/fb_lut.o" "$BUILD_DIR/fb_film_cpu.o" src/fb_lut.hpp src/fb_film_cpu.hpp; then
  echo "  CXX lut_tests"
  g++ $CXXFLAGS tests/lut_tests.cpp "$BUILD_DIR/fb_lut.o" "$BUILD_DIR/fb_film_cpu.o" -lpthread -o "$BUILD_DIR/lut_tests"
fi
"$BUILD_DIR/lut_tests"

if [ "$TESTS_ONLY" -eq 1 ]; then
  echo "Portable tests passed."
  exit 0
fi

command -v pkg-config >/dev/null || { echo "Missing pkg-config" >&2; exit 1; }
pkg-config --atleast-version=0.8 libcamera || {
  echo "Missing libcamera >= 0.8 dev headers. Run ./build.sh --bootstrap-sysroot (no sudo) or install libcamera-dev." >&2
  exit 1
}
pkg-config --exists libturbojpeg || {
  echo "Missing libturbojpeg dev headers. Run ./build.sh --bootstrap-sysroot (no sudo) or install libturbojpeg0-dev." >&2
  exit 1
}

CAM_CFLAGS="$(pkg-config --cflags libcamera)"
CAM_LIBS="$(pkg-config --libs libcamera)"
TJ_CFLAGS="$(pkg-config --cflags libturbojpeg)"
TJ_LIBS="$(pkg-config --libs libturbojpeg)"
GL_CFLAGS="-I$SYSROOT/usr/include"
GL_LIBS="-lEGL -lGLESv2 -ldl"
SYS_LDFLAGS=""
if [ -d "$SYSROOT/usr/lib/aarch64-linux-gnu" ]; then
  SYS_LDFLAGS="-L$SYSROOT/usr/lib/aarch64-linux-gnu -Wl,-rpath-link,/usr/lib/aarch64-linux-gnu"
fi

echo "Target: $(uname -m); libcamera $(pkg-config --modversion libcamera)"

if needs_rebuild "$BUILD_DIR/fb_film_gpu.o" src/fb_film_gpu.cpp src/fb_film_gpu.hpp src/fb_film_cpu.hpp src/fb_lut.hpp src/fb_geometry.hpp; then
  echo "  CXX src/fb_film_gpu.cpp"
  g++ $CXXFLAGS_FAST $GL_CFLAGS -c src/fb_film_gpu.cpp -o "$BUILD_DIR/fb_film_gpu.o"
fi
if needs_rebuild "$BUILD_DIR/fb_jpeg.o" src/fb_jpeg.cpp src/fb_jpeg.hpp src/fb_hdr.hpp src/fb_geometry.hpp; then
  echo "  CXX src/fb_jpeg.cpp"
  g++ $CXXFLAGS $TJ_CFLAGS -c src/fb_jpeg.cpp -o "$BUILD_DIR/fb_jpeg.o"
fi
if needs_rebuild "$BUILD_DIR/fb_camera.o" src/fb_camera.cpp src/fb_camera.hpp src/fb_geometry.hpp src/fb_os.hpp src/fb_log.hpp src/fb_settings.hpp; then
  echo "  CXX src/fb_camera.cpp"
  g++ $CXXFLAGS $CAM_CFLAGS -c src/fb_camera.cpp -o "$BUILD_DIR/fb_camera.o"
fi
if needs_rebuild "$BUILD_DIR/fb_gallery.o" src/fb_gallery.cpp src/fb_gallery.hpp src/fb_canvas.hpp src/fb_ui.hpp src/fb_log.hpp src/font.inc; then
  echo "  CXX src/fb_gallery.cpp"
  g++ $CXXFLAGS $TJ_CFLAGS -c src/fb_gallery.cpp -o "$BUILD_DIR/fb_gallery.o"
fi
if needs_rebuild "$BUILD_DIR/fb_wifi_share.o" src/fb_wifi_share.cpp src/fb_wifi_share.hpp src/fb_live.hpp src/fb_qr.hpp src/fb_gallery.hpp src/fb_canvas.hpp src/fb_ui.hpp src/fb_lut.hpp src/fb_settings.hpp src/fb_log.hpp; then
  echo "  CXX src/fb_wifi_share.cpp"
  g++ $CXXFLAGS $TJ_CFLAGS -c src/fb_wifi_share.cpp -o "$BUILD_DIR/fb_wifi_share.o"
fi
if needs_rebuild "$BUILD_DIR/fb_video.o" src/fb_video.cpp src/fb_video.hpp src/fb_jpeg.hpp src/fb_geometry.hpp src/fb_log.hpp; then
  echo "  CXX src/fb_video.cpp"
  g++ $CXXFLAGS -c src/fb_video.cpp -o "$BUILD_DIR/fb_video.o"
fi
if needs_rebuild "$BUILD_DIR/main.o" src/main.cpp src/fb_audio.hpp src/fb_camera.hpp src/fb_canvas.hpp src/fb_date_stamp.hpp src/fb_debounce.hpp src/fb_display.hpp src/fb_film.hpp src/fb_film_cpu.hpp src/fb_film_gpu.hpp src/fb_gallery.hpp src/fb_geometry.hpp src/fb_hdr.hpp src/fb_imu.hpp src/fb_jpeg.hpp src/fb_log.hpp src/fb_lut.hpp src/fb_os.hpp src/fb_qr.hpp src/fb_settings.hpp src/fb_ui.hpp src/fb_video.hpp src/fb_wifi_share.hpp src/fb_live.hpp src/font.inc; then
  echo "  CXX src/main.cpp"
  g++ $CXXFLAGS $CAM_CFLAGS $TJ_CFLAGS $GL_CFLAGS -c src/main.cpp -o "$BUILD_DIR/main.o"
fi

OBJS="$BUILD_DIR/main.o $BUILD_DIR/fb_camera.o $BUILD_DIR/fb_jpeg.o $BUILD_DIR/fb_lut.o $BUILD_DIR/fb_film_cpu.o $BUILD_DIR/fb_film_gpu.o $BUILD_DIR/fb_gallery.o $BUILD_DIR/fb_wifi_share.o $BUILD_DIR/fb_video.o"
if needs_rebuild "$BUILD_DIR/filmbox-native" $OBJS; then
  echo "  LD  filmbox-native"
  g++ $OBJS $SYS_LDFLAGS $CAM_LIBS $TJ_LIBS $GL_LIBS -lpthread -o "$BUILD_DIR/filmbox-native"
fi
echo "Built $BUILD_DIR/filmbox-native ($(stat -c%s "$BUILD_DIR/filmbox-native" 2>/dev/null || echo ?) bytes)"
