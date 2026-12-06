/**
 * @file    partition.h
 * @brief   分区表解析（MBR / 扩展分区 / GPT）
 *
 * 与块设备解耦：解析函数只接受一个"按 LBA 读扇区"的回调，因此可以在宿主
 * 机上用内存镜像做单测（tests/host/test_partition.c），不需要启动 QEMU。
 *
 * 为什么不直接用 fs.c 里那份：那份是给"找 HBFS 分区"用的，只保留 4 项、
 * 不处理扩展分区、不校验 GPT CRC，也没有名字。这里做通用的分区视图，
 * 后续安装器（P4）和 exFAT/ext4 挂载（P3）都走这一份。
 *
 * @layer   fs
 * @owner   src/
 * @stable  internal
 *
 * 依赖    见文件正文 #include；本文件刻意不引入更高层的头
 * 被依赖  见 docs/agents/ 对应子系统地图
 *
 * 索引头文件
 *   类型  partition_entry_t       结构体 / 类型别名
 *         partition_plan_entry_t  分区写入规划项
 *         partition_read_fn       按 LBA 读扇区回调
 *         partition_write_fn      按 LBA 写扇区回调
 *   宏    PART_MAX_ENTRIES        最大解析分区数
 *         PART_NAME_MAX           GPT 分区名最大长度
 *         PART_TYPE_*             常用分区类型码常量
 *   函数  partition_parse            解析 MBR/EBR/GPT 分区表
 *         partition_write_mbr        写入 MBR/EBR 分区表
 *         partition_write_gpt        写入标准 GPT 主/备分区表
 *         partition_make_auto_layout 生成 1MiB 对齐自动分区布局
 *         partition_scheme_name      表类型名："none" / "MBR" / "GPT"
 *         partition_type_name        分区类型的人类可读名
 */
#ifndef HBOS_PARTITION_H
#define HBOS_PARTITION_H

#include <stdint.h>

#define PART_MAX_ENTRIES   32
#define PART_NAME_MAX      37   /* GPT 名字 36 个 UTF-16 码元 + NUL */

#define PART_TYPE_BIOS_BOOT 0xDB  /* BIOS Boot Partition (GPT 21686148-...) */
#define PART_TYPE_LINUX     0x83
#define PART_TYPE_SWAP      0x82
#define PART_TYPE_FAT32_LBA 0x0C
#define PART_TYPE_ESP       0xEF

enum {
    PART_SCHEME_NONE = 0,
    PART_SCHEME_MBR  = 1,
    PART_SCHEME_GPT  = 2,
};

typedef struct {
    uint8_t  present;
    uint8_t  bootable;
    uint8_t  scheme;        /* PART_SCHEME_* */
    uint8_t  type;          /* MBR 类型码；GPT 映射后的等价类型码（0xEF=ESP） */
    uint8_t  guid[16];      /* GPT 分区类型 GUID（MBR 全 0） */
    uint64_t start_lba;
    uint64_t sectors;
    char     name[PART_NAME_MAX];  /* GPT 名字；MBR 为空串 */
} partition_entry_t;

typedef struct {
    uint64_t start_lba;
    uint64_t sectors;
    uint8_t  type;          /* PART_TYPE_* (0x83/0x82/0x0C/0xEF/0xDB) */
    uint8_t  bootable;
    uint8_t  guid[16];      /* 可选：全 0 时按 type 自动填标准 GPT GUID */
    char     name[PART_NAME_MAX];
} partition_plan_entry_t;

/** 读一个 512B 扇区，成功返回 0。ctx 由调用方定义。 */
typedef int (*partition_read_fn)(void *ctx, uint64_t lba, void *buf);
/** 写一个 512B 扇区，成功返回 0。ctx 由调用方定义。 */
typedef int (*partition_write_fn)(void *ctx, uint64_t lba, const void *buf);

/**
 * @brief 解析分区表。
 * @param out 输出数组，至少 max 项；返回前会清零。
 * @return 分区数量（0 表示无分区表/空表），<0 表示读盘或表损坏。
 */
int partition_parse(partition_read_fn rd, void *ctx,
                    partition_entry_t *out, int max);

/** 写入 MBR 分区表（支持 1..4 主分区；超过 4 个时自动用扩展分区 + EBR 链）。 */
int partition_write_mbr(partition_write_fn wr, void *ctx,
                        const partition_plan_entry_t *parts, int count);

/** 写入标准 GPT 分区表（含保护性 MBR、主头/主表及磁盘末尾备份头/备份表）。 */
int partition_write_gpt(partition_write_fn wr, void *ctx,
                        uint64_t total_sectors,
                        const partition_plan_entry_t *parts, int count);

/** 生成推荐的 1MiB 对齐自动分区方案（返回生成的分区数）。 */
int partition_make_auto_layout(uint8_t scheme, uint64_t total_sectors,
                               const char *root_fs,
                               uint32_t root_mib, uint32_t swap_mib, uint32_t home_mib,
                               int with_esp,
                               partition_plan_entry_t *out, int max_out);

/** 表类型名："none" / "MBR" / "GPT"。 */
const char *partition_scheme_name(uint8_t scheme);

/** 分区类型的人类可读名（按 MBR 类型码；GPT 已映射到等价类型码）。 */
const char *partition_type_name(uint8_t type);

#endif /* HBOS_PARTITION_H */
