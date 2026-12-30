#!/bin/bash
# mk_setup_video.sh [MASTERS_DIR] [OUT_DIR]: the setup's background clips. setup_g2560x1600.kvd plays
# behind every page, setup_b2560x1600.kvd behind the account step. system/setup_screen.cpp plays them
# on every screen, and the live wallpaper ring's fill fit crops them to the screen's shape and scales
# them.
set -e
M=${1:-$HOME/claude-play-spare/sketch}
O=${2:-$(dirname "$0")/../../src/assets/setup}
T=$(dirname "$0")/../mk_kvid.py
Q=${SETUP_KVID_QUALITY:-6}
mkdir -p "$O"
mk() { python3 "$T" "$1" "$O/$2.kvd" --width "$3" --fps 60 --quality "$Q" 2>&1 | grep -v "a.pcm\|does not contain\|output file" || true; }
mk "$M/multires/girl-loop-2560x1600.mp4" setup_g2560x1600 2560
BF=${SETUP_BRIDGE_FPS:-30}
python3 "$T" "$M/bridge/bridge-loop-ai-2560x1600.mp4" "$O/setup_b2560x1600.kvd" --width 2560 --fps "$BF" --quality "$Q" 2>&1 | grep -v "a.pcm\|does not contain\|output file" || true
ls -la "$O"
# end
