/*
 * ipc.c - control socket used by wlvid-ctl.
 *
 * Protocol: the client connects to $XDG_RUNTIME_DIR/wlvid.sock, sends ONE line, the
 * daemon answers with text and closes the connection. Lines (decimal separator is always
 * '.', neither side calls setlocale()):
 *
 *   set <fade|-1> <abs path>    set <abs path>        fade <sec>        fps <N>
 *   mode fill|fit|stretch       pause-mode covered|any|tiled|fullscreen|none
 *   pause | resume | toggle | status | file | quit
 *
 * Replies start with "OK" or "ERR " (wlvid-ctl turns ERR into exit code 1), except `file`
 * which prints the bare path for scripting. Quick manual test:
 *   echo status | socat - UNIX-CONNECT:$XDG_RUNTIME_DIR/wlvid.sock
 *
 * Security: the socket is created with mode 0600 (umask) so only the owner can control
 * the daemon. Clients are served synchronously with a 300 ms read timeout, so a
 * misbehaving client can delay a frame but never hang the wallpaper.
 */
#define _GNU_SOURCE
#include "wlvid.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

struct ControlIPC {
    int  fd;
    char path[sizeof(((struct sockaddr_un *)0)->sun_path)];
    bool verbose;
};

static void default_socket_path(char *out, size_t cap) {
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    if (xdg && *xdg)
        snprintf(out, cap, "%s/wlvid.sock", xdg);
    else
        snprintf(out, cap, "/tmp/wlvid-%u.sock", (unsigned)getuid());
}

ControlIPC *control_create(const char *socket_path, bool verbose) {
    ControlIPC *c = calloc(1, sizeof(*c));
    if (!c) return NULL;
    c->fd = -1;
    c->verbose = verbose;

    if (socket_path && *socket_path) {
        if (strlen(socket_path) >= sizeof(c->path)) {
            fprintf(stderr, "wlvid: socket path too long\n");
            goto fail;
        }
        snprintf(c->path, sizeof(c->path), "%s", socket_path);
    } else {
        default_socket_path(c->path, sizeof(c->path));
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", c->path);

    /* A live daemon already owns the socket? Then refuse instead of stealing it. */
    int probe = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (probe >= 0) {
        if (connect(probe, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
            close(probe);
            fprintf(stderr, "wlvid: another instance is already running (%s).\n"
                            "       use `wlvid-ctl set FILE` or `wlvid-ctl quit`\n", c->path);
            goto fail;
        }
        close(probe);
    }
    unlink(c->path); /* stale socket */

    c->fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (c->fd < 0) goto fail_errno;

    mode_t old = umask(0177); /* socket only for the owner */
    int rc = bind(c->fd, (struct sockaddr *)&addr, sizeof(addr));
    umask(old);
    if (rc < 0 || listen(c->fd, 4) < 0) goto fail_errno;

    if (verbose) fprintf(stderr, "wlvid: control socket %s\n", c->path);
    return c;

fail_errno:
    fprintf(stderr, "wlvid: control socket %s: %s\n", c->path, strerror(errno));
fail:
    if (c->fd >= 0) close(c->fd);
    free(c);
    return NULL;
}

void control_destroy(ControlIPC *c) {
    if (!c) return;
    if (c->fd >= 0) close(c->fd);
    unlink(c->path);
    free(c);
}

int control_get_fd(ControlIPC *c) { return c ? c->fd : -1; }
const char *control_get_path(ControlIPC *c) { return c ? c->path : ""; }

static bool parse_scale(const char *s, ScaleMode *m) {
    if (!strcmp(s, "fill"))    { *m = SCALE_FILL;    return true; }
    if (!strcmp(s, "fit"))     { *m = SCALE_FIT;     return true; }
    if (!strcmp(s, "stretch")) { *m = SCALE_STRETCH; return true; }
    return false;
}

static bool parse_pause(const char *s, PauseMode *m) {
    if (!strcmp(s, "any"))        { *m = PAUSE_ANY;        return true; }
    if (!strcmp(s, "covered"))    { *m = PAUSE_COVERED;    return true; }
    if (!strcmp(s, "tiled"))      { *m = PAUSE_TILED;      return true; }
    if (!strcmp(s, "fullscreen")) { *m = PAUSE_FULLSCREEN; return true; }
    if (!strcmp(s, "none"))       { *m = PAUSE_NONE;       return true; }
    return false;
}

static bool parse_number(const char *s, double *v) {
    char *end = NULL;
    errno = 0;
    double d = strtod(s, &end);
    if (end == s || *end != '\0' || errno || d != d) return false;
    *v = d;
    return true;
}

/* Parses one command line (modified in place). Returns false and fills `err` when the
 * line is invalid; `err` is sent back to the client prefixed with "ERR ". */
static bool parse_request(char *line, ControlRequest *req, char *err, size_t errcap) {
    memset(req, 0, sizeof(*req));
    req->arg_num = -1.0;

    char *arg = strchr(line, ' ');
    if (arg) { *arg++ = '\0'; while (*arg == ' ') arg++; }
    else arg = line + strlen(line);

    if (!strcmp(line, "set")) {
        req->type = CMD_SET;
        /* "set <fade> <path>" (wlvid-ctl) or just "set <path>" */
        char *sp = strchr(arg, ' ');
        if (sp) {
            *sp = '\0';
            double f;
            if (parse_number(arg, &f)) { req->arg_num = f; arg = sp + 1; while (*arg == ' ') arg++; }
            else *sp = ' ';
        }
        if (!*arg) { snprintf(err, errcap, "set: missing path"); return false; }
        if (strlen(arg) >= sizeof(req->arg_str)) { snprintf(err, errcap, "set: path too long"); return false; }
        snprintf(req->arg_str, sizeof(req->arg_str), "%s", arg);
        return true;
    }
    if (!strcmp(line, "fade") || !strcmp(line, "fps")) {
        req->type = line[1] == 'a' ? CMD_FADE : CMD_FPS;
        double v;
        if (!parse_number(arg, &v) || v < 0.0 || v > 1000.0) {
            snprintf(err, errcap, "%s: expected a number >= 0", line);
            return false;
        }
        req->arg_num = v;
        return true;
    }
    if (!strcmp(line, "mode")) {
        req->type = CMD_MODE;
        if (!parse_scale(arg, &req->arg_mode)) { snprintf(err, errcap, "mode: fill|fit|stretch"); return false; }
        return true;
    }
    if (!strcmp(line, "pause-mode")) {
        req->type = CMD_PAUSE_MODE;
        if (!parse_pause(arg, &req->arg_pause)) { snprintf(err, errcap, "pause-mode: any|covered|tiled|fullscreen|none"); return false; }
        return true;
    }
    if (!strcmp(line, "pause"))  { req->type = CMD_PAUSE;  return true; }
    if (!strcmp(line, "resume")) { req->type = CMD_RESUME; return true; }
    if (!strcmp(line, "toggle")) { req->type = CMD_TOGGLE; return true; }
    if (!strcmp(line, "status")) { req->type = CMD_STATUS; return true; }
    if (!strcmp(line, "file"))   { req->type = CMD_FILE;   return true; }
    if (!strcmp(line, "quit"))   { req->type = CMD_QUIT;   return true; }
    snprintf(err, errcap, "unknown command '%s'", line);
    return false;
}

static void handle_client(ControlIPC *c, int cfd, ControlHandler handler, void *userdata) {
    /* A silent client must never stall the wallpaper: wait max 300 ms for a line. */
    char buf[PATH_MAX + 128];
    size_t used = 0;
    for (;;) {
        struct pollfd p = { .fd = cfd, .events = POLLIN };
        int pr = poll(&p, 1, 300);
        if (pr < 0 && errno == EINTR) continue;
        if (pr <= 0) return;
        ssize_t n = read(cfd, buf + used, sizeof(buf) - 1 - used);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        used += (size_t)n;
        buf[used] = '\0';
        if (memchr(buf, '\n', used) || used >= sizeof(buf) - 1) break;
    }
    if (used == 0) return;
    buf[used] = '\0';
    char *nl = strchr(buf, '\n');
    if (nl) *nl = '\0';

    char reply[2048];
    char err[256];
    ControlRequest req;
    if (parse_request(buf, &req, err, sizeof(err))) {
        reply[0] = '\0';
        handler(&req, reply, sizeof(reply), userdata);
        if (!reply[0]) snprintf(reply, sizeof(reply), "OK\n");
    } else {
        snprintf(reply, sizeof(reply), "ERR %s\n", err);
    }

    size_t off = 0, len = strlen(reply);
    while (off < len) {
        ssize_t w = write(cfd, reply + off, len - off);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) break;
        off += (size_t)w;
    }
    (void)c;
}

void control_handle_pending(ControlIPC *c, ControlHandler handler, void *userdata) {
    if (!c || c->fd < 0) return;
    for (;;) {
        int cfd = accept4(c->fd, NULL, NULL, SOCK_CLOEXEC);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            return; /* EAGAIN: no more clients */
        }
        handle_client(c, cfd, handler, userdata);
        close(cfd);
    }
}
