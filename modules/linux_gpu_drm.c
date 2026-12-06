/**
 * @file    linux_gpu_drm.c
 * @brief   Linux DRM/VirGL 适配驱动模块（可编译为直接加载的 .so 或 .hko 模块）
 */
#include "module.h"
#include "gpu.h"
#include "graphics/drm/drm.h"
#include "drivers/virtio_gpu.h"

extern void printk(const char *text);
extern void *memcpy(void *dst, const void *src, size_t n);

static int g_drm_drv_active = 0;

static void drm_mod_flush(gpu_device_t *dev) {
    if (!dev || !dev->fb_addr) return;
    if (virtio_gpu_is_ready()) {
        (void)virtio_gpu_flush_2d(1U, 0, 0, (uint32_t)dev->fb_width, (uint32_t)dev->fb_height);
    }
}

static int drm_mod_probe(gpu_device_t *dev) {
    (void)dev;
    printk("[LINUX-GPU-DRM] probing DRM/KMS & VirGL capability...\n");
    if (virtio_gpu_has_virgl()) {
        printk("[LINUX-GPU-DRM] VirGL 3D hardware acceleration active\n");
    } else if (drm_card_ready()) {
        printk("[LINUX-GPU-DRM] /dev/dri/card0 KMS passthrough active\n");
    }
    return 0;
}

static gpu_driver_ops_t g_linux_drm_ops = {
    .name = "linux-gpu-drm",
    .desc = "Linux-adapted DRM/KMS + VirGL 3D GPU Driver",
    .capabilities = GPU_CAP_2D_ACCEL | GPU_CAP_3D_ACCEL | GPU_CAP_DOUBLE_BUF,
    .ops = {
        .init = NULL,
        .fill_rect = NULL,
        .copy_rect = NULL,
        .bitblt = NULL,
        .flush = drm_mod_flush,
    },
    .probe = drm_mod_probe,
};

static int linux_gpu_drm_init(void) {
    if (virtio_gpu_has_virgl()) g_linux_drm_ops.capabilities |= GPU_CAP_3D_ACCEL;
    if (gpu_register_driver(&g_linux_drm_ops) != 0) {
        printk("[LINUX-GPU-DRM] gpu_register_driver failed\n");
        return -1;
    }
    g_drm_drv_active = 1;
    printk("[LINUX-GPU-DRM] registered driver module (.so/.hko)\n");
    return 0;
}

static void linux_gpu_drm_exit(void) {
    if (g_drm_drv_active) {
        (void)gpu_unregister_driver("linux-gpu-drm");
        g_drm_drv_active = 0;
    }
    printk("[LINUX-GPU-DRM] unloaded\n");
}

hbos_module_t hkernel_module_desc = {
    .name = "linux-gpu-drm",
    .version = "6.12.0-hbos",
    .init = linux_gpu_drm_init,
    .loaded = 0,
    .author = "HBOS/Linux-ABI",
    .abi_version = HKERNEL_ABI_VERSION,
    .unload = linux_gpu_drm_exit,
    .size_bytes = 0,
};
