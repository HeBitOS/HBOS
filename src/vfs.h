/**
 * @file vfs.h
 * @brief 虚拟文件系统（VFS）头文件，定义统一的文件操作接口与数据结构
 *
 * @layer   fs
 * @owner   src/
 * @stable  internal
 *
 * 依赖    见文件正文 #include；本文件刻意不引入更高层的头
 * 被依赖  见 docs/agents/ 对应子系统地图
 *
 * 索引头文件
 *   类型  vfs_node_type_t  节点类型
 *         vfs_ops_t        操作接口函数指针表
 *         vfs_node         （待补）
 *         vfs_node_t       查找节点并跟随符号链接
 *   宏    VFS_MAX_NAME   完整 VFS 路径最大长度（含结尾 '/0…
 *         VFS_MAX_NODES  最大 VFS 节点数
 *   函数  vfs_init             初始化 VFS 层
 *         vfs_resolve_path     （待补）
 *         vfs_lookup           查找节点并跟随符号链接
 *         vfs_lookup_nofollow  不跟随最终符号链接
 *         vfs_create           按路径创建 VFS 节点
 *         vfs_symlink          创建符号链接
 *         vfs_unlink           按路径删除 VFS 节点
 *         vfs_rename           （待补）
 *         vfs_read             从 VFS 节点读取数据
 *         vfs_write            向 VFS 节点写入数据
 *         vfs_truncate         把 VFS 节点截断/扩展到 size 字节
 *         vfs_count            获取 VFS 节点数量
 *         vfs_get              按索引获取 VFS 节点
 *         vfs_mkdir            （待补）
 *         vfs_rmdir            （待补）
 *         vfs_opendir          （待补）
 *         vfs_readdir          （待补）
 *         vfs_readdir_at       （待补）
 *         vfs_closedir         （待补）
 *         vfs_fs_lock          进入全局文件系统临界区（可重入）
 *         vfs_fs_unlock        离开临界区（与 vfs_fs_lock 配对）
 */
#ifndef HBOS_VFS_H
#define HBOS_VFS_H

#include "types.h"
#include "sys/types.h"

#define VFS_MAX_NAME 256        /**< 完整 VFS 路径最大长度（含结尾 '\0'） */
#define VFS_MAX_NODES 64        /**< 最大 VFS 节点数 */

/** VFS 节点类型枚举 */
typedef enum {
    VFS_NODE_FILE = 0,          /**< 普通文件 */
    VFS_NODE_DIR,               /**< 目录 */
    VFS_NODE_SYMLINK,           /**< 符号链接 */
    VFS_NODE_CHARDEV            /**< 字符设备 */
} vfs_node_type_t;

typedef struct vfs_node vfs_node_t;

/** VFS 操作接口结构体，对标 Linux struct file_operations */
typedef struct {
    int (*read)(vfs_node_t *node, uint32_t offset, void *buf, uint32_t count);
    int (*write)(vfs_node_t *node, uint32_t offset, const void *buf, uint32_t count);
    int (*truncate)(vfs_node_t *node, uint32_t size);
    int (*unlink)(vfs_node_t *node);
    int (*ioctl)(vfs_node_t *node, uint32_t cmd, void *arg);
    int (*readdir)(vfs_node_t *node, uint32_t index, char *name, uint32_t *type);
} vfs_ops_t;

/** VFS 节点结构体，表示文件系统中的一个节点 */
struct vfs_node {
    char name[VFS_MAX_NAME];    /**< 节点名称 */
    vfs_node_type_t type;       /**< 节点类型 */
    uint32_t size;              /**< 当前数据大小（字节） */
    uint32_t capacity;          /**< 容量上限（字节） */
    void *private_data;         /**< 指向底层文件系统私有数据的指针 */
    const vfs_ops_t *ops;       /**< 操作接口函数指针表 */
    uint32_t uid;               /**< 属主用户 ID */
    uint32_t gid;               /**< 属主组 ID */
    uint32_t mode;              /**< 权限位（含 S_IFMT 类型位） */
    uint64_t rdev;              /**< 设备号 (makedev) */
};

int vfs_init(void);             /**< 初始化 VFS 层 */
void vfs_note_symlink(void);    /**< 登记外部（devfs）符号链接存在，启用路径展开 */
int vfs_resolve_path(const char *cwd, const char *path, char *out, uint32_t cap);
vfs_node_t *vfs_lookup(const char *path); /**< 查找节点并跟随符号链接 */
vfs_node_t *vfs_lookup_nofollow(const char *path); /**< 不跟随最终符号链接 */
vfs_node_t *vfs_create(const char *path); /**< 按路径创建 VFS 节点 */
vfs_node_t *vfs_symlink(const char *path, const char *target); /**< 创建符号链接 */
int vfs_unlink(const char *path); /**< 按路径删除 VFS 节点 */
int vfs_rename(const char *old_path, const char *new_path, int replace);
int vfs_read(vfs_node_t *node, uint32_t offset, void *buf, uint32_t count); /**< 从 VFS 节点读取数据 */
int vfs_write(vfs_node_t *node, uint32_t offset, const void *buf, uint32_t count); /**< 向 VFS 节点写入数据 */
int vfs_truncate(vfs_node_t *node, uint32_t size); /**< 把 VFS 节点截断/扩展到 size 字节 */
uint32_t vfs_count(void);      /**< 获取 VFS 节点数量 */
vfs_node_t *vfs_get(uint32_t index); /**< 按索引获取 VFS 节点 */

/**
 * Register an immutable file backed by caller-owned bytes.  The bytes must
 * remain valid for the lifetime of the VFS node (embedded kernel blobs do).
 * Reads are zero-copy from the backing store; writes/truncate/unlink fail.
 */
vfs_node_t *vfs_register_static_file(const char *path, const void *data,
                                     uint32_t size);

int vfs_mkdir(const char *path);
int vfs_rmdir(const char *path);
int vfs_opendir(const char *path);
int vfs_readdir(const char *path, char *name, uint32_t *type);
int vfs_readdir_at(const char *path, uint32_t index, char *name, uint32_t *type);
int vfs_closedir(const char *path);
int vfs_resolve_symlinks(const char *path, char *out, uint32_t cap); /**< 展开路径中的所有符号链接 */

/**
 * @brief 全局文件系统临界区（可重入，按 task 识别持有者）。
 *
 * 为什么需要：调度器是**抢占式**的（PIT 每个 tick 在 gdt_idt.c:1262 调
 * task_schedule），而块 I/O 是轮询等待（ahci.c 的 ahci_cmd_once 用
 * cpu_relax 自旋、中断始终开着）。也就是说：
 *   · 一个任务可以在 ext2 的"读位图 → 改位图 → 写位图"中间被切走；
 *   · ext2 的 g_io_buf/g_map_buf/g_free_buf/g_ind_slot 与 tmpfs 的
 *     页表/配额都是文件级静态状态，两个任务同时进入必然互相踩。
 * 所以这里提供一把"整个文件系统一把锁"的临界区：
 *   · 同一个任务重入只加深度（fs.c/vfs.c 互相调用不会自锁死）；
 *   · 持锁期间禁止本 CPU 抢占（临界区不会被同核定时器切走）；
 *   · 换核/SMP 用原子位互斥，等待方 task_yield 让出 CPU 而不是烧核。
 *
 * 不变量：持锁期间不做阻塞等待（不 sleep、不等人）；只做块 I/O 与内存
 * 拷贝。锁粒度由 vfs_read/vfs_write 的 16 KiB 分块限制。
 */
void vfs_fs_lock(void);
void vfs_fs_unlock(void);

#endif
