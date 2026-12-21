// Copyright (c) lezginskiy <xanother-x12@proton.me>
// SPDX-License-Identifier: MIT
// Copyright (c) fluent1s (akemi) <m1st1kad3ad1y@gmail.com>

#include "source.h"

#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <string.h>
#include <unistd.h>

#include "backend.h"
#include "input.h"

// every module variable lives in one struct: the day this source needs
// a context pointer or a test drives two instances, moving `struct
// file_src` behind the api is a mechanical change instead of a hunt
// through loose globals
struct file_src {
    int fd;
    int regular;
    char path[256];
    // a read may split lines anywhere, the tail waits here for the rest
    char acc[4096];
    int dropping;
    size_t acc_len;
};

static struct file_src file_src = { .fd = -1, .path = "", .acc = "",
                                    .acc_len = 0 };

int x12_input_file_open(const char *path) {
    if (strlen(path) >= sizeof file_src.path) {
        return -1;
    }
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    struct stat st;
    if (fd < 0) return -1;
    if (fstat(fd, &st) != 0) {
        close(fd);
        return -1;
    }
    if (!S_ISREG(st.st_mode) && !S_ISFIFO(st.st_mode)) {
        close(fd);
        return -1;
    }
    if (file_src.fd >= 0) close(file_src.fd);
    strcpy(file_src.path, path);
    file_src.fd = fd;
    file_src.regular = S_ISREG(st.st_mode);
    file_src.acc_len = 0;
    file_src.dropping = 0;
    return 0;
}

int x12_input_file_fill(struct pollfd *pfds, int max) {
    if (file_src.fd < 0 || max < 1) {
        return 0;
    }
    pfds[0].fd = file_src.fd;
    pfds[0].events = POLLIN;
    pfds[0].revents = 0;
    return 1;
}

static void push_line(char *line) {
    int a = 0, b = 0;
    char w1[16], w2[16];
    struct x12_input_event e;
    memset(&e, 0, sizeof e);
    if (sscanf(line, "motion %d %d", &a, &b) == 2) {
        e.kind = IN_MOTION;
        e.x = a;
        e.y = b;
    } else if (sscanf(line, "button %d %15s", &a, w1) == 2) {
        if (a < 1 || a > 3 || (strcmp(w1, "press") != 0 && strcmp(w1, "release") != 0))
            return;
        e.kind = IN_BUTTON;
        e.code = (uint32_t)a;
        e.pressed = strcmp(w1, "press") == 0;
    } else if (sscanf(line, "key %d %15s", &a, w1) == 2) {
        if (a < 0 || (strcmp(w1, "press") != 0 && strcmp(w1, "release") != 0))
            return;
        e.kind = IN_KEY;
        e.code = (uint32_t)a;
        e.pressed = strcmp(w1, "press") == 0;
    } else if (sscanf(line, "axis %15s %d", w2, &a) == 2) {
        if (strcmp(w2, "horizontal") != 0 && strcmp(w2, "vertical") != 0)
            return;
        uint32_t axis = 0;
        const char *name = strcmp(w2, "horizontal") == 0
                               ? "horizontal-scroll"
                               : "vertical-scroll";
        if (x12_input_enum("axis_kind", name, &axis) != 0) {
            return;
        }
        e.kind = IN_AXIS;
        e.axis = axis;
        e.value = a;
    } else {
        // not an input line: the backend test bench gets its shot
        // (resize, heads, head up and down), one wrong line must not
        // poison the rest of the stream either way
        if (x12_backend->host_command) {
            x12_backend->host_command(line);
        }
        return;
    }
    x12_input_push(&e);
}

static void accept_bytes(const char *buf, size_t count) {
    for (size_t i=0; i<count; i++) {
        if (buf[i]=='\n') {
            if (file_src.acc_len >= sizeof file_src.acc) {
                fprintf(stderr,"x12-server: invalid input line length, dropping\n");
            } else {
                file_src.acc[file_src.acc_len]=0;
                if (!file_src.dropping && file_src.acc_len && file_src.acc[0]!='#')
                    push_line(file_src.acc);
            }
            file_src.acc_len=0;
            file_src.dropping=0;
        } else if (!file_src.dropping) {
            if (!buf[i] || file_src.acc_len >= sizeof file_src.acc-1) {
                fprintf(stderr,"x12-server: invalid or oversized input line, dropping\n");
                file_src.dropping=1;
                file_src.acc_len=0;
            } else file_src.acc[file_src.acc_len++]=buf[i];
        }
    }
}

void x12_input_file_pump(const struct pollfd *pfds, int count) {
    for (int i=0; i<count; i++) {
        if (pfds[i].fd!=file_src.fd || !(pfds[i].revents & (POLLIN|POLLHUP))) continue;
        char buf[4096];
        // Bound this source to 64 KiB per turn so a busy writer cannot
        // starve other clients; remaining bytes are picked up next turn.
        for (int batch=0; batch<16; batch++) {
            ssize_t n=read(file_src.fd,buf,sizeof buf);
            if (n>0) {
                accept_bytes(buf,(size_t)n);
                continue;
            }
            if (!n) {
                // A finite input script runs once. Only a FIFO reopens for another writer.
                if (file_src.regular && file_src.acc_len && !file_src.dropping) {
                    file_src.acc[file_src.acc_len] = 0;
                    if (file_src.acc[0] != '#') push_line(file_src.acc);
                }
                close(file_src.fd);
                file_src.fd = file_src.regular ? -1 :
                    open(file_src.path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
                file_src.acc_len=0;
                file_src.dropping=0;
            }
            break;
        }
    }
}
