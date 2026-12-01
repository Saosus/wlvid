# Changelog

## 1.0.0

New
- `wlvid snapshot [-n N] [-w PX] FILE OUT.png`: palette image built from frames sampled across the
  whole clip, for walrs / pywal / matugen / wallust. Own PNG writer (no new dependencies), atomic
  output, works without Wayland.
- `--on-change CMD` (`-H`): hook run at startup and after every wallpaper change. The snapshot is
  generated first; environment: `WLVID_FILE`, `WLVID_SNAPSHOT`, `WLVID_SELF`. A newer change
  cancels a still-running older hook.
- `wlvid-ctl file` (prints the current path, safe for names with spaces) and `wlvid --version`.
- `contrib/wlvid-changer.sh`: random wallpaper switcher (replacement for awww-based scripts).
- `tests/smoke-headless.sh` (end-to-end on headless sway) and `tests/hyprland-fake/` (pause logic
  against a fake Hyprland IPC).
- Full documentation: README, source comments for every non-trivial part.

Fixes
- Hook children no longer inherit an ignored `SIGPIPE` or a blocked `SIGCHLD`.
- Cancelled hooks are reaped (no zombie processes).
- All sources define `_GNU_SOURCE` (fixes `realpath` / `accept4` implicit declarations on newer glibc).

## 0.2 (compared with the initially reviewed version)

Critical
1. **The project did not build:** the Makefile references `src/ipc.c`, which was missing, so linking
   failed (`control_*` undefined). The file was written from scratch.
2. **Crash with an fps cap:** the frame-skipping loop was limited to 12 iterations. When more than 12
   consecutive frames had to be dropped (60 fps source with `--fps 2`), an empty `AVFrame` was
   processed and swscale aborted (`Assertion desc failed`). The loop is now unbounded.
3. **100 % CPU busy loop when the Wayland connection was lost** (compositor restart/crash): errors from
   `wl_display_prepare_read/flush/read_events/dispatch_pending` were ignored.
4. **Event names:** Hyprland emits `minimized>>`, not `minimize>>`; `pin`, `moveworkspace`,
   `swapwindow`, `destroyworkspace`, `configreloaded` were missing from the relevant-event list.

Image quality and colours
5. Buffers were created at the *logical* size without a buffer scale, so the compositor upscaled them
   when scale != 1 (blur). Rendering now happens at the physical mode size with `wp_viewporter`
   (fallback: integer buffer scale), taking output rotation into account.
6. For every format except 8-bit 4:2:0 / NV12 (10-bit HEVC/AV1, 4:4:4, ...) swscale assumed BT.601
   limited range, shifting colours of BT.709 content. `sws_setColorspaceDetails` now uses the real
   matrix and range.
7. Odd video dimensions: chroma planes are `(w+1)/2`, not `w/2`.

Reliability
8. If VA-API cannot open a stream, or fails while decoding, the daemon falls back to CPU decoding
   instead of exiting or freezing the wallpaper.
9. CPU decoding used a single thread (cannot sustain 1080p60); it now uses up to 4.
10. `codec_ctx->pkt_timebase` was not set, so frame durations could be interpreted in the wrong unit.
11. `wlvid-ctl set` with a missing/broken file left the daemon with no decoder; the previous wallpaper
    is now reopened. Path buffer enlarged 1024 -> 4096.
12. Hyprland sockets had no timeouts (a stuck compositor could freeze the daemon); added
    `SO_RCVTIMEO/SO_SNDTIMEO` and array bounds protection.
13. A failed Hyprland query (0 monitors) resumed playback on all outputs; the previous state is kept now.
14. A burst of Hyprland events caused two queries per event; now debounced (40 ms).
15. Starting a second instance silently stole the socket of the first; it now fails with a message.
    The socket is created with mode 0600.
16. `hyprland_set_mode` was used without a declaration; `wlvid-ctl` lacked `fps`/`fade`, and the daemon
    did not accept `pause-mode` at all.
17. EGL: `eglGetDisplay(wl_display*)` replaced with `eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR)`.

Features and polish
- `--pause covered` + `--cover-threshold` (union area of windows), `pinned` windows, special
  workspaces and DPMS-off monitors handled.
- Defaults: `--fps 60`, `--hwdec auto`, `--pause covered`.
- Strict option validation (typos used to silently become defaults).
- `-o DP-1,eDP-1` (multiple outputs); relative file paths are resolved to absolute.
- Makefile: `PREFIX`/`DESTDIR`, no network access, `viewporter` generated from wayland-protocols.
