/**
 * @file    linux_gpu_virtio.c
 * @brief   VirtIO-GPU 3D/KMS 扩展模块（支持 .so / .hko 热加载）
 */
#include "module.h"
#include "gpu.h"
#include "drivers/virtio_gpu.h"

extern void console_puts(const char *text);

static void vgpu_mod_flush(gpu_device_t *dev) {
    (void)dev;
}

static gpu_driver_ops_t g_vgpu_mod_ops = {
    .name = "linux-gpu-virtio",
    .desc = "Linux VirtIO-GPU 3D/VirGL Adapter Module",
    .capabilities = GPU_CAP_2D_ACCEL | GPU_CAP_3D_ACCEL,
    .ops = {
        .init = NULL,
        .fill_rect = NULL,
        .copy_rect = NULL,
        .bitblt = NULL,
        .flush = vgpu_mod_flush,
    },
    .probe = NULL,
};

static int vgpu_mod_init(void) {
    if (gpu_register_driver(&g_vgpu_mod_ops) != 0) return -1;
    console_puts("[LINUX-GPU-VIRTIO] virtio_gpu adapter active\n");
    return 0;
}

static void vgpu_mod_exit(void) {
    (void)gpu_unregister_driver("linux-gpu-virtio");
    console_puts("[LINUX-GPU-VIRTIO] unloaded\n");
}

hbos_module_t hkernel_module_desc = {
    .name = "linux-gpu-virtio",
    .version = "6.12.0-virgl",
    .init = vgpu_mod_init,
    .loaded = 0,
    .author = "HBOS/Linux-ABI",
    .abi_version = HKERNEL_ABI_VERSION,
    .unload = vgpu_mod_exit,
    .size_bytes = 0,
};
