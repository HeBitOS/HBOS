#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <wayland-server.h>
#include "xdg-shell-server-protocol.h"

static uint8_t *g_fb = NULL;
static uint8_t *g_shadow = NULL;
static uint32_t g_fb_w = 1920, g_fb_h = 1080, g_fb_pitch = 1920 * 4;
static uint32_t g_shadow_pitch = 1920 * 4;
static size_t g_fb_size = 0;
static int g_frame_count = 0;
static int g_exit_after_frames = 0;
static uint32_t g_serial = 1;

struct fb_surface;

static struct wl_resource *g_main_surf = NULL;
static struct fb_surface *g_cursor_surf = NULL;
static struct wl_resource *g_ptr_res = NULL;
static struct wl_resource *g_kbd_res = NULL;
static int g_kbd_focus_sent = 0;
static int g_ptr_focus_sent = 0;
static int32_t g_mx = 960, g_my = 540;
static int32_t g_cursor_hotspot_x, g_cursor_hotspot_y;
static int g_cursor_dirty = 1;
static int g_cursor_drawn;
static int32_t g_cursor_drawn_x, g_cursor_drawn_y;
static uint32_t g_cursor_drawn_w, g_cursor_drawn_h;
static uint8_t *g_cursor_underlay;
static size_t g_cursor_underlay_size;

struct fb_surface {
    struct wl_resource *res;
    struct wl_resource *pending_buf;
    struct wl_resource *frame_cb;
    /* 上一帧已上屏的像素副本。客户端「只 commit 不 attach」时，用它保持显示
     * 并把 frame callback 还回去，否则渲染循环停在第一帧。
     * 存副本而不是存 wl_shm_buffer 指针：buffer release 之后指针可能被复用。 */
    uint8_t *last_px;
    uint32_t last_w, last_h;
    uint32_t last_format;
    uint32_t commit_count;
    int is_cursor;
    int cursor_has_pixels;
    int dmg_valid;
    int32_t dmg_x0, dmg_y0, dmg_x1, dmg_y1;
};

struct fb_xdg_surface {
    struct wl_resource *res;
    struct fb_surface *surf;
};

struct fb_toplevel {
    struct wl_resource *res;
    struct fb_xdg_surface *xs;
};

static void fb_present_cursor(void);

static uint32_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000u + ts.tv_nsec / 1000000u);
}

static int virgl_scanout_active(void) {
    int fd = open("/run/hbos-virgl-scanout", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    char buf[32];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return 0;
    buf[n] = '\0';
    pid_t pid = (pid_t)atoi(buf);
    if (pid <= 0 || kill(pid, 0) != 0) {
        unlink("/run/hbos-virgl-scanout");
        return 0;
    }
    return 1;
}

static void fb_flush_rect(int32_t x, int32_t y, uint32_t w, uint32_t h) {
    if (!g_fb || !g_shadow || !w || !h || virgl_scanout_active()) return;
    int32_t x0 = x < 0 ? 0 : x;
    int32_t y0 = y < 0 ? 0 : y;
    int32_t x1 = x + (int32_t)w;
    int32_t y1 = y + (int32_t)h;
    if (x1 > (int32_t)g_fb_w) x1 = (int32_t)g_fb_w;
    if (y1 > (int32_t)g_fb_h) y1 = (int32_t)g_fb_h;
    if (x0 >= x1 || y0 >= y1) return;
    size_t row_bytes = (size_t)(x1 - x0) * 4;
    size_t x_off = (size_t)x0 * 4;
    for (int32_t row = y0; row < y1; row++) {
        memcpy(g_fb + (size_t)row * g_fb_pitch + x_off,
               g_shadow + (size_t)row * g_shadow_pitch + x_off,
               row_bytes);
    }
}

static void fb_restore_cursor_underlay(void) {
    uint8_t *buf = g_shadow ? g_shadow : g_fb;
    uint32_t pitch = g_shadow ? g_shadow_pitch : g_fb_pitch;
    if (!buf || !g_cursor_underlay || !g_cursor_drawn) return;
    int32_t x0 = g_cursor_drawn_x < 0 ? 0 : g_cursor_drawn_x;
    int32_t x1 = g_cursor_drawn_x + (int32_t)g_cursor_drawn_w;
    if (x1 > (int32_t)g_fb_w) x1 = (int32_t)g_fb_w;
    if (x0 >= x1) return;
    size_t row_bytes = (size_t)(x1 - x0) * 4;
    size_t sx0 = (size_t)(x0 - g_cursor_drawn_x);
    for (uint32_t sy = 0; sy < g_cursor_drawn_h; sy++) {
        int32_t dy = g_cursor_drawn_y + (int32_t)sy;
        if (dy < 0 || dy >= (int32_t)g_fb_h) continue;
        memcpy(buf + (size_t)dy * pitch + (size_t)x0 * 4,
               g_cursor_underlay + ((size_t)sy * g_cursor_drawn_w + sx0) * 4,
               row_bytes);
    }
}

static int fb_capture_cursor_underlay(int32_t x, int32_t y,
                                      uint32_t w, uint32_t h) {
    uint8_t *buf = g_shadow ? g_shadow : g_fb;
    uint32_t pitch = g_shadow ? g_shadow_pitch : g_fb_pitch;
    if (!buf || !w || !h || w > 256 || h > 256) return -1;
    size_t need = (size_t)w * h * 4;
    if (need > g_cursor_underlay_size) {
        uint8_t *p = realloc(g_cursor_underlay, need);
        if (!p) return -1;
        g_cursor_underlay = p;
        g_cursor_underlay_size = need;
    }
    memset(g_cursor_underlay, 0, need);
    int32_t x0 = x < 0 ? 0 : x;
    int32_t x1 = x + (int32_t)w;
    if (x1 > (int32_t)g_fb_w) x1 = (int32_t)g_fb_w;
    if (x0 >= x1) return 0;
    size_t row_bytes = (size_t)(x1 - x0) * 4;
    size_t sx0 = (size_t)(x0 - x);
    for (uint32_t sy = 0; sy < h; sy++) {
        int32_t dy = y + (int32_t)sy;
        if (dy < 0 || dy >= (int32_t)g_fb_h) continue;
        memcpy(g_cursor_underlay + ((size_t)sy * w + sx0) * 4,
               buf + (size_t)dy * pitch + (size_t)x0 * 4, row_bytes);
    }
    return 0;
}

static void fb_draw_fallback_cursor(int32_t x, int32_t y) {
    uint8_t *buf = g_shadow ? g_shadow : g_fb;
    uint32_t pitch = g_shadow ? g_shadow_pitch : g_fb_pitch;
    /* Small black outline + white arrow. This is deliberately independent of
     * KWin's cursor surface, so a missing/late set_cursor cannot hide input. */
    static const char *shape[] = {
        "X                 ",
        "XX                ",
        "X.X               ",
        "X..X              ",
        "X...X             ",
        "X....X            ",
        "X.....X           ",
        "X......X          ",
        "X.......X         ",
        "X........X        ",
        "X.........X       ",
        "X..........X      ",
        "X...........X     ",
        "X............X    ",
        "X.............X   ",
        "X..............X  ",
        "X.........XXXXXX  ",
        "X....X            ",
        "X...XX            ",
        "X..X              ",
    };
    for (uint32_t py = 0; py < 20; py++) {
        for (uint32_t px = 0; px < 18; px++) {
            char c = shape[py][px];
            if (c == ' ') continue;
            int32_t dx = x + (int32_t)px;
            int32_t dy = y + (int32_t)py;
            if (dx < 0 || dy < 0 || dx >= (int32_t)g_fb_w || dy >= (int32_t)g_fb_h)
                continue;
            uint32_t *dst = (uint32_t *)(buf + (size_t)dy * pitch + (size_t)dx * 4);
            *dst = c == 'X' ? 0xFF101010u : 0xFFF8F8F8u;
        }
    }
}

static void fb_draw_cursor_surface(int32_t x, int32_t y,
                                   const struct fb_surface *s) {
    uint8_t *buf = g_shadow ? g_shadow : g_fb;
    uint32_t pitch = g_shadow ? g_shadow_pitch : g_fb_pitch;
    if (!buf || !s || !s->last_px || !s->last_w || !s->last_h) return;
    for (uint32_t sy = 0; sy < s->last_h; sy++) {
        int32_t dy = y + (int32_t)sy;
        if (dy < 0 || dy >= (int32_t)g_fb_h) continue;
        for (uint32_t sx = 0; sx < s->last_w; sx++) {
            int32_t dx = x + (int32_t)sx;
            if (dx < 0 || dx >= (int32_t)g_fb_w) continue;
            uint32_t src = ((const uint32_t *)s->last_px)[(size_t)sy * s->last_w + sx];
            uint32_t a = s->last_format == WL_SHM_FORMAT_XRGB8888
                       ? 255u : (src >> 24);
            if (!a) continue;
            uint32_t *dst = (uint32_t *)(buf + (size_t)dy * pitch + (size_t)dx * 4);
            if (a >= 255) {
                *dst = src;
            } else {
                uint32_t old = *dst;
                uint32_t ia = 255u - a;
                uint32_t sr = (src >> 16) & 255u;
                uint32_t sg = (src >> 8) & 255u;
                uint32_t sb = src & 255u;
                uint32_t r = sr + (((old >> 16) & 255u) * ia + 127u) / 255u;
                uint32_t g = sg + (((old >> 8) & 255u) * ia + 127u) / 255u;
                uint32_t b = sb + ((old & 255u) * ia + 127u) / 255u;
                if (r > 255u) r = 255u;
                if (g > 255u) g = 255u;
                if (b > 255u) b = 255u;
                *dst = 0xFF000000u | (r << 16) | (g << 8) | b;
            }
        }
    }
}

static void fb_present_cursor(void) {
    if (!g_fb || !g_cursor_dirty || virgl_scanout_active()) return;
    int had_old = g_cursor_drawn;
    int32_t old_x = g_cursor_drawn_x, old_y = g_cursor_drawn_y;
    uint32_t old_w = g_cursor_drawn_w, old_h = g_cursor_drawn_h;
    if (g_cursor_drawn) {
        fb_restore_cursor_underlay();
        g_cursor_drawn = 0;
    }
    int32_t x = g_mx;
    int32_t y = g_my;
    int use_client_cursor = g_cursor_surf && g_cursor_surf->cursor_has_pixels &&
                            g_cursor_surf->last_px && g_cursor_surf->last_w &&
                            g_cursor_surf->last_h;
    if (use_client_cursor) {
        static int g_client_cursor_logged = 0;
        struct fb_surface *s = g_cursor_surf;
        if (!g_client_cursor_logged) {
            g_client_cursor_logged = 1;
            fprintf(stderr, "HBOS_WL_FB_CLIENT_CURSOR %ux%u hot=%d,%d\n",
                    s->last_w, s->last_h, g_cursor_hotspot_x, g_cursor_hotspot_y);
        }
        g_cursor_drawn_x = x - g_cursor_hotspot_x;
        g_cursor_drawn_y = y - g_cursor_hotspot_y;
        g_cursor_drawn_w = s->last_w;
        g_cursor_drawn_h = s->last_h;
    } else {
        g_cursor_drawn_x = x;
        g_cursor_drawn_y = y;
        g_cursor_drawn_w = 18;
        g_cursor_drawn_h = 20;
    }
    if (fb_capture_cursor_underlay(g_cursor_drawn_x, g_cursor_drawn_y,
                                   g_cursor_drawn_w, g_cursor_drawn_h) < 0)
        return;
    if (use_client_cursor)
        fb_draw_cursor_surface(g_cursor_drawn_x, g_cursor_drawn_y, g_cursor_surf);
    else
        fb_draw_fallback_cursor(x, y);
    if (g_shadow) {
        if (had_old) fb_flush_rect(old_x, old_y, old_w, old_h);
        fb_flush_rect(g_cursor_drawn_x, g_cursor_drawn_y,
                      g_cursor_drawn_w, g_cursor_drawn_h);
    }
    g_cursor_drawn = 1;
    g_cursor_dirty = 0;
}

static void maybe_send_focus(void) {
    if (!g_main_surf) return;
    if (g_kbd_res && !g_kbd_focus_sent) {
        struct wl_array keys;
        wl_array_init(&keys);
        wl_keyboard_send_enter(g_kbd_res, g_serial++, g_main_surf, &keys);
        wl_array_release(&keys);
        g_kbd_focus_sent = 1;
    }
    if (g_ptr_res && !g_ptr_focus_sent) {
        wl_pointer_send_enter(g_ptr_res, g_serial++, g_main_surf,
                              wl_fixed_from_int(g_mx), wl_fixed_from_int(g_my));
        if (wl_resource_get_version(g_ptr_res) >= 5) {
            wl_pointer_send_frame(g_ptr_res);
        }
        g_ptr_focus_sent = 1;
    }
}

static void surf_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    struct fb_surface *s = wl_resource_get_user_data(r);
    if (g_main_surf == r) {
        g_main_surf = NULL;
        g_kbd_focus_sent = 0;
        g_ptr_focus_sent = 0;
    }
    if (g_cursor_surf == s) {
        g_cursor_surf = NULL;
        g_cursor_dirty = 1;
    }
    if (s && s->last_px) free(s->last_px);
    free(s);
    wl_resource_set_user_data(r, NULL);
    wl_resource_destroy(r);
    if (g_cursor_dirty) fb_present_cursor();
}
static void surf_attach(struct wl_client *c, struct wl_resource *r,
                        struct wl_resource *buf, int32_t x, int32_t y) {
    (void)c; (void)x; (void)y;
    struct fb_surface *s = wl_resource_get_user_data(r);
    if (s) s->pending_buf = buf;
}
static void surf_add_damage(struct fb_surface *s, int32_t x, int32_t y,
                            int32_t w, int32_t h) {
    if (!s || w <= 0 || h <= 0) return;
    int64_t x0 = x;
    int64_t y0 = y;
    int64_t x1 = (int64_t)x + (int64_t)w;
    int64_t y1 = (int64_t)y + (int64_t)h;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 <= x0 || y1 <= y0) return;
    if (x1 > INT32_MAX) x1 = INT32_MAX;
    if (y1 > INT32_MAX) y1 = INT32_MAX;
    if (!s->dmg_valid) {
        s->dmg_valid = 1;
        s->dmg_x0 = (int32_t)x0;
        s->dmg_y0 = (int32_t)y0;
        s->dmg_x1 = (int32_t)x1;
        s->dmg_y1 = (int32_t)y1;
    } else {
        if ((int32_t)x0 < s->dmg_x0) s->dmg_x0 = (int32_t)x0;
        if ((int32_t)y0 < s->dmg_y0) s->dmg_y0 = (int32_t)y0;
        if ((int32_t)x1 > s->dmg_x1) s->dmg_x1 = (int32_t)x1;
        if ((int32_t)y1 > s->dmg_y1) s->dmg_y1 = (int32_t)y1;
    }
}

static void surf_damage(struct wl_client *c, struct wl_resource *r,
                        int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)c;
    struct fb_surface *s = wl_resource_get_user_data(r);
    surf_add_damage(s, x, y, w, h);
}
static void cb_destroy_nop(struct wl_resource *r) { (void)r; }
static void surf_frame(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    struct fb_surface *s = wl_resource_get_user_data(r);
    struct wl_resource *cb = wl_resource_create(c, &wl_callback_interface, 1, id);
    wl_resource_set_implementation(cb, NULL, NULL, cb_destroy_nop);
    if (!s) return;
    /* 协议允许客户端对同一 surface 连续请求多次 wl_surface.frame；每个 callback
     * 都必须在下一帧被 done，否则客户端会永久等待。这里直接复用 s->frame_cb 单槽
     * 会把前一个 callback 覆盖掉（既不 done 也不 destroy），KWin 一旦这样做就再也
     * 不再提交帧 —— 实测表现为 "HBOS_WL_FB_FRAME count=1" 之后画面永久冻结。
     * 由于本合成器是"提交即完成"的即时模型，新到的 frame 请求立刻 done 即可。 */
    if (s->frame_cb) {
        wl_callback_send_done(s->frame_cb, now_ms());
        wl_resource_destroy(s->frame_cb);
        s->frame_cb = NULL;
    }
    s->frame_cb = cb;
}
static void surf_set_opaque(struct wl_client *c, struct wl_resource *r, struct wl_resource *reg) {
    (void)c; (void)r; (void)reg;
}
static void surf_set_input(struct wl_client *c, struct wl_resource *r, struct wl_resource *reg) {
    (void)c; (void)r; (void)reg;
}
static void surf_commit(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    struct fb_surface *s = wl_resource_get_user_data(r);
    if (!s) return;
    /* 客户端常见的节奏是 attach+commit 一帧，之后只 commit（复用同一 buffer）
     * 来请求下一帧。若只在 pending_buf 非空时工作，第二帧起就不再上屏，
     * 而 frame callback 也永远不回 —— KWin 会停在第一帧等回调。
     * 因此：没有新 buffer 时把上一次的像素副本重画一遍。 */
    if (s->pending_buf) {
        struct wl_shm_buffer *shm = wl_shm_buffer_get(s->pending_buf);
        if (shm) {
            int32_t w = wl_shm_buffer_get_width(shm);
            int32_t h = wl_shm_buffer_get_height(shm);
            int32_t stride = wl_shm_buffer_get_stride(shm);
            if ((s->is_cursor || r != g_main_surf) && w > 0 && h > 0 && w <= 256 && h <= 256 &&
                (int64_t)stride >= (int64_t)w * 4) {
                uint32_t cw = (uint32_t)w;
                uint32_t ch = (uint32_t)h;
                size_t need = (size_t)cw * ch * 4;
                wl_shm_buffer_begin_access(shm);
                const uint8_t *src = wl_shm_buffer_get_data(shm);
                uint8_t *copy = realloc(s->last_px, need);
                if (copy && src) {
                    s->last_px = copy;
                    s->last_w = cw;
                    s->last_h = ch;
                    s->last_format = (uint32_t)wl_shm_buffer_get_format(shm);
                    s->cursor_has_pixels = 0;
                    for (uint32_t y = 0; y < ch; y++) {
                        const uint32_t *src_row = (const uint32_t *)(src + (size_t)y * stride);
                        uint32_t *dst_row = (uint32_t *)(s->last_px + (size_t)y * cw * 4);
                        memcpy(dst_row, src_row, (size_t)cw * 4);
                        for (uint32_t x = 0; x < cw; x++) {
                            if (s->last_format == WL_SHM_FORMAT_XRGB8888 ||
                                (src_row[x] >> 24) != 0) {
                                s->cursor_has_pixels = 1;
                                break;
                            }
                        }
                    }
                    if (s->is_cursor) g_cursor_dirty = 1;
                } else if (!copy && s->is_cursor) {
                    g_cursor_dirty = 1;
                }
                wl_shm_buffer_end_access(shm);
            } else if (!s->is_cursor && w >= 320 && h >= 240) {
                if (!g_main_surf) {
                    g_main_surf = r;
                    maybe_send_focus();
                }
                if (g_fb) {
                    wl_shm_buffer_begin_access(shm);
                    const uint8_t *src = wl_shm_buffer_get_data(shm);
                    uint32_t cw = (uint32_t)w < g_fb_w ? (uint32_t)w : g_fb_w;
                    uint32_t ch = (uint32_t)h < g_fb_h ? (uint32_t)h : g_fb_h;
                    size_t need = (size_t)cw * ch * 4;
                    int can_partial = (s->dmg_valid && s->last_px &&
                                       s->last_w == cw && s->last_h == ch &&
                                       g_frame_count > 0);
                    int32_t dx0 = 0, dy0 = 0, dx1 = (int32_t)cw, dy1 = (int32_t)ch;
                    if (can_partial) {
                        dx0 = s->dmg_x0 < 0 ? 0 : s->dmg_x0;
                        dy0 = s->dmg_y0 < 0 ? 0 : s->dmg_y0;
                        dx1 = s->dmg_x1 > (int32_t)cw ? (int32_t)cw : s->dmg_x1;
                        dy1 = s->dmg_y1 > (int32_t)ch ? (int32_t)ch : s->dmg_y1;
                        if (dx0 >= dx1 || dy0 >= dy1 ||
                            ((uint64_t)(dx1 - dx0) * (uint64_t)(dy1 - dy0) >=
                             (uint64_t)cw * (uint64_t)ch)) {
                            can_partial = 0;
                        }
                    }
                    if (can_partial) {
                        if (g_cursor_drawn) {
                            int32_t cx0 = g_cursor_drawn_x;
                            int32_t cy0 = g_cursor_drawn_y;
                            int32_t cx1 = cx0 + (int32_t)g_cursor_drawn_w;
                            int32_t cy1 = cy0 + (int32_t)g_cursor_drawn_h;
                            if (dx0 < cx1 && dx1 > cx0 && dy0 < cy1 && dy1 > cy0) {
                                fb_restore_cursor_underlay();
                                g_cursor_drawn = 0;
                                g_cursor_dirty = 1;
                            }
                        }
                        size_t row_bytes = (size_t)(dx1 - dx0) * 4;
                        size_t x_off = (size_t)dx0 * 4;
                        for (int32_t y = dy0; y < dy1; y++) {
                            const uint8_t *sr = src + (size_t)y * stride + x_off;
                            if (g_shadow) memcpy(g_shadow + (size_t)y * g_shadow_pitch + x_off, sr, row_bytes);
                            memcpy(g_fb + (size_t)y * g_fb_pitch + x_off, sr, row_bytes);
                            memcpy(s->last_px + (size_t)y * cw * 4 + x_off, sr, row_bytes);
                        }
                    } else {
                        if (s->last_px && s->last_w == cw && s->last_h == ch) {
                            /* Only write scanlines that actually changed across WC BAR0. */
                            int32_t cx0 = g_cursor_drawn_x;
                            int32_t cy0 = g_cursor_drawn_y;
                            int32_t cy1 = cy0 + (int32_t)g_cursor_drawn_h;
                            (void)cx0;
                            for (uint32_t y = 0; y < ch; y++) {
                                const uint8_t *sr = src + (size_t)y * stride;
                                uint8_t *lp = s->last_px + (size_t)y * cw * 4;
                                if (memcmp(lp, sr, (size_t)cw * 4) == 0) continue;
                                if (g_cursor_drawn && (int32_t)y >= cy0 && (int32_t)y < cy1) {
                                    fb_restore_cursor_underlay();
                                    g_cursor_drawn = 0;
                                    g_cursor_dirty = 1;
                                }
                                if (g_shadow) memcpy(g_shadow + (size_t)y * g_shadow_pitch, sr, cw * 4);
                                memcpy(g_fb + y * g_fb_pitch, sr, cw * 4);
                                memcpy(lp, sr, cw * 4);
                            }
                        } else {
                            /* Full-frame blit replaces any previously drawn pointer. */
                            g_cursor_drawn = 0;
                            g_cursor_dirty = 1;
                            for (uint32_t y = 0; y < ch; y++) {
                                const uint8_t *sr = src + (size_t)y * stride;
                                if (g_shadow) memcpy(g_shadow + (size_t)y * g_shadow_pitch, sr, cw * 4);
                                memcpy(g_fb + y * g_fb_pitch, sr, cw * 4);
                            }
                            if (!s->last_px || s->last_w != cw || s->last_h != ch) {
                                free(s->last_px);
                                s->last_px = malloc(need);
                                s->last_w = cw;
                                s->last_h = ch;
                            }
                            if (s->last_px) {
                                for (uint32_t y = 0; y < ch; y++) {
                                    memcpy(s->last_px + (size_t)y * cw * 4,
                                           src + (size_t)y * stride, cw * 4);
                                }
                            }
                        }
                    }
                    wl_shm_buffer_end_access(shm);
                }
                g_frame_count++;
                /* 每个 surface 单独计数：用来判断 KWin 到底提交了几个独立表面，
                 * 以及桌面上到底有哪些尺寸的内容在走。 */
                s->commit_count++;
                if (s->commit_count <= 3) {
                    fprintf(stderr,
                            "HBOS_WL_FB_SURF res=%p first=%d commits=%d %dx%d\n",
                            (void *)r, (g_main_surf == r), s->commit_count, w, h);
                }
                if (g_frame_count <= 5 || (g_frame_count % 30) == 0) {
                    fprintf(stderr, "HBOS_WL_FB_FRAME count=%d %dx%d\n", g_frame_count, w, h);
                }
            }
        }
        wl_buffer_send_release(s->pending_buf);
        s->pending_buf = NULL;
    } else if (s->last_px && g_fb && r == g_main_surf) {
        /* 无新 buffer：帧缓冲已是上一帧，无需重复拷贝 8 MiB，仅归还 frame callback */
        g_frame_count++;
        if (g_frame_count <= 5 || (g_frame_count % 30) == 0) {
            fprintf(stderr, "HBOS_WL_FB_FRAME count=%d (replay) %ux%u\n",
                    g_frame_count, s->last_w, s->last_h);
        }
    }
    s->dmg_valid = 0;
    if (s->frame_cb) {
        wl_callback_send_done(s->frame_cb, now_ms());
        wl_resource_destroy(s->frame_cb);
        s->frame_cb = NULL;
    }
    if (s->is_cursor || (r == g_main_surf && g_cursor_dirty)) {
        if (s->is_cursor) g_cursor_dirty = 1;
        fb_present_cursor();
    }
}
static void surf_set_btransform(struct wl_client *c, struct wl_resource *r, int32_t t) {
    (void)c; (void)r; (void)t;
}
static void surf_set_bscale(struct wl_client *c, struct wl_resource *r, int32_t sc) {
    (void)c; (void)r; (void)sc;
}
static void surf_damage_buf(struct wl_client *c, struct wl_resource *r,
                            int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)c;
    struct fb_surface *s = wl_resource_get_user_data(r);
    surf_add_damage(s, x, y, w, h);
}
static const struct wl_surface_interface g_surf_iface = {
    .destroy = surf_destroy,
    .attach = surf_attach,
    .damage = surf_damage,
    .frame = surf_frame,
    .set_opaque_region = surf_set_opaque,
    .set_input_region = surf_set_input,
    .commit = surf_commit,
    .set_buffer_transform = surf_set_btransform,
    .set_buffer_scale = surf_set_bscale,
    .damage_buffer = surf_damage_buf,
};

static void reg_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void reg_add(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)c; (void)r; (void)x; (void)y; (void)w; (void)h;
}
static void reg_sub(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)c; (void)r; (void)x; (void)y; (void)w; (void)h;
}
static const struct wl_region_interface g_reg_iface = {
    .destroy = reg_destroy, .add = reg_add, .subtract = reg_sub,
};

static void comp_create_surf(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    struct fb_surface *s = calloc(1, sizeof(*s));
    s->res = wl_resource_create(c, &wl_surface_interface, wl_resource_get_version(r), id);
    wl_resource_set_implementation(s->res, &g_surf_iface, s, NULL);
}
static void comp_create_reg(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    struct wl_resource *rr = wl_resource_create(c, &wl_region_interface, wl_resource_get_version(r), id);
    wl_resource_set_implementation(rr, &g_reg_iface, NULL, NULL);
}
static const struct wl_compositor_interface g_comp_iface = {
    .create_surface = comp_create_surf,
    .create_region = comp_create_reg,
};
static void bind_comp(struct wl_client *c, void *data, uint32_t ver, uint32_t id) {
    (void)data;
    struct wl_resource *r = wl_resource_create(c, &wl_compositor_interface, ver < 4 ? ver : 4, id);
    wl_resource_set_implementation(r, &g_comp_iface, NULL, NULL);
}

static void tl_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void tl_nop_res(struct wl_client *c, struct wl_resource *r, struct wl_resource *p) { (void)c;(void)r;(void)p; }
static void tl_nop_str(struct wl_client *c, struct wl_resource *r, const char *s) { (void)c;(void)r;(void)s; }
static void tl_nop_u(struct wl_client *c, struct wl_resource *r, struct wl_resource *s, uint32_t ser) { (void)c;(void)r;(void)s;(void)ser; }
static void tl_resize(struct wl_client *c, struct wl_resource *r, struct wl_resource *s, uint32_t ser, uint32_t e) { (void)c;(void)r;(void)s;(void)ser;(void)e; }
static void tl_size(struct wl_client *c, struct wl_resource *r, int32_t w, int32_t h) { (void)c;(void)r;(void)w;(void)h; }
static void tl_nop(struct wl_client *c, struct wl_resource *r) { (void)c;(void)r; }
static void tl_fs(struct wl_client *c, struct wl_resource *r, struct wl_resource *o) { (void)c;(void)r;(void)o; }
static const struct xdg_toplevel_interface g_tl_iface = {
    .destroy = tl_destroy, .set_parent = tl_nop_res, .set_title = tl_nop_str, .set_app_id = tl_nop_str,
    .show_window_menu = NULL, .move = tl_nop_u, .resize = tl_resize,
    .set_max_size = tl_size, .set_min_size = tl_size,
    .set_maximized = tl_nop, .unset_maximized = tl_nop,
    .set_fullscreen = tl_fs, .unset_fullscreen = tl_nop, .set_minimized = tl_nop,
};

static void xs_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void xs_get_tl(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    struct fb_xdg_surface *xs = wl_resource_get_user_data(r);
    struct fb_toplevel *tl = calloc(1, sizeof(*tl));
    tl->xs = xs;
    tl->res = wl_resource_create(c, &xdg_toplevel_interface, wl_resource_get_version(r), id);
    wl_resource_set_implementation(tl->res, &g_tl_iface, tl, NULL);
    /* 每来一个 xdg_toplevel 就打一行：用来数 KWin 到底给几个客户端窗口
     * 建了顶层（壁纸/面板/Chromium 各自应该有一个）。 */
    fprintf(stderr, "HBOS_WL_FB_TOPLEVEL new surf=%p tl=%p\n",
            (void *)(xs && xs->surf ? xs->surf->res : NULL), (void *)tl->res);
    if (xs && xs->surf && xs->surf->res) {
        g_main_surf = xs->surf->res;
    }

    struct wl_array states;
    wl_array_init(&states);
    uint32_t *st = wl_array_add(&states, sizeof(uint32_t));
    *st = XDG_TOPLEVEL_STATE_ACTIVATED;
    xdg_toplevel_send_configure(tl->res, (int32_t)g_fb_w, (int32_t)g_fb_h, &states);
    wl_array_release(&states);
    xdg_surface_send_configure(xs->res, g_serial++);
    maybe_send_focus();
}
static void xs_get_popup(struct wl_client *c, struct wl_resource *r, uint32_t id,
                         struct wl_resource *p, struct wl_resource *pos) {
    (void)c; (void)r; (void)id; (void)p; (void)pos;
}
static void xs_set_geo(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)c; (void)r; (void)x; (void)y; (void)w; (void)h;
}
static void xs_ack(struct wl_client *c, struct wl_resource *r, uint32_t ser) { (void)c; (void)r; (void)ser; }
static const struct xdg_surface_interface g_xs_iface = {
    .destroy = xs_destroy, .get_toplevel = xs_get_tl, .get_popup = xs_get_popup,
    .set_window_geometry = xs_set_geo, .ack_configure = xs_ack,
};

static void wm_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void wm_create_pos(struct wl_client *c, struct wl_resource *r, uint32_t id) { (void)c;(void)r;(void)id; }
static void wm_get_xs(struct wl_client *c, struct wl_resource *r, uint32_t id, struct wl_resource *surf) {
    struct fb_xdg_surface *xs = calloc(1, sizeof(*xs));
    xs->surf = wl_resource_get_user_data(surf);
    xs->res = wl_resource_create(c, &xdg_surface_interface, wl_resource_get_version(r), id);
    wl_resource_set_implementation(xs->res, &g_xs_iface, xs, NULL);
}
static void wm_pong(struct wl_client *c, struct wl_resource *r, uint32_t ser) { (void)c;(void)r;(void)ser; }
static const struct xdg_wm_base_interface g_wm_iface = {
    .destroy = wm_destroy, .create_positioner = wm_create_pos,
    .get_xdg_surface = wm_get_xs, .pong = wm_pong,
};
static void bind_wm(struct wl_client *c, void *data, uint32_t ver, uint32_t id) {
    (void)data;
    struct wl_resource *r = wl_resource_create(c, &xdg_wm_base_interface, ver < 2 ? ver : 2, id);
    wl_resource_set_implementation(r, &g_wm_iface, NULL, NULL);
}

static void ptr_set_cursor(struct wl_client *c, struct wl_resource *r, uint32_t ser,
                           struct wl_resource *surf, int32_t hx, int32_t hy) {
    (void)c; (void)r; (void)ser;
    struct fb_surface *next = surf ? wl_resource_get_user_data(surf) : NULL;
    if (g_cursor_surf && g_cursor_surf != next) {
        g_cursor_surf->is_cursor = 0;
        g_cursor_surf = NULL;
        g_cursor_dirty = 1;
    }
    if (next) {
        next->is_cursor = 1;
        g_cursor_surf = next;
        g_cursor_hotspot_x = hx;
        g_cursor_hotspot_y = hy;
        g_cursor_dirty = 1;
    }
    fb_present_cursor();
}
static void ptr_release(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    if (g_ptr_res == r) g_ptr_res = NULL;
    wl_resource_destroy(r);
}
static const struct wl_pointer_interface g_ptr_iface = {
    .set_cursor = ptr_set_cursor, .release = ptr_release,
};
static void kbd_release(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    if (g_kbd_res == r) g_kbd_res = NULL;
    wl_resource_destroy(r);
}
static const struct wl_keyboard_interface g_kbd_iface = { .release = kbd_release };

static void seat_get_ptr(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    struct wl_resource *pr = wl_resource_create(c, &wl_pointer_interface, wl_resource_get_version(r), id);
    wl_resource_set_implementation(pr, &g_ptr_iface, NULL, NULL);
    g_ptr_res = pr;
    maybe_send_focus();
}
static void seat_get_kbd(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    struct wl_resource *kr = wl_resource_create(c, &wl_keyboard_interface, wl_resource_get_version(r), id);
    wl_resource_set_implementation(kr, &g_kbd_iface, NULL, NULL);
    g_kbd_res = kr;
    maybe_send_focus();
}
static void seat_get_touch(struct wl_client *c, struct wl_resource *r, uint32_t id) { (void)c;(void)r;(void)id; }
static void seat_release(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static const struct wl_seat_interface g_seat_iface = {
    .get_pointer = seat_get_ptr, .get_keyboard = seat_get_kbd,
    .get_touch = seat_get_touch, .release = seat_release,
};
static void bind_seat(struct wl_client *c, void *data, uint32_t ver, uint32_t id) {
    (void)data;
    uint32_t v = ver < 5 ? ver : 5;
    struct wl_resource *r = wl_resource_create(c, &wl_seat_interface, v, id);
    wl_resource_set_implementation(r, &g_seat_iface, NULL, NULL);
    wl_seat_send_capabilities(r, WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD);
    if (v >= 2) wl_seat_send_name(r, "seat0");
}

static void bind_output(struct wl_client *c, void *data, uint32_t ver, uint32_t id) {
    (void)data;
    uint32_t v = ver < 2 ? ver : 2;
    struct wl_resource *r = wl_resource_create(c, &wl_output_interface, v, id);
    wl_resource_set_implementation(r, NULL, NULL, NULL);
    wl_output_send_geometry(r, 0, 0, 508, 286, WL_OUTPUT_SUBPIXEL_NONE,
                            "HBOS", "Framebuffer", WL_OUTPUT_TRANSFORM_NORMAL);
    wl_output_send_mode(r, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED,
                        (int32_t)g_fb_w, (int32_t)g_fb_h, 60000);
    if (v >= 2) {
        wl_output_send_scale(r, 1);
        wl_output_send_done(r);
    }
}

static uint32_t g_mods_depressed = 0;

static uint32_t keycode_to_xkb_mod(uint16_t code) {
    switch (code) {
        case KEY_LEFTSHIFT:
        case KEY_RIGHTSHIFT: return 1u << 0; /* Shift */
        case KEY_LEFTCTRL:
        case KEY_RIGHTCTRL:  return 1u << 2; /* Control */
        case KEY_LEFTALT:    return 1u << 3; /* Mod1 */
        case KEY_LEFTMETA:
        case KEY_RIGHTMETA:  return 1u << 6; /* Mod4 */
        default:             return 0;
    }
}

static int on_evdev_kbd(int fd, uint32_t mask, void *data) {
    (void)mask; (void)data;
    struct input_event evs[32];
    ssize_t nbytes;
    while ((nbytes = read(fd, evs, sizeof(evs))) >= (ssize_t)sizeof(evs[0])) {
        size_t count = (size_t)nbytes / sizeof(evs[0]);
        for (size_t i = 0; i < count; i++) {
            const struct input_event *ev = &evs[i];
            if (ev->type == EV_KEY && g_kbd_res) {
                uint32_t mod = keycode_to_xkb_mod(ev->code);
                if (mod) {
                    if (ev->value) g_mods_depressed |= mod;
                    else g_mods_depressed &= ~mod;
                }
                wl_keyboard_send_key(g_kbd_res, g_serial++, now_ms(), ev->code,
                                     ev->value ? WL_KEYBOARD_KEY_STATE_PRESSED
                                              : WL_KEYBOARD_KEY_STATE_RELEASED);
                if (mod) {
                    wl_keyboard_send_modifiers(g_kbd_res, g_serial++,
                                               g_mods_depressed, 0, 0, 0);
                }
            }
        }
    }
    return 0;
}

static int on_evdev_ptr(int fd, uint32_t mask, void *data) {
    (void)mask;
    struct wl_display *dpy = (struct wl_display *)data;
    struct input_event evs[64];
    int moved = 0;
    int position_changed = 0;
    int need_frame = 0;
    int flushed_any = 0;
    ssize_t nbytes;
    while ((nbytes = read(fd, evs, sizeof(evs))) >= (ssize_t)sizeof(evs[0])) {
        size_t count = (size_t)nbytes / sizeof(evs[0]);
        for (size_t i = 0; i < count; i++) {
            const struct input_event *ev = &evs[i];
            if (ev->type == EV_REL) {
                int32_t val = (int32_t)ev->value;
                if (ev->code == REL_X) {
                    g_mx += val;
                    moved = 1;
                    position_changed = 1;
                } else if (ev->code == REL_Y) {
                    g_my += val;
                    moved = 1;
                    position_changed = 1;
                } else if (ev->code == REL_WHEEL && g_ptr_res) {
                    if (wl_resource_get_version(g_ptr_res) >= 5) {
                        wl_pointer_send_axis_source(g_ptr_res, WL_POINTER_AXIS_SOURCE_WHEEL);
                        wl_pointer_send_axis_discrete(g_ptr_res,
                                                      WL_POINTER_AXIS_VERTICAL_SCROLL, -val);
                    }
                    wl_pointer_send_axis(g_ptr_res, now_ms(),
                                         WL_POINTER_AXIS_VERTICAL_SCROLL,
                                         wl_fixed_from_int(-val * 15));
                    need_frame = 1;
                }
                if (g_mx < 0) g_mx = 0;
                if (g_my < 0) g_my = 0;
                if (g_mx >= (int32_t)g_fb_w) g_mx = (int32_t)g_fb_w - 1;
                if (g_my >= (int32_t)g_fb_h) g_my = (int32_t)g_fb_h - 1;
            } else if (ev->type == EV_ABS) {
                if (ev->code == ABS_X) { g_mx = (ev->value * (int32_t)(g_fb_w - 1) + 16383) / 32767; moved = 1; position_changed = 1; }
                else if (ev->code == ABS_Y) { g_my = (ev->value * (int32_t)(g_fb_h - 1) + 16383) / 32767; moved = 1; position_changed = 1; }
            } else if (ev->type == EV_KEY && g_ptr_res) {
                if (moved) {
                    wl_pointer_send_motion(g_ptr_res, now_ms(),
                                           wl_fixed_from_int(g_mx), wl_fixed_from_int(g_my));
                    moved = 0;
                }
                wl_pointer_send_button(g_ptr_res, g_serial++, now_ms(), ev->code,
                                       ev->value ? WL_POINTER_BUTTON_STATE_PRESSED
                                                : WL_POINTER_BUTTON_STATE_RELEASED);
                if (wl_resource_get_version(g_ptr_res) >= 5) {
                    wl_pointer_send_frame(g_ptr_res);
                }
                need_frame = 0;
                flushed_any = 1;
            }
        }
    }
    if (g_ptr_res && (moved || need_frame)) {
        if (moved) {
            wl_pointer_send_motion(g_ptr_res, now_ms(),
                                   wl_fixed_from_int(g_mx), wl_fixed_from_int(g_my));
        }
        if (wl_resource_get_version(g_ptr_res) >= 5) {
            wl_pointer_send_frame(g_ptr_res);
        }
        flushed_any = 1;
    }
    if (flushed_any && dpy) wl_display_flush_clients(dpy);
    if (position_changed) {
        g_cursor_dirty = 1;
        fb_present_cursor();
    }
    return 0;
}

int main(int argc, char **argv) {
    const char *sock_name = (argc > 1) ? argv[1] : "wayland-fb";
    const char *lim_env = getenv("HBOS_FB_EXIT_AFTER_FRAMES");
    if (lim_env && atoi(lim_env) > 0) g_exit_after_frames = atoi(lim_env);

    int fbfd = open("/dev/fb0", O_RDWR | O_CLOEXEC);
    if (fbfd >= 0) {
        struct fb_var_screeninfo v;
        struct fb_fix_screeninfo f;
        if (ioctl(fbfd, FBIOGET_VSCREENINFO, &v) == 0 &&
            ioctl(fbfd, FBIOGET_FSCREENINFO, &f) == 0) {
            g_fb_w = v.xres;
            g_fb_h = v.yres;
            g_fb_pitch = f.line_length;
            g_fb_size = f.smem_len;
            void *p = mmap(NULL, g_fb_size, PROT_READ | PROT_WRITE, MAP_SHARED, fbfd, 0);
            if (p != MAP_FAILED) {
                g_fb = (uint8_t *)p;
                g_shadow_pitch = g_fb_w * 4;
                g_shadow = calloc(g_fb_h, g_shadow_pitch);
                fprintf(stderr, "HBOS_WL_FB_OPEN %ux%u pitch=%u\n", g_fb_w, g_fb_h, g_fb_pitch);
            }
        }
    }

    struct wl_display *dpy = wl_display_create();
    wl_display_init_shm(dpy);
    wl_global_create(dpy, &wl_compositor_interface, 4, NULL, bind_comp);
    wl_global_create(dpy, &xdg_wm_base_interface, 2, NULL, bind_wm);
    wl_global_create(dpy, &wl_seat_interface, 5, NULL, bind_seat);
    wl_global_create(dpy, &wl_output_interface, 2, NULL, bind_output);
    if (wl_display_add_socket(dpy, sock_name) != 0) {
        fprintf(stderr, "HBOS_WL_FB_SOCK_ERR %s\n", sock_name);
        return 1;
    }
    fprintf(stderr, "HBOS_WL_FB_READY socket=%s\n", sock_name);

    struct wl_event_loop *loop = wl_display_get_event_loop(dpy);
    int kfd = open("/dev/input/event0", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    int mfd = open("/dev/input/event1", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (kfd >= 0) wl_event_loop_add_fd(loop, kfd, WL_EVENT_READABLE, on_evdev_kbd, NULL);
    if (mfd >= 0) wl_event_loop_add_fd(loop, mfd, WL_EVENT_READABLE, on_evdev_ptr, dpy);

    pid_t child = -1;
    if (argc > 2) {
        child = fork();
        if (child == 0) {
            setenv("WAYLAND_DISPLAY", sock_name, 1);
            execvp(argv[2], &argv[2]);
            perror("execvp");
            _exit(127);
        }
    }

    while (1) {
        if (kfd >= 0) on_evdev_kbd(kfd, 0, NULL);
        if (mfd >= 0) on_evdev_ptr(mfd, 0, dpy);
        wl_display_flush_clients(dpy);
        wl_event_loop_dispatch(loop, 1);
        if (kfd >= 0) on_evdev_kbd(kfd, 0, NULL);
        if (mfd >= 0) on_evdev_ptr(mfd, 0, dpy);
        wl_display_flush_clients(dpy);
        int st = 0;
        if (child > 0 && waitpid(-1, &st, WNOHANG) > 0) {
            fprintf(stderr, "HBOS_WL_FB_CHILD_EXITED st=%d\n", st);
            break;
        }
        if (g_exit_after_frames > 0 && g_frame_count >= g_exit_after_frames) {
            fprintf(stderr, "HBOS_WL_FB_VERIFIED frames=%d\n", g_frame_count);
            break;
        }
    }
    wl_display_destroy(dpy);
    return 0;
}
