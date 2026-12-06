/**
 * @file    app_installer.c
 * @brief   HBOS HIVE 原生图形化安装程序（GPT/MBR 可视化分区 + ext4/XFS/ext2 + 显卡驱动配置）
 */
#include "gui_app.h"
#include "gui_draw.h"
#include "gui_dirty.h"
#include "../../ui/ui_tokens.h"
#include "../../block.h"
#include "../../installer_core.h"
#include "../../string.h"

#define S(v) gui_ui_scale_v(v)

enum {
    STEP_DISK = 0,
    STEP_FS   = 1,
    STEP_SYS  = 2,
    STEP_GPU  = 3,
    STEP_RUN  = 4,
    STEP_N    = 5
};

enum {
    HIT_NONE = 0,
    HIT_STEP_BASE = 100,       /* 100..104 */
    HIT_SCHEME_GPT = 200,
    HIT_SCHEME_MBR = 201,
    HIT_PRESET_SINGLE = 210,
    HIT_PRESET_HOME = 211,
    HIT_PRESET_FULL = 212,
    HIT_PART_ADD_HOME = 220,
    HIT_PART_ADD_SWAP = 221,
    HIT_PART_DEL_BASE = 240,   /* 240..247 */
    HIT_FS_BASE = 300,         /* 300..303: ext4/xfs/ext2/fat32 */
    HIT_HOME_FS_BASE = 310,    /* 310..312: ext4/xfs/ext2 */
    HIT_PROF_BASE = 400,       /* 400..403: kde/hive/gnome/nogui */
    HIT_HPT_APT = 410,
    HIT_HPT_PAC = 411,
    HIT_FIELD_HOST = 420,
    HIT_FIELD_USER = 421,
    HIT_FIELD_TZ = 422,
    HIT_GPU_BASE = 500,        /* 500..502 */
    HIT_BTN_PREV = 900,
    HIT_BTN_NEXT = 901,
    HIT_BTN_INSTALL = 902,
    HIT_BTN_RESCAN = 903,
};

#define MAX_HIT_BOXES 48
#define MAX_LOG_LINES 10

typedef struct {
    int x, y, w, h, id;
} hit_box_t;

typedef struct {
    int initialized;
    int step;
    int disk_ok;
    uint32_t disk_mib;
    inst_plan_t plan;

    int edit_field;            /* 0=无, 1=host, 2=user, 3=tz */
    int installing;
    int done;
    int failed;
    int pct;
    char status[96];
    char logs[MAX_LOG_LINES][84];
    int log_count;

    hit_box_t hits[MAX_HIT_BOXES];
    int hit_n;
} gui_inst_t;

static gui_inst_t g_inst;

static void inst_str_set(char *d, uint32_t cap, const char *s) {
    uint32_t i = 0;
    for (; i + 1 < cap && s && s[i]; i++) d[i] = s[i];
    d[i] = '\0';
}

static void inst_push_log(const char *line) {
    if (!line || !line[0]) return;
    if (g_inst.log_count < MAX_LOG_LINES) {
        inst_str_set(g_inst.logs[g_inst.log_count++], 84, line);
    } else {
        for (int i = 0; i + 1 < MAX_LOG_LINES; i++) {
            inst_str_set(g_inst.logs[i], 84, g_inst.logs[i + 1]);
        }
        inst_str_set(g_inst.logs[MAX_LOG_LINES - 1], 84, line);
    }
}

static void inst_rescan(void) {
    uint64_t secs = 262144ULL;
    g_inst.disk_ok = (block_init() == 0);
    if (g_inst.disk_ok && block_sector_count() >= 8192u) {
        secs = block_sector_count();
    }
    g_inst.disk_mib = (uint32_t)(secs / 2048ULL);
    inst_plan_init_default(&g_inst.plan, secs);
}

static void ensure_init(void) {
    if (g_inst.initialized) return;
    memset(&g_inst, 0, sizeof(g_inst));
    g_inst.initialized = 1;
    inst_rescan();
    inst_str_set(g_inst.status, sizeof(g_inst.status),
                 g_inst.disk_ok ? "已检测到目标磁盘，请确认分区与文件系统方案"
                                : "提示：当前未挂可写磁盘（可先预览方案）");
}

static void hit_clear(void) { g_inst.hit_n = 0; }
static void hit_add(int x, int y, int w, int h, int id) {
    if (g_inst.hit_n >= MAX_HIT_BOXES) return;
    g_inst.hits[g_inst.hit_n++] = (hit_box_t){x, y, w, h, id};
}
static int hit_find(int mx, int my) {
    for (int i = g_inst.hit_n - 1; i >= 0; i--) {
        hit_box_t *b = &g_inst.hits[i];
        if (mx >= b->x && mx < b->x + b->w && my >= b->y && my < b->y + b->h)
            return b->id;
    }
    return HIT_NONE;
}

static void fmt_mib_str(uint64_t secs, char *out, uint32_t cap) {
    uint32_t mib = (uint32_t)(secs / 2048ULL);
    if (mib == 0 && secs > 0) {
        uint32_t kib = (uint32_t)(secs / 2ULL);
        uint32_t p = 0;
        gui_append_uint(out, cap, &p, kib);
        gui_append_str(out, cap, &p, " KiB");
        return;
    }
    uint32_t p = 0;
    if (mib >= 1024u) {
        gui_append_uint(out, cap, &p, mib / 1024u);
        gui_append_char(out, cap, &p, '.');
        gui_append_uint(out, cap, &p, ((mib % 1024u) * 10u) / 1024u);
        gui_append_str(out, cap, &p, " GiB");
    } else {
        gui_append_uint(out, cap, &p, mib);
        gui_append_str(out, cap, &p, " MiB");
    }
}

static void draw_pill_btn(int x, int y, int w, int h, const char *label,
                          int active, uint32_t bg_active, int hit_id, int draw) {
    hit_add(x, y, w, h, hit_id);
    if (!draw) return;
    uint32_t bg = active ? bg_active : UI_SURFACE2;
    uint32_t fg = active ? UI_ACCENT_FG : UI_FG;
    uint32_t bd = active ? bg_active : UI_LINE;
    gd_fill_round_rect(x, y, w, h, UI_RADIUS_SM, bg, RR_ALL);
    if (!active) gd_round_border(x, y, w, h, UI_RADIUS_SM, bd, bg);
    int tw = gui_text_width(label, 1);
    int tx = x + (w - tw) / 2;
    if (tx < x + S(6)) tx = x + S(6);
    gui_text_clipped(tx, y + (h - S(14)) / 2, x + w - S(4), label, fg, 1);
}

static void draw_card(int x, int y, int w, int h, const char *title, const char *sub,
                      int selected, uint32_t accent, int hit_id, int draw) {
    hit_add(x, y, w, h, hit_id);
    if (!draw) return;
    uint32_t bg = selected ? gd_rgb_mix(UI_SURFACE2, accent, 42) : UI_SURFACE2;
    uint32_t bd = selected ? accent : UI_LINE;
    gd_fill_round_rect(x, y, w, h, UI_RADIUS, bg, RR_ALL);
    gd_round_border(x, y, w, h, UI_RADIUS, bd, bg);
    if (selected) {
        gd_rect(x + S(8), y + S(8), S(4), h - S(16), accent);
    }
    int tx = x + (selected ? S(20) : S(14));
    gui_text_clipped(tx, y + S(10), x + w - S(10), title, UI_FG, 1);
    if (sub && sub[0]) {
        gui_text_clipped(tx, y + S(30), x + w - S(10), sub,
                         selected ? UI_FG2 : UI_DIM, 1);
    }
}

static uint32_t part_color(const inst_part_spec_t *sp) {
    if (strcmp(sp->fs, "biosboot") == 0) return UI_WARN;
    if (strcmp(sp->fs, "fat32") == 0)    return UI_INFO;
    if (strcmp(sp->fs, "swap") == 0)     return gd_rgb_mix(UI_WARN, UI_ERR, 128);
    if (strcmp(sp->fs, "xfs") == 0)      return UI_OK;
    return UI_ACCENT;
}

static int layout_step_disk(int x, int y, int w, int h, int draw) {
    (void)h;
    int cy = y;
    /* 磁盘头部卡片 */
    if (draw) {
        gd_fill_round_rect(x, cy, w, S(54), UI_RADIUS, UI_SURFACE2, RR_ALL);
        gd_round_border(x, cy, w, S(54), UI_RADIUS, UI_LINE, UI_SURFACE2);
        gd_blit_icon(x + S(12), cy + S(11), S(32), ICON_DISK);
        char dline[64];
        uint32_t p = 0;
        gui_append_str(dline, sizeof(dline), &p,
                       g_inst.disk_ok ? "目标磁盘: AHCI /dev/sda (" : "预览模式（未挂载可写磁盘，按 ");
        gui_append_uint(dline, sizeof(dline), &p, g_inst.disk_mib);
        gui_append_str(dline, sizeof(dline), &p, " MiB)");
        gui_text_clipped(x + S(52), cy + S(10), x + w - S(96), dline, UI_FG, 1);
        gui_text_clipped(x + S(52), cy + S(30), x + w - S(96),
                         "1 MiB 对齐 · 支持 GPT (推荐/兼容 UEFI+BIOS) 与 MBR/EBR",
                         UI_DIM, 1);
    }
    draw_pill_btn(x + w - S(86), cy + S(13), S(76), S(28), "重扫磁盘", 0, UI_ACCENT,
                  HIT_BTN_RESCAN, draw);
    cy += S(64);

    /* 分区表类型与预设方案行（自适应 cw 宽度，不裁切） */
    if (draw) gui_text(x, cy + S(6), "分区表:", UI_FG2, 1);
    draw_pill_btn(x + S(58), cy, S(68), S(26), "GPT",
                  g_inst.plan.scheme == PART_SCHEME_GPT, UI_ACCENT, HIT_SCHEME_GPT, draw);
    draw_pill_btn(x + S(130), cy, S(64), S(26), "MBR",
                  g_inst.plan.scheme == PART_SCHEME_MBR, UI_ACCENT, HIT_SCHEME_MBR, draw);

    if (draw) gui_text(x + S(204), cy + S(6), "预设:", UI_FG2, 1);
    int single_sel = (!g_inst.plan.with_home && !g_inst.plan.with_swap && !g_inst.plan.with_esp);
    int home_sel   = (g_inst.plan.with_home && !g_inst.plan.with_esp);
    int full_sel   = (g_inst.plan.with_home && g_inst.plan.with_esp);
    draw_pill_btn(x + S(244), cy, S(64), S(26), "单分区", single_sel, UI_INFO, HIT_PRESET_SINGLE, draw);
    draw_pill_btn(x + S(312), cy, S(74), S(26), "/ + /home", home_sel, UI_INFO, HIT_PRESET_HOME, draw);
    draw_pill_btn(x + S(390), cy, S(86), S(26), "EFI+Swap", full_sel, UI_INFO, HIT_PRESET_FULL, draw);
    cy += S(34);

    /* 可视化分区色带 */
    if (draw) {
        gd_fill_round_rect(x, cy, w, S(34), UI_RADIUS_SM, UI_SURFACE3, RR_ALL);
        uint64_t total = g_inst.plan.disk_sectors ? g_inst.plan.disk_sectors : 1ULL;
        int cur_x = x + S(3);
        int inner_w = w - S(6);
        for (int i = 0; i < g_inst.plan.part_count; i++) {
            const inst_part_spec_t *sp = &g_inst.plan.parts[i];
            int seg_w = (int)((sp->part.sectors * (uint64_t)inner_w) / total);
            if (seg_w < S(22)) seg_w = S(22);
            if (cur_x + seg_w > x + w - S(3)) seg_w = x + w - S(3) - cur_x;
            if (seg_w <= 2) break;
            uint32_t col = part_color(sp);
            gd_fill_round_rect(cur_x, cy + S(4), seg_w - 2, S(26), S(4), col, RR_ALL);
            if (seg_w >= S(38)) {
                gui_text_clipped(cur_x + S(4), cy + S(9), cur_x + seg_w - S(6),
                                 sp->mountpoint[0] && strcmp(sp->mountpoint, "none") != 0
                                     ? sp->mountpoint : sp->fs,
                                 UI_ACCENT_FG, 1);
            }
            cur_x += seg_w;
        }
    }
    cy += S(44);

    /* 分区详情列表 */
    int row_h = S(30);
    for (int i = 0; i < g_inst.plan.part_count && i < 6; i++) {
        const inst_part_spec_t *sp = &g_inst.plan.parts[i];
        if (draw) {
            uint32_t row_bg = (i & 1) ? UI_SURFACE2 : UI_SURFACE;
            gd_fill_round_rect(x, cy, w, row_h - S(2), S(4), row_bg, RR_ALL);
            gd_rect(x + S(4), cy + S(6), S(4), row_h - S(14), part_color(sp));
            char num[8], sz[24];
            uint32_t p = 0;
            gui_append_char(num, sizeof(num), &p, '#');
            gui_append_int(num, sizeof(num), &p, i + 1);
            fmt_mib_str(sp->part.sectors, sz, sizeof(sz));
            gui_text(x + S(12), cy + S(6), num, UI_DIM, 1);
            gui_text_clipped(x + S(42), cy + S(6), x + S(130), sp->part.name, UI_FG, 1);
            gui_text_clipped(x + S(134), cy + S(6), x + S(204), sp->fs, part_color(sp), 1);
            gui_text_clipped(x + S(210), cy + S(6), x + S(296), sp->mountpoint, UI_FG2, 1);
            gui_text_clipped(x + S(302), cy + S(6), x + w - S(64), sz, UI_FG, 1);
        }
        if (sp->part.type != PART_TYPE_BIOS_BOOT) {
            draw_pill_btn(x + w - S(56), cy + S(2), S(50), row_h - S(6), "删除", 0, UI_ERR,
                          HIT_PART_DEL_BASE + i, draw);
        }
        cy += row_h;
    }

    cy += S(6);
    draw_pill_btn(x, cy, S(138), S(26), "+ 添加 /home 分区", 0, UI_OK, HIT_PART_ADD_HOME, draw);
    draw_pill_btn(x + S(146), cy, S(138), S(26), "+ 添加 Swap 分区", 0, UI_WARN, HIT_PART_ADD_SWAP, draw);
    return cy + S(32);
}

static void layout_step_fs(int x, int y, int w, int draw) {
    static const char *const fs_id[4] = {"ext4", "xfs", "ext2", "fat32"};
    static const char *const fs_title[4] = {
        "ext4 日志/Extent 文件系统 (推荐)",
        "XFS v5 高性能大文件文件系统",
        "ext2 经典轻量文件系统",
        "FAT32 跨平台通用文件系统"
    };
    static const char *const fs_sub[4] = {
        "64-bit 组描述符 + Extent B+ 树 + CRC32C 校验，e2fsck 零错误",
        "v5 CRC 超级块 + B+ 树目录与自由空间管理，xfs_repair 全通",
        "结构简单、开销极低、GRUB 与恢复工具兼容性最佳",
        "无需特殊驱动即可被各类主机工具直接读取"
    };
    int cw = (w - S(12)) / 2;
    int ch = S(68);
    if (draw) gui_text(x, y, "选择根分区 '/' 文件系统（内核与用户态均完整支持读写与格式化）：", UI_FG2, 1);
    int cy = y + S(24);
    for (int i = 0; i < 4; i++) {
        int col = i % 2, row = i / 2;
        int cx = x + col * (cw + S(12));
        int ry = cy + row * (ch + S(10));
        int sel = (strcmp(g_inst.plan.root_fs, fs_id[i]) == 0);
        draw_card(cx, ry, cw, ch, fs_title[i], fs_sub[i], sel,
                  (i == 1) ? UI_OK : UI_ACCENT, HIT_FS_BASE + i, draw);
    }

    int hy = cy + 2 * (ch + S(10)) + S(10);
    if (draw) gui_text(x, hy + S(5), "/home 分区格式（分离挂载时生效）:", UI_FG2, 1);
    static const char *const hfs[3] = {"ext4", "xfs", "ext2"};
    for (int i = 0; i < 3; i++) {
        draw_pill_btn(x + S(236) + i * S(82), hy, S(74), S(28), hfs[i],
                      strcmp(g_inst.plan.home_fs, hfs[i]) == 0, UI_OK, HIT_HOME_FS_BASE + i, draw);
    }
}

static void draw_text_field(int x, int y, int w, const char *label, const char *val,
                            int focused, int hit_id, int draw) {
    hit_add(x, y, w, S(34), hit_id);
    if (!draw) return;
    gui_text(x, y + S(9), label, UI_FG2, 1);
    int bx = x + S(96), bw = w - S(96);
    gd_fill_round_rect(bx, y + S(2), bw, S(30), UI_RADIUS_SM, UI_SURFACE2, RR_ALL);
    gd_round_border(bx, y + S(2), bw, S(30), UI_RADIUS_SM,
                    focused ? UI_ACCENT : UI_LINE, UI_SURFACE2);
    char shown[48];
    uint32_t p = 0;
    gui_append_str(shown, sizeof(shown), &p, val);
    if (focused) gui_append_char(shown, sizeof(shown), &p, '_');
    gui_text_clipped(bx + S(10), y + S(9), bx + bw - S(8), shown, UI_FG, 1);
}

static void layout_step_sys(int x, int y, int w, int draw) {
    int cy = y;
    draw_text_field(x, cy, w, "主机名:", g_inst.plan.hostname, g_inst.edit_field == 1, HIT_FIELD_HOST, draw);
    cy += S(40);
    draw_text_field(x, cy, w, "用户名:", g_inst.plan.username, g_inst.edit_field == 2, HIT_FIELD_USER, draw);
    cy += S(40);
    draw_text_field(x, cy, w, "时区:", g_inst.plan.timezone, g_inst.edit_field == 3, HIT_FIELD_TZ, draw);
    cy += S(48);

    if (draw) gui_text(x, cy, "默认开机桌面环境 (/etc/hbos-profile)：", UI_FG2, 1);
    cy += S(22);
    static const char *const p_id[4] = {"kde", "hive", "gnome", "nogui"};
    static const char *const p_title[4] = {"KDE Plasma 6", "HIVE 原生桌面", "GNOME Shell", "TTY 纯终端"};
    int bw = (w - S(24)) / 4;
    for (int i = 0; i < 4; i++) {
        draw_pill_btn(x + i * (bw + S(8)), cy, bw, S(32), p_title[i],
                      strcmp(g_inst.plan.profile, p_id[i]) == 0, UI_ACCENT, HIT_PROF_BASE + i, draw);
    }
    cy += S(46);

    if (draw) gui_text(x, cy + S(5), "HPT 软件包命令风格:", UI_FG2, 1);
    draw_pill_btn(x + S(156), cy, S(120), S(28), "apt (Debian)",
                  strcmp(g_inst.plan.hpt_style, "apt") == 0, UI_INFO, HIT_HPT_APT, draw);
    draw_pill_btn(x + S(284), cy, S(120), S(28), "pacman (Arch)",
                  strcmp(g_inst.plan.hpt_style, "pacman") == 0, UI_INFO, HIT_HPT_PAC, draw);
}

static void layout_step_gpu(int x, int y, int w, int draw) {
    static const char *const gid[3] = {"linux-gpu-drm", "linux-gpu-virtio", "none"};
    static const char *const gtitle[3] = {
        "Linux DRM/VirGL 3D 适配驱动包 (linux-gpu-drm.so)",
        "VirtIO-GPU KMS 2D/3D 内核模块 (linux-gpu-virtio.hko)",
        "标准帧缓冲驱动 (Bochs / EFI GOP，不加载额外模块)"
    };
    static const char *const gsub[3] = {
        "直接加载 .so (ET_DYN) 并启用 VirGL 3D 上下文与 /dev/dri/renderD128",
        "通过 hkernel .hko (ET_REL) 模块注册 GPU DRM/KMS 回调与 3D 资源提交",
        "仅启用内置 GOP/BGA 线性帧缓冲，适合最小系统或兼容调试"
    };
    if (draw) {
        gui_text(x, y, "选择图形加速与可热插拔 Linux GPU 驱动（支持 .so 直接加载与 .hko 模块）：", UI_FG2, 1);
    }
    int cy = y + S(26);
    for (int i = 0; i < 3; i++) {
        int sel = (strcmp(g_inst.plan.gpu_driver, gid[i]) == 0);
        draw_card(x, cy, w, S(64), gtitle[i], gsub[i], sel,
                  (i == 0) ? UI_OK : UI_ACCENT, HIT_GPU_BASE + i, draw);
        cy += S(74);
    }
}

static void gui_progress_cb(int pct, const char *msg, void *ud) {
    (void)ud;
    g_inst.pct = pct;
    inst_str_set(g_inst.status, sizeof(g_inst.status), msg);
    inst_push_log(msg);
}

static void layout_step_run(int x, int y, int w, int draw) {
    int cy = y;
    if (draw) {
        gd_fill_round_rect(x, cy, w, S(94), UI_RADIUS, UI_SURFACE2, RR_ALL);
        gd_round_border(x, cy, w, S(94), UI_RADIUS, UI_LINE, UI_SURFACE2);
        char line1[80], line2[80], line3[80];
        uint32_t p = 0;
        gui_append_str(line1, sizeof(line1), &p, "方案总览:  分区=");
        gui_append_str(line1, sizeof(line1), &p, partition_scheme_name(g_inst.plan.scheme));
        gui_append_str(line1, sizeof(line1), &p, "   根目录 '/' = ");
        gui_append_str(line1, sizeof(line1), &p, g_inst.plan.root_fs);
        gui_append_str(line1, sizeof(line1), &p, "   分区数=");
        gui_append_int(line1, sizeof(line1), &p, g_inst.plan.part_count);

        p = 0;
        gui_append_str(line2, sizeof(line2), &p, "系统配置:  主机=");
        gui_append_str(line2, sizeof(line2), &p, g_inst.plan.hostname);
        gui_append_str(line2, sizeof(line2), &p, "   用户=");
        gui_append_str(line2, sizeof(line2), &p, g_inst.plan.username);
        gui_append_str(line2, sizeof(line2), &p, "   桌面=");
        gui_append_str(line2, sizeof(line2), &p, g_inst.plan.profile);

        p = 0;
        gui_append_str(line3, sizeof(line3), &p, "图形与包:  GPU驱动=");
        gui_append_str(line3, sizeof(line3), &p, g_inst.plan.gpu_driver);
        gui_append_str(line3, sizeof(line3), &p, "   HPT=");
        gui_append_str(line3, sizeof(line3), &p, g_inst.plan.hpt_style);

        gui_text_clipped(x + S(14), cy + S(12), x + w - S(14), line1, UI_FG, 1);
        gui_text_clipped(x + S(14), cy + S(36), x + w - S(14), line2, UI_FG2, 1);
        gui_text_clipped(x + S(14), cy + S(60), x + w - S(14), line3, UI_ACCENT, 1);
    }
    cy += S(106);

    /* 进度条 */
    if (draw) {
        gd_fill_round_rect(x, cy, w, S(24), S(6), UI_SURFACE3, RR_ALL);
        int fill = (w * g_inst.pct) / 100;
        if (fill > 0) {
            uint32_t col = g_inst.failed ? UI_ERR : (g_inst.done ? UI_OK : UI_ACCENT);
            gd_fill_round_rect(x, cy, fill, S(24), S(6), col, RR_ALL);
        }
        gui_text_clipped(x + S(10), cy + S(4), x + w - S(10), g_inst.status,
                         g_inst.pct > 45 ? UI_ACCENT_FG : UI_FG, 1);
    }
    cy += S(34);

    /* 安装日志框 */
    if (draw) {
        gd_fill_round_rect(x, cy, w, S(122), UI_RADIUS_SM, UI_SURFACE2, RR_ALL);
        gd_round_border(x, cy, w, S(122), UI_RADIUS_SM, UI_LINE, UI_SURFACE2);
        for (int i = 0; i < g_inst.log_count && i < 6; i++) {
            int idx = (g_inst.log_count > 6) ? (g_inst.log_count - 6 + i) : i;
            gui_text_clipped(x + S(10), cy + S(8) + i * S(18), x + w - S(10),
                             g_inst.logs[idx], UI_FG2, 1);
        }
    }
    cy += S(130);

    draw_pill_btn(x, cy, S(200), S(34),
                  g_inst.done ? "重新安装 (覆盖目标盘)" : "确认格式化并安装 HBOS",
                  1, g_inst.done ? UI_INFO : UI_OK, HIT_BTN_INSTALL, draw);
}

static void installer_layout(gui_state_t *st, int tx, int ty, int win_w, int win_h, int draw) {
    (void)st;
    ensure_init();
    hit_clear();

    int pad = S(12);
    int hdr_h = S(46);
    int nav_w = S(148);
    int foot_h = S(38);

    if (draw) {
        gd_rect(tx, ty, win_w, win_h, UI_BG);
        gd_vgradient(tx, ty, win_w, hdr_h, UI_SURFACE2, UI_SURFACE);
        gd_rect(tx, ty + hdr_h - 1, win_w, 1, UI_LINE);
        gd_blit_icon(tx + pad, ty + S(9), S(28), ICON_DISK);
        gui_text(tx + pad + S(36), ty + S(7), "HBOS图形安装器", UI_FG, 1);
        gui_text(tx + pad + S(36), ty + S(25),
                 "支持 GPT/MBR 多分区 · ext4 / XFS v5 / ext2 · VirGL + .so/.hko 驱动",
                 UI_DIM, 1);
    }

    int body_y = ty + hdr_h + S(10);
    int body_h = win_h - hdr_h - foot_h - S(22);
    if (body_h < S(180)) body_h = S(180);

    /* 左侧步骤栏 */
    if (draw) {
        gd_fill_round_rect(tx + pad, body_y, nav_w, body_h, UI_RADIUS, UI_SURFACE, RR_ALL);
        gd_round_border(tx + pad, body_y, nav_w, body_h, UI_RADIUS, UI_LINE, UI_SURFACE);
    }
    static const char *const step_names[STEP_N] = {
        "1. 磁盘与分区",
        "2. 文件系统",
        "3. 系统与用户",
        "4. 显卡与驱动",
        "5. 确认并安装"
    };
    for (int i = 0; i < STEP_N; i++) {
        int sy = body_y + S(10) + i * S(38);
        draw_pill_btn(tx + pad + S(10), sy, nav_w - S(20), S(32), step_names[i],
                      g_inst.step == i, UI_ACCENT, HIT_STEP_BASE + i, draw);
    }

    int cx = tx + pad + nav_w + pad;
    int cw = win_w - pad * 3 - nav_w;
    if (cw < S(280)) cw = S(280);
    if (draw) {
        gd_fill_round_rect(cx, body_y, cw, body_h, UI_RADIUS, UI_SURFACE, RR_ALL);
        gd_round_border(cx, body_y, cw, body_h, UI_RADIUS, UI_LINE, UI_SURFACE);
    }

    int ix = cx + S(14), iy = body_y + S(12), iw = cw - S(28), ih = body_h - S(24);
    if (g_inst.step == STEP_DISK) layout_step_disk(ix, iy, iw, ih, draw);
    else if (g_inst.step == STEP_FS) layout_step_fs(ix, iy, iw, draw);
    else if (g_inst.step == STEP_SYS) layout_step_sys(ix, iy, iw, draw);
    else if (g_inst.step == STEP_GPU) layout_step_gpu(ix, iy, iw, draw);
    else layout_step_run(ix, iy, iw, draw);

    /* 底部翻页栏（紧贴内容区下方，确保完整可见） */
    int fy = body_y + body_h + S(6);
    if (g_inst.step > 0) {
        draw_pill_btn(cx, fy, S(92), S(28), "< 上一步", 0, UI_ACCENT, HIT_BTN_PREV, draw);
    }
    if (g_inst.step + 1 < STEP_N) {
        draw_pill_btn(cx + cw - S(104), fy, S(104), S(28), "下一步 >", 1, UI_ACCENT, HIT_BTN_NEXT, draw);
    }
}

static void app_installer_draw(gui_state_t *st, int tx, int ty, int win_w, int win_h) {
    installer_layout(st, tx, ty, win_w, win_h, 1);
}

static void type_into(char *buf, uint32_t cap, int key) {
    uint32_t len = (uint32_t)strlen(buf);
    if (key == '\b' || key == 0x7F) {
        if (len > 0) buf[len - 1] = '\0';
        return;
    }
    if (key >= 32 && key < 127 && len + 1 < cap) {
        buf[len] = (char)key;
        buf[len + 1] = '\0';
    }
}

static int app_installer_key(gui_state_t *st, int key) {
    (void)st;
    ensure_init();
    if (g_inst.step == STEP_SYS && g_inst.edit_field >= 1 && g_inst.edit_field <= 3) {
        if (key == '\t' || key == GUI_KEY_DOWN) {
            g_inst.edit_field = (g_inst.edit_field % 3) + 1;
            return 1;
        }
        if (key == GUI_KEY_UP) {
            g_inst.edit_field = (g_inst.edit_field == 1) ? 3 : g_inst.edit_field - 1;
            return 1;
        }
        if (g_inst.edit_field == 1) type_into(g_inst.plan.hostname, sizeof(g_inst.plan.hostname), key);
        else if (g_inst.edit_field == 2) type_into(g_inst.plan.username, sizeof(g_inst.plan.username), key);
        else type_into(g_inst.plan.timezone, sizeof(g_inst.plan.timezone), key);
        return 1;
    }
    if (key == GUI_KEY_LEFT && g_inst.step > 0) { g_inst.step--; return 1; }
    if (key == GUI_KEY_RIGHT && g_inst.step + 1 < STEP_N) { g_inst.step++; return 1; }
    return 0;
}

static int app_installer_click(gui_state_t *st, int mx, int my,
                               int tx, int ty, int win_w, int win_h) {
    installer_layout(st, tx, ty, win_w, win_h, 0);
    int id = hit_find(mx, my);
    if (!id) return 0;

    if (id >= HIT_STEP_BASE && id < HIT_STEP_BASE + STEP_N) {
        g_inst.step = id - HIT_STEP_BASE;
        g_inst.edit_field = 0;
        return 1;
    }
    if (id == HIT_BTN_PREV && g_inst.step > 0) { g_inst.step--; return 1; }
    if (id == HIT_BTN_NEXT && g_inst.step + 1 < STEP_N) { g_inst.step++; return 1; }
    if (id == HIT_BTN_RESCAN) { inst_rescan(); return 1; }

    if (id == HIT_SCHEME_GPT) {
        g_inst.plan.scheme = PART_SCHEME_GPT;
        inst_plan_rebuild_auto(&g_inst.plan);
        return 1;
    }
    if (id == HIT_SCHEME_MBR) {
        g_inst.plan.scheme = PART_SCHEME_MBR;
        g_inst.plan.with_esp = 0;
        inst_plan_rebuild_auto(&g_inst.plan);
        return 1;
    }
    if (id == HIT_PRESET_SINGLE) {
        g_inst.plan.with_home = 0; g_inst.plan.with_swap = 0; g_inst.plan.with_esp = 0;
        g_inst.plan.root_mib = 0;
        inst_plan_rebuild_auto(&g_inst.plan);
        return 1;
    }
    if (id == HIT_PRESET_HOME) {
        g_inst.plan.with_home = 1; g_inst.plan.with_swap = 0; g_inst.plan.with_esp = 0;
        g_inst.plan.root_mib = (g_inst.disk_mib > 96u) ? (g_inst.disk_mib / 2u) : 0u;
        inst_plan_rebuild_auto(&g_inst.plan);
        return 1;
    }
    if (id == HIT_PRESET_FULL) {
        g_inst.plan.scheme = PART_SCHEME_GPT;
        g_inst.plan.with_esp = 1; g_inst.plan.with_home = 1; g_inst.plan.with_swap = 1;
        g_inst.plan.swap_mib = 16u;
        g_inst.plan.root_mib = (g_inst.disk_mib > 160u) ? ((g_inst.disk_mib - 96u) / 2u) : 0u;
        inst_plan_rebuild_auto(&g_inst.plan);
        return 1;
    }
    if (id == HIT_PART_ADD_HOME) {
        g_inst.plan.with_home = 1;
        if (g_inst.plan.root_mib == 0 && g_inst.disk_mib > 96u)
            g_inst.plan.root_mib = g_inst.disk_mib / 2u;
        inst_plan_rebuild_auto(&g_inst.plan);
        return 1;
    }
    if (id == HIT_PART_ADD_SWAP) {
        g_inst.plan.with_swap = 1;
        g_inst.plan.swap_mib = 16u;
        inst_plan_rebuild_auto(&g_inst.plan);
        return 1;
    }
    if (id >= HIT_PART_DEL_BASE && id < HIT_PART_DEL_BASE + INST_MAX_PARTS) {
        (void)inst_plan_del_part(&g_inst.plan, id - HIT_PART_DEL_BASE);
        return 1;
    }

    if (id >= HIT_FS_BASE && id < HIT_FS_BASE + 4) {
        static const char *const fss[4] = {"ext4", "xfs", "ext2", "fat32"};
        inst_str_set(g_inst.plan.root_fs, sizeof(g_inst.plan.root_fs), fss[id - HIT_FS_BASE]);
        inst_plan_rebuild_auto(&g_inst.plan);
        return 1;
    }
    if (id >= HIT_HOME_FS_BASE && id < HIT_HOME_FS_BASE + 3) {
        static const char *const hfs[3] = {"ext4", "xfs", "ext2"};
        inst_str_set(g_inst.plan.home_fs, sizeof(g_inst.plan.home_fs), hfs[id - HIT_HOME_FS_BASE]);
        inst_plan_rebuild_auto(&g_inst.plan);
        return 1;
    }
    if (id >= HIT_PROF_BASE && id < HIT_PROF_BASE + 4) {
        static const char *const profs[4] = {"kde", "hive", "gnome", "nogui"};
        inst_str_set(g_inst.plan.profile, sizeof(g_inst.plan.profile), profs[id - HIT_PROF_BASE]);
        return 1;
    }
    if (id == HIT_HPT_APT) { inst_str_set(g_inst.plan.hpt_style, sizeof(g_inst.plan.hpt_style), "apt"); return 1; }
    if (id == HIT_HPT_PAC) { inst_str_set(g_inst.plan.hpt_style, sizeof(g_inst.plan.hpt_style), "pacman"); return 1; }
    if (id >= HIT_FIELD_HOST && id <= HIT_FIELD_TZ) {
        g_inst.edit_field = id - HIT_FIELD_HOST + 1;
        return 1;
    }
    if (id >= HIT_GPU_BASE && id < HIT_GPU_BASE + 3) {
        static const char *const gpus[3] = {"linux-gpu-drm", "linux-gpu-virtio", "none"};
        inst_str_set(g_inst.plan.gpu_driver, sizeof(g_inst.plan.gpu_driver), gpus[id - HIT_GPU_BASE]);
        return 1;
    }
    if (id == HIT_BTN_INSTALL) {
        char err[96];
        err[0] = '\0';
        g_inst.installing = 1;
        g_inst.done = 0;
        g_inst.failed = 0;
        g_inst.log_count = 0;
        int rc = inst_execute(&g_inst.plan, gui_progress_cb, NULL, err, sizeof(err));
        g_inst.installing = 0;
        if (rc == 0) {
            g_inst.done = 1;
        } else {
            g_inst.failed = 1;
            inst_str_set(g_inst.status, sizeof(g_inst.status), err[0] ? err : "安装失败");
            inst_push_log(g_inst.status);
        }
        return 1;
    }
    return 0;
}

const gui_app_module_t gui_app_installer = {
    .mode     = GUI_APP_INSTALLER,
    .name     = "安装程序",
    .desc     = "HBOS磁盘分区与系统安装向导",
    .kw       = "install anzhuang partition fenqu disk ext4 xfs gpt mbr",
    .icon     = ICON_DISK,
    .want_w   = 780,
    .want_h   = 510,
    .draw     = app_installer_draw,
    .on_key   = app_installer_key,
    .on_tick  = 0,
    .on_click = app_installer_click,
};
