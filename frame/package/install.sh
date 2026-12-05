#!/bin/sh
# QuestLHSync for the Steam Frame: run on the headset (Desktop Mode's terminal, or ssh) from the unpacked folder.
# Needs no root: lhsyncd runs as a systemd user service, and the questlhsync_frame driver in the headset's own SteamVR
# lends it the camera buffers. Restarts SteamVR on the headset so it loads the driver.
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
DEST=$HOME/.local/share/questlhsync
UNIT=$HOME/.config/systemd/user/questlhsync.service
VRPATHREG=/opt/steamvr/bin/linuxarm64/vrpathreg
# Desktop Mode's terminal has XDG_RUNTIME_DIR=/run/user/<uid>/nested_plasma, where systemctl --user finds no systemd
export XDG_RUNTIME_DIR=/run/user/$(id -u)
systemctl --user show-environment >/dev/null 2>&1 ||
  { echo "systemctl --user finds no systemd at $XDG_RUNTIME_DIR: run this in Desktop Mode's terminal (ssh counts too), not from Game Mode's console" >&2; exit 1; }
[ -x "$VRPATHREG" ] || { echo "SteamVR not found in /opt/steamvr: is this a Steam Frame?" >&2; exit 1; }
# every file this copies, checked up front: run from a wrong folder (the tarball's parent, say) fails here with the
# file's name, rather than leaving an older install half-updated
for f in lhsyncd questlhsync.service questlhsync_frame/driver.vrdrivermanifest \
         questlhsync_frame/bin/linuxarm64/driver_questlhsync_frame.so; do
  [ -f "$HERE/$f" ] || { echo "$HERE has no $f: run install.sh from the unpacked QuestLHSync-frame folder" >&2; exit 1; }
done

systemctl --user stop questlhsync.service 2>/dev/null || true
mkdir -p "$DEST/questlhsync_frame/bin/linuxarm64" "$(dirname "$UNIT")"
# new files next to the old ones, then renamed over them: SteamVR may have the old driver loaded
put() { cp "$HERE/$1" "$DEST/$1.new" && chmod "$2" "$DEST/$1.new" && mv -f "$DEST/$1.new" "$DEST/$1"; }
put lhsyncd 755
put questlhsync_frame/driver.vrdrivermanifest 644
put questlhsync_frame/bin/linuxarm64/driver_questlhsync_frame.so 755
cp "$HERE/questlhsync.service" "$UNIT"

"$VRPATHREG" adddriver "$DEST/questlhsync_frame" >/dev/null 2>&1 || { echo "vrpathreg adddriver failed" >&2; exit 1; }
systemctl --user daemon-reload
systemctl --user enable --now questlhsync.service
echo "lhsyncd installed in $DEST and running"
# never touches a running SteamVR: loading the new driver needs one restart of it, which is his to do
if systemctl --user is-active --quiet steamvr.service; then
  echo "restart SteamVR on the headset once to load the questlhsync_frame driver: systemctl --user restart steamvr.service"
else
  echo "start SteamVR on the headset once to load the questlhsync_frame driver"
fi
echo "done: start SteamVR on the PC"
echo "on the headset: journalctl --user -u questlhsync is lhsyncd's log; once SteamVR runs, ls /run/user/$(id -u)/questlhsync shows xrfds.sock"
