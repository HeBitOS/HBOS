#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../../src/drivers/virtio_gpu.h"
#include "../../src/graphics/drm/drm_uapi.h"

int main(void) {
    /* 1. Verify VirtIO-GPU 1.2 protocol struct sizes (packed ABI) */
    assert(sizeof(virtio_gpu_ctrl_hdr_t) == 24);
    assert(sizeof(virtio_gpu_rect_t) == 16);
    assert(sizeof(virtio_gpu_display_one_t) == 24);
    assert(sizeof(virtio_gpu_resp_display_info_t) == 24 + 16 * 24);
    assert(sizeof(virtio_gpu_resource_create_2d_t) == 40);
    assert(sizeof(virtio_gpu_resource_attach_backing_t) == 32);
    assert(sizeof(virtio_gpu_mem_entry_t) == 16);
    assert(sizeof(virtio_gpu_set_scanout_t) == 48);
    assert(sizeof(virtio_gpu_transfer_to_host_2d_t) == 56);
    assert(sizeof(virtio_gpu_resource_flush_t) == 48);
    assert(sizeof(virtio_gpu_resource_create_3d_t) == 72);
    assert(sizeof(virtio_gpu_transfer_host_3d_t) == 72);
    assert(sizeof(virtio_gpu_cmd_submit_3d_t) == 32);

    /* 2. Verify DRM PRIME & VIRTGPU ioctl encodings */
    assert(DRM_CMD_TYPE(DRM_IOCTL_PRIME_HANDLE_TO_FD) == DRM_IOCTL_BASE);
    assert(DRM_CMD_NR(DRM_IOCTL_PRIME_HANDLE_TO_FD) == 0x2d);
    assert(DRM_CMD_NR(DRM_IOCTL_PRIME_FD_TO_HANDLE) == 0x2e);
    assert(DRM_CMD_NR(DRM_IOCTL_VIRTGPU_MAP) == 0x41);
    assert(DRM_CMD_NR(DRM_IOCTL_VIRTGPU_EXECBUFFER) == 0x42);
    assert(DRM_CMD_NR(DRM_IOCTL_VIRTGPU_GETPARAM) == 0x43);
    assert(DRM_CMD_NR(DRM_IOCTL_VIRTGPU_RESOURCE_CREATE) == 0x44);
    assert(DRM_CMD_NR(DRM_IOCTL_VIRTGPU_RESOURCE_INFO) == 0x45);
    assert(DRM_CMD_NR(DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST) == 0x46);
    assert(DRM_CMD_NR(DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST) == 0x47);
    assert(DRM_CMD_NR(DRM_IOCTL_VIRTGPU_WAIT) == 0x48);
    assert(DRM_CMD_NR(DRM_IOCTL_VIRTGPU_GET_CAPS) == 0x49);
    assert(DRM_CMD_NR(DRM_IOCTL_VIRTGPU_CONTEXT_INIT) == 0x4b);

    printf("test_virtio_gpu_drm: ALL PASSED\n");
    return 0;
}
