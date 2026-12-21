// SPDX-License-Identifier: MIT
#include <assert.h>
#include "../src/frame/compositor.c"

const struct x12_backend_ops *x12_backend;
static struct x12_scanout_event pending;
static int available, credits;
void x12_conn_kill(struct x12_conn *c, const char *why) { (void)why; c->dead = 1; }
static int poll_scanout(struct x12_scanout_event *event) {
    if (!available) return 0;
    *event = pending;
    available = 0;
    return 1;
}
void x12_frame_credit(struct x12_conn *c, uint32_t buffer) {
    (void)c; (void)buffer; ++credits;
}
void x12_output_present(struct x12_conn *owner, int slot, uint64_t token, uint32_t kind, uint64_t ns) {
    (void)owner; (void)slot; (void)token; (void)kind; (void)ns;
}
int main(void) {
    static struct x12_conn owner;
    static const struct x12_backend_ops backend = {.scanout_poll = poll_scanout};
    x12_backend = &backend;
    so_wait[0].used = 1;
    so_wait[0].c = &owner;
    so_wait[0].cookie = 8;
    pending = (struct x12_scanout_event){.cookie = 4, .kind = X12_SCANOUT_REPLACED};
    available = 1;
    x12_comp_scanout_pump();
    assert(so_wait[0].used && credits == 0);
    pending.cookie = 8;
    available = 1;
    x12_comp_scanout_pump();
    assert(!so_wait[0].used && credits == 1);
    struct x12_surface_state surface = {.has_frame = 1, .fence = 999999};
    assert(!acquired(&owner, &surface) && owner.dead);
    return 0;
}
