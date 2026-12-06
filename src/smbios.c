/**
 * @file    smbios.c
 * @brief   SMBIOS 2.x/3.x 解析器（DMI 系统/主板/BIOS/机箱信息）
 */
#include "smbios.h"
#include "string.h"
#include "core/pmm.h"

static smbios_info_t g_smbios;

static uint8_t sum_bytes(const uint8_t *p, uint32_t len) {
    uint8_t s = 0;
    for (uint32_t i = 0; i < len; i++) s = (uint8_t)(s + p[i]);
    return s;
}

static void copy_trimmed(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0) return;
    dst[0] = '\0';
    if (!src) return;
    while (*src == ' ' || *src == '\t') src++;
    size_t i = 0;
    while (src[i] && i + 1 < cap) {
        dst[i] = src[i];
        i++;
    }
    while (i > 0 && (dst[i - 1] == ' ' || dst[i - 1] == '\t' ||
                     dst[i - 1] == '\r' || dst[i - 1] == '\n'))
        i--;
    dst[i] = '\0';
}

static void format_u32(char *dst, size_t cap, uint32_t v) {
    char tmp[16];
    size_t n = 0;
    do {
        tmp[n++] = (char)('0' + (v % 10U));
        v /= 10U;
    } while (v && n < sizeof(tmp));
    size_t p = 0;
    while (n > 0 && p + 1 < cap) dst[p++] = tmp[--n];
    dst[p] = '\0';
}

static const char *smbios_string(const uint8_t *struct_start, uint32_t struct_len,
                                 const uint8_t *table_end, uint8_t idx) {
    if (idx == 0) return NULL;
    const uint8_t *p = struct_start + struct_len;
    uint8_t cur = 1;
    while (p < table_end) {
        if (*p == 0) {
            if (p + 1 >= table_end || p[1] == 0) return NULL;
            p++;
            cur++;
            continue;
        }
        const char *str = (const char *)p;
        while (p < table_end && *p != 0) p++;
        if (p >= table_end) return NULL;
        if (cur == idx) return str;
        p++;
        cur++;
    }
    return NULL;
}

static void smbios_parse_table(const uint8_t *table, uint32_t len) {
    if (!table || len < 4) return;
    const uint8_t *p = table;
    const uint8_t *end = table + len;
    int seen_type = 0;

    while (p + 4 <= end) {
        uint8_t type = p[0];
        uint8_t slen = p[1];
        if (slen < 4 || p + slen > end) break;

        if (type == 0) { /* BIOS Information */
            if (!g_smbios.bios_vendor[0] && slen > 4)
                copy_trimmed(g_smbios.bios_vendor, sizeof(g_smbios.bios_vendor),
                             smbios_string(p, slen, end, p[4]));
            if (!g_smbios.bios_version[0] && slen > 5)
                copy_trimmed(g_smbios.bios_version, sizeof(g_smbios.bios_version),
                             smbios_string(p, slen, end, p[5]));
            if (!g_smbios.bios_date[0] && slen > 8)
                copy_trimmed(g_smbios.bios_date, sizeof(g_smbios.bios_date),
                             smbios_string(p, slen, end, p[8]));
            seen_type = 1;
        } else if (type == 1) { /* System Information */
            if (!g_smbios.sys_vendor[0] && slen > 4)
                copy_trimmed(g_smbios.sys_vendor, sizeof(g_smbios.sys_vendor),
                             smbios_string(p, slen, end, p[4]));
            if (!g_smbios.product_name[0] && slen > 5)
                copy_trimmed(g_smbios.product_name, sizeof(g_smbios.product_name),
                             smbios_string(p, slen, end, p[5]));
            if (!g_smbios.product_version[0] && slen > 6)
                copy_trimmed(g_smbios.product_version, sizeof(g_smbios.product_version),
                             smbios_string(p, slen, end, p[6]));
            if (!g_smbios.product_family[0] && slen > 26)
                copy_trimmed(g_smbios.product_family, sizeof(g_smbios.product_family),
                             smbios_string(p, slen, end, p[26]));
            seen_type = 1;
        } else if (type == 2) { /* Baseboard Information */
            if (!g_smbios.board_vendor[0] && slen > 4)
                copy_trimmed(g_smbios.board_vendor, sizeof(g_smbios.board_vendor),
                             smbios_string(p, slen, end, p[4]));
            if (!g_smbios.board_name[0] && slen > 5)
                copy_trimmed(g_smbios.board_name, sizeof(g_smbios.board_name),
                             smbios_string(p, slen, end, p[5]));
            seen_type = 1;
        } else if (type == 3) { /* System Enclosure */
            if (!g_smbios.chassis_type[0] && slen > 5)
                format_u32(g_smbios.chassis_type, sizeof(g_smbios.chassis_type),
                           (uint32_t)(p[5] & 0x7FU));
            seen_type = 1;
        } else if (type == 127) { /* End-of-Table */
            break;
        }

        const uint8_t *next = p + slen;
        while (next + 1 < end && (next[0] != 0 || next[1] != 0)) next++;
        if (next + 1 >= end) break;
        p = next + 2;
    }

    if (seen_type) g_smbios.valid = 1;
}

static int smbios_try_multiboot2(const void *mbi) {
    if (!mbi) return -1;
    const uint8_t *base = (const uint8_t *)mbi;
    uint32_t total_size = *(const uint32_t *)base;
    if (total_size < 16 || total_size > 1024U * 1024U) return -1;
    uint32_t off = 8;
    while (off + 8 <= total_size) {
        uint32_t type = *(const uint32_t *)(base + off);
        uint32_t size = *(const uint32_t *)(base + off + 4);
        if (size < 8 || off + size > total_size) break;
        if (type == 0) break;
        if (type == 13 && size > 16) {
            /* Multiboot2 tag 13: u32 type, u32 size, u8 major, u8 minor, u8 rsv[6], tables[] */
            smbios_parse_table(base + off + 16, size - 16);
            if (g_smbios.valid) return 0;
        }
        off = (off + size + 7U) & ~7U;
    }
    return -1;
}

static void smbios_fill_cpuid_fallback(void) {
    uint32_t eax = 0, ebx = 0, ecx = 0, edx = 0;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx)
                     : "a"(0x40000000U), "c"(0));
    char hv[13];
    __builtin_memcpy(hv + 0, &ebx, 4);
    __builtin_memcpy(hv + 4, &ecx, 4);
    __builtin_memcpy(hv + 8, &edx, 4);
    hv[12] = '\0';

    if (!g_smbios.sys_vendor[0]) {
        if (strcmp(hv, "KVMKVMKVM") == 0) {
            copy_trimmed(g_smbios.sys_vendor, sizeof(g_smbios.sys_vendor), "QEMU");
            if (!g_smbios.product_name[0])
                copy_trimmed(g_smbios.product_name, sizeof(g_smbios.product_name),
                             "Standard PC (KVM)");
        } else if (strcmp(hv, "TCGTCGTCGTCG") == 0) {
            copy_trimmed(g_smbios.sys_vendor, sizeof(g_smbios.sys_vendor), "QEMU");
            if (!g_smbios.product_name[0])
                copy_trimmed(g_smbios.product_name, sizeof(g_smbios.product_name),
                             "Standard PC (TCG)");
        } else if (strcmp(hv, "VBoxVBoxVBox") == 0) {
            copy_trimmed(g_smbios.sys_vendor, sizeof(g_smbios.sys_vendor), "innotek GmbH");
            if (!g_smbios.product_name[0])
                copy_trimmed(g_smbios.product_name, sizeof(g_smbios.product_name), "VirtualBox");
        } else if (strcmp(hv, "VMwareVMware") == 0) {
            copy_trimmed(g_smbios.sys_vendor, sizeof(g_smbios.sys_vendor), "VMware, Inc.");
            if (!g_smbios.product_name[0])
                copy_trimmed(g_smbios.product_name, sizeof(g_smbios.product_name),
                             "VMware Virtual Platform");
        }
    }

    if (!g_smbios.sys_vendor[0])
        copy_trimmed(g_smbios.sys_vendor, sizeof(g_smbios.sys_vendor), "HBOS");
    if (!g_smbios.product_name[0])
        copy_trimmed(g_smbios.product_name, sizeof(g_smbios.product_name), "HBOS x86_64 PC");
    if (!g_smbios.product_version[0])
        copy_trimmed(g_smbios.product_version, sizeof(g_smbios.product_version), "1.0");
    if (!g_smbios.product_family[0])
        copy_trimmed(g_smbios.product_family, sizeof(g_smbios.product_family), "HBOS");
    if (!g_smbios.board_vendor[0])
        copy_trimmed(g_smbios.board_vendor, sizeof(g_smbios.board_vendor),
                     g_smbios.sys_vendor);
    if (!g_smbios.board_name[0])
        copy_trimmed(g_smbios.board_name, sizeof(g_smbios.board_name),
                     g_smbios.product_name);
    if (!g_smbios.bios_vendor[0])
        copy_trimmed(g_smbios.bios_vendor, sizeof(g_smbios.bios_vendor), "HBOS Firmware");
    if (!g_smbios.bios_version[0])
        copy_trimmed(g_smbios.bios_version, sizeof(g_smbios.bios_version), "0.2");
    if (!g_smbios.bios_date[0])
        copy_trimmed(g_smbios.bios_date, sizeof(g_smbios.bios_date), "2026");
    if (!g_smbios.chassis_type[0])
        copy_trimmed(g_smbios.chassis_type, sizeof(g_smbios.chassis_type), "1");
}

void smbios_init(void) {
    extern void *g_mbi;
    memset(&g_smbios, 0, sizeof(g_smbios));

    uint64_t phys_limit = pmm_query_max_phys();
    if (phys_limit < PMM_LOW_LIMIT) phys_limit = PMM_LOW_LIMIT;

    /* 1. 扫描 0xF0000..0xFFFFF 查找 SMBIOS 3.x (_SM3_) 或 2.x (_SM_) 入口点 */
    for (uintptr_t addr = 0xF0000U; addr < 0x100000U; addr += 16U) {
        const uint8_t *p = (const uint8_t *)addr;
        if (memcmp(p, "_SM3_", 5) == 0 && p[6] >= 24 && addr + p[6] <= 0x100000U &&
            sum_bytes(p, p[6]) == 0) {
            uint32_t max_len = *(const uint32_t *)(p + 12);
            uint64_t tbl_addr = *(const uint64_t *)(p + 16);
            if (tbl_addr > 0 && max_len >= 4 && max_len <= 256U * 1024U &&
                tbl_addr + max_len <= phys_limit) {
                smbios_parse_table((const uint8_t *)(uintptr_t)tbl_addr, max_len);
                if (g_smbios.valid) break;
            }
        }
        if (memcmp(p, "_SM_", 4) == 0 && p[5] >= 0x1F && addr + p[5] <= 0x100000U &&
            sum_bytes(p, p[5]) == 0 && memcmp(p + 16, "_DMI_", 5) == 0 &&
            sum_bytes(p + 16, 15) == 0) {
            uint16_t tbl_len = *(const uint16_t *)(p + 22);
            uint32_t tbl_addr = *(const uint32_t *)(p + 24);
            if (tbl_addr > 0 && tbl_len >= 4 &&
                (uint64_t)tbl_addr + tbl_len <= phys_limit) {
                smbios_parse_table((const uint8_t *)(uintptr_t)tbl_addr, tbl_len);
                if (g_smbios.valid) break;
            }
        }
    }

    /* 2. UEFI / 无低端 F 段时回退检查 Multiboot2 SMBIOS 标签 (type=13) */
    if (!g_smbios.valid && g_mbi)
        (void)smbios_try_multiboot2(g_mbi);

    /* 3. CPUID Hypervisor 与默认兜底字段补全 */
    smbios_fill_cpuid_fallback();
}

const smbios_info_t *smbios_get(void) {
    return &g_smbios;
}
