#!/usr/bin/env bash
# Unpacks Signal Siege's package in a new folder and runs it from there, in
# French. French shows only if the pack's French file loaded (the game falls
# back to English without it), and --fail-on-missing-text fails the run if
# any French text is missing. The folder and the player's data folder have
# characters no single Windows code page holds, and all the game writes must go
# in one folder there, its log included.
# Usage: run-shipped-siege.sh <packages folder> <folder to run in>
set -euo pipefail
packages=$1
work="$2/Zoë 東京"
mkdir -p "$work/data"
cd "$work"
for archive in "$packages"/signal_siege-*.zip "$packages"/signal_siege-*.tar.gz; do
  if [ -e "$archive" ]; then
    cmake -E tar xf "$archive"
  fi
done
game=$(ls -d signal_siege-*/)
data="$PWD/data"
if command -v cygpath > /dev/null; then
  data=$(cygpath -w "$data")
fi
XDG_DATA_HOME="$data" APPDATA="$data" SDL_VIDEO_DRIVER=dummy SDL_AUDIO_DRIVER=dummy "./${game}signal_siege" --headless --frames=120 --seed=7 \
  --locale=fr --fail-on-missing-text --mute --report=report.json
grep -q '"status": "ok"' report.json
grep -q '"locale": "fr"' report.json
test -f "${game}licenses/SDL.txt"
test -s data/kin/signal_siege/log.txt
test "$(find data -mindepth 1 -maxdepth 2 | sort | tr '\n' ' ')" = "data/kin data/kin/signal_siege "
echo "Signal Siege ran from $work/$game"
