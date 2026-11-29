/**
 * @file    jpeg.h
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
#ifndef HBOS_JPEG_H
#define HBOS_JPEG_H




#include <stdint.h>


/* zigzag 序 → 自然序 */
static const uint8_t ZZ[64] = {
    0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};

/* ── 定点 IDCT（13 位常数，行变换 >>8、列变换 >>14，+128 电平还原） ── */
#define W1 2841
#define W2 2676
#define W3 2408
#define W5 1609
#define W6 1108
#define W7 565

/**
 * 解码 baseline JPEG 到 RGB888（行主序、从上到下、每像素 3 字节 R,G,B），
 * 接口对齐 bmp_decode/png_decode。
 *
 * 支持：baseline 顺序 DCT（SOF0）、8 位样本、YCbCr 三分量或灰度单分量、
 * 采样因子 1-2（覆盖 4:4:4 / 4:2:2 / 4:2:0）、restart 标记（DRI/RSTn）。
 * 不支持：progressive（SOF2）、算术编码、12 位、CMYK 四分量——返回 -1，
 * 上层显示占位。IDCT 与色彩转换全部定点整数，内核态不碰 FPU。
 *
 * @return 0 成功，-1 不支持/损坏/超限
 */
int jpeg_decode(const uint8_t *data, uint32_t size, uint8_t *out_rgb, uint32_t out_cap,
                int max_w, int max_h, int *out_w, int *out_h);

#endif
