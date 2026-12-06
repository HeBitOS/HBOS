    /**
 * @file    syscall.h
 * @brief   系统调用号表与内核侧分发
 *
 * @layer   user
 * @owner   src/user/libc/
 * @stable  internal
 *
 * 依赖    见文件正文 #include；本文件刻意不引入更高层的头
 * 被依赖  见 docs/agents/ 对应子系统地图
 *
 * 索引头文件
 *   类型  hbos_web_fetch_request_t  结构体 / 类型别名
 *         stat                      取路径元数据
 *         ssize_t                   有符号大小
 *         off_t                     文件偏移
 *         pid_t                     进程号
 *         mode_t                    文件模式位
 *         uid_t                     用户号
 *         gid_t                     组号
 *         useconds_t                微秒数
 *         clock_t                   时钟计数
 *         dev_t                     设备号
 *         ino_t                     inode 号
 *         nlink_t                   硬链接数
 *   宏    HBOS_WEB_FETCH_VERSION  HBOSWEBFETCH版本
 *         HBOS_WEB_FETCH_HTTPS    常量 / 特性宏
 *         STDIN_FILENO            常量 / 特性宏
 *         STDOUT_FILENO           常量 / 特性宏
 *         STDERR_FILENO           常量 / 特性宏
 *         O_RDONLY                常量 / 特性宏
 *         O_WRONLY                常量 / 特性宏
 *         O_RDWR                  常量 / 特性宏
 *         O_ACCMODE               常量 / 特性宏
 *         O_CREAT                 常量 / 特性宏
 *         O_EXCL                  常量 / 特性宏
 *         O_TRUNC                 常量 / 特性宏
 *         O_APPEND                常量 / 特性宏
 *         O_NONBLOCK              常量 / 特性宏
 *         O_DIRECTORY             常量 / 特性宏
 *         O_NOFOLLOW              常量 / 特性宏
 *         O_CLOEXEC               常量 / 特性宏
 *         SEEK_SET                SEEK设置
 *         SEEK_CUR                常量 / 特性宏
 *         SEEK_END                常量 / 特性宏
 *   函数  __syscall6  （待补）
 *         __syscall3  （待补）
 *         __syscall1  （待补）
 */
#ifndef HBOS_USER_LIBC_SYSCALL_H
#define HBOS_USER_LIBC_SYSCALL_H

#include <stdint.h>
#include <stddef.h>

#define HBOS_WEB_FETCH_VERSION 1U
#define HBOS_WEB_FETCH_HTTPS   0x01U

typedef struct {
    uint32_t version;
    uint32_t flags;
    const char *host;
    const char *path;
    char *output;
    uint32_t output_capacity;
    uint16_t port;
    uint16_t reserved;
} hbos_web_fetch_request_t;

typedef long ssize_t;
typedef long off_t;
typedef int pid_t;
typedef unsigned int mode_t;
typedef unsigned int uid_t;
typedef unsigned int gid_t;
typedef unsigned int useconds_t;
typedef long clock_t;
typedef unsigned long dev_t;
typedef unsigned long ino_t;
/* Must be 4 bytes to match the kernel's struct stat (src/sys/types.h) --
 * this used to be "unsigned long" (8 bytes), which shifted every field
 * after st_nlink (uid/gid/rdev/size/atime/mtime/ctime) by 4 bytes between
 * what the kernel's stat()/fstat() write and what user-mode code reads,
 * so e.g. st_size always read back as 0 (actually reading half of the
 * kernel's always-zero st_atime instead). Found via `ls -l` reporting
 * every file as size 0 despite `cat`/the shell's own stat command (a
 * direct in-kernel call, unaffected by this cross-boundary layout bug)
 * showing the correct size. */
typedef unsigned int nlink_t;

struct stat {
    dev_t st_dev;
    ino_t st_ino;
    mode_t st_mode;
    nlink_t st_nlink;
    uid_t st_uid;
    gid_t st_gid;
    dev_t st_rdev;
    off_t st_size;
    long st_atime;
    long st_mtime;
    long st_ctime;
};

#define STDIN_FILENO  0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2

#define O_RDONLY  0
#define O_WRONLY  1
#define O_RDWR    2
#define O_ACCMODE  3
#define O_CREAT   0100
#define O_EXCL    0200
#define O_TRUNC   01000
#define O_APPEND  02000
#define O_NONBLOCK 04000
#define O_DIRECTORY 0200000
#define O_NOFOLLOW  0400000
#define O_CLOEXEC  02000000

#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2

enum {
    HBOS_SYS_READ = 0,
    HBOS_SYS_WRITE,
    HBOS_SYS_OPEN,
    HBOS_SYS_CLOSE,
    HBOS_SYS_LSEEK,
    HBOS_SYS_FSTAT,
    HBOS_SYS_STAT,
    HBOS_SYS_UNLINK,
    HBOS_SYS_ISATTY,
    HBOS_SYS_GETPID,
    HBOS_SYS_SBRK,
    HBOS_SYS_EXIT,
    HBOS_SYS_GETPPID,
    HBOS_SYS_SLEEP,
    HBOS_SYS_USLEEP,
    HBOS_SYS_UNAME,
    HBOS_SYS_GETTOD,
    HBOS_SYS_ACCESS,
    HBOS_SYS_FTRUNCATE,
    HBOS_SYS_MKDIR,
    HBOS_SYS_RMDIR,
    HBOS_SYS_GETCWD,
    HBOS_SYS_CHDIR,
    HBOS_SYS_DUP,
    HBOS_SYS_GETEUID,
    HBOS_SYS_GETEGID,
    HBOS_SYS_GETTID,
    HBOS_SYS_DUP2,
    HBOS_SYS_PIPE,
    HBOS_SYS_FCNTL,
    HBOS_SYS_IOCTL,
    HBOS_SYS_READLINK,
    HBOS_SYS_FORK,
    HBOS_SYS_EXECVE,
    HBOS_SYS_WAITPID,
    HBOS_SYS_KILL,
    HBOS_SYS_GETUID,
    HBOS_SYS_GETGID,
    HBOS_SYS_SETUID,
    HBOS_SYS_SIGNAL,
    HBOS_SYS_SIGACTION,
    HBOS_SYS_SIGPROCMASK,
    HBOS_SYS_PAUSE,
    HBOS_SYS_MMAP,
    HBOS_SYS_MUNMAP,
    HBOS_SYS_MPROTECT,
    HBOS_SYS_BRK,
    HBOS_SYS_SETGID,
    HBOS_SYS_SYMLINK,
    HBOS_SYS_CHMOD,
    HBOS_SYS_CHOWN,
    HBOS_SYS_GETGROUPS,
    HBOS_SYS_SETGROUPS,
    HBOS_SYS_GETPGID,
    HBOS_SYS_NANOSLEEP,
    HBOS_SYS_CLOCK_GETTIME,
    HBOS_SYS_TIMES,
    HBOS_SYS_SOCKET,
    HBOS_SYS_BIND,
    HBOS_SYS_LISTEN,
    HBOS_SYS_ACCEPT,
    HBOS_SYS_CONNECT,
    HBOS_SYS_SEND,
    HBOS_SYS_RECV,
    HBOS_SYS_REBOOT,
    HBOS_SYS_SYNC,
    HBOS_SYS_MOUNT,
    HBOS_SYS_UMOUNT,
    HBOS_SYS_SELECT,
    HBOS_SYS_GETDENTS,
    HBOS_SYS_OPENDIR,
    HBOS_SYS_READDIR,
    HBOS_SYS_CLOSEDIR,
    HBOS_SYS_SHMGET,
    HBOS_SYS_SHMAT,
    HBOS_SYS_SHMDT,
    HBOS_SYS_SHMCTL,
    HBOS_SYS_GUI_INFO,
    HBOS_SYS_GUI_CLEAR,
    HBOS_SYS_GUI_RECT,
    HBOS_SYS_GUI_TEXT,
    HBOS_SYS_GUI_PRESENT,
    HBOS_SYS_GUI_POLLKEY,
    HBOS_SYS_GUI_POLLMOUSE,
    HBOS_SYS_WIN_OPEN,
    HBOS_SYS_WIN_INFO,
    HBOS_SYS_WIN_CLEAR,
    HBOS_SYS_WIN_FILL,
    HBOS_SYS_WIN_TEXT,
    HBOS_SYS_WIN_PRESENT,
    HBOS_SYS_WIN_POLL,
    HBOS_SYS_WIN_CLOSE,
    HBOS_SYS_DLOPEN,
    HBOS_SYS_DLSYM,
    HBOS_SYS_DLCLOSE,
    HBOS_SYS_HAX_EXISTS,
    HBOS_SYS_WIN2,
    HBOS_SYS_WIN_BLIT,
    HBOS_SYS_HTTPS_GET,
    HBOS_SYS_HTTPS_GET_V2,
    HBOS_SYS_POLL,
    HBOS_SYS_PPOLL,
    HBOS_SYS_PSELECT6,
    HBOS_SYS_PIPE2,
    HBOS_SYS_EVENTFD2,
    HBOS_SYS_EPOLL_CREATE1,
    HBOS_SYS_EPOLL_CTL,
    HBOS_SYS_EPOLL_WAIT,
    HBOS_SYS_SCHED_YIELD,
    HBOS_SYS_GETRANDOM,
    HBOS_SYS_FUTEX,
    HBOS_SYS_ARCH_PRCTL,
    HBOS_SYS_CLONE_THREAD,
    HBOS_SYS_SET_TID_ADDRESS,
    HBOS_SYS_SOCKETPAIR,
    HBOS_SYS_GETSOCKOPT,
    HBOS_SYS_SETSOCKOPT,
    HBOS_SYS_SHUTDOWN,
    HBOS_SYS_MEMFD_CREATE,
    HBOS_SYS_SENDMSG,
    HBOS_SYS_RECVMSG,
    HBOS_SYS_SET_ROBUST_LIST,
    HBOS_SYS_GET_ROBUST_LIST,
    HBOS_SYS_DLINIT_NEXT,
    HBOS_SYS_DLFINI_NEXT,
    HBOS_SYS_DLTLS_GET,
    HBOS_SYS_DLIFUNC_NEXT,
    HBOS_SYS_DLIFUNC_APPLY,
    HBOS_SYS_RENAME,
    HBOS_SYS_GETSOCKNAME,
    HBOS_SYS_GETPEERNAME,
    HBOS_SYS_WEB_FETCH,
    HBOS_SYS_DNS_RESOLVE,
    HBOS_SYS_TIMERFD_CREATE,
    HBOS_SYS_TIMERFD_SETTIME,
    HBOS_SYS_TIMERFD_GETTIME,
    HBOS_SYS_STATFS,
    HBOS_SYS_FSTATFS,
    HBOS_SYS_SCHED_GETAFFINITY,
    HBOS_SYS_SIGNALFD,
    HBOS_SYS_MREMAP,
};

long __syscall6(long nr, long a0, long a1, long a2, long a3, long a4, long a5);
long __syscall3(long nr, long a0, long a1, long a2);
long __syscall1(long nr, long a0);

#endif
