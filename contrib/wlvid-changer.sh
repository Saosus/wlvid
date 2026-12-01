#!/bin/bash
# wlvid-changer: pick a random live wallpaper from a directory and switch to it.
#
# - never picks the wallpaper that is currently playing (unless it is the only file)
# - crossfades via `wlvid-ctl set --fade`
# - plays a sound effect (optional)
# - starts the wlvid daemon if it is not running yet
#
# The colour scheme is NOT applied here. It is applied by the daemon's --on-change hook,
# which runs after every change (and at startup), after wlvid has built a palette image
# from frames spread over the whole clip ($WLVID_SNAPSHOT). Example hyprland.conf:
#
#   exec-once = wlvid -H 'walrs -q -i "$WLVID_SNAPSHOT" -b 20 -s 150 -W; hyprctl reload; makoctl reload' ~/Videos/wallpapers/some.mp4
#   bind = SUPER, W, exec, wlvid-changer
#
# Configuration through environment variables (all optional):
#   WALLPAPER_DIR   directory searched recursively (default: ~/Videos/wallpapers)
#   FADE            crossfade seconds                (default: 1.3)
#   SOUND           audio file played after the switch; unset/missing = silent
#   HOOK            --on-change command used when this script has to start the daemon

WALLPAPER_DIR="${WALLPAPER_DIR:-$HOME/Videos/wallpapers}"
FADE="${FADE:-1.3}"
SOUND="${SOUND:-}"
HOOK="${HOOK:-}"

if [ ! -d "$WALLPAPER_DIR" ]; then
    notify-send "wlvid: directory $WALLPAPER_DIR not found"
    exit 1
fi

mapfile -t FILES < <(find "$WALLPAPER_DIR" -type f \( -iname '*.mp4' -o -iname '*.webm' -o -iname '*.mkv' -o -iname '*.gif' \))
if [ "${#FILES[@]}" -eq 0 ]; then
    notify-send "wlvid: no videos (mp4, webm, mkv, gif) in $WALLPAPER_DIR"
    exit 1
fi

# Empty when the daemon is not running.
CURRENT=$(wlvid-ctl file 2>/dev/null)

# Exclude the current wallpaper. If it is the only file, use it anyway
# (the old awww-based script looped forever in that case).
CANDIDATES=()
for f in "${FILES[@]}"; do
    [ "$f" != "$CURRENT" ] && CANDIDATES+=("$f")
done
[ "${#CANDIDATES[@]}" -eq 0 ] && CANDIDATES=("${FILES[@]}")

NEW=$(printf '%s\n' "${CANDIDATES[@]}" | shuf -n 1)

if [ -z "$CURRENT" ]; then
    # Daemon not running: start it (with the hook, if one is configured).
    if [ -n "$HOOK" ]; then
        nohup wlvid -H "$HOOK" "$NEW" >/dev/null 2>&1 &
    else
        nohup wlvid "$NEW" >/dev/null 2>&1 &
    fi
    disown
else
    if ! wlvid-ctl set "$NEW" --fade "$FADE" >/dev/null; then
        notify-send "wlvid: cannot open $NEW"
        exit 1
    fi
fi

# Sound effect (optional).
if [ -n "$SOUND" ] && [ -f "$SOUND" ]; then
    mpv "$SOUND" --volume=30 --no-video --no-terminal &
fi
