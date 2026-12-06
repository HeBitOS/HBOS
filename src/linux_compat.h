/**
 * @file linux_compat.h
 * @brief Lightweight Linux/POSIX event and file-watch compatibility.
 *
 * The implementation deliberately reuses the HBOS task fd table and
 * cooperative scheduler.  It does not add a second VFS or a resident
 * compatibility daemon.
 *
 * @layer   user
 * @owner   src/
 * @stable  internal
 *
 * 依赖    见文件正文 #include；本文件刻意不引入更高层的头
 * 被依赖  见 docs/agents/ 对应子系统地图
 *
 * 索引头文件
 *   类型  linux_pollfd_t      结构体 / 类型别名
 *         linux_epoll_data_t  结构体 / 类型别名
 *   宏    LINUX_POLLIN            常量 / 特性宏
 *         LINUX_POLLOUT           常量 / 特性宏
 *         LINUX_POLLERR           常量 / 特性宏
 *         LINUX_POLLHUP           常量 / 特性宏
 *         LINUX_POLLNVAL          常量 / 特性宏
 *         LINUX_EPOLL_CTL_ADD     LINUXEPOLLCTL添加
 *         LINUX_EPOLL_CTL_DEL     常量 / 特性宏
 *         LINUX_EPOLL_CTL_MOD     常量 / 特性宏
 *         LINUX_EPOLLONESHOT      常量 / 特性宏
 *         LINUX_EPOLLET           常量 / 特性宏
 *         LINUX_EFD_SEMAPHORE     常量 / 特性宏
 *         LINUX_EFD_NONBLOCK      常量 / 特性宏
 *         LINUX_EFD_CLOEXEC       常量 / 特性宏
 *         LINUX_IN_ACCESS         常量 / 特性宏
 *         LINUX_IN_MODIFY         常量 / 特性宏
 *         LINUX_IN_ATTRIB         常量 / 特性宏
 *         LINUX_IN_CLOSE_WRITE    LINUXIN关闭写
 *         LINUX_IN_CLOSE_NOWRITE  LINUXIN关闭NOWRITE
 *         LINUX_IN_OPEN           LINUXIN打开
 *         LINUX_IN_MOVED_FROM     常量 / 特性宏
 *         LINUX_IN_MOVED_TO       常量 / 特性宏
 *         LINUX_IN_CREATE         LINUXIN创建
 *         LINUX_IN_DELETE         LINUXIN删除
 *         LINUX_IN_DELETE_SELF    LINUXIN删除SELF
 *         LINUX_IN_MOVE_SELF      LINUXIN移动SELF
 *         LINUX_IN_Q_OVERFLOW     常量 / 特性宏
 *         LINUX_IN_IGNORED        常量 / 特性宏
 *         LINUX_IN_ISDIR          常量 / 特性宏
 *   函数  linux_fdid_record             记录一次 fd 物化（open/dup/scm…）
 *         linux_fdid_event_of           反查某 fd 最近一次物化事件
 *         linux_fdid_dump               打印 fd 溯源环形缓冲
 *         linux_fdid_close              记录 close（fd 复用/身份漂移证据）
 *         linux_fdid_record_inherit     登记 fork 继承来的 FD_FILE fd
 *         linux_fdid_chain_dump         打印某 fd 的出身链（← parent_pid）
 *         linux_compat_read             （待补）
 *         linux_compat_write            （待补）
 *         linux_compat_close            （待补）
 *         linux_compat_retain           （待补）
 *         linux_compat_retain_entry     按 fd 条目直接调整 pipe 引用计数…
 *         linux_compat_release_entry    （待补）
 *         posix_pipe_write_end_open     读端阻塞判断用：除自己以外是否还有写端（见…
 *         linux_compat_retain_task      （待补）
 *         linux_compat_release_task     （待补）
 *         linux_compat_poll             （待补）
 *         linux_compat_pipe2            （待补）
 *         linux_compat_eventfd2         （待补）
 *         linux_compat_epoll_create1    （待补）
 *         linux_compat_inotify_init1    （待补）
 *         linux_compat_inotify_add_watch  （待补）
 *         linux_compat_inotify_rm_watch  （待补）
 *         linux_compat_getrandom        （待补）
 *         linux_compat_unix_socket      （待补）
 *         linux_compat_unix_socketpair  （待补）
 *         linux_compat_unix_bind        （待补）
 *         linux_compat_unix_listen      （待补）
 *         linux_compat_unix_accept      （待补）
 *         linux_compat_unix_connect     （待补）
 *         linux_compat_unix_getsockname  （待补）
 *         linux_compat_unix_getpeername  （待补）
 *         linux_compat_unix_recv        （待补）
 *         linux_compat_unix_shutdown    （待补）
 *         linux_compat_unix_send_rights  （待补）
 *         linux_compat_shm_is_path      /dev/shm 内存后备（见 linux…
 *         linux_compat_shm_open         按名字打开或创建内存后备文件
 *         linux_compat_shm_stat         回填内存后备文件字节数
 *         linux_compat_shm_unlink       摘掉名字到内存槽的登记
 *         linux_compat_shm_rename       覆盖层文件重命名
 *         linux_compat_memfd_create     （待补）
 *         linux_compat_memfd_truncate   （待补）
 *         linux_compat_memfd_size       （待补）
 *         linux_compat_memfd_unmap      （待补）
 *         linux_compat_memfd_retain_map  （待补）
 *         linux_compat_shm_lookup       （待补）
 *         linux_compat_timerfd_create   （待补）
 *         linux_compat_timerfd_gettime  （待补）
 *         linux_compat_signalfd         （待补）
 *         linux_compat_signalfd_consume  （待补）
 *         linux_compat_epoll_notify     唤醒等待事件驱动 I/O 的 epoll 任务
 */
#ifndef HBOS_LINUX_COMPAT_H
#define HBOS_LINUX_COMPAT_H

#include <stddef.h>
#include <stdint.h>

struct task;
#include "fd.h"

#define LINUX_POLLIN   0x001
#define LINUX_POLLOUT  0x004
#define LINUX_POLLERR  0x008
#define LINUX_POLLHUP  0x010
#define LINUX_POLLNVAL 0x020

#define LINUX_EPOLL_CTL_ADD 1
#define LINUX_EPOLL_CTL_DEL 2
#define LINUX_EPOLL_CTL_MOD 3

/* epoll event flags (mirror the user-space <sys/epoll.h> values). */
#define LINUX_EPOLLONESHOT (1U << 30)
#define LINUX_EPOLLET      (1U << 31)

#define LINUX_EFD_SEMAPHORE 1
#define LINUX_EFD_NONBLOCK  0x800
#define LINUX_EFD_CLOEXEC   0x80000

/* Linux inotify event bits used by the VFS notification hook. */
#define LINUX_IN_ACCESS        0x00000001U
#define LINUX_IN_MODIFY        0x00000002U
#define LINUX_IN_ATTRIB        0x00000004U
#define LINUX_IN_CLOSE_WRITE   0x00000008U
#define LINUX_IN_CLOSE_NOWRITE 0x00000010U
#define LINUX_IN_OPEN          0x00000020U
#define LINUX_IN_MOVED_FROM    0x00000040U
#define LINUX_IN_MOVED_TO      0x00000080U
#define LINUX_IN_CREATE        0x00000100U
#define LINUX_IN_DELETE        0x00000200U
#define LINUX_IN_DELETE_SELF   0x00000400U
#define LINUX_IN_MOVE_SELF     0x00000800U
#define LINUX_IN_Q_OVERFLOW    0x00004000U
#define LINUX_IN_IGNORED       0x00008000U
#define LINUX_IN_ISDIR         0x40000000U

typedef struct {
    int fd;
    int16_t events;
    int16_t revents;
} linux_pollfd_t;

typedef union {
    void *ptr;
    int fd;
    uint32_t u32;
    uint64_t u64;
} linux_epoll_data_t;

typedef struct {
    uint32_t events;
    linux_epoll_data_t data;
} __attribute__((packed)) linux_epoll_event_t;

long linux_compat_read(int fd, void *buffer, size_t count);
long linux_compat_write(int fd, const void *buffer, size_t count);
int linux_compat_close(int fd);
void linux_compat_retain(int fd);
/* 按 fd 条目直接调整 pipe 引用计数（fork 复制 fd 表时用，见 task.c）。 */
void linux_compat_retain_entry(fd_entry_t *entry);
void linux_compat_release_entry(fd_entry_t *entry);
/* 读端阻塞判断用：除自己以外是否还有写端（见 posix.c 的 read()）。 */
int posix_pipe_write_end_open(void *pipe);
void linux_compat_retain_task(struct task *task);
void linux_compat_release_task(struct task *task);

int linux_compat_poll(linux_pollfd_t *fds, uint32_t count, int timeout_ms);
int linux_compat_pipe2(int pipefd[2], int flags);
int linux_compat_eventfd2(uint32_t initial_value, int flags);
int linux_compat_epoll_create1(int flags);
int linux_compat_epoll_ctl(int epfd, int operation, int fd,
                           const linux_epoll_event_t *event);
int linux_compat_epoll_wait(int epfd, linux_epoll_event_t *events,
                            int max_events, int timeout_ms);
int linux_compat_inotify_init1(int flags);
int linux_compat_inotify_add_watch(int fd, const char *path, uint32_t mask);
int linux_compat_inotify_rm_watch(int fd, int watch_descriptor);
void linux_compat_inotify_notify(const char *path, uint32_t mask,
                                 int is_directory);
void linux_compat_inotify_move(const char *old_path, const char *new_path,
                               int is_directory);
void linux_compat_inotify_replace_target(const char *path,
                                         int is_directory);
long linux_compat_getrandom(void *buffer, size_t count, unsigned int flags);
int linux_compat_futex(uint32_t *address, int operation, uint32_t value,
                       const void *timeout);
int linux_compat_futex6(uint32_t *address, int operation, uint32_t value,
                        const void *timeout, uint32_t *address2,
                        uint32_t bitset);

int linux_compat_unix_socket(int type, int protocol);
int linux_compat_unix_socketpair(int type, int protocol, int pair[2]);
int linux_compat_unix_bind(int fd, const void *address, size_t length);
int linux_compat_unix_listen(int fd, int backlog);
int linux_compat_unix_accept(int fd, void *address, uint32_t *length);
int linux_compat_unix_connect(int fd, const void *address, size_t length);
int linux_compat_unix_getsockname(int fd, void *address, uint32_t *length);
int linux_compat_unix_getpeername(int fd, void *address, uint32_t *length);
long linux_compat_unix_send(int fd, const void *buffer, size_t count,
                            int flags);
long linux_compat_unix_recv(int fd, void *buffer, size_t count, int flags);
int linux_compat_netlink_socket(int type, int protocol);
int linux_compat_netlink_is(int fd);
int linux_compat_netlink_bind(int fd, const void *address, size_t length);
int linux_compat_netlink_name(int fd, void *address, uint32_t *length);
long linux_compat_netlink_sendto(int fd, const void *buffer, size_t count,
                                 int flags, const void *address,
                                 size_t address_length);
long linux_compat_netlink_recvfrom(int fd, void *buffer, size_t count,
                                   int flags, void *address,
                                   uint32_t *address_length);
int linux_compat_unix_getsockopt(int fd, int level, int option,
                                 void *value, uint32_t *length);
int linux_compat_unix_setsockopt(int fd, int level, int option,
                                 const void *value, uint32_t length);
int linux_compat_unix_shutdown(int fd, int how);
int linux_compat_loopback_bind(int fd, uint16_t port);
int linux_compat_loopback_connect(int fd, uint16_t port);
int linux_compat_loopback_name(int fd, int peer, void *address,
                               uint32_t *length);
int linux_compat_is_loopback_socket(int fd);
int linux_compat_unix_send_rights(int fd, const int *fds, size_t count);
int linux_compat_unix_recv_rights(int fd, int *fds, size_t capacity,
                                  size_t *received, int *truncated);

/* /dev/shm 内存后备（见 linux_compat.c 的实现注释）。 */
/* ── fd 身份溯源（诊断，不参与功能） ──────────────────────────────
 *
 * Chromium 的 base::File 会对"手上已有的 fd"做
 *   fcntl(fd, F_GETFL) & O_ACCMODE == 它以为的访问模式
 * 校验（不相等即 IMMEDIATE_CRASH）。而这个 fd 可能是 open / dup2 /
 * fcntl(F_DUPFD) / SCM_RIGHTS 任一条路径造出来的 —— 崩溃现场只剩一个
 * int3 地址，必须能反查"这个 fd 是谁、从哪来"。每次 fd 条目被"物化"
 * 时在这里留一条溯源记录，用户态异常时随 fd 表一起打印。 */
void linux_fdid_record(int fd, const char *event);
void linux_shm_trace_dump(void);
void linux_shm_trace_note(const char *event, const char *path, int fd,
                          int flags);
void linux_shm_trace_dup2(int oldfd, int newfd, const char *src_path,
                          int flags);
void linux_fdid_close(int fd);
void linux_fdid_record_inherit(struct task *child, int parent_pid);
void linux_fdid_chain_dump(int fd, int max_hops);
const char *linux_fdid_event_of(int fd, int *owner_pid);
void linux_fdid_dump(void);

int linux_compat_shm_is_path(const char *path);
/* 可写覆盖层统一判断：/dev/shm 下的条目，以及 /tmp 下的普通文件
 * （目录、符号链接、socket 不算）。syscall.c 里所有 open/unlink/stat/mkdir
 * 的分流都用它。 */
int linux_compat_overlay_is_path(const char *path);
int linux_compat_shm_open(const char *path, int flags);
int linux_compat_shm_stat(const char *path, uint64_t *size);
int linux_compat_shm_unlink(const char *path);
int linux_compat_shm_rename(const char *oldpath, const char *newpath);
int linux_compat_memfd_create(const char *name, unsigned int flags);
int linux_compat_memfd_truncate(int fd, uint64_t size);
int linux_compat_memfd_size(int fd, uint64_t *size);
int linux_compat_memfd_read_at(int fd, uint64_t offset,
                               void *buffer, size_t count);
/* 往 memfd 指定偏移写。Linux 允许越过 EOF 写(空洞补零)，这里会把
 * slot 扩容到 offset+count。软件光栅/共享位图正是用 pwrite 写共享内存。 */
int linux_compat_memfd_write_at(int fd, uint64_t offset,
                                const void *buffer, size_t count);
int linux_compat_memfd_map(int fd, uint64_t address, size_t length,
                           uint64_t offset, int writable,
                           uint32_t *backing_id);
void linux_compat_memfd_unmap(uint32_t backing_id);
int linux_compat_memfd_retain_map(uint32_t backing_id);

/* MAP_SHARED 普通文件映射的共享物理页登记表。
 *
 * Linux 语义：同一文件被 mmap(MAP_SHARED) 多次，所有映射看到同一份物理页，
 * 一端写另一段立刻可见。HBOS 原来把它退化成"每张映射各一份私有快照"，
 * 于是 Chromium 走 /dev/shm 文件的 IPC 共享缓冲时写端与读端互不可见 ——
 * 实测 headless 的命令页因此拿到空 HTML，脚本没加载，
 * DevTools 里报 executeCommands is not defined。
 *
 * 下面三个函数按 (文件节点, 文件内页号) 共享物理页并做引用计数。 */
uint64_t linux_compat_shm_page(struct vfs_node *node, uint64_t page_index,
                               void *private_data, int *created);
uint64_t linux_compat_shm_lookup(struct vfs_node *node, uint64_t page_index);
void linux_compat_shm_update(struct vfs_node *node, uint32_t offset,
                             const void *data, uint32_t count);
void linux_compat_shm_unmap(struct vfs_node *node, uint64_t backing_offset,
                            uint64_t bytes);
void linux_compat_shm_invalidate(struct vfs_node *node);

int linux_compat_timerfd_create(int clockid, int flags);
int linux_compat_timerfd_settime(int fd, int flags,
                                 const void *new_value, void *old_value);
int linux_compat_timerfd_gettime(int fd, void *curr_value);

int linux_compat_signalfd(int fd, const void *sigset_ptr, int flags);
int linux_compat_signalfd_consume(struct task *task, int sig);
void linux_compat_epoll_notify(void);

#endif /* HBOS_LINUX_COMPAT_H */
