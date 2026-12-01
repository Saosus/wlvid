/*
 * main.c - Wayland glue and the single-threaded event loop.
 *
 * Reading guide (top to bottom):
 *   1. Output / App       state: one Output per monitor, one global App
 *   2. hook + signals     --on-change hook (spawn, cancel, reap) and signal handlers
 *   3. output sizing      native-resolution buffers via wp_viewporter
 *   4. control commands   on_control_cmd(): everything wlvid-ctl can do
 *   5. Wayland listeners  layer-shell, wl_output, wl_registry
 *   6. main()             option parsing, setup, and the loop
 *
 * The loop in main() is the heart of the program. Each iteration:
 *   a) applies Hyprland pause states (debounced),
 *   b) decides whether a new frame is due (timer: next_frame_ns) and decodes it,
 *   c) uploads it once into GL textures (shared by all monitors),
 *   d) draws+swaps every monitor that needs it,
 *   e) poll()s on the Wayland fd, the Hyprland event fd and the control socket,
 *      with a timeout equal to the time until the next frame/fade/hypr deadline.
 * When every monitor is paused the timeout becomes infinite: the process sleeps in
 * poll() and uses 0% CPU. That is the whole "pause when covered" trick.
 *
 * Debugging tips: run with -v for logging; WAYLAND_DEBUG=1 dumps protocol traffic;
 * `wlvid-ctl status` shows what the daemon believes (paused/covered/decoder type).
 */
#define _GNU_SOURCE
#include "wlvid.h"

#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif

/* One physical monitor. Created when its wl_output global appears, destroyed when it goes. */
typedef struct Output {
    struct wl_output *wl_output;
    uint32_t registry_name;       /* wl_registry global name, used to match global_remove */
    char name[64];                /* wl_output "name" event, e.g. "DP-1"; matches Hyprland's name */

    struct wl_surface *surface;
    struct zwlr_layer_surface_v1 *layer_surface;
    struct wl_egl_window *egl_window;
    EGLSurface egl_surface;

    int width, height;            /* logical size from layer-shell */
    int mode_w, mode_h;           /* physical pixels of the current mode */
    int transform, scale;
    int buf_w, buf_h;             /* real buffer size we render at */
    struct wp_viewport *viewport;
    bool configured;              /* got a non-zero layer-shell configure */
    bool paused;                  /* hidden/covered per Hyprland; its last frame stays on screen */
    bool rendered_first;          /* something was drawn since the last (re)configure */

    struct Output *next;
} Output;

/* Global daemon state (a single instance lives on main()'s stack; g_app points to it
 * because libwayland listener callbacks only carry an Output*). */
typedef struct {
    Config cfg;
    char current_path[PATH_MAX];  /* absolute path of the wallpaper being played */

    struct wl_display *display;
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    struct zwlr_layer_shell_v1 *layer_shell;
    struct wp_viewporter *viewporter;

    Output *outputs;
    Renderer *renderer;
    HwContext *hwctx;
    Decoder *decoder;
    HyprlandIPC *hypr;
    ControlIPC *ctrl;

    HyprMonitorState mon_states[MAX_MONITORS];  /* last successful Hyprland query */
    int mon_state_count;
    bool manual_pause;            /* wlvid-ctl pause / SIGUSR1: pauses ALL monitors */
    bool hypr_pending;            /* a relevant Hyprland event arrived, query is due ... */
    int64_t hypr_due_ns;          /* ... at this time (40 ms debounce) */

    bool has_frame;               /* at least one frame was uploaded to the GPU */
    bool eof_reached;             /* --no-loop: video finished, keep the last frame */
    bool force_frame;             /* decode one frame immediately (after `set`, resume) */
    bool force_redraw;            /* redraw all monitors with the current texture (mode change) */
    bool need_release_prev;       /* free the "previous" texture slot when safe */
    bool fade_active;             /* crossfade between two wallpapers in progress */
    int64_t fade_start_ns;
    int64_t fade_dur_ns;
    int64_t next_fade_ns;         /* fade is redrawn at ~60 Hz, independent of video fps */
} App;

/* Flags written by signal handlers and polled by the main loop (async-signal-safe). */
static volatile sig_atomic_t g_running = 1;
static volatile sig_atomic_t g_toggle_pause = 0;

static void on_signal(int sig) {
    if (sig == SIGUSR1)
        g_toggle_pause = 1;
    else
        g_running = 0;
}

extern char **environ;
static volatile sig_atomic_t g_hook_pid = 0;   /* pid (= process group) of the running hook, or 0 */

/*
 * SIGCHLD handler: the only children we ever spawn are --on-change hooks, so reaping
 * with waitpid(-1) is safe. We must reap ALL of them, not just g_hook_pid: a hook that
 * was cancelled by a newer one is no longer tracked but still becomes a zombie.
 * waitpid() and errno save/restore keep this async-signal-safe.
 */
static void on_sigchld(int sig) {
    (void)sig;
    int saved = errno;
    pid_t r;
    while ((r = waitpid(-1, NULL, WNOHANG)) > 0)
        if (r == (pid_t)g_hook_pid) g_hook_pid = 0;
    errno = saved;
}

/*
 * Runs `--on-change CMD` in its own session after a wallpaper change:
 *   1. `wlvid snapshot $WLVID_FILE $WLVID_SNAPSHOT`  (palette image of the whole clip)
 *   2. CMD, with WLVID_FILE / WLVID_SNAPSHOT / WLVID_SELF in the environment.
 * A newer change cancels a still-running older hook, so the last wallpaper always wins.
 *
 * Design notes:
 *  - posix_spawn + POSIX_SPAWN_SETSID instead of fork(): libavcodec may have worker
 *    threads, and fork() in a multithreaded process is a minefield. SETSID makes the
 *    hook a process-group leader so kill(-pid) cancels the shell AND its children
 *    (walrs, hyprctl, ...).
 *  - The command text travels through the environment (WLVID_HOOK) and is run with
 *    `eval`, so no quoting/escaping of user input ever happens in C.
 *  - SIGCHLD is blocked around spawn+assignment of g_hook_pid, otherwise a very fast
 *    hook could exit (and be reaped by the handler) before its pid is recorded.
 */
static void run_hook(const App *app) {
    if (!app->cfg.on_change || !*app->cfg.on_change) return;

    sigset_t block, old;
    sigemptyset(&block);
    sigaddset(&block, SIGCHLD);
    sigprocmask(SIG_BLOCK, &block, &old);

    if (g_hook_pid > 0) kill(-(pid_t)g_hook_pid, SIGTERM);   /* cancel the previous hook */

    char self[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
    if (n > 0) self[n] = '\0'; else snprintf(self, sizeof(self), "wlvid");

    char snap[PATH_MAX];
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    if (xdg && *xdg) snprintf(snap, sizeof(snap), "%s/wlvid-palette.png", xdg);
    else snprintf(snap, sizeof(snap), "/tmp/wlvid-%u-palette.png", (unsigned)getuid());

    char *extra[4] = { NULL, NULL, NULL, NULL };
    if (asprintf(&extra[0], "WLVID_SELF=%s", self) < 0) extra[0] = NULL;
    if (asprintf(&extra[1], "WLVID_FILE=%s", app->current_path) < 0) extra[1] = NULL;
    if (asprintf(&extra[2], "WLVID_SNAPSHOT=%s", snap) < 0) extra[2] = NULL;
    if (asprintf(&extra[3], "WLVID_HOOK=%s", app->cfg.on_change) < 0) extra[3] = NULL;

    size_t ne = 0;
    while (environ[ne]) ne++;
    char **envp = calloc(ne + 5, sizeof(char *));
    if (envp && extra[0] && extra[1] && extra[2] && extra[3]) {
        size_t k = 0;
        for (int i = 0; i < 4; i++) envp[k++] = extra[i];  /* ours first: getenv() sees these */
        for (size_t i = 0; i < ne; i++) envp[k++] = environ[i];

        posix_spawnattr_t at;
        posix_spawn_file_actions_t fa;
        posix_spawnattr_init(&at);
        /* The child must not inherit our signal state: SIGPIPE is SIG_IGN here (ignored
         * dispositions survive exec) and SIGCHLD is currently blocked. */
        sigset_t dfl;
        sigemptyset(&dfl);
        sigaddset(&dfl, SIGPIPE);
        posix_spawnattr_setsigdefault(&at, &dfl);
        posix_spawnattr_setsigmask(&at, &old);
        posix_spawnattr_setflags(&at, POSIX_SPAWN_SETSID | POSIX_SPAWN_SETSIGDEF |
                                          POSIX_SPAWN_SETSIGMASK);
        posix_spawn_file_actions_init(&fa);
        posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);

        char *argv[] = { "sh", "-c",
            "\"$WLVID_SELF\" snapshot \"$WLVID_FILE\" \"$WLVID_SNAPSHOT\" || exit 1; eval \"$WLVID_HOOK\"",
            NULL };
        pid_t pid = 0;
        if (posix_spawn(&pid, "/bin/sh", &fa, &at, argv, envp) == 0) {
            g_hook_pid = pid;
            if (app->cfg.verbose) fprintf(stderr, "wlvid: on-change hook started (pid %d) for %s\n", (int)pid, app->current_path);
        }
        else fprintf(stderr, "wlvid: cannot start --on-change hook: %s\n", strerror(errno));

        posix_spawn_file_actions_destroy(&fa);
        posix_spawnattr_destroy(&at);
    }
    for (int i = 0; i < 4; i++) free(extra[i]);
    free(envp);
    sigprocmask(SIG_SETMASK, &old, NULL);
}

/* Return freed heap pages to the OS. Called after big transient allocations (decoder
 * teardown on `set`, scratch buffers) to keep RSS low; no-op on non-glibc libcs. */
static void trim_heap(void) {
#ifdef __GLIBC__
    malloc_trim(0);
#endif
}

/* Monotonic clock in nanoseconds: all pacing/deadlines use this, never wall time. */
static int64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static const char *scale_mode_name(ScaleMode m) {
    if (m == SCALE_FIT) return "fit";
    if (m == SCALE_STRETCH) return "stretch";
    return "fill";
}

static const char *pause_mode_name(PauseMode m) {
    switch (m) {
    case PAUSE_COVERED:    return "covered";
    case PAUSE_TILED:      return "tiled";
    case PAUSE_FULLSCREEN: return "fullscreen";
    case PAUSE_NONE:       return "none";
    default:               return "any";
    }
}

/* target: "ALL", "*", one name, or a comma-separated list: "DP-1,eDP-1" */
static bool output_matches_target(const App *app, const char *name) {
    const char *t = app->cfg.target_output;
    if (strcmp(t, "ALL") == 0 || strcmp(t, "*") == 0)
        return true;
    if (!name[0])
        return false;
    char copy[256];
    snprintf(copy, sizeof(copy), "%s", t);
    char *save = NULL;
    for (char *tok = strtok_r(copy, ",", &save); tok; tok = strtok_r(NULL, ",", &save))
        if (strcmp(tok, name) == 0)
            return true;
    return false;
}

/*
 * Render at the monitor's real pixel size (native quality, no compositor rescale).
 *
 * Layer-shell tells us the LOGICAL size (e.g. 1280x720 on a 1920x1080 panel at scale 1.5).
 * If we allocated a buffer of that size the compositor would upscale it (blurry).
 * With wp_viewporter we instead render at the PHYSICAL mode size and declare
 * "this buffer covers a 1280x720 logical area" via set_destination(), so the
 * compositor shows it 1:1. Without viewporter we fall back to an integer buffer scale
 * (correct for scale 1 and 2, slightly soft for fractional scales).
 *
 * Rotated outputs (wl_output transform 90/270, odd values) swap width and height.
 * Every change here must be followed by a redraw, hence rendered_first = false.
 */
static void apply_output_size(App *app, Output *o) {
    if (!o->surface || o->width <= 0 || o->height <= 0) return;

    int bw, bh;
    if (app->viewporter && o->mode_w > 0 && o->mode_h > 0) {
        bool rot = (o->transform & 1) != 0;
        bw = rot ? o->mode_h : o->mode_w;
        bh = rot ? o->mode_w : o->mode_h;
        if (!o->viewport)
            o->viewport = wp_viewporter_get_viewport(app->viewporter, o->surface);
        wp_viewport_set_destination(o->viewport, o->width, o->height);
        if (wl_compositor_get_version(app->compositor) >= 3)
            wl_surface_set_buffer_scale(o->surface, 1);
    } else {
        int sc = o->scale > 0 ? o->scale : 1;
        bw = o->width * sc;
        bh = o->height * sc;
        if (sc > 1 && wl_compositor_get_version(app->compositor) >= 3)
            wl_surface_set_buffer_scale(o->surface, sc);
    }

    if (bw != o->buf_w || bh != o->buf_h) {
        o->buf_w = bw;
        o->buf_h = bh;
        if (o->egl_window)
            wl_egl_window_resize(o->egl_window, bw, bh, 0, 0);
        o->rendered_first = false;
    }
}

static App *g_app = NULL;
static void apply_pause_states(App *app);

/* (re)connect / disconnect / reconfigure the Hyprland integration after a mode change */
static void refresh_hypr(App *app) {
    if (app->cfg.pause_mode == PAUSE_NONE) {
        hyprland_destroy(app->hypr);
        app->hypr = NULL;
        app->mon_state_count = 0;
        apply_pause_states(app);
        return;
    }
    if (!app->hypr)
        app->hypr = hyprland_create(app->cfg.pause_mode, app->cfg.cover_threshold, app->cfg.verbose);
    if (!app->hypr) return;
    hyprland_set_mode(app->hypr, app->cfg.pause_mode);
    int n = hyprland_query_states(app->hypr, app->mon_states, MAX_MONITORS);
    if (n > 0) {
        app->mon_state_count = n;
        apply_pause_states(app);
    }
}

static void apply_pause_states(App *app) {
    for (Output *o = app->outputs; o; o = o->next) {
        o->paused = false;
        for (int i = 0; i < app->mon_state_count; i++) {
            if (strcmp(o->name, app->mon_states[i].name) == 0) {
                o->paused = app->mon_states[i].paused;
                break;
            }
        }
    }
}

/*
 * --- Control commands (wlvid-ctl) ---
 * Runs inside the main loop, so it may touch App freely. `reply` is sent back verbatim;
 * start it with "ERR" to make wlvid-ctl exit non-zero. Add new commands in four places:
 * ControlCmdType (wlvid.h), parse_request (ipc.c), here, and wlvid-ctl.c's usage/parser.
 */
static void on_control_cmd(const ControlRequest *req, char *reply, size_t reply_cap, void *userdata) {
    App *app = userdata;

    switch (req->type) {
    case CMD_SET: {
        if (access(req->arg_str, R_OK) != 0) {
            snprintf(reply, reply_cap, "ERR cannot access media: %s\n", req->arg_str);
            return;
        }

        /* Free the old decoder BEFORE creating the new one: no doubled peak RAM
         * (two 4K decoders alive at once would be ~2x the DPB/frame memory). */
        char old_path[PATH_MAX];
        snprintf(old_path, sizeof(old_path), "%s", app->current_path);
        decoder_destroy(app->decoder);
        app->decoder = NULL;
        trim_heap();

        Decoder *next_dec = decoder_create(req->arg_str, app->hwctx,
                                           app->cfg.loop, app->cfg.verbose);
        if (!next_dec) {
            /* do not leave the user without a wallpaper: reopen the previous file */
            app->decoder = decoder_create(old_path, app->hwctx, app->cfg.loop, app->cfg.verbose);
            app->eof_reached = false;
            app->force_frame = (app->decoder != NULL);
            snprintf(reply, reply_cap, "ERR cannot open media: %s (still playing %s)\n",
                     req->arg_str, old_path);
            return;
        }

        /* Crossfade: renderer_begin_fade() turns the currently shown texture slot into
         * "previous" and makes a fresh slot the target; the first frame of the new video
         * is uploaded into it and the shader mixes prev -> curr over fdur seconds.
         * Without a crossfade the old slot is simply released. */
        double fdur = (req->arg_num >= 0.0) ? req->arg_num : app->cfg.fade_duration;
        if (fdur > 0.001 && app->has_frame) {
            renderer_begin_fade(app->renderer);
            app->fade_active       = true;
            app->need_release_prev = false;
            app->fade_start_ns     = now_ns();
            app->fade_dur_ns       = (int64_t)(fdur * 1e9);
            app->next_fade_ns      = app->fade_start_ns;
        } else {
            app->fade_active       = false;
            app->need_release_prev = true;
        }

        app->decoder = next_dec;
        snprintf(app->current_path, sizeof(app->current_path), "%s", req->arg_str);
        app->eof_reached = false;
        app->force_frame = true;

        snprintf(reply, reply_cap, "OK set %s (fade=%.2fs)\n", app->current_path,
                 app->fade_active ? fdur : 0.0);
        run_hook(app);
        break;
    }
    case CMD_FADE:
        app->cfg.fade_duration = req->arg_num;
        snprintf(reply, reply_cap, "OK fade=%.2fs\n", app->cfg.fade_duration);
        break;
    case CMD_MODE:
        app->cfg.scale_mode = req->arg_mode;
        app->force_redraw = true;
        snprintf(reply, reply_cap, "OK mode=%s\n", scale_mode_name(app->cfg.scale_mode));
        break;
    case CMD_PAUSE_MODE:
        app->cfg.pause_mode = req->arg_pause;
        refresh_hypr(app);
        if (req->arg_pause != PAUSE_NONE && !app->hypr)
            snprintf(reply, reply_cap, "OK pause-mode=%s (Hyprland not detected, no effect)\n",
                     pause_mode_name(req->arg_pause));
        else
            snprintf(reply, reply_cap, "OK pause-mode=%s\n", pause_mode_name(req->arg_pause));
        break;
    case CMD_PAUSE:
        app->manual_pause = true;
        snprintf(reply, reply_cap, "OK paused\n");
        break;
    case CMD_RESUME:
        app->manual_pause = false;
        snprintf(reply, reply_cap, "OK resumed\n");
        break;
    case CMD_TOGGLE:
        app->manual_pause = !app->manual_pause;
        snprintf(reply, reply_cap, "OK %s\n", app->manual_pause ? "paused" : "resumed");
        break;
    case CMD_FPS:
        app->cfg.max_fps = req->arg_num;
        if (app->cfg.max_fps > 0.0) snprintf(reply, reply_cap, "OK fps<=%.1f\n", app->cfg.max_fps);
        else snprintf(reply, reply_cap, "OK fps=native\n");
        break;
    case CMD_FILE:
        snprintf(reply, reply_cap, "%s\n", app->current_path);
        break;
    case CMD_STATUS: {
        int active = 0, total = 0;
        char fpsbuf[32];
        if (app->cfg.max_fps > 0.0) snprintf(fpsbuf, sizeof(fpsbuf), "%.1f", app->cfg.max_fps);
        else snprintf(fpsbuf, sizeof(fpsbuf), "native");
        for (Output *o = app->outputs; o; o = o->next) {
            if (!o->configured) continue;
            total++;
            if (!o->paused && !app->manual_pause) active++;
        }
        snprintf(reply, reply_cap,
                 "OK file=%s mode=%s fade=%.2fs fps=%s manual_pause=%s pause-mode=%s(%s) "
                 "decode=%s outputs=%d/%d_playing socket=%s\n",
                 app->current_path, scale_mode_name(app->cfg.scale_mode),
                 app->cfg.fade_duration, fpsbuf,
                 app->manual_pause ? "yes" : "no", pause_mode_name(app->cfg.pause_mode),
                 app->hypr ? "hyprland" : "inactive",
                 decoder_is_hw(app->decoder) ? "vaapi" : "cpu", active, total,
                 control_get_path(app->ctrl));
        break;
    }
    case CMD_QUIT:
        g_running = 0;
        snprintf(reply, reply_cap, "OK bye\n");
        break;
    default:
        snprintf(reply, reply_cap, "ERR unsupported\n");
        break;
    }
}

/*
 * --- Layer surface callbacks ---
 * Protocol rule: every configure MUST be acked, even one we ignore, before the next
 * commit with a buffer. A 0x0 size means "pick your own"; we anchor to all four edges
 * so real sizes arrive right after, which is why we simply wait for a non-zero one.
 */
static void layer_configure(void *data, struct zwlr_layer_surface_v1 *ls,
                            uint32_t serial, uint32_t width, uint32_t height) {
    Output *o = data;
    zwlr_layer_surface_v1_ack_configure(ls, serial);

    if (width == 0 || height == 0) return;
    o->width = (int)width;
    o->height = (int)height;
    o->configured = true;
    apply_output_size(g_app, o);
    o->rendered_first = false;
}

static void layer_closed(void *data, struct zwlr_layer_surface_v1 *ls) {
    Output *o = data;
    o->configured = false;
}

static const struct zwlr_layer_surface_v1_listener layer_listener = {
    .configure = layer_configure,
    .closed    = layer_closed,
};

/*
 * Creates the wallpaper surface for one monitor:
 *  - layer BACKGROUND: below all windows and panels
 *  - anchored to all four edges + size (0,0): the compositor stretches it to the output
 *  - exclusive zone -1: "do not move for panels/bars, cover everything"
 *  - empty input region: clicks fall through to whatever is below (desktop menus etc.)
 *  - no keyboard focus
 * No buffer is attached here; ensure_egl_surfaces() does that after the first configure.
 */
static void setup_output_surface(App *app, Output *o) {
    if (o->layer_surface || !app->compositor || !app->layer_shell) return;
    if (!output_matches_target(app, o->name)) return;

    o->surface = wl_compositor_create_surface(app->compositor);
    struct wl_region *empty = wl_compositor_create_region(app->compositor);
    wl_surface_set_input_region(o->surface, empty);
    wl_region_destroy(empty);

    o->layer_surface = zwlr_layer_shell_v1_get_layer_surface(
        app->layer_shell, o->surface, o->wl_output,
        ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND, "wlvid");

    zwlr_layer_surface_v1_set_size(o->layer_surface, 0, 0);
    zwlr_layer_surface_v1_set_anchor(o->layer_surface,
        ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
        ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    zwlr_layer_surface_v1_set_exclusive_zone(o->layer_surface, -1);
    zwlr_layer_surface_v1_set_keyboard_interactivity(o->layer_surface,
        ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);

    zwlr_layer_surface_v1_add_listener(o->layer_surface, &layer_listener, o);
    wl_surface_commit(o->surface);

    if (app->cfg.verbose)
        fprintf(stderr, "wlvid: attached to output %s\n", o->name[0] ? o->name : "(unnamed)");
}

/*
 * --- wl_output callbacks ---
 * Events (geometry/mode/scale/name) arrive in a burst terminated by `done`; only then
 * is the description consistent, so surface creation and resizing happen in out_done.
 */
static void out_geometry(void *d, struct wl_output *wo, int32_t x, int32_t y, int32_t pw, int32_t ph,
                         int32_t sp, const char *make, const char *model, int32_t tr) {
    ((Output *)d)->transform = tr;
}
static void out_mode(void *d, struct wl_output *wo, uint32_t fl, int32_t w, int32_t h, int32_t r) {
    if (fl & WL_OUTPUT_MODE_CURRENT) {
        ((Output *)d)->mode_w = w;
        ((Output *)d)->mode_h = h;
    }
}
static void out_scale(void *d, struct wl_output *wo, int32_t factor) {
    ((Output *)d)->scale = factor;
}
static void out_description(void *d, struct wl_output *o, const char *desc) {}

static void out_name(void *data, struct wl_output *wl_out, const char *name) {
    Output *o = data;
    snprintf(o->name, sizeof(o->name), "%s", name ? name : "");
}

static void out_done(void *data, struct wl_output *wl_out) {
    Output *o = data;
    if (g_app) {
        setup_output_surface(g_app, o);
        if (o->configured) apply_output_size(g_app, o); /* mode/scale changed at runtime */
        apply_pause_states(g_app);
    }
}

static const struct wl_output_listener output_listener = {
    .geometry    = out_geometry,
    .mode        = out_mode,
    .done        = out_done,
    .scale       = out_scale,
    .name        = out_name,
    .description = out_description,
};

static void destroy_output(App *app, Output *o) {
    if (o->egl_surface != EGL_NO_SURFACE && app->renderer)
        renderer_destroy_surface(app->renderer, o->egl_surface);
    if (o->egl_window) wl_egl_window_destroy(o->egl_window);
    if (o->viewport) wp_viewport_destroy(o->viewport);
    if (o->layer_surface) zwlr_layer_surface_v1_destroy(o->layer_surface);
    if (o->surface) wl_surface_destroy(o->surface);
    if (o->wl_output) wl_output_destroy(o->wl_output);
    free(o);
}

/* --- Registry callbacks --- */
static void registry_global(void *data, struct wl_registry *reg, uint32_t name,
                            const char *iface, uint32_t version) {
    App *app = data;
    if (strcmp(iface, wl_compositor_interface.name) == 0) {
        app->compositor = wl_registry_bind(reg, name, &wl_compositor_interface, version < 4 ? version : 4);
    } else if (strcmp(iface, zwlr_layer_shell_v1_interface.name) == 0) {
        app->layer_shell = wl_registry_bind(reg, name, &zwlr_layer_shell_v1_interface, version < 4 ? version : 4);
    } else if (strcmp(iface, wp_viewporter_interface.name) == 0) {
        app->viewporter = wl_registry_bind(reg, name, &wp_viewporter_interface, 1);
    } else if (strcmp(iface, wl_output_interface.name) == 0) {
        Output *o = calloc(1, sizeof(Output));
        if (!o) return;
        o->registry_name = name;
        o->egl_surface = EGL_NO_SURFACE;
        o->scale = 1;
        o->wl_output = wl_registry_bind(reg, name, &wl_output_interface, version < 4 ? version : 4);
        wl_output_add_listener(o->wl_output, &output_listener, o);
        o->next = app->outputs;
        app->outputs = o;
    }
}

static void registry_remove(void *data, struct wl_registry *reg, uint32_t name) {
    App *app = data;
    Output **pp = &app->outputs;
    while (*pp) {
        if ((*pp)->registry_name == name) {
            Output *dead = *pp;
            *pp = dead->next;
            destroy_output(app, dead);
            return;
        }
        pp = &(*pp)->next;
    }
}

static const struct wl_registry_listener registry_listener = {
    .global        = registry_global,
    .global_remove = registry_remove,
};

/* Creates wl_egl_window + EGLSurface for outputs that got configured but have none yet
 * (also covers monitors plugged in while running). Needs the real buffer size. */
static void ensure_egl_surfaces(App *app) {
    for (Output *o = app->outputs; o; o = o->next) {
        if (o->configured && !o->egl_window && o->buf_w > 0 && o->buf_h > 0) {
            o->egl_window = wl_egl_window_create(o->surface, o->buf_w, o->buf_h);
            if (o->egl_window)
                o->egl_surface = renderer_create_surface(app->renderer, o->egl_window);
        }
    }
}

static void print_usage(const char *prog) {
    printf(
        "Usage: %s [OPTIONS] <video_or_gif_path>\n\n"
        "Options:\n"
        "  -o, --output <NAME[,NAME]|ALL> Target monitor(s) (default: ALL)\n"
        "  -m, --mode <fill|fit|stretch>  Scaling mode (default: fill)\n"
        "  -p, --pause <covered|any|tiled|fullscreen|none>\n"
        "                                 Hyprland auto-pause policy (default: covered)\n"
        "  -c, --cover-threshold <0..1>   Fraction of a monitor covered by windows that\n"
        "                                 triggers pause in 'covered' mode (default: 0.9)\n"
        "  -d, --hwdec <auto|vaapi|none>  Hardware decoding (default: auto)\n"
        "  -f, --fps <N>                  Cap max FPS (0 = native, default: 60)\n"
        "  -t, --fade <SEC>               Default crossfade duration (default: 0.5)\n"
        "  -s, --socket <PATH>            Control UNIX socket path\n"
        "  -H, --on-change <CMD>          Shell command after each wallpaper change (also at start).\n"
        "                                 Env: WLVID_FILE, WLVID_SNAPSHOT (palette png), WLVID_SELF\n"
        "  -V, --version                  Print version\n"
        "      --no-loop                  Stop on last frame instead of looping\n"
        "  -v, --verbose                  Verbose logging\n"
        "  -h, --help                     Show this help\n\n"
        "Subcommand:\n"
        "  %s snapshot [-n N] [-w PX] <video> <out.png>   palette image for walrs/pywal\n\n"
        "Runtime control (wlvid-ctl):\n"
        "  set <path> [--fade S] | pause | resume | toggle | status | quit\n"
        "  fps <N> | fade <S> | mode <fill|fit|stretch> | pause-mode <...>\n",
        prog, prog);
}

static void die_opt(const char *what, const char *val) {
    fprintf(stderr, "wlvid: invalid %s '%s' (see --help)\n", what, val);
    exit(1);
}

static double parse_num(const char *what, const char *val, double lo, double hi) {
    char *end = NULL;
    errno = 0;
    double d = strtod(val, &end);
    if (end == val || *end || errno || d < lo || d > hi) die_opt(what, val);
    return d;
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "snapshot") == 0)
        return snapshot_main(argc - 1, argv + 1);

    App app;
    int exit_code = 0;
    memset(&app, 0, sizeof(app));
    g_app = &app;

    app.cfg.target_output = "ALL";
    app.cfg.scale_mode    = SCALE_FILL;
    app.cfg.pause_mode    = PAUSE_COVERED;
    app.cfg.hwdec_mode    = HWDEC_AUTO;
    app.cfg.max_fps       = 60.0;
    app.cfg.cover_threshold = 0.9;
    app.cfg.fade_duration = 0.5;
    app.cfg.loop          = true;

    static const struct option opts[] = {
        {"output",  required_argument, 0, 'o'},
        {"mode",    required_argument, 0, 'm'},
        {"pause",   required_argument, 0, 'p'},
        {"cover-threshold", required_argument, 0, 'c'},
        {"hwdec",   required_argument, 0, 'd'},
        {"fps",     required_argument, 0, 'f'},
        {"fade",    required_argument, 0, 't'},
        {"socket",  required_argument, 0, 's'},
        {"no-loop", no_argument,       0, 'L'},
        {"on-change", required_argument, 0, 'H'},
        {"version", no_argument,       0, 'V'},
        {"verbose", no_argument,       0, 'v'},
        {"help",    no_argument,       0, 'h'},
        {0, 0, 0, 0}
    };

    int c;
    while ((c = getopt_long(argc, argv, "o:m:p:c:d:f:t:s:H:Vvh", opts, NULL)) != -1) {
        switch (c) {
        case 'o': app.cfg.target_output = optarg; break;
        case 'm':
            if (strcmp(optarg, "fill") == 0)         app.cfg.scale_mode = SCALE_FILL;
            else if (strcmp(optarg, "fit") == 0)     app.cfg.scale_mode = SCALE_FIT;
            else if (strcmp(optarg, "stretch") == 0) app.cfg.scale_mode = SCALE_STRETCH;
            else die_opt("mode", optarg);
            break;
        case 'p':
            if (strcmp(optarg, "covered") == 0)         app.cfg.pause_mode = PAUSE_COVERED;
            else if (strcmp(optarg, "any") == 0)        app.cfg.pause_mode = PAUSE_ANY;
            else if (strcmp(optarg, "tiled") == 0)      app.cfg.pause_mode = PAUSE_TILED;
            else if (strcmp(optarg, "fullscreen") == 0) app.cfg.pause_mode = PAUSE_FULLSCREEN;
            else if (strcmp(optarg, "none") == 0)       app.cfg.pause_mode = PAUSE_NONE;
            else die_opt("pause mode", optarg);
            break;
        case 'c': app.cfg.cover_threshold = parse_num("cover threshold", optarg, 0.05, 1.0); break;
        case 'd':
            if (strcmp(optarg, "vaapi") == 0)     app.cfg.hwdec_mode = HWDEC_VAAPI;
            else if (strcmp(optarg, "auto") == 0) app.cfg.hwdec_mode = HWDEC_AUTO;
            else if (strcmp(optarg, "none") == 0) app.cfg.hwdec_mode = HWDEC_NONE;
            else die_opt("hwdec mode", optarg);
            break;
        case 'f': app.cfg.max_fps = parse_num("fps", optarg, 0.0, 1000.0); break;
        case 't': app.cfg.fade_duration = parse_num("fade duration", optarg, 0.0, 60.0); break;
        case 's': app.cfg.socket_path = optarg; break;
        case 'L': app.cfg.loop = false; break;
        case 'H': app.cfg.on_change = optarg; break;
        case 'V': printf("wlvid %s\n", WLVID_VERSION); return 0;
        case 'v': app.cfg.verbose = true; break;
        case 'h': print_usage(argv[0]); return 0;
        default:  print_usage(argv[0]); return 1;
        }
    }

    if (optind >= argc) {
        print_usage(argv[0]);
        return 1;
    }
    app.cfg.video_path = argv[optind];
    {
        char resolved[PATH_MAX];
        if (realpath(app.cfg.video_path, resolved))
            snprintf(app.current_path, sizeof(app.current_path), "%s", resolved);
        else
            snprintf(app.current_path, sizeof(app.current_path), "%s", app.cfg.video_path);
    }

    /* SIGUSR1 = toggle manual pause (bind it to a key: `pkill -USR1 wlvid`).
     * SIGPIPE is ignored so a vanished control client cannot kill the daemon. */
    signal(SIGINT,  on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGUSR1, on_signal);
    signal(SIGPIPE, SIG_IGN);
    {
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = on_sigchld;
        sa.sa_flags = SA_RESTART | SA_NOCLDSTOP;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGCHLD, &sa, NULL);
    }

    app.display = wl_display_connect(NULL);
    if (!app.display) {
        fprintf(stderr, "wlvid: cannot connect to Wayland display\n");
        return 1;
    }

    /* Startup handshake. Two roundtrips: the first delivers the globals (and binds
     * wl_output), the second delivers the wl_output events (name/mode/scale/done) that
     * the bind triggered. Only after that do we know which monitors exist. */
    app.registry = wl_display_get_registry(app.display);
    wl_registry_add_listener(app.registry, &registry_listener, &app);
    wl_display_roundtrip(app.display);
    wl_display_roundtrip(app.display);

    if (!app.compositor || !app.layer_shell) {
        fprintf(stderr, "wlvid: compositor does not support wlr-layer-shell-unstable-v1\n");
        return 1;
    }

    for (Output *o = app.outputs; o; o = o->next)
        setup_output_surface(&app, o);
    wl_display_roundtrip(app.display);   /* delivers the first layer-surface configure events */

    app.renderer = renderer_create(app.display);
    app.hwctx    = hwctx_create(app.cfg.hwdec_mode, app.cfg.verbose);
    if (app.cfg.hwdec_mode == HWDEC_VAAPI && !app.hwctx) { exit_code = 1; goto cleanup; }

    app.decoder  = decoder_create(app.current_path, app.hwctx, app.cfg.loop, app.cfg.verbose);
    if (!app.renderer || !app.decoder) { exit_code = 1; goto cleanup; }

    app.ctrl = control_create(app.cfg.socket_path, app.cfg.verbose);
    if (!app.ctrl) { exit_code = 1; goto cleanup; }

    refresh_hypr(&app);
    run_hook(&app);

    /*
     * Frame pacing state.
     * next_frame_ns is the deadline of the next decode. After each frame it advances by
     * that frame's duration (not "now + duration"), so decode/draw time does not
     * accumulate as drift. If we fell more than 100 ms behind (system stall, or the
     * process was paused) we resynchronise instead of fast-forwarding to catch up.
     * was_sleeping marks "all monitors were paused": on resume we restart the clock.
     */
    int64_t next_frame_ns = now_ns();
    bool was_sleeping = false;

    while (g_running) {
        if (g_toggle_pause) {
            g_toggle_pause = 0;
            app.manual_pause = !app.manual_pause;
        }

        ensure_egl_surfaces(&app);

        /* Debounced Hyprland refresh (see the event handling at the bottom of the loop). */
        if (app.hypr_pending && now_ns() >= app.hypr_due_ns) {
            app.hypr_pending = false;
            int n = hyprland_query_states(app.hypr, app.mon_states, MAX_MONITORS);
            if (n > 0) { /* on a failed query keep the previous state instead of resuming everything */
                app.mon_state_count = n;
                apply_pause_states(&app);
            }
        }

        /*
         * Survey the monitors:
         *  any_surf          some valid EGL surface; used only to make the GL context current
         *                    when uploading (textures are shared between all outputs)
         *  need_active_play  at least one monitor is visible -> the clock must keep running
         *  need_first_frame  a monitor has never been drawn (new/reconfigured output)
         */
        EGLSurface any_surf = EGL_NO_SURFACE;
        bool need_active_play = false;
        bool need_first_frame = false;

        for (Output *o = app.outputs; o; o = o->next) {
            if (!o->configured || o->egl_surface == EGL_NO_SURFACE) continue;
            if (any_surf == EGL_NO_SURFACE) any_surf = o->egl_surface;
            if (!o->rendered_first) need_first_frame = true;
            if (app.decoder && !o->paused && !app.manual_pause && !app.eof_reached)
                need_active_play = true;
        }

        if (app.need_release_prev && any_surf != EGL_NO_SURFACE) {
            renderer_release_prev(app.renderer, any_surf);
            app.need_release_prev = false;
            trim_heap();
        }

        double min_interval = (app.cfg.max_fps > 0.0) ? (1.0 / app.cfg.max_fps) : 0.0;
        int64_t t_now = now_ns();
        bool frame_updated = false;
        bool was_force_frame = app.force_frame;

        if (any_surf != EGL_NO_SURFACE) {
            if (need_active_play && was_sleeping) {
                next_frame_ns = t_now;
                was_sleeping = false;
            } else if (!need_active_play) {
                was_sleeping = true;
            }

            /* Decode when: forced (after `set`/resume), the very first frame is missing, or
             * the pacing deadline passed while at least one monitor is visible. */
            bool want_decode = app.decoder && (
                app.force_frame ||
                (need_first_frame && !app.has_frame) ||
                (need_active_play && t_now >= next_frame_ns)
            );

            if (want_decode) {
                app.force_frame = false;
                VideoFrame vf;
                int ret = decoder_next_frame(app.decoder, min_interval, &vf);
                if (ret == 1) {
                    if (renderer_upload_frame(app.renderer, any_surf, &vf)) {
                        app.has_frame = true;
                        frame_updated = true;
                    }
                    decoder_release_frame(app.decoder);
                    /* Schedule the next frame (see the pacing note above main loop). */
                    int64_t step_ns = (int64_t)(vf.duration * 1e9);
                    if (was_force_frame) {
                        next_frame_ns = t_now + step_ns;
                    } else {
                        next_frame_ns += step_ns;
                        if (next_frame_ns < t_now - 100000000LL)
                            next_frame_ns = t_now + step_ns;
                    }
                } else if (ret == 0) {
                    app.eof_reached = true;      /* only with --no-loop */
                } else if (decoder_is_hw(app.decoder)) {
                    /* VA-API can fail mid-stream (unsupported profile, driver bug, GPU reset).
                     * Reopen the same file on the CPU rather than freezing the wallpaper. */
                    fprintf(stderr, "wlvid: VA-API decoding failed, switching to CPU decoding\n");
                    decoder_destroy(app.decoder);
                    app.decoder = decoder_create(app.current_path, NULL, app.cfg.loop, app.cfg.verbose);
                    app.force_frame = (app.decoder != NULL);
                } else {
                    fprintf(stderr, "wlvid: decoding failed, keeping the last frame\n");
                    decoder_destroy(app.decoder);
                    app.decoder = NULL;
                }
            }

            /* Crossfade progress with smoothstep easing (3p^2 - 2p^3). The fade is redrawn
             * at ~60 Hz via next_fade_ns even if the video itself is slower or paused. */
            float fade_alpha = 1.0f;
            bool finish_fade = false;
            bool fade_tick = false;

            if (app.fade_active) {
                double p = (app.fade_dur_ns > 0)
                               ? (double)(t_now - app.fade_start_ns) / (double)app.fade_dur_ns
                               : 1.0;
                if (p >= 1.0) {
                    fade_alpha = 1.0f;
                    finish_fade = true;
                    fade_tick = true;
                } else {
                    if (p < 0.0) p = 0.0;
                    float f = (float)p;
                    fade_alpha = f * f * (3.0f - 2.0f * f);
                    if (t_now >= app.next_fade_ns || frame_updated)
                        fade_tick = true;
                }
            }

            /*
             * Which monitors get redrawn?
             *  broadcast : everything (forced frame, fade step, scale-mode change)
             *  otherwise : only visible monitors on a new video frame, plus any monitor
             *              that has never been drawn. Paused monitors keep their last
             *              frame untouched - no GPU work at all.
             */
            bool broadcast = was_force_frame || fade_tick || app.force_redraw;
            if (app.has_frame && (frame_updated || broadcast || need_first_frame)) {
                for (Output *o = app.outputs; o; o = o->next) {
                    if (!o->configured || o->egl_surface == EGL_NO_SURFACE) continue;
                    bool active_out = (!o->paused && !app.manual_pause && frame_updated);
                    if (broadcast || active_out || !o->rendered_first) {
                        renderer_draw(app.renderer, o->egl_surface, o->buf_w, o->buf_h,
                                      app.cfg.scale_mode, fade_alpha);
                        o->rendered_first = true;
                    }
                }
                app.force_redraw = false;
                if (fade_tick && !finish_fade)
                    app.next_fade_ns = t_now + 16666667LL;
                if (finish_fade) {
                    app.fade_active = false;
                    renderer_release_prev(app.renderer, any_surf);
                    trim_heap();
                }
            }
        }

        /* poll() timeout = time until the earliest deadline; -1 (sleep forever) when
         * nothing is due, e.g. every monitor is covered by a window. */
        int timeout_ms = -1;
        {
            int64_t t_after = now_ns();
            int64_t soonest = INT64_MAX;
            if (any_surf != EGL_NO_SURFACE) {
                if (need_active_play) soonest = next_frame_ns;
                if (app.fade_active && app.next_fade_ns < soonest) soonest = app.next_fade_ns;
            }
            if (app.hypr_pending && app.hypr_due_ns < soonest) soonest = app.hypr_due_ns;
            if (soonest != INT64_MAX) {
                int64_t diff_ms = (soonest - t_after) / 1000000LL;
                timeout_ms = (diff_ms > 0) ? (int)diff_ms : 1;
            }
        }

        /*
         * libwayland's multi-source read protocol: prepare_read() succeeds only if the
         * event queue is empty (otherwise dispatch what is pending first), then we MUST
         * either read_events() or cancel_read() before touching the queue again.
         * flush() writes our requests; EAGAIN means the socket is full, so we also wait
         * for POLLOUT.
         */
        bool wl_fatal = false;
        while (wl_display_prepare_read(app.display) != 0) {
            if (wl_display_dispatch_pending(app.display) < 0) { wl_fatal = true; break; }
        }
        if (wl_fatal) break;
        bool flush_blocked = false;
        if (wl_display_flush(app.display) < 0) {
            if (errno == EAGAIN) {
                flush_blocked = true;
            } else {
                wl_display_cancel_read(app.display);
                break;
            }
        }

        struct pollfd fds[3];
        int nfds = 0;

        int idx_wl = nfds++;
        fds[idx_wl].fd = wl_display_get_fd(app.display);
        fds[idx_wl].events = POLLIN | (flush_blocked ? POLLOUT : 0);
        fds[idx_wl].revents = 0;

        int idx_hypr = -1;
        int hypr_fd = hyprland_get_fd(app.hypr);
        if (hypr_fd >= 0) {
            idx_hypr = nfds++;
            fds[idx_hypr].fd = hypr_fd;
            fds[idx_hypr].events = POLLIN;
            fds[idx_hypr].revents = 0;
        }

        int idx_ctrl = -1;
        int ctrl_fd = control_get_fd(app.ctrl);
        if (ctrl_fd >= 0) {
            idx_ctrl = nfds++;
            fds[idx_ctrl].fd = ctrl_fd;
            fds[idx_ctrl].events = POLLIN;
            fds[idx_ctrl].revents = 0;
        }

        int pr = poll(fds, nfds, timeout_ms);   /* EINTR (e.g. SIGCHLD) just loops again */
        if (pr > 0 && (fds[idx_wl].revents & POLLIN)) {
            if (wl_display_read_events(app.display) < 0 ||
                wl_display_dispatch_pending(app.display) < 0) {
                fprintf(stderr, "wlvid: Wayland connection lost (%s)\n", strerror(errno));
                break;
            }
        } else {
            wl_display_cancel_read(app.display);
            if (pr > 0 && (fds[idx_wl].revents & (POLLERR | POLLHUP))) {
                fprintf(stderr, "wlvid: Wayland connection closed\n");
                break;
            }
        }

        if (idx_hypr >= 0 && pr > 0 && (fds[idx_hypr].revents & (POLLIN | POLLHUP | POLLERR))) {
            if (hyprland_poll_events(app.hypr)) {
                /* a burst of events (workspace switch, new window...) -> one query */
                app.hypr_pending = true;
                app.hypr_due_ns = now_ns() + 40000000LL;
            }
        }

        if (idx_ctrl >= 0 && pr > 0 && (fds[idx_ctrl].revents & POLLIN)) {
            control_handle_pending(app.ctrl, on_control_cmd, &app);
        }
    }

cleanup:
    /* Teardown order matters: EGL surfaces/windows before the wl_surface they wrap,
     * everything before the renderer's EGL display, and the display connection last. */
    control_destroy(app.ctrl);
    while (app.outputs) {
        Output *next = app.outputs->next;
        destroy_output(&app, app.outputs);
        app.outputs = next;
    }
    hyprland_destroy(app.hypr);
    decoder_destroy(app.decoder);
    hwctx_destroy(app.hwctx);
    renderer_destroy(app.renderer);
    if (app.layer_shell) zwlr_layer_shell_v1_destroy(app.layer_shell);
    if (app.compositor)  wl_compositor_destroy(app.compositor);
    if (app.registry)    wl_registry_destroy(app.registry);
    if (app.display)     wl_display_disconnect(app.display);
    return exit_code;
}
