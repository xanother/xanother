// SPDX-License-Identifier: MIT
#include <assert.h>
#include <string.h>
#include "../src/data/selection.c"
static int event_count, fail_event;
static const char *names[4];
static x12_iface_desc dummy;
const x12_iface_desc *x12_iface_find(const char *name) { (void)name; return &dummy; }
int x12_conn_event(struct x12_conn *c, const x12_iface_desc *iface, const char *event,
                   uint32_t object, const x12_arg *args, size_t nargs) {
    (void)iface; (void)object; (void)args; (void)nargs;
    if (fail_event) { c->dead = 1; return -1; }
    assert(event_count < 4);
    names[event_count++] = event;
    return 0;
}
int main(void) {
    static struct x12_conn clients[2];
    clients[0].fd = -1;
    clients[1].fd = 5;
    clients[1].parked = 1;
    clients[1].data_device_id = 7;
    clients[1].objects.slots[11].kind = OBJ_DATA_OFFER;
    x12_selection_init(clients, 2);
    struct x12_selection_change change;
    x12_selection_claim(0, &clients[0], 3, &change);
    x12_selection_after_change(&change, 0, &clients[0], 3);
    assert(event_count == 0 && clients[1].objects.slots[11].kind == OBJ_DATA_OFFER);
    clients[1].parked = 0;
    x12_selection_resync(&clients[1]);
    assert(event_count == 3 && !strcmp(names[0], "finished") &&
           !strcmp(names[1], "selection") && !strcmp(names[2], "primary"));
    assert(clients[1].objects.slots[11].kind == OBJ_FREE);
    clients[1].objects.slots[12].kind = OBJ_DATA_OFFER;
    clients[1].objects.slots[13].kind = OBJ_DATA_OFFER;
    fail_event = 1;
    x12_selection_resync(&clients[1]);
    assert(clients[1].objects.slots[12].kind == OBJ_FREE);
    assert(clients[1].objects.slots[13].kind == OBJ_FREE);
    return 0;
}
