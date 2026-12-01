/*
 * wlvid-ctl - tiny client for the wlvid control socket (protocol: see ipc.c).
 * It deliberately has no dependencies beyond libc. `set` resolves the path with
 * realpath() HERE, because the daemon's working directory differs from the caller's.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static void print_usage(const char *prog) {
    printf(
        "Usage: %s [-s <socket>] <command> [args]\n\n"
        "Commands:\n"
        "  set <path> [--fade <sec>]             Switch wallpaper (default fade from daemon)\n"
        "  pause | resume | toggle               Manual pause control\n"
        "  mode <fill|fit|stretch>               Change scaling mode\n"
        "  pause-mode <covered|any|tiled|fullscreen|none>\n"
        "                                        Change Hyprland auto-pause mode\n"
        "  fps <N>                               Cap max FPS (0 = native)\n"
        "  fade <sec>                            Default crossfade duration\n"
        "  status                                Print current daemon state\n"
        "  file                                  Print the path of the current wallpaper\n"
        "  quit                                  Stop wlvid daemon\n",
        prog);
}

static int send_command(const char *sock_path, const char *cmd) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        perror("wlvid-ctl: socket");
        return 1;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        fprintf(stderr, "wlvid-ctl: cannot connect to %s (%s). Is wlvid running?\n",
                sock_path, strerror(errno));
        close(fd);
        return 1;
    }

    size_t len = strlen(cmd);
    if (write(fd, cmd, len) != (ssize_t)len) {
        perror("wlvid-ctl: write");
        close(fd);
        return 1;
    }

    /* read until the daemon closes the connection (reply may exceed one read) */
    char reply[4096];
    size_t used = 0;
    for (;;) {
        ssize_t n = read(fd, reply + used, sizeof(reply) - 1 - used);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        used += (size_t)n;
        if (used >= sizeof(reply) - 1) break;
    }
    close(fd);

    if (used == 0) {
        fprintf(stderr, "wlvid-ctl: no response from daemon\n");
        return 1;
    }
    reply[used] = '\0';

    if (strncmp(reply, "ERR", 3) == 0) {
        fputs(reply, stderr);
        return 1;
    }
    fputs(reply, stdout);
    return 0;
}

int main(int argc, char **argv) {
    char sock_path[256] = {0};
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    if (xdg && *xdg)
        snprintf(sock_path, sizeof(sock_path), "%s/wlvid.sock", xdg);
    else
        snprintf(sock_path, sizeof(sock_path), "/tmp/wlvid-%u.sock", (unsigned)getuid());

    int i = 1;
    while (i < argc) {
        if ((strcmp(argv[i], "-s") == 0 || strcmp(argv[i], "--socket") == 0) && i + 1 < argc) {
            snprintf(sock_path, sizeof(sock_path), "%s", argv[i + 1]);
            i += 2;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        } else {
            break;
        }
    }

    if (i >= argc) {
        print_usage(argv[0]);
        return 1;
    }

    const char *sub = argv[i++];
    char cmd[PATH_MAX + 128];

    if (strcmp(sub, "set") == 0) {
        const char *path = NULL;
        double fade = -1.0;

        while (i < argc) {
            if ((strcmp(argv[i], "--fade") == 0 || strcmp(argv[i], "-F") == 0) && i + 1 < argc) {
                fade = atof(argv[i + 1]);
                i += 2;
            } else if (!path) {
                path = argv[i++];
            } else {
                fprintf(stderr, "wlvid-ctl: unexpected argument: %s\n", argv[i]);
                return 1;
            }
        }
        if (!path) {
            fprintf(stderr, "wlvid-ctl: 'set' requires a media file path\n");
            return 1;
        }

        char resolved[PATH_MAX];
        if (!realpath(path, resolved)) {
            fprintf(stderr, "wlvid-ctl: cannot access '%s': %s\n", path, strerror(errno));
            return 1;
        }
        snprintf(cmd, sizeof(cmd), "set %.3f %s\n", fade, resolved);
    } else if (strcmp(sub, "pause") == 0 || strcmp(sub, "resume") == 0 ||
               strcmp(sub, "toggle") == 0 || strcmp(sub, "status") == 0 || strcmp(sub, "file") == 0 ||
               strcmp(sub, "quit") == 0) {
        snprintf(cmd, sizeof(cmd), "%s\n", sub);
    } else if ((strcmp(sub, "mode") == 0 || strcmp(sub, "pause-mode") == 0 ||
                strcmp(sub, "fps") == 0 || strcmp(sub, "fade") == 0) && i < argc) {
        snprintf(cmd, sizeof(cmd), "%s %s\n", sub, argv[i]);
    } else {
        print_usage(argv[0]);
        return 1;
    }

    return send_command(sock_path, cmd);
}
