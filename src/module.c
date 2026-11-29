#include "module.h"
#include "smp.h"

extern void console_puts(const char *text);

int hbos_module_load(hbos_module_t *module) {
    if (!module || !module->name || !module->init) return -1;
    if (module->loaded) return 0;
    if (module->init() < 0) return -1;
    module->loaded = 1;
    console_puts("[MODULE] loaded ");
    console_puts(module->name);
    console_puts(" ");
    console_puts(module->version ? module->version : "unknown");
    console_puts("\n");
    return 0;
}
