#!/usr/bin/env bash
# FuInstaller build script (MinGW-w64 via w64devkit).
# Usage:  W64DEVKIT=/path/to/w64devkit bash scripts/build.sh
#         (or simply put any MinGW-w64 g++ in PATH; w64devkit is only a convenience)
# Env:    W64DEVKIT=/path/to/w64devkit   (default: D:/FuInstaller_work/w64devkit/w64devkit if present)
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

if [ -n "${W64DEVKIT:-}" ]; then
  export PATH="$W64DEVKIT/bin:$PATH"
elif [ -d "/d/FuInstaller_work/w64devkit/w64devkit/bin" ]; then
  export PATH="/d/FuInstaller_work/w64devkit/w64devkit/bin:$PATH"
fi

if ! command -v g++ >/dev/null 2>&1; then
  echo "g++ not found. Install MinGW-w64 (e.g. w64devkit) and set W64DEVKIT to its root, or put g++ in PATH." >&2
  exit 1
fi

BUILD=build
OBJ="$BUILD/obj"
mkdir -p "$OBJ/miaoui" "$OBJ/app" dist

CXX=g++
CC=gcc
WINDRES=windres

COMMON_FLAGS=(
  -DWIN32 -DUNICODE -D_UNICODE -DNDEBUG -D_LIB -D_DISABLE_VECTOR_ANNOTATION
  -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00 -DNTDDI_VERSION=0x0A000000
)

# --- 1) MiaoUI Lite library ------------------------------------------------
MIAO_SRC=third_party/MiaoUILite/MiaoUI/src
MIAO_OBJS=()
for f in $(find "$MIAO_SRC/source" -name '*.cpp' | sort); do
  name=$(echo "$f" | sed 's#/#_#g; s#\.cpp$#.o#')
  out="$OBJ/miaoui/$name"
  MIAO_OBJS+=("$out")
  if [ ! -f "$out" ] || [ "$f" -nt "$out" ]; then
    echo "[cc] MiaoUI $f"
    $CXX -std=c++17 -O2 -c -include math.h -include algorithm -include share.h -fno-access-control \
      -Icompat -Ithird_party/MiaoUILite -I"$MIAO_SRC/include" \
      "${COMMON_FLAGS[@]}" "$f" -o "$out"
  fi
done

# --- 2) miniz ---------------------------------------------------------------
if [ ! -f "$OBJ/app/miniz.o" ] || [ third_party/miniz/miniz.c -nt "$OBJ/app/miniz.o" ]; then
  echo "[cc] miniz"
  $CC -O2 -c third_party/miniz/miniz.c -Ithird_party/miniz -o "$OBJ/app/miniz.o"
fi

# --- 3) application ---------------------------------------------------------
APP_OBJS=("$OBJ/app/miniz.o")
for f in src/main.cpp src/installer.cpp src/http.cpp src/json.cpp src/zipx.cpp; do
  name=$(basename "$f" .cpp).o
  out="$OBJ/app/$name"
  APP_OBJS+=("$out")
  if [ ! -f "$out" ] || [ "$f" -nt "$out" ] || [ src/installer.h -nt "$out" ]; then
    echo "[cc] $f"
    $CXX -std=c++17 -O2 -c -include math.h -include cmath -include algorithm -include share.h -fno-access-control \
      -Icompat -Ithird_party/MiaoUILite -I"$MIAO_SRC/include" -Ithird_party/miniz -Isrc \
      "${COMMON_FLAGS[@]}" "$f" -o "$out"
  fi
done

# --- 4) resource (icon) -----------------------------------------------------
if [ ! -f "$OBJ/app.res.o" ] || [ resources/app.ico -nt "$OBJ/app.res.o" ]; then
  echo "[rc] resources/app.rc"
  $WINDRES -i resources/app.rc -o "$OBJ/app.res.o"
fi

# --- 5) link ----------------------------------------------------------------
echo "[ld] dist/FuInstaller.exe"
$CXX -municode -mwindows -static -static-libgcc -static-libstdc++ \
  "${MIAO_OBJS[@]}" "${APP_OBJS[@]}" "$OBJ/app.res.o" \
  -o dist/FuInstaller.exe \
  -lwinhttp -lgdiplus -lshlwapi -lmsimg32 -lwinmm -luxtheme -limm32 -ldwmapi \
  -lole32 -loleaut32 -luuid -lcomdlg32 -lcomctl32 -lgdi32 -lshell32 \
  -luser32 -ladvapi32 -lversion

ls -la dist/FuInstaller.exe
