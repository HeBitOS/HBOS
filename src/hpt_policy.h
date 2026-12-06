/**
 * @file    hpt_policy.h
 * @brief   hpt v2 配置解析、apt/pacman 命令映射与三层源查找决策引擎
 *
 * @layer   user
 * @owner   src/
 * @stable  internal
 *
 * 索引头文件
 *   宏    HPT_MAX_SOURCES               软件源优先级列表最大长度
 *         HPT_MAX_STR                   配置路径/包名字符串容量
 *         HPT_DEFAULT_DOWNLOAD_THREADS  默认并发下载线程数
 *         HPT_MAX_DOWNLOAD_THREADS      并发下载线程数上限
 *   类型  hpt_style_t          命令行风格枚举（apt 或 pacman）
 *         hpt_source_t         软件源类型枚举（debian / aur / hpt）
 *         hpt_action_t         解析后的动作枚举（update / install / kernel-update 等）
 *         hpt_plan_action_t    查找决策动作枚举（预编译直装 / 上游转换 / 原生包）
 *         hpt_config_t         /etc/hpt.d/config 配置结构
 *         hpt_cmd_t            解析后的命令行请求结构
 *         hpt_catalog_t        外部目录探针回调表
 *         hpt_plan_t           包查找与安装策略计划结果
 *   函数  hpt_config_defaults  填充默认 hpt 配置（apt 风格 + debian,aur,hpt）
 *         hpt_config_parse     解析 /etc/hpt.d/config 文本配置
 *         hpt_config_set       更新单个配置键值（含并发下载线程数）
 *         hpt_parse_cli        按 apt 或 pacman 风格解析 CLI 参数
 *         hpt_resolve_package  执行 debian -> aur -> hpt 与 hpt 预编译决策流
 */
#ifndef HBOS_HPT_POLICY_H
#define HBOS_HPT_POLICY_H

#include <stddef.h>

#define HPT_MAX_SOURCES 4
#define HPT_MAX_STR     128
#define HPT_DEFAULT_DOWNLOAD_THREADS 4
#define HPT_MAX_DOWNLOAD_THREADS     16

typedef enum {
    HPT_STYLE_APT = 0,
    HPT_STYLE_PACMAN = 1
} hpt_style_t;

typedef enum {
    HPT_SRC_NONE = 0,
    HPT_SRC_DEBIAN = 1,
    HPT_SRC_AUR = 2,
    HPT_SRC_HPT = 3
} hpt_source_t;

typedef enum {
    HPT_ACT_NONE = 0,
    HPT_ACT_UPDATE,
    HPT_ACT_UPGRADE,
    HPT_ACT_INSTALL,
    HPT_ACT_REMOVE,
    HPT_ACT_SEARCH,
    HPT_ACT_LIST,
    HPT_ACT_KERNEL_UPDATE
} hpt_action_t;

typedef enum {
    HPT_PLAN_NOT_FOUND = 0,
    HPT_PLAN_HPT_PREBUILT = 1,
    HPT_PLAN_UPSTREAM_CONVERT = 2,
    HPT_PLAN_HPT_NATIVE = 3
} hpt_plan_action_t;

typedef struct {
    hpt_style_t style;
    hpt_source_t sources[HPT_MAX_SOURCES];
    int source_count;
    char hpt_repo[HPT_MAX_STR];
    char debian_mirror[HPT_MAX_STR];
    char aur_mirror[HPT_MAX_STR];
    int hkernel_updates;
    int download_threads;
} hpt_config_t;

typedef struct {
    hpt_action_t action;
    char target[HPT_MAX_STR];
    int with_deps;
} hpt_cmd_t;

typedef struct {
    int (*exists_in_source)(void *ctx, hpt_source_t src, const char *pkg);
    int (*has_hpt_prebuilt)(void *ctx, const char *pkg, hpt_source_t upstream_src);
    void *ctx;
} hpt_catalog_t;

typedef struct {
    hpt_source_t matched_source;
    hpt_plan_action_t action;
    int need_convert;
    int need_dep_resolve;
    int is_hkernel_module;
} hpt_plan_t;

void hpt_config_defaults(hpt_config_t *out);
int hpt_config_parse(const char *text, hpt_config_t *out);
int hpt_config_set(hpt_config_t *cfg, const char *key, const char *val);
int hpt_parse_cli(const hpt_config_t *cfg, int argc, const char **argv, hpt_cmd_t *out);
int hpt_resolve_package(const hpt_config_t *cfg, const char *pkg,
                        const hpt_catalog_t *cat, hpt_plan_t *out);

#endif
