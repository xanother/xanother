// SPDX-License-Identifier: MIT
#ifndef X12_OUTPUT_CONTROL_H
#define X12_OUTPUT_CONTROL_H

#include <stdint.h>

// Messages on the private socketpair inherited by the server and bridge.
#define X12_MONITOR_LIMIT 8192u
#define X12_MONITOR_MODES 128

struct x12_monitor_mode {
    uint32_t width, height, refresh_millihz;
};

enum x12_monitor_command {
    X12_MONITOR_LIST = 1,
    X12_MONITOR_CONFIGURE
};

struct x12_monitor_request {
    uint32_t serial, command, output;
    int32_t x, y;
    struct x12_monitor_mode mode;
};

struct x12_monitor_reply {
    uint32_t serial;
    int32_t ok;
    uint32_t count;
    struct x12_monitor_mode modes[X12_MONITOR_MODES];
};

#endif
