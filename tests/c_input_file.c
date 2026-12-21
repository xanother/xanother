// SPDX-License-Identifier: MIT
#include "source.h"
#include "input.h"
#include "backend.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

const struct x12_backend_ops *x12_backend;
static unsigned count;
static unsigned motion_count;
void x12_input_push(const struct x12_input_event *event) {
    if (event->kind == IN_MOTION) ++motion_count;
    ++count;
}
int x12_input_enum(const char *ename, const char *symbol, uint32_t *out) {
    (void)ename; (void)symbol; *out = 0; return 0;
}
static void pump(void) {
    struct pollfd p;
    int n = x12_input_file_fill(&p, 1);
    if (n && poll(&p, n, 0) > 0) x12_input_file_pump(&p, n);
}
int main(void) {
    char path[] = "/tmp/x12-input-file-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0);
    assert(write(fd, "motion 1 2\n", 11) == 11);
    close(fd);
    assert(x12_input_file_open(path) == 0);
    for (int i = 0; i < 5; i++) pump();
    assert(count == 1); // EOF must not rewind and replay a regular file.
    assert(x12_input_file_fill(&(struct pollfd){0}, 1) == 0);
    fd = open(path, O_WRONLY | O_TRUNC);
    assert(fd >= 0);
    assert(write(fd, "motion 5 6", 10) == 10);
    close(fd);
    assert(x12_input_file_open(path) == 0);
    for (int i = 0; i < 5; i++) pump();
    assert(count == 2); // Last line of a regular file can omit its newline.
    assert(motion_count == 2);
    fd = open(path, O_WRONLY | O_TRUNC);
    assert(fd >= 0);
    const char commands[] = "button 1 typo\nbutton -1 press\nbutton 4 press\nkey -1 press\nkey 42 typo\naxis diagonal 5\nbutton 1 press\nbutton 1 release\nkey 42 press\naxis vertical 1\n";
    assert(write(fd, commands, sizeof commands - 1) == sizeof commands - 1);
    close(fd);
    assert(x12_input_file_open(path) == 0);
    for (int i = 0; i < 5; i++) pump();
    assert(count == 6); // Invalid states, codes and axes must not emit events.
    fd = open(path, O_WRONLY | O_TRUNC);
    assert(fd >= 0);
    char oversized[5000]; memset(oversized, 'x', sizeof oversized);
    assert(write(fd, oversized, sizeof oversized) == sizeof oversized);
    assert(write(fd, "\nmotion 7 8\n", 12) == 12);
    close(fd);
    assert(x12_input_file_open(path) == 0);
    for (int i = 0; i < 5; i++) pump();
    assert(count == 7); // Discard the long line, then accept the next one.
    unlink(path);

    // FIFO writers can still disconnect and reconnect.
    assert(mkfifo(path, 0600) == 0);
    assert(x12_input_file_open(path) == 0);
    for (int i = 0; i < 2; i++) {
        fd = open(path, O_WRONLY | O_NONBLOCK);
        assert(fd >= 0);
        assert(write(fd, "motion 3 4\n", 11) == 11);
        close(fd);
        pump();
        assert(count == (unsigned)i + 8);
    }
    unlink(path);
    puts("input files and FIFO reconnect: PASS");
    return 0;
}
