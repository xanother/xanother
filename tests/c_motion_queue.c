// SPDX-License-Identifier: MIT
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "conn.h"

static struct x12_conn c, ref;
int main(void) {
    const x12_iface_desc *p = x12_iface_find("x12_pointer");
    x12_arg m[3] = {{.u64=4},{.i64=0},{.i64=256}};
    for (int i=0; i<100000; ++i) {
        m[1].i64 = i;
        assert(!x12_conn_event_ts(&c,p,"motion",8,m,3,i+1));
    }
    assert(!x12_conn_event_ts(&ref,p,"motion",8,m,3,100000));
    assert(c.out_len == 32 && !memcmp(c.out,ref.out,32));
    m[0].u64 = 5;
    assert(!x12_conn_event(&c,p,"motion",8,m,3));
    assert(!x12_conn_event(&c,p,"motion",9,m,3));
    assert(c.out_len == 96);
    x12_arg leave[2] = {{.u64=1},{.u64=5}};
    assert(!x12_conn_event(&c,p,"leave",9,leave,2));
    size_t n = c.out_len;
    assert(!x12_conn_event(&c,p,"motion",9,m,3));
    assert(c.out_len == n+32);
    puts("PASS: 100000 motions, latest coordinates and timestamp, object/surface/leave barriers");
}
