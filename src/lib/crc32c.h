/**
 * @file    crc32c.h
 * @brief   Castagnoli CRC32C（ext4 / XFS 元数据校验）与 IEEE CRC32（GPT 分区表）
 *
 * @layer   lib
 * @owner   src/lib/
 * @stable  internal
 *
 * 依赖    见文件正文 #include
 * 被依赖  src/ext2.c / src/xfs.c / src/partition.c
 *
 * 索引头文件
 *   函数  hbos_crc32c_raw  ext4 风格原始 Castagnoli CRC32C
 *         hbos_crc32c      标准 Castagnoli CRC32C（XFS v5）
 *         hbos_crc32_ieee  IEEE 802.3 CRC32（GPT 校验）
 */
#ifndef HBOS_CRC32C_H
#define HBOS_CRC32C_H

#include <stddef.h>
#include <stdint.h>

/** ext4 风格原始 Castagnoli CRC32C 更新（不做按位取反收尾）。 */
uint32_t hbos_crc32c_raw(uint32_t crc, const void *buf, size_t len);

/** 标准 Castagnoli CRC32C（初始 crc 通常为 ~0u，返回 ~raw，用于 XFS v5）。 */
uint32_t hbos_crc32c(const void *buf, size_t len);

/** IEEE 802.3 CRC32（用于 GPT header 与 partition array 校验）。 */
uint32_t hbos_crc32_ieee(const void *buf, size_t len);

#endif /* HBOS_CRC32C_H */
