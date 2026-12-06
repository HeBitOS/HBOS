/**
 * @file    xfs.h
 * @brief   标准 XFS v5 (CRC) 文件系统驱动（挂载 / 读写 / 格式化）
 *
 * @layer   drivers
 * @owner   src/
 * @stable  internal
 *
 * 依赖    <stdint.h>
 * 被依赖  src/fs.c / tests/host/test_xfs.c
 *
 * 索引头文件
 *   宏    XFS_SB_MAGIC       XFS 超级块魔数
 *         XFS_DINODE_MAGIC   XFS 磁盘 inode 魔数
 *         XFS_FT_*           目录项类型常量
 *   类型  xfs_fs_t           已挂载 XFS 实例
 *         xfs_inode_info_t   精简 inode 元数据视图
 *   函数  xfs_mount          挂载 XFS v5 分区
 *         xfs_format         格式化为 XFS v5
 *         xfs_sync           同步元数据与日志头
 *         xfs_last_error     返回最近错误信息
 */
#ifndef HBOS_XFS_H
#define HBOS_XFS_H

#include <stdint.h>

#define XFS_SB_MAGIC       0x58465342U /* "XFSB" */
#define XFS_AGF_MAGIC      0x58414746U /* "XAGF" */
#define XFS_AGI_MAGIC      0x58414749U /* "XAGI" */
#define XFS_AGFL_MAGIC     0x5841464CU /* "XAFL" */
#define XFS_ABTB_CRC_MAGIC 0x41423342U /* "AB3B" */
#define XFS_ABTC_CRC_MAGIC 0x41423343U /* "AB3C" */
#define XFS_IBT_CRC_MAGIC  0x49414233U /* "IAB3" */
#define XFS_BMAP_CRC_MAGIC 0x424D4133U /* "BMA3" */
#define XFS_DIR3_BLK_MAGIC 0x58444233U /* "XDB3" */
#define XFS_DIR3_DAT_MAGIC 0x58444433U /* "XDD3" */
#define XFS_DIR2_BLK_MAGIC 0x58443242U /* "XD2B" */
#define XFS_DIR2_DAT_MAGIC 0x58443244U /* "XD2D" */
#define XFS_DINODE_MAGIC   0x494EU     /* "IN" */

#define XFS_FMT_DEV     0
#define XFS_FMT_LOCAL   1
#define XFS_FMT_EXTENTS 2
#define XFS_FMT_BTREE   3

#define XFS_S_IFMT   0xF000U
#define XFS_S_IFDIR  0x4000U
#define XFS_S_IFREG  0x8000U
#define XFS_S_IFLNK  0xA000U

#define XFS_FT_REG_FILE 1U
#define XFS_FT_DIR      2U
#define XFS_FT_SYMLINK  7U

typedef struct {
    uint64_t ino;
    uint16_t mode;
    uint8_t  version;
    uint8_t  format;
    uint32_t nlink;
    uint64_t size;
    uint64_t nblocks;
    uint32_t nextents;
    uint32_t gen;
    uint32_t atime_sec;
    uint32_t mtime_sec;
    uint32_t ctime_sec;
    uint8_t  raw[512];
} xfs_inode_t;

typedef struct {
    uint32_t partition_lba;
    uint32_t block_size;
    uint32_t sect_size;
    uint32_t inode_size;
    uint32_t inopblock;
    uint32_t agblocks;
    uint32_t agcount;
    uint64_t dblocks;
    uint64_t rootino;
    uint64_t icount;
    uint64_t ifree;
    uint64_t fdblocks;
    uint8_t  blocklog;
    uint8_t  inodelog;
    uint8_t  inopblog;
    uint8_t  agblklog;
    uint8_t  is_v5;
    uint8_t  has_ftype;
    uint8_t  read_only;
    uint8_t  uuid[16];
    uint8_t  sb_raw[512];
    int      mounted;
} xfs_fs_t;

typedef int (*xfs_dir_cb)(void *ctx, const char *name, uint8_t ftype, uint64_t ino);

const char *xfs_last_error(void);
int  xfs_mount(uint32_t partition_lba, xfs_fs_t *fs);
int  xfs_format(uint32_t partition_lba, uint32_t total_sectors, const char *label);
int  xfs_sync(xfs_fs_t *fs);

int  xfs_read_inode(xfs_fs_t *fs, uint64_t ino, xfs_inode_t *out);
int  xfs_write_inode(xfs_fs_t *fs, uint64_t ino, const xfs_inode_t *inode);

int  xfs_read_file(xfs_fs_t *fs, const xfs_inode_t *inode, uint64_t offset,
                   uint8_t *buf, uint32_t count);
int  xfs_write_file(xfs_fs_t *fs, uint64_t ino, uint64_t offset,
                    const uint8_t *buf, uint32_t count);
int  xfs_truncate(xfs_fs_t *fs, uint64_t ino, uint64_t new_size);

int  xfs_iter_dir(xfs_fs_t *fs, const xfs_inode_t *dir, xfs_dir_cb cb, void *ctx);
int  xfs_lookup(xfs_fs_t *fs, const xfs_inode_t *dir, const char *name, uint64_t *out_ino);
int  xfs_path_to_inode(xfs_fs_t *fs, const char *path, uint64_t *out_ino);

int64_t xfs_create_file(xfs_fs_t *fs, uint64_t dir_ino, const char *name, uint8_t ftype);
int  xfs_mkdir(xfs_fs_t *fs, uint64_t parent_ino, const char *name);
int  xfs_unlink(xfs_fs_t *fs, uint64_t dir_ino, const char *name);
int  xfs_rmdir(xfs_fs_t *fs, uint64_t dir_ino, const char *name);
int  xfs_rename(xfs_fs_t *fs, uint64_t old_dir, const char *old_name,
                uint64_t new_dir, const char *new_name, int replace);
int64_t xfs_symlink(xfs_fs_t *fs, uint64_t dir_ino, const char *name, const char *target);
int  xfs_readlink(xfs_fs_t *fs, const xfs_inode_t *inode, char *buf, uint32_t cap);

#endif /* HBOS_XFS_H */
