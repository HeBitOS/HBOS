/**
 * @file    virtio_gpu.c
 * @brief   VirtIO-GPU 1.0 Modern PCI + Virgl 3D 驱动实现
 *
 * @layer   gui
 * @owner   src/drivers/
 * @stable  experimental
 */
#include "virtio_gpu.h"
#include "../fb.h"
#include "../graphics/graphics.h"
#include "../core/pmm.h"
#include "../core/vmm.h"
#include "../string.h"

/* VirtIO 1.0 PCI Capability IDs & Status Bits */
#define VIRTIO_PCI_CAP_COMMON_CFG  1
#define VIRTIO_PCI_CAP_NOTIFY_CFG  2
#define VIRTIO_PCI_CAP_ISR_CFG     3
#define VIRTIO_PCI_CAP_DEVICE_CFG  4

#define VIRTIO_STATUS_ACK          1U
#define VIRTIO_STATUS_DRIVER       2U
#define VIRTIO_STATUS_DRIVER_OK    4U
#define VIRTIO_STATUS_FEATURES_OK  8U
#define VIRTIO_F_VERSION_1_HI      (1U << 0) /* bit 32 */

#define VRING_DESC_F_NEXT          1U
#define VRING_DESC_F_WRITE         2U
#define VQ_MAX_SIZE                64U

typedef struct __attribute__((packed)) {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} vq_desc_t;

typedef struct __attribute__((packed)) {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[VQ_MAX_SIZE];
} vq_avail_t;

typedef struct __attribute__((packed)) {
    uint32_t id;
    uint32_t len;
} vq_used_elem_t;

typedef struct __attribute__((packed)) {
    uint16_t flags;
    uint16_t idx;
    vq_used_elem_t ring[VQ_MAX_SIZE];
} vq_used_t;

typedef struct __attribute__((packed)) {
    uint32_t device_feature_select;
    uint32_t device_feature;
    uint32_t driver_feature_select;
    uint32_t driver_feature;
    uint16_t msix_config;
    uint16_t num_queues;
    uint8_t  device_status;
    uint8_t  config_generation;
    uint16_t queue_select;
    uint16_t queue_size;
    uint16_t queue_msix_vector;
    uint16_t queue_enable;
    uint16_t queue_notify_off;
    uint64_t queue_desc;
    uint64_t queue_driver;
    uint64_t queue_device;
} virtio_pci_common_cfg_t;

typedef struct {
    uint16_t size;
    uint16_t notify_off;
    uint16_t last_used;
    uint16_t avail_idx;
    volatile vq_desc_t  *desc;
    volatile vq_avail_t *avail;
    volatile vq_used_t  *used;
    uint64_t desc_phys;
    uint64_t avail_phys;
    uint64_t used_phys;
} gpu_vq_t;

#define VIRTIO_GPU_MAX_CMD_BUF     (2U * 1024U * 1024U)
#define VIRTIO_GPU_INIT_CMD_BUF    524288U
#define VIRTIO_GPU_CMD_BUF_PAGES   ((VIRTIO_GPU_INIT_CMD_BUF + 4096U) / 4096U)

extern uint64_t pit_get_ticks(void);

static struct {
    int ready;
    int virgl;
    uint32_t width;
    uint32_t height;
    volatile virtio_pci_common_cfg_t *common;
    volatile uint8_t *notify_base;
    uint32_t notify_mult;
    gpu_vq_t ctrlq;
    uint8_t *cmd_page;
    uint64_t cmd_page_phys;
    uint32_t cmd_buf_size;
    volatile uint32_t cmd_lock;
} g_vgpu;

static int find_virtio_cap(const pci_device_t *dev, uint8_t want_type,
                           uint8_t *bar, uint32_t *off, uint32_t *len, uint32_t *mult) {
    uint16_t st = pci_read16(dev->bus, dev->slot, dev->func, 0x06);
    if (!(st & (1U << 4))) return -1;
    uint8_t cap = pci_read8(dev->bus, dev->slot, dev->func, 0x34);
    for (int guard = 0; guard < 48 && cap >= 0x40; guard++) {
        uint8_t id = pci_read8(dev->bus, dev->slot, dev->func, cap);
        if (id == 0x09) {
            uint8_t type = pci_read8(dev->bus, dev->slot, dev->func, cap + 3);
            if (type == want_type) {
                if (bar) *bar = pci_read8(dev->bus, dev->slot, dev->func, cap + 4);
                if (off) *off = (uint32_t)pci_read16(dev->bus, dev->slot, dev->func, cap + 8) |
                                ((uint32_t)pci_read16(dev->bus, dev->slot, dev->func, cap + 10) << 16);
                if (len) *len = (uint32_t)pci_read16(dev->bus, dev->slot, dev->func, cap + 12) |
                                ((uint32_t)pci_read16(dev->bus, dev->slot, dev->func, cap + 14) << 16);
                if (mult && want_type == VIRTIO_PCI_CAP_NOTIFY_CFG)
                    *mult = (uint32_t)pci_read16(dev->bus, dev->slot, dev->func, cap + 16) |
                            ((uint32_t)pci_read16(dev->bus, dev->slot, dev->func, cap + 18) << 16);
                return 0;
            }
        }
        cap = pci_read8(dev->bus, dev->slot, dev->func, cap + 1);
    }
    return -1;
}

static volatile uint8_t *map_pci_bar_region(const pci_device_t *dev, uint8_t bar_idx,
                                            uint32_t off, uint32_t len) {
    if (bar_idx >= 6) return NULL;
    uint32_t lo = pci_read32(dev->bus, dev->slot, dev->func, (uint8_t)(0x10 + bar_idx * 4));
    if (lo & 1U) return NULL; /* I/O BAR not supported for modern cfg */
    uint64_t base = (uint64_t)(lo & ~0xFULL);
    if (((lo >> 1) & 3U) == 2U && bar_idx + 1 < 6) {
        uint32_t hi = pci_read32(dev->bus, dev->slot, dev->func, (uint8_t)(0x10 + (bar_idx + 1) * 4));
        base |= ((uint64_t)hi << 32);
    }
    if (!base) return NULL;
    uint64_t page_base = (base + off) & ~0xFFFULL;
    uint64_t page_off = (base + off) & 0xFFFULL;
    uint64_t map_len = ((page_off + (len ? len : 0x1000U) + 0xFFFULL) & ~0xFFFULL);
    uintptr_t va = (uintptr_t)vmm_map_mmio(page_base, map_len);
    if (!va) return NULL;
    return (volatile uint8_t *)(va + page_off);
}

static int setup_vq(uint16_t qidx, gpu_vq_t *vq) {
    g_vgpu.common->queue_select = qidx;
    uint16_t qsz = g_vgpu.common->queue_size;
    if (qsz == 0) return -1;
    if (qsz > VQ_MAX_SIZE) qsz = VQ_MAX_SIZE;
    vq->size = qsz;
    vq->notify_off = g_vgpu.common->queue_notify_off;
    vq->last_used = 0;
    vq->avail_idx = 0;

    uint64_t phys = pmm_alloc_blocks(2); /* 8 KiB: desc+avail in page0, used in page1 */
    if (!phys) return -1;
    uint8_t *va = (uint8_t *)vmm_map_mmio(phys, 8192);
    if (!va) return -1;
    memset(va, 0, 8192);

    vq->desc = (vq_desc_t *)va;
    vq->avail = (vq_avail_t *)(va + 2048);
    vq->used = (vq_used_t *)(va + 4096);
    vq->desc_phys = phys;
    vq->avail_phys = phys + 2048;
    vq->used_phys = phys + 4096;

    g_vgpu.common->queue_size = qsz;
    g_vgpu.common->queue_desc = vq->desc_phys;
    g_vgpu.common->queue_driver = vq->avail_phys;
    g_vgpu.common->queue_device = vq->used_phys;
    g_vgpu.common->queue_enable = 1;
    return 0;
}

static int virtio_gpu_cmd(const void *req, uint32_t req_len,
                          void *resp, uint32_t resp_len,
                          const void *extra, uint32_t extra_len) {
    uint32_t total = req_len + extra_len + resp_len;
    if (!g_vgpu.ready || total > VIRTIO_GPU_MAX_CMD_BUF + 512U) return -1;

    while (__atomic_test_and_set(&g_vgpu.cmd_lock, __ATOMIC_ACQUIRE))
        __asm__ volatile("pause");

    uint8_t *buf = g_vgpu.cmd_page;
    uint64_t phys = g_vgpu.cmd_page_phys;
    size_t dyn_pages = 0;
    if (total > g_vgpu.cmd_buf_size) {
        dyn_pages = (size_t)((total + 4095U) / 4096U);
        phys = pmm_alloc_blocks(dyn_pages);
        if (!phys) {
            __atomic_clear(&g_vgpu.cmd_lock, __ATOMIC_RELEASE);
            return -1;
        }
        buf = (uint8_t *)(uintptr_t)phys;
    }

    memcpy(buf, req, req_len);
    uint32_t off = req_len;
    if (extra && extra_len) {
        memcpy(buf + off, extra, extra_len);
        off += extra_len;
    }
    uint32_t resp_off = off;
    memset(buf + resp_off, 0, resp_len);

    gpu_vq_t *vq = &g_vgpu.ctrlq;
    vq->desc[0].addr = phys;
    vq->desc[0].len = req_len + extra_len;
    vq->desc[0].flags = VRING_DESC_F_NEXT;
    vq->desc[0].next = 1;

    vq->desc[1].addr = phys + resp_off;
    vq->desc[1].len = resp_len;
    vq->desc[1].flags = VRING_DESC_F_WRITE;
    vq->desc[1].next = 0;

    vq->avail->ring[vq->avail_idx % vq->size] = 0;
    __asm__ volatile("mfence" ::: "memory");
    vq->avail_idx++;
    vq->avail->idx = vq->avail_idx;
    __asm__ volatile("mfence" ::: "memory");

    volatile uint16_t *notify = (volatile uint16_t *)(g_vgpu.notify_base +
        (uint32_t)vq->notify_off * g_vgpu.notify_mult);
    *notify = 0;

    uint64_t start_tick = pit_get_ticks();
    int rc = -1;
    for (uint32_t spin = 0; spin < 200000000U; spin++) {
        __asm__ volatile("lfence" ::: "memory");
        if (vq->used->idx != vq->last_used) {
            vq->last_used = vq->used->idx;
            memcpy(resp, buf + resp_off, resp_len);
            virtio_gpu_ctrl_hdr_t *rh = (virtio_gpu_ctrl_hdr_t *)resp;
            rc = (rh->type >= VIRTIO_GPU_RESP_OK_NODATA &&
                  rh->type < VIRTIO_GPU_RESP_ERR_UNSPEC) ? 0 : -1;
            break;
        }
        if ((spin & 0x3FFFU) == 0 && spin > 0) {
            if ((uint64_t)(pit_get_ticks() - start_tick) >= 3000ULL) break;
        }
        __asm__ volatile("pause");
    }

    if (dyn_pages) pmm_free_blocks(phys, dyn_pages);
    __atomic_clear(&g_vgpu.cmd_lock, __ATOMIC_RELEASE);
    return rc;
}

int virtio_gpu_probe_init(const pci_device_t *pdev) {
    if (!pdev) return -1;
    if (g_vgpu.ready) return 0;
    memset(&g_vgpu, 0, sizeof(g_vgpu));

    pci_enable_bus_master_mmio(pdev);

    uint8_t cbar = 0, nbar = 0;
    uint32_t coff = 0, clen = 0, noff = 0, nlen = 0, nmult = 4;
    if (find_virtio_cap(pdev, VIRTIO_PCI_CAP_COMMON_CFG, &cbar, &coff, &clen, NULL) != 0)
        return -1;
    if (find_virtio_cap(pdev, VIRTIO_PCI_CAP_NOTIFY_CFG, &nbar, &noff, &nlen, &nmult) != 0)
        return -1;

    g_vgpu.common = (volatile virtio_pci_common_cfg_t *)map_pci_bar_region(pdev, cbar, coff, clen);
    g_vgpu.notify_base = map_pci_bar_region(pdev, nbar, noff, nlen ? nlen : 0x1000U);
    g_vgpu.notify_mult = nmult ? nmult : 4;
    if (!g_vgpu.common || !g_vgpu.notify_base) return -1;

    g_vgpu.common->device_status = 0;
    g_vgpu.common->device_status = VIRTIO_STATUS_ACK;
    g_vgpu.common->device_status |= VIRTIO_STATUS_DRIVER;

    g_vgpu.common->device_feature_select = 0;
    uint32_t f_lo = g_vgpu.common->device_feature;
    g_vgpu.common->device_feature_select = 1;
    uint32_t f_hi = g_vgpu.common->device_feature;

    uint32_t drv_lo = (f_lo & (uint32_t)VIRTIO_GPU_F_VIRGL);
    uint32_t drv_hi = (f_hi & VIRTIO_F_VERSION_1_HI);
    g_vgpu.virgl = (drv_lo & (uint32_t)VIRTIO_GPU_F_VIRGL) ? 1 : 0;

    g_vgpu.common->driver_feature_select = 0;
    g_vgpu.common->driver_feature = drv_lo;
    g_vgpu.common->driver_feature_select = 1;
    g_vgpu.common->driver_feature = drv_hi;

    g_vgpu.common->device_status |= VIRTIO_STATUS_FEATURES_OK;
    if (!(g_vgpu.common->device_status & VIRTIO_STATUS_FEATURES_OK)) return -1;

    size_t cmd_pages = VIRTIO_GPU_CMD_BUF_PAGES;
    g_vgpu.cmd_page_phys = pmm_alloc_blocks(cmd_pages);
    if (!g_vgpu.cmd_page_phys) {
        cmd_pages = 16;
        g_vgpu.cmd_page_phys = pmm_alloc_blocks(cmd_pages);
    }
    if (!g_vgpu.cmd_page_phys) {
        cmd_pages = 1;
        g_vgpu.cmd_page_phys = pmm_alloc_blocks(cmd_pages);
    }
    if (!g_vgpu.cmd_page_phys) return -1;
    g_vgpu.cmd_buf_size = (uint32_t)(cmd_pages * 4096U);
    g_vgpu.cmd_page = (uint8_t *)vmm_map_mmio(g_vgpu.cmd_page_phys, g_vgpu.cmd_buf_size);
    if (!g_vgpu.cmd_page) return -1;

    if (setup_vq(0, &g_vgpu.ctrlq) != 0) return -1;
    g_vgpu.common->device_status |= VIRTIO_STATUS_DRIVER_OK;
    g_vgpu.ready = 1;

    virtio_gpu_ctrl_hdr_t req = { .type = VIRTIO_GPU_CMD_GET_DISPLAY_INFO };
    virtio_gpu_resp_display_info_t resp;
    if (virtio_gpu_cmd(&req, sizeof(req), &resp, sizeof(resp), NULL, 0) == 0 &&
        resp.pmodes[0].enabled) {
        g_vgpu.width = resp.pmodes[0].r.width;
        g_vgpu.height = resp.pmodes[0].r.height;
    } else {
        g_vgpu.width = 1280;
        g_vgpu.height = 720;
    }

    console_puts("[VIRTIO-GPU] ready virgl=");
    console_puts(g_vgpu.virgl ? "1\n" : "0\n");
    return 0;
}

int virtio_gpu_is_ready(void) { return g_vgpu.ready; }
int virtio_gpu_has_virgl(void) { return g_vgpu.ready && g_vgpu.virgl; }
uint32_t virtio_gpu_display_width(void) { return g_vgpu.width ? g_vgpu.width : 1280U; }
uint32_t virtio_gpu_display_height(void) { return g_vgpu.height ? g_vgpu.height : 720U; }

int virtio_gpu_create_2d(uint32_t res_id, uint32_t fmt, uint32_t w, uint32_t h) {
    virtio_gpu_resource_create_2d_t req = {
        .hdr = { .type = VIRTIO_GPU_CMD_RESOURCE_CREATE_2D },
        .resource_id = res_id, .format = fmt, .width = w, .height = h
    };
    virtio_gpu_ctrl_hdr_t resp;
    return virtio_gpu_cmd(&req, sizeof(req), &resp, sizeof(resp), NULL, 0);
}

int virtio_gpu_attach_backing(uint32_t res_id, uint64_t phys_addr, uint32_t length) {
    virtio_gpu_resource_attach_backing_t req = {
        .hdr = { .type = VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING },
        .resource_id = res_id, .nr_entries = 1
    };
    virtio_gpu_mem_entry_t ent = { .addr = phys_addr, .length = length };
    virtio_gpu_ctrl_hdr_t resp;
    return virtio_gpu_cmd(&req, sizeof(req), &resp, sizeof(resp), &ent, sizeof(ent));
}

int virtio_gpu_set_scanout(uint32_t scanout_id, uint32_t res_id,
                           uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    virtio_gpu_set_scanout_t req = {
        .hdr = { .type = VIRTIO_GPU_CMD_SET_SCANOUT },
        .r = { x, y, w, h }, .scanout_id = scanout_id, .resource_id = res_id
    };
    virtio_gpu_ctrl_hdr_t resp;
    return virtio_gpu_cmd(&req, sizeof(req), &resp, sizeof(resp), NULL, 0);
}

int virtio_gpu_transfer_2d(uint32_t res_id, uint32_t x, uint32_t y,
                           uint32_t w, uint32_t h, uint64_t offset) {
    virtio_gpu_transfer_to_host_2d_t req = {
        .hdr = { .type = VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D },
        .r = { x, y, w, h }, .offset = offset, .resource_id = res_id
    };
    virtio_gpu_ctrl_hdr_t resp;
    return virtio_gpu_cmd(&req, sizeof(req), &resp, sizeof(resp), NULL, 0);
}

int virtio_gpu_flush_2d(uint32_t res_id, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    virtio_gpu_resource_flush_t req = {
        .hdr = { .type = VIRTIO_GPU_CMD_RESOURCE_FLUSH },
        .r = { x, y, w, h }, .resource_id = res_id
    };
    virtio_gpu_ctrl_hdr_t resp;
    return virtio_gpu_cmd(&req, sizeof(req), &resp, sizeof(resp), NULL, 0);
}

int virtio_gpu_unref_resource(uint32_t res_id) {
    virtio_gpu_resource_unref_t req = {
        .hdr = { .type = VIRTIO_GPU_CMD_RESOURCE_UNREF }, .resource_id = res_id
    };
    virtio_gpu_ctrl_hdr_t resp;
    return virtio_gpu_cmd(&req, sizeof(req), &resp, sizeof(resp), NULL, 0);
}

int virtio_gpu_get_capset_info(uint32_t index, uint32_t *id, uint32_t *max_ver, uint32_t *max_size) {
    if (!virtio_gpu_has_virgl()) return -1;
    virtio_gpu_get_capset_info_t req = {
        .hdr = { .type = VIRTIO_GPU_CMD_GET_CAPSET_INFO }, .capset_index = index
    };
    virtio_gpu_resp_capset_info_t resp;
    if (virtio_gpu_cmd(&req, sizeof(req), &resp, sizeof(resp), NULL, 0) != 0) return -1;
    if (id) *id = resp.capset_id;
    if (max_ver) *max_ver = resp.capset_max_version;
    if (max_size) *max_size = resp.capset_max_size;
    return 0;
}

int virtio_gpu_get_capset(uint32_t capset_id, uint32_t version, void *out_buf, uint32_t buf_size) {
    if (!virtio_gpu_has_virgl() || !out_buf || buf_size > 2048U) return -1;
    virtio_gpu_get_capset_t req = {
        .hdr = { .type = VIRTIO_GPU_CMD_GET_CAPSET },
        .capset_id = capset_id, .capset_version = version
    };
    uint8_t resp[sizeof(virtio_gpu_ctrl_hdr_t) + 2048U];
    if (virtio_gpu_cmd(&req, sizeof(req), resp, sizeof(virtio_gpu_ctrl_hdr_t) + buf_size, NULL, 0) != 0)
        return -1;
    memcpy(out_buf, resp + sizeof(virtio_gpu_ctrl_hdr_t), buf_size);
    return 0;
}

int virtio_gpu_ctx_create(uint32_t ctx_id, const char *name) {
    if (!virtio_gpu_has_virgl()) return -1;
    virtio_gpu_ctx_create_t req;
    memset(&req, 0, sizeof(req));
    req.hdr.type = VIRTIO_GPU_CMD_CTX_CREATE;
    req.hdr.ctx_id = ctx_id;
    if (name) {
        size_t len = strlen(name);
        if (len > 63) len = 63;
        req.nlen = (uint32_t)len;
        memcpy(req.debug_name, name, len);
    }
    virtio_gpu_ctrl_hdr_t resp;
    return virtio_gpu_cmd(&req, sizeof(req), &resp, sizeof(resp), NULL, 0);
}

int virtio_gpu_ctx_destroy(uint32_t ctx_id) {
    if (!virtio_gpu_has_virgl()) return -1;
    virtio_gpu_ctrl_hdr_t req = { .type = VIRTIO_GPU_CMD_CTX_DESTROY, .ctx_id = ctx_id };
    virtio_gpu_ctrl_hdr_t resp;
    return virtio_gpu_cmd(&req, sizeof(req), &resp, sizeof(resp), NULL, 0);
}

int virtio_gpu_ctx_attach_resource(uint32_t ctx_id, uint32_t res_id) {
    if (!virtio_gpu_has_virgl()) return -1;
    virtio_gpu_ctx_resource_t req = {
        .hdr = { .type = VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE, .ctx_id = ctx_id },
        .resource_id = res_id
    };
    virtio_gpu_ctrl_hdr_t resp;
    return virtio_gpu_cmd(&req, sizeof(req), &resp, sizeof(resp), NULL, 0);
}

int virtio_gpu_create_3d(const virtio_gpu_resource_create_3d_t *params) {
    if (!virtio_gpu_has_virgl() || !params) return -1;
    virtio_gpu_resource_create_3d_t req = *params;
    req.hdr.type = VIRTIO_GPU_CMD_RESOURCE_CREATE_3D;
    virtio_gpu_ctrl_hdr_t resp;
    return virtio_gpu_cmd(&req, sizeof(req), &resp, sizeof(resp), NULL, 0);
}

int virtio_gpu_submit_3d(uint32_t ctx_id, const void *cmd_buf, uint32_t cmd_size) {
    if (!virtio_gpu_has_virgl() || !cmd_buf || cmd_size == 0 || cmd_size > VIRTIO_GPU_MAX_CMD_BUF) return -1;
    virtio_gpu_cmd_submit_3d_t req = {
        .hdr = { .type = VIRTIO_GPU_CMD_SUBMIT_3D, .ctx_id = ctx_id },
        .size = cmd_size
    };
    virtio_gpu_ctrl_hdr_t resp;
    return virtio_gpu_cmd(&req, sizeof(req), &resp, sizeof(resp), cmd_buf, cmd_size);
}

int virtio_gpu_transfer_3d(int to_host, uint32_t ctx_id, uint32_t res_id,
                           uint32_t x, uint32_t y, uint32_t z,
                           uint32_t w, uint32_t h, uint32_t d,
                           uint64_t offset, uint32_t level,
                           uint32_t stride, uint32_t layer_stride) {
    if (!virtio_gpu_has_virgl()) return -1;
    virtio_gpu_transfer_host_3d_t req = {
        .hdr = {
            .type = to_host ? VIRTIO_GPU_CMD_TRANSFER_TO_HOST_3D : VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D,
            .ctx_id = ctx_id
        },
        .x = x, .y = y, .z = z, .w = w, .h = h, .d = d,
        .offset = offset, .resource_id = res_id, .level = level,
        .stride = stride, .layer_stride = layer_stride
    };
    virtio_gpu_ctrl_hdr_t resp;
    return virtio_gpu_cmd(&req, sizeof(req), &resp, sizeof(resp), NULL, 0);
}
