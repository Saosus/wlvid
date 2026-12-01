#!/bin/bash
# End-to-end smoke test: real wlvid binary against a headless sway (software rendering).
# Needs: sway, ffmpeg (CLI, to generate test clips). Optional: grim (screenshot check).
#
#   make && tests/smoke-headless.sh
#
# What it checks: the daemon attaches to a monitor, plays, answers every wlvid-ctl command,
# switches wallpapers (video -> gif), runs the --on-change hook with a fresh palette PNG,
# survives a bad `set`, and shuts down cleanly. It does NOT test VA-API or Hyprland
# (see tests/hyprland-fake for the pause logic).
set -u
cd "$(dirname "$0")/.."
WLVID=$PWD/wlvid CTL=$PWD/wlvid-ctl
T=$(mktemp -d); trap 'kill $SWAY $WP 2>/dev/null; rm -rf "$T"' EXIT
fail() { echo "FAIL: $*"; echo "--- wlvid log:"; cat "$T/wlvid.log" 2>/dev/null; exit 1; }
ok()   { echo "ok:   $*"; }

command -v sway >/dev/null   || { echo "sway not installed"; exit 2; }
command -v ffmpeg >/dev/null || { echo "ffmpeg not installed"; exit 2; }

ffmpeg -loglevel error -y -f lavfi -i testsrc2=size=1280x720:rate=30 -t 3 -c:v libx264 -pix_fmt yuv420p "$T/a.mp4"
ffmpeg -loglevel error -y -f lavfi -i testsrc2=size=320x240:rate=10 -t 2 "$T/b.gif"

export XDG_RUNTIME_DIR="$T/run"; mkdir -m 700 "$XDG_RUNTIME_DIR"
export WLR_BACKENDS=headless WLR_LIBINPUT_NO_DEVICES=1 WLR_RENDERER=pixman LIBGL_ALWAYS_SOFTWARE=1
echo 'output HEADLESS-1 resolution 1920x1080 position 0 0' > "$T/sway.conf"
sway -c "$T/sway.conf" >"$T/sway.log" 2>&1 & SWAY=$!
for i in $(seq 50); do [ -S "$XDG_RUNTIME_DIR/wayland-1" ] && break; sleep 0.1; done
export WAYLAND_DISPLAY=wayland-1

"$WLVID" -v -d none -H 'echo "$(basename "$WLVID_FILE")" >> "$WLVID_SNAPSHOT.log"' "$T/a.mp4" >"$T/wlvid.log" 2>&1 & WP=$!
for i in $(seq 100); do [ -S "$XDG_RUNTIME_DIR/wlvid.sock" ] && break; sleep 0.1; done

"$CTL" status | grep -q "file=$T/a.mp4" || fail "status does not show the file"; ok "daemon up, status works"
grep -q "attached to output HEADLESS-1" "$T/wlvid.log" || fail "no output attached"; ok "attached to the monitor"
[ "$("$CTL" file)" = "$T/a.mp4" ] || fail "ctl file"; ok "ctl file"

for c in "fps 30" "fade 0.2" "mode fit" "mode fill" "pause-mode none" "pause-mode covered" "pause" "resume" "toggle" "toggle"; do
    "$CTL" $c >/dev/null || fail "ctl $c"
done; ok "pause/resume/fps/fade/mode/pause-mode commands"
"$CTL" fps abc 2>/dev/null && fail "invalid fps accepted"; ok "invalid input rejected"

"$CTL" set "$T/b.gif" --fade 0.2 >/dev/null || fail "set gif"
[ "$("$CTL" file)" = "$T/b.gif" ] || fail "file after set"; ok "video -> gif switch"
"$CTL" set "$T/missing.mp4" 2>/dev/null && fail "set of a missing file succeeded"
[ "$("$CTL" file)" = "$T/b.gif" ] || fail "wallpaper lost after bad set"; ok "bad set keeps the current wallpaper"

# the hook runs asynchronously (snapshot first, then the command): wait up to ~15 s
for i in $(seq 150); do
    grep -q b.gif "$XDG_RUNTIME_DIR/wlvid-palette.png.log" 2>/dev/null && break; sleep 0.1
done
grep -q a.mp4 "$XDG_RUNTIME_DIR/wlvid-palette.png.log" || fail "startup hook did not run"
grep -q b.gif "$XDG_RUNTIME_DIR/wlvid-palette.png.log" || fail "hook did not run after set"
[ -s "$XDG_RUNTIME_DIR/wlvid-palette.png" ] || fail "palette png missing"; ok "--on-change hook + palette PNG"

if command -v grim >/dev/null; then
    grim "$T/shot.png" && [ -s "$T/shot.png" ] && ok "screenshot taken ($(stat -c %s "$T/shot.png") bytes)"
fi

"$CTL" quit >/dev/null; for i in $(seq 30); do kill -0 $WP 2>/dev/null || break; sleep 0.1; done
kill -0 $WP 2>/dev/null && fail "daemon did not exit"; ok "clean shutdown"
echo "ALL OK"
