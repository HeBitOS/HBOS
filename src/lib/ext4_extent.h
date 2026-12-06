/**
 * @file    ext4_extent.h
 * @brief   ext4 extent 树的"逻辑块 → 物理块"映射、插入、分裂与截断释放
 *
 * @layer   lib
 * @owner   src/lib/
 * @stable  internal
 *
 * 依赖    <stdint.h>
 * 被依赖  src/ext2.c
 *
 * 索引头文件
 *   类型  ext4_ext_read_fn      读文件系统块回调
 *         ext4_ext_write_fn     写文件系统块回调
 *         ext4_ext_alloc_fn     分配块回调
 *         ext4_ext_free_fn      释放块回调
 *         ext4_ext_sign_fn      签名校验块回调
 *         ext4_extent_ops_t     extent 读写操作表
 *   函数  ext4_extent_init_root     初始化空 extent 根节点
 *         ext4_extent_map_raw       逻辑块映射到物理块
 *         ext4_extent_insert        插入/合并/分裂 extent
 *         ext4_extent_truncate_from 从指定逻辑块起截断释放
 */
#ifndef HBOS_EXT4_EXTENT_H
#define HBOS_EXT4_EXTENT_H

#include <stdint.h>

/** 读一个文件系统块（block_size 字节）；成功返回 0。 */
typedef int (*ext4_ext_read_fn)(void *ctx, uint32_t block, void *buf);
typedef int (*ext4_ext_write_fn)(void *ctx, uint32_t block, const void *buf);
typedef uint32_t (*ext4_ext_alloc_fn)(void *ctx);
typedef int (*ext4_ext_free_fn)(void *ctx, uint32_t block);
typedef void (*ext4_ext_sign_fn)(void *ctx, void *blk_buf, uint32_t block_size);

typedef struct {
    ext4_ext_read_fn  rd;
    ext4_ext_write_fn wr;
    ext4_ext_alloc_fn alloc_blk;
    ext4_ext_free_fn  free_blk;
    ext4_ext_sign_fn  sign_blk;   /**< 可选：填充 extent block 尾部校验和 */
    uint8_t          *buf;        /**< 调用方提供的 ≥ 4096 字节暂存块 */
    uint8_t          *buf2;       /**< 调用方提供的第二个 ≥ 4096 字节暂存块（分裂用） */
    int               has_csum_tail; /**< 非 0 时每个索引/叶块保留末尾 4 字节 tail */
} ext4_extent_ops_t;

/** 初始化空的 ext4 extent inode 根节点（i_block[60]，depth=0）。 */
void ext4_extent_init_root(uint8_t i_block[60]);

/**
 * @brief 把文件内逻辑块号映射到物理块号。
 */
uint32_t ext4_extent_map_raw(ext4_ext_read_fn rd, void *ctx,
                             const uint8_t i_block[60],
                             uint32_t block_size, uint32_t logical);

/**
 * @brief 插入/更新 1 个逻辑块的 extent 映射（支持邻接合并与 depth 0→1 分裂）。
 * @param meta_delta 输出新增元数据块数（可为 NULL）
 * @return 0 成功；<0 错误码（-ENOSPC/-EINVAL/-EIO）
 */
int ext4_extent_insert(const ext4_extent_ops_t *ops, void *ctx,
                       uint8_t i_block[60], uint32_t block_size,
                       uint32_t logical, uint32_t phys,
                       uint32_t *meta_delta);

/**
 * @brief 释放逻辑块 >= first_logical 的数据块，并裁剪/回收空叶块。
 * @param meta_freed 输出释放的元数据块数（可为 NULL）
 */
int ext4_extent_truncate_from(const ext4_extent_ops_t *ops, void *ctx,
                              uint8_t i_block[60], uint32_t block_size,
                              uint32_t first_logical, uint32_t *meta_freed);

#endif /* HBOS_EXT4_EXTENT_H */
