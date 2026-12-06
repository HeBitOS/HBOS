#include "tty.h"
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdarg.h>

#include "../errno.h"
#include "../fcntl.h"
#include "../fd.h"
#include "../stdlib.h"
#include "../string.h"
#include "../sys/stat.h"
#include "../unistd.h"
#include "../core/heap.h"
#include "../core/task.h"
#include "../graphics/graphics.h"
#include "../shell/shell.h"
#include "../vfs.h"
#include "../fs.h"
#include "../linux_compat.h"

static int g_errno;
static char g_posix_cwd[256] = "/";

int *__errno_location(void) {
    task_t *t = task_current();
    return t ? &t->kernel_errno : &g_errno;
}

static int set_errno(int e) {
    errno = e;
    return -1;
}

static fd_entry_t *fd_table(void) {
    task_t *task = task_current();
    return task ? task->fd_table->entries : NULL;
}

/* [DEVNULL] 诊断预算（见 open 尾部）。 */
static int g_devnull_dbg = 12;

/* 本文件没有 print_uint，诊断用最小十进制打印。 */
static void dbg_u32(uint32_t value) {
    char buf[12];
    int n = 0;
    if (!value) buf[n++] = '0';
    while (value) { buf[n++] = (char)('0' + value % 10); value /= 10; }
    while (n) console_putchar(buf[--n]);
}

static fd_entry_t *fds_of(int fd) {
    fd_entry_t *fds = fd_table();
    if (!fds || fd < 0 || fd >= POSIX_MAX_FDS) return NULL;
    return &fds[fd];
}

static uint32_t g_next_open_id = 1U;

static int fd_alloc(vfs_node_t *node, int flags, const char *path) {
    fd_entry_t *fds = fd_table();
    if (!fds) return set_errno(EBADF);
    for (int fd = 3; fd < POSIX_MAX_FDS; fd++) {
        if (__atomic_test_and_set(&fds[fd].used, __ATOMIC_ACQUIRE)) continue;
        fds[fd].used = true;
        fds[fd].node = node;
        fds[fd].flags = flags;
        fds[fd].offset = (flags & O_APPEND) ? node->size : 0;
        fds[fd].type = FD_FILE;
        fds[fd].open_id = __atomic_add_fetch(&g_next_open_id, 1U, __ATOMIC_RELAXED);
        fds[fd].pipe = NULL;
        if (path) {
            strncpy(fds[fd].path, path, sizeof(fds[fd].path) - 1);
            fds[fd].path[sizeof(fds[fd].path) - 1] = 0;
        } else {
            fds[fd].path[0] = 0;
        }
        return fd;
    }
    return set_errno(EMFILE);
}

static int resolve_user_path(const char *path, char out[256]) {
    if (!path) return set_errno(EFAULT);
    if (vfs_resolve_path(g_posix_cwd, path, out, 256) < 0) return set_errno(EINVAL);
    return 0;
}

/* Minimal POSIX-style permission check.  Root bypasses read/write; for
 * execute it still requires at least one execute bit (matching the usual
 * Unix convention).  Non-root processes are checked against user/group/other
 * mode bits using euid/egid plus supplementary groups. */
static int vfs_check_access(vfs_node_t *node, int want_read,
                            int want_write, int want_exec) {
    if (!node) return ENOENT;
    task_t *cur = task_current();
    if (!cur) return EACCES;

    uint32_t mode = node->mode;
    if (cur->euid == 0) {
        if (want_exec && !(mode & (S_IXUSR | S_IXGRP | S_IXOTH)))
            return EACCES;
        return 0;
    }

    uint32_t bits;
    if (cur->euid == node->uid) {
        bits = (mode >> 6) & 7U;
    } else {
        int in_group = cur->egid == node->gid;
        for (uint32_t i = 0; !in_group && i < cur->group_count; i++)
            in_group = cur->groups[i] == node->gid;
        bits = in_group ? (mode >> 3) & 7U : mode & 7U;
    }
    if (want_read && !(bits & 4U)) return EACCES;
    if (want_write && !(bits & 2U)) return EACCES;
    if (want_exec && !(bits & 1U)) return EACCES;
    return 0;
}

static int vfs_path_access(const char *full, int want_read,
                           int want_write, int want_exec, int follow) {
    vfs_node_t *node = follow ? vfs_lookup(full) : vfs_lookup_nofollow(full);
    if (!node) return set_errno(ENOENT);
    int error = vfs_check_access(node, want_read, want_write, want_exec);
    return error ? set_errno(error) : 0;
}

static int path_in_tree(const char *path, const char *root) {
    size_t length = strlen(root);
    return strcmp(path, root) == 0 ||
           (strncmp(path, root, length) == 0 && path[length] == '/');
}

static int node_is_open(vfs_node_t *node) {
    task_preempt_disable();
    int active = task_get_count();
    for (int task_index = 0; task_index < active; task_index++) {
        const task_t *task = task_get_active((uint32_t)task_index);
        if (!task || !task->fd_table) continue;
        for (int fd = 0; fd < POSIX_MAX_FDS; fd++) {
            const fd_entry_t *entry = &task->fd_table->entries[fd];
            if (entry->used && entry->node == node) {
                task_preempt_enable();
                return 1;
            }
        }
    }
    task_preempt_enable();
    return 0;
}

static int rename_parent_status(const char *path) {
    char parent[256];
    const char *slash = strrchr(path, '/');
    if (!slash) return ENOENT;
    if (slash == path) {
        strcpy(parent, "/");
    } else {
        size_t length = (size_t)(slash - path);
        memcpy(parent, path, length);
        parent[length] = '\0';
    }
    vfs_node_t *node = vfs_lookup(parent);
    if (!node) return ENOENT;
    return node->type == VFS_NODE_DIR ? 0 : ENOTDIR;
}

static void rewrite_cwd_after_rename(const char *old_path,
                                     const char *new_path) {
    if (!path_in_tree(g_posix_cwd, old_path)) return;
    size_t old_length = strlen(old_path);
    const char *suffix = g_posix_cwd + old_length;
    char rewritten[sizeof(g_posix_cwd)];
    if (strlen(new_path) + strlen(suffix) >= sizeof(rewritten)) return;
    strcpy(rewritten, new_path);
    strcat(rewritten, suffix);
    strcpy(g_posix_cwd, rewritten);
}

static fd_entry_t *fd_get(int fd) {
    fd_entry_t *fds = fd_table();
    if (!fds || fd < 3 || fd >= POSIX_MAX_FDS || !fds[fd].used) return NULL;
    return &fds[fd];
}

static fd_entry_t *fd_get_redirectable(int fd) {
    fd_entry_t *fds = fd_table();
    if (!fds || fd < 0 || fd >= POSIX_MAX_FDS || !fds[fd].used) return NULL;
    return &fds[fd];
}

static ssize_t posix_pipe_write_ring(pipe_t *p, int flags, const void *buf,
                                     size_t count) {
    extern void linux_compat_epoll_notify(void);
    uint32_t written = 0;
    while (written < count) {
        uint32_t avail = PIPE_BUF_SIZE - p->count;
        if (avail == 0) {
            if (flags & O_NONBLOCK)
                return written ? (ssize_t)written : set_errno(EAGAIN);
            task_yield();
            continue;
        }
        uint32_t chunk = (uint32_t)(count - written);
        if (chunk > avail) chunk = avail;
        uint32_t first = PIPE_BUF_SIZE - p->write_pos;
        if (first > chunk) first = chunk;
        const uint8_t *src = (const uint8_t *)buf + written;
        memcpy(p->buf + p->write_pos, src, first);
        if (chunk > first)
            memcpy(p->buf, src + first, chunk - first);
        p->write_pos = (p->write_pos + chunk) & (PIPE_BUF_SIZE - 1U);
        p->count += chunk;
        written += chunk;
    }
    if (written) {
        __atomic_fetch_add(&p->in_seq, 1, __ATOMIC_RELEASE);
        linux_compat_epoll_notify();
    }
    return (ssize_t)written;
}

static ssize_t posix_pipe_read_ring(pipe_t *p, int flags, void *buf,
                                    size_t count, int check_sig) {
    extern void linux_compat_epoll_notify(void);
    uint32_t got = 0;
    while (got < count) {
        if (p->count == 0) {
            if (got || !posix_pipe_write_end_open(p)) break;
            if (flags & O_NONBLOCK)
                return set_errno(EAGAIN);
            if (check_sig && task_has_pending_signal())
                return set_errno(EINTR);
            task_yield();
            continue;
        }
        int was_full = (p->count >= PIPE_BUF_SIZE);
        uint32_t chunk = (uint32_t)(count - got);
        if (chunk > p->count) chunk = p->count;
        uint32_t first = PIPE_BUF_SIZE - p->read_pos;
        if (first > chunk) first = chunk;
        uint8_t *dst = (uint8_t *)buf + got;
        memcpy(dst, p->buf + p->read_pos, first);
        if (chunk > first)
            memcpy(dst + first, p->buf, chunk - first);
        p->read_pos = (p->read_pos + chunk) & (PIPE_BUF_SIZE - 1U);
        p->count -= chunk;
        got += chunk;
        if (was_full && chunk) linux_compat_epoll_notify();
        if (p->count == 0) break;
    }
    if (got) {
        __atomic_fetch_add(&p->in_seq, 1, __ATOMIC_RELEASE);
        __atomic_fetch_add(&p->out_seq, 1, __ATOMIC_RELEASE);
    }
    return (ssize_t)got;
}

ssize_t write(int fd, const void *buf, size_t count) {
    if (!buf && count) return set_errno(EFAULT);
    if (fd == STDOUT_FILENO || fd == STDERR_FILENO) {
        fd_entry_t *redir = fd_get_redirectable(fd);
        if (redir) {
            if (redir->type == FD_PIPE && redir->pipe)
                return posix_pipe_write_ring(redir->pipe, redir->flags, buf, count);
            /* 同 read()：终端设备绕开 vfs_write 的全局锁。
             * fd 1 被 dup2 到 pty slave 后，bash 每打印一个提示符都走这里；
             * 而 s2m 缓冲满了会在 ld_out 里 task_yield 等 Konsole 取走，
             * 持着全局 VFS 锁等就等于把整个桌面挂起。 */
            if (redir->type == FD_FILE && redir->node &&
                redir->node->ops && redir->node->ops->write &&
                tty_node_is_tty(redir->node)) {
                int r = redir->node->ops->write(redir->node, redir->offset,
                                                buf, (uint32_t)count);
                if (r < 0) return set_errno(-r);
                redir->offset += (uint32_t)r;
                return (ssize_t)r;
            }
            uint32_t offset = (redir->flags & O_APPEND) ? redir->node->size : redir->offset;
            int written = vfs_write(redir->node, offset, buf, (uint32_t)count);
            if (written < 0)
                return set_errno(written < -1 ? -written : ENOSPC);
            redir->offset = offset + (uint32_t)written;
            return (ssize_t)written;
        }
    }
    if (fd == STDOUT_FILENO || fd == STDERR_FILENO) {
        console_write((const char *)buf, count);
        return (ssize_t)count;
    }

    fd_entry_t *ent = fd_get(fd);
    if (!ent) return set_errno(EBADF);

    if (ent->type == FD_PIPE && ent->pipe)
        return posix_pipe_write_ring(ent->pipe, ent->flags, buf, count);

    if ((ent->flags & O_ACCMODE) == O_RDONLY) return set_errno(EBADF);

    /* 同 read()：pty 绕开 vfs_write 的全局锁。
     * master→slave 方向也要走 emit_s2m，而 s2m 满了会 task_yield 等
     * Konsole 取走数据 —— 持着全局 VFS 锁等，整个桌面就停了。 */
    if (ent->type == FD_FILE && ent->node &&
        ent->node->ops && ent->node->ops->write &&
        tty_node_is_tty(ent->node)) {
        int r = ent->node->ops->write(ent->node, ent->offset, buf,
                                      (uint32_t)count);
        if (r < 0) return set_errno(-r);
        ent->offset += (uint32_t)r;
        return (ssize_t)r;
    }

    uint32_t offset = (ent->flags & O_APPEND) ? ent->node->size : ent->offset;
    int written = vfs_write(ent->node, offset, buf, (uint32_t)count);
    if (written < 0)
        return set_errno(written < -1 ? -written : ENOSPC);
    ent->offset = offset + (uint32_t)written;
    return (ssize_t)count;
}

ssize_t read(int fd, void *buf, size_t count) {
    if (!buf && count) return set_errno(EFAULT);
    if (fd == STDIN_FILENO) {
        fd_entry_t *redir = fd_get_redirectable(fd);
        if (redir) {
            if (redir->type == FD_PIPE && redir->pipe)
                return posix_pipe_read_ring(redir->pipe, redir->flags, buf, count, 0);
            /* 终端设备必须绕开 vfs_read —— 见本函数后面那段长注释。
             * 这一支是交互式 bash 真正走的路：fd 0 被 dup2 到 pty slave
             * 之后，bash 就在这里阻塞等一整行输入，而 vfs_read 会把**全局**
             * VFS 锁一起锁住，整个桌面（Konsole 写 master、hbos_wl_fb 读
             * /dev/input/event0）就都排在这把锁后面停摆。 */
            if (redir->type == FD_FILE && redir->node &&
                redir->node->ops && redir->node->ops->read &&
                tty_node_is_tty(redir->node)) {
                if (redir->flags & O_NONBLOCK) {
                    extern int pty_node_readable(const void *node);
                    extern int pty_slave_readable(const void *node);
                    int ro = pty_node_readable(redir->node);
                    if (ro < 0) ro = pty_slave_readable(redir->node);
                    if (ro == 0) return set_errno(EAGAIN);
                }
                int r = redir->node->ops->read(redir->node, redir->offset,
                                               buf, (uint32_t)count);
                if (r < 0) return set_errno(-r);
                redir->offset += (uint32_t)r;
                return (ssize_t)r;
            }
            int got_i = vfs_read(redir->node, redir->offset, buf, (uint32_t)count);
            if (got_i < 0) return set_errno(EIO);
            uint32_t got = (uint32_t)got_i;
            redir->offset += got;
            return (ssize_t)got;
        }
        return (ssize_t)tty_console_read((char *)buf, (uint32_t)count);
    }

    fd_entry_t *ent = fd_get(fd);
    if (!ent) return set_errno(EBADF);

    if (ent->type == FD_PIPE && ent->pipe)
        return posix_pipe_read_ring(ent->pipe, ent->flags, buf, count, 1);

    if ((ent->flags & O_ACCMODE) == O_WRONLY) return set_errno(EBADF);

    /* pty slave 必须绕开 vfs_read。
     *
     * vfs_read 在整个 node->ops->read 调用期间持有**全局** VFS 锁，
     * 而 pty slave 的 read 是要阻塞等键盘输入的（ld_read 在 ICANON 下
     * 循环 task_yield 直到有一整行）。交互式 bash 一起来就卡在 read(0)
     * 上，于是这把锁被整个桌面的唯一读者长期占住 —— Konsole 写 master、
     * hbos_wl_fb 读 /dev/input/event0 全在同一把锁后面排队，整个 GUI
     * 一起停摆。
     *
     * 终端设备本来就没有"目录项/元数据"要保护：ldisc 的状态全部在
     * pty_t/ldisc_t 里，由行规程自己维护。直接调 ops->read 即可。 */
    if (ent->type == FD_FILE && ent->node &&
        ent->node->ops && ent->node->ops->read &&
        tty_node_is_tty(ent->node)) {
        /* O_NONBLOCK：Konsole 拿到 master 后立刻 fcntl(F_SETFL, O_NONBLOCK)，
         * 之后按"没数据就 EAGAIN"来驱动事件循环。Linux 在这种情况下
         * read 返回 EAGAIN（实测），而在 HBOS 里若让它阻塞等数据，
         * 这个进程就再也不回去 poll 了。pty_node_readable 对非 master
         * 节点返回 -1，所以这里只影响 master。 */
        if (ent->flags & O_NONBLOCK) {
            extern int pty_node_readable(const void *node);
            extern int pty_slave_readable(const void *node);
            int ro = pty_node_readable(ent->node);
            if (ro < 0) ro = pty_slave_readable(ent->node);
            if (ro == 0) return set_errno(EAGAIN);
        }
        int r = ent->node->ops->read(ent->node, ent->offset, buf,
                                     (uint32_t)count);
        if (r < 0) return set_errno(-r);
        ent->offset += (uint32_t)r;
        return (ssize_t)r;
    }

    int got_i = vfs_read(ent->node, ent->offset, buf, (uint32_t)count);
    if (got_i < 0) return set_errno(EIO);
    uint32_t got = (uint32_t)got_i;
    ent->offset += got;
    return (ssize_t)got;
}

int close(int fd) {
    if (fd >= STDIN_FILENO && fd <= STDERR_FILENO) {
        fd_entry_t *redir = fd_get_redirectable(fd);
        if (redir) {
            if (redir->type == FD_PIPE && redir->pipe) {
                pipe_t *p = redir->pipe;
                if ((redir->flags & O_ACCMODE) != O_RDONLY) {
                    if (__atomic_sub_fetch(&p->write_refs, 1, __ATOMIC_ACQ_REL) <= 0)
                        __atomic_fetch_add(&p->in_seq, 1, __ATOMIC_RELEASE);
                }
                if (__atomic_sub_fetch(&p->ref_count, 1, __ATOMIC_ACQ_REL) <= 0)
                    kfree(p);
            }
            redir->used = false;
            redir->node = NULL;
            redir->offset = 0;
            redir->flags = 0;
            redir->pipe = NULL;
        }
        return 0;
    }
    fd_entry_t *ent = fd_get(fd);
    if (ent) {
        if (ent->type == FD_PIPE && ent->pipe) {
            pipe_t *p = ent->pipe;
            if ((ent->flags & O_ACCMODE) != O_RDONLY) {
                if (__atomic_sub_fetch(&p->write_refs, 1, __ATOMIC_ACQ_REL) <= 0)
                    __atomic_fetch_add(&p->in_seq, 1, __ATOMIC_RELEASE);
            }
            if (__atomic_sub_fetch(&p->ref_count, 1, __ATOMIC_ACQ_REL) <= 0)
                kfree(p);
        }
        ent->used = false;
        ent->node = NULL;
        ent->offset = 0;
        ent->flags = 0;
        ent->pipe = NULL;
        return 0;
    }
    return set_errno(EBADF);
}

int isatty(int fd) {
    if (fd >= STDIN_FILENO && fd <= STDERR_FILENO) return 1;
    fd_entry_t *te = fd_get(fd);
    if (!te) return set_errno(EBADF);
    if (te->type == FD_FILE && tty_node_is_tty(te->node)) return 1;
    return set_errno(ENOTTY);
}

off_t lseek(int fd, off_t offset, int whence) {
    if (fd >= STDIN_FILENO && fd <= STDERR_FILENO) return set_errno(ESPIPE);
    fd_entry_t *ent = fd_get(fd);
    if (!ent) return set_errno(EBADF);

    int64_t base;
    if (whence == SEEK_SET) base = 0;
    else if (whence == SEEK_CUR) base = ent->offset;
    else if (whence == SEEK_END) base = ent->node->size;
    else return set_errno(EINVAL);

    int64_t next = base + offset;
    if (next < 0 || next > (int64_t)ent->node->capacity) return set_errno(EINVAL);
    ent->offset = (uint32_t)next;
    return (off_t)ent->offset;
}

int open(const char *path, int flags, ...) {
    char full[256];
    if (resolve_user_path(path, full) < 0) return -1;
    if ((flags & O_ACCMODE) != O_RDONLY &&
        (flags & O_ACCMODE) != O_WRONLY &&
        (flags & O_ACCMODE) != O_RDWR) {
        return set_errno(EINVAL);
    }

    mode_t create_mode = 0644;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        create_mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }

    vfs_node_t *entry = vfs_lookup_nofollow(full);
    if (entry && entry->type == VFS_NODE_SYMLINK && (flags & O_NOFOLLOW))
        return set_errno(ELOOP);
    if (entry && (flags & O_CREAT) && (flags & O_EXCL))
        return set_errno(EEXIST);
    vfs_node_t *node = vfs_lookup(full);
    int created = 0;
    if (node && !strcmp(full, "/dev/ptmx")) {
        node = (vfs_node_t *)pty_open_master();
        if (!node) return set_errno(ENOMEM);
    } else if (!node) {
        if (entry && entry->type == VFS_NODE_SYMLINK)
            return set_errno(ENOENT);
        if (!(flags & O_CREAT)) return set_errno(ENOENT);
        {
            const char *slash = strrchr(full, '/');
            if (slash && slash > full) {
                char parent[256];
                size_t plen = (size_t)(slash - full);
                if (plen >= sizeof(parent)) return set_errno(EINVAL);
                memcpy(parent, full, plen);
                parent[plen] = '\0';
                vfs_node_t *pnode = vfs_lookup(parent);
                if (!pnode) return set_errno(ENOENT);
                if (pnode->type != VFS_NODE_DIR) return set_errno(ENOTDIR);
            }
        }
        node = vfs_create(full);
        if (!node) return set_errno(ENOSPC);
        created = 1;
    }
    if ((flags & O_DIRECTORY) && node->type != VFS_NODE_DIR) return set_errno(ENOTDIR);
    if (node->type == VFS_NODE_DIR && (flags & O_ACCMODE) != O_RDONLY) return set_errno(EISDIR);

    if (created) {
        task_t *cur = task_current();
        node->uid = cur ? cur->uid : 0;
        node->gid = cur ? cur->gid : 0;
        node->mode = (node->type == VFS_NODE_DIR ? S_IFDIR : S_IFREG) |
                     (create_mode & 07777);
    }

    int access_error = 0;
    if ((flags & O_ACCMODE) == O_RDONLY)
        access_error = vfs_check_access(node, 1, 0, 0);
    else if ((flags & O_ACCMODE) == O_WRONLY)
        access_error = vfs_check_access(node, 0, 1, 0);
    else
        access_error = vfs_check_access(node, 1, 1, 0);
    if (access_error) return set_errno(access_error);

    if ((flags & O_TRUNC) && (flags & O_ACCMODE) != O_RDONLY &&
        node->type == VFS_NODE_FILE) {
        if (vfs_truncate(node, 0) < 0) return set_errno(EIO);
    }

    int opened = fd_alloc(node, flags, full);
    /* 一次性诊断（12 条）：Chromium 的 renderer 在 base::File 校验里
     * 期望 /dev/null 是 O_RDWR，但 fd 表里记的是 O_RDONLY。要判"是
     * Chromium 只读开的"还是"HBOS 把 O_RDWR 丢了"，必须看请求侧的原始
     * flags —— 请求与记账同时打在一行，一眼可判。 */
    extern int linux_debug_syscall_dump;
    if (linux_debug_syscall_dump && g_devnull_dbg > 0 && strcmp(full, "/dev/null") == 0) {
        g_devnull_dbg--;
        fd_entry_t *e = fds_of(opened);
        console_puts("[DEVNULL] fd=");
        dbg_u32((uint32_t)opened);
        console_puts(" req_flags=");
        dbg_u32((uint32_t)flags);
        console_puts(" req_accmode=");
        dbg_u32((uint32_t)(flags & O_ACCMODE));
        console_puts(" got_accmode=");
        dbg_u32(e ? (uint32_t)(e->flags & O_ACCMODE) : 99u);
        console_puts(" pid=");
        dbg_u32(task_current() ? task_current()->id : 0);
        console_putchar('\n');
    }
    return opened;
}

/** 目录的 st_nlink = 2 + 子目录数（Linux 语义）。
 *
 * 为什么必须真算：Chromium 在 zygote 里用 `fstatat(fd, "self/task/")` 的
 * st_nlink **数线程** —— 全是 1 的话它认为"这个进程 0 个线程"，直接
 * IMMEDIATE_CRASH（0xBB27BEE）。以前这里一律 st_nlink = 1，等于把
 * 每一个 /proc 目录统计都变成地雷。
 *
 * 上界 64：伪文件系统的 readdir 可能按需无限生成名字，数到就停，
 * 结果只用于 nlink，多算少算不影响正确性判断的粒度。
 *
 * @param node 目标节点（可为 NULL）
 * @return 目录返回 2 + 子目录数；非目录/空指针返回 1
 */
static uint32_t vfs_dir_nlink(vfs_node_t *node, const char *path) {
    if (!node || node->type != VFS_NODE_DIR) return 1;
    bool has_node_readdir = (node->ops && node->ops->readdir);
    if (!has_node_readdir && (!path || path[0] != '/')) return 2;
    uint32_t subdirs = 0;
    char name[VFS_MAX_NAME];
    for (uint32_t i = 0; i < 64; i++) {
        uint32_t type = 0;
        name[0] = '\0';
        int rc = has_node_readdir
            ? node->ops->readdir(node, i, name, &type)
            : vfs_readdir_at(path, i, name, &type);
        if (rc < 0 || !name[0]) break;
        if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
        if (type == VFS_NODE_DIR) subdirs++;
    }
    return 2 + subdirs;
}

int fstat(int fd, struct stat *st) {
    if (!st) return set_errno(EFAULT);
    memset(st, 0, sizeof(*st));

    if (fd >= STDIN_FILENO && fd <= STDERR_FILENO) {
        st->st_dev = 2;
        st->st_ino = (ino_t)(fd + 1);
        st->st_mode = S_IFCHR | S_IRUSR | S_IWUSR | S_IRGRP | S_IWGRP | S_IROTH | S_IWOTH;
        st->st_nlink = 1;
        return 0;
    }

    fd_entry_t *ent = fd_get(fd);
    if (!ent) return set_errno(EBADF);
    st->st_dev = 1;
    st->st_rdev = (dev_t)ent->node->rdev;
    st->st_ino = (ino_t)(((uintptr_t)ent->node >> 4) | 1U);
    st->st_mode = ent->node->mode;
    st->st_uid = ent->node->uid;
    st->st_gid = ent->node->gid;
    const char *dir_path = ent->path[0] ? ent->path : ent->node->name;
    st->st_nlink = vfs_dir_nlink(ent->node, dir_path);
    st->st_size = (off_t)ent->node->size;
    return 0;
}

int stat(const char *path, struct stat *st) {
    if (!st) return set_errno(EFAULT);
    char full[256];
    if (resolve_user_path(path, full) < 0) return -1;
    vfs_node_t *node = vfs_lookup(full);
    if (!node) return set_errno(ENOENT);

    memset(st, 0, sizeof(*st));
    st->st_dev = 1;
    st->st_rdev = (dev_t)node->rdev;
    st->st_ino = (ino_t)(((uintptr_t)node >> 4) | 1U);
    st->st_mode = node->mode;
    st->st_uid = node->uid;
    st->st_gid = node->gid;
    st->st_nlink = vfs_dir_nlink(node, full);
    st->st_size = (off_t)node->size;
    return 0;
}

int lstat(const char *path, struct stat *st) {
    if (!st) return set_errno(EFAULT);
    char full[256];
    if (resolve_user_path(path, full) < 0) return -1;
    vfs_node_t *node = vfs_lookup_nofollow(full);
    if (!node) return set_errno(ENOENT);

    memset(st, 0, sizeof(*st));
    st->st_dev = 1;
    st->st_rdev = (dev_t)node->rdev;
    st->st_ino = (ino_t)(((uintptr_t)node >> 4) | 1U);
    st->st_mode = node->mode;
    st->st_uid = node->uid;
    st->st_gid = node->gid;
    st->st_nlink = vfs_dir_nlink(node, full);
    st->st_size = (off_t)node->size;
    return 0;
}

int unlink(const char *path) {
    char full[256];
    if (resolve_user_path(path, full) < 0) return -1;
    vfs_node_t *node = vfs_lookup_nofollow(full);
    if (!node) return set_errno(ENOENT);
    if (node->type == VFS_NODE_DIR) return set_errno(EISDIR);
    if (vfs_path_access(full, 0, 1, 0, 0) < 0) return -1;

    /* Linux 的 unlink 语义：文件从目录项移除，但**已经打开它的 fd 继续
     * 有效**，直到最后一个 close 才真正释放内容。Chromium 的共享内存
     * （以及 POSIX shm_open 的整个标准用法）就是
     *   创建 → 打开 → unlink → 继续用 fd 读写
     * 这里原来"只要有 fd 打开就 EBUSY"，于是共享内存初始化必然失败，
     * 日志里刷满 "unlink: Device or resource busy (16)"，上层还会报
     * "Corruption detected in shared-memory segment"。
     *
     * 但也不能直接放行：vfs_unlink 会调 ops->unlink 释放 node，而已打开的
     * fd 手里握的是同一个 node 指针，删了就成了野指针（实测直接 SIGILL）。
     * HBOS 的 vfs_node 没有引用计数，做不了真正的延迟释放，所以这里取
     * "有 fd 就只做逻辑删除"：对调用方返回成功（它要的语义就是
     * "这个名字不再可见"），但不释放 node，让已打开的 fd 继续安全可用。
     * 代价是磁盘上的文件要等 fd 全关后由后续的 unlink 才真正删除 ——
     * 对共享内存这种一次性临时文件来说是可以接受的。 */
    fd_entry_t *fds = fd_table();
    int still_open = 0;
    if (fds) {
        for (int fd = 3; fd < POSIX_MAX_FDS; fd++) {
            if (fds[fd].used && fds[fd].node == node) { still_open = 1; break; }
        }
    }
    if (still_open) return 0;   /* 逻辑删除：fd 仍持有内容 */

    if (vfs_unlink(full) < 0) return set_errno(ENOENT);
    return 0;
}

int access(const char *path, int mode) {
    if (mode & ~(F_OK | R_OK | W_OK | X_OK)) return set_errno(EINVAL);
    char full[256];
    if (resolve_user_path(path, full) < 0) return -1;
    if (mode == F_OK) {
        if (!vfs_lookup(full)) return set_errno(ENOENT);
        return 0;
    }
    if (vfs_path_access(full, !!(mode & R_OK), !!(mode & W_OK),
                        !!(mode & X_OK), 1) < 0)
        return -1;
    return 0;
}

int ftruncate(int fd, off_t length) {
    fd_entry_t *ent = fd_get(fd);
    if (!ent) return set_errno(EBADF);
    if (length < 0) return set_errno(EINVAL);
    /* Linux 对只读 fd 的 ftruncate 返回 EINVAL（不是 EBADF）。sqlite 打开
     * 只读连接时确实会试探一次，errno 语义对不上会让它误判为 IO 错误。 */
    if ((ent->flags & O_ACCMODE) == O_RDONLY) return set_errno(EINVAL);
    if (!ent->node || ent->node->type == VFS_NODE_DIR) return set_errno(EINVAL);
    if ((off_t)(uint32_t)length != length) return set_errno(EFBIG);
    if (vfs_truncate(ent->node, (uint32_t)length) < 0) return set_errno(EIO);
    if (ent->offset > ent->node->size) ent->offset = ent->node->size;
    return 0;
}

char *getcwd(char *buf, size_t size) {
    size_t len;
    if (!buf || size == 0) {
        set_errno(EFAULT);
        return NULL;
    }
    len = strlen(g_posix_cwd);
    if (len + 1 > size) {
        set_errno(ERANGE);
        return NULL;
    }
    strcpy(buf, g_posix_cwd);
    return buf;
}

int chdir(const char *path) {
    char full[256];
    if (resolve_user_path(path, full) < 0) return -1;
    vfs_node_t *node = vfs_lookup(full);
    if (!node) return set_errno(ENOENT);
    if (node->type != VFS_NODE_DIR) return set_errno(ENOTDIR);
    strcpy(g_posix_cwd, full);
    return 0;
}

int mkdir(const char *path, mode_t mode) {
    char full[256];
    if (resolve_user_path(path, full) < 0) return -1;
    if (vfs_lookup_nofollow(full)) return set_errno(EEXIST);
    int mk = vfs_mkdir(full);
    if (mk < 0) return set_errno(-mk ? -mk : ENOSPC);
    vfs_node_t *node = vfs_lookup(full);
    if (node) {
        task_t *cur = task_current();
        node->uid = cur ? cur->uid : 0;
        node->gid = cur ? cur->gid : 0;
        node->mode = S_IFDIR | (mode & 07777);
    }
    return 0;
}

int rmdir(const char *path) {
    char full[256];
    if (resolve_user_path(path, full) < 0) return -1;
    vfs_node_t *node = vfs_lookup_nofollow(full);
    if (!node) return set_errno(ENOENT);
    if (node->type != VFS_NODE_DIR) return set_errno(ENOTDIR);
    if (vfs_path_access(full, 0, 1, 0, 0) < 0) return -1;
    int rm = vfs_rmdir(full);
    if (rm < 0) return set_errno(-rm ? -rm : ENOTEMPTY);
    return 0;
}

int posix_rename(const char *old_path, const char *new_path,
                 unsigned int flags) {
    if (flags & ~1U) return set_errno(EOPNOTSUPP);
    char old_full[256];
    char new_full[256];
    if (resolve_user_path(old_path, old_full) < 0 ||
        resolve_user_path(new_path, new_full) < 0)
        return -1;
    vfs_node_t *source = vfs_lookup_nofollow(old_full);
    if (!source) return set_errno(ENOENT);
    if (strcmp(old_full, new_full) == 0) return 0;
    int is_directory = source->type == VFS_NODE_DIR;
    if (is_directory && path_in_tree(new_full, old_full))
        return set_errno(EINVAL);
    int parent_error = rename_parent_status(new_full);
    if (parent_error) return set_errno(parent_error);
    /* ext2 现已支持目录 rename；tmpfs 的条目不在平铺文件表里，
     * 原来那条 fs_find_file 检查会把 /tmp 下的目录改名误判成 EBUSY。 */

    vfs_node_t *target = vfs_lookup_nofollow(new_full);
    if (target) {
        if (flags & 1U) return set_errno(EEXIST);
        if ((target->type == VFS_NODE_DIR) != is_directory)
            return set_errno(target->type == VFS_NODE_DIR ? EISDIR : ENOTDIR);
        if (node_is_open(target)) return set_errno(EBUSY);
        if (is_directory) {
            char child[VFS_MAX_NAME];
            uint32_t child_type;
            if (vfs_readdir_at(new_full, 0, child, &child_type) == 0)
                return set_errno(ENOTEMPTY);
        }
    }
    int rn = vfs_rename(old_full, new_full, target != NULL);
    if (rn < 0) return set_errno(-rn ? -rn : EIO);
    if (is_directory) rewrite_cwd_after_rename(old_full, new_full);
    return 0;
}

int rename(const char *old_path, const char *new_path) {
    return posix_rename(old_path, new_path, 0);
}

int symlink(const char *target, const char *linkpath) {
    if (!target || !linkpath) return set_errno(EFAULT);
    if (!target[0]) return set_errno(ENOENT);
    char full[256];
    if (resolve_user_path(linkpath, full) < 0) return -1;
    if (vfs_lookup_nofollow(full)) return set_errno(EEXIST);
    int parent_error = rename_parent_status(full);
    if (parent_error) return set_errno(parent_error);
    if (strcmp(fs_backend_name(), "fat32") == 0)
        return set_errno(EOPNOTSUPP);
    vfs_node_t *link = vfs_symlink(full, target);
    if (!link) return set_errno(ENOSPC);
    task_t *cur = task_current();
    link->uid = cur ? cur->uid : 0;
    link->gid = cur ? cur->gid : 0;
    link->mode = S_IFLNK | 0777;
    return 0;
}

int chmod(const char *path, mode_t mode) {
    char full[256];
    if (resolve_user_path(path, full) < 0) return -1;
    vfs_node_t *node = vfs_lookup(full);
    if (!node) return set_errno(ENOENT);
    task_t *cur = task_current();
    if (!cur) return set_errno(EPERM);
    if (cur->euid != 0 && cur->euid != node->uid)
        return set_errno(EPERM);
    node->mode = (node->mode & S_IFMT) | (mode & 07777);
    return 0;
}

int chown(const char *path, uid_t uid, gid_t gid) {
    char full[256];
    if (resolve_user_path(path, full) < 0) return -1;
    vfs_node_t *node = vfs_lookup(full);
    if (!node) return set_errno(ENOENT);
    task_t *cur = task_current();
    if (!cur || cur->euid != 0) return set_errno(EPERM);
    if (uid != (uid_t)-1) node->uid = uid;
    if (gid != (gid_t)-1) node->gid = gid;
    return 0;
}

ssize_t readlink(const char *path, char *buf, size_t bufsiz) {
    if (!path || !buf) return set_errno(EFAULT);
    if (!bufsiz) return set_errno(EINVAL);
    char full[256];
    if (resolve_user_path(path, full) < 0) return -1;
    if (strncmp(full, "/proc/", 6) != 0) {
        vfs_node_t *node = vfs_lookup_nofollow(full);
        if (!node) return set_errno(ENOENT);
        if (node->type != VFS_NODE_SYMLINK) return set_errno(EINVAL);
        if (!node->ops || !node->ops->read) return set_errno(EINVAL);
        int got = vfs_read(node, 0, buf, (uint32_t)bufsiz);
        if (got < 0) return set_errno(EIO);
        return (ssize_t)got;
    }

    const char *cursor = full + 6;
    const task_t *task = NULL;
    if (strncmp(cursor, "self/", 5) == 0) {
        task = task_current();
        cursor += 5;
    } else {
        uint32_t pid = 0;
        while (*cursor >= '0' && *cursor <= '9') {
            pid = pid * 10U + (uint32_t)(*cursor - '0');
            cursor++;
        }
        if (!pid || *cursor != '/') return set_errno(EINVAL);
        task = task_get_by_id(pid);
        cursor++;
    }
    if (!task || task->state == TASK_TERMINATED) return set_errno(ENOENT);

    char target[256];
    target[0] = '\0';
    if (strcmp(cursor, "exe") == 0) {
        /* 有真实路径就用真实路径；否则退回 "/<任务名>"（旧行为）。 */
        size_t n = 0;
        while (n + 1 < sizeof(task->exe_path) && task->exe_path[n])
            n++;
        if (n > 1 && task->exe_path[0] == '/') {
            if (n >= sizeof(target)) n = sizeof(target) - 1;
            memcpy(target, task->exe_path, n);
            target[n] = '\0';
        } else {
            target[0] = '/';
            strncpy(target + 1, task->name, sizeof(target) - 2);
            target[sizeof(target) - 1] = '\0';
        }
    } else if (strncmp(cursor, "fd/", 3) == 0) {
        cursor += 3;
        int fd = 0;
        if (*cursor < '0' || *cursor > '9') return set_errno(ENOENT);
        while (*cursor >= '0' && *cursor <= '9') {
            fd = fd * 10 + (*cursor - '0');
            cursor++;
        }
        if (*cursor || fd < 0 || fd >= POSIX_MAX_FDS || !task->fd_table)
            return set_errno(ENOENT);
        if (fd <= STDERR_FILENO && !task->fd_table->entries[fd].used) {
            strcpy(target, "/dev/console");
            size_t length = strlen(target);
            if (length > bufsiz) length = bufsiz;
            memcpy(buf, target, length);
            return (ssize_t)length;
        }
        if (!task->fd_table->entries[fd].used) return set_errno(ENOENT);
        const fd_entry_t *entry = &task->fd_table->entries[fd];
        if (entry->path[0]) {
            strncpy(target, entry->path, sizeof(target) - 1);
            target[sizeof(target) - 1] = '\0';
        } else if (fd <= STDERR_FILENO) {
            strcpy(target, "/dev/console");
        } else if (entry->type == FD_SOCKET || entry->type == FD_UNIX) {
            strcpy(target, "socket:[hbos]");
        } else if (entry->type == FD_PIPE) {
            strcpy(target, "pipe:[hbos]");
        } else if (entry->type == FD_MEMFD) {
            strcpy(target, "/memfd:hbos");
        } else if (entry->type == FD_INOTIFY) {
            strcpy(target, "anon_inode:inotify");
        } else {
            strcpy(target, "/unknown");
        }
    } else {
        return set_errno(EINVAL);
    }

    size_t length = strlen(target);
    if (length > bufsiz) length = bufsiz;
    memcpy(buf, target, length);
    return (ssize_t)length;
}

pid_t getpid(void) {
    return (pid_t)task_get_process_id();
}

pid_t getppid(void) {
    return 0;
}

int pipe(int pipefd[2]) {
    if (!pipefd) return set_errno(EFAULT);
    fd_entry_t *fds = fd_table();
    if (!fds) return set_errno(EBADF);

    int r_fd = -1, w_fd = -1;
    for (int i = 3; i < POSIX_MAX_FDS; i++) {
        if (!__atomic_test_and_set(&fds[i].used, __ATOMIC_ACQUIRE)) { r_fd = i; break; }
    }
    if (r_fd < 0) return set_errno(EMFILE);
    for (int i = r_fd + 1; i < POSIX_MAX_FDS; i++) {
        if (!__atomic_test_and_set(&fds[i].used, __ATOMIC_ACQUIRE)) { w_fd = i; break; }
    }
    if (w_fd < 0) { __atomic_clear(&fds[r_fd].used, __ATOMIC_RELEASE); return set_errno(EMFILE); }

    pipe_t *p = (pipe_t *)kmalloc(sizeof(pipe_t));
    if (!p) { __atomic_clear(&fds[r_fd].used, __ATOMIC_RELEASE); __atomic_clear(&fds[w_fd].used, __ATOMIC_RELEASE); return set_errno(ENOMEM); }
    memset(p, 0, sizeof(pipe_t));
    p->ref_count = 2;
    p->write_refs = 1;

    fds[r_fd].used = true;
    fds[r_fd].type = FD_PIPE;
    fds[r_fd].node = NULL;
    fds[r_fd].offset = 0;
    fds[r_fd].flags = O_RDONLY;
    fds[r_fd].pipe = p;

    fds[w_fd].used = true;
    fds[w_fd].type = FD_PIPE;
    fds[w_fd].node = NULL;
    fds[w_fd].offset = 0;
    fds[w_fd].flags = O_WRONLY;
    fds[w_fd].pipe = p;

    pipefd[0] = r_fd;
    pipefd[1] = w_fd;
    return 0;
}

#define POSIX_BRK_SIZE (64 * 1024)
static uint8_t brk_pool[POSIX_BRK_SIZE] __attribute__((aligned(16)));
static uintptr_t brk_cur;

void *sbrk(intptr_t increment) {
    if (brk_cur == 0) brk_cur = (uintptr_t)brk_pool;
    uintptr_t base = (uintptr_t)brk_pool;
    uintptr_t end = base + POSIX_BRK_SIZE;
    uintptr_t old = brk_cur;

    if (increment < 0 && (uintptr_t)(-increment) > old - base) {
        errno = ENOMEM;
        return (void *)-1;
    }
    if (increment > 0 && (uintptr_t)increment > end - old) {
        errno = ENOMEM;
        return (void *)-1;
    }

    brk_cur = old + increment;
    return (void *)old;
}

void *_sbrk(intptr_t increment) {
    return sbrk(increment);
}

static inline uint64_t rdtsc(void) {
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

int usleep(useconds_t usec) {
    if (usec == 0) return 0;
    uint32_t ms = (uint32_t)(usec / 1000U);
    if (ms > 0) {
        uint64_t ticks = pit_ticks_from_ms(ms);
        if (ticks > 0) task_sleep_ticks(ticks);
        usec %= 1000U;
    }
    if (usec > 0) {
        extern uint64_t linux_get_tsc_hz(void);
        uint64_t hz = linux_get_tsc_hz();
        if (!hz) hz = 2000000000ULL;
        uint64_t spin = (hz / 1000000ULL) * (uint64_t)usec;
        uint64_t start = rdtsc();
        while (rdtsc() - start < spin) {
            if (usec >= 500U) task_yield();
        }
    }
    return 0;
}

unsigned int sleep(unsigned int seconds) {
    if (seconds == 0) return 0;
    uint64_t remaining_ms = (uint64_t)seconds * 1000ULL;
    while (remaining_ms > 0) {
        uint32_t chunk_ms = remaining_ms > 60000ULL ? 60000U : (uint32_t)remaining_ms;
        uint64_t ticks = pit_ticks_from_ms(chunk_ms);
        task_sleep_ticks(ticks ? ticks : 1);
        remaining_ms -= chunk_ms;
    }
    return 0;
}

void _exit(int status) {
    (void)status;
    task_exit();
    while (1) __asm__ volatile("hlt");
}

void exit(int status) {
    _exit(status);
}

// ============================================================
// Multi-user identity
// ============================================================

uid_t getuid(void) {
    task_t *cur = task_current();
    return cur ? cur->uid : 0;
}

uid_t geteuid(void) {
    task_t *cur = task_current();
    return cur ? cur->euid : 0;
}

gid_t getgid(void) {
    task_t *cur = task_current();
    return cur ? cur->gid : 0;
}

gid_t getegid(void) {
    task_t *cur = task_current();
    return cur ? cur->egid : 0;
}

int setuid(uid_t uid) {
    task_t *cur = task_current();
    if (!cur) return set_errno(EPERM);
    if (cur->euid != 0 && uid != cur->uid)
        return set_errno(EPERM);
    cur->uid = uid;
    cur->euid = uid;
    return 0;
}

int setgid(gid_t gid) {
    task_t *cur = task_current();
    if (!cur) return set_errno(EPERM);
    if (cur->euid != 0 && gid != cur->gid)
        return set_errno(EPERM);
    cur->gid = gid;
    cur->egid = gid;
    return 0;
}

int getgroups(int size, gid_t list[]) {
    task_t *cur = task_current();
    if (!cur) return set_errno(EPERM);
    if (size == 0) return (int)cur->group_count;
    if (!list) return set_errno(EFAULT);
    if (size < (int)cur->group_count) return set_errno(EINVAL);
    for (uint32_t i = 0; i < cur->group_count; i++)
        list[i] = cur->groups[i];
    return (int)cur->group_count;
}

int setgroups(int size, const gid_t list[]) {
    task_t *cur = task_current();
    if (!cur) return set_errno(EPERM);
    if (cur->euid != 0) return set_errno(EPERM);
    if (size < 0) return set_errno(EINVAL);
    if (size > TASK_NGROUPS_MAX) return set_errno(EINVAL);
    if (size > 0 && !list) return set_errno(EFAULT);
    for (int i = 0; i < size; i++)
        cur->groups[i] = list[i];
    cur->group_count = (uint32_t)size;
    return 0;
}

pid_t getpgid(pid_t pid) {
    if (pid == 0) return (pid_t)task_get_id();
    const task_t *task = task_get_by_id((uint32_t)pid);
    if (!task || task->state == TASK_TERMINATED) {
        set_errno(ESRCH);
        return -1;
    }
    return (pid_t)task->thread_group_id;
}

void *malloc(size_t size) {
    return kmalloc(size);
}

void *calloc(size_t nmemb, size_t size) {
    return kcalloc(nmemb, size);
}

void *realloc(void *ptr, size_t size) {
    return krealloc(ptr, size);
}

void free(void *ptr) {
    kfree(ptr);
}

int atoi(const char *nptr) {
    return (int)strtol(nptr, NULL, 10);
}

long strtol(const char *nptr, char **endptr, int base) {
    const char *s = nptr;
    long sign = 1;
    long value = 0;

    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
    if (*s == '-') {
        sign = -1;
        s++;
    } else if (*s == '+') {
        s++;
    }

    if ((base == 0 || base == 16) && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        base = 16;
        s += 2;
    } else if (base == 0 && s[0] == '0') {
        base = 8;
        s++;
    } else if (base == 0) {
        base = 10;
    }

    while (*s) {
        int digit;
        if (*s >= '0' && *s <= '9') digit = *s - '0';
        else if (*s >= 'a' && *s <= 'z') digit = *s - 'a' + 10;
        else if (*s >= 'A' && *s <= 'Z') digit = *s - 'A' + 10;
        else break;
        if (digit >= base) break;
        value = value * base + digit;
        s++;
    }

    if (endptr) *endptr = (char *)s;
    return value * sign;
}
