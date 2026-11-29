/**
 * @file png.c
 * @brief 完整标准 PNG 解码器：支持全部颜色类型（0/2/3/4/6）、全部位深（1/2/4/8/16）
 *        以及非隔行 / Adam7 隔行扫描，输出 RGB888。
 */

#include "png.h"
#include "inflate.h"

/* 内部 inflate 暂存：兼容 16 位 RGBA（每像素 8 字节）及 Adam7 额外滤波字节。 */
#define PNG_MAX_W    560 /* 容纳 2x 视网膜 logo（百度 logo 就是 540x258） */
#define PNG_MAX_H    384
#define PNG_RAW_CAP  ((uint32_t)PNG_MAX_H * (2u + PNG_MAX_W * 8u))
#define PNG_IDAT_CAP ((uint32_t)PNG_MAX_H * (1u + PNG_MAX_W * 4u))

#define PNG_FOURCC(a, b, c, d) \
    (((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | ((uint32_t)(c) << 8) | (uint32_t)(d))

static uint8_t g_png_raw[PNG_RAW_CAP];
static uint8_t g_idat_buf[PNG_IDAT_CAP];
static uint8_t g_palette[256 * 3];

static inline uint32_t rd32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static inline void png_copy(uint8_t *dst, const uint8_t *src, uint32_t n) {
    while (n--) *dst++ = *src++;
}

static inline uint8_t paeth(int a, int b, int c) {
    int p  = a + b - c;
    int pa = p > a ? p - a : a - p;
    int pb = p > b ? p - b : b - p;
    int pc = p > c ? p - c : c - p;
    if (pa <= pb && pa <= pc) return (uint8_t)a;
    if (pb <= pc) return (uint8_t)b;
    return (uint8_t)c;
}

/* 校验颜色类型与位深组合是否符合 PNG 规范，并返回每像素通道数（非法返回 0）。 */
static int png_channels(int color_type, int bit_depth) {
    switch (color_type) {
        case 0: /* 灰度：1/2/4/8/16 */
            if (bit_depth == 1 || bit_depth == 2 || bit_depth == 4 ||
                bit_depth == 8 || bit_depth == 16) return 1;
            return 0;
        case 2: /* 真彩 RGB：8/16 */
            if (bit_depth == 8 || bit_depth == 16) return 3;
            return 0;
        case 3: /* 调色板：1/2/4/8 */
            if (bit_depth == 1 || bit_depth == 2 || bit_depth == 4 ||
                bit_depth == 8) return 1;
            return 0;
        case 4: /* 灰度 + Alpha：8/16 */
            if (bit_depth == 8 || bit_depth == 16) return 2;
            return 0;
        case 6: /* 真彩 + Alpha：8/16 */
            if (bit_depth == 8 || bit_depth == 16) return 4;
            return 0;
        default:
            return 0;
    }
}

/* 逐扫描线反滤波（适用于整图或单个 Adam7 pass）。 */
static int unfilter_scanlines(uint8_t *raw, uint32_t height, uint32_t stride, uint32_t bpp) {
    const uint32_t row_bytes = stride + 1u;

    for (uint32_t y = 0; y < height; y++) {
        uint8_t *row  = raw + y * row_bytes;
        uint8_t  filt = row[0];
        uint8_t *cur  = row + 1;
        const uint8_t *prev = (y > 0) ? (cur - row_bytes) : 0;

        switch (filt) {
            case 0: /* None */
                break;

            case 1: /* Sub */
                for (uint32_t x = bpp; x < stride; x++) {
                    cur[x] = (uint8_t)(cur[x] + cur[x - bpp]);
                }
                break;

            case 2: /* Up */
                if (prev) {
                    for (uint32_t x = 0; x < stride; x++) {
                        cur[x] = (uint8_t)(cur[x] + prev[x]);
                    }
                }
                break;

            case 3: /* Average */
                if (!prev) {
                    for (uint32_t x = bpp; x < stride; x++) {
                        cur[x] = (uint8_t)(cur[x] + (cur[x - bpp] >> 1));
                    }
                } else {
                    for (uint32_t x = 0; x < bpp; x++) {
                        cur[x] = (uint8_t)(cur[x] + (prev[x] >> 1));
                    }
                    for (uint32_t x = bpp; x < stride; x++) {
                        cur[x] = (uint8_t)(cur[x] + (((int)cur[x - bpp] + (int)prev[x]) >> 1));
                    }
                }
                break;

            case 4: /* Paeth */
                if (!prev) {
                    for (uint32_t x = bpp; x < stride; x++) {
                        cur[x] = (uint8_t)(cur[x] + cur[x - bpp]);
                    }
                } else {
                    for (uint32_t x = 0; x < bpp; x++) {
                        cur[x] = (uint8_t)(cur[x] + prev[x]);
                    }
                    for (uint32_t x = bpp; x < stride; x++) {
                        cur[x] = (uint8_t)(cur[x] + paeth(cur[x - bpp], prev[x], prev[x - bpp]));
                    }
                }
                break;

            default:
                return -1;
        }
    }
    return 0;
}

/* 解包单行扫描线到 out_rgb（支持非隔行 x_step=1 与 Adam7 隔行 x_step>1）。 */
static void unpack_row(const uint8_t *src, uint8_t *dst_row, uint32_t count,
                       uint32_t x0, uint32_t x_step,
                       int color_type, int bit_depth, int pal_n) {
    uint8_t *dst = dst_row + x0 * 3u;
    const uint32_t dst_adv = x_step * 3u;

    /* 1 / 2 / 4 位深（仅灰度 0 与调色板 3）：高位在前打包 */
    if (bit_depth < 8) {
        const uint32_t mask = (1u << bit_depth) - 1u;
        const uint32_t ppb  = 8u / (uint32_t)bit_depth; /* 每字节像素数 */
        const uint8_t  scale = (bit_depth == 1) ? 255u : (bit_depth == 2) ? 85u : 17u;

        for (uint32_t i = 0; i < count; i++) {
            uint32_t shift = (ppb - 1u - (i % ppb)) * (uint32_t)bit_depth;
            uint32_t val   = (src[i / ppb] >> shift) & mask;
            if (color_type == 3) {
                int idx = (int)val;
                if (idx >= pal_n) idx = 0;
                const uint8_t *p = g_palette + idx * 3;
                dst[0] = p[0];
                dst[1] = p[1];
                dst[2] = p[2];
            } else {
                uint8_t g = (uint8_t)(val * scale);
                dst[0] = dst[1] = dst[2] = g;
            }
            dst += dst_adv;
        }
        return;
    }

    /* 8 位深 */
    if (bit_depth == 8) {
        switch (color_type) {
            case 2: /* RGB888 */
                if (x_step == 1u) {
                    png_copy(dst, src, count * 3u);
                } else {
                    for (uint32_t i = 0; i < count; i++) {
                        dst[0] = src[0];
                        dst[1] = src[1];
                        dst[2] = src[2];
                        src += 3;
                        dst += dst_adv;
                    }
                }
                break;

            case 6: /* RGBA8888 */
                for (uint32_t i = 0; i < count; i++) {
                    dst[0] = src[0];
                    dst[1] = src[1];
                    dst[2] = src[2];
                    src += 4;
                    dst += dst_adv;
                }
                break;

            case 3: /* 调色板 8 位 */
                for (uint32_t i = 0; i < count; i++) {
                    int idx = src[i];
                    if (idx >= pal_n) idx = 0;
                    const uint8_t *p = g_palette + idx * 3;
                    dst[0] = p[0];
                    dst[1] = p[1];
                    dst[2] = p[2];
                    dst += dst_adv;
                }
                break;

            case 0: /* 灰度 8 位 */
                for (uint32_t i = 0; i < count; i++) {
                    uint8_t g = src[i];
                    dst[0] = dst[1] = dst[2] = g;
                    dst += dst_adv;
                }
                break;

            case 4: /* 灰度 + Alpha 8 位 */
                for (uint32_t i = 0; i < count; i++) {
                    uint8_t g = src[0];
                    dst[0] = dst[1] = dst[2] = g;
                    src += 2;
                    dst += dst_adv;
                }
                break;
        }
        return;
    }

    /* 16 位深（大端序，取高 8 位降采样） */
    switch (color_type) {
        case 2: /* RGB16 */
            for (uint32_t i = 0; i < count; i++) {
                dst[0] = src[0];
                dst[1] = src[2];
                dst[2] = src[4];
                src += 6;
                dst += dst_adv;
            }
            break;

        case 6: /* RGBA16 */
            for (uint32_t i = 0; i < count; i++) {
                dst[0] = src[0];
                dst[1] = src[2];
                dst[2] = src[4];
                src += 8;
                dst += dst_adv;
            }
            break;

        case 0: /* 灰度 16 位 */
            for (uint32_t i = 0; i < count; i++) {
                uint8_t g = src[0];
                dst[0] = dst[1] = dst[2] = g;
                src += 2;
                dst += dst_adv;
            }
            break;

        case 4: /* 灰度 + Alpha 16 位 */
            for (uint32_t i = 0; i < count; i++) {
                uint8_t g = src[0];
                dst[0] = dst[1] = dst[2] = g;
                src += 4;
                dst += dst_adv;
            }
            break;
    }
}

/* Adam7 隔行解码（7 个独立子图 pass） */
static int decode_adam7(uint8_t *raw, uint32_t raw_len, uint8_t *out_rgb,
                        uint32_t width, uint32_t height,
                        int color_type, int bit_depth, uint32_t bpp_bits, uint32_t bpp, int pal_n) {
    static const uint8_t x0[7] = {0, 4, 0, 2, 0, 1, 0};
    static const uint8_t y0[7] = {0, 0, 4, 0, 2, 0, 1};
    static const uint8_t dx[7] = {8, 8, 4, 4, 2, 2, 1};
    static const uint8_t dy[7] = {8, 8, 8, 4, 4, 2, 2};

    const uint32_t dst_stride = width * 3u;
    uint32_t off = 0;

    for (int p = 0; p < 7; p++) {
        if (width <= x0[p] || height <= y0[p]) continue;
        uint32_t pw = (width  - x0[p] + dx[p] - 1u) / dx[p];
        uint32_t ph = (height - y0[p] + dy[p] - 1u) / dy[p];
        uint32_t p_stride = (pw * bpp_bits + 7u) / 8u;
        uint32_t pass_need = ph * (p_stride + 1u);

        if (pass_need > raw_len - off) return -1;
        if (unfilter_scanlines(raw + off, ph, p_stride, bpp) < 0) return -1;

        for (uint32_t py = 0; py < ph; py++) {
            const uint8_t *src = raw + off + py * (p_stride + 1u) + 1u;
            uint8_t *dst_row = out_rgb + (y0[p] + py * dy[p]) * dst_stride;
            unpack_row(src, dst_row, pw, x0[p], dx[p], color_type, bit_depth, pal_n);
        }
        off += pass_need;
    }
    return 0;
}

int png_decode(const uint8_t *data, uint32_t size, uint8_t *out_rgb, uint32_t out_cap,
               int max_w, int max_h, int *out_w, int *out_h) {
    static const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};

    if (!data || !out_rgb || !out_w || !out_h) return -1;
    if (max_w <= 0 || max_h <= 0) return -1;
    if (size < 8u + 25u) return -1;
    for (int i = 0; i < 8; i++) {
        if (data[i] != sig[i]) return -1;
    }

    uint32_t width = 0, height = 0;
    int bit_depth = 0, color_type = 0, interlace = 0;
    int channels = 0, got_ihdr = 0, pal_n = 0;

    /* 单 IDAT 零拷贝优化：仅在存在多个 IDAT chunk 时才拼接到 g_idat_buf */
    const uint8_t *idat_ptr = 0;
    uint32_t idat_len = 0;
    int idat_copied = 0;

    uint32_t pos = 8;
    while (pos <= size - 12u) {
        uint32_t clen  = rd32(data + pos);
        uint32_t ctype = rd32(data + pos + 4);
        const uint8_t *cdata = data + pos + 8;

        if (clen > size - pos - 12u) return -1;

        if (ctype == PNG_FOURCC('I', 'H', 'D', 'R')) {
            if (clen < 13u || got_ihdr) return -1;
            width           = rd32(cdata);
            height          = rd32(cdata + 4);
            bit_depth       = cdata[8];
            color_type      = cdata[9];
            int compression = cdata[10];
            int filter_meth = cdata[11];
            interlace       = cdata[12];
            got_ihdr = 1;

            if (width == 0 || height == 0) return -1;
            if (width > (uint32_t)max_w || height > (uint32_t)max_h) return -1;
            if (width > PNG_MAX_W || height > PNG_MAX_H) return -1;
            if (compression != 0 || filter_meth != 0) return -1;
            if (interlace != 0 && interlace != 1) return -1;

            channels = png_channels(color_type, bit_depth);
            if (channels == 0) return -1;
        } else if (ctype == PNG_FOURCC('P', 'L', 'T', 'E')) {
            if (clen > sizeof(g_palette) || (clen % 3u) != 0) return -1;
            png_copy(g_palette, cdata, clen);
            pal_n = (int)(clen / 3u);
        } else if (ctype == PNG_FOURCC('I', 'D', 'A', 'T')) {
            if (clen > 0) {
                if (!idat_ptr) {
                    idat_ptr = cdata;
                    idat_len = clen;
                } else {
                    if (!idat_copied) {
                        if (idat_len > sizeof(g_idat_buf)) return -1;
                        png_copy(g_idat_buf, idat_ptr, idat_len);
                        idat_ptr = g_idat_buf;
                        idat_copied = 1;
                    }
                    if (clen > sizeof(g_idat_buf) - idat_len) return -1;
                    png_copy(g_idat_buf + idat_len, cdata, clen);
                    idat_len += clen;
                }
            }
        } else if (ctype == PNG_FOURCC('I', 'E', 'N', 'D')) {
            break;
        }

        pos += 12u + clen;
    }

    if (!got_ihdr || idat_len == 0) return -1;
    if (color_type == 3 && pal_n == 0) return -1;
    if (width * height * 3u > out_cap) return -1;

    uint32_t bpp_bits = (uint32_t)channels * (uint32_t)bit_depth;
    uint32_t bpp      = (bpp_bits + 7u) / 8u; /* 滤波步长最小为 1 字节 */

    uint32_t raw_len = 0;
    if (inflate_zlib(idat_ptr, idat_len, g_png_raw, sizeof(g_png_raw), &raw_len) < 0)
        return -1;

    if (interlace == 0) {
        uint32_t stride   = (width * bpp_bits + 7u) / 8u;
        uint32_t raw_need = height * (stride + 1u);
        if (raw_len < raw_need) return -1;
        if (unfilter_scanlines(g_png_raw, height, stride, bpp) < 0) return -1;

        const uint32_t dst_stride = width * 3u;
        for (uint32_t y = 0; y < height; y++) {
            const uint8_t *src = g_png_raw + y * (stride + 1u) + 1u;
            unpack_row(src, out_rgb + y * dst_stride, width, 0, 1, color_type, bit_depth, pal_n);
        }
    } else {
        if (decode_adam7(g_png_raw, raw_len, out_rgb, width, height,
                         color_type, bit_depth, bpp_bits, bpp, pal_n) < 0)
            return -1;
    }

    *out_w = (int)width;
    *out_h = (int)height;
    return 0;
}