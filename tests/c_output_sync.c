// SPDX-License-Identifier: MIT
#include <assert.h>
#include <string.h>
#define main x12_server_entry_for_test
#include "../src/server/main.c"
#undef main
static int queued, kind, info_available, drops, removes, sets, refreshes, announces;
static int fake_poll(struct x12_output_event *event) {
    if (!queued) return 0;
    queued = 0; event->out = 0; event->kind = kind; return 1;
}
static int fake_info(int out, struct x12_out_info *info) {
    (void)out;
    if (!info_available) return 0;
    memset(info, 0, sizeof *info); info->name = "test"; info->width = 100; info->height = 80;
    return 1;
}
static void fake_size(uint32_t *w, uint32_t *h) { *w = *h = 0; }
void x12_output_drop(int slot) { (void)slot; ++drops; }
void x12_output_removed(int slot) { (void)slot; ++removes; }
int x12_output_describe(int slot, struct x12_output_desc *d) { (void)slot; (void)d; return 0; }
void x12_output_set(int slot, const struct x12_output_desc *d) { (void)slot; (void)d; ++sets; }
void x12_output_refresh(int slot) { (void)slot; ++refreshes; }
int x12_announce_output(struct x12_conn *c, uint32_t instance) { (void)c; (void)instance; ++announces; return 0; }
void x12_comp_set_size(uint32_t w, uint32_t h) { (void)w; (void)h; }
void x12_windows_set_output(uint32_t w, uint32_t h) { (void)w; (void)h; }
void x12_comp_full_damage(void) {}
int main(void) {
    struct x12_backend_ops backend = {.output_poll = fake_poll, .output_info = fake_info, .get_size = fake_size};
    struct x12_conn conn = {.fd = 3};
    x12_backend = &backend;
    queued = 1; kind = X12_OUTPUT_ADDED;
    sync_outputs(&conn, 1);
    assert(!sets && !refreshes && !announces && !drops && !removes);
    queued = 1; kind = X12_OUTPUT_REMOVED;
    sync_outputs(&conn, 1);
    assert(drops == 1 && removes == 1 && !refreshes && !announces);
    queued = 1; kind = X12_OUTPUT_ADDED; info_available = 1;
    sync_outputs(&conn, 1);
    assert(sets == 1 && refreshes == 1 && announces == 1 && drops == 1 && removes == 1);
    return 0;
}
