# wlvid

**Lightweight live wallpapers for Wayland** — play an `mp4` / `webm` / `mkv` / `gif` on your
desktop background at native resolution, with hardware decoding, automatic pause when windows
cover the wallpaper, smooth crossfades, and a built-in palette generator for `walrs` / `pywal`-style
colour schemes.

Written in C (FFmpeg + EGL/GLES2 + `wlr-layer-shell`), no mpv, no GStreamer, no GTK/Qt.
Built primarily for **Arch Linux + Hyprland**, and works on other compositors that implement
`wlr-layer-shell` (Sway, river, niri, labwc, Wayfire, ...).

TOTALLY VIBECODED.

## Contents

- [Features](#features)
- [How it works](#how-it-works)
- [Requirements](#requirements)
- [Build and install](#build-and-install)
- [Quick start](#quick-start)
- [Hyprland integration](#hyprland-integration)
- [Command line options](#command-line-options)
- [Auto-pause](#auto-pause)
- [Runtime control: `wlvid-ctl`](#runtime-control-wlvid-ctl)
- [Colour schemes (walrs / pywal / matugen / wallust)](#colour-schemes-walrs--pywal--matugen--wallust)
- [Changing wallpapers with a keybind: `wlvid-changer`](#changing-wallpapers-with-a-keybind-wlvid-changer)
- [Performance guide](#performance-guide)
- [Multi-monitor, scaling and HiDPI](#multi-monitor-scaling-and-hidpi)
- [Compatibility](#compatibility)
- [Troubleshooting](#troubleshooting)
- [Development guide](#development-guide)
- [Limitations and roadmap](#limitations-and-roadmap)
- [License](#license)

## Features

- **Low resource usage.** One process, one thread of your own code, no player framework. Video
  decoding runs on the GPU through VA-API when available (falls back to the CPU automatically).
- **Auto-pause that actually stops work.** When windows cover the wallpaper the daemon sleeps in
  `poll()` — 0 % CPU, no decoding, no uploads, no drawing. Policies: *covered* (default,
  threshold-based), *any window*, *tiled*, *fullscreen*, *none*. Monitors turned off (DPMS) are
  paused too. (Hyprland; see [Auto-pause](#auto-pause).)
- **Native quality.** Renders at the monitor's physical pixel size using `wp_viewporter`, so
  fractional scaling (e.g. 1.5×) is not blurred by the compositor. Rotated monitors are handled.
- **FPS cap, default 60.** Never upsamples: a 30 fps clip stays 30 fps. `--fps 0` = native rate.
- **Multi-monitor.** All monitors or a selection; a single decode is shared by every monitor.
- **Crossfade** between wallpapers (`wlvid-ctl set FILE --fade 1.3`), eased on the GPU.
- **Scaling modes:** `fill` (crop to cover), `fit` (letterbox), `stretch`.
- **Colour-scheme integration.** `wlvid snapshot` builds a palette image from frames sampled
  across the *whole* clip, and `--on-change` runs your command (walrs, pywal, matugen, wallust,
  `hyprctl reload`, ...) after every wallpaper change and at startup.
- **Runtime control** over a UNIX socket (`wlvid-ctl`): switch files, pause/resume, change fps,
  scaling, pause policy; plus `SIGUSR1` to toggle pause.
- **Robust.** Falls back from VA-API to CPU decoding on failure, keeps the previous wallpaper if a
  new file cannot be opened, refuses to run twice, survives compositor-side hiccups.

## How it works

```
 file ──► FFmpeg decode ──► YUV frame ──► GLES2 textures ──► fragment shader ──► layer-shell surface
          (VA-API / CPU)    (fps filter)  (uploaded once,     (YUV→RGB, scale,    (one per monitor,
                                           shared by all      crop, crossfade)    below all windows)
                                           monitors)
 Hyprland IPC ──► which monitors are covered? ──► paused monitors are neither decoded for nor drawn
```

Source layout (`src/`):

| File | Responsibility |
|---|---|
| `main.c` | Wayland objects, the single event loop, frame pacing, control commands, hook runner |
| `decoder.c` | FFmpeg demux/decode, VA-API, fps filter, looping, colour-matrix detection |
| `renderer.c` | EGL context, GLES2 shader, texture upload, scaling, crossfade |
| `hyprland.c` | Hyprland IPC: window coverage → per-monitor pause state |
| `ipc.c` | control socket server (protocol documented at the top of the file) |
| `snapshot.c` | `wlvid snapshot`: palette image generator (PNG writer included) |
| `wlvid-ctl.c` | the small control client |
| `wlvid.h` | shared types and the module interfaces — **start reading here** |

## Requirements

**Runtime:** a Wayland compositor with `wlr-layer-shell` (and ideally `wp_viewporter`), a GPU with
EGL + OpenGL ES 2, FFmpeg libraries. For hardware decoding: VA-API (Intel, AMD; NVIDIA via
`nvidia-vaapi-driver`).

**Build:** a C11 compiler, `make`, `pkg-config`, `wayland-scanner`, `wayland-protocols`,
and development files for: wayland-client, wayland-egl, EGL, GLESv2, libavformat, libavcodec,
libavutil, libswscale, json-c.

| Distribution | Packages |
|---|---|
| Arch | `sudo pacman -S base-devel ffmpeg wayland wayland-protocols libglvnd json-c libva libva-mesa-driver` (Intel: `intel-media-driver`) |
| Debian / Ubuntu | `sudo apt install build-essential pkg-config libavformat-dev libavcodec-dev libavutil-dev libswscale-dev libwayland-dev wayland-protocols libegl-dev libgles-dev libjson-c-dev` |
| Fedora | `sudo dnf install gcc make pkgconf-pkg-config ffmpeg-free-devel wayland-devel wayland-protocols-devel mesa-libEGL-devel mesa-libGLES-devel json-c-devel` |

Package names are indicative and vary between releases of each distribution.

No network access is needed at build time: the `wlr-layer-shell` protocol XML is shipped in
`protocols/`, the others come from your installed `wayland-protocols`.

## Build and install

```sh
git clone <this repository> wlvid && cd wlvid
make
sudo make install            # installs to /usr/local; use PREFIX=/usr for a package
```

Installed files: `wlvid` (daemon + `snapshot` subcommand), `wlvid-ctl`, `wlvid-changer`.
`sudo make uninstall` removes them. Arch users can also run `makepkg -si` in the checkout
(uses the included `PKGBUILD`).

## Quick start

```sh
wlvid ~/Videos/wallpapers/forest.mp4            # all monitors, 60 fps cap, auto-pause on
wlvid -o DP-1,eDP-1 --mode fit clip.webm        # selected monitors, letterboxed
wlvid -v clip.mp4                               # verbose: shows decoder (vaapi/cpu), outputs, IPC
wlvid-ctl status                                # what is it doing right now?
```

Stop it with `wlvid-ctl quit`, `Ctrl+C`, or `pkill wlvid`.

## Hyprland integration

`~/.config/hypr/hyprland.conf`:

```ini
# start at login
exec-once = wlvid ~/Videos/wallpapers/forest.mp4

# pause / resume by hand
bind = SUPER, P, exec, wlvid-ctl toggle

# next random wallpaper (see "wlvid-changer")
bind = SUPER, W, exec, wlvid-changer
```

Notes:

- The wallpaper is a layer-shell `background` surface; no window rules are needed, and it never
  steals focus or clicks.
- Auto-pause reads `HYPRLAND_INSTANCE_SIGNATURE`, which Hyprland sets for everything it starts
  (`exec-once` included). If you start `wlvid` from a systemd user service, make sure that variable
  is imported into the service environment.

## Command line options

```
wlvid [OPTIONS] <video_or_gif_path>
wlvid snapshot [-n N] [-w PX] <video_or_gif_path> <out.png>
```

| Option | Default | Meaning |
|---|---|---|
| `-o, --output NAME[,NAME]\|ALL` | `ALL` | Monitors to cover, by Wayland output name (`hyprctl monitors`, `wlr-randr`) |
| `-m, --mode fill\|fit\|stretch` | `fill` | Scaling: cover+crop, letterbox, or ignore aspect ratio |
| `-p, --pause covered\|any\|tiled\|fullscreen\|none` | `covered` | Auto-pause policy (Hyprland), see below |
| `-c, --cover-threshold 0..1` | `0.9` | Fraction of a monitor that windows must cover to pause (`covered` mode) |
| `-d, --hwdec auto\|vaapi\|none` | `auto` | `auto`: VA-API if possible, silently fall back to CPU; `vaapi`: fail if unavailable; `none`: CPU only |
| `-f, --fps N` | `60` | Maximum frame rate; `0` = native. Only drops frames, never duplicates |
| `-t, --fade SEC` | `0.5` | Default crossfade length used by `wlvid-ctl set` |
| `-H, --on-change CMD` | – | Shell command run after every wallpaper change **and at startup** |
| `-s, --socket PATH` | `$XDG_RUNTIME_DIR/wlvid.sock` | Control socket path |
| `--no-loop` | off | Stop on the last frame instead of looping |
| `-v, --verbose` | off | Log decoder choice, outputs, IPC and hooks to stderr |
| `-V, --version` / `-h, --help` | | |

Invalid values are rejected with an error instead of silently falling back to defaults.

## Auto-pause

Auto-pause needs Hyprland (it queries `j/monitors` and `j/clients` over Hyprland's IPC and listens
to its event stream). On other compositors the wallpaper just keeps playing; use `wlvid-ctl toggle`
or `kill -USR1 $(pidof wlvid)` bound to a key.

| Policy | The wallpaper of a monitor pauses when… |
|---|---|
| `covered` *(default)* | the union of visible windows covers ≥ `--cover-threshold` of the monitor, or a window is fullscreen |
| `any` | any window is visible on the monitor |
| `tiled` | any non-floating (or any fullscreen) window is visible |
| `fullscreen` | a fullscreen window is visible |
| `none` | never (no IPC connection is made) |

Details that matter in practice:

- "Visible" means: mapped, not hidden, on the monitor's active workspace, on its open special
  workspace (scratchpad), or pinned.
- `covered` clips windows to the monitor and measures the **area of their union**, so overlapping
  windows are not counted twice. With gaps and borders, tiled layouts typically reach 94–97 %,
  hence the 0.9 default. Lower it (e.g. `-c 0.7`) if you want the wallpaper to pause earlier.
- A monitor with DPMS off is always paused.
- Bursts of events (e.g. switching workspace) are debounced into one query (40 ms).
- A paused monitor keeps showing its last frame. When every monitor is paused, the daemon sleeps in
  `poll()` and uses no CPU.
- Resizing a floating window does not generate a Hyprland event, so coverage is re-evaluated at the
  next event (open/close/move/workspace/fullscreen...).

## Runtime control: `wlvid-ctl`

```
wlvid-ctl [-s SOCKET] <command>
```

| Command | Effect |
|---|---|
| `set FILE [--fade SEC]` | Switch wallpaper with crossfade. On failure the previous wallpaper keeps playing |
| `pause` / `resume` / `toggle` | Manual pause of **all** monitors (independent of auto-pause) |
| `fps N` | Change the fps cap (`0` = native) |
| `fade SEC` | Change the default crossfade duration |
| `mode fill\|fit\|stretch` | Change scaling |
| `pause-mode covered\|any\|tiled\|fullscreen\|none` | Change the auto-pause policy |
| `status` | One-line state: file, mode, fps, pause policy, decoder (`vaapi`/`cpu`), monitors playing |
| `file` | Print only the current wallpaper path (for scripts) |
| `quit` | Stop the daemon |

`SIGUSR1` toggles manual pause: `pkill -USR1 wlvid`.

The protocol is one text line per connection, so you can also script it without `wlvid-ctl`:

```sh
echo status | socat - UNIX-CONNECT:$XDG_RUNTIME_DIR/wlvid.sock
```

Only one daemon can run per socket; starting a second one fails with a clear message. The socket
has mode `0600`.

## Colour schemes (walrs / pywal / matugen / wallust)

Palette generators want a **picture**. A video has thousands of frames, and a single random one may
be black (fade-in) or unrepresentative. `wlvid snapshot` solves this: it samples frames evenly across
the whole clip (centres of equal slices — 12.5 %, 37.5 %, 62.5 %, 87.5 % for the default of four) and
tiles them into one PNG, so the extracted palette represents the entire animation.

```sh
wlvid snapshot clip.mp4 /tmp/palette.png            # 2x2 grid of 320 px tiles (640 x ~360)
wlvid snapshot -n 9 -w 400 clip.mp4 /tmp/palette.png # 3x3 grid, 400 px tiles
walrs -q -i /tmp/palette.png -b 20 -s 150 -W
```

- `-n N` frames to sample (rounded up to a full grid; 1–36), `-w PX` tile width (16–1920).
- It works offline: no Wayland, no running daemon, and the daemon's memory is not touched.
- The output file is written atomically (tmp file + rename), so readers never see a half-written PNG.
- It decodes on the CPU and seeks across the file, so very large 4K/HEVC clips can take a second or
  two. It never runs inside the render loop.

### Automatic: the `--on-change` hook

```sh
wlvid -H 'walrs -q -i "$WLVID_SNAPSHOT" -b 20 -s 150 -W; hyprctl reload; makoctl reload' ~/Videos/wallpapers/forest.mp4
```

After startup and after every successful `wlvid-ctl set`, the daemon first builds the palette image and
then runs your command through `sh -c` with these environment variables:

| Variable | Value |
|---|---|
| `WLVID_FILE` | absolute path of the wallpaper that was just loaded |
| `WLVID_SNAPSHOT` | path of the palette PNG (`$XDG_RUNTIME_DIR/wlvid-palette.png`) |
| `WLVID_SELF` | path of the `wlvid` binary |

Behaviour: if the snapshot fails the command is not run; the hook runs in its own session and
process group; if the wallpaper changes again while an older hook is still running, the older one
(and its children) is cancelled — **the last wallpaper always wins**. The hook's stdout/stderr go to
the daemon's.

Other generators work the same way, e.g.:

```sh
wlvid -H 'wal -n -q -i "$WLVID_SNAPSHOT"' clip.mp4                       # pywal
wlvid -H 'matugen image "$WLVID_SNAPSHOT"' clip.mp4                      # matugen
wlvid -H 'wallust run "$WLVID_SNAPSHOT"' clip.mp4                        # wallust
```

(Check each tool's current CLI; these are examples.)

## Changing wallpapers with a keybind: `wlvid-changer`

`contrib/wlvid-changer.sh` is installed as `wlvid-changer`. It picks a random clip from a directory
(never the one that is playing, unless it is the only one), crossfades to it, optionally plays a
sound, and starts the daemon if it is not running.

```sh
WALLPAPER_DIR=~/Videos/wallpapers wlvid-changer
```

| Variable | Default | Meaning |
|---|---|---|
| `WALLPAPER_DIR` | `~/Videos/wallpapers` | searched recursively for mp4, webm, mkv, gif |
| `FADE` | `1.3` | crossfade seconds |
| `SOUND` | *(none)* | audio file played with `mpv` after the switch |
| `HOOK` | *(none)* | `--on-change` command, only used if the script has to start the daemon |

The colour scheme is applied by the daemon's hook, not by the script, so it also works at login.
Edit the script freely; it is only ~50 lines of bash.

## Performance guide

What costs resources, in order of impact:

1. **Decoding.** Use hardware decoding (`vainfo` should list your codec profile, e.g.
   `VAProfileH264High`, `VAProfileHEVCMain`). Verify with `wlvid -v`: the log line says
   `vaapi` or `cpu`, and `wlvid-ctl status` shows `decode=vaapi|cpu`. AMD/Intel: install the Mesa
   or `intel-media-driver` VA-API drivers; override detection with `LIBVA_DRIVER_NAME=radeonsi|iHD|i965`.
2. **Frame format.** The fastest path is **8-bit 4:2:0** (`yuv420p`, what H.264/HEVC usually are).
   10-bit, 4:2:2/4:4:4 and GIF go through a per-frame CPU conversion (swscale).
3. **Source resolution.** The decoder keeps reference frames at the *source* size, so a 4K file uses
   noticeably more memory than a 1080p one even on a 1080p monitor. If your screen is 1080p, a 1080p
   file looks identical and is much cheaper.
4. **Frame rate.** `--fps 30` halves upload/draw work for 60 fps sources. The default cap of 60 is
   right for 60 Hz displays.

Re-encode a heavy file once for best results:

```sh
# 1080p, 8-bit, H.264, no audio — plays everywhere, hardware-decodes everywhere
ffmpeg -i input.mkv -an -vf "scale=1920:1080:flags=lanczos,fps=30" \
       -c:v libx264 -preset slow -crf 20 -pix_fmt yuv420p -movflags +faststart wall.mp4

# GIF -> mp4 (much cheaper to play and smaller)
ffmpeg -i anim.gif -an -c:v libx264 -pix_fmt yuv420p -vf "scale=trunc(iw/2)*2:trunc(ih/2)*2" anim.mp4
```

Loop points are seamless only if the clip itself loops; the decoder simply rewinds at the end.

Audio is never decoded or played.

## Multi-monitor, scaling and HiDPI

- Output names come from the compositor (`hyprctl monitors`, `wlr-randr`): `-o DP-1,eDP-1`.
  Monitors plugged in later are picked up automatically if they match `-o`.
- One decoder serves all monitors; each monitor is drawn at its own resolution, so a 1080p and a 4K
  monitor each get native-size output from the same video.
- With `wp_viewporter` (Hyprland, Sway, ... all have it) buffers are physical-resolution at any
  scale. Without it, an integer buffer scale is used.
- Scaling: `fill` crops the video to cover the monitor; `fit` letterboxes; `stretch` ignores aspect.
  Change live with `wlvid-ctl mode fit`.

## Compatibility

| Compositor | Status |
|---|---|
| Hyprland | primary target: layer-shell + auto-pause |
| Sway | works (the automated smoke test runs against a headless sway); no auto-pause |
| river, niri, labwc, Wayfire, dwl, ... | should work (they implement `wlr-layer-shell`); no auto-pause |
| GNOME (Mutter) | not supported — no `wlr-layer-shell` |
| KDE Plasma | untested |

GPU/driver: anything with Mesa EGL + GLES2 should work; software rendering (llvmpipe) works but is
slow and only meant for testing.

## Troubleshooting

| Symptom | Cause / fix |
|---|---|
| `cannot connect to Wayland display` | `WAYLAND_DISPLAY` not set (run it inside your session, e.g. from `exec-once`) |
| `compositor does not support wlr-layer-shell-unstable-v1` | GNOME or a compositor without that protocol |
| `failed to initialize EGL` | missing Mesa EGL/GLES2 (`libglvnd`, `mesa`), or no GPU access |
| Log says `cpu` instead of `vaapi` | no VA-API driver/profile: check `vainfo`, install `libva-mesa-driver` / `intel-media-driver`; some codecs/profiles (10-bit, AV1 on older GPUs) are unsupported and fall back to the CPU |
| High CPU usage | decoding on CPU (see above), or 10-bit/4:4:4/GIF source; re-encode (see [Performance guide](#performance-guide)) |
| Colours look slightly off | file without colour metadata: BT.601 is assumed below 720p, BT.709 above. Tag the file correctly or re-encode with `-colorspace bt709 -color_primaries bt709 -color_trc bt709` |
| Wallpaper never pauses | not under Hyprland (`echo $HYPRLAND_INSTANCE_SIGNATURE` is empty), or `--pause none`. `wlvid-ctl status` shows `pause-mode=...(hyprland\|inactive)` |
| Pauses too late / too early | tune `--cover-threshold`, or try `--pause any` / `tiled` |
| `another instance is already running` | one daemon per socket; use `wlvid-ctl set`/`quit`, or another `-s` path |
| `set` returns `cannot open media` | unreadable/unsupported file; the previous wallpaper keeps playing |
| Hook did not run | check `wlvid -v` output; the hook runs only if `wlvid snapshot` succeeded; `echo` something to a file from the hook to verify the environment |
| Blurry on scaled monitors | the compositor lacks `wp_viewporter` (integer scale fallback) |

Debugging tools:

- `wlvid -v` logs decoder, outputs, control socket and hooks.
- `WAYLAND_DEBUG=1 wlvid ...` dumps the Wayland protocol traffic.
- `wlvid-ctl status` shows the daemon's own view of the world.
- `hyprctl -j monitors` / `hyprctl -j clients` show exactly the JSON that `hyprland.c` consumes.
- `tests/hyprland-fake/run.sh` runs the pause logic against a fake Hyprland (no compositor needed).
- `tests/smoke-headless.sh` runs the whole daemon against a headless sway.

## Development guide

```sh
make                         # builds with -Wall -Wextra; the tree is warning-free, please keep it so
tests/hyprland-fake/run.sh   # pause logic against a fake Hyprland IPC (needs python3)
tests/smoke-headless.sh      # end-to-end: headless sway + ffmpeg (+ optional grim)
```

Orientation:

- Read `src/wlvid.h` first — it documents the architecture and every module interface.
- `main.c` has a reading guide at the top and comments on every non-obvious part of the loop:
  frame pacing, why paused monitors cost nothing, the libwayland read protocol, hook lifecycle.
- The program is single-threaded on purpose: no locks, and everything is reproducible. The price is that
  a slow decode delays the next frame; that is why pacing re-synchronises instead of "catching up".
- To add a control command: `ControlCmdType` (`wlvid.h`) → `parse_request` (`ipc.c`) → `on_control_cmd`
  (`main.c`) → usage + argument parsing in `wlvid-ctl.c` → document in this README.
- To support another compositor's pause logic, mirror `hyprland.c`: provide an fd to poll and a
  function that fills `HyprMonitorState[]` (name + paused); `main.c` only sees those.
- `_GNU_SOURCE` is defined at the top of each `.c` file (needed for `realpath`, `accept4`, `posix_spawn` flags).

Third-party code: none vendored except the `wlr-layer-shell-unstable-v1.xml` protocol description
(`protocols/`), which carries its own licence header.

## Limitations and roadmap

- **No zero-copy yet.** VA-API frames are downloaded to RAM and uploaded to GL. Importing the decoded
  surface as a dmabuf `EGLImage` would remove that copy.
- **Timer-based pacing.** Frames are scheduled by our own timer with swap interval 0, not by
  `wl_surface.frame` callbacks.
- Auto-pause is Hyprland-only; other compositors would need their own IPC module.
- No audio, by design.
- Still images are not a goal (use `awww`/`swww`/`hyprpaper` for those); animated GIFs are supported.

Ideas and patches are welcome.

## License

See [`LICENSE`](LICENSE) (MIT).
