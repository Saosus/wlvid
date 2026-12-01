#!/bin/bash
# Exercises hyprland.c (auto-pause logic) without Hyprland, against a fake IPC server.
#
#   tests/hyprland-fake/run.sh          (run from the repository root, after `make`)
#
# fake_hyprland.py serves two monitors (eDP-1 1920x1080 active, HDMI-A-1 with DPMS off)
# and one of the JSON client scenarios. query_states.c calls hyprland_query_states() for
# every pause mode and prints one line per mode. Expected results:
#   scen_tiled  two tiled windows with gaps (~96% of the monitor)  covered: PAUSE
#   scen_small  one small floating window + a fullscreen window on ANOTHER workspace
#                                                                  covered: play
#   scen_fs     fullscreen window                                  every mode: PAUSE
set -e
cd "$(dirname "$0")/../.."
DIR=tests/hyprland-fake
BIN=$(mktemp -d)
gcc -std=c11 -Isrc -Iprotocols $(pkg-config --cflags json-c wayland-client egl glesv2 wayland-egl) \
    "$DIR/query_states.c" src/hyprland.c -o "$BIN/query_states" $(pkg-config --libs json-c)

export XDG_RUNTIME_DIR="$BIN/run" HYPRLAND_INSTANCE_SIGNATURE=TEST
mkdir -p "$XDG_RUNTIME_DIR/hypr/TEST"
for sc in tiled small fs; do
    python3 "$DIR/fake_hyprland.py" "$DIR/scen_$sc.json" "$XDG_RUNTIME_DIR/hypr/TEST" &
    PID=$!
    sleep 0.6
    echo "== scenario: $sc"
    for m in covered any tiled fullscreen; do "$BIN/query_states" $m; done
    kill $PID; wait $PID 2>/dev/null || true
done
rm -rf "$BIN"
