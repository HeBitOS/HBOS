/**
 * @file    boot_profile.c
 * @brief   /etc/hbos-profile → 启动会话的解析与降级规则（纯函数实现）
 *
 * 本文件刻意不 include <string.h>、不碰 VFS、不打印任何东西：
 *   · 宿主机单测可以直接 `gcc tests/host/test_boot_profile.c src/boot_profile.c`
 *     编起来跑，不需要 hbos_shim.h 那套符号改名，也不需要文件系统替身；
 *   · 启动路径只拿到"会话 + 说明"，自己决定打印到串口还是控制台。
 *
 * 降级表（**这是本文件的全部契约**，改之前先看 tests/host/test_boot_profile.c）：
 *
 *   profile   GUI 构建 + KDE 在   GUI 构建 + KDE 缺   no-GUI 构建
 *   -------   -----------------   ---------------   ------------
 *   kde       KDE                 HIVE + 提示        SHELL + 提示
 *   hive      HIVE                HIVE               SHELL + 提示
 *   gnome     HIVE + 提示(1)      HIVE + 提示(1)     SHELL + 提示(1)
 *   nogui     SHELL               SHELL              SHELL
 *   空/未知   NONE（沿用原启动选择，不做任何改变）
 *
 * (1) rootfs 里根本没有 GNOME Shell —— 安装器 UI 上那个 "GNOME Shell" 选项
 *     从一开始就只是写了个字符串。既然接不上，就**必须**明确降级并打印，
 *     不能静默当成 hive 启动（那正是这次要修的"假实现"）。
 */
#include "boot_profile.h"

/* ── 极小的字符串工具（避免引入内核 string.h，见文件头） ─────────── */

static void bp_copy(char *dst, uint32_t cap, const char *src) {
    uint32_t i = 0;
    if (!dst || cap == 0) return;
    if (src) {
        for (; i + 1 < cap && src[i]; i++) dst[i] = src[i];
    }
    dst[i] = '\0';
}

static void bp_append(char *dst, uint32_t cap, const char *src) {
    uint32_t pos = 0;
    if (!dst || !src || cap == 0) return;
    while (pos + 1 < cap && dst[pos]) pos++;
    for (uint32_t i = 0; src[i] && pos + 1 < cap; i++) dst[pos++] = src[i];
    dst[pos] = '\0';
}

static int bp_is_space(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f';
}

static char bp_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

/**
 * @brief 取出第一行（去掉注释与首尾空白）并转小写
 *
 * 允许的输入形态：`kde`、`KDE\n`、`  gnome  `、`kde\r\n`、`kde # 桌面`。
 * 注释用 '#' 起头（与 /etc 下其它 HBOS 配置一致），行内 '#' 之后一律丢弃。
 */
static void bp_normalize(const char *raw, char *out, uint32_t cap) {
    uint32_t n = 0;
    out[0] = '\0';
    if (!raw || cap == 0) return;

    const char *p = raw;
    while (*p && bp_is_space(*p)) p++;          /* 跳过开头空白/空行 */
    while (*p && *p != '#' && *p != '\n' && *p != '\r' && n + 1 < cap)
        out[n++] = bp_lower(*p++);
    out[n] = '\0';
    while (n > 0 && bp_is_space(out[n - 1])) out[--n] = '\0';
}

static int bp_equals(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == '\0' && *b == '\0';
}

/* ── 公开接口 ──────────────────────────────────────────────────── */

const char *boot_profile_session_name(boot_session_t session) {
    switch (session) {
        case BOOT_SESSION_KDE:   return "kde";
        case BOOT_SESSION_HIVE:  return "hive";
        case BOOT_SESSION_SHELL: return "shell";
        case BOOT_SESSION_NONE:
        default:                 return "none";
    }
}

const char *boot_profile_session_command(boot_session_t session) {
    switch (session) {
        case BOOT_SESSION_KDE:  return "kde";
        case BOOT_SESSION_HIVE: return "hive";
        case BOOT_SESSION_SHELL:
        case BOOT_SESSION_NONE:
        default:                return 0;
    }
}

/** 记录"降级"：填 note 并置 fallback 标志。 */
static void bp_fallback(boot_profile_plan_t *out, boot_session_t to,
                        const char *why) {
    out->session = to;
    out->fallback = 1;
    bp_copy(out->note, BOOT_PROFILE_NOTE_MAX, "[profile] ");
    bp_append(out->note, BOOT_PROFILE_NOTE_MAX, out->requested);
    bp_append(out->note, BOOT_PROFILE_NOTE_MAX, " 未安装（");
    bp_append(out->note, BOOT_PROFILE_NOTE_MAX, why);
    bp_append(out->note, BOOT_PROFILE_NOTE_MAX, "），回退到 ");
    bp_append(out->note, BOOT_PROFILE_NOTE_MAX, boot_profile_session_name(to));
}

int boot_profile_resolve(const char *raw, const boot_profile_env_t *env,
                         boot_profile_plan_t *out) {
    if (!env || !out) return -1;

    out->session = BOOT_SESSION_NONE;
    out->fallback = 0;
    out->requested[0] = '\0';
    out->note[0] = '\0';
    bp_normalize(raw, out->requested, (uint32_t)sizeof(out->requested));

    if (out->requested[0] == '\0') {
        /* 没有 profile 文件（live ISO / 老安装介质）→ 完全不干预启动选择。 */
        return 0;
    }

    if (bp_equals(out->requested, "kde")) {
        if (env->gui_build && env->kde_available) {
            out->session = BOOT_SESSION_KDE;
            return 0;
        }
        if (!env->gui_build) {
            bp_fallback(out, BOOT_SESSION_SHELL, "本内核是 no-GUI 构建");
        } else {
            bp_fallback(out, BOOT_SESSION_HIVE,
                        "缺 /etc/hbos-autostart 或 /etc/hbos-kde-auto");
        }
        return 0;
    }

    if (bp_equals(out->requested, "hive")) {
        if (env->gui_build) {
            out->session = BOOT_SESSION_HIVE;
        } else {
            bp_fallback(out, BOOT_SESSION_SHELL, "本内核是 no-GUI 构建");
        }
        return 0;
    }

    if (bp_equals(out->requested, "gnome")) {
        /* 两个分支都是降级：rootfs 里没有 GNOME Shell，这不是"暂时没测到"，
         * 而是这个发行版里根本没有这个桌面。 */
        if (env->gui_build) {
            bp_fallback(out, BOOT_SESSION_HIVE, "rootfs 无 GNOME Shell");
        } else {
            bp_fallback(out, BOOT_SESSION_SHELL, "rootfs 无 GNOME Shell");
        }
        return 0;
    }

    if (bp_equals(out->requested, "nogui") || bp_equals(out->requested, "shell") ||
        bp_equals(out->requested, "tty")) {
        out->session = BOOT_SESSION_SHELL;
        return 0;
    }

    /* 未知取值：不猜、不覆盖用户的启动选择，只提示一句。 */
    out->session = BOOT_SESSION_NONE;
    bp_copy(out->note, BOOT_PROFILE_NOTE_MAX, "[profile] 未知取值 '");
    bp_append(out->note, BOOT_PROFILE_NOTE_MAX, out->requested);
    bp_append(out->note, BOOT_PROFILE_NOTE_MAX,
              "'，按默认启动选择处理（可用 kde/hive/gnome/nogui）");
    return 0;
}
