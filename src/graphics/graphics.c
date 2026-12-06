#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define FLANTERM_IN_FLANTERM
#include "flanterm.h"
#include "fb.h"
#include "fb_private.h"

#include "graphics.h"
#include "font_cjk.h"
#include "string.h"

static struct flanterm_context *g_term = NULL;
static bool g_initialized = false;

// ============================================================
// TUI back-buffer — fixes visible tearing on real-time displays
// ============================================================
// Both flanterm's own glyph/scroll rendering (fb.c, via ctx->framebuffer)
// and our CJK overlay (cjk_render_at_cursor below, via fb_put_pixel) draw
// character-by-character straight onto the live framebuffer with no
// atomic "present" step. A real-time display (SDL/GTK window, a physical
// monitor) can sample VRAM mid-draw — background erased but glyph not
// yet painted, or half a multi-pixel glyph painted — showing a torn/
// incomplete character. A `screendump`-style full-VRAM snapshot never
// catches this because it always reads a fully-settled frame, which is
// why this class of bug is invisible to headless testing.
//
// Fix: point flanterm (and fb_put_pixel/fb_fill_rect) at an off-screen
// back-buffer instead of the real framebuffer, then blit the whole
// back-buffer to the real framebuffer in one shot (console_present)
// after each logical console operation completes. fb_get_info() keeps
// returning the REAL hardware target unchanged, so the GUI compositor
// (which does its own independent double-buffering via g_gui_surface)
// is unaffected.
//
// graphics_init() runs before pmm_init() (see kernel.c), so the back
// buffer can't be allocated dynamically — it's a static BSS array sized
// for the largest resolution GRUB is configured to offer (1920x1080).
#define TUI_BACKBUF_MAX_W 1920
#define TUI_BACKBUF_MAX_H 1080
static uint32_t g_back_buffer[TUI_BACKBUF_MAX_W * TUI_BACKBUF_MAX_H];
static bool     g_backbuf_active = false;
static uint32_t *g_real_fb = NULL;
static uint64_t g_real_fb_pitch = 0;
static uint64_t g_real_fb_width = 0, g_real_fb_height = 0;
/* PgUp 历史预览期间，实时输出继续写离屏缓冲，但不得覆盖物理屏幕预览。 */
static bool sb_active = false;
static bool g_fb_suppressed = false;

/* 64 位成对复制 framebuffer 像素。源/目标同为 8 字节对齐关系时使用
 * movq；否则安全回退到 32 位。真实 framebuffer 写入保持 volatile。 */
static inline void console_blit_pixels(const volatile uint32_t *src,
                                       volatile uint32_t *dst,
                                       uint64_t pixels) {
    if ((((uintptr_t)src ^ (uintptr_t)dst) & 7u) == 0) {
        if (((uintptr_t)dst & 7u) && pixels) {
            *dst++ = *src++;
            pixels--;
        }
        const volatile uint64_t *src64 = (const volatile uint64_t *)src;
        volatile uint64_t *dst64 = (volatile uint64_t *)dst;
        while (pixels >= 2) {
            *dst64++ = *src64++;
            pixels -= 2;
        }
        src = (const volatile uint32_t *)src64;
        dst = (volatile uint32_t *)dst64;
    }
    while (pixels--) *dst++ = *src++;
}

// Blit the back-buffer to the real hardware framebuffer in one pass.
// Cheap no-op when the back-buffer isn't in use (VGA fallback, or a
// resolution too large for the static buffer). Exposed (not static) so
// gui.c's rare no-g_gui_surface fallback path — which draws straight
// through fb_put_pixel/fb_fill_rect, now redirected at the back-buffer
// too — can flush itself to the screen; see draw_gui_frame().
void console_present(void) {
    if (!g_backbuf_active || !g_term || sb_active || g_fb_suppressed) return;
    struct flanterm_fb_context *fc = (struct flanterm_fb_context *)g_term;
    uint64_t w = fc->width, h = fc->height;
    uint64_t src_pitch_px = fc->pitch / 4;
    uint64_t dst_pitch_px = g_real_fb_pitch / 4;
    for (uint64_t y = 0; y < h; y++) {
        const volatile uint32_t *src = fc->framebuffer + y * src_pitch_px;
        volatile uint32_t *dst = g_real_fb + y * dst_pitch_px;
        console_blit_pixels(src, dst, w);
    }
}

// Blit just the pixel scanlines covering text rows [row0, row0+row_count)
// instead of the whole screen. A single character write only ever touches
// its own text row (plus one more if it wrapped/newlined to the next row);
// scrolling the whole grid is a separate, detectable event (see
// g_flanterm_scroll_gen) that still goes through the full console_present().
// This turns the common "type one character" case from an O(screen) blit
// into an O(one glyph row) blit — the full blit was the actual cause of
// visibly laggy character echo in the shell.
extern uint64_t g_flanterm_scroll_gen;

static void console_present_rows(uint64_t row0, uint64_t row_count) {
    if (!g_backbuf_active || !g_term || sb_active || g_fb_suppressed) return;
    struct flanterm_fb_context *fc = (struct flanterm_fb_context *)g_term;
    uint64_t y0 = fc->offset_y + row0 * fc->glyph_height;
    uint64_t y1 = y0 + row_count * fc->glyph_height;
    if (y0 >= fc->height) return;
    if (y1 > fc->height) y1 = fc->height;
    uint64_t w = fc->width;
    uint64_t src_pitch_px = fc->pitch / 4;
    uint64_t dst_pitch_px = g_real_fb_pitch / 4;
    for (uint64_t y = y0; y < y1; y++) {
        const volatile uint32_t *src = fc->framebuffer + y * src_pitch_px;
        volatile uint32_t *dst = g_real_fb + y * dst_pitch_px;
        console_blit_pixels(src, dst, w);
    }
}

/* 只提交一行中的字符单元范围。交互输入时通常仅覆盖“旧光标、字符、新光标”
 * 2~3 个单元，比复制整条像素扫描行更便宜。 */
static void console_present_cells(uint64_t row, uint64_t cell0, uint64_t cell1) {
    if (!g_backbuf_active || !g_term || sb_active || g_fb_suppressed ||
        row >= g_term->rows) return;
    struct flanterm_fb_context *fc = (struct flanterm_fb_context *)g_term;
    if (cell0 > cell1) {
        uint64_t tmp = cell0; cell0 = cell1; cell1 = tmp;
    }
    if (cell0 >= g_term->cols) cell0 = g_term->cols - 1;
    if (cell1 >= g_term->cols) cell1 = g_term->cols - 1;

    uint64_t x0 = fc->offset_x + cell0 * fc->glyph_width;
    uint64_t x1 = fc->offset_x + (cell1 + 1) * fc->glyph_width;
    uint64_t y0 = fc->offset_y + row * fc->glyph_height;
    uint64_t y1 = y0 + fc->glyph_height;
    if (x0 >= fc->width || y0 >= fc->height) return;
    if (x1 > fc->width) x1 = fc->width;
    if (y1 > fc->height) y1 = fc->height;

    uint64_t src_pitch_px = fc->pitch / 4;
    uint64_t dst_pitch_px = g_real_fb_pitch / 4;
    for (uint64_t y = y0; y < y1; y++) {
        const volatile uint32_t *src =
            fc->framebuffer + y * src_pitch_px + x0;
        volatile uint32_t *dst = g_real_fb + y * dst_pitch_px + x0;
        console_blit_pixels(src, dst, x1 - x0);
    }
}

// Present after a single-character write: copy only the cursor path unless a
// scroll happened, in which case every row may have moved.
static void console_present_after_char(uint64_t old_cx, uint64_t old_cy,
                                       uint64_t new_cx, uint64_t new_cy,
                                       uint64_t old_scroll_gen) {
    if (!g_backbuf_active || !g_term) return;
    if (g_flanterm_scroll_gen != old_scroll_gen) { console_present(); return; }
    if (old_cy == new_cy) {
        console_present_cells(old_cy, old_cx, new_cx);
        return;
    }
    if (new_cy > old_cy) {
        console_present_cells(old_cy, old_cx, g_term->cols - 1);
        if (new_cy > old_cy + 1)
            console_present_rows(old_cy + 1, new_cy - old_cy - 1);
        console_present_cells(new_cy, 0, new_cx);
        return;
    }
    /* ANSI cursor-up/reposition: the operation may have touched any row
     * between the two cursor locations, so copy that compact row range. */
    console_present_rows(new_cy, old_cy - new_cy + 1);
}

// When set, console output is captured here instead of going to the terminal.
static void (*g_console_sink)(char) = NULL;
void console_set_sink(void (*fn)(char)) { g_console_sink = fn; }
bool console_has_sink(void) { return g_console_sink != NULL; }
void console_set_fb_suppressed(bool suppressed) { g_fb_suppressed = suppressed; }

#define VGA_MEM     ((volatile uint16_t *)0xB8000)
#define VGA_WIDTH   80
#define VGA_HEIGHT  25
static int vga_cursor = 0;
static uint8_t vga_color = 0x0F;
static bool use_vga_fallback = false;
static bool vga_defer_cursor = false;

static inline void outb(uint16_t port, uint8_t val) {
    __asm__ volatile ("outb %0, %1" : : "a"(val), "Nd"(port));
}
static inline uint8_t inb(uint16_t port) {
    uint8_t ret;
    __asm__ volatile ("inb %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}

static void serial_mirror_char(char c) {
    if (c == '\n') serial_mirror_char('\r');
    int wait = 100000;
    while (!(inb(0x3F8 + 5) & 0x20) && --wait);
    if (wait > 0) outb(0x3F8, (uint8_t)c);
}

struct mb2_tag { uint32_t type, size; };
struct mb2_tag_framebuffer {
    uint32_t type, size;
    uint64_t framebuffer_addr;
    uint32_t framebuffer_pitch, framebuffer_width, framebuffer_height;
    uint8_t framebuffer_bpp, framebuffer_type, reserved;
};

static void *mb2_find_tag(void *mbi, uint32_t type) {
    uint32_t total = *(uint32_t *)mbi;
    uintptr_t addr = (uintptr_t)mbi + 8;
    while (addr < (uintptr_t)mbi + total) {
        struct mb2_tag *tag = (struct mb2_tag *)addr;
        if (tag->type == 0) break;
        if (tag->type == type) return tag;
        addr += tag->size;
        if (addr & 7) addr = (addr + 7) & ~7;
    }
    return NULL;
}

/* ANSI SGR→VGA color mapping */
static const uint8_t a2v[8] = {0, 4, 2, 6, 1, 5, 3, 7};

/* State for char-by-char ANSI escape parsing */
static int ap[8];   /* params */
static int apc;     /* param count */
static int apv;     /* current value being accumulated */

static void apply_sgr(void) {
    int bold = 0;
    uint8_t fg = 7, bg = 0;
    for (int i = 0; i < apc; i++) {
        int p = ap[i];
        if (p == 0)      { fg = 7; bg = 0; bold = 0; }
        else if (p == 1) { bold = 1; }
        else if (p>=30 && p<=37) fg = a2v[p-30];
        else if (p>=40 && p<=47) bg = a2v[p-40];
        else if (p>=90 && p<=97) fg = a2v[p-90] + 8;
        else if (p>=100 && p<=107) bg = a2v[p-100] + 8;
    }
    if (bold && fg < 8) fg += 8;
    vga_color = (bg << 4) | (fg & 0x0F);
}

static void vga_scroll(void) {
    for (int i = 0; i < (VGA_HEIGHT-1)*VGA_WIDTH; i++) VGA_MEM[i] = VGA_MEM[i+VGA_WIDTH];
    for (int i = (VGA_HEIGHT-1)*VGA_WIDTH; i < VGA_HEIGHT*VGA_WIDTH; i++) VGA_MEM[i] = (vga_color<<8)|' ';
    vga_cursor -= VGA_WIDTH;
}

static void vga_update_cursor(void) {
    outb(0x3D4, 14); outb(0x3D5, (uint8_t)(vga_cursor >> 8));
    outb(0x3D4, 15); outb(0x3D5, (uint8_t)(vga_cursor & 0xFF));
}

/* ANSI escape state: 0=idle, 1=ESC, 2=ESC[ */
static int st = 0;

static void vga_putc_fallback(char c) {
    if (st == 1) {
        if (c == '[') { st = 2; apc = 0; apv = -1; return; }
        st = 0;
    }
    if (st == 2) {
        if (c >= '0' && c <= '9') {
            if (apv < 0) apv = 0;
            apv = apv * 10 + (c - '0');
            return;
        }
        if (c == ';') {
            if (apc < 8) ap[apc++] = (apv < 0 ? 0 : apv);
            apv = -1;
            return;
        }
        /* final char */
        if (apv >= 0 && apc < 8) ap[apc++] = apv;
        apv = -1;
        st = 0;
        if (c == 'm') apply_sgr();
        return;
    }
    if (c == '\x1b') { st = 1; return; }
    if ((uint8_t)c >= 0x80) return; /* Cannot display CJK in VGA text mode */

    if (c == '\n') { vga_cursor = (vga_cursor/VGA_WIDTH+1)*VGA_WIDTH; }
    else if (c == '\r') { vga_cursor = (vga_cursor/VGA_WIDTH)*VGA_WIDTH; }
    else if (c == '\b') { if (vga_cursor>0) { vga_cursor--; VGA_MEM[vga_cursor]=(vga_color<<8)|' '; } }
    else { VGA_MEM[vga_cursor] = (vga_color<<8)|(uint8_t)c; vga_cursor++; }
    if (vga_cursor >= VGA_WIDTH*VGA_HEIGHT) vga_scroll();
    if (!vga_defer_cursor) vga_update_cursor();
}

static void vga_write_fallback(const char *str, uint64_t len) {
    bool was_deferred = vga_defer_cursor;
    vga_defer_cursor = true;
    for (uint64_t i = 0; i < len; i++) vga_putc_fallback(str[i]);
    vga_defer_cursor = was_deferred;
    if (!vga_defer_cursor) vga_update_cursor();
}

static void vga_clear_fallback(void) {
    for (int i = 0; i < VGA_WIDTH*VGA_HEIGHT; i++) VGA_MEM[i] = (vga_color<<8)|' ';
    vga_cursor = 0;
    vga_update_cursor();
}

// ============================================================
// CJK rendering state (for UTF-8 accumulation in console_putchar)
// ============================================================
static utf8_state_t g_u8st;
static bool g_u8_init = false;

// Render a CJK glyph at flanterm's current cursor position.
//
// This approach completely bypasses the flanterm queue system to
// avoid the "symbols and Chinese go haywire" bug.
//
// ROOT CAUSE (why raw_putchar+flush doesn't work for consecutive CJK):
//   raw_putchar(' ') × 2 advances cursor_x by 2.  Then flanterm_flush
//   compares old_cursor vs cursor → if different, it redraws grid[]
//   at old_cursor.  When CJK characters run consecutively, the first
//   CJK's flush sets old_cursor=(cx+2,cy).  The second CJK calls
//   raw_putchar(' ') × 2 moving cursor to (cx+4,cy), THEN flush sees
//   old_cursor=(cx+2,cy) ≠ cursor=(cx+4,cy) and redraws grid[cy*cols+cx+2]
//   (a space) at pixel position (cx+2) — which is the RIGHT HALF of
//   the first CJK glyph.  The first CJK's right half is overwritten
//   by a space.  Repeating this for every consecutive CJK character
//   fragments all glyphs → "symbols flying everywhere".
//
// SOLUTION:
//   1. Write spaces into fc->grid[] ONLY (no fc->map[] writes —
//      map entries are harmless stales that flush will handle).
//   2. Fill background pixels of both CJK cells (erases old ASCII).
//   3. Paint CJK 16×16 glyph pixels (upscaled).
//   4. Advance fc->cursor_x and fc->old_cursor_x by 2.
//   5. NO raw_putchar calls, NO flanterm_flush calls.
//      This eliminates the old_cursor redraw entirely.
//
// Sync flanterm's old_cursor to current cursor so the next
// flanterm_flush won't redraw a stale grid cell on the framebuffer.
// This must be called BEFORE every flanterm_flush, especially after
// CJK rendering where the cursor has advanced past the CJK glyphs.
static inline void cjk_sync_old_cursor(struct flanterm_fb_context *fc) {
    fc->old_cursor_x = fc->cursor_x;
    fc->old_cursor_y = fc->cursor_y;
}

/**
 * @brief 在终端帧缓冲上画一条水平像素段（右侧/下方越界自动裁剪）。
 *
 * 为什么需要它：fb_put_pixel() 每个像素都要重做一遍「取 fc → 两次边界比较 →
 * y*(pitch/4)+x 乘法寻址」。一个 CJK 字形在 2×3 缩放时要调 16×16×6 ≈ 1500 次，
 * 而这些参数在整个字形内根本不变。这里一次裁剪、一次寻址，然后沿行顺序写，
 * 把一个字形的花费从上千次函数调用降到几十次。
 *
 * 目标（back buffer）不是 MMIO——console_present() 才做真正上屏，因此顺序
 * 写整行是安全的。
 *
 * @param fc    flanterm 帧缓冲上下文
 * @param x     起点列（可越界，越界则不画）
 * @param y     行
 * @param n     像素个数（越过右边界部分被裁掉）
 * @param color 0xRRGGBB 颜色
 */
static inline void cjk_hline(struct flanterm_fb_context *fc, uint64_t x, uint64_t y,
                             uint64_t n, uint32_t color) {
    if (n == 0 || y >= fc->height || x >= fc->width) return;
    uint64_t avail = fc->width - x;                 /* 裁剪：不越过右边界 */
    if (n > avail) n = avail;
    volatile uint32_t *p = &fc->framebuffer[y * (fc->pitch / 4) + x];
    while (n--) *p++ = color;
}

/* wide: 1 = 占两列（CJK 全角）；0 = 占一列（Box Drawing / Block Elements 等
 * 歧义宽度字符 —— neofetch/htop 之类的 TUI 都按单列排版它们）。 */
static void cjk_render_at_cursor(uint32_t codepoint, int wide) {
    if (!g_term) return;

    struct flanterm_fb_context *fc = (struct flanterm_fb_context *)g_term;

    uint64_t cursor_x = fc->cursor_x;
    uint64_t cursor_y = fc->cursor_y;
    uint64_t scale_x  = fc->font_scale_x;
    uint64_t scale_y  = fc->font_scale_y;
    uint64_t cols     = g_term->cols;
    uint64_t rows     = g_term->rows;

    // ---- edge wrap ----
    if (cursor_x >= cols - (wide ? 1 : 0)) {
        cursor_x = 0;
        cursor_y++;
        if (cursor_y >= rows) {
            cursor_y = rows - 1;
            if (g_term->scroll) g_term->scroll(g_term);
        }
    }

    // ---- effective colours ----
    uint32_t fg = fc->text_fg;
    if (fg == 0xffffffff) fg = fc->default_fg;
    uint32_t bg = fc->text_bg;
    if (bg == 0xffffffff) bg = fc->default_bg;

    // ---- pixel origin ----
    uint64_t px = fc->offset_x + cursor_x * fc->glyph_width;
    uint64_t py = fc->offset_y + cursor_y * fc->glyph_height;
    uint64_t cell_w = fc->glyph_width;
    uint64_t cell_h = fc->glyph_height;

    // ---- background fill: erase old pixels ----
    // 逐行成段写（见 cjk_hline）：一个 16×32 的字形单元格原来是 1024 次
    // fb_put_pixel，现在是 32 次行填充。裁剪语义与逐像素时完全一致。
    for (uint64_t rr = 0; rr < cell_h; rr++)
        cjk_hline(fc, px, py + rr, cell_w * (wide ? 2 : 1), bg);

    // ---- paint CJK 16×16 glyph pixels (upscaled) ----
    // 字形位图是 16×16 单色点阵，每个置位点要放大成 scale_x × scale_y 的实心块。
    // 这里把同一行内连续的置位列合并成一条水平段，再按放大高度重复该行——
    // 输出像素与「逐点 fb_put_pixel」逐位相同，但调用次数按游程长度成倍减少。
    const uint8_t *glyph = cjk_font_lookup(codepoint);
    if (glyph) {
        for (int row = 0; row < CJK_GLYPH_SIZE; row++) {
            uint8_t byte0 = glyph[row * 2];
            uint8_t byte1 = glyph[row * 2 + 1];
            uint16_t line16 = ((uint16_t)byte0 << 8) | byte1;
            if (line16 == 0) continue;              /* 整行空白：整行跳过 */
            uint64_t row_y = py + (uint64_t)row * scale_y;
            int col = 0;
            while (col < 16) {
                if (!(line16 & (0x8000 >> col))) { col++; continue; }
                int run = 1;                        /* 合并连续置位列 */
                while (col + run < 16 && (line16 & (0x8000 >> (col + run)))) run++;
                uint64_t run_x = px + (uint64_t)col * scale_x;
                uint64_t run_w = (uint64_t)run * scale_x;
                for (uint64_t sy = 0; sy < scale_y; sy++)
                    cjk_hline(fc, run_x, row_y + sy, run_w, fg);
                col += run;
            }
        }
    }

    // ---- write codepoint into grid[] for the cell(s) ----
    // Storing the actual codepoint (>= 0x100) lets plot_char guard
    // against font_bool out-of-bounds and preserves CJK pixels
    // during terminal scroll via framebuffer-level pixel scroll.
    struct flanterm_fb_char empty;
    empty.c = codepoint;
    empty.fg = fg;
    empty.bg = 0xffffffff;
    uint64_t i0 = cursor_y * cols + cursor_x;
    uint64_t i1 = cursor_y * cols + cursor_x + 1;
    if (i0 < cols * rows) fc->grid[i0] = empty;
    if (wide && i1 < cols * rows) fc->grid[i1] = empty;

    // ---- advance cursor ----
    fc->cursor_x = cursor_x + (wide ? 2 : 1);
    if (fc->cursor_x >= cols) {
        fc->cursor_x -= cols;
        fc->cursor_y = cursor_y + 1;
        if (fc->cursor_y >= rows) {
            fc->cursor_y = rows - 1;
            if (g_term->scroll) g_term->scroll(g_term);
        }
    }

    // ---- sync old_cursor AND zap queue ----
    fc->old_cursor_x = fc->cursor_x;
    fc->old_cursor_y = fc->cursor_y;
    // Clear any stale map entries at our cell positions
    if (i0 < cols * rows) fc->map[i0] = NULL;
    if (wide && i1 < cols * rows) fc->map[i1] = NULL;
    // Force queue_i to 0 — discards any orphaned slots.
    // This is SAFE because:
    //   - grid[] is already up-to-date (we wrote spaces above)
    //   - framebuffer pixels are already correct (we painted above)
    //   - no flanterm_flush will be called until the next ASCII char
    //   - the next flanterm_putchar + flush will start queue_i fresh
    fc->queue_i = 0;
}
// ============================================================
// Scrollback buffer for PgUp/PgDn — simple line-based approach
// ============================================================

#define SCROLLBACK_LINES 512
#define MAX_LINE_LEN     256
#define SCROLLBACK_GRID_CELLS 32768

static char  scrollback[SCROLLBACK_LINES][MAX_LINE_LEN];
static int   sb_head   = 0;    // next write position (circular)
static int   sb_count  = 0;    // total saved lines
static int   sb_offset = 0;    // offset from bottom (0 = live view)
static int   sb_no_capture = 0; // disable capture during scrollback redraw

// Line accumulator for console_putchar capture
static char  sb_line_buf[MAX_LINE_LEN];
static int   sb_line_pos = 0;
static int   sb_escape_state = 0; /* 0=文本，1=ESC，2=CSI */
static struct flanterm_fb_char sb_grid_snapshot[SCROLLBACK_GRID_CELLS];

// Call this from console_putchar to capture output
static void sb_capture_char(char c) {
    if (sb_no_capture) return;
    if (sb_escape_state == 1) {
        sb_escape_state = (c == '[') ? 2 : 0;
        return;
    }
    if (sb_escape_state == 2) {
        if ((uint8_t)c >= 0x40 && (uint8_t)c <= 0x7e)
            sb_escape_state = 0;
        return;
    }
    if (c == '\x1b') {
        sb_escape_state = 1;
        return;
    }
    if (c == '\n' || c == '\r') {
        sb_line_buf[sb_line_pos] = '\0';
        if (sb_line_pos > 0) {
            // Save to ring buffer
            int len = sb_line_pos;
            if (len >= MAX_LINE_LEN) len = MAX_LINE_LEN - 1;
            for (int i = 0; i <= len; i++)
                scrollback[sb_head][i] = sb_line_buf[i];
            sb_head = (sb_head + 1) % SCROLLBACK_LINES;
            if (sb_count < SCROLLBACK_LINES) sb_count++;
        }
        sb_line_pos = 0;
    } else if (c == '\b') {
        if (sb_line_pos > 0) sb_line_pos--;
    } else if ((uint8_t)c >= 0x20 && c != 0x7f &&
               sb_line_pos < MAX_LINE_LEN - 1) {
        sb_line_buf[sb_line_pos++] = c;
    }
}

// Redraw screen from scrollback using flanterm's own rendering
static int sb_redraw(void) {
    if (!g_term || !g_backbuf_active || !g_real_fb) return 0;
    struct flanterm_fb_context *fc = (struct flanterm_fb_context *)g_term;
    uint64_t rows = g_term->rows;
    uint64_t cells = g_term->rows * g_term->cols;
    if (cells > SCROLLBACK_GRID_CELLS) return 0;

    /*
     * 滚屏预览只画到真实 framebuffer。离屏 framebuffer 与 grid 在预览
     * 结束前保持实时画面，PgDn/任意编辑键恢复时只需一次 present，不会像
     * 旧实现那样先 CSI clear 掉 grid，再“刷新”出一张空屏。
     */
    memcpy(sb_grid_snapshot, fc->grid,
           (size_t)cells * sizeof(sb_grid_snapshot[0]));
    struct flanterm_context saved_term = *g_term;
    volatile uint32_t *saved_fb = fc->framebuffer;
    uint64_t saved_pitch = fc->pitch;
    uint32_t saved_fg = fc->text_fg, saved_bg = fc->text_bg;
    bool saved_backbuf = g_backbuf_active;

    sb_no_capture = 1;
    g_backbuf_active = false;
    fc->framebuffer = g_real_fb;
    fc->pitch = g_real_fb_pitch;
    flanterm_write(g_term, "\033[2J\033[H", 8);
    flanterm_flush(g_term);

    for (uint64_t r = 0; r < rows; r++) {
        int line_idx = sb_count - sb_offset - (int)(rows - 1 - r);
        if (line_idx < 0 || line_idx >= sb_count) {
            console_putchar('\n');
        } else {
            int idx = (sb_head - sb_count + line_idx + SCROLLBACK_LINES) % SCROLLBACK_LINES;
            for (int i = 0; scrollback[idx][i]; i++)
                console_putchar(scrollback[idx][i]);
            console_putchar('\n');
        }
    }

    flanterm_flush(g_term);
    memcpy(fc->grid, sb_grid_snapshot,
           (size_t)cells * sizeof(sb_grid_snapshot[0]));
    if (fc->map) memset(fc->map, 0, fc->map_size);
    fc->queue_i = 0;
    fc->framebuffer = saved_fb;
    fc->pitch = saved_pitch;
    fc->text_fg = saved_fg;
    fc->text_bg = saved_bg;
    *g_term = saved_term;
    g_backbuf_active = saved_backbuf;
    sb_no_capture = 0;
    return 1;
}

void console_scroll_up(int lines) {
    if (!g_term || !g_backbuf_active || sb_count == 0 || lines <= 0) return;
    sb_active = true;
    sb_offset += lines;
    if (sb_offset > sb_count) sb_offset = sb_count;
    if (!sb_redraw()) {
        sb_offset = 0;
        sb_active = false;
        console_present();
    }
}

void console_scroll_down(int lines) {
    if (!g_term) return;
    sb_offset -= lines;
    if (sb_offset <= 0) {
        sb_offset = 0;
        sb_active = false;
        /* 离屏实时画面从未被预览改写。 */
        console_present();
        return;
    }
    if (!sb_redraw()) {
        sb_offset = 0;
        sb_active = false;
        console_present();
    }
}

bool console_is_scrolled(void) { return sb_active; }

void console_scroll_reset(void) {
    if (!g_term || !sb_active) return;
    sb_offset = 0;
    sb_active = false;
    console_present();
}

// ============================================================
// graphics_init — initialize framebuffer or VGA fallback
// ============================================================

int graphics_init(void *mbi) {
    struct mb2_tag_framebuffer *fb = (struct mb2_tag_framebuffer *)mb2_find_tag(mbi, 8);
    /* Page tables map 0-4GB, so any framebuffer address is accessible */
    if (fb && fb->framebuffer_addr && fb->framebuffer_bpp == 32) {
        uint32_t ansi[8] = {0x000000,0xaa0000,0x00aa00,0xaa5500,0x0000aa,0xaa00aa,0x00aaaa,0xaaaaaa};
        uint32_t bright[8] = {0x555555,0xff5555,0x55ff55,0xffff55,0x5555ff,0xff55ff,0x55ffff,0xffffff};

        g_real_fb        = (uint32_t*)(uintptr_t)fb->framebuffer_addr;
        g_real_fb_pitch  = fb->framebuffer_pitch;
        g_real_fb_width  = fb->framebuffer_width;
        g_real_fb_height = fb->framebuffer_height;

        uint32_t *term_target = g_real_fb;
        uint64_t term_pitch = fb->framebuffer_pitch;
        if (fb->framebuffer_width <= TUI_BACKBUF_MAX_W &&
            fb->framebuffer_height <= TUI_BACKBUF_MAX_H) {
            term_target = g_back_buffer;
            term_pitch = fb->framebuffer_width * 4;
            g_backbuf_active = true;
        }

        g_term = flanterm_fb_init(NULL, NULL,
            term_target,
            fb->framebuffer_width, fb->framebuffer_height, term_pitch,
            8,16, 8,8, 8,0, NULL, ansi, bright,
            NULL,NULL, NULL,NULL, NULL, 0,0,0, 0,0, 16, 256);
        if (g_term) {
            g_initialized = true;
            use_vga_fallback = false;
            cjk_font_init();
            return 0;
        }
        g_backbuf_active = false;
    }
    use_vga_fallback = true;
    g_initialized = true;
    vga_clear_fallback();
    return -1;
}

// ============================================================
// Console output functions
// ============================================================

/* 控制台是全局单实例：flanterm 的 grid/cursor 状态和 COM1 都不允许两个核
 * 同时写。SMP 下这里真出过两类事故，所以锁做了四处加固：
 *
 *  1. 持有者标记 = "核号 + 1"，**核号查不到时记 0**（0 永不匹配持有者）。
 *     旧实现直接把 smp_cpu_index() 的 0 兜底当 BSP，于是任一"未注册"的 AP
 *     都会误判成同核重入、跳过加锁直接输出 —— 这就是串口里
 *     `[IDLE-WAKE] cpuXBLPOK` 这种半行粘连的来源。
 *  2. 重入深度按核独立存数组，不再是一个全局计数。旧实现下 A 核重入期间
 *     B 核会读到 depth>1，从而在自己的 release 里提前不释放锁。
 *  3. 自旋有上限：超限后放弃等待、直接输出。宁可日志乱一点，也不能让
 *     一个核攥着锁把整机拖死（实测崩溃后 3 个核全卡在 console 自旋里）。
 *  4. panic 之后由崩溃核独占控制台，其余核在下次输出时直接静默停机，
 *     保证 panic 现场能完整落到串口上。
 */
#define CONSOLE_MAX_CPUS 16
/* 约 2000 万次 pause：正常持锁方只是写几行字，远超这个量级说明对方已经
 * 死了或者被永久阻塞，继续等只会让整机停摆。 */
#define CONSOLE_SPIN_LIMIT 20000000U

static volatile uint32_t g_console_lock;
static volatile int32_t g_console_owner = -1;   /* -1 = 无人持有 */
static volatile uint32_t g_console_depth[CONSOLE_MAX_CPUS + 1];
static volatile int32_t g_console_panic_owner = -1;
static volatile int g_console_panicked;

/** 本核在 console 里的身份标记；0 表示"核号未知"，永不匹配持有者。 */
static int console_cpu_tag(void) {
    extern int smp_cpu_index_exact(void);
    int c = smp_cpu_index_exact();
    if (c < 0 || c >= CONSOLE_MAX_CPUS) return 0;
    return c + 1;
}

/**
 * @brief 崩溃核接管控制台
 *
 * panic 现场最怕"输出写到一半就没下文"：故障核攥着锁去 hlt，别的核全卡在
 * 自旋里，串口上只剩半行字。所以这里强制夺锁，并把其它核标记为静默。
 */
void console_panic_begin(void) {
    int me = console_cpu_tag();
    g_console_panic_owner = me;
    g_console_lock = 1U;
    g_console_owner = me;
    if (me > 0) g_console_depth[me] = 1;
    __sync_synchronize();
    g_console_panicked = 1;
}

/** 本核是否应当放弃控制台输出（panic 之后只有崩溃核还能写）。 */
static int console_output_suppressed(void) {
    if (!g_console_panicked) return 0;
    return console_cpu_tag() != g_console_panic_owner;
}

/** 非崩溃核在 panic 之后彻底停住：继续跑只会继续破坏内核状态。 */
static void console_halt_forever(void) {
    __asm__ volatile("cli" ::: "memory");
    for (;;) __asm__ volatile("hlt");
}

static uint64_t console_lock_acquire(void) {
    uint64_t flags;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
    int me = console_cpu_tag();
    if (me && g_console_owner == me) {
        g_console_depth[me]++;
        return flags;
    }
    extern void smp_tlb_poll(void);
    uint32_t spins = 0;
    while (__sync_lock_test_and_set(&g_console_lock, 1U)) {
        if (++spins > CONSOLE_SPIN_LIMIT) break;   /* 降级：不再等，直接写 */
        smp_tlb_poll();
        __asm__ volatile("pause");
    }
    g_console_owner = me;
    if (me > 0) g_console_depth[me] = 1;
    return flags;
}

static void console_lock_release(uint64_t flags) {
    int me = g_console_owner;
    if (me > 0 && g_console_depth[me] > 1) {
        g_console_depth[me]--;
        if (flags & 0x200) __asm__ volatile("sti" ::: "memory");
        return;
    }
    if (me > 0) g_console_depth[me] = 0;
    g_console_owner = -1;
    __sync_lock_release(&g_console_lock);
    if (flags & 0x200) __asm__ volatile("sti" ::: "memory");
}

static void console_putchar_unlocked(char c) {
    if (!g_initialized) return;
    if (g_console_sink) { g_console_sink(c); return; }
    if (!sb_no_capture) serial_mirror_char(c);

    if (g_term) {
        // Framebuffer mode: UTF-8 decoding with CJK rendering
        if (!g_u8_init) {
            utf8_init(&g_u8st);
            g_u8_init = true;
        }

        sb_capture_char(c);
        uint32_t codepoint;
        int result = utf8_feed(&g_u8st, (uint8_t)c, &codepoint);

        if (result == -1) return;          // incomplete sequence
        if (result == 0) {                 // invalid byte
            utf8_init(&g_u8st);
            return;
        }

        struct flanterm_fb_context *fc = (struct flanterm_fb_context *)g_term;
        uint64_t old_cx = fc->cursor_x, old_cy = fc->cursor_y;
        uint64_t old_scroll_gen = g_flanterm_scroll_gen;

        // Complete codepoint
        if (codepoint < 0x80) {
            // ASCII — pass directly to flanterm (1 column)
            flanterm_putchar(g_term, (uint8_t)codepoint);
            flanterm_flush(g_term);
        } else {
            // Box Drawing (U+2500-U+257F) and Block Elements (U+2580-U+259F)
            // are single-column "ambiguous width" chars — TUI layouts such as
            // neofetch assume 1 column per glyph. Everything else non-ASCII
            // (CJK etc.) advances by 2 columns as before.
            int narrow = (codepoint >= 0x2500 && codepoint <= 0x259F);
            cjk_render_at_cursor(codepoint, !narrow);
        }
        console_present_after_char(old_cx, old_cy, fc->cursor_x,
                                   fc->cursor_y, old_scroll_gen);
    } else {
        // VGA text mode fallback
        vga_putc_fallback(c);
    }
}

void console_write(const char *str, uint64_t len) {
    if (!g_initialized || !str) return;
    if (console_output_suppressed()) console_halt_forever();
    uint64_t flags = console_lock_acquire();
    if (g_console_sink) {
        for (uint64_t i = 0; i < len; i++) g_console_sink(str[i]);
        console_lock_release(flags);
        return;
    }
    if (g_term) {
        // Fast path: pure ASCII
        int has_high = 0;
        int has_escape = 0;
        for (uint64_t i = 0; i < len; i++) {
            if ((uint8_t)str[i] >= 0x80) { has_high = 1; break; }
            if (str[i] == '\x1b') has_escape = 1;
        }
        if (!has_high) {
            for (uint64_t i = 0; i < len; i++) serial_mirror_char(str[i]);
            for (uint64_t i = 0; i < len; i++) sb_capture_char(str[i]);
            struct flanterm_fb_context *fc =
                (struct flanterm_fb_context *)g_term;
            uint64_t old_cx = fc->cursor_x;
            uint64_t old_cy = fc->cursor_y;
            uint64_t old_scroll_gen = g_flanterm_scroll_gen;
            flanterm_write(g_term, str, len);
            flanterm_flush(g_term);
            if (has_escape) {
                /* CSI can clear/repaint outside the cursor path. */
                console_present();
            } else {
                console_present_after_char(old_cx, old_cy, fc->cursor_x,
                                           fc->cursor_y, old_scroll_gen);
            }
        } else {
            // Slow path: process byte-by-byte through UTF-8 decoder
            for (uint64_t i = 0; i < len; i++) {
                console_putchar_unlocked(str[i]);
            }
        }
    } else {
        for (uint64_t i = 0; i < len; i++) serial_mirror_char(str[i]);
        vga_write_fallback(str, len);
    }
    console_lock_release(flags);
}

void console_puts(const char *str) {
    if (!g_initialized || !str) return;
    uint64_t len = 0;
    while (str[len]) len++;
    console_write(str, len);
}

void console_putchar(char c) {
    if (!g_initialized) return;
    if (console_output_suppressed()) console_halt_forever();
    uint64_t flags = console_lock_acquire();
    console_putchar_unlocked(c);
    console_lock_release(flags);
}

void console_putchar_raw(char c) {
    if (!g_initialized) return;
    uint64_t flags = console_lock_acquire();
    if (g_term) {
        struct flanterm_fb_context *fc = (struct flanterm_fb_context *)g_term;
        uint64_t old_cx = fc->cursor_x, old_cy = fc->cursor_y;
        uint64_t old_scroll_gen = g_flanterm_scroll_gen;
        flanterm_putchar(g_term, (uint8_t)c);
        flanterm_flush(g_term);
        console_present_after_char(old_cx, old_cy, fc->cursor_x,
                                   fc->cursor_y, old_scroll_gen);
    } else {
        vga_putc_fallback(c);
    }
    console_lock_release(flags);
}

void console_flush(void) {
    uint64_t flags = console_lock_acquire();
    if (g_term) { flanterm_flush(g_term); console_present(); }
    console_lock_release(flags);
}

void console_clear(void) {
    if (!g_initialized) return;
    if (g_term) { flanterm_write(g_term, "\033[2J\033[H", 8); flanterm_flush(g_term); console_present(); }
    else vga_clear_fallback();
}

void console_reset_terminal(void) {
    if (!g_initialized) return;
    sb_active = false;
    sb_offset = 0;
    sb_line_pos = 0;
    if (!g_term) {
        vga_clear_fallback();
        return;
    }

    struct flanterm_fb_context *fc = (struct flanterm_fb_context *)g_term;
    flanterm_context_reinit(g_term);
    fc->text_fg = fc->default_fg;
    fc->text_bg = 0xffffffff;
    fc->cursor_x = 0;
    fc->cursor_y = 0;
    fc->old_cursor_x = 0;
    fc->old_cursor_y = 0;
    fc->queue_i = 0;
    if (fc->map) memset(fc->map, 0, fc->map_size);

    struct flanterm_fb_char empty;
    empty.c = ' ';
    empty.fg = fc->text_fg;
    empty.bg = fc->text_bg;
    for (uint64_t i = 0; i < g_term->rows * g_term->cols; i++)
        fc->grid[i] = empty;

    if (g_term->full_refresh) g_term->full_refresh(g_term);
    console_present();
}

void console_set_title(const char *title) {
    (void)title;
    // Local framebuffer console has no host window title support.
}

void console_set_fg(uint32_t color) {
    if (!g_term) return;
    g_term->set_text_fg_rgb(g_term, color);
    flanterm_flush(g_term);
    console_present();
}

void console_set_bg(uint32_t color) {
    if (!g_term) return;
    g_term->set_text_bg_rgb(g_term, color);
    flanterm_flush(g_term);
    console_present();
}

void console_get_size(uint64_t *cols, uint64_t *rows) {
    if (g_term) flanterm_get_dimensions(g_term, cols, rows);
    else { *cols = VGA_WIDTH; *rows = VGA_HEIGHT; }
}

bool console_is_initialized(void) { return g_initialized; }

// Cursor blink using RDTSC for CPU-speed-independent timing.
// Toggle every ~500ms.  Assumes ~1 GHz TSC (conservative for QEMU).
#define BLINK_TSC_INTERVAL 1000000000ULL
static uint64_t g_blink_last_tsc = 0;
static bool g_blink_initialized = false;

static inline uint64_t rdtsc(void) {
    uint32_t lo, hi;
    __asm__ volatile ("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

void console_cursor_blink(void) {
    if (!g_term) return;
    uint64_t now = rdtsc();
    if (!g_blink_initialized) {
        g_blink_last_tsc = now;
        g_blink_initialized = true;
        return;
    }
    if (now - g_blink_last_tsc >= BLINK_TSC_INTERVAL) {
        g_blink_last_tsc = now;
        g_term->cursor_enabled = !g_term->cursor_enabled;
        flanterm_flush(g_term);
        console_present();
    }
}

void fb_put_pixel(uint64_t x, uint64_t y, uint32_t color) {
    if (!g_term) return;
    struct flanterm_fb_context *fc = (struct flanterm_fb_context *)g_term;
    if (x < fc->width && y < fc->height) fc->framebuffer[y*(fc->pitch/4)+x] = color;
}

bool console_is_framebuffer(void) { return g_initialized && g_term != NULL; }

void fb_fill_rect(uint64_t x, uint64_t y, uint64_t w, uint64_t h, uint32_t color) {
    if (!g_term || w == 0 || h == 0) return;
    struct flanterm_fb_context *fc = (struct flanterm_fb_context *)g_term;
    if (x >= fc->width || y >= fc->height) return;
    if (x + w > fc->width) w = fc->width - x;
    if (y + h > fc->height) h = fc->height - y;

    for (uint64_t yy = 0; yy < h; yy++) {
        volatile uint32_t *row = &fc->framebuffer[(y + yy) * (fc->pitch / 4) + x];
        for (uint64_t xx = 0; xx < w; xx++) row[xx] = color;
    }
}

int fb_get_info(fb_info_t *info) {
    if (!g_term && !g_real_fb) return -1;
    if (g_real_fb) {
        // Consumers of fb_get_info() (the GUI compositor) expect the
        // REAL hardware target, not the TUI's private back-buffer.
        info->addr = g_real_fb;
        info->width = g_real_fb_width; info->height = g_real_fb_height;
        info->pitch = g_real_fb_pitch; info->bpp = 32;
        return 0;
    }
    struct flanterm_fb_context *fc = (struct flanterm_fb_context *)g_term;
    info->addr = (uint32_t*)(uintptr_t)fc->framebuffer;
    info->width = fc->width; info->height = fc->height;
    info->pitch = fc->pitch; info->bpp = 32;
    return 0;
}

/* ============================================================
 * Bochs/QEMU BGA + VMware SVGA II 动态可变分辨率 & EDID 窗口状态自动感知
 * 支持：
 *   1. QEMU / Bochs (BGA 0x1234:0x1111 + BAR2 EDID 实时窗口拖拽检测)
 *   2. VMware Workstation / Fusion / ESXi (SVGA II 0x15AD:0x0405 动态切分辨率与窗口自适应)
 *   3. 实机 / UEFI GOP / VBE 多分辨率帧缓冲与物理 EDID DPI 感知
 * ============================================================ */
#include "../pci.h"
#include "../core/vmm.h"

#define BGA_IOPORT_INDEX       0x01CE
#define BGA_IOPORT_DATA        0x01CF
#define BGA_INDEX_ID           0
#define BGA_INDEX_XRES         1
#define BGA_INDEX_YRES         2
#define BGA_INDEX_BPP          3
#define BGA_INDEX_ENABLE       4
#define BGA_INDEX_VIRT_WIDTH   6
#define BGA_INDEX_VIRT_HEIGHT  7
#define BGA_INDEX_X_OFFSET     8
#define BGA_INDEX_Y_OFFSET     9
#define BGA_DISABLED           0x00
#define BGA_ENABLED            0x01
#define BGA_LFB_ENABLED        0x40

/* VMware SVGA II (PCI 0x15AD:0x0405) 寄存器与常量 */
#define PCI_VENDOR_VMWARE      0x15AD
#define PCI_DEVICE_VMWARE_SVGA2 0x0405

#define SVGA_INDEX_PORT        0x0
#define SVGA_VALUE_PORT        0x1

#define SVGA_REG_ID            0
#define SVGA_REG_ENABLE        1
#define SVGA_REG_WIDTH         2
#define SVGA_REG_HEIGHT        3
#define SVGA_REG_MAX_WIDTH     4
#define SVGA_REG_MAX_HEIGHT    5
#define SVGA_REG_DEPTH         6
#define SVGA_REG_BITS_PER_PIXEL 7
#define SVGA_REG_BYTES_PER_LINE 12
#define SVGA_REG_FB_START      13
#define SVGA_REG_FB_OFFSET     14
#define SVGA_REG_VRAM_SIZE     15
#define SVGA_REG_FB_SIZE       16
#define SVGA_REG_CAPABILITIES  17
#define SVGA_REG_MEM_START     18
#define SVGA_REG_MEM_SIZE      19
#define SVGA_REG_CONFIG_DONE   20
#define SVGA_REG_SYNC          21
#define SVGA_REG_BUSY          22

#define SVGA_ID_2              0x90000002UL
#define SVGA_ID_1              0x90000001UL
#define SVGA_ID_0              0x90000000UL

static inline void bga_outw(uint16_t port, uint16_t val) {
    __asm__ volatile ("outw %0, %1" : : "a"(val), "Nd"(port));
}
static inline uint16_t bga_inw(uint16_t port) {
    uint16_t ret;
    __asm__ volatile ("inw %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}
static inline void io_outl(uint16_t port, uint32_t val) {
    __asm__ volatile ("outl %0, %1" : : "a"(val), "Nd"(port));
}
static inline uint32_t io_inl(uint16_t port) {
    uint32_t ret;
    __asm__ volatile ("inl %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}

static void bga_write_reg(uint16_t idx, uint16_t val) {
    bga_outw(BGA_IOPORT_INDEX, idx);
    bga_outw(BGA_IOPORT_DATA, val);
}
static uint16_t bga_read_reg(uint16_t idx) {
    bga_outw(BGA_IOPORT_INDEX, idx);
    return bga_inw(BGA_IOPORT_DATA);
}

static volatile uint8_t *g_vga_mmio = NULL;
static uint16_t g_vmware_iobase = 0;
static volatile uint32_t *g_vmware_fifo = NULL;
static int g_vga_probed = 0;
static uint32_t g_last_edid_w = 0;
static uint32_t g_last_edid_h = 0;
static int g_edid_dpi = 96;

static void vmware_write_reg(uint32_t idx, uint32_t val) {
    io_outl(g_vmware_iobase + SVGA_INDEX_PORT, idx);
    io_outl(g_vmware_iobase + SVGA_VALUE_PORT, val);
}
static uint32_t vmware_read_reg(uint32_t idx) {
    io_outl(g_vmware_iobase + SVGA_INDEX_PORT, idx);
    return io_inl(g_vmware_iobase + SVGA_VALUE_PORT);
}

static void vga_probe_devices(void) {
    if (g_vga_probed) return;
    g_vga_probed = 1;
    pci_device_t dev;
    if (pci_find_class(0x03, 0x00, 0xFF, &dev) == 0 ||
        pci_find_class(0x03, 0x80, 0xFF, &dev) == 0) {
        /* 1. QEMU std vga / Bochs (1234:1111) */
        if (dev.vendor_id == 0x1234 && dev.device_id == 0x1111) {
            int is_io = 0;
            uint64_t bar2 = pci_bar_address(dev.bus, dev.slot, dev.func, 2, &is_io);
            if (bar2 && !is_io) {
                pci_enable_bus_master_mmio(&dev);
                g_vga_mmio = (volatile uint8_t *)(uintptr_t)bar2;
                if (!g_real_fb) {
                    uint64_t bar0 = pci_bar_address(dev.bus, dev.slot, dev.func, 0, &is_io);
                    if (bar0 && !is_io) g_real_fb = (uint32_t *)(uintptr_t)bar0;
                }
            }
        }
        /* 2. VMware SVGA II (15AD:0405) */
        else if (dev.vendor_id == PCI_VENDOR_VMWARE &&
                 dev.device_id == PCI_DEVICE_VMWARE_SVGA2) {
            int is_io = 0;
            uint64_t bar0 = pci_bar_address(dev.bus, dev.slot, dev.func, 0, &is_io);
            if (bar0 && is_io) {
                pci_enable_bus_master_mmio(&dev);
                g_vmware_iobase = (uint16_t)bar0;
                vmware_write_reg(SVGA_REG_ID, SVGA_ID_2);
                if (vmware_read_reg(SVGA_REG_ID) != SVGA_ID_2) {
                    vmware_write_reg(SVGA_REG_ID, SVGA_ID_1);
                    if (vmware_read_reg(SVGA_REG_ID) != SVGA_ID_1) {
                        vmware_write_reg(SVGA_REG_ID, SVGA_ID_0);
                    }
                }
                uint64_t bar1 = pci_bar_address(dev.bus, dev.slot, dev.func, 1, &is_io);
                if (bar1 && !is_io && !g_real_fb) {
                    g_real_fb = (uint32_t *)(uintptr_t)bar1;
                }
                uint64_t bar2 = pci_bar_address(dev.bus, dev.slot, dev.func, 2, &is_io);
                if (bar2 && !is_io) {
                    g_vmware_fifo = (volatile uint32_t *)(uintptr_t)bar2;
                }
            }
        }
    }
}

static void vmware_set_mode(uint32_t width, uint32_t height, uint32_t *out_w, uint32_t *out_h, uint64_t *out_pitch) {
    uint32_t max_w = vmware_read_reg(SVGA_REG_MAX_WIDTH);
    uint32_t max_h = vmware_read_reg(SVGA_REG_MAX_HEIGHT);
    if (max_w >= 640 && width > max_w) width = max_w;
    if (max_h >= 400 && height > max_h) height = max_h;

    /* 保持 CONFIG_DONE = 0 让 VMware 自动周期性脏页扫描 LFB，无需每次绘制写 FIFO */
    vmware_write_reg(SVGA_REG_CONFIG_DONE, 0);
    vmware_write_reg(SVGA_REG_ENABLE, 0);
    vmware_write_reg(SVGA_REG_WIDTH, width);
    vmware_write_reg(SVGA_REG_HEIGHT, height);
    vmware_write_reg(SVGA_REG_BITS_PER_PIXEL, 32);
    vmware_write_reg(SVGA_REG_ENABLE, 1);

    uint32_t fb_start = vmware_read_reg(SVGA_REG_FB_START);
    uint32_t fb_off   = vmware_read_reg(SVGA_REG_FB_OFFSET);
    uint32_t bpl      = vmware_read_reg(SVGA_REG_BYTES_PER_LINE);
    uint32_t act_w    = vmware_read_reg(SVGA_REG_WIDTH);
    uint32_t act_h    = vmware_read_reg(SVGA_REG_HEIGHT);

    if (fb_start) {
        g_real_fb = (uint32_t *)(uintptr_t)(fb_start + fb_off);
    }
    if (out_w) *out_w = act_w ? act_w : width;
    if (out_h) *out_h = act_h ? act_h : height;
    if (out_pitch) *out_pitch = bpl ? bpl : (uint64_t)(*out_w) * 4;
}

int fb_get_edid_dpi(void) {
    return g_edid_dpi;
}

int fb_poll_host_resize(uint32_t *out_w, uint32_t *out_h) {
    vga_probe_devices();
    if (!g_vga_mmio) return 0;

    /* QEMU std vga BAR2 偏移 0x000..0x3FF 为 EDID 区域。
     * 检查 8 字节 EDID Header: 00 FF FF FF FF FF FF 00 */
    const volatile uint8_t *edid = g_vga_mmio;
    if (edid[0] != 0x00 || edid[1] != 0xFF || edid[2] != 0xFF ||
        edid[3] != 0xFF || edid[4] != 0xFF || edid[5] != 0xFF ||
        edid[6] != 0xFF || edid[7] != 0x00) {
        return 0;
    }

    /* 解析 Preferred Detailed Timing Descriptor (偏移 54..71) */
    uint16_t pclk = (uint16_t)edid[54] | ((uint16_t)edid[55] << 8);
    if (pclk == 0) return 0;

    uint32_t hactive = (uint32_t)edid[56] | (((uint32_t)(edid[58] >> 4) & 0x0Fu) << 8);
    uint32_t vactive = (uint32_t)edid[59] | (((uint32_t)(edid[61] >> 4) & 0x0Fu) << 8);

    /* 解析物理尺寸 (mm) 计算真实 DPI */
    uint32_t hmm = (uint32_t)edid[66] | (((uint32_t)(edid[68] >> 4) & 0x0Fu) << 8);
    if (hmm >= 50 && hactive >= 640) {
        int dpi = (int)((hactive * 254 + hmm * 5) / (hmm * 10));
        if (dpi >= 72 && dpi <= 300) g_edid_dpi = dpi;
    }

    if (hactive < 640 || vactive < 400 || hactive > 3840 || vactive > 2160)
        return 0;

    /* 首次记录：同步当前窗口 EDID 基准，之后用户一旦拖拽 QEMU 窗口立即响应 */
    if (g_last_edid_w == 0 && g_last_edid_h == 0) {
        g_last_edid_w = hactive;
        g_last_edid_h = vactive;
        return 0;
    }

    if (hactive != g_last_edid_w || vactive != g_last_edid_h) {
        g_last_edid_w = hactive;
        g_last_edid_h = vactive;
        if (hactive != g_real_fb_width || vactive != g_real_fb_height) {
            if (out_w) *out_w = hactive;
            if (out_h) *out_h = vactive;
            return 1;
        }
    }
    return 0;
}

int fb_set_resolution(uint32_t width, uint32_t height) {
    vga_probe_devices();

    /* 对齐到 8 像素并限制安全范围（最高支持 2560x1600 / 2K，兼顾显存与 PMM 页分配） */
    width = (width + 7u) & ~7u;
    if (width < 640) width = 640;
    if (height < 400) height = 400;
    if (width > 2560) width = 2560;
    if (height > 1600) height = 1600;

    uint32_t actual_w = 0, actual_h = 0;
    uint64_t actual_pitch = 0;

    /* 路径 1: VMware SVGA II */
    if (g_vmware_iobase) {
        vmware_set_mode(width, height, &actual_w, &actual_h, &actual_pitch);
    } else {
        /* 路径 2: Bochs / QEMU / VirtualBox BGA */
        uint16_t id = bga_read_reg(BGA_INDEX_ID);
        if (id < 0xB0C0 || id > 0xB0CF) {
            return -1; /* 实机纯固件 GOP/VBE 固定帧缓冲不支持运行期端口切模式 */
        }

        bga_write_reg(BGA_INDEX_ENABLE, BGA_DISABLED);
        bga_write_reg(BGA_INDEX_XRES, (uint16_t)width);
        bga_write_reg(BGA_INDEX_YRES, (uint16_t)height);
        bga_write_reg(BGA_INDEX_BPP, 32);
        bga_write_reg(BGA_INDEX_VIRT_WIDTH, (uint16_t)width);
        bga_write_reg(BGA_INDEX_VIRT_HEIGHT, (uint16_t)height);
        bga_write_reg(BGA_INDEX_X_OFFSET, 0);
        bga_write_reg(BGA_INDEX_Y_OFFSET, 0);
        bga_write_reg(BGA_INDEX_ENABLE, BGA_ENABLED | BGA_LFB_ENABLED);

        actual_w = bga_read_reg(BGA_INDEX_XRES);
        actual_h = bga_read_reg(BGA_INDEX_YRES);
        actual_pitch = (uint64_t)actual_w * 4;
    }

    if (actual_w == 0 || actual_h == 0) return -1;

    g_real_fb_width  = actual_w;
    g_real_fb_height = actual_h;
    g_real_fb_pitch  = actual_pitch;
    g_last_edid_w    = actual_w;
    g_last_edid_h    = actual_h;

    if (g_real_fb) {
        vmm_set_range_wc((uint64_t)(uintptr_t)g_real_fb,
                         g_real_fb_pitch * g_real_fb_height);
    }

    /* 更新 TUI 后备缓冲激活状态（若超过静态缓冲上限则直写硬件 FB） */
    if (actual_w <= TUI_BACKBUF_MAX_W && actual_h <= TUI_BACKBUF_MAX_H) {
        g_backbuf_active = true;
    } else {
        g_backbuf_active = false;
    }

    if (g_term) {
        struct flanterm_fb_context *fc = (struct flanterm_fb_context *)g_term;
        fc->width = actual_w;
        fc->height = actual_h;
        fc->pitch = g_backbuf_active ? (uint64_t)actual_w * 4 : g_real_fb_pitch;
        fc->framebuffer = g_backbuf_active ? g_back_buffer : g_real_fb;
    }

    return 0;
}


