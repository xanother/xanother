// SPDX-License-Identifier: MIT
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "x12_net.h"

int main(void) {
    struct x12_net_addr a;
    assert(!x12_net_parse("tcp:[::1]:8080",&a) && !strcmp(a.host,"::1") && a.port==8080);
    assert(!x12_net_parse("tls:[2001:db8::1]:443",&a) && !strcmp(a.host,"2001:db8::1"));
    assert(x12_net_parse("tls:[::1:443",&a));
    assert(x12_net_parse("tcp:[]:10",&a));
    assert(x12_net_parse("tcp:[bad]:44",&a));
    assert(!x12_net_parse("tcp:localhost:12",&a));
    puts("Network addresses: PASS (IPv6 and hostnames)");
}
