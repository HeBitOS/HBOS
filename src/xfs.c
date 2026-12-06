/**
 * @file    xfs.c
 * @brief   XFS v5 (CRC) 文件系统完整驱动（挂载 / 读写 / 格式化）
 */
#include "xfs.h"
#include "block.h"
#include "errno.h"
#include "lib/crc32c.h"
#include "rtc.h"
#include "string.h"

static const char *g_xfs_error = "ok";
const char *xfs_last_error(void) { return g_xfs_error; }

static uint8_t g_xfs_blk[4096]  __attribute__((aligned(8)));
static uint8_t g_xfs_io[4096]   __attribute__((aligned(8)));
static uint8_t g_xfs_tmp[4096]  __attribute__((aligned(8)));
static uint8_t g_xfs_dir[4096]  __attribute__((aligned(8)));

/* ── Endian & CRC helpers ───────────────────────────────────── */

static inline uint16_t be16(const void *p) {
    const uint8_t *b = (const uint8_t *)p;
    return (uint16_t)(((uint16_t)b[0] << 8) | b[1]);
}
static inline uint32_t be32(const void *p) {
    const uint8_t *b = (const uint8_t *)p;
    return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) |
           ((uint32_t)b[2] << 8) | b[3];
}
static inline uint64_t be64(const void *p) {
    const uint8_t *b = (const uint8_t *)p;
    return ((uint64_t)be32(b) << 32) | be32(b + 4);
}
static inline void put_be16(void *p, uint16_t v) {
    uint8_t *b = (uint8_t *)p;
    b[0] = (uint8_t)(v >> 8); b[1] = (uint8_t)v;
}
static inline void put_be32(void *p, uint32_t v) {
    uint8_t *b = (uint8_t *)p;
    b[0] = (uint8_t)(v >> 24); b[1] = (uint8_t)(v >> 16);
    b[2] = (uint8_t)(v >> 8);  b[3] = (uint8_t)v;
}
static inline void put_be64(void *p, uint64_t v) {
    uint8_t *b = (uint8_t *)p;
    put_be32(b, (uint32_t)(v >> 32));
    put_be32(b + 4, (uint32_t)v);
}
static inline void put_le32(void *p, uint32_t v) {
    memcpy(p, &v, 4);
}
static void xfs_stamp_crc(void *buf, uint32_t len, uint32_t crc_off) {
    uint8_t *b = (uint8_t *)buf;
    memset(b + crc_off, 0, 4);
    uint32_t c = hbos_crc32c(b, len);
    put_le32(b + crc_off, c);
}
static uint32_t xfs_now(void) {
    uint64_t t = rtc_timestamp();
    return (uint32_t)(t ? t : 1700000000U);
}
static uint8_t xfs_ceil_log2(uint32_t v) {
    uint8_t l = 0;
    uint32_t p = 1;
    while (p < v && l < 31) { p <<= 1; l++; }
    return l;
}

/* ── Block & sector I/O ─────────────────────────────────────── */

static int xfs_read_sec(const xfs_fs_t *fs, uint64_t sec, void *buf) {
    return block_read_sector(fs->partition_lba + (uint32_t)sec, (uint8_t *)buf) == 0 ? 0 : -EIO;
}
static int xfs_write_sec(const xfs_fs_t *fs, uint64_t sec, const void *buf) {
    return block_write_sector(fs->partition_lba + (uint32_t)sec, (const uint8_t *)buf) == 0 ? 0 : -EIO;
}
static int xfs_read_fsblk(const xfs_fs_t *fs, uint64_t fsblk, void *buf) {
    uint32_t spb = fs->block_size / BLOCK_SECTOR_SIZE;
    return block_read_sectors(fs->partition_lba + (uint32_t)(fsblk * spb),
                              (uint8_t *)buf, spb) == 0 ? 0 : -EIO;
}
static int xfs_write_fsblk(const xfs_fs_t *fs, uint64_t fsblk, const void *buf) {
    uint32_t spb = fs->block_size / BLOCK_SECTOR_SIZE;
    return block_write_sectors(fs->partition_lba + (uint32_t)(fsblk * spb),
                               (const uint8_t *)buf, spb) == 0 ? 0 : -EIO;
}

static uint64_t xfs_fsbno_to_linblk(const xfs_fs_t *fs, uint64_t fsbno) {
    uint64_t agno = fsbno >> fs->agblklog;
    uint64_t agblk = fsbno & ((1ULL << fs->agblklog) - 1ULL);
    return agno * (uint64_t)fs->agblocks + agblk;
}
static uint64_t xfs_agblk_to_fsbno(const xfs_fs_t *fs, uint32_t agno, uint32_t agblk) {
    return ((uint64_t)agno << fs->agblklog) | (uint64_t)agblk;
}
static uint64_t xfs_ag_sec(const xfs_fs_t *fs, uint32_t agno, uint32_t sec_idx) {
    uint32_t spb = fs->block_size / BLOCK_SECTOR_SIZE;
    return (uint64_t)agno * (uint64_t)fs->agblocks * spb + sec_idx;
}

/* ── Extent packing & da_hashname ───────────────────────────── */

typedef struct {
    uint64_t startoff;
    uint64_t startblock;
    uint32_t blockcount;
    uint8_t  unwritten;
} xfs_bmbt_rec_t;

static void xfs_unpack_bmbt(const uint8_t *p, xfs_bmbt_rec_t *r) {
    uint64_t l0 = be64(p);
    uint64_t l1 = be64(p + 8);
    r->unwritten  = (uint8_t)((l0 >> 63) & 1U);
    r->startoff   = (l0 >> 9) & ((1ULL << 54) - 1ULL);
    r->startblock = ((l0 & 0x1FFULL) << 43) | (l1 >> 21);
    r->blockcount = (uint32_t)(l1 & ((1ULL << 21) - 1ULL));
}
static void xfs_pack_bmbt(uint8_t *p, const xfs_bmbt_rec_t *r) {
    uint64_t l0 = ((uint64_t)(r->unwritten & 1U) << 63) |
                  ((r->startoff & ((1ULL << 54) - 1ULL)) << 9) |
                  ((r->startblock >> 43) & 0x1FFULL);
    uint64_t l1 = ((r->startblock & ((1ULL << 43) - 1ULL)) << 21) |
                  (r->blockcount & ((1ULL << 21) - 1ULL));
    put_be64(p, l0);
    put_be64(p + 8, l1);
}

static uint32_t xfs_da_hashname(const char *name, uint32_t namelen) {
    uint32_t hash = 0;
    for (uint32_t i = 0; i < namelen; i++) {
        uint8_t c = (uint8_t)name[i];
        hash = c ^ ((hash << 7) | (hash >> 25));
    }
    return hash;
}

/* ── Superblock & Mount ─────────────────────────────────────── */

static int xfs_write_sb_all(xfs_fs_t *fs) {
    put_be64(fs->sb_raw + 0x80, fs->icount);
    put_be64(fs->sb_raw + 0x88, fs->ifree);
    put_be64(fs->sb_raw + 0x90, fs->fdblocks);
    if (fs->is_v5) xfs_stamp_crc(fs->sb_raw, 512, 0xE0);
    uint32_t spb = fs->block_size / BLOCK_SECTOR_SIZE;
    for (uint32_t ag = 0; ag < fs->agcount; ag++) {
        uint64_t sec = (uint64_t)ag * fs->agblocks * spb;
        if (xfs_write_sec(fs, sec, fs->sb_raw) < 0) return -EIO;
    }
    return 0;
}

int xfs_sync(xfs_fs_t *fs) {
    if (!fs || !fs->mounted) return -EINVAL;
    if (fs->read_only) return 0;
    return xfs_write_sb_all(fs);
}

int xfs_mount(uint32_t partition_lba, xfs_fs_t *fs) {
    g_xfs_error = "ok";
    if (!fs) return -EINVAL;
    memset(fs, 0, sizeof(*fs));
    fs->partition_lba = partition_lba;

    if (xfs_read_sec(fs, 0, fs->sb_raw) < 0) {
        g_xfs_error = "io error reading sb";
        return -EIO;
    }
    if (be32(fs->sb_raw + 0x00) != XFS_SB_MAGIC) {
        g_xfs_error = "bad XFS magic";
        return -EINVAL;
    }

    fs->block_size = be32(fs->sb_raw + 0x04);
    fs->dblocks    = be64(fs->sb_raw + 0x08);
    memcpy(fs->uuid, fs->sb_raw + 0x20, 16);
    fs->rootino    = be64(fs->sb_raw + 0x38);
    fs->agblocks   = be32(fs->sb_raw + 0x54);
    fs->agcount    = be32(fs->sb_raw + 0x58);
    uint16_t ver   = be16(fs->sb_raw + 0x64);
    fs->sect_size  = be16(fs->sb_raw + 0x66);
    fs->inode_size = be16(fs->sb_raw + 0x68);
    fs->inopblock  = be16(fs->sb_raw + 0x6A);
    fs->blocklog   = fs->sb_raw[0x78];
    fs->inodelog   = fs->sb_raw[0x7A];
    fs->inopblog   = fs->sb_raw[0x7B];
    fs->agblklog   = fs->sb_raw[0x7C];
    fs->icount     = be64(fs->sb_raw + 0x80);
    fs->ifree      = be64(fs->sb_raw + 0x88);
    fs->fdblocks   = be64(fs->sb_raw + 0x90);

    if (fs->block_size != 4096U || (fs->inode_size != 256U && fs->inode_size != 512U) ||
        fs->agblocks == 0 || fs->agcount == 0) {
        g_xfs_error = "unsupported XFS geometry (need 4K block, 256/512B inode)";
        return -EINVAL;
    }

    uint8_t sver = (uint8_t)(ver & 0x0FU);
    fs->is_v5 = (sver == 5U) ? 1U : 0U;
    uint32_t feat2 = be32(fs->sb_raw + 0xC8);
    uint32_t incompat = fs->is_v5 ? be32(fs->sb_raw + 0xD8) : 0U;
    fs->has_ftype = fs->is_v5 ? ((incompat & 0x01U) != 0) : ((feat2 & 0x200U) != 0);
    /* Write path targets standard v5 without rmapbt/reflink/finobt; keep complex v4/reflink RO. */
    uint32_t ro_compat = fs->is_v5 ? be32(fs->sb_raw + 0xD4) : 0U;
    fs->read_only = (!fs->is_v5 || (ro_compat & 0x07U) != 0) ? 1U : 0U;
    fs->mounted = 1;
    return 0;
}

/* ── Inode Read/Write ───────────────────────────────────────── */

static uint32_t xfs_dfork_off(const xfs_fs_t *fs, const xfs_inode_t *ino) {
    (void)ino;
    return fs->is_v5 ? 0xB0U : 0x64U;
}
static uint32_t xfs_dfork_bytes(const xfs_fs_t *fs, const xfs_inode_t *ino) {
    uint32_t off = xfs_dfork_off(fs, ino);
    uint8_t fk = ino->raw[0x52U]; /* di_forkoff in 8B units */
    uint32_t end = fk ? (off + (uint32_t)fk * 8U) : fs->inode_size;
    return end > off ? (end - off) : 0U;
}

static void xfs_ino_to_loc(const xfs_fs_t *fs, uint64_t ino,
                           uint64_t *out_linblk, uint32_t *out_idx) {
    uint32_t agno  = (uint32_t)(ino >> (fs->agblklog + fs->inopblog));
    uint32_t agblk = (uint32_t)((ino >> fs->inopblog) & ((1ULL << fs->agblklog) - 1ULL));
    *out_linblk = (uint64_t)agno * (uint64_t)fs->agblocks + agblk;
    *out_idx = (uint32_t)(ino & ((1ULL << fs->inopblog) - 1ULL));
}

int xfs_read_inode(xfs_fs_t *fs, uint64_t ino, xfs_inode_t *out) {
    if (!fs || !fs->mounted || !out || !ino) return -EINVAL;
    uint64_t blk; uint32_t idx;
    xfs_ino_to_loc(fs, ino, &blk, &idx);
    if (xfs_read_fsblk(fs, blk, g_xfs_blk) < 0) return -EIO;
    const uint8_t *raw = g_xfs_blk + idx * fs->inode_size;
    if (be16(raw) != XFS_DINODE_MAGIC) return -ENOENT;
    memset(out, 0, sizeof(*out));
    memcpy(out->raw, raw, fs->inode_size);
    out->ino       = ino;
    out->mode      = be16(raw + 0x02);
    out->version   = raw[0x04];
    out->format    = raw[0x05];
    out->nlink     = (out->version >= 2) ? be32(raw + 0x10) : be16(raw + 0x06);
    out->atime_sec = be32(raw + 0x20);
    out->mtime_sec = be32(raw + 0x28);
    out->ctime_sec = be32(raw + 0x30);
    out->size      = be64(raw + 0x38);
    out->nblocks   = be64(raw + 0x40);
    out->nextents  = be32(raw + 0x4C);
    out->gen       = be32(raw + 0x5C);
    return 0;
}

int xfs_write_inode(xfs_fs_t *fs, uint64_t ino, const xfs_inode_t *inode) {
    if (!fs || !fs->mounted || !inode || !ino) return -EINVAL;
    if (fs->read_only) return -EROFS;
    uint64_t blk; uint32_t idx;
    xfs_ino_to_loc(fs, ino, &blk, &idx);
    if (xfs_read_fsblk(fs, blk, g_xfs_blk) < 0) return -EIO;
    uint8_t *raw = g_xfs_blk + idx * fs->inode_size;
    memcpy(raw, inode->raw, fs->inode_size);
    put_be16(raw + 0x00, XFS_DINODE_MAGIC);
    put_be16(raw + 0x02, inode->mode);
    raw[0x04] = inode->version ? inode->version : (fs->is_v5 ? 3U : 2U);
    raw[0x05] = inode->format;
    raw[0x53] = XFS_FMT_EXTENTS;
    put_be32(raw + 0x10, inode->nlink);
    put_be32(raw + 0x20, inode->atime_sec);
    put_be32(raw + 0x28, inode->mtime_sec);
    put_be32(raw + 0x30, inode->ctime_sec);
    put_be64(raw + 0x38, inode->size);
    put_be64(raw + 0x40, inode->nblocks);
    put_be32(raw + 0x4C, inode->nextents);
    put_be32(raw + 0x5C, inode->gen);
    put_be32(raw + 0x60, 0xFFFFFFFFU);
    if (raw[0x04] >= 3U) {
        put_be64(raw + 0x98, ino);
        memcpy(raw + 0xA0, fs->uuid, 16);
        xfs_stamp_crc(raw, fs->inode_size, 0x64);
    }
    return xfs_write_fsblk(fs, blk, g_xfs_blk);
}

static void xfs_touch_ino(xfs_inode_t *ino, int touch_ctime) {
    uint32_t now = xfs_now();
    ino->mtime_sec = now;
    if (touch_ctime) ino->ctime_sec = now;
}

/* ── Block & Inode Allocators (AG BNO/CNT/INOBT) ────────────── */

static void xfs_btree_sblock_init(uint8_t *buf, uint32_t magic, uint16_t level,
                                  uint16_t numrecs, uint64_t blkno,
                                  const uint8_t uuid[16], uint32_t owner_ag) {
    memset(buf, 0, 4096);
    put_be32(buf + 0x00, magic);
    put_be16(buf + 0x04, level);
    put_be16(buf + 0x06, numrecs);
    put_be32(buf + 0x08, 0xFFFFFFFFU);
    put_be32(buf + 0x0C, 0xFFFFFFFFU);
    put_be64(buf + 0x10, blkno);
    memcpy(buf + 0x20, uuid, 16);
    put_be32(buf + 0x30, owner_ag);
}

static uint64_t xfs_alloc_blocks_contig(xfs_fs_t *fs, uint32_t count) {
    if (!fs || fs->read_only || !count) return 0;
    uint32_t spb = fs->block_size / BLOCK_SECTOR_SIZE;
    for (uint32_t ag = 0; ag < fs->agcount; ag++) {
        uint8_t agf[512];
        if (xfs_read_sec(fs, xfs_ag_sec(fs, ag, 1), agf) < 0) continue;
        if (be32(agf + 0x00) != XFS_AGF_MAGIC) continue;
        uint32_t bnoroot = be32(agf + 0x10);
        uint32_t cntroot = be32(agf + 0x14);
        uint32_t bnolevel = be32(agf + 0x1C);
        uint32_t freeblks = be32(agf + 0x34);
        if (freeblks < count || bnolevel != 1U) continue;

        uint64_t bno_lin = (uint64_t)ag * fs->agblocks + bnoroot;
        uint64_t cnt_lin = (uint64_t)ag * fs->agblocks + cntroot;
        if (xfs_read_fsblk(fs, bno_lin, g_xfs_blk) < 0) continue;
        if (xfs_read_fsblk(fs, cnt_lin, g_xfs_tmp) < 0) continue;

        uint16_t nrec = be16(g_xfs_blk + 0x06);
        uint32_t pick_sb = 0, pick_len = 0;
        int found = 0;
        for (uint16_t i = 0; i < nrec; i++) {
            uint32_t sb = be32(g_xfs_blk + 56 + i * 8);
            uint32_t ln = be32(g_xfs_blk + 56 + i * 8 + 4);
            if (ln >= count) {
                pick_sb = sb; pick_len = ln;
                if (ln == count) {
                    for (uint16_t j = i; j + 1 < nrec; j++)
                        memcpy(g_xfs_blk + 56 + j * 8, g_xfs_blk + 56 + (j + 1) * 8, 8);
                    put_be16(g_xfs_blk + 0x06, (uint16_t)(nrec - 1U));
                } else {
                    put_be32(g_xfs_blk + 56 + i * 8, sb + count);
                    put_be32(g_xfs_blk + 56 + i * 8 + 4, ln - count);
                }
                found = 1;
                break;
            }
        }
        if (!found) continue;

        /* Update CNT btree matching entry (sorted by length, startblock) */
        uint16_t cn = be16(g_xfs_tmp + 0x06);
        for (uint16_t i = 0; i < cn; i++) {
            uint32_t csb = be32(g_xfs_tmp + 56 + i * 8);
            uint32_t cln = be32(g_xfs_tmp + 56 + i * 8 + 4);
            if (csb == pick_sb && cln == pick_len) {
                for (uint16_t j = i; j + 1 < cn; j++)
                    memcpy(g_xfs_tmp + 56 + j * 8, g_xfs_tmp + 56 + (j + 1) * 8, 8);
                cn--;
                if (pick_len > count) {
                    uint32_t ns = pick_sb + count, nl = pick_len - count;
                    uint16_t pos = 0;
                    while (pos < cn) {
                        uint32_t pl = be32(g_xfs_tmp + 56 + pos * 8 + 4);
                        uint32_t ps = be32(g_xfs_tmp + 56 + pos * 8);
                        if (pl > nl || (pl == nl && ps > ns)) break;
                        pos++;
                    }
                    for (uint16_t j = cn; j > pos; j--)
                        memcpy(g_xfs_tmp + 56 + j * 8, g_xfs_tmp + 56 + (j - 1) * 8, 8);
                    put_be32(g_xfs_tmp + 56 + pos * 8, ns);
                    put_be32(g_xfs_tmp + 56 + pos * 8 + 4, nl);
                    cn++;
                }
                put_be16(g_xfs_tmp + 0x06, cn);
                break;
            }
        }
        uint32_t longest = 0;
        for (uint16_t i = 0; i < cn; i++) {
            uint32_t cl = be32(g_xfs_tmp + 56 + i * 8 + 4);
            if (cl > longest) longest = cl;
        }
        xfs_stamp_crc(g_xfs_blk, fs->block_size, 0x34);
        xfs_stamp_crc(g_xfs_tmp, fs->block_size, 0x34);
        if (xfs_write_fsblk(fs, bno_lin, g_xfs_blk) < 0) return 0;
        if (xfs_write_fsblk(fs, cnt_lin, g_xfs_tmp) < 0) return 0;

        put_be32(agf + 0x34, freeblks - count);
        put_be32(agf + 0x38, longest);
        xfs_stamp_crc(agf, 512, 0xD8);
        (void)spb;
        if (xfs_write_sec(fs, xfs_ag_sec(fs, ag, 1), agf) < 0) return 0;
        if (fs->fdblocks >= count) fs->fdblocks -= count;
        return xfs_agblk_to_fsbno(fs, ag, pick_sb);
    }
    return 0;
}

static int xfs_free_blocks_contig(xfs_fs_t *fs, uint64_t fsbno, uint32_t count) {
    if (!fs || fs->read_only || !count) return -EINVAL;
    uint32_t ag = (uint32_t)(fsbno >> fs->agblklog);
    uint32_t agblk = (uint32_t)(fsbno & ((1ULL << fs->agblklog) - 1ULL));
    if (ag >= fs->agcount) return -EINVAL;

    uint8_t agf[512];
    if (xfs_read_sec(fs, xfs_ag_sec(fs, ag, 1), agf) < 0) return -EIO;
    uint32_t bnoroot = be32(agf + 0x10);
    uint32_t cntroot = be32(agf + 0x14);
    uint32_t freeblks = be32(agf + 0x34);
    uint64_t bno_lin = (uint64_t)ag * fs->agblocks + bnoroot;
    uint64_t cnt_lin = (uint64_t)ag * fs->agblocks + cntroot;
    if (xfs_read_fsblk(fs, bno_lin, g_xfs_blk) < 0) return -EIO;
    if (xfs_read_fsblk(fs, cnt_lin, g_xfs_tmp) < 0) return -EIO;

    uint16_t nrec = be16(g_xfs_blk + 0x06);
    uint16_t max_r = (uint16_t)((fs->block_size - 56U) / 8U);
    uint16_t pos = 0;
    while (pos < nrec && be32(g_xfs_blk + 56 + pos * 8) < agblk) pos++;

    uint32_t ins_sb = agblk, ins_len = count;
    int merged_left = 0;
    if (pos > 0) {
        uint32_t ps = be32(g_xfs_blk + 56 + (pos - 1) * 8);
        uint32_t pl = be32(g_xfs_blk + 56 + (pos - 1) * 8 + 4);
        if (ps + pl == agblk) {
            ins_sb = ps; ins_len = pl + count;
            put_be32(g_xfs_blk + 56 + (pos - 1) * 8 + 4, ins_len);
            merged_left = 1;
            /* remove old (ps, pl) from cnt */
            uint16_t cn = be16(g_xfs_tmp + 0x06);
            for (uint16_t i = 0; i < cn; i++) {
                if (be32(g_xfs_tmp + 56 + i * 8) == ps &&
                    be32(g_xfs_tmp + 56 + i * 8 + 4) == pl) {
                    for (uint16_t j = i; j + 1 < cn; j++)
                        memcpy(g_xfs_tmp + 56 + j * 8, g_xfs_tmp + 56 + (j + 1) * 8, 8);
                    put_be16(g_xfs_tmp + 0x06, (uint16_t)(cn - 1U));
                    break;
                }
            }
            pos--;
        }
    }
    if (!merged_left && nrec < max_r) {
        for (uint16_t j = nrec; j > pos; j--)
            memcpy(g_xfs_blk + 56 + j * 8, g_xfs_blk + 56 + (j - 1) * 8, 8);
        put_be32(g_xfs_blk + 56 + pos * 8, ins_sb);
        put_be32(g_xfs_blk + 56 + pos * 8 + 4, ins_len);
        nrec++;
        put_be16(g_xfs_blk + 0x06, nrec);
    }
    /* Coalesce right neighbor if contiguous */
    if (pos + 1 < nrec) {
        uint32_t rs = be32(g_xfs_blk + 56 + (pos + 1) * 8);
        uint32_t rl = be32(g_xfs_blk + 56 + (pos + 1) * 8 + 4);
        if (ins_sb + ins_len == rs) {
            ins_len += rl;
            put_be32(g_xfs_blk + 56 + pos * 8 + 4, ins_len);
            for (uint16_t j = pos + 1; j + 1 < nrec; j++)
                memcpy(g_xfs_blk + 56 + j * 8, g_xfs_blk + 56 + (j + 1) * 8, 8);
            nrec--;
            put_be16(g_xfs_blk + 0x06, nrec);
            uint16_t cn = be16(g_xfs_tmp + 0x06);
            for (uint16_t i = 0; i < cn; i++) {
                if (be32(g_xfs_tmp + 56 + i * 8) == rs &&
                    be32(g_xfs_tmp + 56 + i * 8 + 4) == rl) {
                    for (uint16_t j = i; j + 1 < cn; j++)
                        memcpy(g_xfs_tmp + 56 + j * 8, g_xfs_tmp + 56 + (j + 1) * 8, 8);
                    put_be16(g_xfs_tmp + 0x06, (uint16_t)(cn - 1U));
                    break;
                }
            }
        }
    }
    /* Insert merged (ins_sb, ins_len) into cnt */
    uint16_t cn = be16(g_xfs_tmp + 0x06);
    if (cn < max_r) {
        uint16_t cpos = 0;
        while (cpos < cn) {
            uint32_t cl = be32(g_xfs_tmp + 56 + cpos * 8 + 4);
            uint32_t cs = be32(g_xfs_tmp + 56 + cpos * 8);
            if (cl > ins_len || (cl == ins_len && cs > ins_sb)) break;
            cpos++;
        }
        for (uint16_t j = cn; j > cpos; j--)
            memcpy(g_xfs_tmp + 56 + j * 8, g_xfs_tmp + 56 + (j - 1) * 8, 8);
        put_be32(g_xfs_tmp + 56 + cpos * 8, ins_sb);
        put_be32(g_xfs_tmp + 56 + cpos * 8 + 4, ins_len);
        cn++;
        put_be16(g_xfs_tmp + 0x06, cn);
    }
    uint32_t longest = 0;
    for (uint16_t i = 0; i < cn; i++) {
        uint32_t cl = be32(g_xfs_tmp + 56 + i * 8 + 4);
        if (cl > longest) longest = cl;
    }
    xfs_stamp_crc(g_xfs_blk, fs->block_size, 0x34);
    xfs_stamp_crc(g_xfs_tmp, fs->block_size, 0x34);
    (void)xfs_write_fsblk(fs, bno_lin, g_xfs_blk);
    (void)xfs_write_fsblk(fs, cnt_lin, g_xfs_tmp);
    put_be32(agf + 0x34, freeblks + count);
    put_be32(agf + 0x38, longest);
    xfs_stamp_crc(agf, 512, 0xD8);
    (void)xfs_write_sec(fs, xfs_ag_sec(fs, ag, 1), agf);
    fs->fdblocks += count;
    return 0;
}

static uint64_t xfs_alloc_inode(xfs_fs_t *fs) {
    if (!fs || fs->read_only) return 0;
    uint32_t blks_per_chunk = 64U / fs->inopblock;

    for (uint32_t ag = 0; ag < fs->agcount; ag++) {
        uint8_t agi[512];
        if (xfs_read_sec(fs, xfs_ag_sec(fs, ag, 2), agi) < 0) continue;
        if (be32(agi + 0x00) != XFS_AGI_MAGIC) continue;
        uint32_t ibtroot = be32(agi + 0x14);
        uint32_t ibtlvl  = be32(agi + 0x18);
        uint32_t ag_cnt  = be32(agi + 0x10);
        uint32_t ag_free = be32(agi + 0x1C);
        if (ibtlvl != 1U) continue;

        uint64_t ibt_lin = (uint64_t)ag * fs->agblocks + ibtroot;
        if (xfs_read_fsblk(fs, ibt_lin, g_xfs_tmp) < 0) continue;
        uint16_t nrec = be16(g_xfs_tmp + 0x06);

        for (uint16_t r = 0; r < nrec; r++) {
            uint8_t *rec = g_xfs_tmp + 56 + r * 16;
            uint32_t startino = be32(rec + 0);
            uint8_t  freecount = rec[7];
            uint64_t free_mask = be64(rec + 8);
            if (freecount == 0 || free_mask == 0) continue;

            int bit = __builtin_ctzll(free_mask);
            free_mask &= ~(1ULL << bit);
            rec[7] = (uint8_t)(freecount - 1U);
            put_be64(rec + 8, free_mask);
            xfs_stamp_crc(g_xfs_tmp, fs->block_size, 0x34);
            if (xfs_write_fsblk(fs, ibt_lin, g_xfs_tmp) < 0) return 0;

            uint32_t agino = startino + (uint32_t)bit;
            put_be32(agi + 0x1C, ag_free - 1U);
            put_be32(agi + 0x20, agino);
            xfs_stamp_crc(agi, 512, 0x138);
            (void)xfs_write_sec(fs, xfs_ag_sec(fs, ag, 2), agi);
            if (fs->ifree) fs->ifree--;
            (void)xfs_write_sb_all(fs);
            return ((uint64_t)ag << (fs->agblklog + fs->inopblog)) | agino;
        }

        /* No free inodes in existing chunks in this AG: allocate a 64-inode chunk */
        uint16_t max_r = (uint16_t)((fs->block_size - 56U) / 16U);
        if (nrec < max_r) {
            uint64_t c_fsbno = xfs_alloc_blocks_contig(fs, blks_per_chunk);
            if (c_fsbno) {
                uint32_t cag = (uint32_t)(c_fsbno >> fs->agblklog);
                uint32_t cagblk = (uint32_t)(c_fsbno & ((1ULL << fs->agblklog) - 1ULL));
                uint32_t startino = cagblk << fs->inopblog;
                uint64_t c_lin = (uint64_t)cag * fs->agblocks + cagblk;
                for (uint32_t b = 0; b < blks_per_chunk; b++) {
                    memset(g_xfs_blk, 0, fs->block_size);
                    for (uint32_t s = 0; s < fs->inopblock; s++) {
                        uint8_t *raw = g_xfs_blk + s * fs->inode_size;
                        uint64_t full_ino = ((uint64_t)cag << (fs->agblklog + fs->inopblog)) |
                                            (startino + b * fs->inopblock + s);
                        put_be16(raw, XFS_DINODE_MAGIC);
                        raw[0x04] = 3U;
                        raw[0x53] = XFS_FMT_EXTENTS;
                        put_be32(raw + 0x60, 0xFFFFFFFFU);
                        put_be64(raw + 0x98, full_ino);
                        memcpy(raw + 0xA0, fs->uuid, 16);
                        xfs_stamp_crc(raw, fs->inode_size, 0x64);
                    }
                    (void)xfs_write_fsblk(fs, c_lin + b, g_xfs_blk);
                }
                if (cag != ag) {
                    (void)xfs_read_sec(fs, xfs_ag_sec(fs, cag, 2), agi);
                    ibtroot = be32(agi + 0x14);
                    ag_cnt = be32(agi + 0x10);
                    ag_free = be32(agi + 0x1C);
                    ibt_lin = (uint64_t)cag * fs->agblocks + ibtroot;
                    (void)xfs_read_fsblk(fs, ibt_lin, g_xfs_tmp);
                    nrec = be16(g_xfs_tmp + 0x06);
                }
                uint16_t pos = 0;
                while (pos < nrec && be32(g_xfs_tmp + 56 + pos * 16) < startino) pos++;
                for (uint16_t j = nrec; j > pos; j--)
                    memcpy(g_xfs_tmp + 56 + j * 16, g_xfs_tmp + 56 + (j - 1) * 16, 16);
                uint8_t *rec = g_xfs_tmp + 56 + pos * 16;
                put_be32(rec + 0, startino);
                put_be16(rec + 4, 0);
                rec[6] = 64U;
                rec[7] = 63U;
                put_be64(rec + 8, ~1ULL);
                put_be16(g_xfs_tmp + 0x06, (uint16_t)(nrec + 1U));
                xfs_stamp_crc(g_xfs_tmp, fs->block_size, 0x34);
                (void)xfs_write_fsblk(fs, ibt_lin, g_xfs_tmp);

                put_be32(agi + 0x10, ag_cnt + 64U);
                put_be32(agi + 0x1C, ag_free + 63U);
                put_be32(agi + 0x20, startino);
                xfs_stamp_crc(agi, 512, 0x138);
                (void)xfs_write_sec(fs, xfs_ag_sec(fs, cag, 2), agi);
                fs->icount += 64ULL;
                fs->ifree += 63ULL;
                (void)xfs_write_sb_all(fs);
                return ((uint64_t)cag << (fs->agblklog + fs->inopblog)) | startino;
            }
        }
    }
    return 0;
}

static int xfs_free_inode(xfs_fs_t *fs, uint64_t ino) {
    if (!fs || fs->read_only || !ino) return -EINVAL;
    uint32_t ag = (uint32_t)(ino >> (fs->agblklog + fs->inopblog));
    uint32_t agino = (uint32_t)(ino & ((1ULL << (fs->agblklog + fs->inopblog)) - 1ULL));
    if (ag >= fs->agcount) return -EINVAL;

    uint8_t agi[512];
    if (xfs_read_sec(fs, xfs_ag_sec(fs, ag, 2), agi) < 0) return -EIO;
    uint32_t ibtroot = be32(agi + 0x14);
    uint32_t ag_free = be32(agi + 0x1C);
    uint64_t ibt_lin = (uint64_t)ag * fs->agblocks + ibtroot;
    if (xfs_read_fsblk(fs, ibt_lin, g_xfs_tmp) < 0) return -EIO;

    uint16_t nrec = be16(g_xfs_tmp + 0x06);
    for (uint16_t r = 0; r < nrec; r++) {
        uint8_t *rec = g_xfs_tmp + 56 + r * 16;
        uint32_t startino = be32(rec + 0);
        if (agino >= startino && agino < startino + 64U) {
            uint32_t bit = agino - startino;
            uint64_t mask = be64(rec + 8);
            if (!(mask & (1ULL << bit))) {
                mask |= (1ULL << bit);
                put_be64(rec + 8, mask);
                rec[7] = (uint8_t)(rec[7] + 1U);
                xfs_stamp_crc(g_xfs_tmp, fs->block_size, 0x34);
                (void)xfs_write_fsblk(fs, ibt_lin, g_xfs_tmp);
                put_be32(agi + 0x1C, ag_free + 1U);
                xfs_stamp_crc(agi, 512, 0x138);
                (void)xfs_write_sec(fs, xfs_ag_sec(fs, ag, 2), agi);
                fs->ifree++;
                (void)xfs_write_sb_all(fs);
            }
            return 0;
        }
    }
    return -ENOENT;
}

/* ── Data Fork Extent Mapping / Insert / Truncate ───────────── */

static uint64_t xfs_map_extent(const xfs_fs_t *fs, const xfs_inode_t *ino,
                               uint64_t logical_blk) {
    uint32_t off = xfs_dfork_off(fs, ino);
    if (ino->format == XFS_FMT_EXTENTS) {
        const uint8_t *recs = ino->raw + off;
        for (uint32_t i = 0; i < ino->nextents; i++) {
            xfs_bmbt_rec_t r;
            xfs_unpack_bmbt(recs + i * 16U, &r);
            if (logical_blk >= r.startoff && logical_blk < r.startoff + r.blockcount) {
                if (r.unwritten) return 0;
                return xfs_fsbno_to_linblk(fs, r.startblock + (logical_blk - r.startoff));
            }
        }
        return 0;
    }
    if (ino->format == XFS_FMT_BTREE) {
        const uint8_t *root = ino->raw + off;
        uint16_t level = be16(root + 0);
        uint16_t nrecs = be16(root + 2);
        const uint8_t *cur = root + 4;
        uint32_t key_sz = 8U * nrecs; (void)key_sz;
        uint32_t max_root = (xfs_dfork_bytes(fs, ino) - 4U) / 16U;
        if (level == 0) return 0;
        int pick = -1;
        for (uint16_t i = 0; i < nrecs; i++) {
            if (be64(cur + i * 8U) <= logical_blk) pick = (int)i;
        }
        if (pick < 0) return 0;
        uint64_t fsbno = be64(cur + max_root * 8U + (uint32_t)pick * 8U);
        uint64_t lin = xfs_fsbno_to_linblk(fs, fsbno);
        while (level > 1) {
            if (xfs_read_fsblk(fs, lin, g_xfs_tmp) < 0) return 0;
            level = be16(g_xfs_tmp + 4);
            nrecs = be16(g_xfs_tmp + 6);
            uint32_t hsz = fs->is_v5 ? 72U : 24U;
            uint32_t maxp = (fs->block_size - hsz) / 16U;
            int p = -1;
            for (uint16_t i = 0; i < nrecs; i++) {
                if (be64(g_xfs_tmp + hsz + i * 8U) <= logical_blk) p = (int)i;
            }
            if (p < 0) return 0;
            lin = xfs_fsbno_to_linblk(fs, be64(g_xfs_tmp + hsz + maxp * 8U + (uint32_t)p * 8U));
        }
        if (xfs_read_fsblk(fs, lin, g_xfs_tmp) < 0) return 0;
        nrecs = be16(g_xfs_tmp + 6);
        uint32_t hsz = fs->is_v5 ? 72U : 24U;
        for (uint16_t i = 0; i < nrecs; i++) {
            xfs_bmbt_rec_t r;
            xfs_unpack_bmbt(g_xfs_tmp + hsz + i * 16U, &r);
            if (logical_blk >= r.startoff && logical_blk < r.startoff + r.blockcount) {
                if (r.unwritten) return 0;
                return xfs_fsbno_to_linblk(fs, r.startblock + (logical_blk - r.startoff));
            }
        }
    }
    return 0;
}

static int xfs_insert_extent(xfs_fs_t *fs, xfs_inode_t *ino,
                             uint64_t logical_blk, uint64_t fsbno) {
    uint32_t off = xfs_dfork_off(fs, ino);
    uint32_t max_inline = xfs_dfork_bytes(fs, ino) / 16U;

    if (ino->format == XFS_FMT_LOCAL) ino->format = XFS_FMT_EXTENTS;

    if (ino->format == XFS_FMT_EXTENTS) {
        uint8_t *recs = ino->raw + off;
        for (uint32_t i = 0; i < ino->nextents; i++) {
            xfs_bmbt_rec_t r;
            xfs_unpack_bmbt(recs + i * 16U, &r);
            if (!r.unwritten && r.startoff + r.blockcount == logical_blk &&
                r.startblock + r.blockcount == fsbno &&
                r.blockcount < ((1U << 21) - 1U)) {
                r.blockcount++;
                xfs_pack_bmbt(recs + i * 16U, &r);
                ino->nblocks++;
                return 0;
            }
        }
        if (ino->nextents < max_inline) {
            uint32_t pos = 0;
            while (pos < ino->nextents) {
                xfs_bmbt_rec_t r;
                xfs_unpack_bmbt(recs + pos * 16U, &r);
                if (r.startoff > logical_blk) break;
                pos++;
            }
            for (uint32_t j = ino->nextents; j > pos; j--)
                memcpy(recs + j * 16U, recs + (j - 1U) * 16U, 16U);
            xfs_bmbt_rec_t nr = { logical_blk, fsbno, 1U, 0 };
            xfs_pack_bmbt(recs + pos * 16U, &nr);
            ino->nextents++;
            ino->nblocks++;
            return 0;
        }

        /* Overflow inline extents: promote to B+tree (1 leaf block BMA3) */
        uint64_t l_fsbno = xfs_alloc_blocks_contig(fs, 1U);
        if (!l_fsbno) return -ENOSPC;
        uint64_t l_lin = xfs_fsbno_to_linblk(fs, l_fsbno);
        memset(g_xfs_tmp, 0, fs->block_size);
        put_be32(g_xfs_tmp + 0x00, XFS_BMAP_CRC_MAGIC);
        put_be16(g_xfs_tmp + 0x04, 0);
        put_be16(g_xfs_tmp + 0x06, (uint16_t)ino->nextents);
        put_be64(g_xfs_tmp + 0x08, 0xFFFFFFFFFFFFFFFFULL);
        put_be64(g_xfs_tmp + 0x10, 0xFFFFFFFFFFFFFFFFULL);
        put_be64(g_xfs_tmp + 0x18, l_lin * (fs->block_size / 512U));
        memcpy(g_xfs_tmp + 0x28, fs->uuid, 16);
        put_be64(g_xfs_tmp + 0x38, ino->ino);
        memcpy(g_xfs_tmp + 72U, recs, ino->nextents * 16U);

        xfs_bmbt_rec_t first_r;
        xfs_unpack_bmbt(g_xfs_tmp + 72U, &first_r);

        uint32_t max_r = (xfs_dfork_bytes(fs, ino) - 4U) / 16U;
        memset(recs, 0, xfs_dfork_bytes(fs, ino));
        put_be16(recs + 0, 1); /* level = 1 */
        put_be16(recs + 2, 1); /* numrecs = 1 */
        put_be64(recs + 4, first_r.startoff);
        put_be64(recs + 4 + max_r * 8U, l_fsbno);
        ino->format = XFS_FMT_BTREE;
        ino->nblocks++; /* +1 bmbt block */

        /* Now insert new record into leaf block */
        uint16_t lpos = (uint16_t)ino->nextents;
        while (lpos > 0) {
            xfs_bmbt_rec_t r;
            xfs_unpack_bmbt(g_xfs_tmp + 72U + (lpos - 1U) * 16U, &r);
            if (r.startoff <= logical_blk) break;
            memcpy(g_xfs_tmp + 72U + lpos * 16U, g_xfs_tmp + 72U + (lpos - 1U) * 16U, 16U);
            lpos--;
        }
        xfs_bmbt_rec_t nr = { logical_blk, fsbno, 1U, 0 };
        xfs_pack_bmbt(g_xfs_tmp + 72U + lpos * 16U, &nr);
        put_be16(g_xfs_tmp + 0x06, (uint16_t)(ino->nextents + 1U));
        xfs_stamp_crc(g_xfs_tmp, fs->block_size, 0x20);
        if (xfs_write_fsblk(fs, l_lin, g_xfs_tmp) < 0) return -EIO;
        ino->nextents++;
        ino->nblocks++;
        return 0;
    }

    if (ino->format == XFS_FMT_BTREE) {
        uint8_t *root = ino->raw + off;
        uint16_t level = be16(root + 0);
        uint16_t nrecs = be16(root + 2);
        uint32_t max_r = (xfs_dfork_bytes(fs, ino) - 4U) / 16U;
        if (level != 1U || nrecs == 0) return -EFBIG;
        uint64_t l_fsbno = be64(root + 4 + max_r * 8U + (nrecs - 1U) * 8U);
        uint64_t l_lin = xfs_fsbno_to_linblk(fs, l_fsbno);
        if (xfs_read_fsblk(fs, l_lin, g_xfs_tmp) < 0) return -EIO;
        uint16_t ln = be16(g_xfs_tmp + 0x06);
        uint8_t *lrecs = g_xfs_tmp + 72U;
        for (uint16_t i = 0; i < ln; i++) {
            xfs_bmbt_rec_t r;
            xfs_unpack_bmbt(lrecs + i * 16U, &r);
            if (!r.unwritten && r.startoff + r.blockcount == logical_blk &&
                r.startblock + r.blockcount == fsbno) {
                r.blockcount++;
                xfs_pack_bmbt(lrecs + i * 16U, &r);
                xfs_stamp_crc(g_xfs_tmp, fs->block_size, 0x20);
                if (xfs_write_fsblk(fs, l_lin, g_xfs_tmp) < 0) return -EIO;
                ino->nblocks++;
                return 0;
            }
        }
        uint16_t max_leaf = (uint16_t)((fs->block_size - 72U) / 16U);
        if (ln >= max_leaf) return -EFBIG;
        uint16_t pos = 0;
        while (pos < ln) {
            xfs_bmbt_rec_t r;
            xfs_unpack_bmbt(lrecs + pos * 16U, &r);
            if (r.startoff > logical_blk) break;
            pos++;
        }
        for (uint16_t j = ln; j > pos; j--)
            memcpy(lrecs + j * 16U, lrecs + (j - 1U) * 16U, 16U);
        xfs_bmbt_rec_t nr = { logical_blk, fsbno, 1U, 0 };
        xfs_pack_bmbt(lrecs + pos * 16U, &nr);
        put_be16(g_xfs_tmp + 0x06, (uint16_t)(ln + 1U));
        xfs_stamp_crc(g_xfs_tmp, fs->block_size, 0x20);
        if (xfs_write_fsblk(fs, l_lin, g_xfs_tmp) < 0) return -EIO;
        ino->nextents++;
        ino->nblocks++;
        return 0;
    }
    return -EIO;
}

static void xfs_free_all_data_blocks(xfs_fs_t *fs, xfs_inode_t *ino) {
    uint32_t off = xfs_dfork_off(fs, ino);
    if (ino->format == XFS_FMT_EXTENTS) {
        const uint8_t *recs = ino->raw + off;
        for (uint32_t i = 0; i < ino->nextents; i++) {
            xfs_bmbt_rec_t r;
            xfs_unpack_bmbt(recs + i * 16U, &r);
            if (r.blockcount) (void)xfs_free_blocks_contig(fs, r.startblock, r.blockcount);
        }
        memset(ino->raw + off, 0, xfs_dfork_bytes(fs, ino));
        ino->nextents = 0;
        ino->nblocks = 0;
    } else if (ino->format == XFS_FMT_BTREE) {
        const uint8_t *root = ino->raw + off;
        uint16_t nrecs = be16(root + 2);
        uint32_t max_r = (xfs_dfork_bytes(fs, ino) - 4U) / 16U;
        for (uint16_t p = 0; p < nrecs; p++) {
            uint64_t l_fsbno = be64(root + 4 + max_r * 8U + p * 8U);
            uint64_t l_lin = xfs_fsbno_to_linblk(fs, l_fsbno);
            if (xfs_read_fsblk(fs, l_lin, g_xfs_tmp) == 0) {
                uint16_t ln = be16(g_xfs_tmp + 0x06);
                for (uint16_t i = 0; i < ln; i++) {
                    xfs_bmbt_rec_t r;
                    xfs_unpack_bmbt(g_xfs_tmp + 72U + i * 16U, &r);
                    if (r.blockcount) (void)xfs_free_blocks_contig(fs, r.startblock, r.blockcount);
                }
            }
            (void)xfs_free_blocks_contig(fs, l_fsbno, 1U);
        }
        memset(ino->raw + off, 0, xfs_dfork_bytes(fs, ino));
        ino->format = XFS_FMT_EXTENTS;
        ino->nextents = 0;
        ino->nblocks = 0;
    }
}

/* ── Regular File Read/Write/Truncate ───────────────────────── */

int xfs_read_file(xfs_fs_t *fs, const xfs_inode_t *inode, uint64_t offset,
                  uint8_t *buf, uint32_t count) {
    if (!fs || !fs->mounted || !inode || !buf) return -EINVAL;
    if (offset >= inode->size) return 0;
    uint64_t rem = inode->size - offset;
    if (count > rem) count = (uint32_t)rem;

    uint32_t done = 0;
    while (done < count) {
        uint64_t abs = offset + done;
        uint64_t bidx = abs / fs->block_size;
        uint32_t boff = (uint32_t)(abs % fs->block_size);
        uint32_t chunk = fs->block_size - boff;
        if (chunk > count - done) chunk = count - done;
        uint64_t phys = xfs_map_extent(fs, inode, bidx);
        if (!phys) {
            memset(buf + done, 0, chunk);
        } else {
            if (xfs_read_fsblk(fs, phys, g_xfs_io) < 0) return done ? (int)done : -EIO;
            memcpy(buf + done, g_xfs_io + boff, chunk);
        }
        done += chunk;
    }
    return (int)done;
}

int xfs_write_file(xfs_fs_t *fs, uint64_t ino_num, uint64_t offset,
                   const uint8_t *buf, uint32_t count) {
    if (!fs || !fs->mounted || !buf || !count) return -EINVAL;
    if (fs->read_only) return -EROFS;

    xfs_inode_t ino;
    if (xfs_read_inode(fs, ino_num, &ino) < 0) return -ENOENT;
    if ((ino.mode & XFS_S_IFMT) == XFS_S_IFDIR) return -EISDIR;

    uint32_t done = 0;
    while (done < count) {
        uint64_t abs = offset + done;
        uint64_t bidx = abs / fs->block_size;
        uint32_t boff = (uint32_t)(abs % fs->block_size);
        uint32_t chunk = fs->block_size - boff;
        if (chunk > count - done) chunk = count - done;

        uint64_t phys = xfs_map_extent(fs, &ino, bidx);
        if (!phys) {
            uint64_t fsbno = xfs_alloc_blocks_contig(fs, 1U);
            if (!fsbno) return done ? (int)done : -ENOSPC;
            int r = xfs_insert_extent(fs, &ino, bidx, fsbno);
            if (r < 0) {
                (void)xfs_free_blocks_contig(fs, fsbno, 1U);
                return done ? (int)done : r;
            }
            phys = xfs_fsbno_to_linblk(fs, fsbno);
            memset(g_xfs_io, 0, fs->block_size);
        } else if (xfs_read_fsblk(fs, phys, g_xfs_io) < 0) {
            return done ? (int)done : -EIO;
        }
        memcpy(g_xfs_io + boff, buf + done, chunk);
        if (xfs_write_fsblk(fs, phys, g_xfs_io) < 0) return done ? (int)done : -EIO;
        done += chunk;
    }

    if (offset + done > ino.size) ino.size = offset + done;
    xfs_touch_ino(&ino, 1);
    if (xfs_write_inode(fs, ino_num, &ino) < 0) return done ? (int)done : -EIO;
    (void)xfs_write_sb_all(fs);
    return (int)done;
}

int xfs_truncate(xfs_fs_t *fs, uint64_t ino_num, uint64_t new_size) {
    if (!fs || !fs->mounted || !ino_num) return -EINVAL;
    if (fs->read_only) return -EROFS;
    xfs_inode_t ino;
    if (xfs_read_inode(fs, ino_num, &ino) < 0) return -ENOENT;
    if (new_size == ino.size) return 0;

    if (new_size == 0) {
        xfs_free_all_data_blocks(fs, &ino);
    } else if (new_size < ino.size && ino.format == XFS_FMT_EXTENTS) {
        uint64_t keep_blks = (new_size + fs->block_size - 1ULL) / fs->block_size;
        uint32_t tail_off = (uint32_t)(new_size % fs->block_size);
        if (tail_off) {
            uint64_t last = xfs_map_extent(fs, &ino, (new_size - 1ULL) / fs->block_size);
            if (last && xfs_read_fsblk(fs, last, g_xfs_io) == 0) {
                memset(g_xfs_io + tail_off, 0, fs->block_size - tail_off);
                (void)xfs_write_fsblk(fs, last, g_xfs_io);
            }
        }
        uint8_t *recs = ino.raw + xfs_dfork_off(fs, &ino);
        uint32_t keep_n = 0;
        for (uint32_t i = 0; i < ino.nextents; i++) {
            xfs_bmbt_rec_t r;
            xfs_unpack_bmbt(recs + i * 16U, &r);
            if (r.startoff + r.blockcount <= keep_blks) {
                if (keep_n != i) xfs_pack_bmbt(recs + keep_n * 16U, &r);
                keep_n++;
            } else if (r.startoff >= keep_blks) {
                (void)xfs_free_blocks_contig(fs, r.startblock, r.blockcount);
                if (ino.nblocks >= r.blockcount) ino.nblocks -= r.blockcount;
            } else {
                uint32_t keep_c = (uint32_t)(keep_blks - r.startoff);
                uint32_t drop_c = r.blockcount - keep_c;
                (void)xfs_free_blocks_contig(fs, r.startblock + keep_c, drop_c);
                if (ino.nblocks >= drop_c) ino.nblocks -= drop_c;
                r.blockcount = keep_c;
                xfs_pack_bmbt(recs + keep_n * 16U, &r);
                keep_n++;
            }
        }
        ino.nextents = keep_n;
    }

    ino.size = new_size;
    xfs_touch_ino(&ino, 1);
    int r = xfs_write_inode(fs, ino_num, &ino);
    (void)xfs_write_sb_all(fs);
    return r;
}

/* ── Directory Operations (Shortform + XDB3 Block Dir + XDD3) ─── */

static uint64_t xfs_sf_parent(const xfs_fs_t *fs, const xfs_inode_t *dir) {
    const uint8_t *sf = dir->raw + xfs_dfork_off(fs, dir);
    uint8_t i8 = sf[1];
    return i8 ? be64(sf + 2) : (uint64_t)be32(sf + 2);
}

static uint32_t xfs_dir2_data_entry_len(uint8_t namelen, int ftype) {
    uint32_t raw = 8U + 1U + (uint32_t)namelen + (ftype ? 1U : 0U) + 2U;
    return (raw + 7U) & ~7U;
}

int xfs_iter_dir(xfs_fs_t *fs, const xfs_inode_t *dir, xfs_dir_cb cb, void *ctx) {
    if (!fs || !fs->mounted || !dir || !cb) return -EINVAL;
    if ((dir->mode & XFS_S_IFMT) != XFS_S_IFDIR) return -ENOTDIR;

    if (dir->format == XFS_FMT_LOCAL) {
        const uint8_t *sf = dir->raw + xfs_dfork_off(fs, dir);
        uint8_t count = sf[0];
        uint8_t i8 = sf[1];
        uint32_t p = i8 ? 10U : 6U;
        if (cb(ctx, ".", XFS_FT_DIR, dir->ino) != 0) return 0;
        if (cb(ctx, "..", XFS_FT_DIR, xfs_sf_parent(fs, dir)) != 0) return 0;

        uint32_t end = xfs_dfork_bytes(fs, dir);
        for (uint8_t i = 0; i < count && p + 3U <= end; i++) {
            uint8_t nlen = sf[p];
            p += 3U; /* namelen(1) + offset(2) */
            if (p + nlen + (fs->has_ftype ? 1U : 0U) + (i8 ? 8U : 4U) > end) break;
            char nbuf[256];
            memcpy(nbuf, sf + p, nlen);
            nbuf[nlen] = '\0';
            p += nlen;
            uint8_t ft = fs->has_ftype ? sf[p++] : XFS_FT_REG_FILE;
            uint64_t ino = i8 ? be64(sf + p) : (uint64_t)be32(sf + p);
            p += i8 ? 8U : 4U;
            if (cb(ctx, nbuf, ft, ino) != 0) return 0;
        }
        return 0;
    }

    uint64_t nblks = (dir->size + fs->block_size - 1ULL) / fs->block_size;
    for (uint64_t b = 0; b < nblks; b++) {
        uint64_t phys = xfs_map_extent(fs, dir, b);
        if (!phys) continue;
        if (xfs_read_fsblk(fs, phys, g_xfs_dir) < 0) return -EIO;
        uint32_t magic = be32(g_xfs_dir);
        if (magic != XFS_DIR3_BLK_MAGIC && magic != XFS_DIR3_DAT_MAGIC &&
            magic != XFS_DIR2_BLK_MAGIC && magic != XFS_DIR2_DAT_MAGIC)
            break; /* hit leaf/free blocks */
        uint32_t hdr_sz = (magic == XFS_DIR3_BLK_MAGIC || magic == XFS_DIR3_DAT_MAGIC) ? 64U : 32U;
        uint32_t limit = fs->block_size;
        if (magic == XFS_DIR3_BLK_MAGIC || magic == XFS_DIR2_BLK_MAGIC) {
            uint32_t lcnt = be32(g_xfs_dir + fs->block_size - 8U);
            limit = fs->block_size - 8U - lcnt * 8U;
        }
        uint32_t p = hdr_sz;
        while (p + 4U <= limit) {
            uint16_t tag = be16(g_xfs_dir + p);
            if (tag == 0xFFFFU) {
                uint16_t ulen = be16(g_xfs_dir + p + 2U);
                if (ulen < 4U) break;
                p += ulen;
                continue;
            }
            if (p + 12U > limit) break;
            uint64_t ino = be64(g_xfs_dir + p);
            uint8_t nlen = g_xfs_dir[p + 8U];
            uint32_t elen = xfs_dir2_data_entry_len(nlen, fs->has_ftype);
            if (p + elen > limit) break;
            char nbuf[256];
            memcpy(nbuf, g_xfs_dir + p + 9U, nlen);
            nbuf[nlen] = '\0';
            uint8_t ft = fs->has_ftype ? g_xfs_dir[p + 9U + nlen] : XFS_FT_REG_FILE;
            if (ino && cb(ctx, nbuf, ft, ino) != 0) return 0;
            p += elen;
        }
    }
    return 0;
}

typedef struct {
    const char *target;
    uint64_t    found_ino;
    int         found;
} xfs_lookup_ctx_t;

static int xfs_lookup_cb(void *ctx, const char *name, uint8_t ftype, uint64_t ino) {
    (void)ftype;
    xfs_lookup_ctx_t *c = (xfs_lookup_ctx_t *)ctx;
    if (strcmp(name, c->target) == 0) {
        c->found_ino = ino;
        c->found = 1;
        return 1;
    }
    return 0;
}

int xfs_lookup(xfs_fs_t *fs, const xfs_inode_t *dir, const char *name, uint64_t *out_ino) {
    if (!fs || !dir || !name || !name[0]) return -EINVAL;
    xfs_lookup_ctx_t c = { name, 0, 0 };
    int r = xfs_iter_dir(fs, dir, xfs_lookup_cb, &c);
    if (r < 0) return r;
    if (!c.found) return -ENOENT;
    if (out_ino) *out_ino = c.found_ino;
    return 0;
}

int xfs_path_to_inode(xfs_fs_t *fs, const char *path, uint64_t *out_ino) {
    if (!fs || !fs->mounted || !path || !out_ino) return -EINVAL;
    uint64_t cur = fs->rootino;
    const char *p = path;
    while (*p == '/') p++;
    if (!*p) { *out_ino = cur; return 0; }

    while (*p) {
        char comp[256];
        uint32_t clen = 0;
        while (*p && *p != '/' && clen + 1 < sizeof(comp)) comp[clen++] = *p++;
        comp[clen] = '\0';
        while (*p == '/') p++;
        xfs_inode_t dir;
        if (xfs_read_inode(fs, cur, &dir) < 0) return -ENOENT;
        uint64_t nxt = 0;
        int r = xfs_lookup(fs, &dir, comp, &nxt);
        if (r < 0) return r;
        cur = nxt;
    }
    *out_ino = cur;
    return 0;
}

/* Rebuild shortform dir into XDB3 block format when sfdir overflows inode bytes */
static int xfs_dir_promote_to_block(xfs_fs_t *fs, uint64_t dir_ino, xfs_inode_t *dir,
                                    const char *new_name, uint8_t new_nlen,
                                    uint8_t new_ft, uint64_t new_ino) {
    uint64_t fsbno = xfs_alloc_blocks_contig(fs, 1U);
    if (!fsbno) return -ENOSPC;
    uint64_t lin = xfs_fsbno_to_linblk(fs, fsbno);

    memset(g_xfs_dir, 0, fs->block_size);
    put_be32(g_xfs_dir + 0x00, XFS_DIR3_BLK_MAGIC);
    put_be64(g_xfs_dir + 0x08, lin * (fs->block_size / 512U));
    memcpy(g_xfs_dir + 0x18, fs->uuid, 16);
    put_be64(g_xfs_dir + 0x28, dir_ino);

    typedef struct { uint32_t hash; uint32_t addr; } lentry_t;
    lentry_t leaves[256];
    uint32_t lcnt = 0;

    uint32_t pos = 64U;
    uint32_t el;

    /* "." */
    el = xfs_dir2_data_entry_len(1U, fs->has_ftype);
    put_be64(g_xfs_dir + pos, dir_ino);
    g_xfs_dir[pos + 8U] = 1U;
    g_xfs_dir[pos + 9U] = '.';
    if (fs->has_ftype) g_xfs_dir[pos + 10U] = XFS_FT_DIR;
    put_be16(g_xfs_dir + pos + el - 2U, (uint16_t)pos);
    leaves[lcnt++] = (lentry_t){ xfs_da_hashname(".", 1U), pos >> 3 };
    pos += el;

    /* ".." */
    el = xfs_dir2_data_entry_len(2U, fs->has_ftype);
    put_be64(g_xfs_dir + pos, xfs_sf_parent(fs, dir));
    g_xfs_dir[pos + 8U] = 2U;
    g_xfs_dir[pos + 9U] = '.'; g_xfs_dir[pos + 10U] = '.';
    if (fs->has_ftype) g_xfs_dir[pos + 11U] = XFS_FT_DIR;
    put_be16(g_xfs_dir + pos + el - 2U, (uint16_t)pos);
    leaves[lcnt++] = (lentry_t){ xfs_da_hashname("..", 2U), pos >> 3 };
    pos += el;

    const uint8_t *sf = dir->raw + xfs_dfork_off(fs, dir);
    uint8_t sf_cnt = sf[0], i8 = sf[1];
    uint32_t sp = i8 ? 10U : 6U;
    for (uint8_t i = 0; i < sf_cnt; i++) {
        uint8_t nl = sf[sp]; sp += 3U;
        const char *nm = (const char *)(sf + sp); sp += nl;
        uint8_t ft = fs->has_ftype ? sf[sp++] : XFS_FT_REG_FILE;
        uint64_t e_ino = i8 ? be64(sf + sp) : (uint64_t)be32(sf + sp);
        sp += i8 ? 8U : 4U;

        el = xfs_dir2_data_entry_len(nl, fs->has_ftype);
        put_be64(g_xfs_dir + pos, e_ino);
        g_xfs_dir[pos + 8U] = nl;
        memcpy(g_xfs_dir + pos + 9U, nm, nl);
        if (fs->has_ftype) g_xfs_dir[pos + 9U + nl] = ft;
        put_be16(g_xfs_dir + pos + el - 2U, (uint16_t)pos);
        leaves[lcnt++] = (lentry_t){ xfs_da_hashname(nm, nl), pos >> 3 };
        pos += el;
    }

    if (new_name && new_nlen) {
        el = xfs_dir2_data_entry_len(new_nlen, fs->has_ftype);
        put_be64(g_xfs_dir + pos, new_ino);
        g_xfs_dir[pos + 8U] = new_nlen;
        memcpy(g_xfs_dir + pos + 9U, new_name, new_nlen);
        if (fs->has_ftype) g_xfs_dir[pos + 9U + new_nlen] = new_ft;
        put_be16(g_xfs_dir + pos + el - 2U, (uint16_t)pos);
        leaves[lcnt++] = (lentry_t){ xfs_da_hashname(new_name, new_nlen), pos >> 3 };
        pos += el;
    }

    uint32_t leaf_area = lcnt * 8U;
    uint32_t data_end = fs->block_size - 8U - leaf_area;
    if (pos + 4U > data_end) {
        (void)xfs_free_blocks_contig(fs, fsbno, 1U);
        return -ENOSPC;
    }

    uint16_t free_len = (uint16_t)(data_end - pos);
    put_be16(g_xfs_dir + pos, 0xFFFFU);
    put_be16(g_xfs_dir + pos + 2U, free_len);
    put_be16(g_xfs_dir + data_end - 2U, (uint16_t)pos);
    put_be16(g_xfs_dir + 0x30, (uint16_t)pos);
    put_be16(g_xfs_dir + 0x32, free_len);

    /* Sort leaf entries by hashval */
    for (uint32_t i = 0; i < lcnt; i++) {
        for (uint32_t j = i + 1; j < lcnt; j++) {
            if (leaves[j].hash < leaves[i].hash) {
                lentry_t t = leaves[i]; leaves[i] = leaves[j]; leaves[j] = t;
            }
        }
        put_be32(g_xfs_dir + data_end + i * 8U, leaves[i].hash);
        put_be32(g_xfs_dir + data_end + i * 8U + 4U, leaves[i].addr);
    }
    put_be32(g_xfs_dir + fs->block_size - 8U, lcnt);
    put_be32(g_xfs_dir + fs->block_size - 4U, 0);
    xfs_stamp_crc(g_xfs_dir, fs->block_size, 4U);
    if (xfs_write_fsblk(fs, lin, g_xfs_dir) < 0) return -EIO;

    memset(dir->raw + xfs_dfork_off(fs, dir), 0, xfs_dfork_bytes(fs, dir));
    dir->format = XFS_FMT_EXTENTS;
    dir->nextents = 0;
    dir->nblocks = 0;
    int r = xfs_insert_extent(fs, dir, 0, fsbno);
    if (r < 0) return r;
    dir->size = fs->block_size;
    xfs_touch_ino(dir, 1);
    return xfs_write_inode(fs, dir_ino, dir);
}

static void xfs_dir3_rebuild_bestfree(uint8_t *blk, uint32_t data_end) {
    uint16_t offs[3] = {0, 0, 0};
    uint16_t lens[3] = {0, 0, 0};
    uint32_t p = 64U;
    while (p + 4U <= data_end) {
        if (be16(blk + p) == 0xFFFFU) {
            uint16_t len = be16(blk + p + 2U);
            if (len < 4U || p + len > data_end) break;
            for (int k = 0; k < 3; k++) {
                if (len > lens[k]) {
                    for (int m = 2; m > k; m--) { offs[m] = offs[m - 1]; lens[m] = lens[m - 1]; }
                    offs[k] = (uint16_t)p;
                    lens[k] = len;
                    break;
                }
            }
            p += len;
        } else {
            uint8_t nl = blk[p + 8U];
            uint32_t el = xfs_dir2_data_entry_len(nl, 1);
            if (el == 0 || p + el > data_end) break;
            p += el;
        }
    }
    for (int k = 0; k < 3; k++) {
        put_be16(blk + 0x30 + k * 4U, offs[k]);
        put_be16(blk + 0x32 + k * 4U, lens[k]);
    }
}

static int xfs_dir_add(xfs_fs_t *fs, uint64_t dir_ino, xfs_inode_t *dir,
                       const char *name, uint8_t ft, uint64_t tgt_ino) {
    uint32_t nlen = (uint32_t)strlen(name);
    if (nlen == 0 || nlen > 255U) return -EINVAL;

    if (dir->format == XFS_FMT_LOCAL) {
        uint8_t *sf = dir->raw + xfs_dfork_off(fs, dir);
        uint32_t cap = xfs_dfork_bytes(fs, dir);
        uint8_t count = sf[0], i8 = sf[1];
        uint32_t p = i8 ? 10U : 6U;
        uint32_t sim_off = 64U + xfs_dir2_data_entry_len(1U, fs->has_ftype)
                               + xfs_dir2_data_entry_len(2U, fs->has_ftype);
        for (uint8_t i = 0; i < count; i++) {
            uint8_t nl = sf[p];
            put_be16(sf + p + 1U, (uint16_t)sim_off);
            sim_off += xfs_dir2_data_entry_len(nl, fs->has_ftype);
            p += 3U + nl + (fs->has_ftype ? 1U : 0U) + (i8 ? 8U : 4U);
        }
        uint32_t inosz = (tgt_ino > 0xFFFFFFFFULL || i8) ? 8U : 4U;
        uint32_t ent_sz = 3U + nlen + (fs->has_ftype ? 1U : 0U) + inosz;
        if (!i8 && tgt_ino > 0xFFFFFFFFULL) {
            return xfs_dir_promote_to_block(fs, dir_ino, dir, name, (uint8_t)nlen, ft, tgt_ino);
        }
        if (p + ent_sz <= cap) {
            sf[p] = (uint8_t)nlen;
            put_be16(sf + p + 1U, (uint16_t)sim_off);
            memcpy(sf + p + 3U, name, nlen);
            uint32_t ep = p + 3U + nlen;
            if (fs->has_ftype) sf[ep++] = ft;
            if (i8) put_be64(sf + ep, tgt_ino);
            else    put_be32(sf + ep, (uint32_t)tgt_ino);
            sf[0] = (uint8_t)(count + 1U);
            dir->size = (uint64_t)(p + ent_sz);
            xfs_touch_ino(dir, 1);
            return xfs_write_inode(fs, dir_ino, dir);
        }
        return xfs_dir_promote_to_block(fs, dir_ino, dir, name, (uint8_t)nlen, ft, tgt_ino);
    }

    /* Block directory XDB3 insert */
    uint64_t phys = xfs_map_extent(fs, dir, 0);
    if (!phys || xfs_read_fsblk(fs, phys, g_xfs_dir) < 0) return -EIO;
    if (be32(g_xfs_dir) != XFS_DIR3_BLK_MAGIC) return -ENOSPC;

    uint32_t lcnt = be32(g_xfs_dir + fs->block_size - 8U);
    uint32_t lstale = be32(g_xfs_dir + fs->block_size - 4U);
    uint32_t data_end = fs->block_size - 8U - lcnt * 8U;
    uint32_t el = xfs_dir2_data_entry_len((uint8_t)nlen, fs->has_ftype);

    /* Find free region large enough for entry + new 8B leaf record */
    uint32_t p = 64U;
    uint32_t put_off = 0, old_free_len = 0;
    while (p + 4U <= data_end) {
        uint16_t tag = be16(g_xfs_dir + p);
        if (tag == 0xFFFFU) {
            uint16_t ulen = be16(g_xfs_dir + p + 2U);
            if (ulen >= el + 8U) {
                put_off = p; old_free_len = ulen; break;
            }
            p += ulen;
        } else {
            uint8_t enl = g_xfs_dir[p + 8U];
            p += xfs_dir2_data_entry_len(enl, fs->has_ftype);
        }
    }
    if (!put_off) return -ENOSPC;

    /* Shift leaf entries down by 8 bytes if free chunk was adjacent to leaf area */
    uint32_t new_data_end = data_end - 8U;
    uint32_t new_free_off = put_off + el;
    uint32_t rem_free = (put_off + old_free_len == data_end)
                            ? (new_data_end - new_free_off)
                            : (old_free_len - el);

    if (put_off + old_free_len != data_end) return -ENOSPC;

    uint32_t new_hash = xfs_da_hashname(name, nlen);
    uint32_t ins_l = 0;
    while (ins_l < lcnt && be32(g_xfs_dir + data_end + ins_l * 8U) <= new_hash) ins_l++;
    memmove(g_xfs_dir + new_data_end, g_xfs_dir + data_end, ins_l * 8U);
    put_be32(g_xfs_dir + new_data_end + ins_l * 8U, new_hash);
    put_be32(g_xfs_dir + new_data_end + ins_l * 8U + 4U, put_off >> 3);
    lcnt++;
    put_be32(g_xfs_dir + fs->block_size - 8U, lcnt);
    put_be32(g_xfs_dir + fs->block_size - 4U, lstale);

    memset(g_xfs_dir + put_off, 0, el);
    put_be64(g_xfs_dir + put_off, tgt_ino);
    g_xfs_dir[put_off + 8U] = (uint8_t)nlen;
    memcpy(g_xfs_dir + put_off + 9U, name, nlen);
    if (fs->has_ftype) g_xfs_dir[put_off + 9U + nlen] = ft;
    put_be16(g_xfs_dir + put_off + el - 2U, (uint16_t)put_off);

    if (rem_free >= 4U) {
        memset(g_xfs_dir + new_free_off, 0, rem_free);
        put_be16(g_xfs_dir + new_free_off, 0xFFFFU);
        put_be16(g_xfs_dir + new_free_off + 2U, (uint16_t)rem_free);
        put_be16(g_xfs_dir + new_free_off + rem_free - 2U, (uint16_t)new_free_off);
    }
    xfs_dir3_rebuild_bestfree(g_xfs_dir, new_data_end);
    xfs_stamp_crc(g_xfs_dir, fs->block_size, 4U);
    if (xfs_write_fsblk(fs, phys, g_xfs_dir) < 0) return -EIO;
    xfs_touch_ino(dir, 1);
    return xfs_write_inode(fs, dir_ino, dir);
}

static int xfs_dir_remove(xfs_fs_t *fs, uint64_t dir_ino, xfs_inode_t *dir,
                          const char *name, uint64_t *out_ino) {
    uint32_t nlen = (uint32_t)strlen(name);
    if (dir->format == XFS_FMT_LOCAL) {
        uint8_t *sf = dir->raw + xfs_dfork_off(fs, dir);
        uint8_t count = sf[0], i8 = sf[1];
        uint32_t p = i8 ? 10U : 6U;
        for (uint8_t i = 0; i < count; i++) {
            uint8_t nl = sf[p];
            uint32_t ent_sz = 3U + nl + (fs->has_ftype ? 1U : 0U) + (i8 ? 8U : 4U);
            if (nl == nlen && memcmp(sf + p + 3U, name, nl) == 0) {
                uint32_t ip = p + 3U + nl + (fs->has_ftype ? 1U : 0U);
                if (out_ino) *out_ino = i8 ? be64(sf + ip) : (uint64_t)be32(sf + ip);
                uint32_t tail_p = p + ent_sz;
                uint32_t end = (uint32_t)dir->size;
                if (end > tail_p) memmove(sf + p, sf + tail_p, end - tail_p);
                memset(sf + (end - ent_sz), 0, ent_sz);
                sf[0] = (uint8_t)(count - 1U);
                dir->size = end - ent_sz;
                xfs_touch_ino(dir, 1);
                return xfs_write_inode(fs, dir_ino, dir);
            }
            p += ent_sz;
        }
        return -ENOENT;
    }

    uint64_t phys = xfs_map_extent(fs, dir, 0);
    if (!phys || xfs_read_fsblk(fs, phys, g_xfs_dir) < 0) return -EIO;
    if (be32(g_xfs_dir) != XFS_DIR3_BLK_MAGIC) return -ENOENT;

    uint32_t lcnt = be32(g_xfs_dir + fs->block_size - 8U);
    uint32_t lstale = be32(g_xfs_dir + fs->block_size - 4U);
    uint32_t data_end = fs->block_size - 8U - lcnt * 8U;
    uint32_t p = 64U;
    while (p + 12U <= data_end) {
        uint16_t tag = be16(g_xfs_dir + p);
        if (tag == 0xFFFFU) { p += be16(g_xfs_dir + p + 2U); continue; }
        uint64_t e_ino = be64(g_xfs_dir + p);
        uint8_t nl = g_xfs_dir[p + 8U];
        uint32_t el = xfs_dir2_data_entry_len(nl, fs->has_ftype);
        if (e_ino && nl == nlen && memcmp(g_xfs_dir + p + 9U, name, nl) == 0) {
            if (out_ino) *out_ino = e_ino;
            memset(g_xfs_dir + p, 0, el);
            put_be16(g_xfs_dir + p, 0xFFFFU);
            put_be16(g_xfs_dir + p + 2U, (uint16_t)el);
            put_be16(g_xfs_dir + p + el - 2U, (uint16_t)p);
            for (uint32_t i = 0; i < lcnt; i++) {
                if (be32(g_xfs_dir + data_end + i * 8U + 4U) == (p >> 3)) {
                    put_be32(g_xfs_dir + data_end + i * 8U + 4U, 0);
                    lstale++;
                    break;
                }
            }
            put_be32(g_xfs_dir + fs->block_size - 4U, lstale);
            xfs_dir3_rebuild_bestfree(g_xfs_dir, data_end);
            xfs_stamp_crc(g_xfs_dir, fs->block_size, 4U);
            if (xfs_write_fsblk(fs, phys, g_xfs_dir) < 0) return -EIO;
            xfs_touch_ino(dir, 1);
            return xfs_write_inode(fs, dir_ino, dir);
        }
        p += el;
    }
    return -ENOENT;
}

int64_t xfs_create_file(xfs_fs_t *fs, uint64_t dir_ino, const char *name, uint8_t ftype) {
    if (!fs || !fs->mounted || !dir_ino || !name || !name[0]) return -EINVAL;
    if (fs->read_only) return -EROFS;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) return -EEXIST;

    xfs_inode_t dir;
    if (xfs_read_inode(fs, dir_ino, &dir) < 0) return -ENOENT;
    if ((dir.mode & XFS_S_IFMT) != XFS_S_IFDIR) return -ENOTDIR;
    if (xfs_lookup(fs, &dir, name, NULL) == 0) return -EEXIST;

    uint64_t nino = xfs_alloc_inode(fs);
    if (!nino) return -ENOSPC;

    xfs_inode_t child;
    memset(&child, 0, sizeof(child));
    child.ino = nino;
    child.version = 3;
    child.gen = 1;
    child.nlink = 1;
    if (ftype == XFS_FT_DIR) {
        child.mode = XFS_S_IFDIR | 0755U;
        child.format = XFS_FMT_LOCAL;
        child.nlink = 2;
        uint8_t *sf = child.raw + xfs_dfork_off(fs, &child);
        sf[0] = 0; sf[1] = (dir_ino > 0xFFFFFFFFULL) ? 1U : 0U;
        if (sf[1]) put_be64(sf + 2, dir_ino);
        else       put_be32(sf + 2, (uint32_t)dir_ino);
        child.size = sf[1] ? 10U : 6U;
    } else if (ftype == XFS_FT_SYMLINK) {
        child.mode = XFS_S_IFLNK | 0777U;
        child.format = XFS_FMT_LOCAL;
    } else {
        child.mode = XFS_S_IFREG | 0644U;
        child.format = XFS_FMT_EXTENTS;
    }
    uint32_t now = xfs_now();
    child.atime_sec = child.mtime_sec = child.ctime_sec = now;
    if (xfs_write_inode(fs, nino, &child) < 0) {
        (void)xfs_free_inode(fs, nino);
        return -EIO;
    }

    int r = xfs_dir_add(fs, dir_ino, &dir, name, ftype, nino);
    if (r < 0) {
        child.mode = 0; child.nlink = 0;
        (void)xfs_write_inode(fs, nino, &child);
        (void)xfs_free_inode(fs, nino);
        return r;
    }
    return (int64_t)nino;
}

int xfs_mkdir(xfs_fs_t *fs, uint64_t parent_ino, const char *name) {
    int64_t nino = xfs_create_file(fs, parent_ino, name, XFS_FT_DIR);
    if (nino < 0) return (int)nino;
    xfs_inode_t parent;
    if (xfs_read_inode(fs, parent_ino, &parent) == 0) {
        parent.nlink++;
        xfs_touch_ino(&parent, 1);
        (void)xfs_write_inode(fs, parent_ino, &parent);
    }
    return (int)nino;
}

int xfs_unlink(xfs_fs_t *fs, uint64_t dir_ino, const char *name) {
    if (!fs || !fs->mounted || !name || !name[0]) return -EINVAL;
    if (fs->read_only) return -EROFS;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) return -EINVAL;

    xfs_inode_t dir, victim;
    if (xfs_read_inode(fs, dir_ino, &dir) < 0) return -ENOENT;
    uint64_t vino = 0;
    if (xfs_lookup(fs, &dir, name, &vino) < 0) return -ENOENT;
    if (xfs_read_inode(fs, vino, &victim) < 0) return -EIO;
    if ((victim.mode & XFS_S_IFMT) == XFS_S_IFDIR) return -EISDIR;

    int r = xfs_dir_remove(fs, dir_ino, &dir, name, NULL);
    if (r < 0) return r;
    if (victim.nlink > 1) {
        victim.nlink--;
        xfs_touch_ino(&victim, 1);
        return xfs_write_inode(fs, vino, &victim);
    }
    xfs_free_all_data_blocks(fs, &victim);
    victim.mode = 0; victim.nlink = 0; victim.size = 0;
    (void)xfs_write_inode(fs, vino, &victim);
    return xfs_free_inode(fs, vino);
}

static int xfs_empty_cb(void *ctx, const char *name, uint8_t ft, uint64_t ino) {
    (void)ft; (void)ino;
    if (strcmp(name, ".") != 0 && strcmp(name, "..") != 0) { *(int *)ctx = 0; return 1; }
    return 0;
}

int xfs_rmdir(xfs_fs_t *fs, uint64_t dir_ino, const char *name) {
    if (!fs || !fs->mounted || !name || !name[0]) return -EINVAL;
    if (fs->read_only) return -EROFS;
    if (strcmp(name, ".") == 0) return -EINVAL;
    if (strcmp(name, "..") == 0) return -ENOTEMPTY;

    xfs_inode_t dir, victim;
    if (xfs_read_inode(fs, dir_ino, &dir) < 0) return -ENOENT;
    uint64_t vino = 0;
    if (xfs_lookup(fs, &dir, name, &vino) < 0) return -ENOENT;
    if (vino == fs->rootino) return -EBUSY;
    if (xfs_read_inode(fs, vino, &victim) < 0) return -EIO;
    if ((victim.mode & XFS_S_IFMT) != XFS_S_IFDIR) return -ENOTDIR;

    int empty = 1;
    (void)xfs_iter_dir(fs, &victim, xfs_empty_cb, &empty);
    if (!empty) return -ENOTEMPTY;

    int r = xfs_dir_remove(fs, dir_ino, &dir, name, NULL);
    if (r < 0) return r;
    xfs_free_all_data_blocks(fs, &victim);
    victim.mode = 0; victim.nlink = 0; victim.size = 0;
    (void)xfs_write_inode(fs, vino, &victim);
    (void)xfs_free_inode(fs, vino);
    if (dir.nlink > 2) dir.nlink--;
    xfs_touch_ino(&dir, 1);
    return xfs_write_inode(fs, dir_ino, &dir);
}

int xfs_rename(xfs_fs_t *fs, uint64_t old_dir, const char *old_name,
               uint64_t new_dir, const char *new_name, int replace) {
    if (!fs || !fs->mounted || !old_name || !new_name) return -EINVAL;
    if (fs->read_only) return -EROFS;
    xfs_inode_t op, np, src;
    if (xfs_read_inode(fs, old_dir, &op) < 0 || xfs_read_inode(fs, new_dir, &np) < 0)
        return -ENOENT;
    uint64_t sino = 0;
    if (xfs_lookup(fs, &op, old_name, &sino) < 0) return -ENOENT;
    if (xfs_read_inode(fs, sino, &src) < 0) return -EIO;
    uint8_t ft = ((src.mode & XFS_S_IFMT) == XFS_S_IFDIR) ? XFS_FT_DIR :
                 (((src.mode & XFS_S_IFMT) == XFS_S_IFLNK) ? XFS_FT_SYMLINK : XFS_FT_REG_FILE);

    uint64_t tino = 0;
    if (xfs_lookup(fs, &np, new_name, &tino) == 0) {
        if (!replace) return -EEXIST;
        (void)xfs_unlink(fs, new_dir, new_name);
        (void)xfs_read_inode(fs, new_dir, &np);
    }
    int r = xfs_dir_add(fs, new_dir, &np, new_name, ft, sino);
    if (r < 0) return r;
    if (old_dir == new_dir) (void)xfs_read_inode(fs, old_dir, &op);
    return xfs_dir_remove(fs, old_dir, &op, old_name, NULL);
}

int64_t xfs_symlink(xfs_fs_t *fs, uint64_t dir_ino, const char *name, const char *target) {
    if (!fs || !fs->mounted || !name || !target || !target[0]) return -EINVAL;
    if (fs->read_only) return -EROFS;
    uint32_t len = (uint32_t)strlen(target);
    if (len > fs->block_size) return -EINVAL;

    int64_t nino = xfs_create_file(fs, dir_ino, name, XFS_FT_SYMLINK);
    if (nino < 0) return nino;

    xfs_inode_t ino;
    if (xfs_read_inode(fs, (uint64_t)nino, &ino) < 0) return -EIO;
    uint32_t dcap = xfs_dfork_bytes(fs, &ino);
    if (len <= dcap) {
        ino.format = XFS_FMT_LOCAL;
        memcpy(ino.raw + xfs_dfork_off(fs, &ino), target, len);
        ino.size = len;
        (void)xfs_write_inode(fs, (uint64_t)nino, &ino);
    } else {
        ino.format = XFS_FMT_EXTENTS;
        (void)xfs_write_inode(fs, (uint64_t)nino, &ino);
        if (xfs_write_file(fs, (uint64_t)nino, 0, (const uint8_t *)target, len) < 0)
            return -EIO;
    }
    return nino;
}

int xfs_readlink(xfs_fs_t *fs, const xfs_inode_t *inode, char *buf, uint32_t cap) {
    if (!fs || !inode || !buf || !cap) return -EINVAL;
    if ((inode->mode & XFS_S_IFMT) != XFS_S_IFLNK) return -EINVAL;
    uint32_t len = (uint32_t)inode->size;
    if (len > cap) len = cap;
    if (inode->format == XFS_FMT_LOCAL) {
        memcpy(buf, inode->raw + xfs_dfork_off(fs, inode), len);
        return (int)len;
    }
    return xfs_read_file(fs, inode, 0, (uint8_t *)buf, len);
}

/* ── XFS v5 Formatter ───────────────────────────────────────── */

int xfs_format(uint32_t partition_lba, uint32_t total_sectors, const char *label) {
    if (total_sectors < 32768U) return -ENOSPC; /* >= 16 MiB */
    uint32_t block_size = 4096U;
    uint32_t spb = 8U;
    uint32_t total_blocks = total_sectors / spb;
    uint32_t agcount = (total_blocks >= 4096U) ? 2U : 1U;
    uint32_t agblocks = total_blocks / agcount;
    total_blocks = agblocks * agcount;
    if (agblocks < 2048U) return -ENOSPC;

    uint32_t logblocks = total_blocks / 8U;
    if (logblocks < 512U) logblocks = 512U;
    if (logblocks > 4096U) logblocks = 4096U;
    if (logblocks >= agblocks / 2U) logblocks = agblocks / 4U;

    uint8_t agblklog = xfs_ceil_log2(agblocks);
    uint8_t uuid[16];
    uint32_t now = xfs_now();
    for (int i = 0; i < 16; i++) uuid[i] = (uint8_t)((now >> ((i & 3) * 8)) ^ (0x5AU + i * 29U));
    uuid[6] = (uuid[6] & 0x0FU) | 0x40U;
    uuid[8] = (uuid[8] & 0x3FU) | 0x80U;

    uint64_t rootino = 64ULL; /* ag 0, blk 8 (64 / 8) */
    uint32_t log_ag = (agcount > 1U) ? 1U : 0U;
    uint32_t log_ag_start = (log_ag == 1U) ? 8U : 16U;
    uint64_t logstart = ((uint64_t)log_ag << agblklog) | (uint64_t)log_ag_start;

    uint64_t total_free = 0;
    for (uint32_t ag = 0; ag < agcount; ag++) {
        uint32_t used = (ag == 0U ? 16U : 8U) + (ag == log_ag ? logblocks : 0U);
        total_free += (agblocks - used) + 4U; /* includes AGFL reserve */
    }

    uint8_t sb[512];
    memset(sb, 0, sizeof(sb));
    put_be32(sb + 0x00, XFS_SB_MAGIC);
    put_be32(sb + 0x04, block_size);
    put_be64(sb + 0x08, total_blocks);
    memcpy(sb + 0x20, uuid, 16);
    put_be64(sb + 0x30, logstart);
    put_be64(sb + 0x38, rootino);
    put_be64(sb + 0x40, rootino + 1ULL);
    put_be64(sb + 0x48, rootino + 2ULL);
    put_be32(sb + 0x50, 1U);
    put_be32(sb + 0x54, agblocks);
    put_be32(sb + 0x58, agcount);
    put_be32(sb + 0x60, logblocks);
    put_be16(sb + 0x64, 0xB4B5U); /* v5 + attr2 + dirv2 + logv2 + morebits */
    put_be16(sb + 0x66, 512U);
    put_be16(sb + 0x68, 512U);
    put_be16(sb + 0x6A, 8U);
    if (label && label[0]) {
        for (int i = 0; i < 12 && label[i]; i++) sb[0x6C + i] = (uint8_t)label[i];
    }
    sb[0x78] = 12U; sb[0x79] = 9U; sb[0x7A] = 9U; sb[0x7B] = 3U; sb[0x7C] = agblklog;
    sb[0x7F] = 25U;
    put_be64(sb + 0x80, 64ULL);      /* icount */
    put_be64(sb + 0x88, 61ULL);      /* ifree */
    put_be64(sb + 0x90, total_free); /* fdblocks */
    put_be32(sb + 0xB4, 8U);         /* sb_inoalignmt */
    put_be32(sb + 0xC4, 1U);         /* sb_logsunit */
    put_be32(sb + 0xC8, 0x0000018AU);/* sb_features2 = ATTR2|LAZYSBCOUNT|PROJID32|CRC */
    put_be32(sb + 0xCC, 0x0000018AU);
    put_be32(sb + 0xD8, 0x00000003U);/* sb_features_incompat = FTYPE | SPINODES */
    put_be32(sb + 0xE4, 4U);         /* sb_spino_align */
    xfs_stamp_crc(sb, 512U, 0xE0);

    xfs_fs_t tmp;
    memset(&tmp, 0, sizeof(tmp));
    tmp.partition_lba = partition_lba;
    tmp.block_size = block_size;
    tmp.agblocks = agblocks;
    tmp.agcount = agcount;
    tmp.agblklog = agblklog;

    for (uint32_t ag = 0; ag < agcount; ag++) {
        uint32_t first_free = (ag == 0U ? 16U : 8U) + (ag == log_ag ? logblocks : 0U);
        uint32_t freeblks = agblocks - first_free;

        /* Write block 0 of AG: SB (sec 0), AGF (sec 1), AGI (sec 2), AGFL (sec 3) */
        memset(g_xfs_blk, 0, block_size);
        memcpy(g_xfs_blk, sb, 512);

        uint8_t *agf = g_xfs_blk + 512U;
        put_be32(agf + 0x00, XFS_AGF_MAGIC);
        put_be32(agf + 0x04, 1U);
        put_be32(agf + 0x08, ag);
        put_be32(agf + 0x0C, agblocks);
        put_be32(agf + 0x10, 1U); /* bnoroot */
        put_be32(agf + 0x14, 2U); /* cntroot */
        put_be32(agf + 0x1C, 1U); /* bnolevel */
        put_be32(agf + 0x20, 1U); /* cntlevel */
        put_be32(agf + 0x28, 0U); /* flfirst */
        put_be32(agf + 0x2C, 3U); /* fllast */
        put_be32(agf + 0x30, 4U); /* flcount */
        put_be32(agf + 0x34, freeblks);
        put_be32(agf + 0x38, freeblks);
        memcpy(agf + 0x40, uuid, 16);
        xfs_stamp_crc(agf, 512U, 0xD8);

        uint8_t *agi = g_xfs_blk + 1024U;
        put_be32(agi + 0x00, XFS_AGI_MAGIC);
        put_be32(agi + 0x04, 1U);
        put_be32(agi + 0x08, ag);
        put_be32(agi + 0x0C, agblocks);
        put_be32(agi + 0x10, (ag == 0) ? 64U : 0U);
        put_be32(agi + 0x14, 3U); /* root = blk 3 */
        put_be32(agi + 0x18, 1U); /* level = 1 */
        put_be32(agi + 0x1C, (ag == 0) ? 61U : 0U);
        put_be32(agi + 0x20, (ag == 0) ? 64U : 0xFFFFFFFFU);
        put_be32(agi + 0x24, 0xFFFFFFFFU);
        memset(agi + 0x28, 0xFF, 64 * 4);
        memcpy(agi + 0x128, uuid, 16);
        xfs_stamp_crc(agi, 512U, 0x138);

        uint8_t *agfl = g_xfs_blk + 1536U;
        put_be32(agfl + 0x00, XFS_AGFL_MAGIC);
        put_be32(agfl + 0x04, ag);
        memcpy(agfl + 0x08, uuid, 16);
        for (uint32_t k = 0; k < 119U; k++) {
            uint32_t v = (k < 4U) ? (4U + k) : 0xFFFFFFFFU;
            put_be32(agfl + 0x24 + k * 4U, v);
        }
        xfs_stamp_crc(agfl, 512U, 0x20);
        if (xfs_write_fsblk(&tmp, (uint64_t)ag * agblocks, g_xfs_blk) < 0) return -EIO;

        /* BNO tree block (1) */
        xfs_btree_sblock_init(g_xfs_blk, XFS_ABTB_CRC_MAGIC, 0, 1,
                              ((uint64_t)ag * agblocks + 1U) * spb, uuid, ag);
        put_be32(g_xfs_blk + 56, first_free);
        put_be32(g_xfs_blk + 60, freeblks);
        xfs_stamp_crc(g_xfs_blk, block_size, 0x34);
        if (xfs_write_fsblk(&tmp, (uint64_t)ag * agblocks + 1U, g_xfs_blk) < 0) return -EIO;

        /* CNT tree block (2) */
        xfs_btree_sblock_init(g_xfs_blk, XFS_ABTC_CRC_MAGIC, 0, 1,
                              ((uint64_t)ag * agblocks + 2U) * spb, uuid, ag);
        put_be32(g_xfs_blk + 56, first_free);
        put_be32(g_xfs_blk + 60, freeblks);
        xfs_stamp_crc(g_xfs_blk, block_size, 0x34);
        if (xfs_write_fsblk(&tmp, (uint64_t)ag * agblocks + 2U, g_xfs_blk) < 0) return -EIO;

        /* INOBT tree block (3) */
        xfs_btree_sblock_init(g_xfs_blk, XFS_IBT_CRC_MAGIC, 0, (ag == 0) ? 1 : 0,
                              ((uint64_t)ag * agblocks + 3U) * spb, uuid, ag);
        if (ag == 0) {
            put_be32(g_xfs_blk + 56, 64U);
            g_xfs_blk[62] = 64U; g_xfs_blk[63] = 61U;
            put_be64(g_xfs_blk + 64, 0xFFFFFFFFFFFFFFF8ULL);
        }
        xfs_stamp_crc(g_xfs_blk, block_size, 0x34);
        if (xfs_write_fsblk(&tmp, (uint64_t)ag * agblocks + 3U, g_xfs_blk) < 0) return -EIO;
    }

    /* Write clean cycle-1 XLOG unmount record at logstart block 0 + zero remainder */
    memset(g_xfs_blk, 0, block_size);
    for (uint32_t lb = 1U; lb < logblocks; lb++) {
        if (xfs_write_fsblk(&tmp, (uint64_t)log_ag * agblocks + log_ag_start + lb, g_xfs_blk) < 0)
            return -EIO;
    }
    put_be32(g_xfs_blk + 0x00, 0xFEEDBABEU);
    put_be32(g_xfs_blk + 0x04, 1U);     /* h_cycle = 1 */
    put_be32(g_xfs_blk + 0x08, 2U);     /* h_version = 2 */
    put_be32(g_xfs_blk + 0x0C, 512U);   /* h_len = 512 */
    put_be64(g_xfs_blk + 0x10, 1ULL << 32); /* h_lsn = 1:0 */
    put_be64(g_xfs_blk + 0x18, 1ULL << 32); /* h_tail_lsn = 1:0 */
    put_be32(g_xfs_blk + 0x24, 0xFFFFFFFFU);
    put_be32(g_xfs_blk + 0x28, 1U);     /* h_num_logops = 1 */
    put_be32(g_xfs_blk + 0x2C, 0xB0C0D0D0U);
    memcpy(g_xfs_blk + 0x4C, uuid, 16);
    put_be32(g_xfs_blk + 0x5C, block_size);
    /* Op header + unmount payload in sector 1 */
    put_be32(g_xfs_blk + 512U + 0x00, 1U);
    put_be32(g_xfs_blk + 512U + 0x04, 8U);
    g_xfs_blk[512U + 0x08] = 0xAAU;
    g_xfs_blk[512U + 0x09] = 0x20U;
    put_be16(g_xfs_blk + 512U + 0x0C, 0x6E55U);
    xfs_stamp_crc(g_xfs_blk, 1024U, 0x20);
    if (xfs_write_fsblk(&tmp, (uint64_t)log_ag * agblocks + log_ag_start, g_xfs_blk) < 0)
        return -EIO;

    /* Initial 64-inode chunk in AG 0 blocks 8..15 */
    for (uint32_t b = 0; b < 8U; b++) {
        memset(g_xfs_blk, 0, block_size);
        for (uint32_t s = 0; s < 8U; s++) {
            uint8_t *raw = g_xfs_blk + s * 512U;
            uint64_t ino_n = 64ULL + b * 8U + s;
            put_be16(raw + 0x00, XFS_DINODE_MAGIC);
            raw[0x04] = 3U;
            raw[0x53] = XFS_FMT_EXTENTS;
            put_be32(raw + 0x60, 0xFFFFFFFFU);
            if (ino_n == rootino) {
                put_be16(raw + 0x02, XFS_S_IFDIR | 0755U);
                raw[0x05] = XFS_FMT_LOCAL;
                put_be32(raw + 0x10, 2U);
                put_be32(raw + 0x20, now);
                put_be32(raw + 0x28, now);
                put_be32(raw + 0x30, now);
                put_be64(raw + 0x38, 6ULL);
                raw[0xB0] = 0; raw[0xB1] = 0;
                put_be32(raw + 0xB2, (uint32_t)rootino);
            } else if (ino_n == rootino + 1ULL || ino_n == rootino + 2ULL) {
                put_be16(raw + 0x02, XFS_S_IFREG | 0600U);
                raw[0x05] = XFS_FMT_EXTENTS;
                put_be32(raw + 0x10, 1U);
                put_be32(raw + 0x20, now);
                put_be32(raw + 0x28, now);
                put_be32(raw + 0x30, now);
            }
            put_be64(raw + 0x98, ino_n);
            memcpy(raw + 0xA0, uuid, 16);
            xfs_stamp_crc(raw, 512U, 0x64);
        }
        if (xfs_write_fsblk(&tmp, 8ULL + b, g_xfs_blk) < 0) return -EIO;
    }

    return 0;
}
