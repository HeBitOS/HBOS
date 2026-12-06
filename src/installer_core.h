/**
 * @file    installer_core.h
 * @brief   archinstall 风格跨界面共享安装引擎（分区规划、格式化、GRUB、系统配置）
 *
 * @layer   tools
 * @owner   src/
 * @stable  internal
 *
 * 依赖    <stdint.h>, "partition.h"
 * 被依赖  src/tools/installer.c, src/gui/apps/app_installer.c
 *
 * 索引头文件
 *   宏    INST_MAX_PARTS      最大分区规划槽位数
 *   类型  inst_part_spec_t    单个分区格式化与挂载描述
 *         inst_plan_t         完整装机方案（方案/分区/桌面/显卡/账户）
 *         inst_progress_fn    安装进度与日志回调
 *   函数  inst_plan_init_default  初始化默认安装方案（GPT + ext4 + VirGL）
 *         inst_plan_rebuild_auto  按当前 MiB/布局选项重建分区表预览
 *         inst_plan_add_part      添加自定义分区条目
 *         inst_plan_del_part      删除指定索引分区条目
 *         inst_execute            执行分区、格式化、写 GRUB、拷贝内核与配置
 */
#ifndef HBOS_INSTALLER_CORE_H
#define HBOS_INSTALLER_CORE_H

#include <stdint.h>
#include "partition.h"

#define INST_MAX_PARTS 8

typedef struct {
    partition_plan_entry_t part;
    char fs[64];          /* "ext4" / "xfs" / "ext2" / "fat32" / "swap" / "biosboot" *//*之后还要增加，所以预留一些空间*/
    char mountpoint[96];  /* "/" / "/home" / "/boot/efi" / "[SWAP]" / "none" */
    char label[96];
} inst_part_spec_t;

typedef struct {
    uint64_t disk_sectors;
    uint8_t  scheme;         /* PART_SCHEME_GPT / PART_SCHEME_MBR */
    uint8_t  with_esp;
    uint8_t  with_home;
    uint8_t  with_swap;
    char     root_fs[64];    /* "ext4" / "xfs" / "ext2" / "fat32" */
    char     home_fs[64];    /* "ext4" / "xfs" / "ext2" / "fat32" */
    uint32_t root_mib;       /* 0 = 自动占满剩余空间 */
    uint32_t home_mib;
    uint32_t swap_mib;

    int              part_count;
    inst_part_spec_t parts[INST_MAX_PARTS];

    char     hostname[32];
    char     username[32];
    char     password[32];
    char     timezone[40];
    char     profile[64];    /* "kde" / "hive" / "gnome" / "nogui" */
    char     hpt_style[4];  /* "apt" / "pacman" */
    char     gpu_driver[256]; /* "linux-gpu-drm" / "linux-gpu-virtio" / "none" */
    char     net_url[128];
} inst_plan_t;

typedef void (*inst_progress_fn)(int pct, const char *msg, void *ud);

void inst_plan_init_default(inst_plan_t *plan, uint64_t disk_sectors);
void inst_plan_rebuild_auto(inst_plan_t *plan);
int  inst_plan_add_part(inst_plan_t *plan, uint32_t mib, const char *fs,
                        const char *mountpoint, const char *label);
int  inst_plan_del_part(inst_plan_t *plan, int index);
int  inst_execute(const inst_plan_t *plan, inst_progress_fn cb, void *ud,
                  char *err_buf, uint32_t err_cap);

#endif /* HBOS_INSTALLER_CORE_H */
