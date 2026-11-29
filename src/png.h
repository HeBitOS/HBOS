/**
 * @file    png.h
 * @brief   导出 1 个接口（0 类型 / 0 宏 / 1 函数）
 *
 * @layer   gui
 * @owner   src/
 * @stable  internal
 *
 * 依赖    见文件正文 #include；本文件刻意不引入更高层的头
 * 被依赖  见 docs/agents/ 对应子系统地图
 *
 * 索引头文件
 */
#ifndef HBOS_PNG_H
#define HBOS_PNG_H

#include <stdint.h>

/**
 * 解码 PNG 到 RGB888（行主序、从上到下、每像素 3 字节 R,G,B），接口对齐
 * bmp_decode 以便图片查看器/浏览器统一处理。
 *
 * 支持完整标准 PNG 色彩与扫描子集：
 * - 颜色类型：0（灰度）、2（真彩 RGB）、3（调色板）、4（灰度 + Alpha）、6（真彩 + Alpha）
 * - 位深：1 / 2 / 4 / 8 / 16 位（16 位取高 8 位输出，Alpha 通道直接丢弃不做合成）
 * - 隔行：0（非隔行）与 1（Adam7 隔行）
 *
 * @param data    完整 PNG 文件内容
 * @param size    data 字节数
 * @param out_rgb 输出缓冲区
 * @param out_cap 输出缓冲区容量
 * @param max_w   允许的最大宽度
 * @param max_h   允许的最大高度
 * @param out_w   成功时写实际宽度
 * @param out_h   成功时写实际高度
 * @return 0 成功，-1 不支持/损坏/超限
 */
int png_decode(const uint8_t *data, uint32_t size, uint8_t *out_rgb, uint32_t out_cap,
               int max_w, int max_h, int *out_w, int *out_h);

#endif