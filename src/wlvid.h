/*
 * wlvid - lightweight live wallpaper daemon for wlroots-style Wayland compositors.
 *
 * Architecture (one single-threaded event loop, see main.c):
 *
 *   decoder.c   FFmpeg demux + decode (VA-API or CPU), frame pacing/fps cap, looping
 *        |      -> VideoFrame (YUV420P / NV12 / RGBA planes)
 *        v
 *   renderer.c  EGL + GLES2: uploads planes as textures, YUV->RGB in a fragment shader,
 *               fill/fit/stretch scaling and crossfade between two wallpapers
 *        v
 *   main.c      Wayland objects (one wlr-layer-shell surface per monitor), event loop,
 *               timers, control commands, auto-pause bookkeeping
 *        ^
 *   hyprland.c  Hyprland IPC: decides which monitors are hidden behind windows
 *   ipc.c       UNIX control socket used by wlvid-ctl
 *   snapshot.c  `wlvid snapshot`: offline palette image for walrs/pywal (no Wayland needed)
 *
 * Threading: none of our code spawns threads (libavcodec may use worker threads for CPU
 * decoding). Everything runs in the main loop, which is why a slow decode directly
 * delays the next frame - see the pacing notes in main.c.
 */
#ifndef WLVID_H
#define WLVID_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <wayland-client.h>
#include <wayland-egl.h>

#define WLVID_VERSION "1.0.0"

/* Generated at build time by wayland-scanner (see Makefile). */
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "viewporter-client-protocol.h"

/* How the video is mapped onto a monitor whose aspect ratio differs from the video's. */
typedef enum {
    SCALE_FILL = 0,   /* cover the monitor, crop the overflow (default) */
    SCALE_FIT,        /* keep aspect ratio, black bars */
    SCALE_STRETCH     /* ignore aspect ratio */
} ScaleMode;

/* Auto-pause policy. Evaluated per monitor by hyprland.c. */
typedef enum {
    PAUSE_ANY = 0,      /* any visible window on the monitor */
    PAUSE_TILED,        /* any non-floating (or fullscreen) window */
    PAUSE_FULLSCREEN,   /* only fullscreen windows */
    PAUSE_NONE,         /* never */
    PAUSE_COVERED       /* windows cover >= cover_threshold of the monitor */
} PauseMode;

typedef enum {
    HWDEC_NONE = 0,   /* CPU decoding only */
    HWDEC_AUTO,       /* try VA-API, silently fall back to CPU */
    HWDEC_VAAPI       /* VA-API required: exit if the device cannot be opened */
} HwdecMode;

/* Pixel layout of a VideoFrame. The renderer selects the matching shader branch. */
typedef enum {
    FMT_RGBA = 0,     /* 1 plane, converted by swscale on the CPU (exotic source formats, GIF) */
    FMT_YUV420P,      /* 3 planes: Y, U, V (typical software H.264) */
    FMT_NV12          /* 2 planes: Y, interleaved UV (typical VA-API output) */
} FrameFormat;

/* YUV->RGB conversion matrix + range, evaluated in the fragment shader. */
typedef enum {
    CM_BT709_LIMITED = 0,
    CM_BT709_FULL,
    CM_BT601_LIMITED,
    CM_BT601_FULL
} ColorMatrix;

typedef struct {
    const char *video_path;
    const char *target_output;   /* "ALL", "*", or comma-separated output names */
    const char *socket_path;     /* NULL => default under $XDG_RUNTIME_DIR */
    ScaleMode scale_mode;
    PauseMode pause_mode;
    HwdecMode hwdec_mode;
    double max_fps;              /* 0 = native rate of the file; never upsamples */
    double cover_threshold;      /* PAUSE_COVERED: 0.05..1.0 fraction of the monitor */
    const char *on_change;       /* shell command run after the wallpaper changed */
    double fade_duration;        /* default crossfade length in seconds */
    bool loop;
    bool verbose;
} Config;

/*
 * One decoded frame. The pointers are only valid until decoder_release_frame():
 * they point into libav-owned buffers (or the decoder's RGBA scratch frame).
 */
typedef struct {
    FrameFormat format;
    ColorMatrix color_matrix;
    int width;
    int height;
    const uint8_t *data[3];
    int linesize[3];
    double duration;             /* seconds this frame should stay on screen */
} VideoFrame;

/* ------------------------------------------------------------------------------------
 * decoder.c
 * ---------------------------------------------------------------------------------- */

/* Shared VA-API device. Created once and reused for every decoder (also across `set`). */
typedef struct HwContext HwContext;
HwContext *hwctx_create(HwdecMode mode, bool verbose);
void hwctx_destroy(HwContext *hw);

typedef struct Decoder Decoder;
/* `hw` may be NULL (CPU decoding). If VA-API refuses the stream we retry on the CPU. */
Decoder *decoder_create(const char *path, HwContext *hw, bool loop, bool verbose);
void decoder_destroy(Decoder *d);
/*
 * Returns 1 = frame in *out, 0 = end of stream (loop disabled), -1 = fatal error.
 * `min_interval` > 0 enables the fps cap: frames closer than that to the previously
 * returned one are decoded but dropped (an upper bound only, never duplicates frames).
 */
int decoder_next_frame(Decoder *d, double min_interval, VideoFrame *out);
void decoder_release_frame(Decoder *d);
bool decoder_is_hw(const Decoder *d);

/* `wlvid snapshot ...` (offline palette image generator, snapshot.c) */
int snapshot_main(int argc, char **argv);

/* ------------------------------------------------------------------------------------
 * renderer.c
 * ---------------------------------------------------------------------------------- */
typedef struct Renderer Renderer;
Renderer *renderer_create(struct wl_display *display);
void renderer_destroy(Renderer *r);
EGLSurface renderer_create_surface(Renderer *r, struct wl_egl_window *win);
void renderer_destroy_surface(Renderer *r, EGLSurface surf);
/* Uploads a frame into the "current" texture slot. `any_surf` is only used to get a
 * current EGL context; textures are shared by all outputs. */
bool renderer_upload_frame(Renderer *r, EGLSurface any_surf, const VideoFrame *f);
/* Crossfade support: the current slot becomes "previous", a fresh slot is the target. */
void renderer_begin_fade(Renderer *r);
void renderer_release_prev(Renderer *r, EGLSurface any_surf);
/* width/height are the real buffer size in pixels (not logical size). */
void renderer_draw(Renderer *r, EGLSurface surf, int width, int height, ScaleMode mode, float fade_alpha);

/* ------------------------------------------------------------------------------------
 * hyprland.c
 * ---------------------------------------------------------------------------------- */
#define MAX_MONITORS 16

typedef struct {
    char name[64];     /* e.g. "eDP-1": matches wl_output "name" */
    bool paused;       /* true => wallpaper hidden (covered / fullscreen / DPMS off) */
} HyprMonitorState;

typedef struct HyprlandIPC HyprlandIPC;
/* Returns NULL when not running under Hyprland, or mode == PAUSE_NONE. */
HyprlandIPC *hyprland_create(PauseMode mode, double cover_threshold, bool verbose);
void hyprland_set_mode(HyprlandIPC *h, PauseMode mode);
void hyprland_destroy(HyprlandIPC *h);
/* fd of the Hyprland event socket (.socket2.sock) to add to poll(); -1 if unavailable. */
int hyprland_get_fd(HyprlandIPC *h);
/* Reads pending events; true if any of them can change window coverage. */
bool hyprland_poll_events(HyprlandIPC *h);
/* Queries monitors+clients over .socket.sock. Returns monitor count, 0 on failure. */
int hyprland_query_states(HyprlandIPC *h, HyprMonitorState *states, int max_states);

/* ------------------------------------------------------------------------------------
 * ipc.c - control socket (protocol: one text line per connection, see ipc.c)
 * ---------------------------------------------------------------------------------- */
typedef enum {
    CMD_NONE = 0,
    CMD_SET,
    CMD_FADE,
    CMD_MODE,
    CMD_PAUSE_MODE,
    CMD_PAUSE,
    CMD_RESUME,
    CMD_TOGGLE,
    CMD_FPS,
    CMD_STATUS,
    CMD_FILE,
    CMD_QUIT
} ControlCmdType;

typedef struct {
    ControlCmdType type;
    char arg_str[4096];     /* CMD_SET: absolute path (resolved by the socket thread side) */
    double arg_num;         /* CMD_SET: fade seconds or -1; CMD_FADE / CMD_FPS: value */
    ScaleMode arg_mode;
    PauseMode arg_pause;
} ControlRequest;

/* Fills `reply` (may stay empty => "OK\n"). Runs in the main loop. */
typedef void (*ControlHandler)(const ControlRequest *req, char *reply, size_t reply_cap, void *userdata);

typedef struct ControlIPC ControlIPC;
/* NULL => failed (another instance running / cannot bind); reason printed to stderr */
ControlIPC *control_create(const char *socket_path, bool verbose);
void control_destroy(ControlIPC *c);
int control_get_fd(ControlIPC *c);
const char *control_get_path(ControlIPC *c);
/* Accepts and serves all pending clients without blocking longer than ~300 ms each. */
void control_handle_pending(ControlIPC *c, ControlHandler handler, void *userdata);

#endif
