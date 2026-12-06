/**
 * @file    hpt_policy.c
 * @brief   hpt v2 配置解析、apt/pacman CLI 解析与包源决策实现
 *
 * 与宿主和 HBOS 内核共享，零动态分配，不依赖 libc 以外的系统接口。
 */
#include "hpt_policy.h"

static size_t hp_strlen(const char *s) {
    size_t n = 0;
    while (s && s[n]) n++;
    return n;
}

static int hp_streq(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *b) {
        if (*a != *b) return 0;
        a++; b++;
    }
    return *a == '\0' && *b == '\0';
}

static int hp_starts_with(const char *s, const char *prefix) {
    if (!s || !prefix) return 0;
    while (*prefix) {
        if (*s != *prefix) return 0;
        s++; prefix++;
    }
    return 1;
}

static void hp_copy(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0) return;
    dst[0] = '\0';
    if (!src) return;
    size_t i = 0;
    while (src[i] && i + 1 < cap) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static void hp_trim(char *s) {
    if (!s) return;
    size_t start = 0;
    while (s[start] == ' ' || s[start] == '\t' || s[start] == '\r') start++;
    size_t len = hp_strlen(s + start);
    while (len > 0 && (s[start + len - 1] == ' ' || s[start + len - 1] == '\t' ||
                       s[start + len - 1] == '\r' || s[start + len - 1] == '\n'))
        len--;
    if (start > 0) {
        for (size_t i = 0; i < len; i++) s[i] = s[start + i];
    }
    s[len] = '\0';
}

static hpt_source_t hp_parse_source_name(const char *s) {
    if (hp_streq(s, "debian") || hp_streq(s, "deb") || hp_streq(s, "apt"))
        return HPT_SRC_DEBIAN;
    if (hp_streq(s, "aur") || hp_streq(s, "pacman") || hp_streq(s, "arch"))
        return HPT_SRC_AUR;
    if (hp_streq(s, "hpt") || hp_streq(s, "hbos"))
        return HPT_SRC_HPT;
    return HPT_SRC_NONE;
}

static void hp_parse_sources(const char *val, hpt_config_t *out) {
    hpt_source_t tmp[HPT_MAX_SOURCES];
    int count = 0;
    char tok[32];
    size_t tlen = 0;
    for (size_t i = 0;; i++) {
        char c = val[i];
        if (c == ',' || c == ' ' || c == '\t' || c == '\0') {
            tok[tlen] = '\0';
            if (tlen > 0) {
                hpt_source_t src = hp_parse_source_name(tok);
                if (src != HPT_SRC_NONE && count < HPT_MAX_SOURCES) {
                    int dup = 0;
                    for (int j = 0; j < count; j++)
                        if (tmp[j] == src) dup = 1;
                    if (!dup) tmp[count++] = src;
                }
            }
            tlen = 0;
            if (c == '\0') break;
            continue;
        }
        if (tlen + 1 < sizeof(tok)) tok[tlen++] = c;
    }
    if (count > 0) {
        out->source_count = count;
        for (int i = 0; i < count; i++) out->sources[i] = tmp[i];
    }
}

void hpt_config_defaults(hpt_config_t *out) {
    if (!out) return;
    for (size_t i = 0; i < sizeof(*out); i++) ((unsigned char *)out)[i] = 0;
    out->style = HPT_STYLE_APT;
    out->sources[0] = HPT_SRC_DEBIAN;
    out->sources[1] = HPT_SRC_AUR;
    out->sources[2] = HPT_SRC_HPT;
    out->source_count = 3;
    hp_copy(out->hpt_repo, sizeof(out->hpt_repo), "https://pkg.hbos.local/hpt");
    hp_copy(out->debian_mirror, sizeof(out->debian_mirror), "https://mirrors.tuna.tsinghua.edu.cn/debian");
    hp_copy(out->aur_mirror, sizeof(out->aur_mirror), "https://mirrors.tuna.tsinghua.edu.cn/archlinux");
    out->hkernel_updates = 1;
    out->download_threads = HPT_DEFAULT_DOWNLOAD_THREADS;
}

static int hp_parse_int_clamped(const char *s, int lo, int hi, int fallback) {
    if (!s || !*s) return fallback;
    long v = 0;
    int any = 0;
    for (size_t i = 0; s[i]; i++) {
        if (s[i] < '0' || s[i] > '9') return fallback;
        any = 1;
        v = v * 10 + (s[i] - '0');
        if (v > hi) { v = hi; break; }
    }
    if (!any) return fallback;
    if (v < lo) v = lo;
    if (v > hi) v = hi;
    return (int)v;
}

static int hp_apply_kv(hpt_config_t *out, const char *key, const char *val) {
    if (hp_streq(key, "style")) {
        if (hp_streq(val, "pacman")) { out->style = HPT_STYLE_PACMAN; return 0; }
        if (hp_streq(val, "apt")) { out->style = HPT_STYLE_APT; return 0; }
        return -1;
    }
    if (hp_streq(key, "sources")) {
        hp_parse_sources(val, out);
        return 0;
    }
    if (hp_streq(key, "hpt_repo")) {
        hp_copy(out->hpt_repo, sizeof(out->hpt_repo), val);
        return 0;
    }
    if (hp_streq(key, "debian_mirror")) {
        hp_copy(out->debian_mirror, sizeof(out->debian_mirror), val);
        return 0;
    }
    if (hp_streq(key, "aur_mirror")) {
        hp_copy(out->aur_mirror, sizeof(out->aur_mirror), val);
        return 0;
    }
    if (hp_streq(key, "hkernel_updates")) {
        out->hkernel_updates =
            (hp_streq(val, "1") || hp_streq(val, "true") ||
             hp_streq(val, "yes") || hp_streq(val, "on")) ? 1 : 0;
        return 0;
    }
    if (hp_streq(key, "jobs") || hp_streq(key, "threads") ||
        hp_streq(key, "download_threads")) {
        int n = hp_parse_int_clamped(val, 1, HPT_MAX_DOWNLOAD_THREADS, -1);
        if (n < 0) return -1;
        out->download_threads = n;
        return 0;
    }
    return -1;
}

int hpt_config_set(hpt_config_t *cfg, const char *key, const char *val) {
    if (!cfg || !key || !val) return -1;
    char kbuf[64], vbuf[HPT_MAX_STR];
    hp_copy(kbuf, sizeof(kbuf), key);
    hp_copy(vbuf, sizeof(vbuf), val);
    hp_trim(kbuf);
    hp_trim(vbuf);
    return hp_apply_kv(cfg, kbuf, vbuf);
}

int hpt_config_parse(const char *text, hpt_config_t *out) {
    if (!out) return -1;
    hpt_config_defaults(out);
    if (!text) return 0;

    char line[256];
    size_t lpos = 0;
    for (size_t i = 0;; i++) {
        char c = text[i];
        if (c == '\n' || c == '\0') {
            line[lpos] = '\0';
            hp_trim(line);
            if (line[0] && line[0] != '#' && line[0] != ';' && line[0] != '[') {
                char *eq = NULL;
                for (size_t j = 0; line[j]; j++) {
                    if (line[j] == '=') { eq = &line[j]; break; }
                }
                if (eq) {
                    *eq = '\0';
                    char key[64];
                    char val[HPT_MAX_STR];
                    hp_copy(key, sizeof(key), line);
                    hp_copy(val, sizeof(val), eq + 1);
                    hp_trim(key);
                    hp_trim(val);
                    (void)hp_apply_kv(out, key, val);
                }
            }
            lpos = 0;
            if (c == '\0') break;
            continue;
        }
        if (lpos + 1 < sizeof(line)) line[lpos++] = c;
    }
    return 0;
}

int hpt_parse_cli(const hpt_config_t *cfg, int argc, const char **argv, hpt_cmd_t *out) {
    if (!out || argc < 2 || !argv || !argv[1]) return -1;
    for (size_t i = 0; i < sizeof(*out); i++) ((unsigned char *)out)[i] = 0;
    hpt_style_t style = cfg ? cfg->style : HPT_STYLE_APT;

    const char *verb = argv[1];
    const char *arg2 = (argc >= 3 && argv[2]) ? argv[2] : NULL;

    /* 当配置为 pacman 风格或显式传 -S/-R/-Q 标志时按 pacman 解析 */
    if (style == HPT_STYLE_PACMAN || verb[0] == '-') {
        if (hp_streq(verb, "-Sy") || hp_streq(verb, "-Syy")) {
            out->action = HPT_ACT_UPDATE;
            return 0;
        }
        if (hp_streq(verb, "-Syu") || hp_streq(verb, "-Syyu")) {
            out->action = HPT_ACT_UPGRADE;
            return 0;
        }
        if (hp_streq(verb, "-S")) {
            if (!arg2) return -1;
            out->action = hp_starts_with(arg2, "hkernel") ? HPT_ACT_KERNEL_UPDATE : HPT_ACT_INSTALL;
            out->with_deps = 1;
            hp_copy(out->target, sizeof(out->target), arg2);
            return 0;
        }
        if (hp_streq(verb, "-R") || hp_streq(verb, "-Rs")) {
            if (!arg2) return -1;
            out->action = HPT_ACT_REMOVE;
            out->with_deps = hp_streq(verb, "-Rs") ? 1 : 0;
            hp_copy(out->target, sizeof(out->target), arg2);
            return 0;
        }
        if (hp_streq(verb, "-Ss")) {
            out->action = HPT_ACT_SEARCH;
            if (arg2) hp_copy(out->target, sizeof(out->target), arg2);
            return 0;
        }
        if (hp_streq(verb, "-Q") || hp_streq(verb, "-Qi")) {
            out->action = HPT_ACT_LIST;
            if (arg2) hp_copy(out->target, sizeof(out->target), arg2);
            return 0;
        }
    }

    if (hp_streq(verb, "update")) {
        out->action = HPT_ACT_UPDATE;
        return 0;
    }
    if (hp_streq(verb, "upgrade")) {
        out->action = HPT_ACT_UPGRADE;
        return 0;
    }
    if (hp_streq(verb, "install")) {
        if (!arg2) return -1;
        out->action = hp_starts_with(arg2, "hkernel") ? HPT_ACT_KERNEL_UPDATE : HPT_ACT_INSTALL;
        out->with_deps = 1;
        hp_copy(out->target, sizeof(out->target), arg2);
        return 0;
    }
    if (hp_streq(verb, "kernel-update")) {
        out->action = HPT_ACT_KERNEL_UPDATE;
        out->with_deps = 1;
        hp_copy(out->target, sizeof(out->target), arg2 ? arg2 : "hkernel");
        return 0;
    }
    if (hp_streq(verb, "remove") || hp_streq(verb, "purge")) {
        if (!arg2) return -1;
        out->action = HPT_ACT_REMOVE;
        hp_copy(out->target, sizeof(out->target), arg2);
        return 0;
    }
    if (hp_streq(verb, "search")) {
        out->action = HPT_ACT_SEARCH;
        if (arg2) hp_copy(out->target, sizeof(out->target), arg2);
        return 0;
    }
    if (hp_streq(verb, "list")) {
        out->action = HPT_ACT_LIST;
        if (arg2) hp_copy(out->target, sizeof(out->target), arg2);
        return 0;
    }
    return -1;
}

int hpt_resolve_package(const hpt_config_t *cfg, const char *pkg,
                        const hpt_catalog_t *cat, hpt_plan_t *out) {
    if (!pkg || !pkg[0] || !cat || !cat->exists_in_source || !out) return -1;
    for (size_t i = 0; i < sizeof(*out); i++) ((unsigned char *)out)[i] = 0;

    hpt_config_t def;
    if (!cfg || cfg->source_count <= 0) {
        hpt_config_defaults(&def);
        cfg = &def;
    }

    if (hp_starts_with(pkg, "hkernel-"))
        out->is_hkernel_module = 1;

    for (int i = 0; i < cfg->source_count && i < HPT_MAX_SOURCES; i++) {
        hpt_source_t src = cfg->sources[i];
        if (!cat->exists_in_source(cat->ctx, src, pkg))
            continue;

        out->matched_source = src;
        if (src == HPT_SRC_HPT) {
            out->action = HPT_PLAN_HPT_NATIVE;
            out->need_convert = 0;
            out->need_dep_resolve = 1;
            return 0;
        }
        /* 上游 debian / aur 命中时，检查 hpt 是否已有预编译对应包 */
        if (cat->has_hpt_prebuilt && cat->has_hpt_prebuilt(cat->ctx, pkg, src)) {
            out->action = HPT_PLAN_HPT_PREBUILT;
            out->need_convert = 0;
            out->need_dep_resolve = 1;
        } else {
            out->action = HPT_PLAN_UPSTREAM_CONVERT;
            out->need_convert = 1;
            out->need_dep_resolve = 1;
        }
        return 0;
    }

    out->matched_source = HPT_SRC_NONE;
    out->action = HPT_PLAN_NOT_FOUND;
    return -1;
}
