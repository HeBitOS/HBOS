#define _GNU_SOURCE
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "module.h"
#include "smp.h"
#include "vfs.h"
#include "pci.h"
#include "smbios.h"
#include "gpu.h"
#include "graphics/drm/drm.h"
#include "graphics/graphics.h"
#include "drivers/virtio_gpu.h"

void spinlock_acquire(spinlock_t *lock) { if (lock) lock->lock = 1; }
void spinlock_release(spinlock_t *lock) { if (lock) lock->lock = 0; }

static int g_console_hits = 0;
static int g_init_seen = 0;
static int g_unload_seen = 0;
static int g_gpu_reg_hits = 0;
static int g_gpu_unreg_hits = 0;

void console_puts(const char *text) {
    if (!text) return;
    g_console_hits++;
    if (strstr(text, "hkernel_sample initialized")) g_init_seen = 1;
    if (strstr(text, "hkernel_sample unloaded")) g_unload_seen = 1;
}

int gpu_register_driver(const gpu_driver_ops_t *drv) {
    if (!drv) return -1;
    g_gpu_reg_hits++;
    return 0;
}
int gpu_unregister_driver(const char *name) {
    if (!name) return -1;
    g_gpu_unreg_hits++;
    return 0;
}
gpu_device_t *gpu_primary(void) { return NULL; }
const char *gpu_active_driver_name(void) { return "test-gpu"; }
int drm_card_ready(void) { return 1; }
void drm_card_status(drm_card_status_t *out) { if (out) memset(out, 0, sizeof(*out)); }
int virtio_gpu_is_ready(void) { return 1; }
int virtio_gpu_has_virgl(void) { return 1; }
int virtio_gpu_flush_2d(uint32_t res_id, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    (void)res_id; (void)x; (void)y; (void)w; (void)h; return 0;
}
int virtio_gpu_submit_3d(uint32_t ctx_id, const void *cmd_buf, uint32_t cmd_size) {
    (void)ctx_id; (void)cmd_buf; (void)cmd_size; return 0;
}
int fb_get_info(fb_info_t *info) { if (info) memset(info, 0, sizeof(*info)); return 0; }

void *kmalloc(size_t size) { return calloc(1, size ? size : 1); }
void kfree(void *ptr) { free(ptr); }

uint64_t pmm_alloc_blocks(size_t count) {
    void *p = mmap(NULL, count * 4096ULL, PROT_READ | PROT_WRITE | PROT_EXEC,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return (p == MAP_FAILED) ? 0 : (uint64_t)(uintptr_t)p;
}

void pmm_free_blocks(uint64_t phys_base, size_t count) {
    if (phys_base && count)
        munmap((void *)(uintptr_t)phys_base, count * 4096ULL);
}

vfs_node_t *vfs_lookup(const char *path) { (void)path; return NULL; }
int vfs_read(vfs_node_t *node, uint32_t offset, void *buf, uint32_t count) {
    (void)node; (void)offset; (void)buf; (void)count; return -1;
}
int evdev_inject_key(uint32_t dev, uint16_t code, int32_t value) {
    (void)dev; (void)code; (void)value; return 0;
}
int evdev_inject_rel(uint32_t dev, uint16_t code, int32_t value) {
    (void)dev; (void)code; (void)value; return 0;
}
int evdev_inject_btn(uint32_t dev, uint16_t btn, int32_t value) {
    (void)dev; (void)btn; (void)value; return 0;
}
void pci_enumerate_all(pci_enumerate_cb_t cb, void *ctx) { (void)cb; (void)ctx; }
uint16_t pci_read16(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset) {
    (void)bus; (void)slot; (void)func; (void)offset; return 0xFFFF;
}
uint8_t pci_read8(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset) {
    (void)bus; (void)slot; (void)func; (void)offset; return 0xFF;
}
const smbios_info_t *smbios_get(void) {
    static smbios_info_t info;
    return &info;
}

int main(int argc, char **argv) {
    const char *path = (argc > 1) ? argv[1] : "build/modules/hkernel_sample.hko";
    FILE *fp = fopen(path, "rb");
    assert(fp != NULL);
    assert(fseek(fp, 0, SEEK_END) == 0);
    long sz = ftell(fp);
    assert(sz > 0);
    rewind(fp);
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    assert(buf != NULL);
    assert(fread(buf, 1, (size_t)sz, fp) == (size_t)sz);
    fclose(fp);

    assert(hkernel_load_elf(buf, (size_t)sz, "hkernel_sample") == 0);
    free(buf);
    assert(g_init_seen == 1);

    char proc_buf[1024];
    size_t plen = hkernel_format_proc_modules(proc_buf, sizeof(proc_buf));
    assert(plen > 0);
    assert(strstr(proc_buf, "hkernel_sample ") != NULL);

    assert(hkernel_module_unload("hkernel_sample") == 0);
    assert(g_unload_seen == 1);

    memset(proc_buf, 0, sizeof(proc_buf));
    hkernel_format_proc_modules(proc_buf, sizeof(proc_buf));
    assert(strstr(proc_buf, "hkernel_sample ") == NULL);

    /* 直接加载 .so (ET_DYN) Linux GPU 驱动模块 */
    for (int a = 2; a < argc; a++) {
        FILE *sfp = fopen(argv[a], "rb");
        assert(sfp != NULL);
        assert(fseek(sfp, 0, SEEK_END) == 0);
        long ssz = ftell(sfp);
        assert(ssz > 0);
        rewind(sfp);
        uint8_t *sbuf = (uint8_t *)malloc((size_t)ssz);
        assert(sbuf != NULL);
        assert(fread(sbuf, 1, (size_t)ssz, sfp) == (size_t)ssz);
        fclose(sfp);

        assert(hkernel_load_elf(sbuf, (size_t)ssz, argv[a]) == 0);
        free(sbuf);
    }
    if (argc > 2) {
        assert(g_gpu_reg_hits >= argc - 2);
        memset(proc_buf, 0, sizeof(proc_buf));
        hkernel_format_proc_modules(proc_buf, sizeof(proc_buf));
        assert(strstr(proc_buf, "linux_gpu_drm ") != NULL ||
               strstr(proc_buf, "linux-gpu-drm ") != NULL);
        assert(hkernel_module_unload("linux-gpu-drm") == 0);
        if (argc > 3) assert(hkernel_module_unload("linux-gpu-virtio") == 0);
        assert(g_gpu_unreg_hits >= argc - 2);
    }

    printf("hkernel_elf_test PASS (hits=%d, gpu_so_reg=%d)\n",
           g_console_hits, g_gpu_reg_hits);
    return 0;
}
