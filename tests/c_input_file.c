// SPDX-License-Identifier: MIT
#include <assert.h>
#include "../src/input/source_file.c"

const struct x12_backend_ops *x12_backend;
static int motions;
void x12_input_push(const struct x12_input_event *e) {
    assert(e->kind==IN_MOTION && e->x==12 && e->y==34);
    motions++;
}
int x12_input_enum(const char *a,const char *b,uint32_t *out) {
    (void)a; (void)b; (void)out;
    return -1;
}

int main(void) {
    char long_line[4096];
    memset(long_line,'x',sizeof long_line);
    accept_bytes(long_line,sizeof long_line);
    assert(file_src.dropping);
    const char rest[]="motion 0 0\nmotion 12 34\n";
    accept_bytes(rest,sizeof rest-1);
    assert(motions==1 && !file_src.dropping);
    int fds[2];
    assert(!pipe(fds));
    file_src.fd=fds[0];
    struct pollfd pollfd={.fd=fds[0],.revents=POLLIN|POLLHUP};
    assert(write(fds[1],"motion 12 34\n",13)==13);
    close(fds[1]);
    x12_input_file_pump(&pollfd,1);
    assert(motions==2);
    puts("File input: PASS (overlong line and data before hangup)");
}
