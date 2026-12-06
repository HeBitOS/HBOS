/**
 * @file    installer.c
 * @brief   archinstall 风格终端交互安装器 (TUI + --auto + --gui)
 */
#include "../block.h"
#include "../fs.h"
#include "../graphics/graphics.h"
#include "../installer_core.h"
#include "../string.h"
#include "../version.h"
#include "tool.h"

extern int get_key(void);

/* ── 给 /dev/hbos-install-req 的窄接口 ────────────────────────────
 *
 * GUI 脚本通过设备写一行命令，内核用 cmd_execute() 执行它（见
 * src/tools/install_req.c）。但"执行了"不等于"装成功了"：参数非法、
 * 没检测到磁盘、格式化失败都会让 cmd_hbos_install 提前 return。
 * 所以这里维护一份**真实结果**，供设备侧回报给 GUI：
 *
 *   0  = inst_execute 成功返回（磁盘真的写完了）
 *  -1  = inst_execute 返回失败（有错误信息）
 *  -2  = 压根没走到 inst_execute（用法错误 / 无可写磁盘 / 非 --auto 路径）
 *
 * 为什么必须区分 -2 与 -1：如果把"没执行"也报成 done，GUI 就会显示
 * "安装完成"，而磁盘上什么都没有 —— 那正是这次要消灭的假实现。 */
static volatile int g_last_result = -2;
static void (*g_progress_sink)(int pct, const char *msg);

/* 定义在本文件后面（TUI 进度打印）；--auto 路径复用它，见 auto_progress_cb。 */
static void tui_progress_cb(int pct, const char *msg, void *ud);

int tool_installer_last_result(void) { return g_last_result; }

void tool_installer_set_progress_sink(void (*sink)(int pct, const char *msg)) {
    g_progress_sink = sink;
}

/** --auto 路径的进度回调：控制台照旧打印，同时转发给设备侧（若有）。 */
static void auto_progress_cb(int pct, const char *msg, void *ud) {
    tui_progress_cb(pct, msg, ud);
    if (g_progress_sink) g_progress_sink(pct, msg);
}

static int tui_read_key(void) {
    int c = get_key();
    if (c == 0x1B) {
        int n1 = get_key();
        if (n1 == '[') {
            int n2 = get_key();
            if (n2 == 'A') return KB_KEY_UP;
            if (n2 == 'B') return KB_KEY_DOWN;
            if (n2 == 'C') return KB_KEY_RIGHT;
            if (n2 == 'D') return KB_KEY_LEFT;
        }
    }
    return c;
}

static void tui_print_u32(uint32_t v) {
    char buf[16];
    int n = 0;
    do { buf[n++] = (char)('0' + (v % 10u)); v /= 10u; } while (v);
    while (n--) console_putchar(buf[n]);
}

static void tui_read_line(const char *prompt, char *out, size_t cap) {
    console_puts(prompt);
    size_t len = 0;
    while (1) {
        int c = get_key();
        if (c == '\r' || c == '\n') { console_putchar('\n'); break; }
        if ((c == '\b' || c == 0x7F) && len > 0) {
            len--;
            console_puts("\b \b");
            continue;
        }
        if (c >= 32 && c < 127 && len + 1 < cap) {
            out[len++] = (char)c;
            console_putchar((char)c);
        }
    }
    out[len] = '\0';
}

static uint32_t tui_parse_u32(const char *s) {
    uint32_t v = 0;
    while (s && *s >= '0' && *s <= '9') { v = v * 10u + (uint32_t)(*s - '0'); s++; }
    return v;
}

static void tui_progress_cb(int pct, const char *msg, void *ud) {
    (void)ud;
    console_puts("  [\x1b[36m");
    if (pct < 10) console_puts("  ");
    else if (pct < 100) console_putchar(' ');
    tui_print_u32((uint32_t)pct);
    console_puts("%\x1b[0m] ");
    console_puts(msg);
    console_putchar('\n');
}

static void str_copy_safe(char *d, size_t cap, const char *s) {
    size_t i = 0;
    for (; i + 1 < cap && s && s[i]; i++) d[i] = s[i];
    d[i] = '\0';
}

static int tui_pick_list(const char *title, const char *const *items, int count, int cur) {
    int sel = cur;
    while (1) {
        console_puts("\x1b[2J\x1b[H");
        console_puts("\x1b[1;36m=== HBOS archinstall :: ");
        console_puts(title);
        console_puts(" ===\x1b[0m\n\n");
        for (int i = 0; i < count; i++) {
            console_puts(i == sel ? "  \x1b[7;36m > " : "    ");
            console_puts(items[i]);
            console_puts(i == sel ? " \x1b[0m\n" : "\n");
        }
        console_puts("\n\x1b[90m[↑/↓ or j/k] 移动   [Enter] 确认   [Esc/q] 返回\x1b[0m\n");
        int k = tui_read_key();
        if (k == KB_KEY_UP || k == 'k' || k == 'w') {
            sel = (sel > 0) ? sel - 1 : count - 1;
        } else if (k == KB_KEY_DOWN || k == 'j' || k == 's') {
            sel = (sel + 1) % count;
        } else if (k == '\r' || k == '\n' || k == ' ') {
            return sel;
        } else if (k == 0x1B || k == 'q') {
            return cur;
        }
    }
}

static void tui_partition_menu(inst_plan_t *plan) {
    while (1) {
        console_puts("\x1b[2J\x1b[H");
        console_puts("\x1b[1;36m=== 分区编辑器 (");
        console_puts(partition_scheme_name(plan->scheme));
        console_puts(", ");
        tui_print_u32((uint32_t)(plan->disk_sectors / 2048ULL));
        console_puts(" MiB) ===\x1b[0m\n\n");
        console_puts("  #   StartLBA   SizeMiB   Type      Mount\n");
        console_puts("  ------------------------------------------------\n");
        for (int i = 0; i < plan->part_count; i++) {
            console_puts("  ");
            tui_print_u32((uint32_t)(i + 1));
            console_puts("   ");
            tui_print_u32((uint32_t)plan->parts[i].part.start_lba);
            console_puts("       ");
            tui_print_u32((uint32_t)(plan->parts[i].part.sectors / 2048ULL));
            console_puts(" MiB   ");
            console_puts(plan->parts[i].fs);
            console_puts("      ");
            console_puts(plan->parts[i].mountpoint);
            console_putchar('\n');
        }
        console_puts("\n  [g] GPT   [m] MBR   [1] 单分区   [2] / + /home   [3] EFI+Swap+/home\n");
        console_puts("  [a] 添加自定义分区   [d] 删除最后一个可选分区   [q/Enter] 返回\n");
        int k = tui_read_key();
        if (k == 'g') { plan->scheme = PART_SCHEME_GPT; inst_plan_rebuild_auto(plan); }
        else if (k == 'm') { plan->scheme = PART_SCHEME_MBR; plan->with_esp = 0; inst_plan_rebuild_auto(plan); }
        else if (k == '1') { plan->with_home = 0; plan->with_swap = 0; plan->with_esp = 0; plan->root_mib = 0; inst_plan_rebuild_auto(plan); }
        else if (k == '2') { plan->with_home = 1; plan->with_swap = 0; plan->with_esp = 0; plan->root_mib = (uint32_t)(plan->disk_sectors / 4096ULL); inst_plan_rebuild_auto(plan); }
        else if (k == '3') { plan->scheme = PART_SCHEME_GPT; plan->with_esp = 1; plan->with_home = 1; plan->with_swap = 1; plan->swap_mib = 16; plan->root_mib = (uint32_t)(plan->disk_sectors / 4096ULL); inst_plan_rebuild_auto(plan); }
        else if (k == 'a') {
            char mib_s[16], fs_s[12], mp_s[16];
            tui_read_line("  分区大小 (MiB): ", mib_s, sizeof(mib_s));
            tui_read_line("  文件系统 (ext4/xfs/ext2/fat32/swap): ", fs_s, sizeof(fs_s));
            tui_read_line("  挂载点 (/home /data [SWAP]): ", mp_s, sizeof(mp_s));
            (void)inst_plan_add_part(plan, tui_parse_u32(mib_s), fs_s, mp_s, "CUSTOM");
        } else if (k == 'd' && plan->part_count > 1) {
            (void)inst_plan_del_part(plan, plan->part_count - 1);
        } else if (k == 'q' || k == '\r' || k == '\n' || k == 0x1B) {
            return;
        }
    }
}

static void run_tui_installer(void) {
    uint64_t secs = 262144ULL;
    int disk_ok = (block_init() == 0);
    if (disk_ok && block_sector_count() >= 8192u) secs = block_sector_count();
    inst_plan_t plan;
    inst_plan_init_default(&plan, secs);

    int sel = 0;
    const int n_items = 9;
    while (1) {
        console_puts("\x1b[2J\x1b[H");
        console_puts("\x1b[1;36m┌──────────────────────────────────────────────────────────┐\n");
        console_puts("│  HBOS archinstall 安装向导  (");
        console_puts(HBOS_VERSION_REL);
        console_puts(")               │\n");
        console_puts("└──────────────────────────────────────────────────────────┘\x1b[0m\n");
        if (!disk_ok) console_puts("  \x1b[33m[注意] 未检测到 AHCI/NVMe 磁盘（挂载磁盘后可执行写入）\x1b[0m\n");

        const char *labels[9] = {
            "Disk layout & Partitioning",
            "Root Filesystem",
            "Hostname",
            "User Account",
            "Timezone",
            "Desktop Profile",
            "GPU / Linux Driver Module",
            "HPT Package Style",
            "[ Install Now ]"
        };
        for (int i = 0; i < n_items; i++) {
            console_puts(i == sel ? "  \x1b[7;36m > " : "    ");
            console_puts(labels[i]);
            if (i < 8) console_puts(" : ");
            if (i == 0) {
                console_puts(partition_scheme_name(plan.scheme));
                console_puts(" (");
                tui_print_u32((uint32_t)plan.part_count);
                console_puts(" parts)");
            } else if (i == 1) console_puts(plan.root_fs);
            else if (i == 2) console_puts(plan.hostname);
            else if (i == 3) console_puts(plan.username);
            else if (i == 4) console_puts(plan.timezone);
            else if (i == 5) console_puts(plan.profile);
            else if (i == 6) console_puts(plan.gpu_driver);
            else if (i == 7) console_puts(plan.hpt_style);
            console_puts(i == sel ? " \x1b[0m\n" : "\n");
        }
        console_puts("\n\x1b[90m[↑/↓] 选择  [Enter] 配置/执行  [q] 退出\x1b[0m\n");

        int k = tui_read_key();
        if (k == KB_KEY_UP || k == 'k' || k == 'w') { sel = (sel > 0) ? sel - 1 : n_items - 1; continue; }
        if (k == KB_KEY_DOWN || k == 'j' || k == 's') { sel = (sel + 1) % n_items; continue; }
        if (k == 'q' || k == 0x1B) return;
        if (k != '\r' && k != '\n' && k != ' ') continue;

        if (sel == 0) {
            tui_partition_menu(&plan);
        } else if (sel == 1) {
            static const char *const opts[4] = {"ext4", "xfs", "ext2", "fat32"};
            int idx = tui_pick_list("Root Filesystem", opts, 4, 0);
            str_copy_safe(plan.root_fs, sizeof(plan.root_fs), opts[idx]);
            inst_plan_rebuild_auto(&plan);
        } else if (sel == 2) {
            char v[32]; tui_read_line("  Hostname: ", v, sizeof(v));
            if (v[0]) str_copy_safe(plan.hostname, sizeof(plan.hostname), v);
        } else if (sel == 3) {
            char v[32]; tui_read_line("  Username: ", v, sizeof(v));
            if (v[0]) str_copy_safe(plan.username, sizeof(plan.username), v);
        } else if (sel == 4) {
            char v[40]; tui_read_line("  Timezone (e.g. Asia/Shanghai): ", v, sizeof(v));
            if (v[0]) str_copy_safe(plan.timezone, sizeof(plan.timezone), v);
        } else if (sel == 5) {
            static const char *const profs[4] = {"kde", "hive", "gnome", "nogui"};
            int idx = tui_pick_list("Desktop Profile", profs, 4, 0);
            str_copy_safe(plan.profile, sizeof(plan.profile), profs[idx]);
        } else if (sel == 6) {
            static const char *const gpus[3] = {"linux-gpu-drm", "linux-gpu-virtio", "none"};
            int idx = tui_pick_list("GPU / Linux Driver", gpus, 3, 0);
            str_copy_safe(plan.gpu_driver, sizeof(plan.gpu_driver), gpus[idx]);
        } else if (sel == 7) {
            static const char *const hpts[2] = {"apt", "pacman"};
            int idx = tui_pick_list("HPT Style", hpts, 2, 0);
            str_copy_safe(plan.hpt_style, sizeof(plan.hpt_style), hpts[idx]);
        } else if (sel == 8) {
            console_puts("\n\x1b[1;32m[INSTALL] 开始安装 HBOS...\x1b[0m\n");
            char err[96]; err[0] = '\0';
            if (inst_execute(&plan, tui_progress_cb, NULL, err, sizeof(err)) < 0) {
                console_puts("\x1b[31m[INSTALL] 失败: ");
                console_puts(err[0] ? err : "未知错误");
                console_puts("\x1b[0m\n");
            } else {
                console_puts("\x1b[32m[INSTALL] 磁盘安装成功，可运行 reboot 启动！\x1b[0m\n");
            }
            console_puts("按任意键返回...");
            (void)get_key();
            return;
        }
    }
}

static void cmd_hbos_install(int argc, char **argv) {
    /* 默认"没执行安装"：只有真正调用 inst_execute 的分支才会改写它。
     * 设备侧（/dev/hbos-install-req）靠它区分"装完了"和"只是命令跑完了"。 */
    g_last_result = -2;
    int auto_mode = 0;
    const char *fs_kind = "ext4";
    const char *scheme_s = "gpt";
    const char *profile = "hive";
    const char *hpt_style = "apt";
    const char *gpu = "linux-gpu-drm";
    const char *net_url = NULL;
    const char *hostname = "hbos-workstation";
    const char *user = "hbos";
    uint32_t root_mib = 0, home_mib = 0, swap_mib = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--gui") == 0) {
#if HBOS_ENABLE_GUI
            cmd_execute("gui --installer");
            return;
#else
            console_puts("hbos-install: GUI disabled in nogui build\n");
            return;
#endif
        } else if (strcmp(argv[i], "--auto") == 0) {
            auto_mode = 1;
        } else if (strcmp(argv[i], "--fs") == 0 && i + 1 < argc) {
            fs_kind = argv[++i];
        } else if (strcmp(argv[i], "--scheme") == 0 && i + 1 < argc) {
            scheme_s = argv[++i];
        } else if (strcmp(argv[i], "--profile") == 0 && i + 1 < argc) {
            profile = argv[++i];
        } else if (strcmp(argv[i], "--hpt-style") == 0 && i + 1 < argc) {
            hpt_style = argv[++i];
        } else if (strcmp(argv[i], "--gpu") == 0 && i + 1 < argc) {
            gpu = argv[++i];
        } else if (strcmp(argv[i], "--net-url") == 0 && i + 1 < argc) {
            net_url = argv[++i];
        } else if (strcmp(argv[i], "--hostname") == 0 && i + 1 < argc) {
            hostname = argv[++i];
        } else if (strcmp(argv[i], "--user") == 0 && i + 1 < argc) {
            user = argv[++i];
        } else if (strcmp(argv[i], "--root-mib") == 0 && i + 1 < argc) {
            root_mib = tui_parse_u32(argv[++i]);
        } else if ((strcmp(argv[i], "--data-mib") == 0 || strcmp(argv[i], "--home-mib") == 0) && i + 1 < argc) {
            home_mib = tui_parse_u32(argv[++i]);
        } else if (strcmp(argv[i], "--swap-mib") == 0 && i + 1 < argc) {
            swap_mib = tui_parse_u32(argv[++i]);
        } else {
            console_puts("usage: hbos-install [--gui | --auto --scheme gpt|mbr --fs ext4|xfs|ext2|fat32 --root-mib N --home-mib N --swap-mib N --profile kde|hive|gnome|nogui --gpu linux-gpu-drm|linux-gpu-virtio|none --hpt-style apt|pacman --hostname NAME --user USER --net-url URL]\n");
            return;
        }
    }

    if (!auto_mode) {
        run_tui_installer();
        return;
    }

    if (strcmp(fs_kind, "ext2") != 0 && strcmp(fs_kind, "ext4") != 0 &&
        strcmp(fs_kind, "xfs") != 0 && strcmp(fs_kind, "fat32") != 0) {
        console_puts("hbos-install: --fs must be ext4, xfs, ext2 or fat32\n");
        return;
    }
    if (strcmp(hpt_style, "apt") != 0 && strcmp(hpt_style, "pacman") != 0) {
        console_puts("hbos-install: --hpt-style must be apt or pacman\n");
        return;
    }

    if (block_init() < 0) {
        console_puts("\x1b[31m[INSTALL] 未检测到可写硬盘\x1b[0m\n");
        return;
    }
    inst_plan_t plan;
    inst_plan_init_default(&plan, block_sector_count());
    plan.scheme = (strcmp(scheme_s, "mbr") == 0) ? PART_SCHEME_MBR : PART_SCHEME_GPT;
    str_copy_safe(plan.root_fs, sizeof(plan.root_fs), fs_kind);
    str_copy_safe(plan.profile, sizeof(plan.profile), profile);
    str_copy_safe(plan.hpt_style, sizeof(plan.hpt_style), hpt_style);
    str_copy_safe(plan.gpu_driver, sizeof(plan.gpu_driver), gpu);
    str_copy_safe(plan.hostname, sizeof(plan.hostname), hostname);
    str_copy_safe(plan.username, sizeof(plan.username), user);
    if (net_url) str_copy_safe(plan.net_url, sizeof(plan.net_url), net_url);
    plan.root_mib = root_mib;
    if (home_mib > 0) { plan.with_home = 1; plan.home_mib = home_mib; }
    if (swap_mib > 0) { plan.with_swap = 1; plan.swap_mib = swap_mib; }
    inst_plan_rebuild_auto(&plan);

    char err[96]; err[0] = '\0';
    if (inst_execute(&plan, auto_progress_cb, NULL, err, sizeof(err)) < 0) {
        g_last_result = -1;
        console_puts("\x1b[31m[INSTALL] 失败: ");
        console_puts(err[0] ? err : "未知错误");
        console_puts("\x1b[0m\n");
    } else {
        g_last_result = 0;
    }
}

void tool_installer_init(void) {
    static const command_t c_inst = {
        "hbos-install", CMD_GROUP_SYSTEM,
        "HBOS archinstall TUI / GUI / automated disk installer",
        "hbos-install [--gui | --auto --scheme gpt|mbr --fs ext4|xfs|ext2|fat32 ...]",
        cmd_hbos_install
    };
    cmd_register(&c_inst);
}
