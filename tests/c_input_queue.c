// SPDX-License-Identifier: MIT
// Exercise the real private ring, including wraparound, without a display.
#include <assert.h>
#include <stdio.h>
#include "../src/input/input.c"

int main(void) {
    for (int pass = 0; pass < 24; pass++) {
        struct x12_input_event e;
        x12_input_push(&(struct x12_input_event){.kind=IN_BUTTON,.code=1,.pressed=1});
        for (int i=0; i<10000; i++)
            x12_input_push(&(struct x12_input_event){.kind=IN_MOTION,.x=i});
        x12_input_push(&(struct x12_input_event){.kind=IN_BUTTON,.code=1});
        x12_input_push(&(struct x12_input_event){.kind=IN_MOTION,.x=8});
        assert(pop(&e) && e.kind == IN_BUTTON && e.pressed);
        int x = -1;
        while (pop(&e) && e.kind == IN_MOTION) x = e.x;
        assert(x == 9999 && e.kind == IN_BUTTON && !e.pressed);
        assert(pop(&e) && e.kind == IN_MOTION && e.x == 8);
        assert(!pop(&e));
    }
    for (int i = 0; i < 10000; i++)
        x12_input_push(&(struct x12_input_event){
            .kind = IN_MOTION, .x = 1919, .relative = 1, .dx = 64, .dy = -128
        });
    int64_t dx = 0, dy = 0;
    struct x12_input_event e;
    while (pop(&e)) {
        assert(e.x == 1919 && e.relative);
        dx += e.dx;
        dy += e.dy;
    }
    assert(dx == 640000 && dy == -1280000);
    puts("Input queue: PASS (motion bursts, release, wraparound and raw deltas at output edge)");
}
