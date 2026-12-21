// SPDX-License-Identifier: MIT
#include <assert.h>
#include "../src/backend/seat.c"
static int master, can_acquire, pauses, resumes;
int __wrap_drmIsMaster(int fd) { (void)fd; return master; }
int __wrap_drmSetMaster(int fd) { (void)fd; if (!can_acquire) return -1; master = 1; return 0; }
int __wrap_drmDropMaster(int fd) { (void)fd; master = 0; return 0; }
static void paused(void *data) { (void)data; ++pauses; }
static void resumed(void *data, int fd) { (void)data; assert(fd == 10); ++resumes; }
int main(void) {
    const struct x12_seat_ops ops = { .on_pause = paused, .on_resume = resumed };
    struct x12_seat s = { .ops = &ops, .fd = 10, .own_fd = 1 };
    master = 1;
    seat_do_resume(&s);
    assert(!pauses && !resumes && !s.paused);
    master = 0;
    seat_do_resume(&s);
    assert(pauses == 1 && resumes == 0 && s.paused);
    can_acquire = 1;
    seat_do_resume(&s);
    assert(pauses == 1 && resumes == 1 && !s.paused && master);
    s.own_fd = 0;
    s.managed = 1;
    s.got_master = 0;
    master = 0;
    seat_do_resume(&s);
    assert(pauses == 2 && resumes == 1 && s.paused);
    master = 1;
    seat_do_resume(&s);
    assert(pauses == 2 && resumes == 2 && !s.paused);
    return 0;
}
