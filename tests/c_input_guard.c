// SPDX-License-Identifier: MIT
#include <assert.h>
#include "../src/input/source_file.c"
const struct x12_backend_ops *x12_backend;
static int count;
void x12_input_push(const struct x12_input_event *event) { (void)event; ++count; }
int x12_input_enum(const char *name, const char *symbol, uint32_t *out) {
    (void)name; (void)symbol; *out = 0; return 0;
}
int main(void) {
    file_src.acc_len = sizeof file_src.acc + 5;
    accept_bytes("\n", 1);
    assert(!file_src.acc_len && !file_src.dropping);
    file_src.acc_len = sizeof file_src.acc;
    const char message[] = "x\nmotion 1 2\n";
    accept_bytes(message, sizeof message - 1);
    assert(!file_src.acc_len && !file_src.dropping && count == 1);
    return 0;
}
