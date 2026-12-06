#include "module.h"

extern void console_puts(const char *text);

static int sample_init(void) {
    console_puts("[SAMPLE_HKO] hkernel_sample initialized\n");
    return 0;
}

static void sample_exit(void) {
    console_puts("[SAMPLE_HKO] hkernel_sample unloaded\n");
}

hbos_module_t hkernel_module_desc = {
    .name = "hkernel_sample",
    .version = "1.0.0",
    .init = sample_init,
    .loaded = 0,
    .author = "HBOS",
    .abi_version = HKERNEL_ABI_VERSION,
    .unload = sample_exit,
    .size_bytes = 0,
};
