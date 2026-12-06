/**
 * @file fs.h
 * @brief HBFS 文件系统头文件，定义文件系统数据结构与接口
 *
 * @layer   fs
 * @owner   src/
 * @stable  internal
 *
 * 依赖    见文件正文 #include；本文件刻意不引入更高层的头
 * 被依赖  见 docs/agents/ 对应子系统地图
 *
 * 索引头文件
 *   类型  file_t               文件表（静态 BSS，不进内核镜像体积）
 *         filesystem_t         结构体 / 类型别名
 *         fs_partition_info_t  读取分区表信息（最多 4 个分区）
 *         fs_check_result_t    检查文件系统一致性
 *   宏    SECTOR_SIZE          扇区大小（字节）
 *         FS_MAX_FILES         兼容旧调用点：按内存表容量
 *         RAMFS_MAX_FILES      常量 / 特性宏
 *         HBFS_MAX_FILES       常量 / 特性宏
 *         MAX_FILES            兼容旧调用点：按内存表容量
 *         MAX_FILENAME         文件路径最大长度（含结尾 '/0'）
 *         HBFS_NAME_MAX        HBFS 磁盘 64B 表项中的文件名最大…
 *         RAMFS_MAX_FILE_SIZE  ramfs/HBFS 单文件最大容量（字节）
 *   函数  fs_init                       初始化文件系统
 *         fs_check                      检查文件系统一致性
 *         fs_format_disk                格式化磁盘（使用默认范围）
 *         fs_install_disk               在磁盘上安装 HBFS 文件系统
 *         fs_install_disk_at            在指定 LBA 范围安装 HBFS
 *         fs_format_disk_fat32          格式化磁盘为 FAT32（使用默认/已有范…
 *         fs_install_disk_fat32         在磁盘上安装 FAT32 文件系统（自动选…
 *         fs_install_disk_fat32_at      在指定 LBA 范围安装 FAT32
 *         fs_install_disk_ext2          在磁盘上安装 ext2 文件系统（推荐，支持 KDE/POSIX）
 *         fs_install_disk_ext2_part     按指定大小分区并安装 ext2 根分区
 *         fs_install_disk_fat32_partition  把分区表里的第 index 个分区（1 起…
 *         fs_install_boot_grub          让当前 FAT32 盘可独立引导（BIOS…
 *         fs_install_boot_kernel        把内核镜像写入 /boot/hbos.bi…
 *         fs_boot_module_image          取引导器经 multiboot2 modu…
 *         fs_grub_boot_image_size       构建期嵌入的 GRUB 引导块尺寸（进度显…
 *         fs_grub_core_image_size       （待补）
 *         fs_last_error                 获取最近一次错误描述
 *         fs_read_partitions            读取分区表信息（最多 4 个分区）
 *         fs_mount_disk                 挂载磁盘上的 HBFS 文件系统
 *         fs_retry_mount                惰性重挂载：盘晚就绪/热插拔时重新探测，不…
 *         fs_mount_partition            挂载分区表里的第 index 个分区（1…
 *         fs_sync                       将文件表同步到磁盘
 *         fs_is_disk                    判断当前后端是否为磁盘文件系统
 *         fs_is_readonly                当前后端是否只读（ext4 布局目前只读
 *         fs_backend_name               获取当前后端名称字符串
 *         fs_disk_start_lba             获取 HBFS 分区起始 LBA
 *         fs_disk_total_sectors         获取 HBFS 分区总扇区数
 *         fs_min_sectors                获取 HBFS 所需最小扇区数
 *         fs_capacity_bytes             获取文件系统总容量（字节）
 *         fs_used_bytes                 获取已使用字节数
 *         fs_list                       列出所有文件（预留接口）
 *         fs_find_file                  按文件名查找文件
 *         fs_create_file                创建文件（若已存在则返回已有文件）
 *         fs_create_symlink             创建 ramfs/HBFS 符号链接
 *         fs_delete_file                删除文件
 *         fs_copy_file                  复制文件
 *         fs_rename_file                重命名文件或目录树
 *         fs_truncate_file              截断文件（清零大小）
 *         fs_read_file_data             读取文件数据
 *         fs_write_file_data            写入文件数据
 *         fs_get_count                  获取已使用文件数
 *         fs_count_symlinks             统计当前符号链接条目数
 *         fs_get_file                   按索引获取文件
 *         fs_get_node                   按索引获取 VFS 节点
 *         fs_read_file                  读取文件（预留接口）
 *         fs_mkdir                      （待补）
 *         fs_rmdir                      （待补）
 *         fs_opendir                    （待补）
 *         fs_readdir                    （待补）
 *         fs_closedir                   （待补）
 */
#ifndef FS_H
#define FS_H

#include "types.h"
#include "vfs.h"

// 文件系统相关定义
#define SECTOR_SIZE 512          /**< 扇区大小（字节） */
/* 三个上限互相独立，别再合成一个常量：
 *   FS_MAX_FILES    — 内存文件表，决定一次能列多少目录项
 *   RAMFS_MAX_FILES — ramfs 数据区槽位（每槽 128KiB，128 个 = 16MiB 静态）
 *   HBFS_MAX_FILES  — HBFS 磁盘表布局（16 扇区 × 512B / 64B 表项 = 128）
 */
/* 1024 只够装几个 Debian 库：Chromium 的依赖闭包（glib、gtk、nss、X11…）
 * 装下来是数千个文件 + 目录项。file_t 约 456 字节，8192 项 ≈ 3.7 MiB 静态
 * BSS——相比"装到一半没槽位"的代价，这点常驻内存是划算的。 */
/* 初始容量。ext2 挂载时会把整棵树平铺进这张表，一满就再也看不到
 * 后面的路径（实测 11 万文件的 Debian rootfs 把 /opt/chromium 挤出了
 * 窗口，chromium 直接 app not found）。
 *
 * 这张表是**静态 BSS**：file_t 实测 456 字节，131072 项就是 57 MiB，
 * 再加倍没有性价比。所以真正的修法不是无脑调大，而是不把不该进来的东西
 * 铺进来 —— ext2_scan_cb 现在跳过 /dev 与 /tmp 的子树（前者归 devfs，
 * 后者归 memfd 覆盖层）。实测镜像里 /dev/shm 积了 97424 个 Chromium
 * 共享内存残留、/tmp 有 27511 个临时文件，合计吃掉全部配额，而真正
 * 要用的 /opt/chromium 只占 2650 项。跳过之后 131072 有充足余量。 */
#define FS_MAX_FILES     131072
#define RAMFS_MAX_FILES  128
#define HBFS_MAX_FILES   128
#define MAX_FILES FS_MAX_FILES   /**< 兼容旧调用点：按内存表容量 */
#define MAX_FILENAME 256         /**< 文件路径最大长度（含结尾 '\0'），对齐 VFS_MAX_NAME */
#define HBFS_NAME_MAX 56         /**< HBFS 磁盘 64B 表项中的文件名最大长度 */
#define RAMFS_MAX_FILE_SIZE 131072 /**< ramfs/HBFS 单文件最大容量（字节） */

#define FS_CHUNK_SHIFT 6u        /**< 每块 64 项（~10 连续页），避免大块连续物理内存碎片化分配失败 */
#define FS_CHUNK_SIZE  (1u << FS_CHUNK_SHIFT)
#define FS_MAX_CHUNKS  (FS_MAX_FILES / FS_CHUNK_SIZE)

// 文件结构
typedef struct file {
    char name[MAX_FILENAME];     /**< 文件名 */
    uint32_t size;               /**< 文件当前大小（字节） */
    uint32_t capacity;           /**< 文件容量上限（字节） */
    uint8_t *data;               /**< 文件数据指针（ramfs 模式下指向内存缓冲区，HBFS 模式下为 NULL） */
    vfs_node_t node;             /**< 对应的 VFS 节点 */
    uint32_t disk_slot;          /**< 磁盘上的槽位索引 */
    uint64_t fs_ino;             /**< 64 位 inode（XFS 等支持大 inode 号） */
    uint8_t used;                /**< 是否被占用（0=空闲, 1=已使用） */
    uint8_t type; // 0=文件, 1=目录, 2=符号链接
} file_t;

// 文件系统结构
typedef struct filesystem {
    file_t *chunks[FS_MAX_CHUNKS]; /**< 按 1024 项分块按需分配，消除 57 MiB 静态 BSS */
    uint32_t file_count;         /**< 当前已使用的文件数 */
    uint32_t total_sectors;      /**< 磁盘总扇区数 */
} filesystem_t;

/** 分区信息结构，用于描述 MBR/GPT 分区表中的单个分区 */
typedef struct {
    uint8_t present;             /**< 分区是否存在 */
    uint8_t bootable;            /**< 是否可引导 */
    uint8_t type;                /**< 分区类型（MBR 类型码） */
    uint32_t start_lba;          /**< 分区起始 LBA 地址 */
    uint32_t sectors;            /**< 分区扇区数 */
} fs_partition_info_t;

/** 文件系统一致性检查结果 */
typedef struct {
    uint32_t files_seen;         /**< 实际遍历到的文件数 */
    uint32_t file_count;         /**< 记录的文件计数 */
    uint32_t used_bytes;         /**< 已使用字节数 */
    uint32_t capacity_bytes;     /**< 总容量字节数 */
    uint32_t errors;             /**< 检测到的错误数 */
    const char *first_error;     /**< 首个错误描述字符串 */
} fs_check_result_t;

// 函数声明
int fs_init(void);               /**< 初始化文件系统 */
int fs_check(fs_check_result_t *out); /**< 检查文件系统一致性 */
int fs_format_disk(void);        /**< 格式化磁盘（使用默认范围） */
int fs_install_disk(void);       /**< 在磁盘上安装 HBFS 文件系统 */
int fs_install_disk_at(uint32_t start_lba, uint32_t sectors); /**< 在指定 LBA 范围安装 HBFS */
int fs_format_disk_fat32(void);   /**< 格式化磁盘为 FAT32（使用默认/已有范围） */
int fs_install_disk_fat32(void);  /**< 在磁盘上安装 FAT32 文件系统（自动选择分区范围），成为新装默认格式 */
int fs_install_disk_fat32_at(uint32_t start_lba, uint32_t sectors); /**< 在指定 LBA 范围安装 FAT32 */
int fs_install_disk_ext2(void);   /**< 在磁盘上安装可引导 MBR+ext2 根文件系统 */
int fs_install_disk_ext2_part(uint32_t root_mib, uint32_t data_mib); /**< 自定义分区安装 ext2 */
int fs_install_disk_fs_part(const char *fs_kind, uint32_t root_mib, uint32_t data_mib); /**< 按指定文件系统格式化并安装 (ext2/ext4/xfs/fat32) */
int fs_format_and_mount(const char *fs_kind, uint32_t start_lba, uint32_t sectors, const char *label); /**< 在指定 LBA 范围格式化 ext2/ext4/xfs/fat32 并设为当前根 */
/** 把分区表里的第 index 个分区（1 起）格式化成 FAT32（自定义安装用）。 */
int fs_install_disk_fat32_partition(int index);
/** 让当前 FAT32 盘可独立引导（BIOS/GRUB）：写 MBR 引导代码 + core.img +
 *  /boot/grub/grub.cfg。需先 install auto。 */
int fs_install_boot_grub(void);
/** 把内核镜像写入 /boot/hbos.bin（引导盘 payload，GRUB 据此 chainload）。 */
int fs_install_boot_kernel(const uint8_t *data, uint32_t len);
/** 取引导器经 multiboot2 module2 交来的内核镜像（install 写引导盘用）。 */
const uint8_t *fs_boot_module_image(uint32_t *out_len);
/** 构建期嵌入的 GRUB 引导块尺寸（进度显示用）。 */
uint32_t fs_grub_boot_image_size(void);
uint32_t fs_grub_core_image_size(void);
const char *fs_last_error(void); /**< 获取最近一次错误描述 */
int fs_read_partitions(fs_partition_info_t out[4]); /**< 读取分区表信息（最多 4 个分区） */
int fs_mount_disk(void);         /**< 挂载磁盘上的 HBFS 文件系统 */
int fs_retry_mount(void);         /**< 惰性重挂载：盘晚就绪/热插拔时重新探测，不重置 ramfs */
/**
 * @brief 挂载分区表里的第 index 个分区（1 起）。
 *
 * 只在当前是 ramfs 时可用：磁盘后端之间切换需要重建 VFS，当前没有安全路径，
 * 所以换分区仍要重启。成功返回 0，失败通过 fs_last_error() 取原因。
 */
int fs_mount_partition(int index);
int fs_sync(void);               /**< 将文件表同步到磁盘 */
int fs_is_disk(void);            /**< 判断当前后端是否为磁盘文件系统 */
/** 当前后端是否只读（ext4 布局目前只读；写入会破坏 extent）。 */
int fs_is_readonly(void);
const char *fs_backend_name(void); /**< 获取当前后端名称字符串 */
uint32_t fs_disk_start_lba(void); /**< 获取 HBFS 分区起始 LBA */
uint32_t fs_disk_total_sectors(void); /**< 获取 HBFS 分区总扇区数 */
uint32_t fs_min_sectors(void);   /**< 获取 HBFS 所需最小扇区数 */
uint32_t fs_capacity_bytes(void); /**< 获取文件系统总容量（字节） */
uint32_t fs_used_bytes(void);    /**< 获取已使用字节数 */
void fs_list(void);              /**< 列出所有文件（预留接口） */
file_t *fs_find_file(const char *name); /**< 按文件名查找文件 */
file_t *fs_create_file(const char *name); /**< 创建文件（若已存在则返回已有文件） */
file_t *fs_create_symlink(const char *name, const char *target); /**< 创建 ramfs/HBFS 符号链接 */
int fs_delete_file(const char *name); /**< 删除文件 */
int fs_copy_file(const char *src, const char *dst); /**< 复制文件 */
int fs_rename_file(const char *old_name, const char *new_name); /**< 重命名文件或目录树 */
int fs_truncate_file(file_t *f); /**< 截断文件（清零大小） */
uint32_t fs_read_file_data(file_t *f, uint32_t offset, void *buf, uint32_t count); /**< 读取文件数据 */
int fs_write_file_data(file_t *f, uint32_t offset, const void *buf, uint32_t count); /**< 写入文件数据 */
uint32_t fs_get_count(void);     /**< 获取已使用文件数 */
uint32_t fs_count_symlinks(void); /**< 统计符号链接条目数 */
file_t *fs_get_file(uint32_t index); /**< 按索引获取文件 */
vfs_node_t *fs_get_node(uint32_t index); /**< 按索引获取 VFS 节点 */
void fs_read_file(file_t *f);    /**< 读取文件（预留接口） */

int fs_mkdir(const char *name);
int fs_rmdir(const char *name);
int fs_opendir(const char *name);
int fs_readdir(const char *name, char *out_name, uint32_t *out_type);
int fs_closedir(const char *name);

#endif
