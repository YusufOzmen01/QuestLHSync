#!/bin/sh
# Builds the SteamVR driver for this Linux host: driver/questlhsync/bin/linux64/driver_questlhsync.so, and the
# desktop dashboard app next to it when cairo and X11 are here to build against (the Frame's arm64 driver is
# frame/build.py's). Needs a C++17 compiler; CXX overrides it. The Windows driver, dashboard app and installer are
# build.bat's. To install: the questlhsync folder goes into SteamVR's drivers directory (README.md).
set -e
cd "$(dirname "$0")"
CXX=${CXX:-c++}
case $(uname -m) in
  x86_64) ARCH=linux64 ;;
  aarch64 | arm64) ARCH=linuxarm64 ;;
  *) echo "unsupported architecture: $(uname -m)" >&2; exit 1 ;;
esac
OUT=driver/questlhsync/bin/$ARCH
mkdir -p "$OUT"
# endbr64 at the driver's entry points, for a host whose SteamVR enforces Intel CET's indirect branch tracking
CET=
if echo 'int main() { return 0; }' | $CXX -fcf-protection=branch -x c++ - -o /dev/null 2>/dev/null; then
  CET=-fcf-protection=branch
fi
$CXX -std=c++17 -O2 -Wall $CET -fPIC -shared -pthread -fvisibility=hidden \
  -Ithird_party/openvr/headers \
  src/driver/driver_main.cpp src/driver/sync.cpp src/driver/net.cpp \
  src/driver/gravity.cpp src/driver/relations.cpp src/driver/openhouse.cpp \
  -o "$OUT/driver_questlhsync.so"
echo "built $OUT/driver_questlhsync.so"

# The desktop dashboard app, when cairo and X11 are here to build against (a desktop has them at run time)
if command -v pkg-config >/dev/null 2>&1 && pkg-config --exists cairo x11; then
  $CXX -std=c++17 -O2 -Wall $CET $(pkg-config --cflags cairo x11) src/overlay/overlay_main.cpp \
    $(pkg-config --libs cairo x11) -o "$OUT/QuestLHSync"
  echo "built $OUT/QuestLHSync"
else
  echo "(skipped the dashboard app: pkg-config has no cairo x11 — the driver alone works)"
fi