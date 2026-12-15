// SPDX-License-Identifier: MIT
#ifndef X12_ESCAPE_H
#define X12_ESCAPE_H
#include <linux/input-event-codes.h>
struct x12_escape { unsigned modifiers; };
static inline int x12_escape_key(struct x12_escape *c, unsigned code, int down) {
    unsigned bit;
    switch (code) {
        case KEY_LEFTCTRL: bit = 1; break;
        case KEY_RIGHTCTRL: bit = 2; break;
        case KEY_LEFTALT: bit = 4; break;
        case KEY_RIGHTALT: bit = 8; break;
        case KEY_LEFTSHIFT: bit = 16; break;
        case KEY_RIGHTSHIFT: bit = 32; break;
        case KEY_BACKSPACE:
            return down && (c->modifiers & 3) && (c->modifiers & 12) && (c->modifiers & 48);
        default: return 0;
    }
    if (down) c->modifiers |= bit;
    else c->modifiers &= ~bit;
    return 0;
}
#endif
