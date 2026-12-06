/**
 * @file    ext4_extent.c
 * @brief   ext4 extent 映射、插入与截断释放（无 libc 依赖，宿主机可测）
 */

#include "ext4_extent.h"

#define EXT4_EXT_MAGIC   0xF30Au
#define EXT4_EXT_MAX_LEN 32768u

typedef struct __attribute__((packed)) {
    uint16_t magic, entries, max, depth;
    uint32_t generation;
} ext4_ext_hdr_t;

typedef struct __attribute__((packed)) {
    uint32_t ee_block;
    uint16_t ee_len;
    uint16_t ee_start_hi;
    uint32_t ee_start_lo;
} ext4_ext_t;

typedef struct __attribute__((packed)) {
    uint32_t ei_block;
    uint32_t ei_leaf_lo;
    uint16_t ei_leaf_hi;
    uint16_t unused;
} ext4_ext_idx_t;

static void copy_bytes(void *dst, const void *src, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) *d++ = *s++;
}

static void zero_bytes(void *dst, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    while (n--) *d++ = 0;
}

static uint16_t ext_blk_max_entries(uint32_t block_size, int has_tail) {
    uint32_t avail = block_size - (uint32_t)sizeof(ext4_ext_hdr_t);
    if (has_tail && avail >= 4u) avail -= 4u;
    return (uint16_t)(avail / 12u);
}

static void write_ext_block(const ext4_extent_ops_t *ops, void *ctx,
                            uint32_t blk, void *buf, uint32_t block_size) {
    if (ops->sign_blk) ops->sign_blk(ctx, buf, block_size);
    (void)ops->wr(ctx, blk, buf);
}

void ext4_extent_init_root(uint8_t i_block[60]) {
    if (!i_block) return;
    zero_bytes(i_block, 60);
    ext4_ext_hdr_t *h = (ext4_ext_hdr_t *)i_block;
    h->magic = EXT4_EXT_MAGIC;
    h->entries = 0;
    h->max = 4;
    h->depth = 0;
    h->generation = 0;
}

uint32_t ext4_extent_map_raw(ext4_ext_read_fn rd, void *ctx,
                             const uint8_t i_block[60],
                             uint32_t block_size, uint32_t logical) {
    if (!rd || !i_block) return 0;
    if (block_size < 1024 || block_size > 4096) return 0;

    uint8_t node[4096];
    copy_bytes(node, i_block, 60);

    for (int level = 0; level < 6; level++) {
        const ext4_ext_hdr_t *h = (const ext4_ext_hdr_t *)node;
        if (h->magic != EXT4_EXT_MAGIC) return 0;
        if (h->entries > (block_size - sizeof(*h)) / 12) return 0;

        uint16_t entries = h->entries;
        if (h->depth == 0) {
            const ext4_ext_t *e = (const ext4_ext_t *)(node + sizeof(*h));
            for (uint16_t i = 0; i < entries; i++) {
                uint32_t len = e[i].ee_len;
                if (len > 0x8000u) len -= 0x8000u;
                if (!len) continue;
                if (logical >= e[i].ee_block && logical < e[i].ee_block + len) {
                    if (e[i].ee_len > 0x8000u) return 0;
                    uint64_t phys = ((uint64_t)e[i].ee_start_hi << 32) | e[i].ee_start_lo;
                    phys += (uint64_t)(logical - e[i].ee_block);
                    return phys > 0xFFFFFFFFull ? 0 : (uint32_t)phys;
                }
            }
            return 0;
        }

        const ext4_ext_idx_t *ix = (const ext4_ext_idx_t *)(node + sizeof(*h));
        int pick = -1;
        for (uint16_t i = 0; i < entries; i++)
            if (ix[i].ei_block <= logical) pick = (int)i;
        if (pick < 0) return 0;

        uint64_t leaf = ((uint64_t)ix[pick].ei_leaf_hi << 32) | ix[pick].ei_leaf_lo;
        if (leaf > 0xFFFFFFFFull) return 0;
        if (rd(ctx, (uint32_t)leaf, node) < 0) return 0;
    }
    return 0;
}

static int leaf_insert_single(ext4_ext_hdr_t *h, ext4_ext_t *e,
                              uint32_t logical, uint32_t phys) {
    /* 1. Try replacing existing single-block mapping or merging with left/right */
    for (uint16_t i = 0; i < h->entries; i++) {
        uint32_t len = e[i].ee_len;
        if (len > 0x8000u) len -= 0x8000u;
        uint32_t start_p = e[i].ee_start_lo;

        if (logical >= e[i].ee_block && logical < e[i].ee_block + len) {
            if (e[i].ee_len <= 0x8000u && start_p + (logical - e[i].ee_block) == phys)
                return 0;
        }
        /* Adjacent tail append */
        if (e[i].ee_len <= 0x8000u &&
            e[i].ee_block + len == logical &&
            start_p + len == phys &&
            len < EXT4_EXT_MAX_LEN) {
            e[i].ee_len = (uint16_t)(len + 1u);
            return 0;
        }
        /* Adjacent head prepend */
        if (e[i].ee_len <= 0x8000u &&
            logical + 1u == e[i].ee_block &&
            phys + 1u == start_p &&
            len < EXT4_EXT_MAX_LEN) {
            e[i].ee_block = logical;
            e[i].ee_start_lo = phys;
            e[i].ee_len = (uint16_t)(len + 1u);
            return 0;
        }
    }

    if (h->entries >= h->max) return -1; /* Full */

    uint16_t pos = 0;
    while (pos < h->entries && e[pos].ee_block < logical) pos++;
    for (uint16_t j = h->entries; j > pos; j--) e[j] = e[j - 1];
    e[pos].ee_block = logical;
    e[pos].ee_len = 1;
    e[pos].ee_start_hi = 0;
    e[pos].ee_start_lo = phys;
    h->entries++;
    return 0;
}

int ext4_extent_insert(const ext4_extent_ops_t *ops, void *ctx,
                       uint8_t i_block[60], uint32_t block_size,
                       uint32_t logical, uint32_t phys,
                       uint32_t *meta_delta) {
    if (!ops || !ops->rd || !ops->wr || !ops->alloc_blk || !ops->buf || !i_block)
        return -22;
    if (block_size < 1024 || block_size > 4096) return -22;

    ext4_ext_hdr_t *rh = (ext4_ext_hdr_t *)i_block;
    if (rh->magic != EXT4_EXT_MAGIC) ext4_extent_init_root(i_block);

    if (rh->depth == 0) {
        ext4_ext_t *re = (ext4_ext_t *)(i_block + sizeof(*rh));
        if (leaf_insert_single(rh, re, logical, phys) == 0) return 0;

        /* Root leaf full (4 entries): promote depth 0 -> depth 1 */
        uint32_t leaf_blk = ops->alloc_blk(ctx);
        if (!leaf_blk) return -28; /* -ENOSPC */
        if (meta_delta) (*meta_delta)++;

        zero_bytes(ops->buf, block_size);
        ext4_ext_hdr_t *lh = (ext4_ext_hdr_t *)ops->buf;
        ext4_ext_t *le = (ext4_ext_t *)(ops->buf + sizeof(*lh));
        lh->magic = EXT4_EXT_MAGIC;
        lh->entries = rh->entries;
        lh->max = ext_blk_max_entries(block_size, ops->has_csum_tail);
        lh->depth = 0;
        lh->generation = rh->generation;
        for (uint16_t i = 0; i < rh->entries; i++) le[i] = re[i];
        if (leaf_insert_single(lh, le, logical, phys) != 0) return -28;
        write_ext_block(ops, ctx, leaf_blk, ops->buf, block_size);

        uint32_t first_key = le[0].ee_block;
        zero_bytes(i_block + sizeof(*rh), 60 - sizeof(*rh));
        rh->entries = 1;
        rh->depth = 1;
        ext4_ext_idx_t *ix = (ext4_ext_idx_t *)(i_block + sizeof(*rh));
        ix[0].ei_block = first_key;
        ix[0].ei_leaf_lo = leaf_blk;
        ix[0].ei_leaf_hi = 0;
        ix[0].unused = 0;
        return 0;
    }

    if (rh->depth != 1 || !rh->entries) return -27; /* -EFBIG / unexpected tree */

    ext4_ext_idx_t *ix = (ext4_ext_idx_t *)(i_block + sizeof(*rh));
    int pick = 0;
    for (uint16_t i = 0; i < rh->entries; i++) {
        if (ix[i].ei_block <= logical) pick = (int)i;
    }
    uint32_t leaf_blk = ix[pick].ei_leaf_lo;
    if (ops->rd(ctx, leaf_blk, ops->buf) < 0) return -5;

    ext4_ext_hdr_t *lh = (ext4_ext_hdr_t *)ops->buf;
    if (lh->magic != EXT4_EXT_MAGIC || lh->depth != 0) return -5;
    ext4_ext_t *le = (ext4_ext_t *)(ops->buf + sizeof(*lh));

    if (leaf_insert_single(lh, le, logical, phys) == 0) {
        if (le[0].ee_block < ix[pick].ei_block) ix[pick].ei_block = le[0].ee_block;
        write_ext_block(ops, ctx, leaf_blk, ops->buf, block_size);
        return 0;
    }

    /* Leaf full: split into leaf + new right leaf if root has room */
    if (rh->entries >= rh->max || !ops->buf2) return -27;
    uint32_t new_leaf = ops->alloc_blk(ctx);
    if (!new_leaf) return -28;
    if (meta_delta) (*meta_delta)++;

    uint16_t total = lh->entries;
    uint16_t keep = total / 2u;
    uint16_t move = total - keep;

    zero_bytes(ops->buf2, block_size);
    ext4_ext_hdr_t *rh2 = (ext4_ext_hdr_t *)ops->buf2;
    ext4_ext_t *re2 = (ext4_ext_t *)(ops->buf2 + sizeof(*rh2));
    rh2->magic = EXT4_EXT_MAGIC;
    rh2->entries = move;
    rh2->max = ext_blk_max_entries(block_size, ops->has_csum_tail);
    rh2->depth = 0;
    rh2->generation = lh->generation;
    for (uint16_t i = 0; i < move; i++) re2[i] = le[keep + i];
    lh->entries = keep;

    if (re2[0].ee_block <= logical) {
        (void)leaf_insert_single(rh2, re2, logical, phys);
    } else {
        (void)leaf_insert_single(lh, le, logical, phys);
    }
    write_ext_block(ops, ctx, leaf_blk, ops->buf, block_size);
    write_ext_block(ops, ctx, new_leaf, ops->buf2, block_size);

    int ipos = pick + 1;
    for (int j = rh->entries; j > ipos; j--) ix[j] = ix[j - 1];
    ix[ipos].ei_block = re2[0].ee_block;
    ix[ipos].ei_leaf_lo = new_leaf;
    ix[ipos].ei_leaf_hi = 0;
    ix[ipos].unused = 0;
    rh->entries++;
    return 0;
}

static void truncate_leaf_entries(const ext4_extent_ops_t *ops, void *ctx,
                                  ext4_ext_hdr_t *h, ext4_ext_t *e,
                                  uint32_t first_logical) {
    uint16_t keep = 0;
    for (uint16_t i = 0; i < h->entries; i++) {
        uint32_t len = e[i].ee_len;
        if (len > 0x8000u) len -= 0x8000u;
        uint32_t start_l = e[i].ee_block;
        uint32_t end_l = start_l + len;

        if (end_l <= first_logical) {
            e[keep++] = e[i];
            continue;
        }
        uint32_t drop_from = (first_logical > start_l) ? first_logical : start_l;
        if (ops->free_blk && e[i].ee_start_hi == 0) {
            for (uint32_t b = drop_from; b < end_l; b++) {
                (void)ops->free_blk(ctx, e[i].ee_start_lo + (b - start_l));
            }
        }
        if (drop_from > start_l) {
            e[i].ee_len = (uint16_t)(drop_from - start_l);
            e[keep++] = e[i];
        }
    }
    h->entries = keep;
}

int ext4_extent_truncate_from(const ext4_extent_ops_t *ops, void *ctx,
                              uint8_t i_block[60], uint32_t block_size,
                              uint32_t first_logical, uint32_t *meta_freed) {
    if (!ops || !ops->rd || !ops->buf || !i_block) return -22;
    ext4_ext_hdr_t *rh = (ext4_ext_hdr_t *)i_block;
    if (rh->magic != EXT4_EXT_MAGIC) return 0;

    if (rh->depth == 0) {
        ext4_ext_t *re = (ext4_ext_t *)(i_block + sizeof(*rh));
        truncate_leaf_entries(ops, ctx, rh, re, first_logical);
        return 0;
    }

    if (rh->depth == 1) {
        ext4_ext_idx_t *ix = (ext4_ext_idx_t *)(i_block + sizeof(*rh));
        uint16_t keep_ix = 0;
        for (uint16_t i = 0; i < rh->entries; i++) {
            uint32_t leaf = ix[i].ei_leaf_lo;
            if (ops->rd(ctx, leaf, ops->buf) < 0) return -5;
            ext4_ext_hdr_t *lh = (ext4_ext_hdr_t *)ops->buf;
            if (lh->magic != EXT4_EXT_MAGIC) continue;
            ext4_ext_t *le = (ext4_ext_t *)(ops->buf + sizeof(*lh));
            truncate_leaf_entries(ops, ctx, lh, le, first_logical);
            if (lh->entries == 0) {
                if (ops->free_blk) (void)ops->free_blk(ctx, leaf);
                if (meta_freed) (*meta_freed)++;
            } else {
                ix[keep_ix] = ix[i];
                ix[keep_ix].ei_block = le[0].ee_block;
                keep_ix++;
                if (ops->wr) write_ext_block(ops, ctx, leaf, ops->buf, block_size);
            }
        }
        rh->entries = keep_ix;
        if (keep_ix == 0 && first_logical == 0) {
            rh->depth = 0;
        }
        return 0;
    }

    return 0;
}
