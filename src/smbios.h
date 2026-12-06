/**
 * @file    smbios.h
 * @brief   SMBIOS / DMI 硬件识别信息接口（1 类型 / 2 函数）
 *
 * @layer   drivers
 * @owner   src/
 * @stable  internal
 *
 * 索引头文件
 *   类型  smbios_info_t  提取后的系统、主板、BIOS 与机箱识别信息
 *   函数  smbios_init    从 Multiboot2 SMBIOS 标签、低端 BIOS 区或 CPUID 采集硬件信息
 *         smbios_get     获取全局只读 SMBIOS 识别结果指针
 */
#ifndef HBOS_SMBIOS_H
#define HBOS_SMBIOS_H

#include <stdint.h>

typedef struct {
    int valid;
    char sys_vendor[64];
    char product_name[64];
    char product_version[64];
    char product_family[64];
    char board_vendor[64];
    char board_name[64];
    char bios_vendor[64];
    char bios_version[64];
    char bios_date[64];
    char chassis_type[16];
} smbios_info_t;

void smbios_init(void);
const smbios_info_t *smbios_get(void);

#endif
