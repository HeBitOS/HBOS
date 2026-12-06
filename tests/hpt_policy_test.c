#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "hpt_policy.h"

typedef struct {
    const char *pkg;
    int in_debian;
    int in_aur;
    int in_hpt;
    int prebuilt_in_hpt;
} mock_entry_t;

static const mock_entry_t k_catalog[] = {
    {"nginx", 1, 1, 1, 1},          /* debian 命中 + hpt 有预编译 -> HPT_PLAN_HPT_PREBUILT */
    {"hydrooj", 0, 1, 0, 0},        /* debian 无, aur 命中, hpt 无预编译 -> UPSTREAM_CONVERT */
    {"raw-deb-only", 1, 0, 0, 0},   /* 仅 debian 有且 hpt 无预编译 -> UPSTREAM_CONVERT */
    {"hbos-tui", 0, 0, 1, 0},       /* 仅 hpt 源 -> HPT_PLAN_HPT_NATIVE */
    {"hkernel-drm-virgl", 0, 0, 1, 0},
};

static const mock_entry_t *find_mock(const char *pkg) {
    for (size_t i = 0; i < sizeof(k_catalog) / sizeof(k_catalog[0]); i++) {
        if (strcmp(k_catalog[i].pkg, pkg) == 0) return &k_catalog[i];
    }
    return NULL;
}

static int mock_exists(void *ctx, hpt_source_t src, const char *pkg) {
    (void)ctx;
    const mock_entry_t *e = find_mock(pkg);
    if (!e) return 0;
    if (src == HPT_SRC_DEBIAN) return e->in_debian;
    if (src == HPT_SRC_AUR) return e->in_aur;
    if (src == HPT_SRC_HPT) return e->in_hpt;
    return 0;
}

static int mock_prebuilt(void *ctx, const char *pkg, hpt_source_t upstream) {
    (void)ctx;
    (void)upstream;
    const mock_entry_t *e = find_mock(pkg);
    return e ? e->prebuilt_in_hpt : 0;
}

int main(void) {
    hpt_config_t cfg;
    hpt_config_defaults(&cfg);
    assert(cfg.style == HPT_STYLE_APT);
    assert(cfg.source_count == 3);
    assert(cfg.sources[0] == HPT_SRC_DEBIAN);
    assert(cfg.sources[1] == HPT_SRC_AUR);
    assert(cfg.sources[2] == HPT_SRC_HPT);

    const char *conf_txt =
        "# /etc/hpt.d/config\n"
        "style = pacman\n"
        "sources = debian, aur, hpt\n"
        "hpt_repo = http://10.0.2.2:8088/hpt\n"
        "hkernel_updates = true\n";
    assert(hpt_config_parse(conf_txt, &cfg) == 0);
    assert(cfg.style == HPT_STYLE_PACMAN);
    assert(strcmp(cfg.hpt_repo, "http://10.0.2.2:8088/hpt") == 0);
    assert(cfg.hkernel_updates == 1);

    /* CLI: pacman style + apt style */
    hpt_cmd_t cmd;
    const char *av1[] = {"hpt", "-Sy"};
    assert(hpt_parse_cli(&cfg, 2, av1, &cmd) == 0);
    assert(cmd.action == HPT_ACT_UPDATE);

    const char *av2[] = {"hpt", "-S", "nginx"};
    assert(hpt_parse_cli(&cfg, 3, av2, &cmd) == 0);
    assert(cmd.action == HPT_ACT_INSTALL && strcmp(cmd.target, "nginx") == 0);

    const char *av3[] = {"hpt", "-S", "hkernel-drm-virgl"};
    assert(hpt_parse_cli(&cfg, 3, av3, &cmd) == 0);
    assert(cmd.action == HPT_ACT_KERNEL_UPDATE);

    hpt_config_t apt_cfg;
    hpt_config_defaults(&apt_cfg);
    const char *av4[] = {"hpt", "install", "hydrooj"};
    assert(hpt_parse_cli(&apt_cfg, 3, av4, &cmd) == 0);
    assert(cmd.action == HPT_ACT_INSTALL && strcmp(cmd.target, "hydrooj") == 0);

    const char *av5[] = {"hpt", "kernel-update"};
    assert(hpt_parse_cli(&apt_cfg, 2, av5, &cmd) == 0);
    assert(cmd.action == HPT_ACT_KERNEL_UPDATE);

    /* 三层查找 + 预编译/转换决策流 */
    hpt_catalog_t cat = {mock_exists, mock_prebuilt, NULL};
    hpt_plan_t plan;

    assert(hpt_resolve_package(&apt_cfg, "nginx", &cat, &plan) == 0);
    assert(plan.matched_source == HPT_SRC_DEBIAN);
    assert(plan.action == HPT_PLAN_HPT_PREBUILT);
    assert(plan.need_convert == 0);
    assert(plan.need_dep_resolve == 1);

    assert(hpt_resolve_package(&apt_cfg, "hydrooj", &cat, &plan) == 0);
    assert(plan.matched_source == HPT_SRC_AUR);
    assert(plan.action == HPT_PLAN_UPSTREAM_CONVERT);
    assert(plan.need_convert == 1);
    assert(plan.need_dep_resolve == 1);

    assert(hpt_resolve_package(&apt_cfg, "raw-deb-only", &cat, &plan) == 0);
    assert(plan.matched_source == HPT_SRC_DEBIAN);
    assert(plan.action == HPT_PLAN_UPSTREAM_CONVERT);
    assert(plan.need_convert == 1);

    assert(hpt_resolve_package(&apt_cfg, "hbos-tui", &cat, &plan) == 0);
    assert(plan.matched_source == HPT_SRC_HPT);
    assert(plan.action == HPT_PLAN_HPT_NATIVE);
    assert(plan.need_convert == 0);

    assert(hpt_resolve_package(&apt_cfg, "hkernel-drm-virgl", &cat, &plan) == 0);
    assert(plan.is_hkernel_module == 1);
    assert(plan.action == HPT_PLAN_HPT_NATIVE);

    assert(hpt_resolve_package(&apt_cfg, "nonexistent", &cat, &plan) < 0);
    assert(plan.action == HPT_PLAN_NOT_FOUND);

    assert(cfg.download_threads == HPT_DEFAULT_DOWNLOAD_THREADS);
    assert(hpt_config_set(&cfg, "jobs", "8") == 0);
    assert(cfg.download_threads == 8);
    assert(cfg.style == HPT_STYLE_PACMAN); /* preserved across hpt_config_set */
    assert(hpt_config_set(&cfg, "threads", "99") == 0);
    assert(cfg.download_threads == HPT_MAX_DOWNLOAD_THREADS);
    assert(hpt_config_set(&cfg, "jobs", "bad") < 0);

    printf("hpt_policy_test PASS\n");
    return 0;
}
