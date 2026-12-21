// SPDX-License-Identifier: MIT
#include <assert.h>
#include "../src/input/input.c"
int main(void) {
    ev_serial = UINT32_MAX;
    assert(next_input_serial() == UINT32_MAX);
    assert(next_input_serial() == 1);
    assert(next_input_serial() == 2);
    return 0;
}
