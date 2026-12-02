#!/bin/sh
# Runs WiiUStation.wuhb in the Cemu emulator on a Linux machine without a screen or a GPU (for example a cloud
# container) and saves a screenshot.  Cemu comes from Flathub; the picture is drawn by Mesa in software.
#
#   tools/cemu/run.sh [seconds] [screenshot.png] [game.exe/.cue...]
#
# With a game, it is opened at start ("Open the last game at start"), so no controller is needed.
# First run as root: apt-get install flatpak xvfb openbox imagemagick dbus
# Speed in Cemu means nothing for the console; it shows whether the picture is right.
set -e
WAIT=${1:-90}
SHOT=${2:-cemu.png}
GAME=$3
APP=$(cd "$(dirname "$0")/../.." && pwd)/WiiUStation.wuhb
CEMU=info.cemu.Cemu
DATA=$HOME/.var/app/$CEMU/data/Cemu
CONF=$HOME/.var/app/$CEMU/config/Cemu/settings.xml
SD=$DATA/sdcard

flatpak --user remote-add --if-not-exists flathub https://dl.flathub.org/repo/flathub.flatpakrepo
flatpak --user info $CEMU >/dev/null 2>&1 || flatpak --user install -y --noninteractive flathub $CEMU

export DISPLAY=${DISPLAY:-:99}
pgrep -x Xvfb >/dev/null || { Xvfb "$DISPLAY" -screen 0 1280x720x24 >/dev/null 2>&1 & sleep 2; }
pgrep -x openbox >/dev/null || { openbox >/dev/null 2>&1 & sleep 1; }
pgrep -f "dbus-daemon --system" >/dev/null || { mkdir -p /run/dbus; rm -f /run/dbus/pid /run/dbus/system_bus_socket; dbus-daemon --system --fork; }

# Cemu's first start writes its settings (and shows a setup window): start it once and close it
if [ ! -f "$CONF" ]; then
  dbus-run-session -- flatpak run --user $CEMU >/dev/null 2>&1 &
  sleep 20
  pkill -f Cemu_relwithdebinfo || true
  sleep 2
fi
# no sound card: opening the TV audio device would hang Cemu before the app starts.  OpenGL works with Mesa.
sed -i -e 's#<TVDevice>[^<]*</TVDevice>#<TVDevice></TVDevice>#' "$CONF"
python3 - "$CONF" <<'P'
import re, sys
p = sys.argv[1]; s = open(p).read()
s = re.sub(r'(<Graphic>\s*<api>)\d(</api>)', r'\g<1>0\2', s, count=1)
open(p, 'w').write(s)
P

mkdir -p "$SD/wiiu/apps/WiiUStation" /tmp/cemu_app
cp "$APP" /tmp/cemu_app/
if [ -n "$GAME" ]; then
  mkdir -p "$SD/games"
  cp "$GAME" "$SD/games/"
  CFG=$SD/wiiu/apps/WiiUStation/settings.cfg
  touch "$CFG"
  for kv in "autostart = 1" "games_dir = fs:/vol/external01/games" "games_chosen = 1"; do
    k=${kv%% *}
    grep -q "^$k " "$CFG" && sed -i "s#^$k .*#$kv#" "$CFG" || echo "$kv" >> "$CFG"
  done
  echo "fs:/vol/external01/games/$(basename "$GAME")" > "$SD/wiiu/apps/WiiUStation/recent.txt"
fi

pkill -f Cemu_relwithdebinfo || true
sleep 2
dbus-run-session -- flatpak run --user --filesystem=/tmp/cemu_app $CEMU -g /tmp/cemu_app/WiiUStation.wuhb >/dev/null 2>&1 &
sleep "$WAIT"
import -window root "$SHOT"
echo "screenshot: $SHOT"
echo "WiiUStation log: $SD/wiiu/apps/WiiUStation/log.txt"
echo "Cemu log: $DATA/log.txt"
