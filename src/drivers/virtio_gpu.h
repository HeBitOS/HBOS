/**
 * @file    virtio_gpu.h
 * @brief   VirtIO-GPU 1.0 Modern PCI + Virgl 3D 驱动接口
 *
 * @layer   gui
 * @owner   src/drivers/
 * @stable  experimental
 *
 * 索引头文件
 *   函数  virtio_gpu_probe_init  探测并初始化 VirtIO-GPU PCI 设备
 *         virtio_gpu_is_ready    查询 VirtIO-GPU 是否就绪
 *         virtio_gpu_has_virgl   查询是否支持 Virgl 3D
 */
#ifndef HBOS_VIRTIO_GPU_H
#define HBOS_VIRTIO_GPU_H

#include <stdint.h>
#include "pci.h"

/* VirtIO-GPU 2D/3D 命令与协议常量 (VirtIO 1.2 spec §5.7) */
#define VIRTIO_GPU_F_VIRGL               (1ULL << 0)
#define VIRTIO_GPU_F_EDID                (1ULL << 1)
#define VIRTIO_GPU_F_RESOURCE_UUID       (1ULL << 2)
#define VIRTIO_GPU_F_RESOURCE_BLOB       (1ULL << 3)
#define VIRTIO_GPU_F_CONTEXT_INIT        (1ULL << 4)

enum virtio_gpu_ctrl_type {
    VIRTIO_GPU_UNDEFINED = 0,
    /* 2D commands */
    VIRTIO_GPU_CMD_GET_DISPLAY_INFO = 0x0100,
    VIRTIO_GPU_CMD_RESOURCE_CREATE_2D,
    VIRTIO_GPU_CMD_RESOURCE_UNREF,
    VIRTIO_GPU_CMD_SET_SCANOUT,
    VIRTIO_GPU_CMD_RESOURCE_FLUSH,
    VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D,
    VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING,
    VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING,
    VIRTIO_GPU_CMD_GET_CAPSET_INFO,
    VIRTIO_GPU_CMD_GET_CAPSET,
    VIRTIO_GPU_CMD_GET_EDID,
    /* 3D commands */
    VIRTIO_GPU_CMD_CTX_CREATE = 0x0200,
    VIRTIO_GPU_CMD_CTX_DESTROY,
    VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE,
    VIRTIO_GPU_CMD_CTX_DETACH_RESOURCE,
    VIRTIO_GPU_CMD_RESOURCE_CREATE_3D,
    VIRTIO_GPU_CMD_TRANSFER_TO_HOST_3D,
    VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D,
    VIRTIO_GPU_CMD_SUBMIT_3D,
    /* cursor commands */
    VIRTIO_GPU_CMD_UPDATE_CURSOR = 0x0300,
    VIRTIO_GPU_CMD_MOVE_CURSOR,
    /* success responses */
    VIRTIO_GPU_RESP_OK_NODATA = 0x1100,
    VIRTIO_GPU_RESP_OK_DISPLAY_INFO,
    VIRTIO_GPU_RESP_OK_CAPSET_INFO,
    VIRTIO_GPU_RESP_OK_CAPSET,
    VIRTIO_GPU_RESP_OK_EDID,
    /* error responses */
    VIRTIO_GPU_RESP_ERR_UNSPEC = 0x1200,
    VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY,
    VIRTIO_GPU_RESP_ERR_INVALID_SCANOUT_ID,
    VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID,
    VIRTIO_GPU_RESP_ERR_INVALID_CONTEXT_ID,
    VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER,
};

#define VIRTIO_GPU_FLAG_FENCE (1U << 0)
#define VIRTIO_GPU_MAX_SCANOUTS 16

#define VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM 1U
#define VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM 2U
#define VIRTIO_GPU_FORMAT_R8G8B8A8_UNORM 67U
#define VIRTIO_GPU_FORMAT_R8G8B8X8_UNORM 68U

typedef struct __attribute__((packed)) {
    uint32_t type;
    uint32_t flags;
    uint64_t fence_id;
    uint32_t ctx_id;
    uint32_t padding;
} virtio_gpu_ctrl_hdr_t;

typedef struct __attribute__((packed)) {
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
} virtio_gpu_rect_t;

typedef struct __attribute__((packed)) {
    virtio_gpu_rect_t r;
    uint32_t enabled;
    uint32_t flags;
} virtio_gpu_display_one_t;

typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr;
    virtio_gpu_display_one_t pmodes[VIRTIO_GPU_MAX_SCANOUTS];
} virtio_gpu_resp_display_info_t;

typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr;
    uint32_t resource_id;
    uint32_t format;
    uint32_t width;
    uint32_t height;
} virtio_gpu_resource_create_2d_t;

typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr;
    uint32_t resource_id;
    uint32_t padding;
} virtio_gpu_resource_unref_t;

typedef struct __attribute__((packed)) {
    uint64_t addr;
    uint32_t length;
    uint32_t padding;
} virtio_gpu_mem_entry_t;

typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr;
    uint32_t resource_id;
    uint32_t nr_entries;
} virtio_gpu_resource_attach_backing_t;

typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr;
    virtio_gpu_rect_t r;
    uint32_t scanout_id;
    uint32_t resource_id;
} virtio_gpu_set_scanout_t;

typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr;
    virtio_gpu_rect_t r;
    uint64_t offset;
    uint32_t resource_id;
    uint32_t padding;
} virtio_gpu_transfer_to_host_2d_t;

typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr;
    virtio_gpu_rect_t r;
    uint32_t resource_id;
    uint32_t padding;
} virtio_gpu_resource_flush_t;

typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr;
    uint32_t capset_index;
    uint32_t padding;
} virtio_gpu_get_capset_info_t;

typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr;
    uint32_t capset_id;
    uint32_t capset_max_version;
    uint32_t capset_max_size;
    uint32_t padding;
} virtio_gpu_resp_capset_info_t;

typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr;
    uint32_t capset_id;
    uint32_t capset_version;
} virtio_gpu_get_capset_t;

typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr;
    uint32_t nlen;
    uint32_t context_init;
    char debug_name[64];
} virtio_gpu_ctx_create_t;

typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr;
    uint32_t resource_id;
    uint32_t padding;
} virtio_gpu_ctx_resource_t;

typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr;
    uint32_t resource_id;
    uint32_t target;
    uint32_t format;
    uint32_t bind;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t array_size;
    uint32_t last_level;
    uint32_t nr_samples;
    uint32_t flags;
    uint32_t padding;
} virtio_gpu_resource_create_3d_t;

typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr;
    uint32_t x, y, z;
    uint32_t w, h, d;
    uint64_t offset;
    uint32_t resource_id;
    uint32_t level;
    uint32_t stride;
    uint32_t layer_stride;
} virtio_gpu_transfer_host_3d_t;

typedef struct __attribute__((packed)) {
    virtio_gpu_ctrl_hdr_t hdr;
    uint32_t size;
    uint32_t padding;
} virtio_gpu_cmd_submit_3d_t;

/* 内核驱动状态与操作接口 */
int virtio_gpu_probe_init(const pci_device_t *pdev);
int virtio_gpu_is_ready(void);
int virtio_gpu_has_virgl(void);
uint32_t virtio_gpu_display_width(void);
uint32_t virtio_gpu_display_height(void);

int virtio_gpu_create_2d(uint32_t res_id, uint32_t fmt, uint32_t w, uint32_t h);
int virtio_gpu_attach_backing(uint32_t res_id, uint64_t phys_addr, uint32_t length);
int virtio_gpu_set_scanout(uint32_t scanout_id, uint32_t res_id,
                           uint32_t x, uint32_t y, uint32_t w, uint32_t h);
int virtio_gpu_transfer_2d(uint32_t res_id, uint32_t x, uint32_t y,
                           uint32_t w, uint32_t h, uint64_t offset);
int virtio_gpu_flush_2d(uint32_t res_id, uint32_t x, uint32_t y, uint32_t w, uint32_t h);
int virtio_gpu_unref_resource(uint32_t res_id);

/* Virgl 3D 接口 */
int virtio_gpu_get_capset_info(uint32_t index, uint32_t *id, uint32_t *max_ver, uint32_t *max_size);
int virtio_gpu_get_capset(uint32_t capset_id, uint32_t version, void *out_buf, uint32_t buf_size);
int virtio_gpu_ctx_create(uint32_t ctx_id, const char *name);
int virtio_gpu_ctx_destroy(uint32_t ctx_id);
int virtio_gpu_ctx_attach_resource(uint32_t ctx_id, uint32_t res_id);
int virtio_gpu_create_3d(const virtio_gpu_resource_create_3d_t *params);
int virtio_gpu_submit_3d(uint32_t ctx_id, const void *cmd_buf, uint32_t cmd_size);
int virtio_gpu_transfer_3d(int to_host, uint32_t ctx_id, uint32_t res_id,
                           uint32_t x, uint32_t y, uint32_t z,
                           uint32_t w, uint32_t h, uint32_t d,
                           uint64_t offset, uint32_t level,
                           uint32_t stride, uint32_t layer_stride);

#endif /* HBOS_VIRTIO_GPU_H */
