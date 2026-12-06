/**
 * @file    partition.c
 * @brief   MBR / 扩展分区 / GPT 解析（无 libc 依赖，可在宿主机单测）
 */

#include "partition.h"

#define SEC 512

static void p_zero(void *p, uint32_t n) {
    uint8_t *b = (uint8_t *)p;
    while (n--) *b++ = 0;
}

static void p_copy(void *dst, const void *src, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) *d++ = *s++;
}

static uint16_t le16(const uint8_t *p) {
    return (uint16_t)(p[0] | (p[1] << 8));
}
static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t le64(const uint8_t *p) {
    return (uint64_t)le32(p) | ((uint64_t)le32(p + 4) << 32);
}

/* CRC-32/ISO-HDLC（GPT 规范要求的那个多项式） */
static uint32_t crc32(const uint8_t *data, uint32_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++)
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1)));
    }
    return crc ^ 0xFFFFFFFFu;
}

/* GPT 名字是 36 个 UTF-16LE 码元；非 ASCII 用 '?' 占位（终端只有位图字体） */
static void gpt_name(const uint8_t *src, char *out) {
    int n = 0;
    for (int i = 0; i < 36 && n < PART_NAME_MAX - 1; i++) {
        uint16_t c = le16(src + i * 2);
        if (!c) break;
        out[n++] = (c < 0x80) ? (char)c : '?';
    }
    out[n] = 0;
}

typedef struct { uint8_t b[16]; uint8_t code; } guid_map_t;

/* 磁盘上的原始字节序（前 3 段小端、后 2 段大端，按规范直接写成字节序列） */
static const guid_map_t g_guid_map[] = {
    {{0xC1,0x2A,0x73,0x28,0xF8,0x1F,0x11,0xD2,0xBA,0x4B,0x00,0xA0,0xC9,0x3E,0xC9,0x3B}, 0xEF}, /* EFI System */
    {{0x48,0x61,0x68,0x21,0x49,0x64,0x6F,0x6E,0x74,0x4E,0x65,0x65,0x64,0x45,0x46,0x49}, PART_TYPE_BIOS_BOOT}, /* BIOS Boot */
    {{0xEB,0xD0,0xA0,0xA2,0xB9,0xE5,0x44,0x33,0x87,0xC0,0x68,0xB6,0xB7,0x26,0x99,0xC7}, 0x07}, /* MS basic data */
    {{0x0F,0xC6,0x3D,0xAF,0x84,0x83,0x47,0x72,0x8E,0x79,0x3D,0x69,0xD8,0x47,0x7D,0xE4}, 0x83}, /* Linux fs */
    {{0x06,0x57,0xFD,0x6D,0xA4,0xAB,0x43,0xC4,0x84,0xE5,0x09,0x33,0xC8,0x4B,0x4F,0x4F}, 0x82}, /* Linux swap */
    {{0x8D,0xA6,0x33,0x39,0x00,0x07,0x60,0xC0,0xC4,0x36,0x08,0x3A,0xC8,0x23,0x09,0x08}, 0x8E}, /* Linux LVM */
    {{0x48,0x46,0x53,0x00,0x00,0x00,0x11,0xAA,0xAA,0x11,0x00,0x30,0x65,0x43,0xEC,0xAC}, 0xAF}, /* Apple HFS+ */
};

static int guid_is_zero(const uint8_t *g) {
    for (int i = 0; i < 16; i++) if (g[i]) return 0;
    return 1;
}

static uint8_t guid_to_mbr_type(const uint8_t *g) {
    for (unsigned i = 0; i < sizeof(g_guid_map) / sizeof(g_guid_map[0]); i++) {
        int same = 1;
        for (int k = 0; k < 16; k++)
            if (g[k] != g_guid_map[i].b[k]) { same = 0; break; }
        if (same) return g_guid_map[i].code;
    }
    return 0x83;   /* 未知 GPT 类型按 Linux 数据分区显示 */
}

static int parse_gpt(partition_read_fn rd, void *ctx,
                     partition_entry_t *out, int max) {
    uint8_t hdr[SEC], ent[SEC];
    if (rd(ctx, 1, hdr) < 0) return -1;
    if (hdr[0] != 'E' || hdr[1] != 'F' || hdr[2] != 'I' || hdr[3] != ' ' ||
        hdr[4] != 'P' || hdr[5] != 'A' || hdr[6] != 'R' || hdr[7] != 'T')
        return -1;

    uint32_t hdr_size = le32(hdr + 12);
    if (hdr_size < 92 || hdr_size > SEC) return -1;

    /* 头部 CRC：把 crc 字段本身清零后校验 */
    uint32_t want = le32(hdr + 16);
    uint8_t  tmp[SEC];
    p_copy(tmp, hdr, hdr_size);
    tmp[16] = tmp[17] = tmp[18] = tmp[19] = 0;
    if (crc32(tmp, hdr_size) != want) return -1;

    uint64_t entries_lba = le64(hdr + 72);
    uint32_t count = le32(hdr + 80);
    uint32_t esize = le32(hdr + 84);
    if (!entries_lba || esize < 128 || esize % 8 || count == 0) return -1;
    if (count > 256) count = 256;

    /* 分区项数组 CRC（规范要求；个别工具写 0 表示不校验） */
    uint32_t want_arr = le32(hdr + 88);
    if (want_arr) {
        uint32_t crc = 0xFFFFFFFFu;
        uint32_t per = SEC / esize;
        if (!per) return -1;
        uint32_t total = count * esize;
        for (uint32_t s = 0; total; s++) {
            uint32_t chunk = total > SEC ? SEC : total;
            if (rd(ctx, entries_lba + s, ent) < 0) return -1;
            for (uint32_t i = 0; i < chunk; i++) {
                crc ^= ent[i];
                for (int b = 0; b < 8; b++)
                    crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1)));
            }
            total -= chunk;
        }
        if ((crc ^ 0xFFFFFFFFu) != want_arr) return -1;
    }

    int n = 0;
    uint32_t per = SEC / esize;
    for (uint32_t i = 0; i < count && n < max; i++) {
        uint32_t sec = i / per, off = (i % per) * esize;
        if (rd(ctx, entries_lba + sec, ent) < 0) return -1;
        const uint8_t *e = ent + off;
        if (guid_is_zero(e)) continue;
        uint64_t first = le64(e + 32), last = le64(e + 40);
        if (!first || last < first) continue;

        partition_entry_t *p = &out[n++];
        p->present = 1;
        p->scheme = PART_SCHEME_GPT;
        p->type = guid_to_mbr_type(e);
        p->bootable = (p->type == 0xEF);
        p_copy(p->guid, e, 16);
        p->start_lba = first;
        p->sectors = last - first + 1;
        gpt_name(e + 56, p->name);
    }
    return n;
}

static void add_entry(partition_entry_t *out, int *n, int max,
                      const uint8_t *e, uint64_t at) {
    if (*n >= max) return;
    partition_entry_t *p = &out[(*n)++];
    p->present = 1;
    p->scheme = PART_SCHEME_MBR;
    p->bootable = (e[0] == 0x80);
    p->type = e[4];
    p->start_lba = at;
    p->sectors = le32(e + 12);
}

static int parse_mbr(partition_read_fn rd, void *ctx,
                     partition_entry_t *out, int max) {
    uint8_t ebr[SEC];
    int n = 0;
    for (int i = 0; i < 4; i++) {
        if (rd(ctx, 0, ebr) < 0) return -1;
        const uint8_t *e = ebr + 446 + i * 16;
        uint8_t type = e[4];
        uint32_t rel = le32(e + 8);
        uint32_t cnt = le32(e + 12);
        if (!type || !cnt) continue;

        if (type == 0x05 || type == 0x0F || type == 0x85) {
            /* 扩展分区：EBR 链。entry0 是逻辑分区（相对当前 EBR），
             * entry1 指向下一个 EBR（相对扩展分区起点）。 */
            uint64_t base = rel, cur = rel;
            for (int hop = 0; hop < 64 && n < max; hop++) {
                uint8_t eb[SEC];
                if (rd(ctx, cur, eb) < 0) break;
                if (eb[510] != 0x55 || eb[511] != 0xAA) break;

                const uint8_t *l = eb + 446;
                uint32_t l_rel = le32(l + 8), l_cnt = le32(l + 12);
                if (l[4] && l_cnt) add_entry(out, &n, max, l, cur + l_rel);

                const uint8_t *nx = eb + 446 + 16;
                uint32_t nx_rel = le32(nx + 8);
                if (!nx[4] || !nx_rel) break;
                cur = base + nx_rel;
            }
            continue;
        }
        add_entry(out, &n, max, e, rel);
    }
    return n;
}

int partition_parse(partition_read_fn rd, void *ctx,
                    partition_entry_t *out, int max) {
    if (!rd || !out || max <= 0) return -1;
    p_zero(out, (uint32_t)max * (uint32_t)sizeof(*out));

    uint8_t mbr[SEC];
    if (rd(ctx, 0, mbr) < 0) return -1;
    if (mbr[510] != 0x55 || mbr[511] != 0xAA) return 0;

    if (mbr[446 + 4] == 0xEE) {
        int g = parse_gpt(rd, ctx, out, max);
        if (g >= 0) return g;
        /* GPT 损坏就退回按 MBR 解释（保护性 MBR 只剩一个 0xEE 项） */
    }
    return parse_mbr(rd, ctx, out, max);
}

const char *partition_scheme_name(uint8_t scheme) {
    switch (scheme) {
        case PART_SCHEME_MBR: return "MBR";
        case PART_SCHEME_GPT: return "GPT";
        default: return "none";
    }
}

const char *partition_type_name(uint8_t type) {
    switch (type) {
        case 0x01: return "FAT12";
        case 0x04: return "FAT16 <32M";
        case 0x05: return "Extended";
        case 0x06: return "FAT16";
        case 0x07: return "NTFS/exFAT";
        case 0x0B: return "FAT32";
        case 0x0C: return "FAT32 LBA";
        case 0x0E: return "FAT16 LBA";
        case 0x0F: return "Extended LBA";
        case 0x82: return "Linux swap";
        case 0x83: return "Linux";
        case 0x8E: return "Linux LVM";
        case 0xAF: return "HFS+";
        case 0xEF: return "EFI System";
        case 0xEE: return "GPT protective";
        case PART_TYPE_BIOS_BOOT: return "BIOS Boot";
        default:   return "unknown";
    }
}

static void put_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
}
static void put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}
static void put_le64(uint8_t *p, uint64_t v) {
    put_le32(p, (uint32_t)(v & 0xFFFFFFFFu));
    put_le32(p + 4, (uint32_t)(v >> 32));
}

static void fill_mbr_slot(uint8_t *e, uint8_t bootable, uint8_t type,
                          uint32_t start_lba, uint32_t sectors) {
    p_zero(e, 16);
    e[0] = bootable ? 0x80u : 0x00u;
    e[1] = 0xFEu; e[2] = 0xFFu; e[3] = 0xFFu;
    e[4] = type;
    e[5] = 0xFEu; e[6] = 0xFFu; e[7] = 0xFFu;
    put_le32(e + 8, start_lba);
    put_le32(e + 12, sectors);
}

int partition_write_mbr(partition_write_fn wr, void *ctx,
                        const partition_plan_entry_t *parts, int count) {
    if (!wr || !parts || count <= 0 || count > PART_MAX_ENTRIES) return -1;
    uint8_t mbr[SEC];
    p_zero(mbr, SEC);

    if (count <= 4) {
        for (int i = 0; i < count; i++) {
            fill_mbr_slot(mbr + 446 + i * 16, parts[i].bootable, parts[i].type,
                          (uint32_t)parts[i].start_lba, (uint32_t)parts[i].sectors);
        }
        mbr[510] = 0x55;
        mbr[511] = 0xAA;
        return wr(ctx, 0, mbr);
    }

    /* 超过 4 个分区：前 3 个主分区，第 4 个扩展分区覆盖后续空间；每个逻辑分区前保留 1 扇区 EBR */
    for (int i = 0; i < 3; i++) {
        fill_mbr_slot(mbr + 446 + i * 16, parts[i].bootable, parts[i].type,
                      (uint32_t)parts[i].start_lba, (uint32_t)parts[i].sectors);
    }
    uint64_t ext_base = parts[3].start_lba - 1;
    if (ext_base < 1) return -1;
    uint64_t ext_end = parts[count - 1].start_lba + parts[count - 1].sectors;
    fill_mbr_slot(mbr + 446 + 3 * 16, 0, 0x0Fu,
                  (uint32_t)ext_base, (uint32_t)(ext_end - ext_base));
    mbr[510] = 0x55;
    mbr[511] = 0xAA;
    if (wr(ctx, 0, mbr) < 0) return -1;

    uint64_t cur_ebr = ext_base;
    for (int i = 3; i < count; i++) {
        uint8_t ebr[SEC];
        p_zero(ebr, SEC);
        uint32_t l_rel = (uint32_t)(parts[i].start_lba - cur_ebr);
        fill_mbr_slot(ebr + 446, parts[i].bootable, parts[i].type,
                      l_rel, (uint32_t)parts[i].sectors);
        if (i + 1 < count) {
            uint64_t nx_ebr = parts[i + 1].start_lba - 1;
            uint32_t nx_rel = (uint32_t)(nx_ebr - ext_base);
            uint32_t nx_cnt = (uint32_t)(parts[i + 1].start_lba + parts[i + 1].sectors - nx_ebr);
            fill_mbr_slot(ebr + 446 + 16, 0, 0x05u, nx_rel, nx_cnt);
        }
        ebr[510] = 0x55;
        ebr[511] = 0xAA;
        if (wr(ctx, cur_ebr, ebr) < 0) return -1;
        if (i + 1 < count) cur_ebr = parts[i + 1].start_lba - 1;
    }
    return 0;
}

static void gpt_type_guid_for(const partition_plan_entry_t *p, uint8_t out[16]) {
    if (!guid_is_zero(p->guid)) { p_copy(out, p->guid, 16); return; }
    for (unsigned i = 0; i < sizeof(g_guid_map) / sizeof(g_guid_map[0]); i++) {
        if (g_guid_map[i].code == p->type) { p_copy(out, g_guid_map[i].b, 16); return; }
    }
    /* 默认 Linux filesystem GUID */
    p_copy(out, g_guid_map[3].b, 16);
}

static void gpt_unique_guid(uint32_t seed, uint8_t out[16]) {
    /* 生成确定性 UUIDv4 字节序列（前 3 组 LE、后 2 组 BE 均满足 RFC 4122 格式） */
    uint32_t v0 = 0x48424F53u ^ (seed * 2654435761u);
    uint32_t v1 = 0x32564152u ^ (seed * 2246822519u);
    uint32_t v2 = 0x9E3779B9u ^ (seed * 3266489917u);
    uint32_t v3 = 0x85EBCA6Bu ^ (seed * 668265263u);
    put_le32(out + 0, v0);
    put_le32(out + 4, v1);
    put_le32(out + 8, v2);
    put_le32(out + 12, v3);
    out[7] = (uint8_t)((out[7] & 0x0Fu) | 0x40u);
    out[8] = (uint8_t)((out[8] & 0x3Fu) | 0x80u);
}

static void gpt_write_name(uint8_t *dst72, const char *name) {
    p_zero(dst72, 72);
    if (!name) return;
    for (int i = 0; i < 36 && name[i]; i++) {
        put_le16(dst72 + i * 2, (uint8_t)name[i]);
    }
}

int partition_write_gpt(partition_write_fn wr, void *ctx,
                        uint64_t total_sectors,
                        const partition_plan_entry_t *parts, int count) {
    if (!wr || !parts || count <= 0 || count > 128 || total_sectors < 128) return -1;

    uint64_t first_usable = 34;
    uint64_t last_usable = total_sectors - 34;
    if (last_usable <= first_usable) return -1;

    for (int i = 0; i < count; i++) {
        if (!parts[i].sectors || parts[i].start_lba < first_usable ||
            parts[i].start_lba + parts[i].sectors - 1 > last_usable)
            return -1;
    }

    /* 1. 保护性 MBR (LBA 0) */
    uint8_t pmbr[SEC];
    p_zero(pmbr, SEC);
    uint32_t pmbr_secs = (total_sectors - 1 > 0xFFFFFFFFULL)
                             ? 0xFFFFFFFFu : (uint32_t)(total_sectors - 1);
    fill_mbr_slot(pmbr + 446, 0, 0xEEu, 1u, pmbr_secs);
    pmbr[510] = 0x55;
    pmbr[511] = 0xAA;
    if (wr(ctx, 0, pmbr) < 0) return -1;

    /* 2. 构造 128 个 GPT 分区项 (128 * 128B = 16384B = 32 扇区) 并计算表项 CRC */
    static uint8_t entries[32 * SEC];
    p_zero(entries, sizeof(entries));
    for (int i = 0; i < count; i++) {
        uint8_t *e = entries + i * 128;
        gpt_type_guid_for(&parts[i], e + 0);
        gpt_unique_guid((uint32_t)(i + 1), e + 16);
        put_le64(e + 32, parts[i].start_lba);
        put_le64(e + 40, parts[i].start_lba + parts[i].sectors - 1);
        uint64_t attrs = (parts[i].type == PART_TYPE_BIOS_BOOT) ? 4ULL : 0ULL;
        put_le64(e + 48, attrs);
        gpt_write_name(e + 56, parts[i].name);
    }
    uint32_t ent_crc = crc32(entries, sizeof(entries));

    /* 写入主分区项阵列 (LBA 2..33) 与备份分区项阵列 (total-33 .. total-2) */
    for (uint32_t s = 0; s < 32; s++) {
        if (wr(ctx, 2ULL + s, entries + s * SEC) < 0) return -1;
        if (wr(ctx, (total_sectors - 33ULL) + s, entries + s * SEC) < 0) return -1;
    }

    /* 3. 写入主 GPT 头 (LBA 1) 与备份 GPT 头 (total - 1) */
    uint8_t disk_guid[16];
    gpt_unique_guid(0x48424F53u, disk_guid);
    for (int is_bak = 0; is_bak < 2; is_bak++) {
        uint8_t hdr[SEC];
        p_zero(hdr, SEC);
        const char sig[8] = {'E','F','I',' ','P','A','R','T'};
        p_copy(hdr, sig, 8);
        put_le32(hdr + 8, 0x00010000u);   /* Revision 1.0 */
        put_le32(hdr + 12, 92u);          /* HeaderSize */
        put_le64(hdr + 24, is_bak ? (total_sectors - 1) : 1ULL);
        put_le64(hdr + 32, is_bak ? 1ULL : (total_sectors - 1));
        put_le64(hdr + 40, first_usable);
        put_le64(hdr + 48, last_usable);
        p_copy(hdr + 56, disk_guid, 16);
        put_le64(hdr + 72, is_bak ? (total_sectors - 33ULL) : 2ULL);
        put_le32(hdr + 80, 128u);
        put_le32(hdr + 84, 128u);
        put_le32(hdr + 88, ent_crc);
        uint32_t hcrc = crc32(hdr, 92u);
        put_le32(hdr + 16, hcrc);
        if (wr(ctx, is_bak ? (total_sectors - 1) : 1ULL, hdr) < 0) return -1;
    }
    return 0;
}

static void set_plan_name(partition_plan_entry_t *e, const char *s) {
    int i = 0;
    for (; i < PART_NAME_MAX - 1 && s && s[i]; i++) e->name[i] = s[i];
    e->name[i] = 0;
}

static int str_eq_local(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *b) { if (*a != *b) return 0; a++; b++; }
    return *a == 0 && *b == 0;
}

int partition_make_auto_layout(uint8_t scheme, uint64_t total_sectors,
                               const char *root_fs,
                               uint32_t root_mib, uint32_t swap_mib, uint32_t home_mib,
                               int with_esp,
                               partition_plan_entry_t *out, int max_out) {
    if (!out || max_out < 1 || total_sectors < 8192) return -1;
    p_zero(out, (uint32_t)max_out * (uint32_t)sizeof(*out));

    int n = 0;
    uint64_t cur = 2048;
    uint64_t end_limit = (scheme == PART_SCHEME_GPT && total_sectors > 64)
                             ? ((total_sectors - 34) & ~2047ULL)
                             : total_sectors;
    if (end_limit <= cur + 4096) end_limit = (scheme == PART_SCHEME_GPT) ? (total_sectors - 34) : total_sectors;

    /* GPT 上固定在 LBA 34..2047 放 1007KiB BIOS Boot 分区，确保 Legacy BIOS GRUB 与 UEFI 可并存 */
    if (scheme == PART_SCHEME_GPT && n < max_out) {
        partition_plan_entry_t *bb = &out[n++];
        bb->start_lba = 34;
        bb->sectors = 2048 - 34;
        bb->type = PART_TYPE_BIOS_BOOT;
        bb->bootable = 0;
        set_plan_name(bb, "BIOS Boot");
    }

    if (with_esp && n < max_out && end_limit > cur + (64ULL * 2048ULL)) {
        uint64_t esp_secs = 64ULL * 2048ULL; /* 64 MiB ESP */
        partition_plan_entry_t *e = &out[n++];
        e->start_lba = cur;
        e->sectors = esp_secs;
        e->type = PART_TYPE_ESP;
        e->bootable = 0;
        set_plan_name(e, "EFI System");
        cur += esp_secs;
    }

    uint64_t swap_secs = (swap_mib > 0) ? ((uint64_t)swap_mib * 2048ULL) : 0;
    if (swap_secs > 0 && cur + swap_secs + 16384ULL >= end_limit) swap_secs = 0;

    uint64_t avail_for_fs = (end_limit > cur + swap_secs) ? (end_limit - cur - swap_secs) : 0;
    uint64_t root_secs = (root_mib > 0) ? ((uint64_t)root_mib * 2048ULL) : 0;
    uint64_t home_secs = (home_mib > 0) ? ((uint64_t)home_mib * 2048ULL) : 0;

    if (root_secs == 0 || root_secs >= avail_for_fs) {
        if (home_secs > 0 && avail_for_fs > home_secs + 32768ULL) {
            root_secs = avail_for_fs - home_secs;
        } else {
            root_secs = avail_for_fs;
            home_secs = 0;
        }
    } else if (home_secs == 0 && avail_for_fs > root_secs + 8192ULL && root_mib > 0) {
        home_secs = avail_for_fs - root_secs;
    } else if (root_secs + home_secs > avail_for_fs) {
        home_secs = (avail_for_fs > root_secs) ? (avail_for_fs - root_secs) : 0;
    }

    if (n < max_out && root_secs >= 4096ULL) {
        partition_plan_entry_t *r = &out[n++];
        r->start_lba = cur;
        r->sectors = root_secs;
        r->type = str_eq_local(root_fs, "fat32") ? PART_TYPE_FAT32_LBA : PART_TYPE_LINUX;
        r->bootable = 1;
        set_plan_name(r, "HBOS Root");
        cur += root_secs;
    }

    if (home_secs >= 4096ULL && n < max_out) {
        partition_plan_entry_t *h = &out[n++];
        h->start_lba = cur;
        h->sectors = home_secs;
        h->type = PART_TYPE_LINUX;
        h->bootable = 0;
        set_plan_name(h, "HBOS Home");
        cur += home_secs;
    }

    if (swap_secs >= 2048ULL && n < max_out) {
        partition_plan_entry_t *s = &out[n++];
        s->start_lba = cur;
        s->sectors = swap_secs;
        s->type = PART_TYPE_SWAP;
        s->bootable = 0;
        set_plan_name(s, "HBOS Swap");
    }

    return n;
}
