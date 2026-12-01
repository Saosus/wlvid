/*
 * hyprland.c - Hyprland IPC for auto-pause.
 *
 * Hyprland exposes two UNIX sockets in $XDG_RUNTIME_DIR/hypr/$HYPRLAND_INSTANCE_SIGNATURE/:
 *   .socket.sock   request/response: send "j/monitors" or "j/clients", read JSON, close
 *   .socket2.sock  event stream: lines like "openwindow>>address,workspace,class,title"
 *
 * We never parse event payloads. Events only tell us "something that may change window
 * coverage happened"; the real state is then fetched with two JSON queries (debounced by
 * main.c). That keeps this code independent of per-version event argument formats.
 *
 * Debugging: run `hyprctl -j monitors` and `hyprctl -j clients` to see exactly the JSON
 * this file consumes; `socat - UNIX-CONNECT:$XDG_RUNTIME_DIR/hypr/$HYPRLAND_INSTANCE_SIGNATURE/.socket2.sock`
 * shows the live event stream.
 *
 * Other compositors: hyprland_create() returns NULL and the wallpaper simply keeps playing
 * (use `wlvid-ctl pause/toggle` or a keybind on SIGUSR1 there).
 */
#define _GNU_SOURCE
#include "wlvid.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>
#include <json-c/json.h>

struct HyprlandIPC {
    char sock1_path[256];
    char sock2_path[256];
    int  ev_fd;
    PauseMode mode;
    double cover_threshold;
    bool verbose;
    char line_buf[2048];
    size_t line_len;
};

/* Axis-aligned rectangle in logical (compositor) pixels, x1/y1 exclusive. */
typedef struct { long x0, y0, x1, y1; } Rect;

/* Connect a UNIX stream socket; nonblock is used for the event socket (polled in the
 * main loop), request sockets stay blocking but get timeouts in hypr_request(). */
static int connect_unix(const char *path, bool nonblock) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    if (nonblock) {
        int flags = fcntl(fd, F_GETFL, 0);
        if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
    return fd;
}

/* One request = one short-lived connection (Hyprland closes it after the reply).
 * Returns a malloc'ed NUL-terminated reply or NULL. Caller frees. */
static char *hypr_request(HyprlandIPC *h, const char *cmd) {
    int fd = connect_unix(h->sock1_path, false);
    if (fd < 0) return NULL;

    /* a stuck compositor must not freeze the wallpaper daemon */
    struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    size_t len = strlen(cmd);
    if (write(fd, cmd, len) != (ssize_t)len) {
        close(fd);
        return NULL;
    }

    size_t cap = 8192, used = 0;
    char *buf = malloc(cap);
    if (!buf) { close(fd); return NULL; }

    for (;;) {
        if (used + 1024 >= cap) {
            cap *= 2;
            char *tmp = realloc(buf, cap);
            if (!tmp) { free(buf); close(fd); return NULL; }
            buf = tmp;
        }
        ssize_t n = read(fd, buf + used, cap - used - 1);
        if (n < 0) {
            if (errno == EINTR) continue;
            free(buf);
            close(fd);
            return NULL;
        }
        if (n == 0) break;
        used += (size_t)n;
    }
    buf[used] = '\0';
    close(fd);
    return buf;
}

HyprlandIPC *hyprland_create(PauseMode mode, double cover_threshold, bool verbose) {
    if (mode == PAUSE_NONE) return NULL;

    const char *sig = getenv("HYPRLAND_INSTANCE_SIGNATURE");
    if (!sig || !*sig) return NULL;

    HyprlandIPC *h = calloc(1, sizeof(HyprlandIPC));
    if (!h) return NULL;
    h->ev_fd = -1;
    h->mode = mode;
    h->cover_threshold = cover_threshold;
    h->verbose = verbose;

    const char *xdg = getenv("XDG_RUNTIME_DIR");
    bool found = false;
    if (xdg && *xdg) {
        snprintf(h->sock1_path, sizeof(h->sock1_path), "%s/hypr/%s/.socket.sock", xdg, sig);
        snprintf(h->sock2_path, sizeof(h->sock2_path), "%s/hypr/%s/.socket2.sock", xdg, sig);
        found = access(h->sock2_path, F_OK) == 0;
    }
    if (!found) {
        snprintf(h->sock1_path, sizeof(h->sock1_path), "/tmp/hypr/%s/.socket.sock", sig);
        snprintf(h->sock2_path, sizeof(h->sock2_path), "/tmp/hypr/%s/.socket2.sock", sig);
    }

    h->ev_fd = connect_unix(h->sock2_path, true);
    if (h->ev_fd < 0) {
        if (verbose)
            fprintf(stderr, "wlvid: Hyprland socket not accessible (%s), auto-pause disabled\n", h->sock2_path);
        free(h);
        return NULL;
    }
    if (verbose)
        fprintf(stderr, "wlvid: connected to Hyprland IPC (auto-pause active)\n");
    return h;
}

void hyprland_destroy(HyprlandIPC *h) {
    if (!h) return;
    if (h->ev_fd >= 0) close(h->ev_fd);
    free(h);
}

void hyprland_set_mode(HyprlandIPC *h, PauseMode mode) {
    if (h) h->mode = mode;
}

int hyprland_get_fd(HyprlandIPC *h) {
    return h ? h->ev_fd : -1;
}

/* Whitelist of events that can change what is visible on a monitor. Names changed over
 * Hyprland versions (hence both "x" and "xv2" variants). Unknown events are ignored. */
static bool is_relevant_event(const char *line) {
    static const char *prefixes[] = {
        "workspace>>", "workspacev2>>", "focusedmon>>", "focusedmonv2>>",
        "openwindow>>", "closewindow>>", "movewindow>>", "movewindowv2>>",
        "fullscreen>>", "activespecial>>", "activespecialv2>>",
        "changefloatingmode>>", "minimized>>", "minimize>>", "pin>>",
        "monitoradded>>", "monitoraddedv2>>", "monitorremoved>>",
        "moveworkspace>>", "moveworkspacev2>>", "createworkspace>>",
        "destroyworkspace>>", "swapwindow>>", "configreloaded>>",
    };
    for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
        if (strncmp(line, prefixes[i], strlen(prefixes[i])) == 0)
            return true;
    }
    return false;
}

/*
 * Drain the event socket and report whether a relevant event was seen. Events are
 * newline-terminated and may arrive split across reads, hence the line_buf reassembly
 * (overlong lines are truncated, never overflowed). On EOF/error (Hyprland restarted)
 * we try to reconnect once and ask for a fresh query.
 */
bool hyprland_poll_events(HyprlandIPC *h) {
    if (!h || h->ev_fd < 0) return false;

    bool changed = false;
    char tmp[1024];

    for (;;) {
        ssize_t n = read(h->ev_fd, tmp, sizeof(tmp));
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            if (errno == EINTR) continue;
        }
        if (n <= 0) { /* connection lost: try once to reconnect, force a re-query */
            close(h->ev_fd);
            h->ev_fd = connect_unix(h->sock2_path, true);
            h->line_len = 0;
            return true;
        }
        for (ssize_t i = 0; i < n; i++) {
            char c = tmp[i];
            if (c == '\n') {
                h->line_buf[h->line_len] = '\0';
                if (is_relevant_event(h->line_buf)) changed = true;
                h->line_len = 0;
            } else if (h->line_len + 1 < sizeof(h->line_buf)) {
                h->line_buf[h->line_len++] = c;
            }
        }
    }
    return changed;
}

/* ---------- JSON helpers (json-c; every getter tolerates missing keys) ---------- */

static bool jget(struct json_object *o, const char *key, struct json_object **out) {
    return o && json_object_is_type(o, json_type_object) && json_object_object_get_ex(o, key, out);
}
static int jint(struct json_object *o, const char *key, int def) {
    struct json_object *v;
    return jget(o, key, &v) ? json_object_get_int(v) : def;
}
static double jdouble(struct json_object *o, const char *key, double def) {
    struct json_object *v;
    return jget(o, key, &v) ? json_object_get_double(v) : def;
}
static bool jbool(struct json_object *o, const char *key, bool def) {
    struct json_object *v;
    if (!jget(o, key, &v)) return def;
    if (json_object_is_type(v, json_type_int)) return json_object_get_int(v) != 0;
    return json_object_get_boolean(v);
}
static int jws(struct json_object *o, const char *key) {
    struct json_object *v;
    return jget(o, key, &v) ? jint(v, "id", 0) : 0;
}

static int cmp_long(const void *a, const void *b) {
    long x = *(const long *)a, y = *(const long *)b;
    return (x > y) - (x < y);
}
static int cmp_rect_y(const void *a, const void *b) {
    const Rect *x = a, *y = b;
    return (x->y0 > y->y0) - (x->y0 < y->y0);
}

/*
 * Area of the union of rectangles via coordinate compression: sort the distinct x edges,
 * and for each vertical strip between two edges merge the y-intervals of the rectangles
 * spanning it. O(n^2 log n), irrelevant for the few dozen windows we ever see.
 */
static long union_area(const Rect *rects, int n) {
    if (n <= 0) return 0;
    long *xs = malloc(sizeof(long) * 2 * (size_t)n);
    Rect *strip = malloc(sizeof(Rect) * (size_t)n);
    if (!xs || !strip) { free(xs); free(strip); return 0; }

    int nx = 0;
    for (int i = 0; i < n; i++) { xs[nx++] = rects[i].x0; xs[nx++] = rects[i].x1; }
    qsort(xs, (size_t)nx, sizeof(long), cmp_long);
    int u = 0;
    for (int i = 0; i < nx; i++)
        if (i == 0 || xs[i] != xs[i - 1]) xs[u++] = xs[i];

    long total = 0;
    for (int s = 0; s + 1 < u; s++) {
        long xa = xs[s], xb = xs[s + 1];
        int m = 0;
        for (int i = 0; i < n; i++)
            if (rects[i].x0 <= xa && rects[i].x1 >= xb) strip[m++] = rects[i];
        qsort(strip, (size_t)m, sizeof(Rect), cmp_rect_y);
        long covered = 0, end = -(1L << 60);
        for (int i = 0; i < m; i++) {
            long start = strip[i].y0 > end ? strip[i].y0 : end;
            if (strip[i].y1 > start) covered += strip[i].y1 - start;
            if (strip[i].y1 > end) end = strip[i].y1;
        }
        total += covered * (xb - xa);
    }
    free(xs);
    free(strip);
    return total;
}

/*
 * Decide, per monitor, whether the wallpaper is hidden.
 *
 * A client counts for a monitor when it is mapped, not hidden, belongs to that monitor
 * and is visible there: on the monitor's active workspace, on its open special workspace
 * (scratchpad), or pinned (pinned windows follow every workspace).
 *
 * Coordinates: client "at"/"size" are in logical pixels, monitor width/height in physical
 * pixels, so the monitor size is divided by its scale (and swapped for rotated outputs)
 * before comparing. PAUSE_COVERED then clips every window to the monitor and computes the
 * area of the UNION of those rectangles (overlapping windows are not counted twice) and
 * compares it with the monitor area. A fullscreen window always pauses.
 *
 * A monitor with DPMS off is always reported as paused: nobody can see the wallpaper.
 */
int hyprland_query_states(HyprlandIPC *h, HyprMonitorState *states, int max_states) {
    if (!h) return 0;

    char *mon_raw = hypr_request(h, "j/monitors");
    char *cli_raw = hypr_request(h, "j/clients");
    if (!mon_raw || !cli_raw) { free(mon_raw); free(cli_raw); return 0; }

    struct json_object *j_mons = json_tokener_parse(mon_raw);
    struct json_object *j_clis = json_tokener_parse(cli_raw);
    free(mon_raw);
    free(cli_raw);

    if (!j_mons || !j_clis ||
        !json_object_is_type(j_mons, json_type_array) ||
        !json_object_is_type(j_clis, json_type_array)) {
        if (j_mons) json_object_put(j_mons);
        if (j_clis) json_object_put(j_clis);
        return 0;
    }

    int mon_count = (int)json_object_array_length(j_mons);
    if (mon_count > max_states) mon_count = max_states;
    if (mon_count > MAX_MONITORS) mon_count = MAX_MONITORS;

    int  mon_id[MAX_MONITORS], active_ws[MAX_MONITORS], special_ws[MAX_MONITORS];
    long mx[MAX_MONITORS], my[MAX_MONITORS], lw[MAX_MONITORS], lh[MAX_MONITORS];

    for (int i = 0; i < mon_count; i++) {
        struct json_object *m = json_object_array_get_idx(j_mons, i);
        struct json_object *v = NULL;

        states[i].name[0] = '\0';
        states[i].paused = false;
        if (jget(m, "name", &v))
            snprintf(states[i].name, sizeof(states[i].name), "%s", json_object_get_string(v));

        /* monitor turned off (DPMS) -> nothing to animate */
        if (jget(m, "dpmsStatus", &v) && !jbool(m, "dpmsStatus", true))
            states[i].paused = true;

        mon_id[i]     = jint(m, "id", -1);
        active_ws[i]  = jws(m, "activeWorkspace");
        special_ws[i] = jws(m, "specialWorkspace");

        double scale = jdouble(m, "scale", 1.0);
        if (scale <= 0.0) scale = 1.0;
        int pw = jint(m, "width", 0), ph = jint(m, "height", 0);
        if (jint(m, "transform", 0) & 1) { int t = pw; pw = ph; ph = t; }
        mx[i] = jint(m, "x", 0);
        my[i] = jint(m, "y", 0);
        lw[i] = (long)(pw / scale + 0.5);
        lh[i] = (long)(ph / scale + 0.5);
    }

    size_t cli_count = json_object_array_length(j_clis);
    Rect *rects = (h->mode == PAUSE_COVERED) ? malloc(sizeof(Rect) * (cli_count ? cli_count : 1)) : NULL;

    for (int i = 0; i < mon_count; i++) {
        int  nrect = 0;
        bool hit = false;

        for (size_t c = 0; c < cli_count; c++) {
            struct json_object *cl = json_object_array_get_idx(j_clis, c);
            struct json_object *v = NULL;

            if (!jbool(cl, "mapped", true) || jbool(cl, "hidden", false)) continue;

            int ws_id = jws(cl, "workspace");
            bool pinned = jbool(cl, "pinned", false);
            bool on_this_monitor = jget(cl, "monitor", &v) ? (jint(cl, "monitor", -1) == mon_id[i]) : true;
            bool visible = pinned || ws_id == active_ws[i] ||
                           (special_ws[i] != 0 && ws_id == special_ws[i]);
            if (!on_this_monitor || !visible || (ws_id == 0 && !pinned)) continue;

            bool floating = jbool(cl, "floating", false);
            int  fullscreen = 0;
            if (jget(cl, "fullscreen", &v))
                fullscreen = json_object_is_type(v, json_type_boolean)
                                 ? (json_object_get_boolean(v) ? 1 : 0)
                                 : json_object_get_int(v);

            switch (h->mode) {
            case PAUSE_ANY:        hit = true; break;
            case PAUSE_TILED:      if (!floating || fullscreen) hit = true; break;
            case PAUSE_FULLSCREEN: if (fullscreen) hit = true; break;
            case PAUSE_COVERED:
                if (fullscreen) { hit = true; break; }
                if (rects) {
                    long x = 0, y = 0, w = 0, hh = 0;
                    struct json_object *at, *sz;
                    if (jget(cl, "at", &at) && jget(cl, "size", &sz) &&
                        json_object_array_length(at) >= 2 && json_object_array_length(sz) >= 2) {
                        x  = json_object_get_int(json_object_array_get_idx(at, 0));
                        y  = json_object_get_int(json_object_array_get_idx(at, 1));
                        w  = json_object_get_int(json_object_array_get_idx(sz, 0));
                        hh = json_object_get_int(json_object_array_get_idx(sz, 1));
                    }
                    long x0 = x > mx[i] ? x : mx[i];
                    long y0 = y > my[i] ? y : my[i];
                    long x1 = (x + w) < (mx[i] + lw[i]) ? (x + w) : (mx[i] + lw[i]);
                    long y1 = (y + hh) < (my[i] + lh[i]) ? (y + hh) : (my[i] + lh[i]);
                    if (x1 > x0 && y1 > y0)
                        rects[nrect++] = (Rect){ x0, y0, x1, y1 };
                }
                break;
            default: break;
            }
        }

        if (h->mode == PAUSE_COVERED && !hit && nrect > 0 && lw[i] > 0 && lh[i] > 0) {
            double ratio = (double)union_area(rects, nrect) / ((double)lw[i] * (double)lh[i]);
            hit = ratio >= h->cover_threshold;
        }
        if (hit) states[i].paused = true;
    }

    free(rects);
    json_object_put(j_mons);
    json_object_put(j_clis);
    return mon_count;
}
