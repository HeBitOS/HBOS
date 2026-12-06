#include "ext2.h"
#include "block.h"
#include "errno.h"
#include "lib/crc32c.h"
#include "rtc.h"
#include "string.h"
#ifndef HBOS_HOST_SHIM_H
#include "core/pmm.h"
#endif

/*
 * 写路径的错误码约定
 * ══════════════════
 * 本文件对外接口成功返回 0（或新建的 inode 号），失败返回 **负的 errno**
 * （-ENOSPC / -EROFS / -EISDIR …）。旧实现一律 -1，调用方只能翻译成 EIO，
 * 用户态拿不到"磁盘满了"还是"只读卷"——Chromium 的 sqlite 就是靠 ENOSPC
 * 决定回滚事务的，EIO 会让它直接杀掉渲染进程。
 *
 * 分配器（ext2_alloc_block/inode）仍然用 0 表示"分配不到"：0 本身就是
 * 无效块号/inode 号，比负值更贴合契约；写路径在调用点翻译成 -ENOSPC。
 *
 * 并发契约：本文件**不是**可重入的 —— g_io_buf / g_map_buf / g_free_buf /
 * g_ind_slot 都是文件级静态状态，且位图/inode 表是 read-modify-write。
 * 内核侧由 vfs.c 的全局文件系统锁（vfs_fs_lock，经 vfs 与 fs 的公开入口
 * 自动持有）串行化；宿主单测是单线程，天然满足。新增入口时不要把这条契约
 * 绕过去（绕过 vfs/fs 直接调 ext2_* 的代码必须自己持锁）。
 */

/**
 * @brief 任何块写入前把"干净卸载"标记清掉。
 *
 * 必须是**写块**（而非写超级块）时执行：ext2_write_superblock 也被
 * ext2_sync 用来置位，如果在写超级块时统一清位就永远同步不成 clean。
 * 只读卷不碰（ext4 布局一个字节都不写）。
 */
static void ext2_mark_dirty(ext2_fs_t *fs) {
    if (fs && !fs->read_only) fs->sb.s_state &= (uint16_t)~EXT2_VALID_FS;
}

/* 挂载收尾要写超级块（置脏），实现文件末尾才有定义，先声明。 */
static int ext2_write_superblock(ext2_fs_t *fs);

/** 参数/状态检查：非只读且已挂载返回 0，否则返回 -EINVAL / -EROFS。 */
static int ext2_writable(ext2_fs_t *fs) {
    if (!fs || !fs->mounted) return -EINVAL;
    if (fs->read_only) return -EROFS;
    return 0;
}

/**
 * @brief 当前 Unix 时间戳（秒），ext2 的 i_atime/i_mtime/i_ctime 用它。
 *
 * RTC 读失败时返回 1 而不是 0：i_*time == 0 在 e2fsck 眼里是"时间戳缺失"，
 * 会被判成 inode 损坏；1 至少是一个合法（且必然在过去）的时刻。
 * 时区维度按 RTC 本地时间直接折算，与内核 rtc_timestamp() 的口径一致。
 */
static uint32_t ext2_now(void) {
    uint64_t seconds = rtc_timestamp();
    return (uint32_t)(seconds ? seconds : 1);
}

/** 新建/修改 inode 时统一打时间戳。 */
static void ext2_touch(ext2_inode_t *inode) {
    uint32_t now = ext2_now();
    inode->i_atime = now;
    inode->i_mtime = now;
    inode->i_ctime = now;
}

/** 修改目录内容后刷新该目录自己的 mtime/ctime（atime 不动）。 */
static void ext2_touch_dir(ext2_fs_t *fs, uint32_t dir_ino, ext2_inode_t *dir) {
    uint32_t now = ext2_now();
    dir->i_mtime = now;
    dir->i_ctime = now;
    (void)ext2_write_inode(fs, dir_ino, dir);
}

/**
 * @brief 目录项的名字长度。
 *
 * ext2 的目录项布局有两种：置了 INCOMPAT_FILETYPE 时第 6 字节是 name_len、
 * 第 7 字节是 file_type；没有该特性时这两个字节合成 16 位 name_len。老卷
 * （mke2fs -O ^filetype）在文件名 >255 时才会用到高位，但按 8 位读会把
 * 文件名截断后匹配错项，所以统一走这个访问器。
 */
static uint32_t ext2_dirent_name_len(const ext2_fs_t *fs,
                                    const ext2_dir_entry_t *entry) {
    if (fs->has_filetype) return entry->name_len;
    return (uint32_t)entry->name_len | ((uint32_t)entry->file_type << 8);
}

/**
 * 位图栈缓冲容量（字节）。一个块组最多 8192 块 / 8192 inode，即 1024 字节
 * 位图；留到 4 KiB 与最大块尺寸一致，兼顾 64 KiB/组以下的卷。分配/释放
 * 路径在读取位图前都会校验 (bits+7)/8 ≤ 本常量，避免损坏超级块导致栈越界。
 */
#define EXT2_BITMAP_BUF_BYTES 4096u

/*
 * 间接块缓存（3 槽）—— 同时解决两个问题
 * ══════════════════════════════════════
 * 问题 1（性能）：`ext2_inode_block()` 每次调用都要把所在的间接块从磁盘读回来。
 * 顺序读一个大文件时，同一个间接块会被连续成百上千次重复读取（block_idx 只
 * +1，一级路径下 1024 个块共享同一张表），这是 I/O 量的成倍浪费。
 *
 * 问题 2（栈安全）：旧实现按路径在**栈上**放 1~3 个 4 KiB 缓冲（`ind_buf`/
 * `dind_buf`/`tind_buf`），三级路径合计 12 KiB —— 而任务栈（`TASK_STACK_SIZE`）
 * 只有 8 KiB，这是随时会踩爆栈的隐患。CODE_STYLE §4 明确写了"不要在栈上放
 * >4 KiB 的缓冲"。
 *
 * 方案：把这三张表放到文件级静态区，并给每个"层级深度"一个独立槽位，这样
 * 多级路径**不会互相驱逐**：
 *   - 一级路径用 slot 0；
 *   - 二级路径 slot 0 = 顶级表、slot 1 = 二级表；
 *   - 三级路径 slot 0/1/2 依次向下。
 * 顺序读时各槽的键几乎不变（一张顶级表覆盖 addr_per_block 个块），命中率接近
 * 100%，同时栈占用从 12 KiB 降到 0。
 *
 * 不变式：
 *  - 槽内容只取决于 (卷起始 LBA, 块大小, 间接块号)，三者都参与比较，换卷/
 *    换块大小必然 miss，不可能读到别的卷的数据；
 *  - `ext2_inode_block()` 只读间接块、从不改写它，因此缓存无需在写路径失效；
 *  - 内核单核协作式调度且本路径无让出点（无 task_yield/阻塞等待），文件级
 *    静态缓存不存在并发写入问题。
 */
#define EXT2_IND_SLOTS 3
/** @brief 单个间接块槽的容量（ext2 块上限 4 KiB；更大的块不缓存，走直读） */
#define EXT2_IND_SLOT_BYTES 4096u

static uint8_t  g_ind_slot[EXT2_IND_SLOTS][EXT2_IND_SLOT_BYTES] __attribute__((aligned(4)));
static uint32_t g_ind_slot_block[EXT2_IND_SLOTS]; /**< 0 = 无效（块 0 不是有效数据块） */
static uint32_t g_ind_slot_part[EXT2_IND_SLOTS];  /**< 卷起始 LBA，区分分区 */
static uint32_t g_ind_slot_bsize[EXT2_IND_SLOTS]; /**< 块大小，区分重新挂载 */

/**
 * @brief 读一个间接块到指定槽（命中则直接返回），`ext2_inode_block()` 专用
 *
 * @param slot 槽位（0..EXT2_IND_SLOTS-1），调用方按层级深度分配、互不复用
 * @param out  输出：指向块内容的指针（指向该槽的静态缓冲）
 * @return 0 成功，-1 失败
 */
static int ext2_read_ind_block(ext2_fs_t *fs, uint32_t block, int slot,
                               const uint8_t **out) {
    if (block == 0) return -1;
    if (slot < 0 || slot >= EXT2_IND_SLOTS) return -1;
    if (fs->block_size > EXT2_IND_SLOT_BYTES) return -1; /* 防御：ext2 上限 4 KiB */

    if (g_ind_slot_block[slot] == block &&
        g_ind_slot_part[slot] == fs->partition_lba &&
        g_ind_slot_bsize[slot] == fs->block_size) {
        *out = g_ind_slot[slot];
        return 0;
    }
    if (ext2_read_block(fs, block, g_ind_slot[slot]) < 0) return -1;
    g_ind_slot_block[slot] = block;
    g_ind_slot_part[slot] = fs->partition_lba;
    g_ind_slot_bsize[slot] = fs->block_size;
    *out = g_ind_slot[slot];
    return 0;
}

static uint32_t ext2_read_sector(uint32_t partition_lba, uint32_t lba, uint8_t *buf)
{
    return block_read_sector(partition_lba + lba, buf) == 0 ? 1 : 0;
}

static uint32_t ext4_csum_ino_gen(const ext2_fs_t *fs, uint32_t ino, uint32_t gen) {
    uint32_t c = hbos_crc32c_raw(fs->csum_seed, &ino, 4);
    return hbos_crc32c_raw(c, &gen, 4);
}

static void ext4_sign_bgd_buf(const ext2_fs_t *fs, uint32_t group, uint8_t *bgd_raw) {
    if (!fs->has_metadata_csum) return;
    uint32_t dsz = fs->desc_size >= 64 ? 64u : 32u;
    bgd_raw[0x1E] = 0;
    bgd_raw[0x1F] = 0;
    uint32_t c = hbos_crc32c_raw(fs->csum_seed, &group, 4);
    c = hbos_crc32c_raw(c, bgd_raw, dsz);
    bgd_raw[0x1E] = (uint8_t)(c & 0xFFu);
    bgd_raw[0x1F] = (uint8_t)((c >> 8) & 0xFFu);
}

static void ext4_update_bm_csum_in_bgd(const ext2_fs_t *fs, uint8_t *bgd_raw,
                                        int is_inode_bm, const uint8_t *bm, uint32_t bits) {
    if (!fs->has_metadata_csum) return;
    uint32_t bytes = (bits + 7u) / 8u;
    uint32_t c = hbos_crc32c_raw(fs->csum_seed, bm, bytes);
    uint32_t lo_off = is_inode_bm ? 0x1Au : 0x18u;
    bgd_raw[lo_off]     = (uint8_t)(c & 0xFFu);
    bgd_raw[lo_off + 1] = (uint8_t)((c >> 8) & 0xFFu);
    if (fs->desc_size >= 64u) {
        uint32_t hi_off = is_inode_bm ? 0x3Au : 0x38u;
        bgd_raw[hi_off]     = (uint8_t)((c >> 16) & 0xFFu);
        bgd_raw[hi_off + 1] = (uint8_t)((c >> 24) & 0xFFu);
    }
}

static const char *g_ext2_error = "ok";

const char *ext2_last_error(void) { return g_ext2_error; }

/** 4-way set-associative Clock block cache.
 * Static 8 MiB fallback for host tests & small-RAM setups; on >= 256 MiB
 * free RAM in the kernel, dynamically expanded to 128 MiB across 16 MiB
 * physically-contiguous PMM slabs + 64 KiB (16-block) contiguous readahead. */
#define EXT2_BC_FALLBACK_SETS 512u
#define EXT2_BC_SLAB_SETS     1024u
#define EXT2_BC_SLABS         8u
#define EXT2_BC_MAX_SETS      (EXT2_BC_SLAB_SETS * EXT2_BC_SLABS)
#define EXT2_BC_WAYS          4u
#define EXT2_BC_SLOT_BYTES    4096u
#define EXT2_BC_RA_BLOCKS     16u

typedef struct {
    uint32_t part_lba;
    uint32_t block;
    uint16_t bsize;
    uint8_t  valid;
    uint8_t  ref;
} ext2_bcache_tag_t;

static uint8_t           g_bc_fallback[EXT2_BC_FALLBACK_SETS][EXT2_BC_WAYS][EXT2_BC_SLOT_BYTES] __attribute__((aligned(8)));
static ext2_bcache_tag_t g_bc_tags[EXT2_BC_MAX_SETS][EXT2_BC_WAYS];
static uint8_t           g_bc_hand[EXT2_BC_MAX_SETS];
static uint8_t          *g_bc_slabs[EXT2_BC_SLABS];
static uint32_t          g_bc_sets = EXT2_BC_FALLBACK_SETS;
static uint8_t           g_bc_ra_buf[EXT2_BC_RA_BLOCKS * EXT2_BC_SLOT_BYTES] __attribute__((aligned(4096)));

static void ext2_bcache_init_large(void)
{
#ifndef HBOS_HOST_SHIM_H
    if (g_bc_sets == EXT2_BC_MAX_SETS) return;
    if (pmm_get_free_mem() < (256ULL << 20)) return;
    const size_t slab_bytes = (size_t)EXT2_BC_SLAB_SETS * EXT2_BC_WAYS * EXT2_BC_SLOT_BYTES;
    const size_t slab_pages = slab_bytes / 4096u;
    for (uint32_t i = 0; i < EXT2_BC_SLABS; i++) {
        if (g_bc_slabs[i]) continue;
        uint64_t phys = pmm_alloc_blocks(slab_pages);
        if (!phys) {
            for (uint32_t j = 0; j < i; j++) {
                if (g_bc_slabs[j]) {
                    pmm_free_blocks((uint64_t)(uintptr_t)g_bc_slabs[j], slab_pages);
                    g_bc_slabs[j] = NULL;
                }
            }
            return;
        }
        g_bc_slabs[i] = (uint8_t *)(uintptr_t)phys;
    }
    memset(g_bc_tags, 0, sizeof(g_bc_tags));
    memset(g_bc_hand, 0, sizeof(g_bc_hand));
    g_bc_sets = EXT2_BC_MAX_SETS;
#endif
}

static inline uint8_t *ext2_bcache_slot_ptr(uint32_t set, uint32_t way)
{
    if (g_bc_sets == EXT2_BC_MAX_SETS) {
        uint32_t slab = set / EXT2_BC_SLAB_SETS;
        uint32_t s_in = set % EXT2_BC_SLAB_SETS;
        return g_bc_slabs[slab] +
               ((size_t)s_in * EXT2_BC_WAYS + way) * EXT2_BC_SLOT_BYTES;
    }
    return g_bc_fallback[set][way];
}

static void ext2_bcache_invalidate_part(uint32_t part_lba)
{
    for (uint32_t s = 0; s < g_bc_sets; s++) {
        for (uint32_t w = 0; w < EXT2_BC_WAYS; w++) {
            if (g_bc_tags[s][w].valid && g_bc_tags[s][w].part_lba == part_lba)
                g_bc_tags[s][w].valid = 0;
        }
    }
}

static void ext2_bcache_invalidate_block(uint32_t part_lba, uint32_t block)
{
    uint32_t s = block % g_bc_sets;
    for (uint32_t w = 0; w < EXT2_BC_WAYS; w++) {
        if (g_bc_tags[s][w].valid &&
            g_bc_tags[s][w].part_lba == part_lba &&
            g_bc_tags[s][w].block == block)
            g_bc_tags[s][w].valid = 0;
    }
}

static void ext2_bcache_insert(uint32_t part_lba, uint32_t block,
                               uint32_t bsize, const uint8_t *src, int mark_ref)
{
    uint32_t set = block % g_bc_sets;
    for (uint32_t w = 0; w < EXT2_BC_WAYS; w++) {
        ext2_bcache_tag_t *t = &g_bc_tags[set][w];
        if (t->valid && t->block == block &&
            t->part_lba == part_lba && t->bsize == bsize) {
            if (mark_ref) t->ref = 1;
            return;
        }
    }
    uint32_t h = g_bc_hand[set] % EXT2_BC_WAYS;
    for (;;) {
        if (!g_bc_tags[set][h].valid || !g_bc_tags[set][h].ref) break;
        g_bc_tags[set][h].ref = 0;
        h = (h + 1u) % EXT2_BC_WAYS;
    }
    g_bc_hand[set] = (uint8_t)((h + 1u) % EXT2_BC_WAYS);
    g_bc_tags[set][h].valid = 0;
    memcpy(ext2_bcache_slot_ptr(set, h), src, bsize);
    g_bc_tags[set][h].part_lba = part_lba;
    g_bc_tags[set][h].block = block;
    g_bc_tags[set][h].bsize = (uint16_t)bsize;
    g_bc_tags[set][h].valid = 1;
    g_bc_tags[set][h].ref = (uint8_t)(mark_ref ? 1 : 0);
}

static int ext2_mount_impl(uint32_t partition_lba, ext2_fs_t *fs, int allow_ext4_rw)
{
    g_ext2_error = "ok";
    if (!fs) return -1;
    memset(fs, 0, sizeof(*fs));
    ext2_bcache_init_large();
    ext2_bcache_invalidate_part(partition_lba);

    uint32_t sb_lba = EXT2_SUPERBLOCK_OFFSET / BLOCK_SECTOR_SIZE;
    uint8_t sb_raw[EXT2_SUPERBLOCK_SIZE] __attribute__((aligned(2)));

    if (block_read_sectors(partition_lba + sb_lba, sb_raw,
                           EXT2_SUPERBLOCK_SIZE / BLOCK_SECTOR_SIZE) != 0)
        return -1;
    memcpy(&fs->sb, sb_raw, sizeof(ext2_superblock_t));

    if (fs->sb.s_magic != EXT2_SIGNATURE) {
        g_ext2_error = "bad magic";
        return -1;
    }

    uint32_t incompat = fs->sb.s_feature_incompat;
    if (incompat & EXT2_INCOMPAT_RECOVER) {
        g_ext2_error = "journal needs replay (ext3 dirty)";
        return -1;
    }
    uint32_t ro_compat = fs->sb.s_feature_ro_compat;
    fs->feature_incompat = incompat;
    fs->feature_ro_compat = ro_compat;
    fs->desc_size = (incompat & EXT2_INCOMPAT_64BIT) ? 64 : 32;
    fs->has_filetype = (incompat & EXT2_INCOMPAT_FILETYPE) != 0;
    fs->has_metadata_csum = (ro_compat & EXT2_RO_COMPAT_METADATA_CSUM) != 0;
    if (incompat & EXT2_INCOMPAT_CSUM_SEED) {
        memcpy(&fs->csum_seed, sb_raw + 0x270, 4);
    } else {
        fs->csum_seed = hbos_crc32c_raw(0xFFFFFFFFu, fs->sb.s_uuid, 16);
    }

    if (allow_ext4_rw) {
        /* META_BG 改变组描述符分布，仍保持只读；其余现代 ext4 特性均可读写。 */
        fs->read_only = (incompat & EXT2_INCOMPAT_META_BG) != 0;
    } else {
        fs->read_only = (incompat & (EXT2_INCOMPAT_EXTENTS | EXT2_INCOMPAT_64BIT |
                                     EXT2_INCOMPAT_META_BG)) != 0 ||
                        (ro_compat & (EXT2_RO_COMPAT_GDT_CSUM |
                                      EXT2_RO_COMPAT_METADATA_CSUM)) != 0;
    }

    if (incompat & (EXT2_INCOMPAT_INLINE_DATA | EXT2_INCOMPAT_ENCRYPT)) {
        g_ext2_error = "ext4 inline_data/encrypt unsupported";
        return -1;
    }

    fs->block_size = 1024U << fs->sb.s_log_block_size;
    fs->inode_size = fs->sb.s_inode_size ? fs->sb.s_inode_size : 128;
    if (fs->sb.s_blocks_per_group == 0 || fs->sb.s_inodes_per_group == 0 ||
        fs->sb.s_blocks_count == 0 || fs->sb.s_inodes_count == 0) {
        g_ext2_error = "corrupt superblock (zero counters)";
        return -1;
    }
    if (fs->block_size < 1024 || fs->block_size > 4096 ||
        fs->inode_size < 128 || fs->inode_size > fs->block_size) {
        g_ext2_error = "corrupt superblock (block/inode size)";
        return -1;
    }
    fs->block_group_count = (fs->sb.s_blocks_count + fs->sb.s_blocks_per_group - 1)
                            / fs->sb.s_blocks_per_group;
    fs->bgd_count = (fs->sb.s_inodes_count + fs->sb.s_inodes_per_group - 1)
                    / fs->sb.s_inodes_per_group;
    fs->partition_lba = partition_lba;
    fs->mounted = 1;

    if (!fs->read_only) {
        fs->sb.s_state &= (uint16_t)~EXT2_VALID_FS;
        fs->sb.s_mtime = ext2_now();
        fs->sb.s_wtime = fs->sb.s_mtime;
        if (ext2_write_superblock(fs) < 0) {
            fs->read_only = 1;
            g_ext2_error = "read-only medium (cannot mark dirty)";
        }
    }
    (void)ext2_read_sector;
    return 0;
}

int ext2_mount(uint32_t partition_lba, ext2_fs_t *fs) {
    return ext2_mount_impl(partition_lba, fs, 0);
}

int ext4_mount(uint32_t partition_lba, ext2_fs_t *fs) {
    return ext2_mount_impl(partition_lba, fs, 1);
}

/**
 * @brief 读取一个 ext2 块（block_size 可能为 1/2/4 KiB）到 buf。
 *
 * 性能要点：块总是扇区的整数倍且 LBA 连续，因此整块一次下发给块层
 * （block_read_sectors）。AHCI 后端会把它合成**一条** DMA 命令；旧的逐扇区
 * 写法在 4 KiB 块上要多发 7 条命令、多等 7 次握手——这是 ext2 路径上
 * 最大的一笔 I/O 开销，目录查找与 inode 读取全都走这里。
 *
 * @param fs    已挂载的文件系统实例
 * @param block 文件系统内块号（非 LBA）
 * @param buf   输出缓冲，容量须 ≥ fs->block_size
 * @return 0 成功，-1 参数非法或底层读失败
 */
int ext2_read_block(ext2_fs_t *fs, uint32_t block, uint8_t *buf)
{
    if (!fs || !fs->mounted || !buf) return -1;

    uint32_t bsize = fs->block_size;
    if (bsize > 0 && bsize <= EXT2_BC_SLOT_BYTES) {
        uint32_t set = block % g_bc_sets;
        for (uint32_t w = 0; w < EXT2_BC_WAYS; w++) {
            ext2_bcache_tag_t *t = &g_bc_tags[set][w];
            if (t->valid && t->block == block &&
                t->part_lba == fs->partition_lba && t->bsize == bsize) {
                t->ref = 1;
                memcpy(buf, ext2_bcache_slot_ptr(set, w), bsize);
                return 0;
            }
        }
        uint32_t sectors_per_block = bsize / BLOCK_SECTOR_SIZE;
        uint32_t start_lba = block * sectors_per_block;
        uint32_t ra_blocks = 1u;
        uint32_t dev_sectors = block_sector_count();
        if (sectors_per_block > 0 &&
            fs->sb.s_blocks_count > block &&
            fs->partition_lba < dev_sectors &&
            start_lba < dev_sectors - fs->partition_lba) {
            uint32_t avail_blk_fs = fs->sb.s_blocks_count - block;
            uint32_t avail_blk_dev =
                (dev_sectors - fs->partition_lba - start_lba) / sectors_per_block;
            uint32_t avail = avail_blk_fs < avail_blk_dev ? avail_blk_fs : avail_blk_dev;
            ra_blocks = avail > EXT2_BC_RA_BLOCKS ? EXT2_BC_RA_BLOCKS : avail;
            if (ra_blocks == 0u) ra_blocks = 1u;
        }
        if (block_read_sectors(fs->partition_lba + start_lba,
                               g_bc_ra_buf, ra_blocks * sectors_per_block) != 0)
            return -1;
        for (uint32_t i = 0; i < ra_blocks; i++) {
            ext2_bcache_insert(fs->partition_lba, block + i, bsize,
                               g_bc_ra_buf + (size_t)i * bsize, i == 0);
        }
        memcpy(buf, g_bc_ra_buf, bsize);
        return 0;
    }

    uint32_t sectors_per_block = fs->block_size / BLOCK_SECTOR_SIZE;
    uint32_t start_lba = block * sectors_per_block;

    return block_read_sectors(fs->partition_lba + start_lba,
                              buf, sectors_per_block) == 0 ? 0 : -1;
}

static int ext2_read_bgd(ext2_fs_t *fs, uint32_t group, ext2_bgd_t *bgd)
{
    if (!fs || !fs->mounted || !bgd) return -1;

    uint32_t bgd_block = fs->sb.s_first_data_block + 1;
    uint32_t bgd_offset = group * (fs->desc_size ? fs->desc_size : sizeof(ext2_bgd_t));
    uint32_t block_offset = bgd_offset / fs->block_size;
    uint32_t byte_offset = bgd_offset % fs->block_size;

    uint8_t *tmp = (uint8_t *)0;
    (void)tmp;

    uint8_t block_buf[4096] __attribute__((aligned(2)));
    if (fs->block_size > 4096) return -1;

    if (ext2_read_block(fs, bgd_block + block_offset, block_buf) < 0) return -1;
    memcpy(bgd, block_buf + byte_offset, sizeof(ext2_bgd_t));
    return 0;
}

int ext2_read_inode(ext2_fs_t *fs, uint32_t inode_num, ext2_inode_t *inode)
{
    if (!fs || !fs->mounted || !inode || inode_num == 0) return -1;

    uint32_t group = (inode_num - 1) / fs->sb.s_inodes_per_group;
    uint32_t index = (inode_num - 1) % fs->sb.s_inodes_per_group;

    ext2_bgd_t bgd;
    if (ext2_read_bgd(fs, group, &bgd) < 0) return -1;

    uint32_t inode_table_block = bgd.bg_inode_table;
    uint32_t inode_offset = index * fs->inode_size;
    uint32_t block_offset = inode_offset / fs->block_size;
    uint32_t byte_offset = inode_offset % fs->block_size;

    uint8_t block_buf[4096] __attribute__((aligned(2)));
    if (ext2_read_block(fs, inode_table_block + block_offset, block_buf) < 0)
        return -1;

    memcpy(inode, block_buf + byte_offset, sizeof(ext2_inode_t));
    return 0;
}

/**
 * @brief 把文件内逻辑块号翻译成磁盘物理块号（ext2 间接块解析）。
 *
 * ext2 的 inode 直接指向 12 个数据块，超出后依次走一次/二次/三次间接块。
 * 每多一级就多一次同步块读，因此这里严格按「直→单→双→三」短路返回，
 * 任何一级读失败即返回 0（ext2 约定 0 号为孔洞/无效块）。
 *
 * 注意：间接块缓冲必须 4 字节对齐——它们随后被当作 uint32_t 数组索引，
 * 只声明 aligned(2) 属于对齐不足（x86 上侥幸可用，但违反 C 对齐要求）。
 *
 * @param fs        已挂载实例（需要 block_size 计算每块地址数）
 * @param inode     已读入内存的 inode
 * @param block_idx 文件内逻辑块号（0 起）
 * @return 物理块号；0 表示越界/空洞/读失败
 */

#include "lib/ext4_extent.h"

static int ext2_extent_rd(void *ctx, uint32_t block, void *buf) {
    return ext2_read_block((ext2_fs_t *)ctx, block, buf);
}

static uint32_t ext2_inode_block(ext2_fs_t *fs, ext2_inode_t *inode, uint32_t block_idx)
{
    /* ext4：i_block 是 extent 树，不能按 15 个块指针解释 */
    if (inode->i_flags & EXT2_EXTENTS_FL)
        return ext4_extent_map_raw(ext2_extent_rd, fs,
                                   (const uint8_t *)inode->i_block,
                                   fs->block_size, block_idx);

    /* 每个间接块能装下的块地址数：ext2 块地址固定 4 字节 */
    const uint32_t addr_per_block = fs->block_size / 4;

    if (block_idx < EXT2_NDIR_BLOCKS) {
        return inode->i_block[block_idx];
    }
    block_idx -= EXT2_NDIR_BLOCKS;

    if (block_idx < addr_per_block) {
        const uint8_t *ind;
        if (ext2_read_ind_block(fs, inode->i_block[EXT2_IND_BLOCK], 0, &ind) < 0)
            return 0;
        return ((const uint32_t *)(const void *)ind)[block_idx];
    }
    block_idx -= addr_per_block;

    uint32_t dind_per = addr_per_block * addr_per_block;
    if (block_idx < dind_per) {
        uint32_t i1 = block_idx / addr_per_block;
        uint32_t i2 = block_idx % addr_per_block;
        const uint8_t *dind, *ind;
        if (ext2_read_ind_block(fs, inode->i_block[EXT2_DIND_BLOCK], 0, &dind) < 0)
            return 0;
        if (ext2_read_ind_block(fs, ((const uint32_t *)(const void *)dind)[i1], 1, &ind) < 0)
            return 0;
        return ((const uint32_t *)(const void *)ind)[i2];
    }
    block_idx -= dind_per;

    uint32_t tind_per = dind_per * addr_per_block;
    if (block_idx >= tind_per) return 0;

    uint32_t i1 = block_idx / dind_per;
    block_idx %= dind_per;
    uint32_t i2 = block_idx / addr_per_block;
    uint32_t i3 = block_idx % addr_per_block;

    const uint8_t *tind, *dind, *ind;
    if (ext2_read_ind_block(fs, inode->i_block[EXT2_TIND_BLOCK], 0, &tind) < 0)
        return 0;
    if (ext2_read_ind_block(fs, ((const uint32_t *)(const void *)tind)[i1], 1, &dind) < 0)
        return 0;
    if (ext2_read_ind_block(fs, ((const uint32_t *)(const void *)dind)[i2], 2, &ind) < 0)
        return 0;
    return ((const uint32_t *)(const void *)ind)[i3];
}

int ext2_read_file(ext2_fs_t *fs, ext2_inode_t *inode, uint32_t offset,
                   uint8_t *buf, uint32_t count)
{
    if (!fs || !fs->mounted || !inode || !buf) return -1;
    if (offset >= inode->i_size) return 0;

    uint32_t remaining = inode->i_size - offset;
    if (count > remaining) count = remaining;

    uint32_t done = 0;
    uint8_t block_buf[4096] __attribute__((aligned(2)));

    while (done < count) {
        uint32_t abs = offset + done;
        uint32_t block_idx = abs / fs->block_size;
        uint32_t block_off = abs % fs->block_size;
        uint32_t chunk = fs->block_size - block_off;
        if (chunk > count - done) chunk = count - done;

        uint32_t phys_block = ext2_inode_block(fs, inode, block_idx);
        if (!phys_block) {
            memset(buf + done, 0, chunk);
            done += chunk;
            continue;
        }

        if (ext2_read_block(fs, phys_block, block_buf) < 0) return (int)done;
        memcpy(buf + done, block_buf + block_off, chunk);
        done += chunk;
    }
    return (int)done;
}

int ext2_readdir(ext2_fs_t *fs, ext2_inode_t *inode, uint32_t index,
                 char *name, uint32_t *type)
{
    if (!fs || !fs->mounted || !inode || !name || !type) return -1;
    if ((inode->i_mode & EXT2_S_IFMT) != EXT2_S_IFDIR) return -1;

    uint8_t block_buf[4096] __attribute__((aligned(2)));
    if (fs->block_size > sizeof(block_buf)) return -1;

    uint32_t nblocks = (inode->i_size + fs->block_size - 1) / fs->block_size;
    uint32_t entry_idx = 0;

    /* 按"逻辑块"遍历，而不是按 rec_len 跨块串行推进。
     * ext4 的 htree 目录里夹着 dx_root/dx_node 索引块，它们的假目录项
     * rec_len 会覆盖整块，按链式推进会被带偏（实测 600 个文件只列出 126 个）。
     * 这里对每块单独解析，索引块（inode==0 且 rec_len==block_size）直接跳过。 */
    for (uint32_t b = 0; b < nblocks; b++) {
        uint32_t phys = ext2_inode_block(fs, inode, b);
        if (!phys) continue;
        if (ext2_read_block(fs, phys, block_buf) < 0) return -1;

        ext2_dir_entry_t *first = (ext2_dir_entry_t *)block_buf;
        if (first->inode == 0 && first->rec_len == fs->block_size)
            continue;   /* dx_root / dx_node 索引块 */

        uint32_t off = 0;
        while (off + sizeof(ext2_dir_entry_t) <= fs->block_size) {
            ext2_dir_entry_t *entry = (ext2_dir_entry_t *)(block_buf + off);
            if (entry->rec_len < 8 || off + entry->rec_len > fs->block_size) break;
            uint32_t entry_nlen = ext2_dirent_name_len(fs, entry);
            if (entry->inode != 0 && entry_nlen > 0) {
                if (entry_idx == index) {
                    uint32_t nlen = entry_nlen;
                    if (nlen > 31) nlen = 31;
                    memcpy(name, entry->name, nlen);
                    name[nlen] = '\0';
                    *type = (entry->file_type == 2) ? 1 : 0;
                    return 0;
                }
                entry_idx++;
            }
            off += entry->rec_len;
        }
    }
    return -1;
}

int ext2_iter_dir(ext2_fs_t *fs, ext2_inode_t *dir, ext2_dir_cb cb, void *ctx) {
    if (!fs || !fs->mounted || !dir || !cb) return -1;
    if ((dir->i_mode & EXT2_S_IFMT) != EXT2_S_IFDIR) return -1;

    uint8_t block_buf[4096] __attribute__((aligned(2)));
    if (fs->block_size > sizeof(block_buf)) return -1;

    uint32_t nblocks = (dir->i_size + fs->block_size - 1) / fs->block_size;
    for (uint32_t b = 0; b < nblocks; b++) {
        uint32_t phys = ext2_inode_block(fs, dir, b);
        if (!phys) continue;
        if (ext2_read_block(fs, phys, block_buf) < 0) return -1;

        ext2_dir_entry_t *first = (ext2_dir_entry_t *)block_buf;
        if (first->inode == 0 && first->rec_len == fs->block_size)
            continue;   /* htree 索引块 */

        uint32_t off = 0;
        while (off + sizeof(ext2_dir_entry_t) <= fs->block_size) {
            ext2_dir_entry_t *e = (ext2_dir_entry_t *)(block_buf + off);
            if (e->rec_len < 8 || off + e->rec_len > fs->block_size) break;
            uint32_t enlen = ext2_dirent_name_len(fs, e);
            if (e->inode && enlen) {
                char nm[64];
                uint32_t n = enlen > sizeof(nm) - 1 ? sizeof(nm) - 1 : enlen;
                memcpy(nm, e->name, n);
                nm[n] = '\0';
                if (cb(ctx, nm, e->file_type, e->inode)) return 0;
            }
            off += e->rec_len;
        }
    }
    return 0;
}

int ext2_lookup(ext2_fs_t *fs, ext2_inode_t *dir_inode,
                const char *name, uint32_t *out_inode)
{
    if (!fs || !fs->mounted || !dir_inode || !name || !out_inode) return -1;
    if ((dir_inode->i_mode & EXT2_S_IFMT) != EXT2_S_IFDIR) return -1;

    uint8_t block_buf[4096] __attribute__((aligned(2)));
    uint32_t offset = 0;
    uint32_t name_len = (uint32_t)strlen(name);

    while (offset < dir_inode->i_size) {
        uint32_t block_idx = offset / fs->block_size;
        uint32_t block_off = offset % fs->block_size;

        uint32_t phys_block = ext2_inode_block(fs, dir_inode, block_idx);
        if (!phys_block) return -1;

        if (ext2_read_block(fs, phys_block, block_buf) < 0) return -1;

        while (block_off < fs->block_size && offset < dir_inode->i_size) {
            ext2_dir_entry_t *entry = (ext2_dir_entry_t *)(block_buf + block_off);
            if (entry->rec_len == 0) return -1;

            if (entry->inode != 0 &&
                ext2_dirent_name_len(fs, entry) == name_len &&
                memcmp(entry->name, name, name_len) == 0) {
                *out_inode = entry->inode;
                return 0;
            }
            offset += entry->rec_len;
            block_off += entry->rec_len;
        }
    }
    return -1;
}

int ext2_path_to_inode(ext2_fs_t *fs, const char *path, uint32_t *out_inode)
{
    if (!fs || !fs->mounted || !path || !out_inode) return -1;

    ext2_inode_t inode;
    if (ext2_read_inode(fs, EXT2_ROOT_INO, &inode) < 0) return -1;

    if (path[0] == '/' && path[1] == '\0') {
        *out_inode = EXT2_ROOT_INO;
        return 0;
    }

    char component[64];
    const char *p = path;
    while (*p == '/') p++;

    while (*p) {
        uint32_t i = 0;
        while (*p && *p != '/' && i < 63) component[i++] = *p++;
        component[i] = '\0';
        while (*p == '/') p++;

        if (component[0] == '\0') break;

        if (ext2_lookup(fs, &inode, component, out_inode) < 0) return -1;

        if (*p) {
            if (ext2_read_inode(fs, *out_inode, &inode) < 0) return -1;
        }
    }
    return 0;
}
/* ── Write helpers ──────────────────────────────────────────── */

/**
 * @brief 写回一个 ext2 块（与 ext2_read_block 对称的合并写）。
 *
 * 同 ext2_read_block：整块一次下发，AHCI 上合成单条 DMA 写命令。
 *
 * @param fs    已挂载的文件系统实例
 * @param block 文件系统内块号（0 是合法块号，不作无效判断）
 * @param buf   待写入数据，长度 fs->block_size
 * @return 0 成功，-1 参数非法或底层写失败
 */
int ext2_write_block(ext2_fs_t *fs, uint32_t block, const uint8_t *buf)
{
    if (fs && fs->read_only) return -1;   /* ext4 布局：拒绝一切写入 */
    if (!fs || !fs->mounted || !buf || !block) return -1;
    ext2_mark_dirty(fs);
    for (int s = 0; s < EXT2_IND_SLOTS; s++) {
        if (g_ind_slot_block[s] == block)
            g_ind_slot_block[s] = 0;
    }
    uint32_t spb = fs->block_size / BLOCK_SECTOR_SIZE;
    uint32_t start = block * spb;
    if (block_write_sectors(fs->partition_lba + start, buf, spb) != 0)
        return -1;
    if (fs->block_size <= EXT2_BC_SLOT_BYTES) {
        uint32_t set = block % g_bc_sets;
        for (uint32_t w = 0; w < EXT2_BC_WAYS; w++) {
            ext2_bcache_tag_t *t = &g_bc_tags[set][w];
            if (t->valid && t->block == block &&
                t->part_lba == fs->partition_lba && t->bsize == fs->block_size) {
                memcpy(ext2_bcache_slot_ptr(set, w), buf, fs->block_size);
                t->ref = 1;
                break;
            }
        }
    }
    return 0;
}

static int ext2_write_bgd_with_bm(ext2_fs_t *fs, uint32_t group, const ext2_bgd_t *bgd,
                                  int bm_kind, const uint8_t *bm, uint32_t bm_bits)
{
    uint32_t bgd_block = fs->sb.s_first_data_block + 1;
    uint32_t dsz = fs->desc_size ? fs->desc_size : sizeof(ext2_bgd_t);
    uint32_t bgd_offset = group * dsz;
    uint32_t block_offset = bgd_offset / fs->block_size;
    uint32_t byte_offset  = bgd_offset % fs->block_size;
    uint8_t block_buf[4096] __attribute__((aligned(2)));
    if (fs->block_size > 4096) return -1;
    if (ext2_read_block(fs, bgd_block + block_offset, block_buf) < 0) return -1;
    memcpy(block_buf + byte_offset, bgd, sizeof(ext2_bgd_t));
    if (bm_kind > 0 && bm) {
        ext4_update_bm_csum_in_bgd(fs, block_buf + byte_offset, bm_kind == 2, bm, bm_bits);
    }
    ext4_sign_bgd_buf(fs, group, block_buf + byte_offset);
    return ext2_write_block(fs, bgd_block + block_offset, block_buf);
}

static int ext2_write_bgd(ext2_fs_t *fs, uint32_t group, const ext2_bgd_t *bgd)
{
    return ext2_write_bgd_with_bm(fs, group, bgd, 0, NULL, 0);
}

static int ext2_write_superblock(ext2_fs_t *fs)
{
    if (!fs || fs->read_only) return -1;
    uint8_t sb_raw[EXT2_SUPERBLOCK_SIZE] __attribute__((aligned(2)));
    uint32_t sb_lba = EXT2_SUPERBLOCK_OFFSET / BLOCK_SECTOR_SIZE;
    uint32_t sectors = EXT2_SUPERBLOCK_SIZE / BLOCK_SECTOR_SIZE;
    if (block_read_sectors(fs->partition_lba + sb_lba, sb_raw, sectors) != 0)
        return -1;
    uint32_t copy_sz = sizeof(ext2_superblock_t);
    if (copy_sz > EXT2_SUPERBLOCK_SIZE) copy_sz = EXT2_SUPERBLOCK_SIZE;
    memcpy(sb_raw, &fs->sb, copy_sz);
    if (fs->has_metadata_csum) {
        uint32_t c = hbos_crc32c_raw(0xFFFFFFFFu, sb_raw, 0x3FCu);
        memcpy(sb_raw + 0x3FCu, &c, 4);
    }
    ext2_bcache_invalidate_block(fs->partition_lba, 0u);
    ext2_bcache_invalidate_block(fs->partition_lba, 1u);
    return block_write_sectors(fs->partition_lba + sb_lba, sb_raw, sectors) == 0 ? 0 : -1;
}

int ext2_sync(ext2_fs_t *fs) {
    if (!fs || !fs->mounted) return -EINVAL;
    if (fs->read_only) return 0;              /* 只读卷：不写超级块 */
    fs->sb.s_state |= EXT2_VALID_FS;
    fs->sb.s_wtime = ext2_now();
    return ext2_write_superblock(fs) < 0 ? -EIO : 0;
}

int ext2_write_inode(ext2_fs_t *fs, uint32_t inode_num, const ext2_inode_t *inode)
{
    if (!fs || !fs->mounted || !inode || inode_num == 0) return -EINVAL;
    if (fs->read_only) return -EROFS;
    uint32_t group = (inode_num - 1) / fs->sb.s_inodes_per_group;
    uint32_t index = (inode_num - 1) % fs->sb.s_inodes_per_group;
    ext2_bgd_t bgd;
    if (ext2_read_bgd(fs, group, &bgd) < 0) return -1;
    uint32_t inode_offset = index * fs->inode_size;
    uint32_t block_off = inode_offset / fs->block_size;
    uint32_t byte_off  = inode_offset % fs->block_size;
    uint8_t block_buf[4096] __attribute__((aligned(2)));
    if (fs->block_size > 4096) return -1;
    if (ext2_read_block(fs, bgd.bg_inode_table + block_off, block_buf) < 0) return -1;
    uint8_t *raw = block_buf + byte_off;
    memcpy(raw, inode, sizeof(ext2_inode_t));
    if (fs->has_metadata_csum) {
        if (fs->inode_size >= 160) {
            uint16_t extra = 0;
            memcpy(&extra, raw + 0x80, 2);
            if (extra == 0) {
                extra = 32u;
                memcpy(raw + 0x80, &extra, 2);
            }
        }
        raw[0x7C] = 0;
        raw[0x7D] = 0;
        if (fs->inode_size >= 132) {
            raw[0x82] = 0;
            raw[0x83] = 0;
        }
        uint32_t seed = ext4_csum_ino_gen(fs, inode_num, inode->i_generation);
        uint32_t c = hbos_crc32c_raw(seed, raw, fs->inode_size);
        raw[0x7C] = (uint8_t)(c & 0xFFu);
        raw[0x7D] = (uint8_t)((c >> 8) & 0xFFu);
        if (fs->inode_size >= 132) {
            raw[0x82] = (uint8_t)((c >> 16) & 0xFFu);
            raw[0x83] = (uint8_t)((c >> 24) & 0xFFu);
        }
    }
    return ext2_write_block(fs, bgd.bg_inode_table + block_off, block_buf);
}

/* ── Block / inode allocator ────────────────────────────────── */

/**
 * @brief 在位图中查找第一个为 0（空闲）的位，按 64 位字批量跳过已占满区间。
 *
 * 分配器的实际负载：一个「几乎写满」的组里，逐位扫描要做 blocks_per_group
 * （常见 8192）次移位判断才能确认该组已满。整字比较后，同样只需 128 次
 * 比较，命中时再用 ctz 直接算出位号——语义与逐位扫描完全一致（都返回最小
 * 空闲位），只是常数小两个数量级。
 *
 * 用 memcpy 取值而非强转 uint64_t*：位图缓冲位于栈上、只保证 8 字节以下
 * 对齐，直接解引用会违反对齐要求。
 *
 * @param bm    位图缓冲区
 * @param limit 有效位数（组内块数 / 组内 inode 数，可能不是 64 的整数倍）
 * @param out   输出：第一个空闲位的位号
 * @return 1 找到，0 该组已满
 */
static int bitmap_first_free(const uint8_t *bm, uint32_t limit, uint32_t *out)
{
    uint32_t i = 0;
    for (; i + 64u <= limit; i += 64u) {
        uint64_t w;
        memcpy(&w, bm + (i >> 3), sizeof(w));
        if (w == ~0ULL) continue;                      /* 64 个全占用：整字跳过 */
        *out = i + (uint32_t)__builtin_ctzll(~w);      /* 最低 0 位即空闲位 */
        return 1;
    }
    for (; i < limit; i++) {                           /* 尾部不足 64 位 */
        if (!(bm[i >> 3] & (1u << (i & 7u)))) { *out = i; return 1; }
    }
    return 0;
}

/**
 * @brief 分配一个数据块：置位块位图、递减组/超级块空闲计数并落盘。
 *
 * 扫描顺序固定从组 0 开始（结果确定，便于测试与 fsck 互认）；组级
 * bg_free_blocks_count 为 0 的组在读位图前就被排除，因此满盘的代价只有
 * 每组一次 BGD 读，而非整卷位图扫描。
 *
 * @param fs 已挂载实例
 * @return 分配到的物理块号；0 表示磁盘已满或写回失败（0 是保留无效块号）
 */
uint32_t ext2_alloc_block(ext2_fs_t *fs)
{
    if (!fs || !fs->mounted || fs->read_only) return 0;
    if (fs->sb.s_free_blocks_count == 0) return 0;
    uint8_t bitmap[EXT2_BITMAP_BUF_BYTES] __attribute__((aligned(2)));
    for (uint32_t g = 0; g < fs->block_group_count; g++) {
        ext2_bgd_t bgd;
        if (ext2_read_bgd(fs, g, &bgd) < 0) continue;
        if (bgd.bg_free_blocks_count == 0) continue;   /* 组满：免读位图 */
        uint32_t bpg = fs->sb.s_blocks_per_group;
        /* 卷参数来自磁盘镜像，可能损坏或被恶意构造：位图必须装得进栈缓冲，
         * 否则宁可视为无效组，也不能越界读写栈。 */
        if (bpg == 0 || (bpg + 7u) / 8u > sizeof(bitmap)) continue;
        if (ext2_read_block(fs, bgd.bg_block_bitmap, bitmap) < 0) continue;
        uint32_t i;
        if (!bitmap_first_free(bitmap, bpg, &i)) continue;
        bitmap[i >> 3] |= (uint8_t)(1u << (i & 7u));
        if (ext2_write_block(fs, bgd.bg_block_bitmap, bitmap) < 0) return 0;
        /* 计数来自磁盘，可能已经被写坏：先夹住再减，避免无符号下溢成
         * 约 42 亿，让 e2fsck 看到"空闲块比卷还大"。 */
        if (bgd.bg_free_blocks_count) bgd.bg_free_blocks_count--;
        ext2_write_bgd_with_bm(fs, g, &bgd, 1, bitmap, bpg);
        if (fs->sb.s_free_blocks_count) fs->sb.s_free_blocks_count--;
        ext2_write_superblock(fs);
        return g * bpg + i + fs->sb.s_first_data_block;
    }
    return 0;
}

int ext2_free_block(ext2_fs_t *fs, uint32_t block)
{
    if (!fs || !fs->mounted || !block) return -EINVAL;
    if (fs->read_only) return -EROFS;
    if (block >= fs->sb.s_blocks_count) return -EINVAL;
    uint32_t bpg = fs->sb.s_blocks_per_group;
    if (bpg == 0) return -1;
    if ((bpg + 7u) / 8u > EXT2_BITMAP_BUF_BYTES) return -1;
    uint32_t adj = block - fs->sb.s_first_data_block;
    uint32_t g = adj / bpg, i = adj % bpg;
    if (g >= fs->block_group_count) return -1;
    ext2_bgd_t bgd;
    if (ext2_read_bgd(fs, g, &bgd) < 0) return -1;
    uint8_t bitmap[EXT2_BITMAP_BUF_BYTES] __attribute__((aligned(2)));
    if (ext2_read_block(fs, bgd.bg_block_bitmap, bitmap) < 0) return -1;
    bitmap[i / 8] &= ~(1u << (i % 8));
    if (ext2_write_block(fs, bgd.bg_block_bitmap, bitmap) < 0) return -1;
    bgd.bg_free_blocks_count++;
    ext2_write_bgd_with_bm(fs, g, &bgd, 1, bitmap, bpg);
    fs->sb.s_free_blocks_count++;
    return ext2_write_superblock(fs);
}

/**
 * @brief 分配一个 inode（与 ext2_alloc_block 同构，扫 inode 位图）。
 *
 * inode 号从 1 起算且 1/2 号保留（坏块表/根目录），因此返回值恒 ≥ 3：
 * 组号 0 且位号 0、1 对应 inode 1、2，ext2 约定它们恒为占用位，正常卷上
 * 不会命中；这里保持与旧实现完全一致的取值公式 g * ipg + i + 1。
 *
 * @param fs 已挂载实例
 * @return 新 inode 号；0 表示 inode 表已满或写回失败
 */
uint32_t ext2_alloc_inode(ext2_fs_t *fs)
{
    if (!fs || !fs->mounted || fs->read_only) return 0;
    if (fs->sb.s_free_inodes_count == 0) return 0;
    uint8_t bitmap[EXT2_BITMAP_BUF_BYTES] __attribute__((aligned(2)));
    for (uint32_t g = 0; g < fs->block_group_count; g++) {
        ext2_bgd_t bgd;
        if (ext2_read_bgd(fs, g, &bgd) < 0) continue;
        if (bgd.bg_free_inodes_count == 0) continue;   /* 组满：免读位图 */
        uint32_t ipg = fs->sb.s_inodes_per_group;
        if (ipg == 0 || (ipg + 7u) / 8u > sizeof(bitmap)) continue;
        if (ext2_read_block(fs, bgd.bg_inode_bitmap, bitmap) < 0) continue;
        uint32_t i;
        if (!bitmap_first_free(bitmap, ipg, &i)) continue;
        bitmap[i >> 3] |= (uint8_t)(1u << (i & 7u));
        if (ext2_write_block(fs, bgd.bg_inode_bitmap, bitmap) < 0) return 0;
        if (bgd.bg_free_inodes_count) bgd.bg_free_inodes_count--;
        ext2_write_bgd_with_bm(fs, g, &bgd, 2, bitmap, ipg);
        if (fs->sb.s_free_inodes_count) fs->sb.s_free_inodes_count--;
        ext2_write_superblock(fs);
        return g * ipg + i + 1;
    }
    return 0;
}

int ext2_free_inode(ext2_fs_t *fs, uint32_t inode_num)
{
    if (!fs || !fs->mounted || inode_num == 0) return -EINVAL;
    if (fs->read_only) return -EROFS;
    uint32_t ipg = fs->sb.s_inodes_per_group;
    if (ipg == 0 || (ipg + 7u) / 8u > EXT2_BITMAP_BUF_BYTES) return -1;
    uint32_t g = (inode_num - 1) / ipg, i = (inode_num - 1) % ipg;
    if (g >= fs->block_group_count) return -1;         /* 越界 inode 号 */
    ext2_bgd_t bgd;
    if (ext2_read_bgd(fs, g, &bgd) < 0) return -1;
    uint8_t bitmap[EXT2_BITMAP_BUF_BYTES] __attribute__((aligned(2)));
    if (ext2_read_block(fs, bgd.bg_inode_bitmap, bitmap) < 0) return -1;
    bitmap[i >> 3] &= (uint8_t)~(1u << (i & 7u));
    if (ext2_write_block(fs, bgd.bg_inode_bitmap, bitmap) < 0) return -1;
    if (bgd.bg_free_inodes_count < 0xFFFFu) bgd.bg_free_inodes_count++;
    ext2_write_bgd_with_bm(fs, g, &bgd, 2, bitmap, ipg);
    if (fs->sb.s_free_inodes_count < fs->sb.s_inodes_count) fs->sb.s_free_inodes_count++;
    return ext2_write_superblock(fs);
}

/* ── Inode block map write ──────────────────────────────────── */

/*
 * 写路径的共享缓冲（BSS，不是栈）
 * ═══════════════════════════════
 * 内核任务栈只有 8 KiB，而 ext2 的块缓冲天然是 1~4 KiB。若在
 * ext2_write_file() 里放一个栈缓冲、它调用的 ext2_inode_set_block() 再放一个，
 * 单条写路径就吃掉 8 KiB —— 比任何逻辑 bug 都更早把内核打死。因此这里按用途
 * 分工固定 5 个静态槽：数据块 I/O、块映射、间接块回收（3 级各一）。
 *
 * 并发前提：内核是单核协作式调度，这些函数内部没有任何让出点（无
 * task_yield / 阻塞 I/O 等待），所以静态缓冲不会被另一个任务中途改写 ——
 * 与 g_ind_slot 那套缓存的假设完全相同。
 */
static uint8_t g_io_buf[4096]   __attribute__((aligned(8)));
static uint8_t g_map_buf[4096]  __attribute__((aligned(8)));
static uint8_t g_free_buf[3][4096] __attribute__((aligned(8)));

typedef struct {
    ext2_fs_t *fs;
    uint32_t   ino;
    uint32_t   gen;
} ext4_ext_ctx_t;

static int ext4_cb_wr(void *ctx, uint32_t blk, const void *buf) {
    ext4_ext_ctx_t *c = (ext4_ext_ctx_t *)ctx;
    return ext2_write_block(c->fs, blk, (const uint8_t *)buf);
}
static int ext4_cb_rd(void *ctx, uint32_t blk, void *buf) {
    ext4_ext_ctx_t *c = (ext4_ext_ctx_t *)ctx;
    return ext2_read_block(c->fs, blk, (uint8_t *)buf);
}
static uint32_t ext4_cb_alloc(void *ctx) {
    ext4_ext_ctx_t *c = (ext4_ext_ctx_t *)ctx;
    return ext2_alloc_block(c->fs);
}
static int ext4_cb_free(void *ctx, uint32_t blk) {
    ext4_ext_ctx_t *c = (ext4_ext_ctx_t *)ctx;
    return ext2_free_block(c->fs, blk);
}
static void ext4_cb_sign(void *ctx, void *blk_buf, uint32_t block_size) {
    ext4_ext_ctx_t *c = (ext4_ext_ctx_t *)ctx;
    if (!c->fs->has_metadata_csum || block_size < 16u) return;
    uint32_t seed = ext4_csum_ino_gen(c->fs, c->ino, c->gen);
    uint32_t sum = hbos_crc32c_raw(seed, blk_buf, block_size - 4u);
    memcpy((uint8_t *)blk_buf + block_size - 4u, &sum, 4);
}
static void ext4_fill_ext_ops(ext4_ext_ctx_t *ectx, ext4_extent_ops_t *ops,
                              ext2_fs_t *fs, uint32_t ino, uint32_t gen) {
    ectx->fs = fs; ectx->ino = ino; ectx->gen = gen;
    ops->rd = ext4_cb_rd;
    ops->wr = ext4_cb_wr;
    ops->alloc_blk = ext4_cb_alloc;
    ops->free_blk = ext4_cb_free;
    ops->sign_blk = fs->has_metadata_csum ? ext4_cb_sign : NULL;
    ops->buf = g_map_buf;
    ops->buf2 = g_free_buf[0];
    ops->has_csum_tail = fs->has_metadata_csum ? 1 : 0;
}

static void ext4_sign_dir_blk(const ext2_fs_t *fs, uint32_t dir_ino,
                              const ext2_inode_t *dir, uint8_t *blk) {
    if (!fs->has_metadata_csum || fs->block_size < 24u) return;
    uint32_t tail_off = fs->block_size - 12u;
    memset(blk + tail_off, 0, 12u);
    ext2_dir_entry_t *tail = (ext2_dir_entry_t *)(void *)(blk + tail_off);
    tail->inode = 0;
    tail->rec_len = 12u;
    tail->name_len = 0;
    tail->file_type = 0xDEu;
    uint32_t seed = ext4_csum_ino_gen(fs, dir_ino, dir ? dir->i_generation : 0u);
    uint32_t c = hbos_crc32c_raw(seed, blk, tail_off);
    memcpy(blk + fs->block_size - 4u, &c, 4);
}

/** 目录项 file_type → 目录项类型字节（无 FILETYPE 特性时该字段另作他用）。 */
static void ext2_dirent_set_name(ext2_fs_t *fs, ext2_dir_entry_t *e,
                                 const char *name, uint32_t name_len,
                                 uint8_t file_type) {
    if (fs->has_filetype) {
        e->name_len = (uint8_t)name_len;
        e->file_type = file_type;
    } else {
        /* 老 ext2（无 INCOMPAT_FILETYPE）：name_len 是 16 位，第 7 字节是高位 */
        e->name_len = (uint8_t)(name_len & 0xFFu);
        e->file_type = (uint8_t)(name_len >> 8);
    }
    memcpy(e->name, name, name_len);
}

/** 由 inode 的 mode 推出目录项 file_type。 */
static uint8_t ext2_ftype_from_mode(uint16_t mode) {
    switch (mode & EXT2_S_IFMT) {
    case EXT2_S_IFDIR: return EXT2_FT_DIR;
    case EXT2_S_IFLNK: return EXT2_FT_SYMLINK;
    default:           return EXT2_FT_REG_FILE;
    }
}

/**
 * @brief 把逻辑块 idx 指向物理块 phys；必要时分配一级/二级/三级间接块。
 *
 * @param meta_out 输出：本调用顺带分配的**元数据块**数（间接块本身）。
 *                 调用方必须把它计入 i_blocks —— ext2 的 i_blocks 含间接块，
 *                 少算会让 e2fsck 报 "i_blocks is N, should be M"。
 * @return 0 成功；-ENOSPC 无空闲块；-EFBIG 逻辑块号超出 ext2 寻址范围；
 *         -EIO 底层读写失败。失败时 inode 内容可能已被部分修改（调用方按
 *         失败处理即可，不要继续写）。
 */
static int ext2_inode_set_block_ino(ext2_fs_t *fs, uint32_t ino, ext2_inode_t *inode,
                                    uint32_t block_idx, uint32_t phys,
                                    uint32_t *meta_out)
{
    if (inode->i_flags & EXT2_EXTENTS_FL) {
        ext4_ext_ctx_t ectx;
        ext4_extent_ops_t ops;
        ext4_fill_ext_ops(&ectx, &ops, fs, ino, inode->i_generation);
        return ext4_extent_insert(&ops, &ectx, (uint8_t *)inode->i_block,
                                  fs->block_size, block_idx, phys, meta_out);
    }
    uint32_t apb = fs->block_size / 4;

    if (block_idx < EXT2_NDIR_BLOCKS) {
        inode->i_block[block_idx] = phys;
        return 0;
    }
    block_idx -= EXT2_NDIR_BLOCKS;

    if (block_idx < apb) {
        if (!inode->i_block[EXT2_IND_BLOCK]) {
            uint32_t nb = ext2_alloc_block(fs);
            if (!nb) return -ENOSPC;
            memset(g_map_buf, 0, fs->block_size);
            if (ext2_write_block(fs, nb, g_map_buf) < 0) {
                (void)ext2_free_block(fs, nb);
                return -EIO;
            }
            inode->i_block[EXT2_IND_BLOCK] = nb;
            if (meta_out) (*meta_out)++;
        }
        if (ext2_read_block(fs, inode->i_block[EXT2_IND_BLOCK], g_map_buf) < 0)
            return -EIO;
        ((uint32_t *)(void *)g_map_buf)[block_idx] = phys;
        return ext2_write_block(fs, inode->i_block[EXT2_IND_BLOCK], g_map_buf) < 0
                   ? -EIO : 0;
    }
    block_idx -= apb;

    if (block_idx < apb * apb) {
        if (!inode->i_block[EXT2_DIND_BLOCK]) {
            uint32_t nb = ext2_alloc_block(fs);
            if (!nb) return -ENOSPC;
            memset(g_map_buf, 0, fs->block_size);
            if (ext2_write_block(fs, nb, g_map_buf) < 0) {
                (void)ext2_free_block(fs, nb);
                return -EIO;
            }
            inode->i_block[EXT2_DIND_BLOCK] = nb;
            if (meta_out) (*meta_out)++;
        }
        uint32_t l1 = block_idx / apb;
        uint32_t l2 = block_idx % apb;
        if (ext2_read_block(fs, inode->i_block[EXT2_DIND_BLOCK], g_map_buf) < 0)
            return -EIO;
        uint32_t ind2 = ((uint32_t *)(void *)g_map_buf)[l1];
        if (!ind2) {
            ind2 = ext2_alloc_block(fs);
            if (!ind2) return -ENOSPC;
            ((uint32_t *)(void *)g_map_buf)[l1] = ind2;
            if (ext2_write_block(fs, inode->i_block[EXT2_DIND_BLOCK], g_map_buf) < 0)
                return -EIO;
            memset(g_map_buf, 0, fs->block_size);
            if (ext2_write_block(fs, ind2, g_map_buf) < 0) return -EIO;
            if (meta_out) (*meta_out)++;
        }
        if (ext2_read_block(fs, ind2, g_map_buf) < 0) return -EIO;
        ((uint32_t *)(void *)g_map_buf)[l2] = phys;
        return ext2_write_block(fs, ind2, g_map_buf) < 0 ? -EIO : 0;
    }
    block_idx -= apb * apb;

    if (block_idx >= apb * apb * apb) return -EFBIG;

    /* 三级间接：ext2 上限 4 TiB（4 KiB 块），实际很少走到 */
    if (!inode->i_block[EXT2_TIND_BLOCK]) {
        uint32_t nb = ext2_alloc_block(fs);
        if (!nb) return -ENOSPC;
        memset(g_map_buf, 0, fs->block_size);
        if (ext2_write_block(fs, nb, g_map_buf) < 0) {
            (void)ext2_free_block(fs, nb);
            return -EIO;
        }
        inode->i_block[EXT2_TIND_BLOCK] = nb;
        if (meta_out) (*meta_out)++;
    }
    uint32_t i1 = block_idx / (apb * apb);
    block_idx %= apb * apb;
    uint32_t i2 = block_idx / apb;
    uint32_t i3 = block_idx % apb;
    if (ext2_read_block(fs, inode->i_block[EXT2_TIND_BLOCK], g_map_buf) < 0)
        return -EIO;
    uint32_t dind = ((uint32_t *)(void *)g_map_buf)[i1];
    if (!dind) {
        dind = ext2_alloc_block(fs);
        if (!dind) return -ENOSPC;
        ((uint32_t *)(void *)g_map_buf)[i1] = dind;
        if (ext2_write_block(fs, inode->i_block[EXT2_TIND_BLOCK], g_map_buf) < 0)
            return -EIO;
        memset(g_map_buf, 0, fs->block_size);
        if (ext2_write_block(fs, dind, g_map_buf) < 0) return -EIO;
        if (meta_out) (*meta_out)++;
    }
    if (ext2_read_block(fs, dind, g_map_buf) < 0) return -EIO;
    uint32_t ind = ((uint32_t *)(void *)g_map_buf)[i2];
    if (!ind) {
        ind = ext2_alloc_block(fs);
        if (!ind) return -ENOSPC;
        ((uint32_t *)(void *)g_map_buf)[i2] = ind;
        if (ext2_write_block(fs, dind, g_map_buf) < 0) return -EIO;
        memset(g_map_buf, 0, fs->block_size);
        if (ext2_write_block(fs, ind, g_map_buf) < 0) return -EIO;
        if (meta_out) (*meta_out)++;
    }
    if (ext2_read_block(fs, ind, g_map_buf) < 0) return -EIO;
    ((uint32_t *)(void *)g_map_buf)[i3] = phys;
    return ext2_write_block(fs, ind, g_map_buf) < 0 ? -EIO : 0;
}

/**
 * @brief 递归回收一棵间接块子树里的全部数据块，最后归还间接块本身。
 *
 * @param blk   指向父节点（或 inode）里的块号字段；回收成功后写回 0
 * @param level 1=单级 2=双级 3=三级
 * @return 回收到的块数（数据块 + 元数据块）
 */
static uint32_t ext2_release_ind(ext2_fs_t *fs, uint32_t blk, int level)
{
    if (!blk || level < 1 || level > 3) return 0;
    uint8_t *buf = g_free_buf[level - 1];
    if (fs->block_size > sizeof(g_free_buf[0])) return 0;
    if (ext2_read_block(fs, blk, buf) < 0) return 0;

    uint32_t apb = fs->block_size / 4;
    uint32_t freed = 0;
    for (uint32_t i = 0; i < apb; i++) {
        uint32_t e = ((uint32_t *)(void *)buf)[i];
        if (!e) continue;
        if (level == 1) {
            if (ext2_free_block(fs, e) == 0) freed++;
        } else {
            freed += ext2_release_ind(fs, e, level - 1);
        }
    }
    if (ext2_free_block(fs, blk) == 0) freed++;
    return freed;
}

/** 释放 inode 引用的全部块（直接/间接 或 ext4 extent 树），并清零块指针。 */
static uint32_t ext2_inode_release_all_ino(ext2_fs_t *fs, uint32_t ino, ext2_inode_t *inode)
{
    if (inode->i_flags & EXT2_EXTENTS_FL) {
        ext4_ext_ctx_t ectx;
        ext4_extent_ops_t ops;
        ext4_fill_ext_ops(&ectx, &ops, fs, ino, inode->i_generation);
        uint32_t meta = 0;
        (void)ext4_extent_truncate_from(&ops, &ectx, (uint8_t *)inode->i_block,
                                        fs->block_size, 0, &meta);
        ext4_extent_init_root((uint8_t *)inode->i_block);
        inode->i_blocks = 0;
        return meta;
    }
    uint32_t freed = 0;
    for (uint32_t i = 0; i < EXT2_NDIR_BLOCKS; i++) {
        if (!inode->i_block[i]) continue;
        if (ext2_free_block(fs, inode->i_block[i]) == 0) freed++;
        inode->i_block[i] = 0;
    }
    freed += ext2_release_ind(fs, inode->i_block[EXT2_IND_BLOCK], 1);
    freed += ext2_release_ind(fs, inode->i_block[EXT2_DIND_BLOCK], 2);
    freed += ext2_release_ind(fs, inode->i_block[EXT2_TIND_BLOCK], 3);
    memset(inode->i_block, 0, sizeof(inode->i_block));
    inode->i_blocks = 0;
    return freed;
}

/**
 * @brief 回收已经全空的间接块（truncate 尾部清理用）。
 *
 * 与 ext2_release_ind 的分工：这个函数**不动数据块**（它们已经被逐块释放），
 * 只把因此变空的间接块还给文件系统。返回回收的元数据块数。
 *
 * @param blk   指向 inode 里的块号字段，回收后置 0
 * @param level 1=单级 2=双级 3=三级
 */
static uint32_t ext2_prune_ind(ext2_fs_t *fs, uint32_t blk, int level,
                               uint32_t *out_blk)
{
    if (out_blk) *out_blk = blk;
    if (!blk || level < 1 || level > 3) return 0;
    uint8_t *buf = g_free_buf[level - 1];
    if (fs->block_size > sizeof(g_free_buf[0])) return 0;
    if (ext2_read_block(fs, blk, buf) < 0) return 0;

    uint32_t apb = fs->block_size / 4;
    uint32_t freed = 0;
    int any = 0, dirty = 0;
    for (uint32_t i = 0; i < apb; i++) {
        uint32_t e = ((uint32_t *)(void *)buf)[i];
        if (!e) continue;
        if (level > 1) {
            uint32_t sub = 0;
            freed += ext2_prune_ind(fs, e, level - 1, &sub);
            if (sub != e) { ((uint32_t *)(void *)buf)[i] = sub; dirty = 1; }
            if (sub) any = 1;
        } else {
            any = 1;
        }
    }
    if (dirty && any) (void)ext2_write_block(fs, blk, buf);
    if (!any) {
        if (ext2_free_block(fs, blk) == 0) {
            if (out_blk) *out_blk = 0;
            freed++;
        }
    }
    return freed;
}

/* ── File write ─────────────────────────────────────────────── */

int ext2_write_file(ext2_fs_t *fs, uint32_t inode_num,
                    uint32_t offset, const uint8_t *buf, uint32_t count)
{
    int err = ext2_writable(fs);
    if (err) return err;
    if (!buf || !count) return -EINVAL;
    if (count > 0xFFFFFFFFu - offset) return -EFBIG;

    ext2_inode_t inode;
    if (ext2_read_inode(fs, inode_num, &inode) < 0) return -EIO;
    if ((inode.i_mode & EXT2_S_IFMT) == EXT2_S_IFDIR) return -EISDIR;

    uint32_t done = 0;
    while (done < count) {
        uint32_t abs = offset + done;
        uint32_t bidx = abs / fs->block_size;
        uint32_t boff = abs % fs->block_size;
        uint32_t chunk = fs->block_size - boff;
        if (chunk > count - done) chunk = count - done;

        uint32_t phys = ext2_inode_block(fs, &inode, bidx);
        if (!phys) {
            phys = ext2_alloc_block(fs);
            if (!phys) return done ? (int)done : -ENOSPC;
            uint32_t meta = 0;
            int r = ext2_inode_set_block_ino(fs, inode_num, &inode, bidx, phys, &meta);
            if (r < 0) {
                (void)ext2_free_block(fs, phys);
                return done ? (int)done : r;
            }
            inode.i_blocks += (1u + meta) * (fs->block_size / 512);
            memset(g_io_buf, 0, fs->block_size);
        } else if (ext2_read_block(fs, phys, g_io_buf) < 0) {
            return done ? (int)done : -EIO;
        }
        memcpy(g_io_buf + boff, buf + done, chunk);
        if (ext2_write_block(fs, phys, g_io_buf) < 0)
            return done ? (int)done : -EIO;
        done += chunk;
    }

    if (offset + done > inode.i_size) inode.i_size = offset + done;
    inode.i_mtime = ext2_now();
    inode.i_ctime = inode.i_mtime;
    if (ext2_write_inode(fs, inode_num, &inode) < 0) return done ? (int)done : -EIO;
    return (int)done;
}

/* ── Directory entry helpers ────────────────────────────────── */

/**
 * @brief 往目录里加一个名字（必要时扩展目录块）。
 *
 * @param dir 父目录 inode（会被就地更新 i_size/i_blocks/时间戳并落盘）
 * @return 0 成功；-ENOSPC 目录块分配失败；-EIO 读写失败；-ENAMETOOLONG 名字太长
 *
 * 不变量：返回非 0 时目录内容未被修改。
 */
static int ext2_dir_add(ext2_fs_t *fs, uint32_t dir_ino, ext2_inode_t *dir,
                        const char *name, uint32_t name_len,
                        uint32_t ino, uint8_t file_type)
{
    uint32_t needed = (uint32_t)(sizeof(ext2_dir_entry_t) + name_len + 3u) & ~3u;
    if (needed > fs->block_size) return -EINVAL;   /* 没有 ENAMETOOLONG：名字长度按 EINVAL 拒绝 */

    uint32_t limit = (fs->has_metadata_csum && fs->block_size > 24u)
                         ? (fs->block_size - 12u) : fs->block_size;
    uint32_t nblocks = (dir->i_size + fs->block_size - 1) / fs->block_size;
    for (uint32_t b = 0; b < nblocks; b++) {
        uint32_t phys = ext2_inode_block(fs, dir, b);
        if (!phys) continue;
        if (ext2_read_block(fs, phys, g_io_buf) < 0) return -EIO;

        uint32_t off = 0;
        while (off + sizeof(ext2_dir_entry_t) <= limit) {
            ext2_dir_entry_t *e = (ext2_dir_entry_t *)(void *)(g_io_buf + off);
            if (e->rec_len < sizeof(ext2_dir_entry_t) ||
                off + e->rec_len > limit)
                break;
            uint32_t nlen = ext2_dirent_name_len(fs, e);
            uint32_t real_len = (uint32_t)(sizeof(ext2_dir_entry_t) + nlen + 3u) & ~3u;
            uint32_t slack = e->rec_len - real_len;
            uint16_t old_rec = e->rec_len;
            if (e->inode == 0) { slack = e->rec_len; real_len = 0; }
            if (slack >= needed) {
                uint32_t entry_off = off;
                if (real_len) {
                    e->rec_len = (uint16_t)real_len;
                    entry_off += real_len;
                }
                ext2_dir_entry_t *ne =
                    (ext2_dir_entry_t *)(void *)(g_io_buf + entry_off);
                memset(ne, 0, sizeof(ext2_dir_entry_t));  /* 清掉旧名字残留 */
                ne->inode = ino;
                ne->rec_len = (uint16_t)(real_len ? slack : old_rec);
                ext2_dirent_set_name(fs, ne, name, name_len, file_type);
                ext4_sign_dir_blk(fs, dir_ino, dir, g_io_buf);
                if (ext2_write_block(fs, phys, g_io_buf) < 0) return -EIO;
                ext2_touch_dir(fs, dir_ino, dir);
                return 0;
            }
            off += e->rec_len;
        }
    }

    /* 现有块都塞不下：追加一个新目录块 */
    if (dir->i_size % fs->block_size) return -EIO;   /* 目录尺寸必须块对齐 */
    uint32_t new_blk = ext2_alloc_block(fs);
    if (!new_blk) return -ENOSPC;
    memset(g_io_buf, 0, fs->block_size);
    ext2_dir_entry_t *e = (ext2_dir_entry_t *)(void *)g_io_buf;
    e->inode = ino;
    e->rec_len = (uint16_t)limit;
    ext2_dirent_set_name(fs, e, name, name_len, file_type);
    ext4_sign_dir_blk(fs, dir_ino, dir, g_io_buf);
    if (ext2_write_block(fs, new_blk, g_io_buf) < 0) {
        (void)ext2_free_block(fs, new_blk);
        return -EIO;
    }
    uint32_t bidx = dir->i_size / fs->block_size;
    uint32_t meta = 0;
    int r = ext2_inode_set_block_ino(fs, dir_ino, dir, bidx, new_blk, &meta);
    if (r < 0) {
        (void)ext2_free_block(fs, new_blk);
        return r;
    }
    dir->i_size += fs->block_size;
    dir->i_blocks += (1u + meta) * (fs->block_size / 512);
    ext2_touch_dir(fs, dir_ino, dir);
    return 0;
}

/**
 * @brief 从目录里摘掉一个名字，返回它指向的 inode 号。
 *
 * 摘除后与**前一个**项合并 rec_len（POSIX 目录块的标准回收方式）：不合并
 * 会让目录在反复 create/unlink 后碎片化成"每项独占一块"，e2fsck 虽然接受
 * 但目录会无限膨胀。
 *
 * @return 0 成功；-ENOENT 名字不存在；-EIO 读写失败
 */
static int ext2_dir_remove(ext2_fs_t *fs, uint32_t dir_ino, ext2_inode_t *dir,
                           const char *name, uint32_t *out_ino)
{
    uint32_t name_len = (uint32_t)strlen(name);
    uint32_t nblocks = (dir->i_size + fs->block_size - 1) / fs->block_size;

    for (uint32_t b = 0; b < nblocks; b++) {
        uint32_t phys = ext2_inode_block(fs, dir, b);
        if (!phys) continue;
        if (ext2_read_block(fs, phys, g_io_buf) < 0) return -EIO;

        ext2_dir_entry_t *first = (ext2_dir_entry_t *)(void *)g_io_buf;
        if (first->inode == 0 && first->rec_len == fs->block_size)
            continue;   /* htree 索引块 */

        uint32_t limit = (fs->has_metadata_csum && fs->block_size > 24u)
                             ? (fs->block_size - 12u) : fs->block_size;
        ext2_dir_entry_t *prev = 0;
        uint32_t off = 0;
        while (off + sizeof(ext2_dir_entry_t) <= limit) {
            ext2_dir_entry_t *e = (ext2_dir_entry_t *)(void *)(g_io_buf + off);
            if (e->rec_len < sizeof(ext2_dir_entry_t) ||
                off + e->rec_len > limit)
                break;
            uint32_t nlen = ext2_dirent_name_len(fs, e);
            if (e->inode != 0 && nlen == name_len &&
                memcmp(e->name, name, name_len) == 0) {
                if (out_ino) *out_ino = e->inode;
                if (prev) {
                    prev->rec_len = (uint16_t)(prev->rec_len + e->rec_len);
                } else {
                    /* 块首项：清 inode 即可，rec_len 保持覆盖整块剩余空间 */
                    e->inode = 0;
                }
                ext4_sign_dir_blk(fs, dir_ino, dir, g_io_buf);
                if (ext2_write_block(fs, phys, g_io_buf) < 0) return -EIO;
                ext2_touch_dir(fs, dir_ino, dir);
                return 0;
            }
            prev = e;
            off += e->rec_len;
        }
    }
    return -ENOENT;
}

/** 目录是否只有 "." 与 ".."（rmdir 的前置条件）。 */
static int ext2_dir_is_empty(ext2_fs_t *fs, ext2_inode_t *dir)
{
    uint32_t nblocks = (dir->i_size + fs->block_size - 1) / fs->block_size;
    for (uint32_t b = 0; b < nblocks; b++) {
        uint32_t phys = ext2_inode_block(fs, dir, b);
        if (!phys) continue;
        if (ext2_read_block(fs, phys, g_io_buf) < 0) return -EIO;
        uint32_t off = 0;
        while (off + sizeof(ext2_dir_entry_t) <= fs->block_size) {
            ext2_dir_entry_t *e = (ext2_dir_entry_t *)(void *)(g_io_buf + off);
            if (e->rec_len < sizeof(ext2_dir_entry_t) ||
                off + e->rec_len > fs->block_size)
                break;
            if (e->inode != 0) {
                uint32_t nlen = ext2_dirent_name_len(fs, e);
                int is_dot = (nlen == 1 && e->name[0] == '.');
                int is_dotdot = (nlen == 2 && e->name[0] == '.' && e->name[1] == '.');
                if (!is_dot && !is_dotdot) return 0;
            }
            off += e->rec_len;
        }
    }
    return 1;
}

/** 把目录里已有名字的 inode 号改指到 ino（rename 更新 ".." 用）。 */
static int ext2_dir_repoint(ext2_fs_t *fs, uint32_t dir_ino, ext2_inode_t *dir,
                            const char *name, uint32_t ino)
{
    uint32_t name_len = (uint32_t)strlen(name);
    uint32_t limit = (fs->has_metadata_csum && fs->block_size > 24u)
                         ? (fs->block_size - 12u) : fs->block_size;
    uint32_t nblocks = (dir->i_size + fs->block_size - 1) / fs->block_size;
    for (uint32_t b = 0; b < nblocks; b++) {
        uint32_t phys = ext2_inode_block(fs, dir, b);
        if (!phys) continue;
        if (ext2_read_block(fs, phys, g_io_buf) < 0) return -EIO;
        uint32_t off = 0;
        while (off + sizeof(ext2_dir_entry_t) <= limit) {
            ext2_dir_entry_t *e = (ext2_dir_entry_t *)(void *)(g_io_buf + off);
            if (e->rec_len < sizeof(ext2_dir_entry_t) ||
                off + e->rec_len > limit)
                break;
            if (e->inode != 0 && ext2_dirent_name_len(fs, e) == name_len &&
                memcmp(e->name, name, name_len) == 0) {
                e->inode = ino;
                ext4_sign_dir_blk(fs, dir_ino, dir, g_io_buf);
                return ext2_write_block(fs, phys, g_io_buf) < 0 ? -EIO : 0;
            }
            off += e->rec_len;
        }
    }
    return -ENOENT;
}

/** 调整 inode 所属块组的 bg_used_dirs_count（mkdir/rmdir 维护）。 */
static int ext2_bgd_add_used_dirs(ext2_fs_t *fs, uint32_t inode_num, int delta)
{
    uint32_t ipg = fs->sb.s_inodes_per_group;
    if (!ipg) return -EINVAL;
    uint32_t g = (inode_num - 1) / ipg;
    if (g >= fs->block_group_count) return -EINVAL;
    ext2_bgd_t bgd;
    if (ext2_read_bgd(fs, g, &bgd) < 0) return -EIO;
    if (delta > 0) {
        if (bgd.bg_used_dirs_count < 0xFFFFu) bgd.bg_used_dirs_count++;
    } else {
        if (bgd.bg_used_dirs_count) bgd.bg_used_dirs_count--;
    }
    return ext2_write_bgd(fs, g, &bgd) < 0 ? -EIO : 0;
}

/** 把 inode 写成"已删除"状态：全零 + i_dtime（e2fsck 认这个组合）。 */
static int ext2_inode_wipe(ext2_fs_t *fs, uint32_t inode_num)
{
    ext2_inode_t zero;
    memset(&zero, 0, sizeof(zero));
    zero.i_dtime = ext2_now();
    return ext2_write_inode(fs, inode_num, &zero);
}

/* ── Directory create / unlink / rmdir / rename ─────────────── */

int ext2_create_file(ext2_fs_t *fs, uint32_t dir_ino, const char *name,
                     uint8_t file_type)
{
    int err = ext2_writable(fs);
    if (err) return err;
    if (!dir_ino || !name) return -EINVAL;
    uint32_t name_len = (uint32_t)strlen(name);
    if (name_len == 0 || name_len > 255) return -EINVAL;   /* 没有 ENAMETOOLONG：名字长度按 EINVAL 拒绝 */
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) return -EEXIST;

    ext2_inode_t dir;
    if (ext2_read_inode(fs, dir_ino, &dir) < 0) return -EIO;
    if ((dir.i_mode & EXT2_S_IFMT) != EXT2_S_IFDIR) return -ENOTDIR;

    uint32_t existing = 0;
    if (ext2_lookup(fs, &dir, name, &existing) == 0) return -EEXIST;

    uint32_t new_ino = ext2_alloc_inode(fs);
    if (!new_ino) return -ENOSPC;

    ext2_inode_t new_inode;
    memset(&new_inode, 0, sizeof(new_inode));
    /* file_type 与 ext2 目录项的 EXT2_FT_* 约定一致：
     *   1 = 普通文件, 2 = 目录, 7 = 符号链接 */
    if (file_type == EXT2_FT_DIR)
        new_inode.i_mode = EXT2_S_IFDIR | 0755u;
    else if (file_type == EXT2_FT_SYMLINK)
        new_inode.i_mode = EXT2_S_IFLNK | 0777u;
    else
        new_inode.i_mode = EXT2_S_IFREG | 0644u;
    new_inode.i_links_count = 1;
    if ((fs->feature_incompat & EXT2_INCOMPAT_EXTENTS) && file_type != EXT2_FT_SYMLINK) {
        new_inode.i_flags |= EXT2_EXTENTS_FL;
        ext4_extent_init_root((uint8_t *)new_inode.i_block);
    }
    ext2_touch(&new_inode);
    if (ext2_write_inode(fs, new_ino, &new_inode) < 0) {
        (void)ext2_free_inode(fs, new_ino);
        return -EIO;
    }

    int r = ext2_dir_add(fs, dir_ino, &dir, name, name_len, new_ino, file_type);
    if (r < 0) {
        /* 先把 inode 内容清零再还位图：位图空闲但 inode 里还留着 links/mode
         * 会被 e2fsck 判成"未分配 inode 有内容"。 */
        (void)ext2_inode_wipe(fs, new_ino);
        (void)ext2_free_inode(fs, new_ino);
        return r;
    }
    return (int)new_ino;
}

int ext2_unlink(ext2_fs_t *fs, uint32_t dir_ino, const char *name)
{
    int err = ext2_writable(fs);
    if (err) return err;
    if (!name) return -EINVAL;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) return -EINVAL;

    ext2_inode_t dir;
    if (ext2_read_inode(fs, dir_ino, &dir) < 0) return -EIO;
    if ((dir.i_mode & EXT2_S_IFMT) != EXT2_S_IFDIR) return -ENOTDIR;

    uint32_t victim_ino = 0;
    if (ext2_lookup(fs, &dir, name, &victim_ino) < 0) return -ENOENT;

    ext2_inode_t victim;
    if (ext2_read_inode(fs, victim_ino, &victim) < 0) return -EIO;
    if ((victim.i_mode & EXT2_S_IFMT) == EXT2_S_IFDIR) return -EISDIR;

    /* 先摘目录项：这样崩溃时最坏是"没人引用的 inode"（e2fsck 能收进
     * lost+found），而不是"目录项指向已释放 inode"（更严重的损坏）。 */
    int r = ext2_dir_remove(fs, dir_ino, &dir, name, 0);
    if (r < 0) return r;

    if (victim.i_links_count > 1) {
        victim.i_links_count--;
        victim.i_ctime = ext2_now();
        return ext2_write_inode(fs, victim_ino, &victim) < 0 ? -EIO : 0;
    }

    /* fast symlink（目标 ≤60 字节）把路径直接存在 i_block 里、i_blocks == 0，
     * 它没有任何数据块可回收；当成块指针去 free 会误伤别的文件。 */
    int fast_symlink = ((victim.i_mode & EXT2_S_IFMT) == EXT2_S_IFLNK) &&
                       victim.i_blocks == 0;
    if (!fast_symlink) (void)ext2_inode_release_all_ino(fs, victim_ino, &victim);
    if (ext2_inode_wipe(fs, victim_ino) < 0) return -EIO;
    return ext2_free_inode(fs, victim_ino) < 0 ? -EIO : 0;
}

int ext2_truncate(ext2_fs_t *fs, uint32_t inode_num, uint32_t new_size)
{
    int err = ext2_writable(fs);
    if (err) return err;
    if (!inode_num) return -EINVAL;

    ext2_inode_t inode;
    if (ext2_read_inode(fs, inode_num, &inode) < 0) return -EIO;
    if (new_size == inode.i_size) return 0;

    uint32_t block_size = fs->block_size ? fs->block_size : 1024;
    uint32_t per512 = block_size / 512;

    /* fast symlink 的 i_block 是路径文本，不是块指针：只允许改 i_size 以外的
     * 语义不做块回收（truncate 符号链接本来也不是合法操作）。 */
    if ((inode.i_mode & EXT2_S_IFMT) == EXT2_S_IFLNK && inode.i_blocks == 0) {
        inode.i_size = new_size;
        return ext2_write_inode(fs, inode_num, &inode) < 0 ? -EIO : 0;
    }

    if (new_size > inode.i_size) {
        /* 扩大：只改 i_size 造空洞，块在真正写时按需分配 */
        inode.i_size = new_size;
        inode.i_mtime = ext2_now();
        inode.i_ctime = inode.i_mtime;
        return ext2_write_inode(fs, inode_num, &inode) < 0 ? -EIO : 0;
    }

    /* 缩小：支持 extent inode 截断与普通直接/间接块截断 */
    if (inode.i_flags & EXT2_EXTENTS_FL) {
        if (new_size > 0 && (new_size % block_size) != 0) {
            uint32_t tail_off = new_size % block_size;
            uint32_t last = (new_size - 1) / block_size;
            uint32_t phys_last = ext2_inode_block(fs, &inode, last);
            if (phys_last && ext2_read_block(fs, phys_last, g_io_buf) == 0) {
                memset(g_io_buf + tail_off, 0, block_size - tail_off);
                (void)ext2_write_block(fs, phys_last, g_io_buf);
            }
        }
        uint32_t keep = (new_size + block_size - 1) / block_size;
        uint32_t old_blocks = (inode.i_size + block_size - 1) / block_size;
        ext4_ext_ctx_t ectx;
        ext4_extent_ops_t ops;
        ext4_fill_ext_ops(&ectx, &ops, fs, inode_num, inode.i_generation);
        uint32_t meta_freed = 0;
        (void)ext4_extent_truncate_from(&ops, &ectx, (uint8_t *)inode.i_block,
                                        block_size, keep, &meta_freed);
        uint32_t data_freed = old_blocks > keep ? (old_blocks - keep) : 0;
        uint32_t drop = (data_freed + meta_freed) * per512;
        inode.i_blocks = (new_size == 0 || inode.i_blocks <= drop) ? 0 : (inode.i_blocks - drop);
        inode.i_size = new_size;
        inode.i_mtime = ext2_now();
        inode.i_ctime = inode.i_mtime;
        return ext2_write_inode(fs, inode_num, &inode) < 0 ? -EIO : 0;
    }

    uint32_t freed = 0;
    if (new_size == 0) {
        freed += ext2_inode_release_all_ino(fs, inode_num, &inode);
    } else {
        uint32_t tail_off = new_size % block_size;
        if (tail_off) {
            uint32_t last = (new_size - 1) / block_size;
            uint32_t phys_last = ext2_inode_block(fs, &inode, last);
            if (phys_last) {
                if (ext2_read_block(fs, phys_last, g_io_buf) == 0) {
                    memset(g_io_buf + tail_off, 0, block_size - tail_off);
                    (void)ext2_write_block(fs, phys_last, g_io_buf);
                }
            }
        }
        uint32_t keep = (new_size + block_size - 1) / block_size;
        uint32_t old_blocks = (inode.i_size + block_size - 1) / block_size;
        for (uint32_t idx = keep; idx < old_blocks; idx++) {
            uint32_t phys = ext2_inode_block(fs, &inode, idx);
            if (!phys) continue;
            if (ext2_free_block(fs, phys) == 0) freed++;
            if (ext2_inode_set_block_ino(fs, inode_num, &inode, idx, 0, 0) < 0) return -EIO;
        }
        uint32_t ind = inode.i_block[EXT2_IND_BLOCK];
        freed += ext2_prune_ind(fs, ind, 1, &ind);
        inode.i_block[EXT2_IND_BLOCK] = ind;
        uint32_t dind = inode.i_block[EXT2_DIND_BLOCK];
        freed += ext2_prune_ind(fs, dind, 2, &dind);
        inode.i_block[EXT2_DIND_BLOCK] = dind;
        uint32_t tind = inode.i_block[EXT2_TIND_BLOCK];
        freed += ext2_prune_ind(fs, tind, 3, &tind);
        inode.i_block[EXT2_TIND_BLOCK] = tind;
    }

    uint32_t drop = freed * per512;
    inode.i_blocks = inode.i_blocks > drop ? inode.i_blocks - drop : 0;
    inode.i_size = new_size;
    inode.i_mtime = ext2_now();
    inode.i_ctime = inode.i_mtime;
    return ext2_write_inode(fs, inode_num, &inode) < 0 ? -EIO : 0;
}

int ext2_mkdir(ext2_fs_t *fs, uint32_t parent_ino, const char *name)
{
    int err = ext2_writable(fs);
    if (err) return err;
    if (!parent_ino || !name) return -EINVAL;
    uint32_t name_len = (uint32_t)strlen(name);
    if (name_len == 0 || name_len > 255) return -EINVAL;   /* 没有 ENAMETOOLONG：名字长度按 EINVAL 拒绝 */
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) return -EEXIST;

    ext2_inode_t parent;
    if (ext2_read_inode(fs, parent_ino, &parent) < 0) return -EIO;
    if ((parent.i_mode & EXT2_S_IFMT) != EXT2_S_IFDIR) return -ENOTDIR;
    uint32_t existing = 0;
    if (ext2_lookup(fs, &parent, name, &existing) == 0) return -EEXIST;

    /* 块和 inode 都先备好再落任何元数据：任一步失败都能完整回滚。 */
    uint32_t data_blk = ext2_alloc_block(fs);
    if (!data_blk) return -ENOSPC;
    uint32_t new_ino = ext2_alloc_inode(fs);
    if (!new_ino) {
        (void)ext2_free_block(fs, data_blk);
        return -ENOSPC;
    }

    memset(g_io_buf, 0, fs->block_size);
    ext2_dir_entry_t *dot = (ext2_dir_entry_t *)(void *)g_io_buf;
    dot->inode = new_ino;
    ext2_dirent_set_name(fs, dot, ".", 1, EXT2_FT_DIR);
    uint32_t dot_real = (uint32_t)(sizeof(ext2_dir_entry_t) + 1u + 3u) & ~3u;
    dot->rec_len = (uint16_t)dot_real;

    uint32_t dir_limit = (fs->has_metadata_csum && fs->block_size > 24u)
                             ? (fs->block_size - 12u) : fs->block_size;
    ext2_dir_entry_t *dotdot = (ext2_dir_entry_t *)(void *)(g_io_buf + dot_real);
    dotdot->inode = parent_ino;
    ext2_dirent_set_name(fs, dotdot, "..", 2, EXT2_FT_DIR);
    dotdot->rec_len = (uint16_t)(dir_limit - dot_real);

    ext2_inode_t new_inode;
    memset(&new_inode, 0, sizeof(new_inode));
    new_inode.i_mode = EXT2_S_IFDIR | 0755u;
    new_inode.i_links_count = 2;               /* "." + 父目录里的引用 */
    if (fs->feature_incompat & EXT2_INCOMPAT_EXTENTS) {
        new_inode.i_flags |= EXT2_EXTENTS_FL;
        ext4_extent_init_root((uint8_t *)new_inode.i_block);
        (void)ext2_inode_set_block_ino(fs, new_ino, &new_inode, 0, data_blk, NULL);
    } else {
        new_inode.i_block[0] = data_blk;
    }
    new_inode.i_size = fs->block_size;         /* 目录尺寸必须块对齐 */
    new_inode.i_blocks = fs->block_size / 512;
    ext2_touch(&new_inode);

    ext4_sign_dir_blk(fs, new_ino, &new_inode, g_io_buf);
    if (ext2_write_block(fs, data_blk, g_io_buf) < 0) {
        (void)ext2_free_block(fs, data_blk);
        (void)ext2_free_inode(fs, new_ino);
        return -EIO;
    }
    if (ext2_write_inode(fs, new_ino, &new_inode) < 0) {
        (void)ext2_free_block(fs, data_blk);
        (void)ext2_free_inode(fs, new_ino);
        return -EIO;
    }

    int r = ext2_dir_add(fs, parent_ino, &parent, name, name_len,
                         new_ino, EXT2_FT_DIR);
    if (r < 0) {
        (void)ext2_free_block(fs, data_blk);
        (void)ext2_inode_wipe(fs, new_ino);
        (void)ext2_free_inode(fs, new_ino);
        return r;
    }

    /* ".." 让父目录多一个引用；组描述符里的目录计数同步 +1 */
    parent.i_links_count++;
    ext2_touch_dir(fs, parent_ino, &parent);
    (void)ext2_bgd_add_used_dirs(fs, new_ino, +1);
    return (int)new_ino;
}

int ext2_rmdir(ext2_fs_t *fs, uint32_t dir_ino, const char *name)
{
    int err = ext2_writable(fs);
    if (err) return err;
    if (!name) return -EINVAL;
    if (strcmp(name, ".") == 0) return -EINVAL;
    if (strcmp(name, "..") == 0) return -ENOTEMPTY;

    ext2_inode_t dir;
    if (ext2_read_inode(fs, dir_ino, &dir) < 0) return -EIO;
    if ((dir.i_mode & EXT2_S_IFMT) != EXT2_S_IFDIR) return -ENOTDIR;

    uint32_t victim_ino = 0;
    if (ext2_lookup(fs, &dir, name, &victim_ino) < 0) return -ENOENT;
    if (victim_ino == EXT2_ROOT_INO) return -EBUSY;

    ext2_inode_t victim;
    if (ext2_read_inode(fs, victim_ino, &victim) < 0) return -EIO;
    if ((victim.i_mode & EXT2_S_IFMT) != EXT2_S_IFDIR) return -ENOTDIR;
    if (ext2_dir_is_empty(fs, &victim) != 1) return -ENOTEMPTY;

    int r = ext2_dir_remove(fs, dir_ino, &dir, name, 0);
    if (r < 0) return r;

    (void)ext2_inode_release_all_ino(fs, victim_ino, &victim);
    if (ext2_inode_wipe(fs, victim_ino) < 0) return -EIO;
    if (ext2_free_inode(fs, victim_ino) < 0) return -EIO;
    (void)ext2_bgd_add_used_dirs(fs, victim_ino, -1);

    if (dir.i_links_count > 1) dir.i_links_count--;
    ext2_touch_dir(fs, dir_ino, &dir);
    return 0;
}

/** 从 start 沿 ".." 向上走，判断 ancestor 是否在其祖先链上（防目录搬进自己）。 */
static int ext2_dir_is_ancestor(ext2_fs_t *fs, uint32_t ancestor,
                                uint32_t start)
{
    uint32_t current = start;
    for (int depth = 0; depth < 64; depth++) {
        if (current == ancestor) return 1;
        if (current == EXT2_ROOT_INO) break;
        ext2_inode_t inode;
        if (ext2_read_inode(fs, current, &inode) < 0) break;
        uint32_t parent = 0;
        if (ext2_lookup(fs, &inode, "..", &parent) < 0 || !parent) break;
        if (parent == current) break;
        current = parent;
    }
    return 0;
}

int ext2_rename(ext2_fs_t *fs, uint32_t old_dir, const char *old_name,
                uint32_t new_dir, const char *new_name, int replace)
{
    int err = ext2_writable(fs);
    if (err) return err;
    if (!old_name || !new_name) return -EINVAL;
    uint32_t old_len = (uint32_t)strlen(old_name);
    uint32_t new_len = (uint32_t)strlen(new_name);
    if (old_len == 0 || old_len > 255 || new_len == 0 || new_len > 255)
        return -EINVAL;   /* 没有 ENAMETOOLONG：名字长度按 EINVAL 拒绝 */
    if (strcmp(old_name, ".") == 0 || strcmp(old_name, "..") == 0 ||
        strcmp(new_name, ".") == 0 || strcmp(new_name, "..") == 0)
        return -EINVAL;

    ext2_inode_t old_parent, new_parent;
    if (ext2_read_inode(fs, old_dir, &old_parent) < 0 ||
        ext2_read_inode(fs, new_dir, &new_parent) < 0)
        return -EIO;
    if ((old_parent.i_mode & EXT2_S_IFMT) != EXT2_S_IFDIR ||
        (new_parent.i_mode & EXT2_S_IFMT) != EXT2_S_IFDIR)
        return -ENOTDIR;

    uint32_t src_ino = 0;
    if (ext2_lookup(fs, &old_parent, old_name, &src_ino) < 0) return -ENOENT;
    if (old_dir == new_dir && strcmp(old_name, new_name) == 0) return 0;

    ext2_inode_t src;
    if (ext2_read_inode(fs, src_ino, &src) < 0) return -EIO;
    int src_is_dir = ((src.i_mode & EXT2_S_IFMT) == EXT2_S_IFDIR);
    if (src_is_dir && ext2_dir_is_ancestor(fs, src_ino, new_dir)) return -EINVAL;

    uint32_t tgt_ino = 0;
    int has_target = ext2_lookup(fs, &new_parent, new_name, &tgt_ino) == 0;
    if (has_target) {
        if (tgt_ino == src_ino) return 0;   /* 同一 inode 的另一个硬链接：无操作 */
        ext2_inode_t tgt;
        if (ext2_read_inode(fs, tgt_ino, &tgt) < 0) return -EIO;
        int tgt_is_dir = ((tgt.i_mode & EXT2_S_IFMT) == EXT2_S_IFDIR);
        if (!src_is_dir && tgt_is_dir) return -EISDIR;
        if (src_is_dir && !tgt_is_dir) return -ENOTDIR;
        if (tgt_is_dir && ext2_dir_is_empty(fs, &tgt) != 1) return -ENOTEMPTY;
        if (!replace) return -EEXIST;

        int r = ext2_dir_remove(fs, new_dir, &new_parent, new_name, 0);
        if (r < 0) return r;
        (void)ext2_inode_release_all_ino(fs, tgt_ino, &tgt);
        if (ext2_inode_wipe(fs, tgt_ino) < 0) return -EIO;
        if (ext2_free_inode(fs, tgt_ino) < 0) return -EIO;
        if (tgt_is_dir) {
            (void)ext2_bgd_add_used_dirs(fs, tgt_ino, -1);
            if (new_parent.i_links_count > 1) new_parent.i_links_count--;
        }
    }

    /* 先挂新名字，再摘旧名字：中途失败时源文件仍可访问。 */
    int r = ext2_dir_add(fs, new_dir, &new_parent, new_name, new_len,
                         src_ino, ext2_ftype_from_mode(src.i_mode));
    if (r < 0) return r;
    r = ext2_dir_remove(fs, old_dir, &old_parent, old_name, 0);
    if (r < 0) return r;

    if (src_is_dir) {
        /* 目录换了父目录：目录里的 ".." 与两边父目录的链接计数必须同步，
         * 否则 e2fsck 报 "ref count is N, should be M"。 */
        ext2_inode_t moved;
        if (ext2_read_inode(fs, src_ino, &moved) == 0) {
            (void)ext2_dir_repoint(fs, src_ino, &moved, "..", new_dir);
            moved.i_mtime = ext2_now();
            moved.i_ctime = moved.i_mtime;
            (void)ext2_write_inode(fs, src_ino, &moved);
        }
        if (old_dir != new_dir) {
            if (old_parent.i_links_count > 1) old_parent.i_links_count--;
            new_parent.i_links_count++;
        }
    }
    ext2_touch_dir(fs, old_dir, &old_parent);
    ext2_touch_dir(fs, new_dir, &new_parent);
    return 0;
}

/* ── Symbolic links ────────────────────────────────────────────────
 *
 * ext2 有两种布局：
 *   fast symlink — 目标 <= 60 字节，直接塞在 inode 的 i_block（15 个 u32）
 *                  里，i_blocks == 0，不占数据块；
 *   slow symlink — 目标写在一个数据块里，i_block[0] 指向它。
 * 两者在磁盘上都必须是 S_IFLNK inode + 目录项 file_type = 7，否则重新挂载
 * 后内核会把链接当成普通文件读（HBOS 之前的实现正是这样：链接在内存里
 * 有效、一重启就变成一段存着路径文本的普通文件）。 */
int ext2_symlink(ext2_fs_t *fs, uint32_t dir_ino, const char *name,
                 const char *target)
{
    int err = ext2_writable(fs);
    if (err) return err;
    if (!name || !name[0] || !target || !target[0]) return -EINVAL;
    uint32_t length = (uint32_t)strlen(target);
    if (length > fs->block_size || length > 4095) return -EINVAL;   /* 没有 ENAMETOOLONG：名字长度按 EINVAL 拒绝 */

    int ino = ext2_create_file(fs, dir_ino, name, EXT2_FT_SYMLINK);
    if (ino < 0) return ino;

    ext2_inode_t inode;
    if (ext2_read_inode(fs, (uint32_t)ino, &inode) < 0) {
        (void)ext2_unlink(fs, dir_ino, name);
        return -EIO;
    }
    inode.i_size = length;
    inode.i_links_count = 1;
    inode.i_blocks = 0;
    if (length <= 60) {
        memset(inode.i_block, 0, sizeof(inode.i_block));
        memcpy((uint8_t *)inode.i_block, target, length);
    } else {
        uint32_t blk = ext2_alloc_block(fs);
        if (!blk) {
            (void)ext2_unlink(fs, dir_ino, name);
            return -ENOSPC;
        }
        memset(g_io_buf, 0, fs->block_size);
        memcpy(g_io_buf, target, length);
        if (ext2_write_block(fs, blk, g_io_buf) < 0) {
            (void)ext2_free_block(fs, blk);
            (void)ext2_unlink(fs, dir_ino, name);
            return -EIO;
        }
        if (fs->feature_incompat & EXT2_INCOMPAT_EXTENTS) {
            inode.i_flags |= EXT2_EXTENTS_FL;
            ext4_extent_init_root((uint8_t *)inode.i_block);
            (void)ext2_inode_set_block_ino(fs, (uint32_t)ino, &inode, 0, blk, NULL);
        } else {
            inode.i_block[0] = blk;
        }
        inode.i_blocks = fs->block_size / 512;
    }
    inode.i_mtime = ext2_now();
    inode.i_ctime = inode.i_mtime;
    if (ext2_write_inode(fs, (uint32_t)ino, &inode) < 0) return -EIO;
    return ino;
}

int ext2_readlink(ext2_fs_t *fs, const ext2_inode_t *inode, char *buf,
                  uint32_t capacity)
{
    if (!fs || !inode || !buf || !capacity) return -EINVAL;
    if ((inode->i_mode & EXT2_S_IFMT) != EXT2_S_IFLNK) return -EINVAL;
    uint32_t length = inode->i_size;
    if (length == 0 || length > 4095) return -EINVAL;
    if (length > capacity) length = capacity;

    if (inode->i_blocks == 0 && inode->i_size <= 60) {
        memcpy(buf, (const uint8_t *)inode->i_block, length);
        return (int)length;
    }
    ext2_inode_t copy = *inode;
    uint32_t blk = ext2_inode_block(fs, &copy, 0);
    if (!blk) return -EIO;
    if (fs->block_size > sizeof(g_io_buf)) return -EINVAL;
    if (ext2_read_block(fs, blk, g_io_buf) < 0) return -EIO;
    memcpy(buf, g_io_buf, length);
    return (int)length;
}

static void ext2_bm_set(uint8_t *bm, uint32_t bit) {
    bm[bit >> 3] |= (uint8_t)(1U << (bit & 7U));
}

static int ext2_write_raw_block(uint32_t partition_lba, uint32_t blk,
                                const uint8_t *buf) {
    return block_write_sectors(partition_lba + blk * 8U, buf, 8U) == 0 ? 0 : -1;
}

static void ext24_fmt_set_ino_extent(ext2_inode_t *ino, uint32_t blk) {
    ino->i_flags |= EXT2_EXTENTS_FL;
    uint8_t eb[60] __attribute__((aligned(4)));
    ext4_extent_init_root(eb);
    uint16_t *p16 = (uint16_t *)(void *)eb;
    uint32_t *p32 = (uint32_t *)(void *)eb;
    p16[1] = 1U;     /* eh_entries = 1 */
    p32[3] = 0U;     /* ee_block = 0 */
    p16[8] = 1U;     /* ee_len = 1 */
    p16[9] = 0U;     /* ee_start_hi = 0 */
    p32[5] = blk;    /* ee_start_lo = blk */
    memcpy(&ino->i_block[0], eb, sizeof(eb));
}

static void ext24_fmt_sign_inode(uint8_t *raw, uint32_t ino_sz, uint32_t seed,
                                 uint32_t ino_num, const ext2_inode_t *ino) {
    memcpy(raw, ino, sizeof(*ino));
    uint16_t extra = 32U;
    memcpy(raw + 0x80U, &extra, 2);
    raw[0x7C] = 0; raw[0x7D] = 0;
    raw[0x82] = 0; raw[0x83] = 0;
    uint32_t s = hbos_crc32c_raw(seed, &ino_num, 4);
    uint32_t g0 = 0;
    s = hbos_crc32c_raw(s, &g0, 4);
    uint32_t c = hbos_crc32c_raw(s, raw, ino_sz);
    raw[0x7C] = (uint8_t)(c & 0xFFu);
    raw[0x7D] = (uint8_t)((c >> 8) & 0xFFu);
    raw[0x82] = (uint8_t)((c >> 16) & 0xFFu);
    raw[0x83] = (uint8_t)((c >> 24) & 0xFFu);
}

static int ext24_format_impl(uint32_t partition_lba, uint32_t total_sectors,
                             const char *volume_label, int is_ext4)
{
    if (total_sectors < 1024U) return -EINVAL;
    uint32_t total_blocks = total_sectors / 8U;
    const uint32_t blocks_per_group = 32768U;
    const uint32_t desc_sz = is_ext4 ? 64U : (uint32_t)sizeof(ext2_bgd_t);
    const uint32_t ino_sz  = is_ext4 ? 256U : 128U;

    uint32_t num_groups = (total_blocks + blocks_per_group - 1U) / blocks_per_group;
    if (num_groups == 0) return -EINVAL;

    uint32_t bgdt_blocks = (num_groups * desc_sz + 4095U) / 4096U;
    uint32_t grp_avg = total_blocks / num_groups;
    uint32_t ipg = (grp_avg / 4U) & ~31U;
    if (ipg < 128U) ipg = 128U;
    if (ipg > 8192U) ipg = 8192U;
    uint32_t itbl_blocks = (ipg * ino_sz) / 4096U;
    uint32_t meta_per_group = 1U + bgdt_blocks + 2U + itbl_blocks;

    if (num_groups > 1U) {
        uint32_t tail_blocks = total_blocks - (num_groups - 1U) * blocks_per_group;
        if (tail_blocks < meta_per_group + 8U) {
            num_groups--;
            total_blocks = num_groups * blocks_per_group;
            bgdt_blocks = (num_groups * desc_sz + 4095U) / 4096U;
            meta_per_group = 1U + bgdt_blocks + 2U + itbl_blocks;
        }
    }
    if (total_blocks <= meta_per_group + 8U) return -ENOSPC;

    uint32_t root_blk = meta_per_group;
    uint32_t lf_blk = meta_per_group + 1U;
    uint32_t now = ext2_now();
    if (!now) now = 1700000000U;

    uint64_t total_free_blocks = 0;
    for (uint32_t g = 0; g < num_groups; g++) {
        uint32_t g_start = g * blocks_per_group;
        uint32_t g_blocks = (g + 1U < num_groups) ? blocks_per_group
                                                : (total_blocks - g_start);
        uint32_t used = (g == 0) ? (meta_per_group + 2U) : meta_per_group;
        total_free_blocks += (g_blocks - used);
    }
    uint32_t total_inodes = num_groups * ipg;
    uint32_t total_free_inodes = total_inodes - 11U;

    if (bgdt_blocks > 1U) return -ENOSPC;
    uint8_t bgdt_buf[4096];
    memset(bgdt_buf, 0, sizeof(bgdt_buf));

    ext2_superblock_t sb;
    memset(&sb, 0, sizeof(sb));
    sb.s_inodes_count = total_inodes;
    sb.s_blocks_count = total_blocks;
    sb.s_r_blocks_count = 0;
    sb.s_free_blocks_count = (uint32_t)total_free_blocks;
    sb.s_free_inodes_count = total_free_inodes;
    sb.s_first_data_block = 0;
    sb.s_log_block_size = 2U;
    sb.s_log_frag_size = 2U;
    sb.s_blocks_per_group = blocks_per_group;
    sb.s_frags_per_group = blocks_per_group;
    sb.s_inodes_per_group = ipg;
    sb.s_mtime = 0;
    sb.s_wtime = now;
    sb.s_mnt_count = 0;
    sb.s_max_mnt_count = 0xFFFFU;
    sb.s_magic = EXT2_SIGNATURE;
    sb.s_state = EXT2_VALID_FS;
    sb.s_errors = 1U;
    sb.s_rev_level = 1U;
    sb.s_lastcheck = now;
    sb.s_first_ino = 11U;
    sb.s_inode_size = (uint16_t)ino_sz;
    sb.s_feature_incompat = EXT2_INCOMPAT_FILETYPE;
    if (is_ext4) {
        sb.s_feature_incompat |= EXT2_INCOMPAT_EXTENTS | EXT2_INCOMPAT_64BIT;
        sb.s_feature_ro_compat = EXT2_RO_COMPAT_HUGE_FILE |
                                 EXT2_RO_COMPAT_DIR_NLINK |
                                 EXT2_RO_COMPAT_EXTRA_ISIZE |
                                 EXT2_RO_COMPAT_METADATA_CSUM;
    }
    for (uint32_t i = 0; i < 16U; i++)
        sb.s_uuid[i] = (uint8_t)((now >> ((i & 3U) * 8U)) ^ (0xA5U + i * 17U));
    sb.s_uuid[6] = (sb.s_uuid[6] & 0x0FU) | 0x40U;
    sb.s_uuid[8] = (sb.s_uuid[8] & 0x3FU) | 0x80U;
    if (volume_label && volume_label[0]) {
        for (uint32_t i = 0; i < 16U && volume_label[i]; i++)
            sb.s_volume_name[i] = (uint8_t)volume_label[i];
    }

    uint32_t csum_seed = hbos_crc32c_raw(0xFFFFFFFFu, sb.s_uuid, 16);
    uint8_t blk_buf[4096];

    for (uint32_t g = 0; g < num_groups; g++) {
        uint32_t g_start = g * blocks_per_group;
        uint32_t g_blocks = (g + 1U < num_groups) ? blocks_per_group
                                                : (total_blocks - g_start);
        uint32_t used = (g == 0) ? (meta_per_group + 2U) : meta_per_group;
        uint8_t *raw = bgdt_buf + g * desc_sz;
        ext2_bgd_t bgd;
        memset(&bgd, 0, sizeof(bgd));
        bgd.bg_block_bitmap = g_start + 1U + bgdt_blocks;
        bgd.bg_inode_bitmap = g_start + 2U + bgdt_blocks;
        bgd.bg_inode_table = g_start + 3U + bgdt_blocks;
        bgd.bg_free_blocks_count = (uint16_t)(g_blocks - used);
        bgd.bg_free_inodes_count = (uint16_t)((g == 0) ? (ipg - 11U) : ipg);
        bgd.bg_used_dirs_count = (uint16_t)((g == 0) ? 2U : 0U);
        memcpy(raw, &bgd, sizeof(bgd));

        if (is_ext4) {
            memset(blk_buf, 0, sizeof(blk_buf));
            for (uint32_t b = 0; b < used; b++) ext2_bm_set(blk_buf, b);
            for (uint32_t b = g_blocks; b < blocks_per_group; b++) ext2_bm_set(blk_buf, b);
            uint32_t bc = hbos_crc32c_raw(csum_seed, blk_buf, blocks_per_group / 8U);
            raw[0x18] = (uint8_t)(bc & 0xFFu);
            raw[0x19] = (uint8_t)((bc >> 8) & 0xFFu);
            raw[0x38] = (uint8_t)((bc >> 16) & 0xFFu);
            raw[0x39] = (uint8_t)((bc >> 24) & 0xFFu);

            memset(blk_buf, 0, sizeof(blk_buf));
            if (g == 0) {
                for (uint32_t i = 0; i < 11U; i++) ext2_bm_set(blk_buf, i);
            }
            for (uint32_t i = ipg; i < blocks_per_group; i++) ext2_bm_set(blk_buf, i);
            uint32_t ic = hbos_crc32c_raw(csum_seed, blk_buf, ipg / 8U);
            raw[0x1A] = (uint8_t)(ic & 0xFFu);
            raw[0x1B] = (uint8_t)((ic >> 8) & 0xFFu);
            raw[0x3A] = (uint8_t)((ic >> 16) & 0xFFu);
            raw[0x3B] = (uint8_t)((ic >> 24) & 0xFFu);

            raw[0x1E] = 0; raw[0x1F] = 0;
            uint32_t gc = hbos_crc32c_raw(csum_seed, &g, 4);
            gc = hbos_crc32c_raw(gc, raw, 64U);
            raw[0x1E] = (uint8_t)(gc & 0xFFu);
            raw[0x1F] = (uint8_t)((gc >> 8) & 0xFFu);
        }
    }

    for (uint32_t g = 0; g < num_groups; g++) {
        uint32_t g_start = g * blocks_per_group;
        uint32_t g_blocks = (g + 1U < num_groups) ? blocks_per_group
                                                : (total_blocks - g_start);
        uint32_t used = (g == 0) ? (meta_per_group + 2U) : meta_per_group;
        ext2_bgd_t bgd;
        memcpy(&bgd, bgdt_buf + g * desc_sz, sizeof(bgd));

        sb.s_block_group_nr = (uint16_t)g;
        memset(blk_buf, 0, sizeof(blk_buf));
        uint8_t *sb_dst = blk_buf + (g == 0 ? 1024U : 0U);
        memcpy(sb_dst, &sb, sizeof(sb));
        if (is_ext4) {
            uint16_t d16 = 64U, ex16 = 32U;
            uint32_t lpf = 11U;
            memcpy(sb_dst + 0xFEU, &d16, 2);
            memcpy(sb_dst + 0x15CU, &ex16, 2);
            memcpy(sb_dst + 0x15EU, &ex16, 2);
            sb_dst[0x175U] = 1U;
            memcpy(sb_dst + 0x268U, &lpf, 4);
            uint32_t sc = hbos_crc32c_raw(0xFFFFFFFFu, sb_dst, 0x3FCU);
            memcpy(sb_dst + 0x3FCU, &sc, 4);
        }
        if (ext2_write_raw_block(partition_lba, g_start, blk_buf) < 0) return -EIO;
        if (ext2_write_raw_block(partition_lba, g_start + 1U, bgdt_buf) < 0) return -EIO;

        memset(blk_buf, 0, sizeof(blk_buf));
        for (uint32_t b = 0; b < used; b++) ext2_bm_set(blk_buf, b);
        for (uint32_t b = g_blocks; b < blocks_per_group; b++) ext2_bm_set(blk_buf, b);
        if (ext2_write_raw_block(partition_lba, bgd.bg_block_bitmap, blk_buf) < 0)
            return -EIO;

        memset(blk_buf, 0, sizeof(blk_buf));
        if (g == 0) {
            for (uint32_t i = 0; i < 11U; i++) ext2_bm_set(blk_buf, i);
        }
        for (uint32_t i = ipg; i < blocks_per_group; i++) ext2_bm_set(blk_buf, i);
        if (ext2_write_raw_block(partition_lba, bgd.bg_inode_bitmap, blk_buf) < 0)
            return -EIO;

        memset(blk_buf, 0, sizeof(blk_buf));
        for (uint32_t t = 0; t < itbl_blocks; t++) {
            if (g == 0 && t == 0) {
                ext2_inode_t root_ino, lf_ino;
                memset(&root_ino, 0, sizeof(root_ino));
                root_ino.i_mode = EXT2_S_IFDIR | 0755U;
                root_ino.i_size = 4096U;
                root_ino.i_atime = root_ino.i_ctime = root_ino.i_mtime = now;
                root_ino.i_links_count = 3U;
                root_ino.i_blocks = 8U;
                if (is_ext4) ext24_fmt_set_ino_extent(&root_ino, root_blk);
                else         root_ino.i_block[0] = root_blk;

                memset(&lf_ino, 0, sizeof(lf_ino));
                lf_ino.i_mode = EXT2_S_IFDIR | 0700U;
                lf_ino.i_size = 4096U;
                lf_ino.i_atime = lf_ino.i_ctime = lf_ino.i_mtime = now;
                lf_ino.i_links_count = 2U;
                lf_ino.i_blocks = 8U;
                if (is_ext4) ext24_fmt_set_ino_extent(&lf_ino, lf_blk);
                else         lf_ino.i_block[0] = lf_blk;

                if (is_ext4) {
                    ext24_fmt_sign_inode(blk_buf + 1U * ino_sz, ino_sz, csum_seed, 2U, &root_ino);
                    ext24_fmt_sign_inode(blk_buf + 10U * ino_sz, ino_sz, csum_seed, 11U, &lf_ino);
                } else {
                    memcpy(blk_buf + 1U * 128U, &root_ino, sizeof(root_ino));
                    memcpy(blk_buf + 10U * 128U, &lf_ino, sizeof(lf_ino));
                }
            }
            if (ext2_write_raw_block(partition_lba, bgd.bg_inode_table + t, blk_buf) < 0)
                return -EIO;
            if (g == 0 && t == 0) memset(blk_buf, 0, sizeof(blk_buf));
        }
    }

    uint32_t dlim = is_ext4 ? (4096U - 12U) : 4096U;

    /* Root directory entries: . , .. , lost+found */
    memset(blk_buf, 0, sizeof(blk_buf));
    ext2_dir_entry_t *de = (ext2_dir_entry_t *)blk_buf;
    de->inode = 2U; de->rec_len = 12U; de->name_len = 1U; de->file_type = EXT2_FT_DIR;
    de->name[0] = '.';
    de = (ext2_dir_entry_t *)(blk_buf + 12U);
    de->inode = 2U; de->rec_len = 12U; de->name_len = 2U; de->file_type = EXT2_FT_DIR;
    de->name[0] = '.'; de->name[1] = '.';
    de = (ext2_dir_entry_t *)(blk_buf + 24U);
    de->inode = 11U; de->rec_len = (uint16_t)(dlim - 24U);
    de->name_len = 10U; de->file_type = EXT2_FT_DIR;
    memcpy(de->name, "lost+found", 10U);
    if (is_ext4) {
        ext2_dir_entry_t *tail = (ext2_dir_entry_t *)(blk_buf + dlim);
        tail->inode = 0U; tail->rec_len = 12U; tail->name_len = 0U; tail->file_type = 0xDEu;
        uint32_t ino2 = 2U, g0 = 0U;
        uint32_t c = hbos_crc32c_raw(csum_seed, &ino2, 4);
        c = hbos_crc32c_raw(c, &g0, 4);
        c = hbos_crc32c_raw(c, blk_buf, dlim);
        memcpy(blk_buf + 4092U, &c, 4);
    }
    if (ext2_write_raw_block(partition_lba, root_blk, blk_buf) < 0) return -EIO;

    /* lost+found entries: . , .. */
    memset(blk_buf, 0, sizeof(blk_buf));
    de = (ext2_dir_entry_t *)blk_buf;
    de->inode = 11U; de->rec_len = 12U; de->name_len = 1U; de->file_type = EXT2_FT_DIR;
    de->name[0] = '.';
    de = (ext2_dir_entry_t *)(blk_buf + 12U);
    de->inode = 2U; de->rec_len = (uint16_t)(dlim - 12U);
    de->name_len = 2U; de->file_type = EXT2_FT_DIR;
    de->name[0] = '.'; de->name[1] = '.';
    if (is_ext4) {
        ext2_dir_entry_t *tail = (ext2_dir_entry_t *)(blk_buf + dlim);
        tail->inode = 0U; tail->rec_len = 12U; tail->name_len = 0U; tail->file_type = 0xDEu;
        uint32_t ino11 = 11U, g0 = 0U;
        uint32_t c = hbos_crc32c_raw(csum_seed, &ino11, 4);
        c = hbos_crc32c_raw(c, &g0, 4);
        c = hbos_crc32c_raw(c, blk_buf, dlim);
        memcpy(blk_buf + 4092U, &c, 4);
    }
    if (ext2_write_raw_block(partition_lba, lf_blk, blk_buf) < 0) return -EIO;

    memset(g_ind_slot_block, 0, sizeof(g_ind_slot_block));
    ext2_bcache_invalidate_part(partition_lba);
    return 0;
}

int ext2_format(uint32_t partition_lba, uint32_t total_sectors,
                const char *volume_label)
{
    return ext24_format_impl(partition_lba, total_sectors, volume_label, 0);
}

int ext4_format(uint32_t partition_lba, uint32_t total_sectors,
                const char *volume_label)
{
    return ext24_format_impl(partition_lba, total_sectors, volume_label, 1);
}
