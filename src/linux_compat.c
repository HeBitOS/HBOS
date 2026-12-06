/**
 * @file linux_compat.c
 * @brief Small Linux event, local IPC and shared-buffer compatibility layer.
 *
 * eventfd/epoll state lives in bounded static tables.  epoll_wait and poll
 * inspect the native HBOS descriptor table directly and yield only when no
 * descriptor is ready.  The hot path is therefore a linear scan over at most
 * POSIX_MAX_FDS (currently 128), without messages, copies, or a helper process.
 */

 /** 
  * 一个linux ABI的兼容层，负责转译程序，把linux程序的请求翻译成 HBOS 的进程、FD、网络、内存、任务和 IPC 操作。
  */

#include "linux_compat.h"

#include "core/heap.h"
#include "core/pmm.h"
#include "core/task.h"
#include "core/vmm.h"
#include "errno.h"
#include "fcntl.h"
#include "fd.h"
#include "graphics/graphics.h"   /* console_puts/console_putchar：IPC 诊断日志 */
#include "smp.h"
#include "net.h"
#include "net/accept_queue.h"
#include "sys/stat.h"
#include "string.h"
#include "unistd.h"

#define LINUX_EVENT_SLOTS 512 //最多同时管理多少个 eventfd 对象
#define LINUX_POLLRDHUP 0x2000U
/* 系统级槽位上限。这些表是**全局**的（不是每进程），Chromium 多进程 +
 * 每线程一个 MessagePump 会同时开很多 epoll/timerfd；原值 8 太小，
 * 实测多进程截图时 message_pump_epoll.cc:143 直接
 * FATAL "Too many open files in system (23)"(ENFILE) 崩掉。 */
#define LINUX_EPOLL_SLOTS 192   //最多同时存在多少个 epoll 实例(每槽约 3KB)
#define LINUX_EPOLL_WATCHES 512  //一个 epoll 能管理多少个监听项

#define LINUX_GRND_NONBLOCK 0x0001  
#define LINUX_GRND_RANDOM   0x0002
//getrandom() 的选项

#define LINUX_FUTEX_WAIT 0 
#define LINUX_FUTEX_WAKE 1 
#define LINUX_FUTEX_REQUEUE 3
#define LINUX_FUTEX_CMP_REQUEUE 4
#define LINUX_FUTEX_WAKE_OP 5
#define LINUX_FUTEX_WAIT_BITSET 9 
#define LINUX_FUTEX_WAKE_BITSET 10 
#define LINUX_FUTEX_CLOCK_REALTIME 256 
#define LINUX_FUTEX_COMMAND_MASK 0x7f
//Linux futex 操作编号

#define LINUX_FUTEX_SLOTS MAX_TASKS
#define LINUX_FUTEX_BITSET_MATCH_ANY UINT32_MAX
//futex 相关槽位数量上限

#define LINUX_AF_UNIX 1
//Linux Unix Domain Socket 的地址族编号
#define LINUX_AF_NETLINK 16
#define LINUX_NETLINK_ROUTE 0


#define LINUX_SOCK_STREAM 1
#define LINUX_SOCK_SEQPACKET 5   /* 保序报文；HBOS 按字节流兼容处理 */
#define LINUX_SOCK_TYPE_MASK 0xf
#define LINUX_SOCK_NONBLOCK 0x800
#define LINUX_SOCK_CLOEXEC 0x80000
//socket 类型、非阻塞、CLOEXEC 等标志

#define LINUX_MSG_DONTWAIT 0x40
#define LINUX_MSG_NOSIGNAL 0x4000
/* MSG_NOSIGNAL 是 Linux 上**最常用**的 socket 标志之一：往已关闭的
 * socket 写时不要顺带发 SIGPIPE，改由返回值报告 EPIPE。Chromium/IPC
 * 层的每一条 send/sendmsg 都带着它。HBOS 本来就没有 SIGPIPE 的隐式
 * 触发路径（写失败直接返回 EPIPE），所以把这一位当成无害标志接受即可。
 * 以前这里用 `flags & ~LINUX_MSG_DONTWAIT` 做白名单，MSG_NOSIGNAL 一进来
 * 就返回 EOPNOTSUPP —— 表现是 zygote 启动消息根本发不出去，父进程随即
 * 报 "Cannot communicate with zygote"。 */
#define LINUX_MSG_IGNORED (LINUX_MSG_NOSIGNAL)
/* libwayland / Chromium 的 socket 收发还常用这些标志。它们对"字节流语义"
 * 没有影响，但以前不在白名单里就直接 -EOPNOTSUPP(95)，表现是
 * "Fatal Wayland communication error: Operation not supported"：
 * 客户端 connect + sendmsg 都成功，第一条 recvmsg(MSG_CMSG_CLOEXEC)
 * 就被判不支持，整个 wayland 初始化失败、浏览器直接退出。
 *
 * MSG_PEEK 有真实语义（不消费），单独实现。 */
#define LINUX_MSG_CMSG_CLOEXEC 0x40000000
#define LINUX_MSG_WAITALL      0x100
#define LINUX_MSG_PEEK         0x02
#define LINUX_MSG_TRUNC        0x20
#define LINUX_MSG_MORE         0x8000
#define LINUX_MSG_EOR          0x80
#define LINUX_MSG_IGNORABLE_FLAGS \
    (LINUX_MSG_DONTWAIT | LINUX_MSG_NOSIGNAL | LINUX_MSG_CMSG_CLOEXEC | \
     LINUX_MSG_WAITALL | LINUX_MSG_TRUNC | LINUX_MSG_MORE | LINUX_MSG_EOR)
/* 其它"语义上无副作用"的标志：DONTWAIT 必须识别（非阻塞），其余忽略。 */

/* 每个 socketpair 占 2 个 slot。Chromium 的进程模型同时开着：
 * browser↔GPU、browser↔renderer、browser↔zygote、zygote↔子进程、
 * crashpad handler，以及 Mojo 的各种内部通道 —— 16 个 slot（=8 对）不够用，
 * 耗尽后 socketpair 返回 ENFILE，子进程的 IPC 通道直接建不起来，现象是
 * "Terminating current process after 15 seconds with no connection"。
 * 每个 slot 约 4.5KB（主要是 receive[4096]），64 个约 276KB。 */
#define UNIX_SOCKET_SLOTS 512
#define UNIX_SOCKET_BUFFER 65536U
#define UNIX_SOCKET_BUFFER_MASK (UNIX_SOCKET_BUFFER - 1U)
#define UNIX_SOCKET_BUFFER_PAGES (UNIX_SOCKET_BUFFER / 4096U)
#define HBOS_SOCKET_BACKLOG HBOS_ACCEPT_QUEUE_CAPACITY
//HBOS 这套 Unix socket 实现自己的资源上限

#define UNIX_PATH_MAX 108
#define UNIX_RIGHTS_QUEUE 64
/* Chromium 的 IPC 会用 SCM_RIGHTS 一次传多个 fd（共享内存 + 管道）。
 * 上限 4 容易在传 fd 数组时被截断，放宽到 16。 */
#define UNIX_RIGHTS_MAX_FDS 64

#define LINUX_MEMFD_SLOTS 1024
#define LINUX_MEMFD_MAX_SIZE (64ULL * 1024ULL * 1024ULL)
#define LINUX_MFD_CLOEXEC 0x0001
#define LINUX_MFD_ALLOW_SEALING 0x0002
/* Linux 6.3 起新增的两个 flag，Chromium 100+ 会带 MFD_NOEXEC_SEAL 过来：
 *
 *   MFD_NOEXEC_SEAL 0x0008 —— 建出来的 memfd 不可 exec，且自动加 F_SEAL_EXEC
 *   MFD_EXEC        0x0010 —— 显式声明"允许 exec"（老行为的 opt-in）
 *
 * 不认识就返回 EINVAL 的话，Chromium 会退回 0x3 重试（它自己防了这一手），
 * 但错误码留在 errno 里污染后续判断，而且别家程序不一定有 fallback。
 * HBOS 的 memfd 只是匿名页，用户态拿到后本来就只当数据用，这里接受并
 * 忽略这两个 flag —— 真正的"不可 exec"约束没有强制（需要 mmap 的
 * PROT_EXEC 检查配合），属已知语义缺口，记在这里别当实现了。 */
#define LINUX_MFD_NOEXEC_SEAL 0x0008
#define LINUX_MFD_EXEC 0x0010
//Linux memfd_create() 兼容

#define LINUX_INOTIFY_SLOTS 32
#define LINUX_INOTIFY_WATCHES 256
#define LINUX_INOTIFY_EVENTS 32
#define LINUX_INOTIFY_NAME_MAX 256


#define LINUX_IN_NONBLOCK 0x00000800
#define LINUX_IN_CLOEXEC  0x00080000
#define LINUX_IN_ONLYDIR  0x01000000U
#define LINUX_IN_DONT_FOLLOW 0x02000000U
#define LINUX_IN_EXCL_UNLINK 0x04000000U
#define LINUX_IN_MASK_CREATE 0x10000000U
#define LINUX_IN_MASK_ADD 0x20000000U
#define LINUX_IN_ONESHOT 0x80000000U
#define LINUX_IN_ALL_EVENTS 0x00000fffU
#define LINUX_IN_MODIFIERS (LINUX_IN_ONLYDIR | LINUX_IN_DONT_FOLLOW | \
                            LINUX_IN_EXCL_UNLINK | LINUX_IN_MASK_CREATE | \
                            LINUX_IN_MASK_ADD | LINUX_IN_ONESHOT)

//Linux inotify 文件监控兼容
typedef struct {
    fd_entry_t *entries;
    uint8_t count;
} unix_rights_message_t;

typedef struct {
    int used;
    uint32_t refs;
    uint64_t value;
    uint32_t in_seq;
    uint32_t out_seq;
    int flags;
} event_slot_t;

typedef struct {
    int used;
    int fd;
    linux_epoll_event_t event;
    /* Ready mask and I/O sequence counters observed at the most recent
     * epoll_wait scan.  Used to detect new edges for EPOLLET watches;
     * any I/O activity (read/write/recv/send/accept/RX) advances in_seq or
     * out_seq so an edge that arrived after draining is never suppressed. */
    uint32_t last_mask;
    uint32_t last_in_seq;
    uint32_t last_out_seq;
    /* Set after an EPOLLONESHOT watch fired once; the watch stays
     * registered but dormant until EPOLL_CTL_MOD re-arms it. */
    int oneshot_done;
} epoll_watch_t;

typedef struct {
    int used;
    uint32_t refs;
    int watch_count;
    spinlock_t watch_lock;
    epoll_watch_t *watches;
} epoll_slot_t;

typedef struct {
    int used;
    int woken;
    uint32_t task_id;
    uint32_t bitset;
    uint32_t *address;
    uint64_t pml4;
} futex_waiter_t;

typedef struct {
    int used;
    uint32_t refs;
    uint32_t owner_pid;
    int type;
    int flags;
    int peer;
    int listening;
    int reuseport;
    int bind_any;
    int read_shutdown;
    int write_shutdown;
    int loopback;
    uint16_t local_port;
    uint16_t peer_port;
    uint8_t address[UNIX_PATH_MAX];
    uint16_t address_length;
    uint8_t *receive;
    uint32_t read_position;
    uint32_t write_position;
    uint32_t receive_count;
    hbos_accept_queue_t pending;
    unix_rights_message_t rights[UNIX_RIGHTS_QUEUE];
    uint8_t rights_read;
    uint8_t rights_write;
    uint8_t rights_count;
    uint32_t in_seq;
    uint32_t out_seq;
    spinlock_t buf_lock;
} unix_socket_slot_t;

typedef struct {
    int used;
    uint32_t refs;      /* 打开的 fd 数 */
    uint32_t map_refs;  /* mmap 映射数 */
    /* 名字表（shm_names[]）持有的引用数。
     *
     * 为什么要有它：/tmp 下的"普通文件"语义是 **close 之后内容仍在**，
     * 而 memfd 的语义是最后一个 fd 关掉就消失。原来两者共用一张 slot
     * 表，close 时 memfd_maybe_reset 把 slot 整个回收掉，可名字表还指
     * 着它 —— 于是：
     *   1) 下次 open 同一路径命中名字表，但 slot 已 used==0，直接
     *      ENOENT 早退（crashpad 报 "settings.dat: No such file or
     *      directory" 就是这条）；
     *   2) 或者 slot 被别的文件复用 → 读回的是别人的数据
     *      （crashpad "Settings magic is not 1129342067"）。
     * 现在名字表自己算一个引用，只有 unlink 才把它释放，slot 才会
     * 真正回收。 */
    uint32_t name_refs;
    /* LRU 序号：名字表/slot 满时用来挑最久没碰过的那个先回收。 */
    uint64_t lru;
    unsigned int flags;
    uint64_t size;
    uint32_t page_count;
    uint64_t *pages;
} memfd_slot_t;

typedef struct {
    int used;
    int descriptor;
    int is_directory;
    uint32_t mask;
    char path[VFS_MAX_NAME];
} inotify_watch_t;

typedef struct {
    int descriptor;
    uint32_t mask;
    uint32_t cookie;
    uint32_t name_length;
    char name[LINUX_INOTIFY_NAME_MAX];
} inotify_queued_event_t;

typedef struct {
    int used;
    uint32_t refs;
    int flags;
    int next_descriptor;
    uint8_t event_read;
    uint8_t event_write;
    uint8_t event_count;
    uint8_t overflow_pending;
    inotify_watch_t watches[LINUX_INOTIFY_WATCHES];
    inotify_queued_event_t events[LINUX_INOTIFY_EVENTS];
} inotify_slot_t;

static event_slot_t event_slots[LINUX_EVENT_SLOTS];
static spinlock_t event_slot_lock;
static epoll_slot_t epoll_slots[LINUX_EPOLL_SLOTS];
static spinlock_t epoll_slot_lock;
static futex_waiter_t futex_waiters[MAX_TASKS];
static volatile int g_futex_active_waiters;
static spinlock_t futex_lock;
static unix_socket_slot_t unix_socket_slots[UNIX_SOCKET_SLOTS];
static spinlock_t unix_slot_lock;
static volatile uint32_t g_reuseport_rr;
static volatile uint64_t g_epoll_io_epoch;
#define LINUX_EPOLL_WAITERS 32U
static volatile uint32_t g_epoll_waiters[LINUX_EPOLL_WAITERS];
static memfd_slot_t memfd_slots[LINUX_MEMFD_SLOTS];
/* memfd_create 失败诊断预算（默认开 8 条：Chromium 建 shm 失败时会静默
 * 退回 /dev/shm，而 /dev/shm 在本镜像里不可写，于是报 ENOSPC 掩盖真因）。 */
static int g_memfd_dbg = 8;
/* [SHM] /dev/shm 拦截诊断预算。 */
static int g_shm_dbg = 0;
/* [UNIX] socket 槽生命周期诊断预算。
 *
 * 起因：Chromium 多进程下 renderer 子进程正常退出（日志 `[EXIT] pid=23 code=0`）
 * 之后，browser 进程撞 `CHECK(!channel_)`（render_process_host_impl.cc:2249）。
 * 该 CHECK 的含义是"清理完 channel_ 必须为空"，但它挂在"对端已关闭"这条
 * 事件没到达的情况下 —— 即 fd_ready_mask 从未对这对 socket 报出 POLLHUP。
 *
 * 单靠读代码无法判断是 refs 没归零（槽不释放）还是 peer 指针悬垂（槽释放了
 * 但对面看不到），所以这里把三条关键事实打出来：槽创建、槽销毁、以及对端
 * 销毁时本端 peer 是否真的被置 -1。预算默认 24 条，够覆盖一次 renderer
 * 生死；排查完应归零。 */
static int g_unix_dbg = 0;

static void compat_put_dec(unsigned int value) {
    char buf[12];
    int n = 0;
    if (!value) buf[n++] = '0';
    while (value) { buf[n++] = (char)('0' + value % 10); value /= 10; }
    while (n) console_putchar(buf[--n]);
}
static inotify_slot_t inotify_slots[LINUX_INOTIFY_SLOTS];
static volatile uint32_t inotify_active_slots;
static volatile uint32_t inotify_next_cookie;
static spinlock_t inotify_lock;

typedef struct {
    int descriptor;
    uint32_t mask;
    uint32_t cookie;
    uint32_t length;
} linux_inotify_event_header_t;

static int compat_set_errno(int value) {
    errno = value;
    return -1;
}

static task_t *compat_task(void) {
    return task_current();
}

static fd_entry_t *compat_fd(task_t *task, int fd) {
    if (!task || !task->fd_table || fd < 0 || fd >= POSIX_MAX_FDS ||
        !task->fd_table->entries[fd].used)
        return NULL;
    return &task->fd_table->entries[fd];
}

static int compat_fd_alloc(task_t *task, int type, uint32_t slot, int flags) {
    if (!task || !task->fd_table) return compat_set_errno(ESRCH);
    for (int fd = 3; fd < POSIX_MAX_FDS; fd++) {
        if (__atomic_test_and_set(&task->fd_table->entries[fd].used, __ATOMIC_ACQUIRE)) continue;
        memset((uint8_t *)&task->fd_table->entries[fd] + sizeof(bool), 0,
               sizeof(task->fd_table->entries[fd]) - sizeof(bool));
        task->fd_table->entries[fd].used = true;
        task->fd_table->entries[fd].type = type;
        task->fd_table->entries[fd].compat_id = slot;
        task->fd_table->entries[fd].flags = flags;
        linux_fdid_record(fd, "compat");
        return fd;
    }
    return compat_set_errno(EMFILE);
}

#define LINUX_NETLINK_SLOTS 16
#define LINUX_NETLINK_RX_SIZE 512
#define NLMSG_ALIGN4(n) (((n) + 3u) & ~3u)

typedef struct {
    uint32_t length;
    uint16_t type;
    uint16_t flags;
    uint32_t sequence;
    uint32_t pid;
} __attribute__((packed)) linux_nlmsghdr_t;

typedef struct {
    uint16_t length;
    uint16_t type;
} __attribute__((packed)) linux_rtattr_t;

typedef struct {
    uint8_t family;
    uint8_t pad;
    uint16_t type;
    int32_t index;
    uint32_t flags;
    uint32_t change;
} __attribute__((packed)) linux_ifinfomsg_t;

typedef struct {
    uint8_t family;
    uint8_t prefix_length;
    uint8_t flags;
    uint8_t scope;
    uint32_t index;
} __attribute__((packed)) linux_ifaddrmsg_t;

typedef struct {
    uint16_t family;
    uint16_t pad;
    uint32_t pid;
    uint32_t groups;
} __attribute__((packed)) linux_sockaddr_nl_t;

typedef struct {
    uint32_t used;
    uint32_t refs;
    uint32_t port_id;
    uint32_t response_length;
    uint8_t response[LINUX_NETLINK_RX_SIZE];
} linux_netlink_slot_t;

static linux_netlink_slot_t linux_netlink_slots[LINUX_NETLINK_SLOTS];

static linux_netlink_slot_t *netlink_slot_for_fd(int fd) {
    fd_entry_t *entry = compat_fd(compat_task(), fd);
    if (!entry || entry->type != FD_NETLINK ||
        entry->compat_id >= LINUX_NETLINK_SLOTS)
        return NULL;
    linux_netlink_slot_t *slot = &linux_netlink_slots[entry->compat_id];
    return __atomic_load_n(&slot->used, __ATOMIC_ACQUIRE) ? slot : NULL;
}

int linux_compat_netlink_is(int fd) {
    return netlink_slot_for_fd(fd) != NULL;
}

int linux_compat_netlink_socket(int type, int protocol) {
    const int type_mask = 0x0f;
    const int nonblock = 0x800;
    const int cloexec = 0x80000;
    int base_type = type & type_mask;
    if (protocol != LINUX_NETLINK_ROUTE ||
        (base_type != 2 && base_type != 3) ||
        (type & ~(type_mask | nonblock | cloexec)))
        return compat_set_errno(protocol != LINUX_NETLINK_ROUTE ?
                                EPROTONOSUPPORT : EINVAL);

    for (uint32_t i = 0; i < LINUX_NETLINK_SLOTS; i++) {
        uint32_t expected = 0;
        if (!__atomic_compare_exchange_n(&linux_netlink_slots[i].used,
                                         &expected, 1, 0,
                                         __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
            continue;
        linux_netlink_slot_t *slot = &linux_netlink_slots[i];
        memset((uint8_t *)slot + sizeof(slot->used), 0,
               sizeof(*slot) - sizeof(slot->used));
        slot->refs = 1;
        slot->port_id = task_get_process_id();
        int fd = compat_fd_alloc(compat_task(), FD_NETLINK, i,
            O_RDWR | ((type & nonblock) ? O_NONBLOCK : 0) |
            ((type & cloexec) ? O_CLOEXEC : 0));
        if (fd < 0) {
            memset(slot, 0, sizeof(*slot));
            return -1;
        }
        return fd;
    }
    console_puts("[COMPAT-FULL] netlink_slots\n");
    return compat_set_errno(ENFILE);
}

static void netlink_slot_release(uint32_t index) {
    if (index >= LINUX_NETLINK_SLOTS) return;
    linux_netlink_slot_t *slot = &linux_netlink_slots[index];
    if (slot->refs && --slot->refs == 0)
        memset(slot, 0, sizeof(*slot));
}

int linux_compat_netlink_bind(int fd, const void *address, size_t length) {
    linux_netlink_slot_t *slot = netlink_slot_for_fd(fd);
    if (!slot) return compat_set_errno(ENOTSOCK);
    if (!address || length < sizeof(linux_sockaddr_nl_t))
        return compat_set_errno(EINVAL);
    const linux_sockaddr_nl_t *name = address;
    if (name->family != LINUX_AF_NETLINK)
        return compat_set_errno(EINVAL);
    slot->port_id = name->pid ? name->pid : task_get_process_id();
    return 0;
}

int linux_compat_netlink_name(int fd, void *address, uint32_t *length) {
    linux_netlink_slot_t *slot = netlink_slot_for_fd(fd);
    if (!slot) return compat_set_errno(ENOTSOCK);
    if (!length) return compat_set_errno(EFAULT);
    uint32_t capacity = *length;
    *length = sizeof(linux_sockaddr_nl_t);
    if (!address) return 0;
    if (capacity < sizeof(linux_sockaddr_nl_t))
        return compat_set_errno(EINVAL);
    linux_sockaddr_nl_t name = {
        .family = LINUX_AF_NETLINK,
        .pad = 0,
        .pid = slot->port_id,
        .groups = 0,
    };
    memcpy(address, &name, sizeof(name));
    return 0;
}

static int netlink_attr(uint8_t *message, size_t capacity, size_t *length,
                        uint16_t type, const void *data, size_t data_length) {
    size_t raw = sizeof(linux_rtattr_t) + data_length;
    size_t aligned = NLMSG_ALIGN4(raw);
    if (*length > capacity || aligned > capacity - *length) return -1;
    linux_rtattr_t attr = {.length = (uint16_t)raw, .type = type};
    memcpy(message + *length, &attr, sizeof(attr));
    if (data_length) memcpy(message + *length + sizeof(attr), data, data_length);
    if (aligned > raw) memset(message + *length + raw, 0, aligned - raw);
    *length += aligned;
    return 0;
}

static int netlink_append_message(linux_netlink_slot_t *slot,
                                  const uint8_t *message, size_t length) {
    size_t aligned = NLMSG_ALIGN4(length);
    if (aligned > sizeof(slot->response) - slot->response_length) return -1;
    memcpy(slot->response + slot->response_length, message, length);
    if (aligned > length)
        memset(slot->response + slot->response_length + length, 0,
               aligned - length);
    slot->response_length += (uint32_t)aligned;
    return 0;
}

static int netlink_reply_header(linux_netlink_slot_t *slot, uint8_t *message,
                                size_t capacity, uint16_t type,
                                uint32_t sequence, size_t payload_length,
                                size_t *message_length) {
    size_t length = sizeof(linux_nlmsghdr_t) + payload_length;
    if (length > capacity) return -1;
    linux_nlmsghdr_t header = {
        .length = (uint32_t)length,
        .type = type,
        .flags = 0x02, /* NLM_F_MULTI */
        .sequence = sequence,
        .pid = slot->port_id,
    };
    memcpy(message, &header, sizeof(header));
    *message_length = length;
    return 0;
}

static int netlink_make_done(linux_netlink_slot_t *slot, uint32_t sequence) {
    uint8_t message[sizeof(linux_nlmsghdr_t) + sizeof(int32_t)] = {0};
    size_t length;
    if (netlink_reply_header(slot, message, sizeof(message), 3, sequence,
                             sizeof(int32_t), &length) < 0)
        return -1;
    int32_t status = 0;
    memcpy(message + sizeof(linux_nlmsghdr_t), &status, sizeof(status));
    return netlink_append_message(slot, message, length);
}

static void netlink_make_loopback_link(linux_netlink_slot_t *slot,
                                       uint32_t sequence) {
    uint8_t message[192] = {0};
    linux_ifinfomsg_t info = {
        .family = 0,
        .pad = 0,
        .type = 772, /* ARPHRD_LOOPBACK */
        .index = 1,
        .flags = 0x1u | 0x8u | 0x40u, /* IFF_UP | IFF_LOOPBACK | IFF_RUNNING */
        .change = 0,
    };
    size_t length;
    if (netlink_reply_header(slot, message, sizeof(message), 16, sequence,
                             sizeof(info), &length) < 0)
        return;
    memcpy(message + sizeof(linux_nlmsghdr_t), &info, sizeof(info));
    uint8_t zero_mac[6] = {0};
    if (netlink_attr(message, sizeof(message), &length, 3, "lo", 3) < 0 ||
        netlink_attr(message, sizeof(message), &length, 1, zero_mac, 6) < 0)
        return;
    ((linux_nlmsghdr_t *)message)->length = (uint32_t)length;
    (void)netlink_append_message(slot, message, length);
}

static int netlink_make_link(linux_netlink_slot_t *slot, uint32_t sequence) {
    netlink_make_loopback_link(slot, sequence);
    const net_device_t *device = net_primary();
    if (!device || !device->present) return 0;
    uint8_t message[192] = {0};
    linux_ifinfomsg_t info = {
        .family = 0,
        .pad = 0,
        .type = 1, /* ARPHRD_ETHER */
        .index = 2,
        .flags = 0x1u | 0x2u | 0x40u | 0x1000u,
        .change = 0,
    };
    size_t length;
    if (netlink_reply_header(slot, message, sizeof(message), 16, sequence,
                             sizeof(info), &length) < 0)
        return -1;
    memcpy(message + sizeof(linux_nlmsghdr_t), &info, sizeof(info));
    if (netlink_attr(message, sizeof(message), &length, 3, "eth0", 5) < 0 ||
        netlink_attr(message, sizeof(message), &length, 1, device->mac, 6) < 0)
        return -1;
    ((linux_nlmsghdr_t *)message)->length = (uint32_t)length;
    return netlink_append_message(slot, message, length);
}

static uint8_t netlink_prefix_length(uint32_t network_mask) {
    uint32_t mask = __builtin_bswap32(network_mask);
    uint8_t prefix = 0;
    while (prefix < 32 && (mask & (0x80000000u >> prefix))) prefix++;
    return prefix;
}

static void netlink_make_loopback_address(linux_netlink_slot_t *slot,
                                          uint32_t sequence) {
    uint8_t message[192] = {0};
    linux_ifaddrmsg_t info = {
        .family = 2, /* AF_INET */
        .prefix_length = 8,
        .flags = 0x80, /* IFA_F_PERMANENT */
        .scope = 254,  /* RT_SCOPE_HOST */
        .index = 1,
    };
    size_t length;
    if (netlink_reply_header(slot, message, sizeof(message), 20, sequence,
                             sizeof(info), &length) < 0)
        return;
    memcpy(message + sizeof(linux_nlmsghdr_t), &info, sizeof(info));
    uint32_t lo_ip = 0x0100007fU; /* 127.0.0.1 in network byte order */
    if (netlink_attr(message, sizeof(message), &length, 1, &lo_ip, 4) < 0 ||
        netlink_attr(message, sizeof(message), &length, 2, &lo_ip, 4) < 0 ||
        netlink_attr(message, sizeof(message), &length, 3, "lo", 3) < 0)
        return;
    ((linux_nlmsghdr_t *)message)->length = (uint32_t)length;
    (void)netlink_append_message(slot, message, length);
}

static int netlink_make_address(linux_netlink_slot_t *slot,
                                uint32_t sequence) {
    netlink_make_loopback_address(slot, sequence);
    const net_device_t *device = net_primary();
    if (!device || !device->present || !device->ip) return 0;
    uint8_t message[192] = {0};
    linux_ifaddrmsg_t info = {
        .family = 2, /* AF_INET */
        .prefix_length = netlink_prefix_length(device->netmask),
        .flags = 0,
        .scope = 0,
        .index = 2,
    };
    size_t length;
    if (netlink_reply_header(slot, message, sizeof(message), 20, sequence,
                             sizeof(info), &length) < 0)
        return -1;
    memcpy(message + sizeof(linux_nlmsghdr_t), &info, sizeof(info));
    uint32_t broadcast = device->ip | ~device->netmask;
    if (netlink_attr(message, sizeof(message), &length, 1, &device->ip, 4) < 0 ||
        netlink_attr(message, sizeof(message), &length, 2, &device->ip, 4) < 0 ||
        netlink_attr(message, sizeof(message), &length, 4, &broadcast, 4) < 0 ||
        netlink_attr(message, sizeof(message), &length, 3, "eth0", 5) < 0)
        return -1;
    ((linux_nlmsghdr_t *)message)->length = (uint32_t)length;
    return netlink_append_message(slot, message, length);
}

long linux_compat_netlink_sendto(int fd, const void *buffer, size_t count,
                                 int flags, const void *address,
                                 size_t address_length) {
    (void)flags;
    linux_netlink_slot_t *slot = netlink_slot_for_fd(fd);
    if (!slot) return -ENOTSOCK;
    if (!buffer || count < sizeof(linux_nlmsghdr_t)) return -EFAULT;
    if (address) {
        if (address_length < sizeof(linux_sockaddr_nl_t)) return -EINVAL;
        const linux_sockaddr_nl_t *peer = address;
        if (peer->family != LINUX_AF_NETLINK || peer->pid || peer->groups)
            return -ECONNREFUSED;
    }
    const linux_nlmsghdr_t *request = buffer;
    if (request->length < sizeof(*request) || request->length > count)
        return -EINVAL;
    slot->response_length = 0;
    int status;
    switch (request->type) {
        case 18: /* RTM_GETLINK */
            status = netlink_make_link(slot, request->sequence);
            break;
        case 22: /* RTM_GETADDR */
            status = netlink_make_address(slot, request->sequence);
            break;
        default:
            return -EOPNOTSUPP;
    }
    if (status < 0 || netlink_make_done(slot, request->sequence) < 0)
        return -EMSGSIZE;
    return (long)count;
}

long linux_compat_netlink_recvfrom(int fd, void *buffer, size_t count,
                                   int flags, void *address,
                                   uint32_t *address_length) {
    linux_netlink_slot_t *slot = netlink_slot_for_fd(fd);
    if (!slot) return -ENOTSOCK;
    if (!buffer && count) return -EFAULT;
    if (!slot->response_length) return -EAGAIN;
    uint32_t take = slot->response_length;
    if (take > count) take = (uint32_t)count;
    memcpy(buffer, slot->response, take);
    if (address_length) {
        uint32_t capacity = *address_length;
        *address_length = sizeof(linux_sockaddr_nl_t);
        if (address && capacity >= sizeof(linux_sockaddr_nl_t)) {
            linux_sockaddr_nl_t peer = {
                .family = LINUX_AF_NETLINK, .pad = 0, .pid = 0, .groups = 0
            };
            memcpy(address, &peer, sizeof(peer));
        }
    }
    uint32_t full = slot->response_length;
    if (!(flags & 0x02)) slot->response_length = 0; /* MSG_PEEK */
    if (full > count && (flags & 0x20)) return (long)full; /* MSG_TRUNC */
    return (long)take;
}

/* ── timerfd：Chromium MessagePump 定时器依赖 ── */
#define LINUX_TIMERFD_SLOTS 256
#define LINUX_TFD_NONBLOCK     0x800
#define LINUX_TFD_CLOEXEC      0x80000
#define LINUX_TFD_TIMER_ABSTIME 1

typedef struct {
    int used;
    int refs;
    uint32_t flags;
    uint64_t deadline_ticks;   /* 0 = 未武装 */
    uint64_t interval_ticks;   /* 0 = 一次性 */
} timerfd_slot_t;
static timerfd_slot_t timerfd_slots[LINUX_TIMERFD_SLOTS];

static timerfd_slot_t *timerfd_for_fd(task_t *task, int fd) {
    fd_entry_t *entry = compat_fd(task, fd);
    if (!entry || entry->type != FD_TIMER ||
        entry->compat_id >= LINUX_TIMERFD_SLOTS)
        return NULL;
    timerfd_slot_t *slot = &timerfd_slots[entry->compat_id];
    return slot->used ? slot : NULL;
}

/* itimerspec：两个 timespec（it_interval, it_value），各 16 字节 */
static uint64_t timerfd_timespec_to_ticks(const int64_t v[2]) {
    uint32_t freq = pit_get_frequency_hz();
    if (!freq) return 0;
    uint64_t sec = (uint64_t)(v[0] > 0 ? v[0] : 0);
    uint64_t nsec = (uint64_t)(v[1] > 0 ? v[1] : 0);
    return sec * freq + nsec * freq / 1000000000ULL;
}

int linux_compat_timerfd_create(int clockid, int flags) {
    if (flags & ~(LINUX_TFD_NONBLOCK | LINUX_TFD_CLOEXEC))
        return compat_set_errno(EINVAL);
    if (clockid != 0 && clockid != 1)
        return compat_set_errno(EINVAL);
    for (uint32_t i = 0; i < LINUX_TIMERFD_SLOTS; i++) {
        if (timerfd_slots[i].used) continue;
        memset(&timerfd_slots[i], 0, sizeof(timerfd_slots[i]));
        timerfd_slots[i].used = 1;
        timerfd_slots[i].refs = 1;
        timerfd_slots[i].flags = (uint32_t)flags;
        int fd = compat_fd_alloc(compat_task(), FD_TIMER, i, flags | O_RDWR);
        if (fd < 0) memset(&timerfd_slots[i], 0, sizeof(timerfd_slots[i]));
        return fd;
    }
    console_puts("[COMPAT-FULL] timerfd_slots\n");
    return compat_set_errno(ENFILE);
}

int linux_compat_timerfd_settime(int fd, int flags,
                                 const void *new_value, void *old_value) {
    task_t *task = compat_task();
    timerfd_slot_t *slot = timerfd_for_fd(task, fd);
    if (!slot) return compat_set_errno(EBADF);
    if (flags & ~LINUX_TFD_TIMER_ABSTIME) return compat_set_errno(EINVAL);
    if (!new_value) return compat_set_errno(EFAULT);

    if (old_value) {
        int64_t *out = (int64_t *)old_value;
        uint64_t now = pit_get_ticks();
        uint32_t freq = pit_get_frequency_hz();
        uint64_t rem = slot->deadline_ticks && now < slot->deadline_ticks
                           ? slot->deadline_ticks - now : 0;
        out[0] = freq ? (int64_t)(slot->interval_ticks / freq) : 0;
        out[1] = freq ? (int64_t)((slot->interval_ticks % freq) *
                                  1000000000ULL / freq) : 0;
        out[2] = freq ? (int64_t)(rem / freq) : 0;
        out[3] = freq ? (int64_t)((rem % freq) * 1000000000ULL / freq) : 0;
    }

    const int64_t *nv = (const int64_t *)new_value;
    uint64_t value_ticks = timerfd_timespec_to_ticks(nv + 2);
    uint64_t interval_ticks = timerfd_timespec_to_ticks(nv);
    uint64_t now = pit_get_ticks();
    if (value_ticks == 0) {
        slot->deadline_ticks = 0;
    } else if (flags & LINUX_TFD_TIMER_ABSTIME) {
        slot->deadline_ticks = value_ticks;
    } else {
        slot->deadline_ticks = now + value_ticks;
    }
    slot->interval_ticks = interval_ticks;
    return 0;
}

int linux_compat_timerfd_gettime(int fd, void *curr_value) {
    task_t *task = compat_task();
    timerfd_slot_t *slot = timerfd_for_fd(task, fd);
    if (!slot) return compat_set_errno(EBADF);
    if (!curr_value) return compat_set_errno(EFAULT);
    int64_t *out = (int64_t *)curr_value;
    uint64_t now = pit_get_ticks();
    uint32_t freq = pit_get_frequency_hz();
    uint64_t rem = slot->deadline_ticks && now < slot->deadline_ticks
                       ? slot->deadline_ticks - now : 0;
    out[0] = freq ? (int64_t)(slot->interval_ticks / freq) : 0;
    out[1] = freq ? (int64_t)((slot->interval_ticks % freq) *
                              1000000000ULL / freq) : 0;
    out[2] = freq ? (int64_t)(rem / freq) : 0;
    out[3] = freq ? (int64_t)((rem % freq) * 1000000000ULL / freq) : 0;
    return 0;
}

/* 计算自上次消费以来的到期次数（推进一次性/周期 deadline） */
static uint64_t timerfd_tick_expired(timerfd_slot_t *slot) {
    if (!slot->deadline_ticks) return 0;
    uint64_t now = pit_get_ticks();
    uint64_t exp = 0;
    while ((int64_t)(now - slot->deadline_ticks) >= 0) {
        exp++;
        if (slot->interval_ticks) {
            slot->deadline_ticks += slot->interval_ticks;
        } else {
            slot->deadline_ticks = 0;
            break;
        }
    }
    return exp;
}

/* 非消费式：是否有到期未读（poll/epoll 用） */
static int timerfd_ready(const timerfd_slot_t *slot) {
    if (!slot->deadline_ticks) return 0;
    return (int64_t)(pit_get_ticks() - slot->deadline_ticks) >= 0;
}

/* ── signalfd：Chromium 信号处理依赖（SIGCHLD/SIGTERM 等） ── */
#define LINUX_SIGNALFD_SLOTS 32
#define LINUX_SFD_NONBLOCK   0x800
#define LINUX_SFD_CLOEXEC    0x80000
#define LINUX_SIGNALFD_QUEUE 8

typedef struct {
    int used;
    int refs;
    uint32_t flags;
    uint32_t owner_pid;
    uint64_t sigmask;              /* 关注信号位图（bit sig-1） */
    uint32_t pending_signo[LINUX_SIGNALFD_QUEUE];
    int pending_count;
} signalfd_slot_t;
static signalfd_slot_t signalfd_slots[LINUX_SIGNALFD_SLOTS];

static signalfd_slot_t *signalfd_for_fd(task_t *task, int fd) {
    fd_entry_t *entry = compat_fd(task, fd);
    if (!entry || entry->type != FD_SIGNALFD ||
        entry->compat_id >= LINUX_SIGNALFD_SLOTS)
        return NULL;
    signalfd_slot_t *slot = &signalfd_slots[entry->compat_id];
    return slot->used ? slot : NULL;
}

int linux_compat_signalfd(int fd, const void *sigset_ptr, int flags) {
    if (!sigset_ptr) return compat_set_errno(EFAULT);
    if (flags & ~(LINUX_SFD_NONBLOCK | LINUX_SFD_CLOEXEC))
        return compat_set_errno(EINVAL);
    uint64_t mask = 0;
    memcpy(&mask, sigset_ptr, sizeof(mask));
    if (fd == -1) {
        for (uint32_t i = 0; i < LINUX_SIGNALFD_SLOTS; i++) {
            if (signalfd_slots[i].used) continue;
            memset(&signalfd_slots[i], 0, sizeof(signalfd_slots[i]));
            signalfd_slots[i].used = 1;
            signalfd_slots[i].refs = 1;
            signalfd_slots[i].flags = (uint32_t)flags;
            signalfd_slots[i].owner_pid = task_get_process_id();
            signalfd_slots[i].sigmask = mask;
            int nfd = compat_fd_alloc(compat_task(), FD_SIGNALFD, i,
                                      flags | O_RDWR);
            if (nfd < 0) memset(&signalfd_slots[i], 0, sizeof(signalfd_slots[i]));
            return nfd;
        }
        return compat_set_errno(ENFILE);
    }
    task_t *task = compat_task();
    signalfd_slot_t *slot = signalfd_for_fd(task, fd);
    if (!slot) return compat_set_errno(EBADF);
    slot->sigmask = mask;
    return 0;
}

/* task_sig_deliver 钩子：信号进 signalfd 队列则返回 1（不再走默认/handler） */
int linux_compat_signalfd_consume(task_t *task, int sig) {
    if (!task || sig <= 0 || sig >= 64) return 0;
    uint32_t pid = task_get_process_id();
    uint64_t bit = 1ULL << (unsigned)(sig - 1);
    for (uint32_t i = 0; i < LINUX_SIGNALFD_SLOTS; i++) {
        signalfd_slot_t *slot = &signalfd_slots[i];
        if (!slot->used || slot->owner_pid != pid) continue;
        if (!(slot->sigmask & bit)) continue;
        if (slot->pending_count < LINUX_SIGNALFD_QUEUE)
            slot->pending_signo[slot->pending_count++] = (uint32_t)sig;
        return 1;
    }
    return 0;
}

/* 128 字节 signalfd_siginfo（glibc 布局） */
static void signalfd_fill_info(uint8_t *out, int sig, uint32_t sender_pid) {
    memset(out, 0, 128);
    uint32_t *u = (uint32_t *)out;
    u[0] = (uint32_t)sig;          /* ssi_signo */
    u[1] = 0;                      /* ssi_errno */
    u[2] = 0;                      /* ssi_code = SI_USER */
    u[3] = sender_pid;             /* ssi_pid */
    u[4] = 0;                      /* ssi_uid */
}

static int signalfd_ready(const signalfd_slot_t *slot) {
    return slot->pending_count > 0;
}

static event_slot_t *event_for_fd(task_t *task, int fd) {
    fd_entry_t *entry = compat_fd(task, fd);
    if (!entry || entry->type != FD_EVENT ||
        entry->compat_id >= LINUX_EVENT_SLOTS)
        return NULL;
    event_slot_t *slot = &event_slots[entry->compat_id];
    return __atomic_load_n(&slot->used, __ATOMIC_ACQUIRE) ? slot : NULL;
}

void linux_compat_epoll_notify(void) {
    __atomic_fetch_add(&g_epoll_io_epoch, 1, __ATOMIC_ACQ_REL);
    for (uint32_t i = 0; i < LINUX_EPOLL_WAITERS; i++) {
        uint32_t tid = __atomic_load_n(&g_epoll_waiters[i], __ATOMIC_ACQUIRE);
        if (tid) task_wake_by_id(tid);
    }
}

static inline size_t epoll_watch_pages(void) {
    return (sizeof(epoll_watch_t) * LINUX_EPOLL_WATCHES + PAGE_SIZE - 1U) /
           PAGE_SIZE;
}

static void epoll_slot_free(uint32_t id) {
    if (id >= LINUX_EPOLL_SLOTS) return;
    epoll_watch_t *watches = NULL;
    spinlock_acquire(&epoll_slot_lock);
    epoll_slot_t *slot = &epoll_slots[id];
    if (slot->used && slot->refs && --slot->refs == 0) {
        watches = slot->watches;
        memset(slot, 0, sizeof(*slot));
    }
    spinlock_release(&epoll_slot_lock);
    if (watches)
        pmm_free_blocks((uint64_t)(uintptr_t)watches, epoll_watch_pages());
}

static epoll_slot_t *epoll_for_fd(task_t *task, int fd) {
    fd_entry_t *entry = compat_fd(task, fd);
    if (!entry || entry->type != FD_EPOLL ||
        entry->compat_id >= LINUX_EPOLL_SLOTS)
        return NULL;
    epoll_slot_t *slot = &epoll_slots[entry->compat_id];
    return __atomic_load_n(&slot->used, __ATOMIC_ACQUIRE) ? slot : NULL;
}

static int epoll_watch_snapshot(epoll_slot_t *slot, int index,
                                epoll_watch_t *snapshot) {
    if (!slot || !snapshot || index < 0) return 0;
    spinlock_acquire(&slot->watch_lock);
    if (!slot->watches || index >= slot->watch_count) {
        spinlock_release(&slot->watch_lock);
        return 0;
    }
    *snapshot = slot->watches[index];
    spinlock_release(&slot->watch_lock);
    return snapshot->used;
}

static uint32_t epoll_edge_filter(uint32_t result, const epoll_watch_t *watch,
                                  uint32_t in_seq, uint32_t out_seq) {
    if (!(watch->event.events & LINUX_EPOLLET))
        return result;
    uint32_t suppress = watch->last_mask;
    if (in_seq != watch->last_in_seq)
        suppress &= ~LINUX_POLLIN;
    if (out_seq != watch->last_out_seq)
        suppress &= ~LINUX_POLLOUT;
    return (result & ~suppress) |
           (result & (LINUX_POLLERR | LINUX_POLLHUP));
}

static unix_socket_slot_t *unix_for_fd(task_t *task, int fd) {
    fd_entry_t *entry = compat_fd(task, fd);
    if (!entry || entry->type != FD_UNIX ||
        entry->compat_id >= UNIX_SOCKET_SLOTS)
        return NULL;
    unix_socket_slot_t *slot = &unix_socket_slots[entry->compat_id];
    return slot->used ? slot : NULL;
}

static void loopback_sockaddr(uint8_t address[16], uint16_t port);

static memfd_slot_t *memfd_for_fd(task_t *task, int fd) {
    fd_entry_t *entry = compat_fd(task, fd);
    if (!entry || entry->type != FD_MEMFD ||
        entry->compat_id >= LINUX_MEMFD_SLOTS)
        return NULL;
    memfd_slot_t *slot = &memfd_slots[entry->compat_id];
    return slot->used ? slot : NULL;
}

static inotify_slot_t *inotify_for_fd(task_t *task, int fd) {
    fd_entry_t *entry = compat_fd(task, fd);
    if (!entry || entry->type != FD_INOTIFY ||
        entry->compat_id >= LINUX_INOTIFY_SLOTS)
        return NULL;
    inotify_slot_t *slot = &inotify_slots[entry->compat_id];
    return slot->used ? slot : NULL;
}

static void inotify_lock_enter(void) {
    task_preempt_disable();
    spinlock_acquire(&inotify_lock);
}

static void inotify_lock_leave(void) {
    spinlock_release(&inotify_lock);
    task_preempt_enable();
}

static void inotify_slot_release(inotify_slot_t *slot) {
    if (!slot) return;
    inotify_lock_enter();
    if (slot->used && slot->refs && --slot->refs == 0) {
        memset(slot, 0, sizeof(*slot));
        __sync_fetch_and_sub(&inotify_active_slots, 1);
    }
    inotify_lock_leave();
}

static void inotify_queue(inotify_slot_t *slot, int descriptor,
                          uint32_t mask, uint32_t cookie,
                          const char *name) {
    if (!slot || !slot->used) return;
    uint32_t name_length = name ? (uint32_t)strlen(name) : 0;
    if (name_length >= LINUX_INOTIFY_NAME_MAX)
        name_length = LINUX_INOTIFY_NAME_MAX - 1;

    if (slot->event_count) {
        uint32_t previous_index =
            (slot->event_write + LINUX_INOTIFY_EVENTS - 1) %
            LINUX_INOTIFY_EVENTS;
        const inotify_queued_event_t *previous =
            &slot->events[previous_index];
        if (previous->descriptor == descriptor && previous->mask == mask &&
            previous->cookie == cookie &&
            previous->name_length == name_length &&
            (!name_length || memcmp(previous->name, name, name_length) == 0))
            return;
    }
    if (slot->event_count >= LINUX_INOTIFY_EVENTS) {
        slot->overflow_pending = 1;
        return;
    }
    inotify_queued_event_t *event = &slot->events[slot->event_write];
    memset(event, 0, sizeof(*event));
    event->descriptor = descriptor;
    event->mask = mask;
    event->cookie = cookie;
    event->name_length = name_length;
    if (name_length) memcpy(event->name, name, name_length);
    slot->event_write =
        (uint8_t)((slot->event_write + 1) % LINUX_INOTIFY_EVENTS);
    slot->event_count++;
}

static long inotify_read(int fd, void *buffer, size_t count) {
    inotify_slot_t *slot = inotify_for_fd(compat_task(), fd);
    if (!slot) return -EBADF;
    if (!buffer && count) return -EFAULT;
    size_t copied = 0;
    for (;;) {
        inotify_lock_enter();
        if (!slot->used) {
            inotify_lock_leave();
            return copied ? (long)copied : -EBADF;
        }
        if (!slot->event_count && !slot->overflow_pending) {
            int nonblocking = slot->flags & LINUX_IN_NONBLOCK;
            inotify_lock_leave();
            if (copied) return (long)copied;
            if (nonblocking) return -EAGAIN;
            task_yield();
            continue;
        }

        inotify_queued_event_t overflow;
        inotify_queued_event_t *event;
        int consume_overflow = 0;
        if (!slot->event_count) {
            memset(&overflow, 0, sizeof(overflow));
            overflow.descriptor = -1;
            overflow.mask = LINUX_IN_Q_OVERFLOW;
            event = &overflow;
            consume_overflow = 1;
        } else {
            event = &slot->events[slot->event_read];
        }
        uint32_t payload_length = event->name_length ?
            (event->name_length + 1U + 3U) & ~3U : 0;
        size_t record_length = sizeof(linux_inotify_event_header_t) +
                               payload_length;
        if (record_length > count - copied) {
            inotify_lock_leave();
            return copied ? (long)copied : -EINVAL;
        }
        linux_inotify_event_header_t *header =
            (linux_inotify_event_header_t *)((uint8_t *)buffer + copied);
        header->descriptor = event->descriptor;
        header->mask = event->mask;
        header->cookie = event->cookie;
        header->length = payload_length;
        if (payload_length) {
            char *destination = (char *)(header + 1);
            memset(destination, 0, payload_length);
            memcpy(destination, event->name, event->name_length);
        }
        if (consume_overflow) {
            slot->overflow_pending = 0;
        } else {
            memset(event, 0, sizeof(*event));
            slot->event_read =
                (uint8_t)((slot->event_read + 1) % LINUX_INOTIFY_EVENTS);
            slot->event_count--;
        }
        inotify_lock_leave();
        copied += record_length;
        if (copied == count) return (long)copied;
    }
}

static void memfd_maybe_reset(memfd_slot_t *slot) {
    /* name_refs：名字表还挂着这个 slot —— 文件"还存在"，内容必须留着。
     * 只有 unlink 把名字摘掉之后，slot 才真的可以被回收。 */
    if (!slot || !slot->used || slot->refs || slot->map_refs || slot->name_refs)
        return;
    for (uint32_t i = 0; i < slot->page_count; i++) {
        if (slot->pages[i]) pmm_free_page(slot->pages[i]);
    }
    kfree(slot->pages);
    memset(slot, 0, sizeof(*slot));
}

static void unix_slot_reset(unix_socket_slot_t *slot);

static int compat_entry_retain(const fd_entry_t *entry) {
    if (entry && entry->used && entry->type == FD_UDP) return net_udp_retain((int)entry->compat_id);
    if (!entry || !entry->used) return compat_set_errno(EBADF);
    if (entry->type == FD_EVENT &&
        entry->compat_id < LINUX_EVENT_SLOTS) {
        spinlock_acquire(&event_slot_lock);
        event_slot_t *slot = &event_slots[entry->compat_id];
        if (!slot->used || slot->refs == UINT32_MAX) {
            spinlock_release(&event_slot_lock);
            return compat_set_errno(EBADF);
        }
        slot->refs++;
        spinlock_release(&event_slot_lock);
        return 0;
    }
    if (entry->type == FD_EPOLL &&
        entry->compat_id < LINUX_EPOLL_SLOTS) {
        spinlock_acquire(&epoll_slot_lock);
        epoll_slot_t *slot = &epoll_slots[entry->compat_id];
        if (!slot->used || slot->refs == UINT32_MAX) {
            spinlock_release(&epoll_slot_lock);
            return compat_set_errno(EBADF);
        }
        slot->refs++;
        spinlock_release(&epoll_slot_lock);
        return 0;
    }
    if (entry->type == FD_UNIX &&
        entry->compat_id < UNIX_SOCKET_SLOTS) {
        unix_socket_slot_t *slot = &unix_socket_slots[entry->compat_id];
        if (!slot->used || slot->refs == UINT32_MAX)
            return compat_set_errno(EBADF);
        slot->refs++;
        return 0;
    }
    if (entry->type == FD_MEMFD &&
        entry->compat_id < LINUX_MEMFD_SLOTS) {
        memfd_slot_t *slot = &memfd_slots[entry->compat_id];
        if (!slot->used || slot->refs == UINT32_MAX)
            return compat_set_errno(EBADF);
        slot->refs++;
        return 0;
    }
    if (entry->type == FD_INOTIFY &&
        entry->compat_id < LINUX_INOTIFY_SLOTS) {
        inotify_slot_t *slot = &inotify_slots[entry->compat_id];
        if (!slot->used || slot->refs == UINT32_MAX)
            return compat_set_errno(EBADF);
        __sync_fetch_and_add(&slot->refs, 1);
        return 0;
    }
    if (entry->type == FD_PIPE && entry->pipe) {
        __atomic_add_fetch(&entry->pipe->ref_count, 1, __ATOMIC_ACQ_REL);
        if ((entry->flags & O_ACCMODE) != O_RDONLY)
            __atomic_add_fetch(&entry->pipe->write_refs, 1, __ATOMIC_ACQ_REL);
        return 0;
    }
    if (entry->type == FD_FILE) {
        return 0;
    }
    return compat_set_errno(EOPNOTSUPP);
}

static void compat_entry_release(const fd_entry_t *entry) {
    if (entry && entry->used && entry->type == FD_UDP) { net_udp_close((int)entry->compat_id); return; }
    if (!entry || !entry->used) return;
    if (entry->type == FD_EVENT &&
        entry->compat_id < LINUX_EVENT_SLOTS) {
        spinlock_acquire(&event_slot_lock);
        event_slot_t *slot = &event_slots[entry->compat_id];
        if (slot->used && slot->refs && --slot->refs == 0)
            memset(slot, 0, sizeof(*slot));
        spinlock_release(&event_slot_lock);
    } else if (entry->type == FD_EPOLL &&
               entry->compat_id < LINUX_EPOLL_SLOTS) {
        epoll_slot_free(entry->compat_id);
    } else if (entry->type == FD_UNIX &&
               entry->compat_id < UNIX_SOCKET_SLOTS) {
        unix_socket_slot_t *slot = &unix_socket_slots[entry->compat_id];
        if (slot->used && slot->refs && --slot->refs == 0)
            unix_slot_reset(slot);
    } else if (entry->type == FD_MEMFD &&
               entry->compat_id < LINUX_MEMFD_SLOTS) {
        memfd_slot_t *slot = &memfd_slots[entry->compat_id];
        if (slot->used && slot->refs) slot->refs--;
        memfd_maybe_reset(slot);
    } else if (entry->type == FD_INOTIFY &&
               entry->compat_id < LINUX_INOTIFY_SLOTS) {
        inotify_slot_t *slot = &inotify_slots[entry->compat_id];
        inotify_slot_release(slot);
    } else if (entry->type == FD_TIMER &&
               entry->compat_id < LINUX_TIMERFD_SLOTS) {
        timerfd_slot_t *slot = &timerfd_slots[entry->compat_id];
        if (slot->used && slot->refs && --slot->refs == 0)
            memset(slot, 0, sizeof(*slot));
    } else if (entry->type == FD_SIGNALFD &&
               entry->compat_id < LINUX_SIGNALFD_SLOTS) {
        signalfd_slot_t *slot = &signalfd_slots[entry->compat_id];
        if (slot->used && slot->refs && --slot->refs == 0)
            memset(slot, 0, sizeof(*slot));
    } else if (entry->type == FD_PIPE && entry->pipe) {
        pipe_t *p = entry->pipe;
        if ((entry->flags & O_ACCMODE) != O_RDONLY) {
            if (__atomic_sub_fetch(&p->write_refs, 1, __ATOMIC_ACQ_REL) <= 0) {
                __atomic_fetch_add(&p->in_seq, 1, __ATOMIC_RELEASE);
                linux_compat_epoll_notify();
            }
        }
        if (__atomic_sub_fetch(&p->ref_count, 1, __ATOMIC_ACQ_REL) <= 0)
            kfree(p);
    }
}

static int unix_slot_index(unix_socket_slot_t *slot);

/* ── IPC 诊断（`setenv ipc 1`）────────────────────────────────────────
 *
 * 为什么要有它：Chromium 的 GPU/zygote 子进程 exec 成功后报
 *   "Terminating current process after 15 seconds with no connection"
 * 然后被父进程记成 error_code=1002。这句话背后的三种可能
 *   ① socketpair 的 fd 没熬过 exec；
 *   ② 父子两端拿到的不是同一个连接对象（peer 指针没对上）；
 *   ③ 子进程卡在某个 syscall 上根本没去读写那条通道
 * 在串口里长得一模一样，光看日志分不出来。这里给 AF_UNIX 生命周期的
 * 每个关键点各打一行带 pid 的短日志，让下一次 QEMU 运行直接把卡点指出来。
 *
 * 开销控制（串口是逐字符模拟的，热路径上白打日志足以把握手拖超时）：
 *   - 默认关闭，关闭时每次调用只多一个 `if (!linux_ipc_trace) return;`
 *   - 每类日志各自有预算（见 linux_ipc_budget），打满即静音
 *   - 只在 socket 生命周期的少数几个点上打，不在每字节收发上打 */
static int linux_ipc_trace;

/* 日志分类预算：每类各留 N 条，打满即静音，避免串口被刷屏拖慢握手。 */
#define LINUX_IPC_BUDGET_KINDS 11
#define LINUX_IPC_BUDGET_EACH  24

/* 每种日志剩余的条数。索引见 linux_ipc_budget_kind 的枚举注释。 */
static int linux_ipc_budget[LINUX_IPC_BUDGET_KINDS] = {
    LINUX_IPC_BUDGET_EACH, LINUX_IPC_BUDGET_EACH, LINUX_IPC_BUDGET_EACH,
    LINUX_IPC_BUDGET_EACH, LINUX_IPC_BUDGET_EACH, LINUX_IPC_BUDGET_EACH,
    LINUX_IPC_BUDGET_EACH, LINUX_IPC_BUDGET_EACH, LINUX_IPC_BUDGET_EACH,
    LINUX_IPC_BUDGET_EACH, LINUX_IPC_BUDGET_EACH
};

int linux_ipc_trace_enabled(void) {
    return linux_ipc_trace;
}

void linux_ipc_trace_set(int on) {
    linux_ipc_trace = !!on;
    if (on) {
        /* 重新打开时把预算全部复位，方便"A/B 一次"再跑一遍。 */
        for (uint32_t i = 0; i < LINUX_IPC_BUDGET_KINDS; i++)
            linux_ipc_budget[i] = LINUX_IPC_BUDGET_EACH;
    }
}

int linux_ipc_trace_begin(int kind) {
    if (!linux_ipc_trace) return 0;
    if (kind < 0 || kind >= (int)LINUX_IPC_BUDGET_KINDS) return 0;
    if (linux_ipc_budget[kind] <= 0) return 0;
    linux_ipc_budget[kind]--;
    return 1;
}

void linux_ipc_put_udec(uint64_t value) {
    char digits[24];
    int n = 0;
    do {
        digits[n++] = (char)('0' + (int)(value % 10));
        value /= 10;
    } while (value);
    while (n--) console_putchar(digits[n]);
}

void linux_ipc_put_hex(uint64_t value) {
    static const char digits[] = "0123456789abcdef";
    console_puts("0x");
    int started = 0;
    for (int shift = 60; shift >= 0; shift -= 4) {
        int nibble = (int)((value >> shift) & 0xf);
        if (!nibble && !started && shift) continue;
        started = 1;
        console_putchar(digits[nibble]);
    }
}

/* 每条 IPC 日志的公共前缀：`[IPC <tag> pid=<pid>] `。
 * 带 pid 是硬要求 —— 父子进程的日志混在同一个串口里，没有 pid 就分不清
 * "谁在什么时候建了这条通道"。 */
void linux_ipc_prefix(const char *tag) {
    console_puts("[IPC ");
    console_puts(tag);
    console_puts(" pid=");
    linux_ipc_put_udec((uint64_t)task_get_process_id());
    console_puts("] ");
}

/* 把 socket type 翻成人能读的名字，并把 SEQPACKET 的"被降级成 STREAM"
 * 这件事显式说出来 —— 这是 HBOS 与 Linux 的一处语义差异，排查 IPC 时
 * 必须先确认这一点没有被误解。 */
const char *linux_ipc_sock_type_name(int type, char *scratch, size_t size) {
    int base = type & LINUX_SOCK_TYPE_MASK;
    const char *name = base == LINUX_SOCK_STREAM ? "STREAM" :
                       (base == LINUX_SOCK_SEQPACKET ? "SEQPACKET" :
                        (base == 2 ? "DGRAM" : "?"));
    size_t n = strlen(name);
    if (n + 24 > size) n = size > 24 ? size - 24 : 0;
    memcpy(scratch, name, n);
    scratch[n] = 0;
    if (base == LINUX_SOCK_SEQPACKET) {
        memcpy(scratch + n, "->STREAM", 10);
        n += 9;
        scratch[n] = 0;
    }
    if (type & LINUX_SOCK_NONBLOCK) {
        memcpy(scratch + n, "|NONBLOCK", 10);
        n += 9;
        scratch[n] = 0;
    }
    if (type & LINUX_SOCK_CLOEXEC) {
        memcpy(scratch + n, "|CLOEXEC", 9);
        n += 8;
        scratch[n] = 0;
    }
    return scratch;
}

/* 回答"两个 fd 是不是同一个连接对象"：打印各自的 slot 下标与 peer 下标。
 * slot 就是 HBOS 的 unix socket 对象本体（unix_socket_slots 数组元素），
 * 所以 "a_peer==b 且 b_peer==a" 就是"两端配对成功"的直接证据。 */
void linux_ipc_trace_pair(const char *tag, int fd_a, int fd_b) {
    task_t *task = compat_task();
    unix_socket_slot_t *a = unix_for_fd(task, fd_a);
    unix_socket_slot_t *b = unix_for_fd(task, fd_b);
    linux_ipc_prefix(tag);
    console_puts("fd");
    linux_ipc_put_udec((uint64_t)(uint32_t)fd_a);
    console_puts("=slot");
    linux_ipc_put_udec((uint64_t)(a ? (uint64_t)unix_slot_index(a) : 0));
    console_puts("(peer=");
    linux_ipc_put_udec((uint64_t)(a && a->peer >= 0 ? (uint32_t)a->peer : 0));
    console_puts(a && a->peer < 0 ? "<none>" : "");
    console_puts(") fd");
    linux_ipc_put_udec((uint64_t)(uint32_t)fd_b);
    console_puts("=slot");
    linux_ipc_put_udec((uint64_t)(b ? (uint64_t)unix_slot_index(b) : 0));
    console_puts("(peer=");
    linux_ipc_put_udec((uint64_t)(b && b->peer >= 0 ? (uint32_t)b->peer : 0));
    console_puts(b && b->peer < 0 ? "<none>" : "");
    console_puts(") ");
    int paired = a && b && a != b && a->peer >= 0 && b->peer >= 0 &&
                 unix_socket_slots[a->peer].used &&
                 unix_socket_slots[b->peer].used &&
                 unix_socket_slots[a->peer].peer == unix_slot_index(b) &&
                 unix_socket_slots[b->peer].peer == unix_slot_index(a);
    console_puts(paired ? "paired=yes\n" : "paired=NO\n");
}

static int unix_slot_index(unix_socket_slot_t *slot) {
    return slot ? (int)(slot - unix_socket_slots) : -1;
}

static int loopback_debug_budget = 0;
static uint32_t bili_listener_diag_budget = 0;
static spinlock_t loopback_debug_lock;
static uint64_t unix_buffer_lock_irqsave(void);
static void unix_buffer_unlock_irqrestore(uint64_t flags);
static void loopback_debug_text(char *line, uint32_t *length,
                                const char *text) {
    while (*text) line[(*length)++] = *text++;
}

static void loopback_debug_udec(char *line, uint32_t *length,
                                uint32_t value) {
    char digits[10];
    uint32_t count = 0;
    do {
        digits[count++] = (char)('0' + value % 10);
        value /= 10;
    } while (value);
    while (count) line[(*length)++] = digits[--count];
}

static void loopback_debug(const char *event, int fd, int detail,
                           uint16_t local_port, uint16_t peer_port) {
    if (__builtin_expect(__atomic_load_n(&loopback_debug_budget, __ATOMIC_RELAXED) <= 0, 1))
        return;
    if (local_port != 443 && peer_port != 443 &&
        local_port != 3031 && peer_port != 3031) return;
    spinlock_acquire(&loopback_debug_lock);
    if (loopback_debug_budget <= 0) {
        spinlock_release(&loopback_debug_lock);
        return;
    }
    loopback_debug_budget--;
    char line[192];
    uint32_t length = 0;
    loopback_debug_text(line, &length, "[LOOPBACK] ");
    loopback_debug_text(line, &length, event);
    loopback_debug_text(line, &length, " pid=");
    loopback_debug_udec(line, &length, task_get_process_id());
    loopback_debug_text(line, &length, " tid=");
    loopback_debug_udec(line, &length, task_get_id());
    loopback_debug_text(line, &length, " cpu=");
    loopback_debug_udec(line, &length, (uint32_t)smp_cpu_index());
    loopback_debug_text(line, &length, " local=");
    loopback_debug_udec(line, &length, local_port);
    loopback_debug_text(line, &length, " peer=");
    loopback_debug_udec(line, &length, peer_port);
    loopback_debug_text(line, &length, " fd=");
    loopback_debug_udec(line, &length, (uint32_t)fd);
    loopback_debug_text(line, &length, " value=");
    loopback_debug_udec(line, &length, (uint32_t)detail);
    line[length++] = '\n';
    console_write(line, length);
    spinlock_release(&loopback_debug_lock);
}

static void bili_listener_debug(const char *event, int epfd, int fd,
                                int detail, uint32_t pending,
                                uint32_t mask, uint16_t local_port,
                                uint16_t peer_port) {
    if (__builtin_expect(__atomic_load_n(&bili_listener_diag_budget, __ATOMIC_RELAXED) == 0, 1))
        return;
    if (local_port != 443 && peer_port != 443) return;
    spinlock_acquire(&loopback_debug_lock);
    if (!bili_listener_diag_budget) {
        spinlock_release(&loopback_debug_lock);
        return;
    }
    bili_listener_diag_budget--;
    char line[224];
    uint32_t length = 0;
    loopback_debug_text(line, &length, "[BILI_443] event=");
    loopback_debug_text(line, &length, event);
    loopback_debug_text(line, &length, " pid=");
    loopback_debug_udec(line, &length, task_get_process_id());
    loopback_debug_text(line, &length, " tid=");
    loopback_debug_udec(line, &length, task_get_id());
    loopback_debug_text(line, &length, " cpu=");
    loopback_debug_udec(line, &length, (uint32_t)smp_cpu_index());
    loopback_debug_text(line, &length, " epfd=");
    loopback_debug_udec(line, &length, (uint32_t)epfd);
    loopback_debug_text(line, &length, " fd=");
    loopback_debug_udec(line, &length, (uint32_t)fd);
    loopback_debug_text(line, &length, " detail=");
    loopback_debug_udec(line, &length, (uint32_t)detail);
    loopback_debug_text(line, &length, " pending=");
    loopback_debug_udec(line, &length, pending);
    loopback_debug_text(line, &length, " mask=");
    loopback_debug_udec(line, &length, mask);
    loopback_debug_text(line, &length, " local=");
    loopback_debug_udec(line, &length, local_port);
    loopback_debug_text(line, &length, " peer=");
    loopback_debug_udec(line, &length, peer_port);
    line[length++] = '\n';
    console_write(line, length);
    spinlock_release(&loopback_debug_lock);
}

static uint8_t *unix_ensure_ring(unix_socket_slot_t *slot) {
    if (!slot) return NULL;
    uint8_t *existing = __atomic_load_n(&slot->receive, __ATOMIC_ACQUIRE);
    if (existing) return existing;
    uint64_t phys = pmm_alloc_blocks(UNIX_SOCKET_BUFFER_PAGES);
    if (!phys) return NULL;
    uint8_t *candidate = (uint8_t *)(uintptr_t)phys;
    uint8_t *expected = NULL;
    if (!__atomic_compare_exchange_n(&slot->receive, &expected, candidate, 0,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        pmm_free_blocks(phys, UNIX_SOCKET_BUFFER_PAGES);
        return expected;
    }
    return candidate;
}

static unix_socket_slot_t *unix_slot_alloc(int type, int flags) {
    spinlock_acquire(&unix_slot_lock);
    for (int i = 0; i < UNIX_SOCKET_SLOTS; i++) {
        if (unix_socket_slots[i].used) continue;
        memset(&unix_socket_slots[i], 0, sizeof(unix_socket_slots[i]));
        hbos_accept_queue_init(&unix_socket_slots[i].pending);
        unix_socket_slots[i].used = 1;
        unix_socket_slots[i].type = type;
        unix_socket_slots[i].flags = flags;
        unix_socket_slots[i].owner_pid = task_get_process_id();
        unix_socket_slots[i].peer = -1;
        spinlock_release(&unix_slot_lock);
        return &unix_socket_slots[i];
    }
    spinlock_release(&unix_slot_lock);
    console_puts("[COMPAT-FULL] unix_socket_slots\n");
    return NULL;
}

static void unix_slot_reset(unix_socket_slot_t *slot) {
    if (!slot) return;
    uint16_t pending_slots[HBOS_ACCEPT_QUEUE_CAPACITY];
    int pending_count = 0;
    unix_rights_message_t rights_list[UNIX_RIGHTS_QUEUE];
    int rights_cnt = 0;
    uint8_t *ring = NULL;
    int notify = 0;

    spinlock_acquire(&unix_slot_lock);
    if (!slot->used) {
        spinlock_release(&unix_slot_lock);
        return;
    }
    int index = unix_slot_index(slot);
    if (g_unix_dbg > 0) {
        g_unix_dbg--;
        console_puts("[UNIX] reset slot=");
        compat_put_dec((unsigned int)index);
        console_puts(" peer=");
        if (slot->peer < 0) console_puts("-1");
        else compat_put_dec((unsigned int)slot->peer);
        console_puts(" refs=");
        compat_put_dec(slot->refs);
        console_puts("\n");
    }
    uint64_t birq = unix_buffer_lock_irqsave();
    if (slot->peer >= 0 && slot->peer < UNIX_SOCKET_SLOTS) {
        unix_socket_slot_t *peer = &unix_socket_slots[slot->peer];
        if (peer->used && peer->peer == index) {
            peer->peer = -1;
            __atomic_fetch_add(&peer->in_seq, 1, __ATOMIC_RELEASE);
            __atomic_fetch_add(&peer->out_seq, 1, __ATOMIC_RELEASE);
            notify = 1;
        }
    }
    uint16_t pend;
    while (pending_count < (int)HBOS_ACCEPT_QUEUE_CAPACITY &&
           hbos_accept_queue_pop(&slot->pending, &pend) == 0) {
        pending_slots[pending_count++] = pend;
    }
    while (slot->rights_count && rights_cnt < UNIX_RIGHTS_QUEUE) {
        rights_list[rights_cnt++] = slot->rights[slot->rights_read];
        memset(&slot->rights[slot->rights_read], 0,
               sizeof(slot->rights[slot->rights_read]));
        slot->rights_read =
            (uint8_t)((slot->rights_read + 1U) % UNIX_RIGHTS_QUEUE);
        slot->rights_count--;
    }
    ring = slot->receive;
    memset(slot, 0, sizeof(*slot));
    unix_buffer_unlock_irqrestore(birq);
    spinlock_release(&unix_slot_lock);

    if (ring)
        pmm_free_blocks((uint64_t)(uintptr_t)ring, UNIX_SOCKET_BUFFER_PAGES);
    for (int p = 0; p < pending_count; p++)
        unix_slot_reset(&unix_socket_slots[pending_slots[p]]);
    for (int r = 0; r < rights_cnt; r++) {
        unix_rights_message_t *message = &rights_list[r];
        for (uint8_t i = 0; i < message->count; i++)
            compat_entry_release(&message->entries[i]);
        kfree(message->entries);
    }
    if (notify) linux_compat_epoll_notify();
}

static int unix_address_copy(uint8_t output[UNIX_PATH_MAX],
                             uint16_t *output_length,
                             const void *opaque_address, size_t length) {
    if (!opaque_address || length <= sizeof(uint16_t))
        return compat_set_errno(EINVAL);
    const uint8_t *address = (const uint8_t *)opaque_address;
    uint16_t family;
    memcpy(&family, address, sizeof(family));
    if (family != LINUX_AF_UNIX) return compat_set_errno(EAFNOSUPPORT);

    size_t path_length = length - sizeof(uint16_t);
    if (path_length > UNIX_PATH_MAX) path_length = UNIX_PATH_MAX;
    if (address[sizeof(uint16_t)] != 0) {
        size_t actual = 0;
        while (actual < path_length &&
               address[sizeof(uint16_t) + actual] != 0)
            actual++;
        path_length = actual;
    }
    if (!path_length) return compat_set_errno(EINVAL);
    memcpy(output, address + sizeof(uint16_t), path_length);
    *output_length = (uint16_t)path_length;
    return 0;
}

static int unix_address_equal(const unix_socket_slot_t *slot,
                              const uint8_t *address, uint16_t length) {
    return slot->address_length == length &&
           memcmp(slot->address, address, length) == 0;
}

/* Copy sockaddr_un with Linux's value/result length contract. Abstract
 * addresses retain their leading NUL and exact byte length; pathname
 * addresses gain one trailing NUL. The caller may supply a short buffer,
 * but always receives the full required length. */
static int unix_address_export(const unix_socket_slot_t *slot,
                               void *opaque_address, uint32_t *length) {
    if (!slot || !length) return compat_set_errno(EFAULT);
    if (!opaque_address) return compat_set_errno(EFAULT);
    uint32_t path_length = slot->address_length;
    uint32_t needed = sizeof(uint16_t);
    if (path_length)
        needed += path_length + (slot->address[0] ? 1U : 0U);
    uint32_t available = *length;
    uint32_t copy = available < needed ? available : needed;
    if (copy) memset(opaque_address, 0, copy);
    if (copy >= sizeof(uint16_t)) {
        uint16_t family = LINUX_AF_UNIX;
        memcpy(opaque_address, &family, sizeof(family));
        uint32_t bytes = copy - sizeof(uint16_t);
        if (bytes > path_length) bytes = path_length;
        if (bytes)
            memcpy((uint8_t *)opaque_address + sizeof(uint16_t),
                   slot->address, bytes);
    }
    *length = needed;
    return 0;
}

static void fd_io_seq(task_t *task, int fd, uint32_t *in_seq, uint32_t *out_seq) {
    *in_seq = 0;
    *out_seq = 0;
    fd_entry_t *entry = compat_fd(task, fd);
    if (!entry) return;
    if (entry->type == FD_EVENT) {
        event_slot_t *slot = event_for_fd(task, fd);
        if (slot) {
            *in_seq = __atomic_load_n(&slot->in_seq, __ATOMIC_ACQUIRE);
            *out_seq = __atomic_load_n(&slot->out_seq, __ATOMIC_ACQUIRE);
        }
    } else if (entry->type == FD_UNIX) {
        unix_socket_slot_t *slot = unix_for_fd(task, fd);
        if (slot) {
            *in_seq = __atomic_load_n(&slot->in_seq, __ATOMIC_ACQUIRE);
            *out_seq = __atomic_load_n(&slot->out_seq, __ATOMIC_ACQUIRE);
        }
    } else if (entry->type == FD_PIPE && entry->pipe) {
        *in_seq = __atomic_load_n(&entry->pipe->in_seq, __ATOMIC_ACQUIRE);
        *out_seq = __atomic_load_n(&entry->pipe->out_seq, __ATOMIC_ACQUIRE);
    } else if (entry->type == FD_SOCKET && entry->node) {
        net_tcp_io_seq((const net_tcp_conn_t *)entry->node, in_seq, out_seq);
    }
}

static uint32_t fd_ready_mask_depth(task_t *task, int fd, uint32_t depth) {
    /* fd 0/1/2 曾经直接短路返回"永远可读/可写"。
     * dup2 修好之后（见 syscall.c 里 HBOS_SYS_DUP2 的注释），这三个号
     * 真的会指向 pty slave 了，短路就变成错的：bash 的 readline 在
     * select(0) 上会立刻返回"可读"，而 read 因为还没有整行可提交而阻塞，
     * 两边来回空转 —— 提示符永远画不出来。
     * 所以这里不再短路，交给下面按节点类型判断（pty slave 有独立分支）。 */
    fd_entry_t *entry = compat_fd(task, fd);
    if (!entry) {
        /* 未占用的 0/1/2 仍按旧语义报"就绪"：HBOS 的 console 直接吃
         * fd 0/1/2（posix read/write 在没有重定向节点时退化到 console），
         * 这种情况下确实是"随时可读写"。 */
        if (fd == 0) return LINUX_POLLIN;
        if (fd == 1 || fd == 2) return LINUX_POLLOUT;
        return LINUX_POLLNVAL;
    }

    if (entry->type == FD_EVENT) {
        event_slot_t *slot = event_for_fd(task, fd);
        if (!slot) return LINUX_POLLERR;
        uint32_t ready = LINUX_POLLOUT;
        if (__atomic_load_n(&slot->value, __ATOMIC_ACQUIRE))
            ready |= LINUX_POLLIN;
        return ready;
    }

    if (entry->type == FD_PIDFD) {
        const task_t *target = task_get_by_id(entry->compat_id);
        return !target || target->state == TASK_TERMINATED ?
            LINUX_POLLIN : 0;
    }

    if (entry->type == FD_PIPE && entry->pipe) {
        /* 写端全关（本进程里已无写端 fd）时，读端应当立刻报 "可读 + HUP"
         * （read 会返回 0=EOF），而不是挂着不动。判断逻辑见
         * posix_pipe_write_end_open() 上面那段注释。 */
        int writers = posix_pipe_write_end_open(entry->pipe);
        uint32_t ready = 0;
        if (entry->pipe->count || !writers) ready |= LINUX_POLLIN;
        if (entry->pipe->count < PIPE_BUF_SIZE) ready |= LINUX_POLLOUT;
        if (!writers) ready |= LINUX_POLLHUP;
        return ready;
    }

    if (entry->type == FD_EPOLL) {
        if (depth >= 5) return 0;
        epoll_slot_t *slot = epoll_for_fd(task, fd);
        if (!slot) return LINUX_POLLERR;
        for (int i = 0; ; i++) {
            epoll_watch_t watch;
            if (!epoll_watch_snapshot(slot, i, &watch)) break;
            if (watch.oneshot_done) continue;
            uint32_t in_seq = 0, out_seq = 0;
            fd_io_seq(task, watch.fd, &in_seq, &out_seq);
            uint32_t child_mask = fd_ready_mask_depth(task, watch.fd,
                                                       depth + 1);
            uint32_t child_result = child_mask &
                (watch.event.events | LINUX_POLLERR | LINUX_POLLHUP);
            child_result = epoll_edge_filter(child_result, &watch,
                                             in_seq, out_seq);
            if (child_result)
                return LINUX_POLLIN;
        }
        return 0;
    }

    if (entry->type == FD_TIMER) {
        timerfd_slot_t *slot = timerfd_for_fd(task, fd);
        if (!slot) return LINUX_POLLERR;
        return timerfd_ready(slot) ? LINUX_POLLIN : 0;
    }

    if (entry->type == FD_SIGNALFD) {
        signalfd_slot_t *slot = signalfd_for_fd(task, fd);
        if (!slot) return LINUX_POLLERR;
        return signalfd_ready(slot) ? LINUX_POLLIN : 0;
    }

    if (entry->type == FD_NETLINK) {
        linux_netlink_slot_t *slot = netlink_slot_for_fd(fd);
        if (!slot) return LINUX_POLLERR;
        return LINUX_POLLOUT |
            (slot->response_length ? LINUX_POLLIN : 0);
    }

    if (entry->type == FD_INOTIFY) {
        inotify_slot_t *slot = inotify_for_fd(task, fd);
        if (!slot) return LINUX_POLLERR;
        return (slot->event_count || slot->overflow_pending) ?
            LINUX_POLLIN : 0;
    }

    if (entry->type == FD_UNIX) {
        unix_socket_slot_t *slot = unix_for_fd(task, fd);
        if (!slot) return LINUX_POLLERR;
        if (slot->listening) {
            uint32_t pending = hbos_accept_queue_count(&slot->pending);
            if (slot->bind_any && net_tcp_listen_ready(slot->local_port))
                return LINUX_POLLIN;
            return pending ? LINUX_POLLIN : 0;
        }
        uint32_t ready = slot->receive_count ? LINUX_POLLIN : 0;
        if (slot->peer < 0 ||
            slot->peer >= UNIX_SOCKET_SLOTS ||
            !unix_socket_slots[slot->peer].used)
            return ready | LINUX_POLLIN | LINUX_POLLHUP;
        if (unix_socket_slots[slot->peer].write_shutdown)
            ready |= LINUX_POLLIN | LINUX_POLLHUP;
        if (unix_socket_slots[slot->peer].receive_count <
            UNIX_SOCKET_BUFFER)
            ready |= LINUX_POLLOUT;
        return ready;
    }

    if (entry->type == FD_UDP) {
        int ready = net_udp_ready((int)entry->compat_id);
        return ready < 0 ? LINUX_POLLERR : LINUX_POLLOUT | (ready ? LINUX_POLLIN : 0);
    }

    if (entry->type == FD_SOCKET) {
        /* AF_INET：真实非消费式就绪（net.c 多连接 TCP 槽状态）。
         * 监听 socket（conn == NULL 且 local_port != 0）推进 SYN-ACK
         * 并检查是否有已完成握手的待 accept 连接。 */
        const void *conn = entry->node;
        if (!conn) {
            if (entry->local_port != 0)
                return net_tcp_listen_ready(entry->local_port) ? LINUX_POLLIN : 0;
            return LINUX_POLLOUT;
        }
        (void)net_tcp_finish_connect((void *)conn);
        uint32_t ready = 0;
        if (net_tcp_conn_open(conn)) ready |= LINUX_POLLOUT;
        if (net_tcp_rx_available(conn)) ready |= LINUX_POLLIN;
        return ready;
    }

    if (entry->node) {
        __attribute__((weak)) int evdev_is_node(const vfs_node_t *node);
        __attribute__((weak)) int evdev_event_pending(const vfs_node_t *node);
        if (evdev_is_node && evdev_is_node(entry->node)) {
            return (evdev_event_pending && evdev_event_pending(entry->node))
                ? LINUX_POLLIN : 0;
        }
        /* pty master 不能落到下面"普通文件永远就绪"的兜底。
         * Linux 上没数据时 POLLIN 就绪位为 0（实测 poll(master) == []），
         * 而 master 的 read 会阻塞等数据 —— 两边不一致，Konsole 的
         * QSocketNotifier 就永远报可读、每次 read 都卡住，终端渲染循环
         * 再也不会转起来（窗口空白、敲键无反应）。 */
        {
            extern int pty_node_readable(const void *node);
            extern int pty_slave_readable(const void *node);
            int ro = pty_node_readable(entry->node);
            if (ro >= 0)
                return ro ? (LINUX_POLLIN | LINUX_POLLOUT) : LINUX_POLLOUT;
            /* pty slave：bash 的 readline 在 select(0) 上等一整行，
             * 只有真的有一行可提交时才该报 POLLIN。 */
            {
                int sr = pty_slave_readable(entry->node);
                if (sr >= 0)
                    return sr ? (LINUX_POLLIN | LINUX_POLLOUT) : LINUX_POLLOUT;
            }
        }
        {
            __attribute__((weak)) int devfs_is_console_node(const vfs_node_t *node);
            __attribute__((weak)) int kb_input_ready(void);
            if (devfs_is_console_node && devfs_is_console_node(entry->node)) {
                return (kb_input_ready && kb_input_ready())
                    ? (LINUX_POLLIN | LINUX_POLLOUT) : LINUX_POLLOUT;
            }
        }
    }

    /*
     * Regular files are always immediately ready.
     */
    return LINUX_POLLIN | LINUX_POLLOUT;
}

static uint32_t fd_ready_mask(task_t *task, int fd) {
    return fd_ready_mask_depth(task, fd, 0);
}

static uint64_t timeout_deadline(int timeout_ms) {
    if (timeout_ms < 0) return UINT64_MAX;
    uint64_t ticks = pit_ticks_from_ms((uint32_t)timeout_ms);
    if (timeout_ms > 0 && ticks == 0) ticks = 1;
    return pit_get_ticks() + ticks;
}

static int timeout_expired(int timeout_ms, uint64_t deadline) {
    if (timeout_ms < 0) return 0;
    if (timeout_ms == 0) return 1;
    return (int64_t)(pit_get_ticks() - deadline) >= 0;
}

long linux_compat_read(int fd, void *buffer, size_t count) {
    task_t *task = compat_task();
    if (inotify_for_fd(task, fd)) return inotify_read(fd, buffer, count);
    signalfd_slot_t *sfd = signalfd_for_fd(task, fd);
    if (sfd) {
        if (!buffer) return -EFAULT;
        if (count < 128) return -EINVAL;
        if (sfd->pending_count == 0) {
            if (sfd->flags & LINUX_SFD_NONBLOCK) return -EAGAIN;
            return -EAGAIN; /* v1：阻塞读退化为 EAGAIN（Chromium 用非阻塞） */
        }
        int sig = (int)sfd->pending_signo[0];
        memmove(sfd->pending_signo, sfd->pending_signo + 1,
                (size_t)(sfd->pending_count - 1) * sizeof(uint32_t));
        sfd->pending_count--;
        signalfd_fill_info((uint8_t *)buffer, sig,
                           task ? task->sig_last_sender_pid : 0);
        return 128;
    }
    timerfd_slot_t *tfd = timerfd_for_fd(task, fd);
    if (tfd) {
        if (!buffer) return -EFAULT;
        if (count < sizeof(uint64_t)) return -EINVAL;
        uint64_t exp = timerfd_tick_expired(tfd);
        if (exp == 0) {
            if (tfd->flags & LINUX_TFD_NONBLOCK) return -EAGAIN;
            /* v1：阻塞读退化——让出几次后仍无到期则 EAGAIN（Chromium
             * 用非阻塞 + poll/epoll，不走这里） */
            for (int i = 0; i < 4; i++) {
                task_yield();
                exp = timerfd_tick_expired(tfd);
                if (exp) break;
            }
            if (exp == 0) return -EAGAIN;
        }
        uint64_t value = exp;
        memcpy(buffer, &value, sizeof(value));
        return (long)sizeof(value);
    }
    event_slot_t *slot = event_for_fd(task, fd);
    if (!slot) {
        if (unix_for_fd(task, fd))
            return linux_compat_unix_recv(fd, buffer, count, 0);
        memfd_slot_t *memfd = memfd_for_fd(task, fd);
        fd_entry_t *entry = compat_fd(task, fd);
        if (memfd && entry) {
            if (!buffer && count) return -EFAULT;
            if (entry->offset > memfd->size) return 0;
            uint64_t available = memfd->size - entry->offset;
            if (count > available) count = (size_t)available;
            size_t copied = 0;
            while (copied < count) {
                uint64_t position = entry->offset + copied;
                uint32_t page = (uint32_t)(position / PAGE_SIZE);
                size_t in_page = (size_t)(position % PAGE_SIZE);
                size_t chunk = PAGE_SIZE - in_page;
                if (chunk > count - copied) chunk = count - copied;
                memcpy((uint8_t *)buffer + copied,
                       (const uint8_t *)(uintptr_t)memfd->pages[page] +
                           in_page,
                       chunk);
                copied += chunk;
            }
            entry->offset += (uint32_t)copied;
            return (long)copied;
        }
        return -EBADF;
    }
    if (!buffer) return -EFAULT;
    if (count < sizeof(uint64_t)) return -EINVAL;

    uint64_t value;
    for (;;) {
        uint64_t current = __atomic_load_n(&slot->value, __ATOMIC_ACQUIRE);
        if (!current) {
            if (slot->flags & LINUX_EFD_NONBLOCK) return -EAGAIN;
            task_yield();
            continue;
        }
        value = (slot->flags & LINUX_EFD_SEMAPHORE) ? 1 : current;
        uint64_t remaining = (slot->flags & LINUX_EFD_SEMAPHORE) ?
            current - 1 : 0;
        if (__atomic_compare_exchange_n(&slot->value, &current, remaining, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            __atomic_fetch_add(&slot->in_seq, 1, __ATOMIC_RELEASE);
            __atomic_fetch_add(&slot->out_seq, 1, __ATOMIC_RELEASE);
            break;
        }
    }
    memcpy(buffer, &value, sizeof(value));
    return (long)sizeof(value);
}

long linux_compat_write(int fd, const void *buffer, size_t count) {
    task_t *task = compat_task();
    event_slot_t *slot = event_for_fd(task, fd);
    if (!slot) {
        if (unix_for_fd(task, fd))
            return linux_compat_unix_send(fd, buffer, count, 0);
        memfd_slot_t *memfd = memfd_for_fd(task, fd);
        fd_entry_t *entry = compat_fd(task, fd);
        if (memfd && entry) {
            if (!buffer && count) return -EFAULT;
            if (!count) return 0;
            /* 越界写要扩展，不能报错。
             *
             * 以前这里 `offset >= size` 直接 return -ENOSPC，把"写超出文件
             * 末尾"当成了"磁盘满" —— 但 Linux 的 write(2) 语义是**自动扩展
             * 文件**，只有真正的空间耗尽才报 ENOSPC。Chromium/crashpad 的
             * settings.dat、日志、缓存都是 open(O_CREAT) 之后从头写，
             * offset==0 而 size==0，这条分支直接把 28 号错误甩回去：
             *   write: No space left on device (28)
             * 于是崩溃报告、cookie、profile 全部写不进去。 */
            uint64_t want = (uint64_t)entry->offset + (uint64_t)count;
            if (want > memfd->size && linux_compat_memfd_truncate(fd, want) < 0)
                return -1;
            size_t copied = 0;
            while (copied < count) {
                uint64_t position = entry->offset + copied;
                uint32_t page = (uint32_t)(position / PAGE_SIZE);
                size_t in_page = (size_t)(position % PAGE_SIZE);
                size_t chunk = PAGE_SIZE - in_page;
                if (chunk > count - copied) chunk = count - copied;
                if (page >= memfd->page_count) break;
                memcpy((uint8_t *)(uintptr_t)memfd->pages[page] + in_page,
                       (const uint8_t *)buffer + copied, chunk);
                copied += chunk;
            }
            entry->offset += (uint32_t)copied;
            return (long)copied;
        }
        return -EBADF;
    }
    if (!buffer) return -EFAULT;
    if (count < sizeof(uint64_t)) return -EINVAL;

    uint64_t value;
    memcpy(&value, buffer, sizeof(value));
    if (value == UINT64_MAX) return -EINVAL;

    uint64_t current = __atomic_load_n(&slot->value, __ATOMIC_ACQUIRE);
    for (;;) {
        if (value > UINT64_MAX - 1 - current) {
            if (slot->flags & LINUX_EFD_NONBLOCK) return -EAGAIN;
            task_yield();
            current = __atomic_load_n(&slot->value, __ATOMIC_ACQUIRE);
            continue;
        }
        uint64_t next = current + value;
        if (__atomic_compare_exchange_n(&slot->value, &current, next, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            __atomic_fetch_add(&slot->in_seq, 1, __ATOMIC_RELEASE);
            linux_compat_epoll_notify();
            break;
        }
    }
    return (long)sizeof(value);
}

/* ── fd 身份溯源（诊断） ────────────────────────────────────────
 *
 * 目的：Chromium 的 base::File 对"已有 fd"做 F_GETFL 访问模式校验，
 * 失败即 int3。日志里只有一个 rip，必须能回答"这个 fd 是哪条路径造出来
 * 的、当时记的 flags 是什么"。这里给每次 fd 物化留一条记录：
 *   compat_fd_alloc   → eventfd/timerfd/epoll/unix/memfd/signalfd/inotify
 *   SCM_RIGHTS 接收   → scm
 *   syscall.c         → open / shm-open / dup2 / fdup（各自调用本函数）
 * 环形覆盖，只在崩溃 dump 时读取，功能路径零影响。 */
#define LINUX_FDID_SLOTS 64
typedef struct {
    int used;
    int pid;
    int parent_pid;   /* !=0 表示这一条是 fork 继承来的，源在 parent_pid */
    int fd;
    int type;
    int flags;
    char event[12];
    char path[48];
} linux_fdid_t;
static linux_fdid_t fdid_ring[LINUX_FDID_SLOTS];
static uint32_t fdid_next;

/* 按 (pid, fd) 索引的"当前身份"表。
 *
 * 为什么不能只靠环形缓冲：环是全局时间线，Chromium 一个启动过程里 close
 * 就能把 64 条冲干净（实测 cf4 的 [FDID-CHAIN] 全是 (no record)，唯一有
 * 记录的那条还是 close）。链查询要的是"这个 fd 现在是谁"，而"谁"是**每
 * 个 fd 一份**的稳定状态，不是时间线。这里用 128 个槽按 (pid,fd) 覆盖
 * 写，满了就淘汰最旧的一格。 */
static void fdid_copy(char *dst, size_t cap, const char *src);

#define LINUX_FDID_KEY_SLOTS 128
typedef struct {
    int used;
    int pid;
    int fd;
    int parent_pid;      /* !=0：这一格是 fork 继承来的，源在 parent_pid */
    int type;
    int flags;
    int reuses;          /* 同一号码先 close 再物化的次数（身份漂移信号） */
    uint32_t seq;
    char event[12];
    char path[48];
} fdid_key_t;
static fdid_key_t fdid_keys[LINUX_FDID_KEY_SLOTS];
static uint32_t fdid_seq;

static fdid_key_t *fdid_key_slot(int pid, int fd, int create) {
    fdid_key_t *free_slot = NULL;
    fdid_key_t *oldest = NULL;
    for (uint32_t i = 0; i < LINUX_FDID_KEY_SLOTS; i++) {
        fdid_key_t *slot = &fdid_keys[i];
        if (slot->used && slot->pid == pid && slot->fd == fd) return slot;
        if (!slot->used && !free_slot) free_slot = slot;
        if (slot->used && (!oldest || slot->seq < oldest->seq)) oldest = slot;
    }
    if (!create) return NULL;
    if (free_slot) return free_slot;
    return oldest;
}

/** 更新 (pid,fd) 的当前身份。event 为 NULL 时只刷新 flags/path。 */
static void fdid_key_update(int pid, int fd, int parent_pid,
                            const fd_entry_t *entry, const char *event) {
    fdid_key_t *slot = fdid_key_slot(pid, fd, 1);
    if (!slot) return;
    if (slot->used && slot->pid == pid && slot->fd == fd &&
        event && strcmp(event, "close") != 0 && strcmp(slot->event, "close") == 0)
        slot->reuses++;
    slot->used = 1;
    slot->pid = pid;
    slot->fd = fd;
    slot->parent_pid = parent_pid;
    slot->type = entry->type;
    slot->flags = entry->flags;
    slot->seq = ++fdid_seq;
    fdid_copy(slot->event, sizeof(slot->event), event ? event : "?");
    fdid_copy(slot->path, sizeof(slot->path), entry->path);
}

static void fdid_copy(char *dst, size_t cap, const char *src) {
    size_t i = 0;
    if (!dst || !cap) return;
    if (src) { while (src[i] && i + 1 < cap) { dst[i] = src[i]; i++; } }
    dst[i] = '\0';
}

/** 记录 fd 的一次"物化"（内部核心，允许指定 task/pid/parent）。 */
/* event 名 → fd.h 里的来源标签。标签直接落在条目上，条目被复制（dup/fork）
 * 时标签跟着走，所以任何 fd 都存在可读的出处。 */
static uint8_t fdid_origin_of(const char *event) {
    if (!event) return FD_ORIGIN_NONE;
    if (!strcmp(event, "open")) return FD_ORIGIN_OPEN;
    if (!strcmp(event, "shm-open")) return FD_ORIGIN_SHM;
    if (!strcmp(event, "dup2") || !strcmp(event, "fdup")) return FD_ORIGIN_DUP;
    if (!strcmp(event, "scm")) return FD_ORIGIN_SCM;
    if (!strcmp(event, "inherit")) return FD_ORIGIN_INHERIT;
    if (!strcmp(event, "close")) return FD_ORIGIN_NONE;   /* 不改标签 */
    return FD_ORIGIN_COMPAT;
}

static void fdid_record_full(task_t *task, int pid, int parent_pid, int fd,
                             const char *event) {
    fd_entry_t *entry = compat_fd(task, fd);
    if (!task || !entry) return;
    /* 出处标签写进条目本身（close 不覆盖，保留"上一个身份"）。 */
    if (event && strcmp(event, "close") != 0) {
        entry->origin = fdid_origin_of(event);
        entry->origin_pid = parent_pid;
    }
    linux_fdid_t *slot = &fdid_ring[fdid_next % LINUX_FDID_SLOTS];
    fdid_next++;
    slot->used = 1;
    slot->pid = pid;
    slot->parent_pid = parent_pid;
    slot->fd = fd;
    slot->type = entry->type;
    slot->flags = entry->flags;
    fdid_copy(slot->event, sizeof(slot->event), event ? event : "?");
    fdid_copy(slot->path, sizeof(slot->path), entry->path);
    fdid_key_update(pid, fd, parent_pid, entry, event);
}

/** 记录当前进程某 fd 的一次"物化"。前置条件：fd 在表里有效；否则忽略。 */
void linux_fdid_record(int fd, const char *event) {
    task_t *task = compat_task();
    if (!task) return;
    fdid_record_full(task, (int)task->thread_group_id, 0, fd, event);
}

/** 记录一次 close。fd 号会被复用，"关闭后又被别人占用"是身份漂移的
 *  唯一证据；必须在条目被清空之前调用。 */
void linux_fdid_close(int fd) {
    task_t *task = compat_task();
    if (!task) return;
    fdid_record_full(task, (int)task->thread_group_id, 0, fd, "close");
}

/** fork 之后登记子进程从父进程继承来的 fd（只登 FD_FILE —— 文件类 fd 才是
 *  File::Open 校验的对象；把所有类型都登进去会把环形缓冲冲爆）。 */
void linux_fdid_record_inherit(struct task *opaque_child, int parent_pid) {
    task_t *child = (task_t *)opaque_child;
    if (!child || !child->fd_table) return;
    for (int fd = 0; fd < POSIX_MAX_FDS; fd++) {
        const fd_entry_t *entry = &child->fd_table->entries[fd];
        if (!entry->used) continue;
        if (entry->type != FD_FILE && entry->type != FD_MEMFD &&
            entry->type != FD_UNIX)
            continue;
        fdid_record_full(child, (int)child->thread_group_id, parent_pid, fd,
                         "inherit");
    }
}

/** 打印某个 fd 的出身链（最多 max_hops 跳）。
 *  跳与跳之间通过 parent_pid 串起来：child fd 7 ← inherit ← parent pid / fd 7
 *  ← open|dup2|shm-open。找不到记录就停，不猜。 */
static const char *fdid_origin_name(uint8_t origin) {
    switch (origin) {
    case FD_ORIGIN_OPEN:    return "open";
    case FD_ORIGIN_COMPAT:  return "compat";
    case FD_ORIGIN_DUP:     return "dup";
    case FD_ORIGIN_SCM:     return "scm";
    case FD_ORIGIN_INHERIT: return "inherit";
    case FD_ORIGIN_SHM:     return "shm-open";
    default:                return "none";
    }
}

void linux_fdid_chain_dump(int fd, int max_hops) {
    int cur_fd = fd;
    const task_t *task = task_current();
    console_puts("[FDID-CHAIN] fd=");
    compat_put_dec((unsigned int)fd);
    console_putchar('\n');
    for (int hop = 1; hop <= max_hops; hop++) {
        int pid = task ? (int)task->thread_group_id : 0;
        const fd_entry_t *entry = NULL;
        if (task && task->fd_table && cur_fd >= 0 && cur_fd < POSIX_MAX_FDS &&
            task->fd_table->entries[cur_fd].used)
            entry = &task->fd_table->entries[cur_fd];
        const fdid_key_t *history = fdid_key_slot(pid, cur_fd, 0);
        console_puts("[FDID-CHAIN]  hop=");
        compat_put_dec((unsigned int)hop);
        console_puts(" pid=");
        compat_put_dec((unsigned int)pid);
        console_puts(" fd=");
        compat_put_dec((unsigned int)cur_fd);
        if (!entry) {
            console_puts(history ? " via=table-only" : " via=(no record)");
            console_puts(" (fd not open in that process)\n");
            return;
        }
        /* 出处优先读条目自带的 origin 标签：它随 dup2/fork 一起复制，
         * 不会被别的进程的日志噪声冲掉（cf4/cf5 的教训）。 */
        console_puts(" via=");
        console_puts(entry->origin != FD_ORIGIN_NONE
                         ? fdid_origin_name(entry->origin)
                         : (history ? history->event : "entry(untagged)"));
        console_puts(" type=");
        compat_put_dec((unsigned int)entry->type);
        console_puts(" flags=0x");
        linux_ipc_put_hex((uint64_t)(unsigned)entry->flags);
        console_puts(" accmode=");
        compat_put_dec((unsigned int)(entry->flags & 3));
        if (entry->origin_pid) {
            console_puts(" from_pid=");
            compat_put_dec((unsigned int)entry->origin_pid);
        }
        if (history && history->reuses) {
            console_puts(" reuses=");
            compat_put_dec((unsigned int)history->reuses);
        }
        if (entry->path[0]) {
            console_puts(" path=");
            console_puts(entry->path);
        }
        console_putchar('\n');
        if (entry->origin == FD_ORIGIN_INHERIT && entry->origin_pid > 0 &&
            entry->origin_pid != pid) {
            task = task_get_by_id((uint32_t)entry->origin_pid);
            continue;                       /* 跳到父进程的同一个 fd 号 */
        }
        if (history && history->parent_pid > 0 && history->parent_pid != pid) {
            task = task_get_by_id((uint32_t)history->parent_pid);
            continue;
        }
        return;
    }
}

const char *linux_fdid_event_of(int fd, int *owner_pid) {
    task_t *task = compat_task();
    int pid = task ? (int)task->thread_group_id : 0;
    if (task && task->fd_table && fd >= 0 && fd < POSIX_MAX_FDS &&
        task->fd_table->entries[fd].used &&
        task->fd_table->entries[fd].origin != FD_ORIGIN_NONE) {
        if (owner_pid) *owner_pid = pid;
        return fdid_origin_name(task->fd_table->entries[fd].origin);
    }
    const fdid_key_t *slot = fdid_key_slot(pid, fd, 0);
    if (!slot) {
        if (owner_pid) *owner_pid = 0;
        return "?";
    }
    if (owner_pid) *owner_pid = slot->pid;
    return slot->event;
}

void linux_fdid_dump(void) {
    if (!fdid_next) return;
    uint32_t total = fdid_next;
    uint32_t count = total < LINUX_FDID_SLOTS ? total : LINUX_FDID_SLOTS;
    uint32_t start = total - count;
    console_puts("[FDID] provenance (oldest first):\n");
    for (uint32_t i = 0; i < count; i++) {
        const linux_fdid_t *slot = &fdid_ring[(start + i) % LINUX_FDID_SLOTS];
        console_puts("[FDID] pid=");
        compat_put_dec((unsigned int)slot->pid);
        console_puts(" fd=");
        compat_put_dec((unsigned int)slot->fd);
        console_puts(" via=");
        console_puts(slot->event);
        console_puts(" type=");
        compat_put_dec((unsigned int)slot->type);
        console_puts(" flags=0x");
        linux_ipc_put_hex((uint64_t)(unsigned)slot->flags);
        if (slot->path[0]) {
            console_puts(" path=");
            console_puts(slot->path);
        }
        console_putchar('\n');
    }
}

static void shm_trace_push(const char *event, const char *path, int fd,
                           int req_flags, int accmode, int aux);

int linux_compat_close(int fd) {
    task_t *task = compat_task();
    fd_entry_t *entry = compat_fd(task, fd);
    if (!entry) return 0;
    if (entry->type == FD_SOCKET) {
        if (entry->node) {
            int shared = 0;
            if (task && task->fd_table) {
                for (int i = 0; i < POSIX_MAX_FDS; i++) {
                    if (i != fd && task->fd_table->entries[i].used &&
                        task->fd_table->entries[i].type == FD_SOCKET &&
                        task->fd_table->entries[i].node == entry->node) {
                        shared = 1;
                        break;
                    }
                }
            }
            if (!shared) {
                net_tcp_conn_t *conn = (net_tcp_conn_t *)entry->node;
                net_tcp_close(conn);
                kfree(conn);
            }
            entry->node = NULL;
        }
        return 1;
    }
    if (entry->type == FD_UDP) { net_udp_close((int)entry->compat_id); return 1; }
    if (entry->type == FD_NETLINK) {
        netlink_slot_release(entry->compat_id);
        return 1;
    }
    /* fd 号复用的证据：只记 /dev/shm 与 /dev/null 这两类。
     *
     * 这里**不能按 entry->type 判**：/tmp 覆盖层的普通文件也是 FD_MEMFD，
     * 实测一条 Chromium 启动会在 /tmp 下开合上百个文件，32 槽环被 close
     * 冲刷得干干净净，一条 shm-open 都留不下来（第一版就是这样失效的）。
     * 按路径前缀判才准。 */
    {
        int interesting =
            !strncmp(entry->path, "/dev/shm/", 9) ||
            !strcmp(entry->path, "/dev/null");
        if (interesting)
            shm_trace_push("close", entry->path, fd, entry->flags,
                           entry->flags & 3, 0);
    }

    if (entry->type == FD_EVENT && entry->compat_id < LINUX_EVENT_SLOTS) {
        spinlock_acquire(&event_slot_lock);
        event_slot_t *slot = &event_slots[entry->compat_id];
        if (slot->used && slot->refs && --slot->refs == 0)
            memset(slot, 0, sizeof(*slot));
        spinlock_release(&event_slot_lock);
        return 1;
    }
    if (entry->type == FD_EPOLL && entry->compat_id < LINUX_EPOLL_SLOTS) {
        spinlock_acquire(&epoll_slot_lock);
        epoll_slot_t *slot = &epoll_slots[entry->compat_id];
        if (slot->used && slot->refs && --slot->refs == 0)
            memset(slot, 0, sizeof(*slot));
        spinlock_release(&epoll_slot_lock);
        return 1;
    }
    if (entry->type == FD_UNIX && entry->compat_id < UNIX_SOCKET_SLOTS) {
        unix_socket_slot_t *slot = &unix_socket_slots[entry->compat_id];
        if (slot->used && slot->refs && --slot->refs == 0)
            unix_slot_reset(slot);
        return 1;
    }
    if (entry->type == FD_MEMFD && entry->compat_id < LINUX_MEMFD_SLOTS) {
        memfd_slot_t *slot = &memfd_slots[entry->compat_id];
        if (slot->used && slot->refs) slot->refs--;
        memfd_maybe_reset(slot);
        return 1;
    }
    if (entry->type == FD_INOTIFY &&
        entry->compat_id < LINUX_INOTIFY_SLOTS) {
        inotify_slot_t *slot = &inotify_slots[entry->compat_id];
        inotify_slot_release(slot);
        return 1;
    }
    return 0;
}

/* 读端拿不到数据时该不该返回 0（EOF）。
 *
 * 判据：**本进程里还有没有打开的写端 fd？**
 * 注意不能用 "ref_count / 写者进程数" 来判断：`pipe()` 一返回，同一个
 * 进程就同时握着读端和写端两个 fd，ref_count 恒为 2，跟"对端还活着吗"
 * 完全无关；而 fork 之后子进程复制了 fd 表，ref_count 会变成 3/4…，
 * 于是原来的 `ref_count < 2` 判据既会在 `cmd | grep` 里提前 EOF，也会在
 * 子进程退出后永远等不到 EOF。
 *
 * 直接扫本进程的 fd 表：没有写端 fd → EOF；有写端 fd 但没数据 →
 * 继续等（非阻塞则 EAGAIN）。跨进程的写端存活由 fd 表的复制/释放
 * （linux_compat_retain_entry / release_entry）体现在各自的表里，
 * 每个进程只对自己看得见的写端负责，这正是 Linux 的语义。 */
int posix_pipe_write_end_open(void *opaque) {
    pipe_t *pipe = (pipe_t *)opaque;
    if (!pipe) return 0;
    return __atomic_load_n(&pipe->write_refs, __ATOMIC_ACQUIRE) > 0;
}

/* 按 fd_entry 直接调整引用计数。fork 复制出来的子进程 fd 表**不和父进程
 * 共享**，所以每一条 pipe fd 都要单独 retain 一份，否则子进程 close 掉
 * 自己那份就会把父进程还在用的 pipe_t 提前 kfree 掉（UAF）。 */
void linux_compat_retain_entry(fd_entry_t *entry) {
    if (entry && entry->used && entry->type == FD_UDP) { (void)net_udp_retain((int)entry->compat_id); return; }
    if (!entry || !entry->used) return;
    if (entry->type == FD_NETLINK && entry->compat_id < LINUX_NETLINK_SLOTS) {
        linux_netlink_slot_t *slot = &linux_netlink_slots[entry->compat_id];
        if (slot->used && slot->refs < UINT32_MAX) slot->refs++;
        return;
    }
    if (entry->type == FD_PIPE && entry->pipe) {
        __atomic_add_fetch(&entry->pipe->ref_count, 1, __ATOMIC_ACQ_REL);
        if ((entry->flags & O_ACCMODE) != O_RDONLY)
            __atomic_add_fetch(&entry->pipe->write_refs, 1, __ATOMIC_ACQ_REL);
    }
}

void linux_compat_release_entry(fd_entry_t *entry) {
    if (entry && entry->used && entry->type == FD_UDP) { net_udp_close((int)entry->compat_id); return; }
    if (!entry || !entry->used) return;
    if (entry->type == FD_NETLINK) {
        netlink_slot_release(entry->compat_id);
        return;
    }
    if (entry->type == FD_PIPE && entry->pipe) {
        pipe_t *p = entry->pipe;
        if ((entry->flags & O_ACCMODE) != O_RDONLY) {
            if (__atomic_sub_fetch(&p->write_refs, 1, __ATOMIC_ACQ_REL) <= 0) {
                __atomic_fetch_add(&p->in_seq, 1, __ATOMIC_RELEASE);
                linux_compat_epoll_notify();
            }
        }
        if (__atomic_sub_fetch(&p->ref_count, 1, __ATOMIC_ACQ_REL) <= 0)
            kfree(p);
        entry->pipe = NULL;
    }
}

void linux_compat_retain(int fd) {
    task_t *task = compat_task();
    fd_entry_t *entry = compat_fd(task, fd);
    if (!entry) return;
    if (entry->type == FD_UDP) { (void)net_udp_retain((int)entry->compat_id); return; }
    if (entry->type == FD_NETLINK && entry->compat_id < LINUX_NETLINK_SLOTS) {
        linux_netlink_slot_t *slot = &linux_netlink_slots[entry->compat_id];
        if (slot->used && slot->refs < UINT32_MAX) slot->refs++;
    } else if (entry->type == FD_EVENT && entry->compat_id < LINUX_EVENT_SLOTS) {
        spinlock_acquire(&event_slot_lock);
        event_slot_t *slot = &event_slots[entry->compat_id];
        if (slot->used && slot->refs < UINT32_MAX) slot->refs++;
        spinlock_release(&event_slot_lock);
    } else if (entry->type == FD_EPOLL && entry->compat_id < LINUX_EPOLL_SLOTS) {
        spinlock_acquire(&epoll_slot_lock);
        epoll_slot_t *slot = &epoll_slots[entry->compat_id];
        if (slot->used && slot->refs < UINT32_MAX) slot->refs++;
        spinlock_release(&epoll_slot_lock);
    } else if (entry->type == FD_UNIX &&
               entry->compat_id < UNIX_SOCKET_SLOTS) {
        unix_socket_slot_t *slot = &unix_socket_slots[entry->compat_id];
        if (slot->used && slot->refs < UINT32_MAX) slot->refs++;
    } else if (entry->type == FD_MEMFD &&
               entry->compat_id < LINUX_MEMFD_SLOTS) {
        memfd_slot_t *slot = &memfd_slots[entry->compat_id];
        if (slot->used && slot->refs < UINT32_MAX) slot->refs++;
    } else if (entry->type == FD_INOTIFY &&
               entry->compat_id < LINUX_INOTIFY_SLOTS) {
        inotify_slot_t *slot = &inotify_slots[entry->compat_id];
        if (slot->used && slot->refs < UINT32_MAX)
            __sync_fetch_and_add(&slot->refs, 1);
    } else if (entry->type == FD_PIPE && entry->pipe) {
        /* dup(2)/dup2(2)/F_DUPFD：新 fd 与旧 fd 共享同一个 pipe_t，
         * 必须再记一笔，否则任意一端 close 就把整个管道拆了。 */
        __atomic_add_fetch(&entry->pipe->ref_count, 1, __ATOMIC_ACQ_REL);
        if ((entry->flags & O_ACCMODE) != O_RDONLY)
            __atomic_add_fetch(&entry->pipe->write_refs, 1, __ATOMIC_ACQ_REL);
    }
}

void linux_compat_retain_task(struct task *opaque_task) {
    task_t *task = (task_t *)opaque_task;
    if (!task) return;
    /* fork 出来的子进程 fd 表是 memcpy 复制过来的：从这一刻起这些 fd 的
     * "身份"就换了个进程。登记 inherit（源 = 当前进程），否则崩溃现场只能
     * 看到一个无出处的 fd 号。只登 FD_FILE，避免把环形缓冲冲爆。 */
    {
        task_t *parent = task_current();
        linux_fdid_record_inherit(task,
            parent ? (int)parent->thread_group_id : 0);
    }
    for (int fd = 0; fd < POSIX_MAX_FDS; fd++) {
        fd_entry_t *entry = compat_fd(task, fd);
        if (!entry) continue;
        if (entry->type == FD_NETLINK && entry->compat_id < LINUX_NETLINK_SLOTS) {
            linux_netlink_slot_t *slot = &linux_netlink_slots[entry->compat_id];
            if (slot->used && slot->refs < UINT32_MAX) slot->refs++;
        } else if (entry->type == FD_EVENT && entry->compat_id < LINUX_EVENT_SLOTS) {
            spinlock_acquire(&event_slot_lock);
            event_slot_t *slot = &event_slots[entry->compat_id];
            if (slot->used && slot->refs < UINT32_MAX) slot->refs++;
            spinlock_release(&event_slot_lock);
        } else if (entry->type == FD_EPOLL &&
                   entry->compat_id < LINUX_EPOLL_SLOTS) {
            spinlock_acquire(&epoll_slot_lock);
            epoll_slot_t *slot = &epoll_slots[entry->compat_id];
            if (slot->used && slot->refs < UINT32_MAX) slot->refs++;
            spinlock_release(&epoll_slot_lock);
        } else if (entry->type == FD_UNIX &&
                   entry->compat_id < UNIX_SOCKET_SLOTS) {
            unix_socket_slot_t *slot = &unix_socket_slots[entry->compat_id];
            if (slot->used && slot->refs < UINT32_MAX) slot->refs++;
        } else if (entry->type == FD_MEMFD &&
                   entry->compat_id < LINUX_MEMFD_SLOTS) {
            memfd_slot_t *slot = &memfd_slots[entry->compat_id];
            if (slot->used && slot->refs < UINT32_MAX) slot->refs++;
        } else if (entry->type == FD_INOTIFY &&
                   entry->compat_id < LINUX_INOTIFY_SLOTS) {
            inotify_slot_t *slot = &inotify_slots[entry->compat_id];
            if (slot->used && slot->refs < UINT32_MAX)
                __sync_fetch_and_add(&slot->refs, 1);
        }
    }
}

void linux_compat_release_task(struct task *opaque_task) {
    task_t *task = (task_t *)opaque_task;
    if (!task) return;
    for (int fd = 0; fd < POSIX_MAX_FDS; fd++) {
        fd_entry_t *entry = compat_fd(task, fd);
        if (!entry) continue;
        if (entry->type == FD_NETLINK) {
            netlink_slot_release(entry->compat_id);
        } else if (entry->type == FD_EVENT && entry->compat_id < LINUX_EVENT_SLOTS) {
            spinlock_acquire(&event_slot_lock);
            event_slot_t *slot = &event_slots[entry->compat_id];
            if (slot->used && slot->refs && --slot->refs == 0)
                memset(slot, 0, sizeof(*slot));
            spinlock_release(&event_slot_lock);
        } else if (entry->type == FD_EPOLL &&
                   entry->compat_id < LINUX_EPOLL_SLOTS) {
            epoll_slot_free(entry->compat_id);
        } else if (entry->type == FD_UNIX &&
                   entry->compat_id < UNIX_SOCKET_SLOTS) {
            unix_socket_slot_t *slot = &unix_socket_slots[entry->compat_id];
            if (slot->used && slot->refs && --slot->refs == 0)
                unix_slot_reset(slot);
        } else if (entry->type == FD_MEMFD &&
                   entry->compat_id < LINUX_MEMFD_SLOTS) {
            memfd_slot_t *slot = &memfd_slots[entry->compat_id];
            if (slot->used && slot->refs) slot->refs--;
            memfd_maybe_reset(slot);
        } else if (entry->type == FD_INOTIFY &&
                   entry->compat_id < LINUX_INOTIFY_SLOTS) {
            inotify_slot_t *slot = &inotify_slots[entry->compat_id];
            inotify_slot_release(slot);
        }
    }
}

int linux_compat_poll(linux_pollfd_t *fds, uint32_t count, int timeout_ms) {
    if ((!fds && count) || count > POSIX_MAX_FDS)
        return compat_set_errno(EINVAL);

    task_t *task = compat_task();
    if (!task) return compat_set_errno(ESRCH);
    uint64_t deadline = timeout_deadline(timeout_ms);
    uint32_t spins = 0;
    int poll_5s_logged = 0;

    for (;;) {
        int ready_count = 0;
        int has_net = 0;
        for (uint32_t i = 0; i < count; i++) {
            fds[i].revents = 0;
            if (fds[i].fd < 0) continue;
            fd_entry_t *fe = compat_fd(task, fds[i].fd);
            if (fe && fe->type == FD_SOCKET) has_net = 1;
            uint32_t mask = fd_ready_mask(task, fds[i].fd);
            uint32_t requested = (uint16_t)fds[i].events;
            uint32_t result = mask &
                (requested | LINUX_POLLERR | LINUX_POLLHUP | LINUX_POLLNVAL);
            fds[i].revents = (int16_t)result;
            if (result) ready_count++;
        }
        if (ready_count || timeout_expired(timeout_ms, deadline))
            return ready_count;
        if (!poll_5s_logged && spins == 300 && count > 0 &&
            (strncmp(task->name, "Render", 6) == 0 ||
             strncmp(task->name, "threaded", 8) == 0 ||
             strncmp(task->name, "Ixeris", 6) == 0 ||
             task->id >= 180)) {
            static int poll_5s_budget = 16;
            if (poll_5s_budget > 0) {
                poll_5s_budget--;
                poll_5s_logged = 1;
                fd_entry_t *fe0 = (fds[0].fd >= 0) ? compat_fd(task, fds[0].fd) : NULL;
                uint32_t m0 = (fds[0].fd >= 0) ? fd_ready_mask(task, fds[0].fd) : 0;
                console_puts("[POLL-5S] tid=");
                linux_ipc_put_udec(task->id);
                console_puts(" name=");
                console_puts(task->name);
                console_puts(" to=");
                linux_ipc_put_udec((uint32_t)(timeout_ms < 0 ? 999999 : timeout_ms));
                console_puts(" n=");
                linux_ipc_put_udec(count);
                console_puts(" fd0=");
                linux_ipc_put_udec((uint32_t)(fds[0].fd >= 0 ? fds[0].fd : 0));
                console_puts(" ft=");
                linux_ipc_put_udec(fe0 ? (uint32_t)fe0->type : 99u);
                console_puts(" ev=");
                linux_ipc_put_hex((uint16_t)fds[0].events);
                console_puts(" m=");
                linux_ipc_put_hex(m0);
                if (fe0 && fe0->path[0]) {
                    console_puts(" path=");
                    console_puts(fe0->path);
                }
                console_putchar('\n');
            }
        }
        if (has_net) {
            extern void net_pump(void);
            net_pump();
        }
        if (spins++ < 2) task_yield();
        else task_sleep_ticks(1);
    }
}

int linux_compat_pipe2(int pipefd[2], int flags) {
    if (flags & ~(O_NONBLOCK | O_CLOEXEC))
        return compat_set_errno(EINVAL);
    if (pipe(pipefd) < 0) return -1;
    task_t *task = compat_task();
    if (!task) return compat_set_errno(ESRCH);
    task->fd_table->entries[pipefd[0]].flags |= flags;
    task->fd_table->entries[pipefd[1]].flags |= flags;
    return 0;
}

int linux_compat_eventfd2(uint32_t initial_value, int flags) {
    if (flags & ~(LINUX_EFD_SEMAPHORE | LINUX_EFD_NONBLOCK |
                  LINUX_EFD_CLOEXEC))
        return compat_set_errno(EINVAL);

    spinlock_acquire(&event_slot_lock);
    for (uint32_t i = 0; i < LINUX_EVENT_SLOTS; i++) {
        if (event_slots[i].used) continue;
        memset(&event_slots[i], 0, sizeof(event_slots[i]));
        event_slots[i].refs = 1;
        __atomic_store_n(&event_slots[i].value, initial_value, __ATOMIC_RELAXED);
        event_slots[i].flags = flags;
        event_slots[i].used = 1;
        int fd = compat_fd_alloc(compat_task(), FD_EVENT, i, flags | O_RDWR);
        if (fd < 0) memset(&event_slots[i], 0, sizeof(event_slots[i]));
        spinlock_release(&event_slot_lock);
        return fd;
    }
    spinlock_release(&event_slot_lock);
    console_puts("[COMPAT-FULL] event_slots\n");
    return compat_set_errno(ENFILE);
}

int linux_compat_epoll_create1(int flags) {
    if (flags & ~O_CLOEXEC) return compat_set_errno(EINVAL);
    size_t pages = epoll_watch_pages();
    uint64_t phys = pmm_alloc_blocks(pages);
    if (!phys) return compat_set_errno(ENOMEM);
    epoll_watch_t *watches = (epoll_watch_t *)(uintptr_t)phys;
    memset(watches, 0, pages * PAGE_SIZE);

    uint32_t slot_id = LINUX_EPOLL_SLOTS;
    spinlock_acquire(&epoll_slot_lock);
    for (uint32_t i = 0; i < LINUX_EPOLL_SLOTS; i++) {
        if (epoll_slots[i].used) continue;
        memset(&epoll_slots[i], 0, sizeof(epoll_slots[i]));
        epoll_slots[i].refs = 1;
        epoll_slots[i].watch_count = 0;
        epoll_slots[i].watches = watches;
        __atomic_store_n(&epoll_slots[i].used, 1, __ATOMIC_RELEASE);
        slot_id = i;
        break;
    }
    spinlock_release(&epoll_slot_lock);
    if (slot_id >= LINUX_EPOLL_SLOTS) {
        pmm_free_blocks(phys, pages);
        console_puts("[COMPAT-FULL] epoll_slots\n");
        return compat_set_errno(ENFILE);
    }
    int fd = compat_fd_alloc(compat_task(), FD_EPOLL, slot_id, flags | O_RDWR);
    if (fd < 0)
        epoll_slot_free(slot_id);
    return fd;
}

int linux_compat_epoll_ctl(int epfd, int operation, int fd,
                           const linux_epoll_event_t *event) {
    task_t *task = compat_task();
    epoll_slot_t *epoll = epoll_for_fd(task, epfd);
    if (!epoll) return compat_set_errno(EBADF);
    if (epfd == fd) return compat_set_errno(EINVAL);
    if (!compat_fd(task, fd) && fd > 2) return compat_set_errno(EBADF);
    if (operation != LINUX_EPOLL_CTL_DEL && !event)
        return compat_set_errno(EFAULT);

    spinlock_acquire(&epoll->watch_lock);
    if (!epoll->watches) {
        spinlock_release(&epoll->watch_lock);
        return compat_set_errno(EBADF);
    }
    int found = -1;
    for (int i = 0; i < epoll->watch_count; i++) {
        if (epoll->watches[i].used && epoll->watches[i].fd == fd) {
            found = i;
            break;
        }
    }

    int rc = 0;
    if (operation == LINUX_EPOLL_CTL_ADD) {
        if (found >= 0) {
            /* Update in-place in case fd was closed and reused without EPOLL_CTL_DEL */
            epoll_watch_t *w = &epoll->watches[found];
            w->used = 1;
            w->fd = fd;
            w->event = *event;
            w->last_mask = 0;
            w->last_in_seq = 0;
            w->last_out_seq = 0;
            w->oneshot_done = 0;
        } else if (epoll->watch_count >= (int)LINUX_EPOLL_WATCHES) {
            rc = compat_set_errno(ENOSPC);
        } else {
            epoll_watch_t *w = &epoll->watches[epoll->watch_count++];
            w->used = 1;
            w->fd = fd;
            w->event = *event;
            w->last_mask = 0;
            w->last_in_seq = 0;
            w->last_out_seq = 0;
            w->oneshot_done = 0;
        }
    } else if (operation == LINUX_EPOLL_CTL_MOD) {
        if (found < 0) {
            rc = compat_set_errno(ENOENT);
        } else {
            epoll_watch_t *w = &epoll->watches[found];
            w->event = *event;
            w->last_mask = 0;
            w->last_in_seq = 0;
            w->last_out_seq = 0;
            w->oneshot_done = 0;
        }
    } else if (operation == LINUX_EPOLL_CTL_DEL) {
        if (found < 0) {
            rc = compat_set_errno(ENOENT);
        } else {
            epoll->watch_count--;
            if (found < epoll->watch_count)
                epoll->watches[found] = epoll->watches[epoll->watch_count];
            memset(&epoll->watches[epoll->watch_count], 0,
                   sizeof(epoll->watches[epoll->watch_count]));
        }
    } else {
        rc = compat_set_errno(EINVAL);
    }
    spinlock_release(&epoll->watch_lock);
    return rc;
}

int linux_compat_epoll_wait(int epfd, linux_epoll_event_t *events,
                            int max_events, int timeout_ms) {
    if (!events) return compat_set_errno(EFAULT);
    if (max_events <= 0 || max_events > POSIX_MAX_FDS)
        return compat_set_errno(EINVAL);

    task_t *task = compat_task();
    epoll_slot_t *epoll = epoll_for_fd(task, epfd);
    if (!epoll) return compat_set_errno(EBADF);
    uint64_t deadline = timeout_deadline(timeout_ms);
    uint32_t spins = 0;
    uint32_t my_tid = task ? task->id : 0;

    for (;;) {
        int count = 0;
        int has_net = 0;
        uint64_t epoch_before = __atomic_load_n(&g_epoll_io_epoch, __ATOMIC_ACQUIRE);
        int offset = 0;

        for (;;) {
            epoll_watch_t batch[64];
            int batch_n = 0;
            spinlock_acquire(&epoll->watch_lock);
            int total = epoll->watches ? epoll->watch_count : 0;
            if (offset < total) {
                batch_n = total - offset;
                if (batch_n > 64) batch_n = 64;
                memcpy(batch, &epoll->watches[offset],
                       (size_t)batch_n * sizeof(epoll_watch_t));
            }
            spinlock_release(&epoll->watch_lock);
            if (batch_n == 0) break;

            uint32_t obs_mask[64];
            uint32_t obs_in[64];
            uint32_t obs_out[64];
            uint8_t obs_oneshot[64];
            uint8_t obs_dirty[64];

            for (int i = 0; i < batch_n; i++) {
                obs_dirty[i] = 0;
                if (!batch[i].used || batch[i].oneshot_done) continue;
                if (count >= max_events) break;

                uint32_t in_seq = 0, out_seq = 0;
                fd_io_seq(task, batch[i].fd, &in_seq, &out_seq);
                uint32_t mask = fd_ready_mask(task, batch[i].fd);
                uint32_t result = mask &
                    (batch[i].event.events | LINUX_POLLERR | LINUX_POLLHUP);

                int listener_ready = 0;
                fd_entry_t *watched_entry = compat_fd(task, batch[i].fd);
                if (watched_entry && watched_entry->type == FD_SOCKET)
                    has_net = 1;
                if (watched_entry && watched_entry->type == FD_UNIX) {
                    unix_socket_slot_t *watched_socket = unix_for_fd(task, batch[i].fd);
                    if (watched_socket && watched_socket->listening) {
                        if (watched_socket->bind_any) has_net = 1;
                        listener_ready =
                            hbos_accept_queue_count(&watched_socket->pending) > 0 ||
                            (watched_socket->bind_any &&
                             net_tcp_listen_ready(watched_socket->local_port));
                    }
                }
                if (!listener_ready)
                    result = epoll_edge_filter(result, &batch[i], in_seq, out_seq);
                int oneshot_done =
                    (result && (batch[i].event.events & LINUX_EPOLLONESHOT)) ? 1 : 0;
                if (mask != batch[i].last_mask || in_seq != batch[i].last_in_seq ||
                    out_seq != batch[i].last_out_seq || oneshot_done) {
                    obs_mask[i] = mask;
                    obs_in[i] = in_seq;
                    obs_out[i] = out_seq;
                    obs_oneshot[i] = (uint8_t)oneshot_done;
                    obs_dirty[i] = 1;
                }
                if (result) {
                    events[count] = batch[i].event;
                    events[count].events = result;
                    count++;
                }
            }

            spinlock_acquire(&epoll->watch_lock);
            if (epoll->watches) {
                for (int i = 0; i < batch_n; i++) {
                    if (!obs_dirty[i]) continue;
                    int idx = offset + i;
                    if (idx < epoll->watch_count &&
                        epoll->watches[idx].used &&
                        epoll->watches[idx].fd == batch[i].fd) {
                        epoll_watch_t *w = &epoll->watches[idx];
                        w->last_mask = obs_mask[i];
                        w->last_in_seq = obs_in[i];
                        w->last_out_seq = obs_out[i];
                        if (obs_oneshot[i]) w->oneshot_done = 1;
                    } else {
                        for (int k = 0; k < epoll->watch_count; k++) {
                            if (epoll->watches[k].used &&
                                epoll->watches[k].fd == batch[i].fd) {
                                epoll->watches[k].last_mask = obs_mask[i];
                                epoll->watches[k].last_in_seq = obs_in[i];
                                epoll->watches[k].last_out_seq = obs_out[i];
                                if (obs_oneshot[i]) epoll->watches[k].oneshot_done = 1;
                                break;
                            }
                        }
                    }
                }
            }
            spinlock_release(&epoll->watch_lock);

            offset += batch_n;
            if (count >= max_events || offset >= total) break;
        }

        if (count || timeout_expired(timeout_ms, deadline)) return count;
        if (has_net) {
            extern void net_pump(void);
            net_pump();
            if (__atomic_load_n(&g_epoll_io_epoch, __ATOMIC_ACQUIRE) != epoch_before)
                continue;
        }
        if (spins++ < 2U) {
            if (__atomic_load_n(&g_epoll_io_epoch, __ATOMIC_ACQUIRE) != epoch_before)
                continue;
            extern void task_yield_if_runnable(void);
            task_yield_if_runnable();
            continue;
        }

        int wslot = -1;
        if (my_tid) {
            for (uint32_t i = 0; i < LINUX_EPOLL_WAITERS; i++) {
                uint32_t exp = 0;
                if (__atomic_compare_exchange_n(&g_epoll_waiters[i], &exp, my_tid, 0,
                                                __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                    wslot = (int)i;
                    break;
                }
            }
        }
        if (__atomic_load_n(&g_epoll_io_epoch, __ATOMIC_ACQUIRE) == epoch_before)
            task_sleep_ticks(1);
        if (wslot >= 0)
            __atomic_store_n(&g_epoll_waiters[wslot], 0, __ATOMIC_RELEASE);
    }
}

int linux_compat_inotify_init1(int flags) {
    if (flags & ~(LINUX_IN_NONBLOCK | LINUX_IN_CLOEXEC))
        return compat_set_errno(EINVAL);
    inotify_lock_enter();
    for (uint32_t i = 0; i < LINUX_INOTIFY_SLOTS; i++) {
        if (inotify_slots[i].used) continue;
        inotify_slot_t *slot = &inotify_slots[i];
        memset(slot, 0, sizeof(*slot));
        slot->used = 1;
        slot->refs = 1;
        slot->flags = flags;
        slot->next_descriptor = 1;
        __sync_fetch_and_add(&inotify_active_slots, 1);
        int fd = compat_fd_alloc(compat_task(), FD_INOTIFY, i,
                                 flags | O_RDONLY);
        if (fd < 0) {
            memset(slot, 0, sizeof(*slot));
            __sync_fetch_and_sub(&inotify_active_slots, 1);
        }
        inotify_lock_leave();
        return fd;
    }
    inotify_lock_leave();
    console_puts("[COMPAT-FULL] inotify_slots\n");
    return compat_set_errno(ENFILE);
}

int linux_compat_inotify_add_watch(int fd, const char *path, uint32_t mask) {
    if (!path) return compat_set_errno(EFAULT);
    uint32_t valid = LINUX_IN_ALL_EVENTS | LINUX_IN_MODIFIERS;
    if ((mask & ~valid) || !(mask & LINUX_IN_ALL_EVENTS))
        return compat_set_errno(EINVAL);

    char cwd[VFS_MAX_NAME];
    char full[VFS_MAX_NAME];
    if (!getcwd(cwd, sizeof(cwd))) strcpy(cwd, "/");
    if (vfs_resolve_path(cwd, path, full, sizeof(full)) < 0)
        return compat_set_errno(EINVAL);
    vfs_node_t *node = vfs_lookup(full);
    if (!node) return compat_set_errno(ENOENT);
    if ((mask & LINUX_IN_ONLYDIR) && node->type != VFS_NODE_DIR)
        return compat_set_errno(ENOTDIR);

    inotify_lock_enter();
    inotify_slot_t *slot = inotify_for_fd(compat_task(), fd);
    if (!slot) {
        inotify_lock_leave();
        return compat_set_errno(EBADF);
    }
    int empty = -1;
    for (int i = 0; i < LINUX_INOTIFY_WATCHES; i++) {
        inotify_watch_t *watch = &slot->watches[i];
        if (!watch->used) {
            if (empty < 0) empty = i;
            continue;
        }
        if (strcmp(watch->path, full) != 0) continue;
        if (mask & LINUX_IN_MASK_CREATE) {
            inotify_lock_leave();
            return compat_set_errno(EEXIST);
        }
        if (mask & LINUX_IN_MASK_ADD)
            watch->mask |= mask & ~LINUX_IN_MASK_ADD;
        else
            watch->mask = mask;
        int descriptor = watch->descriptor;
        inotify_lock_leave();
        return descriptor;
    }
    if (empty < 0) {
        inotify_lock_leave();
        return compat_set_errno(ENOSPC);
    }
    inotify_watch_t *watch = &slot->watches[empty];
    memset(watch, 0, sizeof(*watch));
    watch->used = 1;
    watch->descriptor = slot->next_descriptor++;
    if (slot->next_descriptor <= 0) slot->next_descriptor = 1;
    watch->is_directory = node->type == VFS_NODE_DIR;
    watch->mask = mask;
    strcpy(watch->path, full);
    int descriptor = watch->descriptor;
    inotify_lock_leave();
    return descriptor;
}

int linux_compat_inotify_rm_watch(int fd, int watch_descriptor) {
    inotify_lock_enter();
    inotify_slot_t *slot = inotify_for_fd(compat_task(), fd);
    if (!slot) {
        inotify_lock_leave();
        return compat_set_errno(EBADF);
    }
    for (int i = 0; i < LINUX_INOTIFY_WATCHES; i++) {
        inotify_watch_t *watch = &slot->watches[i];
        if (!watch->used || watch->descriptor != watch_descriptor) continue;
        inotify_queue(slot, watch->descriptor, LINUX_IN_IGNORED, 0, NULL);
        memset(watch, 0, sizeof(*watch));
        inotify_lock_leave();
        return 0;
    }
    inotify_lock_leave();
    return compat_set_errno(EINVAL);
}

void linux_compat_inotify_notify(const char *path, uint32_t mask,
                                 int is_directory) {
    if (!inotify_active_slots || !path || path[0] != '/') return;
    char parent[VFS_MAX_NAME];
    const char *name = strrchr(path, '/');
    if (!name) return;
    if (name == path) {
        strcpy(parent, "/");
    } else {
        size_t length = (size_t)(name - path);
        if (length >= sizeof(parent)) return;
        memcpy(parent, path, length);
        parent[length] = '\0';
    }
    name++;
    uint32_t exact_mask = mask | (is_directory ? LINUX_IN_ISDIR : 0);
    uint32_t parent_mask =
        (mask == LINUX_IN_DELETE_SELF ? LINUX_IN_DELETE : mask) |
        (is_directory ? LINUX_IN_ISDIR : 0);

    inotify_lock_enter();
    for (int slot_index = 0; slot_index < LINUX_INOTIFY_SLOTS;
         slot_index++) {
        inotify_slot_t *slot = &inotify_slots[slot_index];
        if (!slot->used) continue;
        for (int watch_index = 0; watch_index < LINUX_INOTIFY_WATCHES;
             watch_index++) {
            inotify_watch_t *watch = &slot->watches[watch_index];
            if (!watch->used) continue;
            uint32_t delivered_mask = 0;
            const char *delivered_name = NULL;
            if (strcmp(watch->path, path) == 0) {
                delivered_mask = exact_mask;
            } else if (watch->is_directory &&
                       strcmp(watch->path, parent) == 0) {
                delivered_mask = parent_mask;
                delivered_name = name;
            }
            if (!(watch->mask & delivered_mask & LINUX_IN_ALL_EVENTS))
                continue;
            int descriptor = watch->descriptor;
            inotify_queue(slot, descriptor, delivered_mask, 0,
                          delivered_name);
            int remove = (watch->mask & LINUX_IN_ONESHOT) ||
                         (delivered_mask & LINUX_IN_DELETE_SELF);
            if (remove) {
                inotify_queue(slot, descriptor, LINUX_IN_IGNORED, 0, NULL);
                memset(watch, 0, sizeof(*watch));
            }
        }
    }
    inotify_lock_leave();
}

static int inotify_split_path(const char *path, char parent[VFS_MAX_NAME],
                              const char **name) {
    if (!path || path[0] != '/' || !name) return -1;
    const char *slash = strrchr(path, '/');
    if (!slash) return -1;
    if (slash == path) {
        strcpy(parent, "/");
    } else {
        size_t length = (size_t)(slash - path);
        if (length >= VFS_MAX_NAME) return -1;
        memcpy(parent, path, length);
        parent[length] = '\0';
    }
    *name = slash + 1;
    return 0;
}

static int inotify_path_in_tree(const char *path, const char *root) {
    size_t length = strlen(root);
    return strcmp(path, root) == 0 ||
           (strncmp(path, root, length) == 0 && path[length] == '/');
}

void linux_compat_inotify_move(const char *old_path, const char *new_path,
                               int is_directory) {
    if (!inotify_active_slots || !old_path || !new_path) return;
    char old_parent[VFS_MAX_NAME];
    char new_parent[VFS_MAX_NAME];
    const char *old_name;
    const char *new_name;
    if (inotify_split_path(old_path, old_parent, &old_name) < 0 ||
        inotify_split_path(new_path, new_parent, &new_name) < 0)
        return;
    uint32_t cookie = __sync_add_and_fetch(&inotify_next_cookie, 1);
    if (!cookie) cookie = __sync_add_and_fetch(&inotify_next_cookie, 1);
    uint32_t directory_bit = is_directory ? LINUX_IN_ISDIR : 0;
    size_t old_length = strlen(old_path);

    inotify_lock_enter();
    for (int slot_index = 0; slot_index < LINUX_INOTIFY_SLOTS;
         slot_index++) {
        inotify_slot_t *slot = &inotify_slots[slot_index];
        if (!slot->used) continue;
        for (int watch_index = 0; watch_index < LINUX_INOTIFY_WATCHES;
             watch_index++) {
            inotify_watch_t *watch = &slot->watches[watch_index];
            if (!watch->used) continue;
            int exact_move = strcmp(watch->path, old_path) == 0;
            int follows_tree = exact_move ||
                (is_directory && inotify_path_in_tree(watch->path,
                                                       old_path));
            if (exact_move) {
                if (watch->mask & LINUX_IN_MOVE_SELF)
                    inotify_queue(slot, watch->descriptor,
                                  LINUX_IN_MOVE_SELF | directory_bit,
                                  0, NULL);
                if ((watch->mask & LINUX_IN_ONESHOT) &&
                    (watch->mask & LINUX_IN_MOVE_SELF)) {
                    inotify_queue(slot, watch->descriptor,
                                  LINUX_IN_IGNORED, 0, NULL);
                    memset(watch, 0, sizeof(*watch));
                    continue;
                }
            }
            if (follows_tree) {
                const char *suffix = watch->path + old_length;
                char rewritten[VFS_MAX_NAME];
                if (strlen(new_path) + strlen(suffix) < sizeof(rewritten)) {
                    strcpy(rewritten, new_path);
                    strcat(rewritten, suffix);
                    strcpy(watch->path, rewritten);
                }
            }
            if (watch->is_directory &&
                strcmp(watch->path, old_parent) == 0 &&
                (watch->mask & LINUX_IN_MOVED_FROM)) {
                int descriptor = watch->descriptor;
                inotify_queue(slot, descriptor,
                              LINUX_IN_MOVED_FROM | directory_bit,
                              cookie, old_name);
                if (watch->mask & LINUX_IN_ONESHOT) {
                    inotify_queue(slot, descriptor,
                                  LINUX_IN_IGNORED, 0, NULL);
                    memset(watch, 0, sizeof(*watch));
                    continue;
                }
            }
            if (watch->used && watch->is_directory &&
                strcmp(watch->path, new_parent) == 0 &&
                (watch->mask & LINUX_IN_MOVED_TO)) {
                int descriptor = watch->descriptor;
                inotify_queue(slot, descriptor,
                              LINUX_IN_MOVED_TO | directory_bit,
                              cookie, new_name);
                if (watch->mask & LINUX_IN_ONESHOT) {
                    inotify_queue(slot, descriptor,
                                  LINUX_IN_IGNORED, 0, NULL);
                    memset(watch, 0, sizeof(*watch));
                }
            }
        }
    }
    inotify_lock_leave();
}

void linux_compat_inotify_replace_target(const char *path,
                                         int is_directory) {
    if (!inotify_active_slots || !path) return;
    uint32_t mask = LINUX_IN_DELETE_SELF |
                    (is_directory ? LINUX_IN_ISDIR : 0);
    inotify_lock_enter();
    for (int slot_index = 0; slot_index < LINUX_INOTIFY_SLOTS;
         slot_index++) {
        inotify_slot_t *slot = &inotify_slots[slot_index];
        if (!slot->used) continue;
        for (int watch_index = 0; watch_index < LINUX_INOTIFY_WATCHES;
             watch_index++) {
            inotify_watch_t *watch = &slot->watches[watch_index];
            if (!watch->used || strcmp(watch->path, path) != 0) continue;
            int descriptor = watch->descriptor;
            if (watch->mask & LINUX_IN_DELETE_SELF)
                inotify_queue(slot, descriptor, mask, 0, NULL);
            inotify_queue(slot, descriptor, LINUX_IN_IGNORED, 0, NULL);
            memset(watch, 0, sizeof(*watch));
        }
    }
    inotify_lock_leave();
}

static int cpu_has_rdrand(void) {
    uint32_t eax = 1, ebx, ecx, edx;
    __asm__ volatile("cpuid"
                     : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));
    (void)ebx;
    (void)edx;
    return (ecx & (1U << 30)) != 0;
}

static int random_u64(uint64_t *value) {
    for (int retry = 0; retry < 10; retry++) {
        unsigned char ok;
        __asm__ volatile("rdrand %0; setc %1"
                         : "=r"(*value), "=qm"(ok));
        if (ok) return 0;
    }
    return -1;
}

long linux_compat_getrandom(void *buffer, size_t count, unsigned int flags) {
    if (!buffer && count) return -EFAULT;
    if (flags & ~(LINUX_GRND_NONBLOCK | LINUX_GRND_RANDOM)) return -EINVAL;
    if (!cpu_has_rdrand()) return -ENOSYS;

    uint8_t *out = (uint8_t *)buffer;
    size_t done = 0;
    while (done < count) {
        uint64_t word;
        if (random_u64(&word) < 0) return done ? (long)done : -EAGAIN;
        size_t take = count - done;
        if (take > sizeof(word)) take = sizeof(word);
        memcpy(out + done, &word, take);
        done += take;
    }
    return (long)done;
}

int linux_compat_unix_socket(int type, int protocol) {
    int base_type = type & LINUX_SOCK_TYPE_MASK;
    int flags = type & (LINUX_SOCK_NONBLOCK | LINUX_SOCK_CLOEXEC);
    if (protocol != 0) return compat_set_errno(EPROTONOSUPPORT);
    /* SOCK_SEQPACKET(5)：Chromium 的 crashpad / Mojo 通道用它在父子进程间
     * 传消息边界。HBOS 的 unix socket 是字节流实现，没有保序消息语义，
     * 但按 STREAM 处理可以正常收发（对端也是本内核的实现，边界由上层
     * 的长度前缀维系）。直接拒绝会让 Chromium 在 crash handler 初始化时
     * CHECK 失败退出（错误码 94=ESOCKTNOSUPPORT）。 */
    if (base_type == LINUX_SOCK_SEQPACKET)
        base_type = LINUX_SOCK_STREAM;
    if (base_type != LINUX_SOCK_STREAM)
        return compat_set_errno(ESOCKTNOSUPPORT);
    if (type & ~(LINUX_SOCK_TYPE_MASK | LINUX_SOCK_NONBLOCK |
                 LINUX_SOCK_CLOEXEC))
        return compat_set_errno(EINVAL);

    unix_socket_slot_t *slot = unix_slot_alloc(base_type, flags);
    if (!slot) return compat_set_errno(ENFILE);
    int index = unix_slot_index(slot);
    int fd = compat_fd_alloc(compat_task(), FD_UNIX, (uint32_t)index,
                             O_RDWR | flags);
    if (fd < 0) {
        unix_slot_reset(slot);
        return -1;
    }
    slot->refs = 1;
    return fd;
}

int linux_compat_unix_socketpair(int type, int protocol, int pair[2]) {
    if (!pair) return compat_set_errno(EFAULT);
    pair[0] = -1;
    pair[1] = -1;
    int first = linux_compat_unix_socket(type, protocol);
    if (first < 0) return -1;
    int second = linux_compat_unix_socket(type, protocol);
    if (second < 0) {
        (void)linux_compat_close(first);
        task_t *task = compat_task();
        if (task && task->fd_table)
            memset(&task->fd_table->entries[first], 0,
                   sizeof(task->fd_table->entries[first]));
        return -1;
    }

    task_t *task = compat_task();
    unix_socket_slot_t *a = unix_for_fd(task, first);
    unix_socket_slot_t *b = unix_for_fd(task, second);
    if (!a || !b) return compat_set_errno(EIO);
    a->peer = unix_slot_index(b);
    b->peer = unix_slot_index(a);
    pair[0] = first;
    pair[1] = second;
    return 0;
}

int linux_compat_unix_bind(int fd, const void *address, size_t length) {
    unix_socket_slot_t *slot = unix_for_fd(compat_task(), fd);
    if (!slot) return compat_set_errno(EBADF);
    if (slot->address_length) return compat_set_errno(EINVAL);

    uint8_t path[UNIX_PATH_MAX];
    uint16_t path_length = 0;
    if (unix_address_copy(path, &path_length, address, length) < 0)
        return -1;
    spinlock_acquire(&unix_slot_lock);
    for (int i = 0; i < UNIX_SOCKET_SLOTS; i++) {
        unix_socket_slot_t *other = &unix_socket_slots[i];
        if (!other->used || !other->address_length) continue;
        if (unix_address_equal(other, path, path_length)) {
            if (slot->reuseport && other->reuseport) continue;
            spinlock_release(&unix_slot_lock);
            return compat_set_errno(EADDRINUSE);
        }
    }
    memcpy(slot->address, path, path_length);
    slot->address_length = path_length;
    spinlock_release(&unix_slot_lock);
    return 0;
}

int linux_compat_unix_listen(int fd, int backlog) {
    unix_socket_slot_t *slot = unix_for_fd(compat_task(), fd);
    if (!slot) return compat_set_errno(EBADF);
    if (!slot->address_length) return compat_set_errno(EDESTADDRREQ);
    if (slot->peer >= 0) return compat_set_errno(EINVAL);
    if (backlog < 0) return compat_set_errno(EINVAL);
    if (backlog == 0) backlog = 1;
    if (backlog > (int)HBOS_SOCKET_BACKLOG) backlog = (int)HBOS_SOCKET_BACKLOG;
    hbos_accept_queue_set_limit(&slot->pending, (uint16_t)backlog);
    slot->listening = 1;
    if (slot->bind_any && net_primary_ip() != 0)
        (void)net_tcp_listen(slot->local_port);
    return 0;
}

int linux_compat_unix_connect(int fd, const void *address, size_t length) {
    unix_socket_slot_t *client = unix_for_fd(compat_task(), fd);
    if (!client) return compat_set_errno(EBADF);
    if (client->peer >= 0) return compat_set_errno(EISCONN);

    uint8_t path[UNIX_PATH_MAX];
    uint16_t path_length = 0;
    if (unix_address_copy(path, &path_length, address, length) < 0)
        return -1;

    int listener_idx = -1;
    spinlock_acquire(&unix_slot_lock);
    int matches[16];
    int match_count = 0;
    for (int i = 0; i < UNIX_SOCKET_SLOTS; i++) {
        unix_socket_slot_t *candidate = &unix_socket_slots[i];
        if (!candidate->used || !candidate->listening) continue;
        if (unix_address_equal(candidate, path, path_length)) {
            if (match_count < 16) matches[match_count++] = i;
            if (!candidate->reuseport) break;
        }
    }
    if (match_count > 0) {
        uint32_t pick = (match_count == 1)
            ? 0U
            : (__atomic_fetch_add(&g_reuseport_rr, 1U, __ATOMIC_RELAXED) %
               (uint32_t)match_count);
        listener_idx = matches[pick];
    }
    spinlock_release(&unix_slot_lock);
    if (listener_idx < 0) return compat_set_errno(ECONNREFUSED);

    unix_socket_slot_t *server =
        unix_slot_alloc(LINUX_SOCK_STREAM, unix_socket_slots[listener_idx].flags);
    if (!server) return compat_set_errno(ENFILE);
    int client_index = unix_slot_index(client);
    int server_index = unix_slot_index(server);

    spinlock_acquire(&unix_slot_lock);
    unix_socket_slot_t *listener = &unix_socket_slots[listener_idx];
    if (!listener->used || !listener->listening ||
        !unix_address_equal(listener, path, path_length)) {
        spinlock_release(&unix_slot_lock);
        unix_slot_reset(server);
        return compat_set_errno(ECONNREFUSED);
    }
    server->owner_pid = listener->owner_pid;
    memcpy(server->address, listener->address, listener->address_length);
    server->address_length = listener->address_length;
    server->loopback = client->loopback;
    server->local_port = listener->local_port;
    server->peer_port = client->local_port;
    client->peer = server_index;
    client->peer_port = listener->local_port;
    server->peer = client_index;
    if (hbos_accept_queue_push(&listener->pending,
                                    (uint16_t)server_index) < 0) {
        spinlock_release(&unix_slot_lock);
        client->peer = -1;
        unix_slot_reset(server);
        return compat_set_errno(EAGAIN);
    }
    __atomic_fetch_add(&listener->in_seq, 1, __ATOMIC_RELEASE);
    spinlock_release(&unix_slot_lock);
    linux_compat_epoll_notify();
    return 0;
}

int linux_compat_unix_accept(int fd, void *address, uint32_t *length) {
    unix_socket_slot_t *listener = unix_for_fd(compat_task(), fd);
    if (!listener) return compat_set_errno(EBADF);
    if (!listener->listening) return compat_set_errno(EINVAL);

    uint16_t queued_slot;
    while (hbos_accept_queue_pop(&listener->pending, &queued_slot) < 0) {
        fd_entry_t *entry = compat_fd(compat_task(), fd);
        if ((entry && (entry->flags & O_NONBLOCK)) ||
            (listener->flags & LINUX_SOCK_NONBLOCK))
            return compat_set_errno(EAGAIN);
        task_yield();
        if (!listener->used) return compat_set_errno(EBADF);
    }
    int server_index = (int)queued_slot;
    __atomic_fetch_add(&listener->in_seq, 1, __ATOMIC_RELEASE);
    uint32_t pending = hbos_accept_queue_count(&listener->pending);
    if (listener->local_port == 443)
        bili_listener_debug("accept", -1, fd, server_index,
                            pending, 0,
                            listener->local_port, listener->peer_port);
    if (listener->loopback)
        loopback_debug("accept", fd, (int)pending,
                       listener->local_port, listener->peer_port);
    if (server_index < 0 || server_index >= UNIX_SOCKET_SLOTS ||
        !unix_socket_slots[server_index].used)
        return compat_set_errno(ECONNABORTED);

    int accepted = compat_fd_alloc(
        compat_task(), FD_UNIX, (uint32_t)server_index,
        O_RDWR | (listener->flags &
                  (LINUX_SOCK_NONBLOCK | LINUX_SOCK_CLOEXEC)));
    if (accepted < 0) {
        unix_slot_reset(&unix_socket_slots[server_index]);
        return -1;
    }
    unix_socket_slots[server_index].refs = 1;
    if (address || length) {
        if (!address || !length) {
            (void)linux_compat_close(accepted);
            task_t *task = compat_task();
            if (task && task->fd_table)
                memset(&task->fd_table->entries[accepted], 0,
                       sizeof(task->fd_table->entries[accepted]));
            return compat_set_errno(EFAULT);
        }
        unix_socket_slot_t *server = &unix_socket_slots[server_index];
        if (server->loopback) {
            uint32_t available = *length;
            uint8_t peer_address[16];
            loopback_sockaddr(peer_address, server->peer_port);
            if (available) memcpy(address, peer_address,
                                  available < sizeof(peer_address) ?
                                  available : sizeof(peer_address));
            *length = sizeof(peer_address);
            return accepted;
        }
        unix_socket_slot_t *peer = server->peer >= 0 &&
            server->peer < UNIX_SOCKET_SLOTS ?
            &unix_socket_slots[server->peer] : NULL;
        if (!peer || unix_address_export(peer, address, length) < 0) {
            (void)linux_compat_close(accepted);
            task_t *task = compat_task();
            if (task && task->fd_table)
                memset(&task->fd_table->entries[accepted], 0,
                       sizeof(task->fd_table->entries[accepted]));
            return -1;
        }
    }
    return accepted;
}

static void loopback_sockaddr(uint8_t address[16], uint16_t port) {
    memset(address, 0, 16);
    uint16_t family = 2;
    memcpy(address, &family, sizeof(family));
    address[2] = (uint8_t)(port >> 8);
    address[3] = (uint8_t)port;
    address[4] = 127;
    address[7] = 1;
}

static int loopback_unix_address(uint16_t port, uint8_t address[64],
                                 uint32_t *length) {
    static const char prefix[] = "hbos-tcp4:";
    char digits[5];
    uint32_t count = 0;
    do {
        digits[count++] = (char)('0' + port % 10);
        port = (uint16_t)(port / 10);
    } while (port && count < sizeof(digits));
    uint32_t path_len = 1 + sizeof(prefix) - 1 + count;
    if (path_len + sizeof(uint16_t) > 64) return -1;
    memset(address, 0, 64);
    uint16_t family = LINUX_AF_UNIX;
    memcpy(address, &family, sizeof(family));
    memcpy(address + sizeof(family) + 1, prefix, sizeof(prefix) - 1);
    for (uint32_t i = 0; i < count; i++)
        address[sizeof(family) + sizeof(prefix) + i] = digits[count - i - 1];
    *length = (uint32_t)(sizeof(family) + path_len);
    return 0;
}

static unix_socket_slot_t *loopback_convert_fd(int fd) {
    task_t *task = compat_task();
    fd_entry_t *entry = compat_fd(task, fd);
    if (!entry) {
        compat_set_errno(EBADF);
        return NULL;
    }
    if (entry->type == FD_UNIX) {
        unix_socket_slot_t *slot = unix_for_fd(task, fd);
        if (slot && slot->loopback) return slot;
        compat_set_errno(EINVAL);
        return NULL;
    }
    if (entry->type != FD_SOCKET) {
        compat_set_errno(ENOTSOCK);
        return NULL;
    }
    unix_socket_slot_t *slot = unix_slot_alloc(
        LINUX_SOCK_STREAM,
        (entry->flags & O_NONBLOCK) ? LINUX_SOCK_NONBLOCK : 0);
    if (!slot) {
        compat_set_errno(ENFILE);
        return NULL;
    }
    int index = unix_slot_index(slot);
    slot->refs = 1;
    slot->loopback = 1;
    slot->local_port = entry->local_port;
    slot->reuseport = (entry->sock_opts & FD_SOCK_REUSEPORT) != 0;
    slot->bind_any = (entry->sock_opts & FD_SOCK_BIND_ANY) != 0;
    entry->type = FD_UNIX;
    entry->compat_id = (uint32_t)index;
    entry->node = NULL;
    return slot;
}

int linux_compat_loopback_bind(int fd, uint16_t port) {
    unix_socket_slot_t *slot = loopback_convert_fd(fd);
    if (!slot) return -1;
    if (slot->address_length) return compat_set_errno(EINVAL);
    uint8_t address[64];
    uint32_t length;
    if (loopback_unix_address(port, address, &length) < 0)
        return compat_set_errno(EINVAL);
    if (linux_compat_unix_bind(fd, address, length) < 0) return -1;
    slot->loopback = 1;
    slot->local_port = port;
    return 0;
}

int linux_compat_loopback_connect(int fd, uint16_t port) {
    unix_socket_slot_t *slot = loopback_convert_fd(fd);
    if (!slot) return -1;
    if (!slot->local_port) {
        static uint16_t next_port = 49152;
        slot->local_port = next_port++;
        if (next_port < 49152) next_port = 49152;
    }
    slot->loopback = 1;
    slot->peer_port = port;
    uint8_t address[64];
    uint32_t length;
    if (loopback_unix_address(port, address, &length) < 0)
        return compat_set_errno(EINVAL);
    return linux_compat_unix_connect(fd, address, length);
}

int linux_compat_loopback_name(int fd, int peer, void *address,
                               uint32_t *length) {
    unix_socket_slot_t *slot = unix_for_fd(compat_task(), fd);
    if (!slot || !slot->loopback) return compat_set_errno(EBADF);
    if (!address || !length) return compat_set_errno(EFAULT);
    if (peer && !slot->peer_port &&
        (slot->peer < 0 || slot->peer >= UNIX_SOCKET_SLOTS ||
         !unix_socket_slots[slot->peer].used))
        return compat_set_errno(ENOTCONN);
    uint32_t needed = 16;
    uint32_t available = *length;
    uint8_t result[16];
    loopback_sockaddr(result, peer ? slot->peer_port : slot->local_port);
    if (available) memcpy(address, result, available < needed ? available : needed);
    *length = needed;
    return 0;
}

int linux_compat_is_loopback_socket(int fd) {
    unix_socket_slot_t *slot = unix_for_fd(compat_task(), fd);
    return slot && slot->loopback;
}

int linux_compat_unix_getsockname(int fd, void *address, uint32_t *length) {
    unix_socket_slot_t *slot = unix_for_fd(compat_task(), fd);
    if (!slot) return compat_set_errno(EBADF);
    return unix_address_export(slot, address, length);
}

int linux_compat_unix_getpeername(int fd, void *address, uint32_t *length) {
    unix_socket_slot_t *slot = unix_for_fd(compat_task(), fd);
    if (!slot) return compat_set_errno(EBADF);
    if (slot->peer < 0 || slot->peer >= UNIX_SOCKET_SLOTS ||
        !unix_socket_slots[slot->peer].used)
        return compat_set_errno(ENOTCONN);
    return unix_address_export(&unix_socket_slots[slot->peer],
                               address, length);
}

/* Protect stream bytes and indices together. Increments/decrements of the
 * old receive_count raced across CPUs, corrupting the Wayland byte stream. */
static uint64_t unix_slot_buf_lock_irqsave(unix_socket_slot_t *s) {
    uint64_t flags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    spinlock_acquire(&s->buf_lock);
    return flags;
}
static void unix_slot_buf_unlock_irqrestore(unix_socket_slot_t *s, uint64_t flags) {
    spinlock_release(&s->buf_lock);
    if (flags & (1ULL << 9)) __asm__ volatile("sti" ::: "memory");
}
static void unix_prefault_user_read(const void *buf, size_t len) {
    if (!buf || !len) return;
    const volatile uint8_t *p = (const volatile uint8_t *)buf;
    for (size_t off = 0; off < len; off += 4096U) (void)p[off];
    (void)p[len - 1U];
}
static void unix_prefault_user_write(void *buf, size_t len) {
    if (!buf || !len) return;
    volatile uint8_t *p = (volatile uint8_t *)buf;
    for (size_t off = 0; off < len; off += 4096U) {
        uint8_t v = p[off];
        p[off] = v;
    }
    uint8_t v = p[len - 1U];
    p[len - 1U] = v;
}
static spinlock_t unix_buffer_lock;
static uint64_t unix_buffer_lock_irqsave(void) {
    uint64_t flags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    spinlock_acquire(&unix_buffer_lock);
    return flags;
}
static void unix_buffer_unlock_irqrestore(uint64_t flags) {
    spinlock_release(&unix_buffer_lock);
    if (flags & (1ULL << 9)) __asm__ volatile("sti" ::: "memory");
}
long linux_compat_unix_send(int fd, const void *buffer, size_t count,
                            int flags) {
    if (!buffer && count) return -EFAULT;
    unix_socket_slot_t *slot = unix_for_fd(compat_task(), fd);
    fd_entry_t *entry = compat_fd(compat_task(), fd);
    if (!slot) return -EBADF;
    if (slot->listening) return -ENOTCONN;
    if (slot->write_shutdown) return -EPIPE;
    if (flags & ~(LINUX_MSG_IGNORABLE_FLAGS | LINUX_MSG_IGNORED | LINUX_MSG_PEEK))
        return -EOPNOTSUPP;
    unix_prefault_user_read(buffer, count);
    size_t written = 0;
    while (written < count) {
        int peer_idx = __atomic_load_n(&slot->peer, __ATOMIC_ACQUIRE);
        if (peer_idx < 0 || peer_idx >= UNIX_SOCKET_SLOTS)
            return written ? (long)written : -EPIPE;
        if (!__atomic_load_n(&unix_socket_slots[peer_idx].receive, __ATOMIC_ACQUIRE)) {
            if (!unix_ensure_ring(&unix_socket_slots[peer_idx]))
                return written ? (long)written : -ENOMEM;
        }
        unix_socket_slot_t *peer = &unix_socket_slots[peer_idx];
        uint64_t irq = unix_slot_buf_lock_irqsave(peer);
        if (slot->peer != peer_idx || !peer->used || peer->read_shutdown) {
            unix_slot_buf_unlock_irqrestore(peer, irq);
            return written ? (long)written : -EPIPE;
        }
        uint8_t *ring = peer->receive;
        if (!ring) {
            unix_slot_buf_unlock_irqrestore(peer, irq);
            continue;
        }
        size_t space = UNIX_SOCKET_BUFFER - peer->receive_count;
        size_t chunk = count - written;
        if (chunk > space) chunk = space;
        if (chunk) {
            size_t first = UNIX_SOCKET_BUFFER - peer->write_position;
            if (first > chunk) first = chunk;
            const uint8_t *src = (const uint8_t *)buffer + written;
            memcpy(ring + peer->write_position, src, first);
            if (chunk > first)
                memcpy(ring, src + first, chunk - first);
            peer->write_position =
                (peer->write_position + (uint32_t)chunk) & UNIX_SOCKET_BUFFER_MASK;
            peer->receive_count += (uint32_t)chunk;
            __atomic_fetch_add(&peer->in_seq, 1, __ATOMIC_RELEASE);
        }
        written += chunk;
        unix_slot_buf_unlock_irqrestore(peer, irq);
        if (chunk) linux_compat_epoll_notify();
        if (written == count) break;
        if ((entry && (entry->flags & O_NONBLOCK)) ||
            (slot->flags & LINUX_SOCK_NONBLOCK) || (flags & LINUX_MSG_DONTWAIT))
            return written ? (long)written : -EAGAIN;
        task_yield();
    }
    return (long)written;
}
long linux_compat_unix_recv(int fd, void *buffer, size_t count, int flags) {
    if (!buffer && count) return -EFAULT;
    unix_socket_slot_t *slot = unix_for_fd(compat_task(), fd);
    fd_entry_t *entry = compat_fd(compat_task(), fd);
    if (!slot) return -EBADF;
    if (slot->listening) return -ENOTCONN;
    if (flags & ~(LINUX_MSG_IGNORABLE_FLAGS | LINUX_MSG_IGNORED | LINUX_MSG_PEEK))
        return -EOPNOTSUPP;
    if (!count) return 0;
    unix_prefault_user_write(buffer, count);
    for (;;) {
        uint64_t irq = unix_slot_buf_lock_irqsave(slot);
        size_t received = slot->receive ? count : 0;
        if (received > slot->receive_count) received = slot->receive_count;
        int was_full = (slot->receive_count >= UNIX_SOCKET_BUFFER);
        if (received) {
            uint8_t *ring = slot->receive;
            size_t first = UNIX_SOCKET_BUFFER - slot->read_position;
            if (first > received) first = received;
            uint8_t *dst = (uint8_t *)buffer;
            memcpy(dst, ring + slot->read_position, first);
            if (received > first)
                memcpy(dst + first, ring, received - first);
            if (!(flags & LINUX_MSG_PEEK)) {
                slot->read_position =
                    (slot->read_position + (uint32_t)received) & UNIX_SOCKET_BUFFER_MASK;
                slot->receive_count -= (uint32_t)received;
                __atomic_fetch_add(&slot->in_seq, 1, __ATOMIC_RELEASE);
                if (slot->peer >= 0 && slot->peer < UNIX_SOCKET_SLOTS &&
                    unix_socket_slots[slot->peer].used)
                    __atomic_fetch_add(&unix_socket_slots[slot->peer].out_seq, 1, __ATOMIC_RELEASE);
            }
        }
        int eof = slot->read_shutdown || slot->peer < 0 ||
            slot->peer >= UNIX_SOCKET_SLOTS ||
            !unix_socket_slots[slot->peer].used ||
            unix_socket_slots[slot->peer].write_shutdown;
        unix_slot_buf_unlock_irqrestore(slot, irq);
        if (was_full && received && !(flags & LINUX_MSG_PEEK))
            linux_compat_epoll_notify();
        if (received || eof) return (long)received;
        if ((entry && (entry->flags & O_NONBLOCK)) ||
            (slot->flags & LINUX_SOCK_NONBLOCK) || (flags & LINUX_MSG_DONTWAIT))
            return -EAGAIN;
        task_yield();
    }
}

int linux_compat_unix_getsockopt(int fd, int level, int option,
                                 void *value, uint32_t *length) {
    enum {
        SOL_SOCKET = 1,
        IPPROTO_TCP = 6,
        TCP_NODELAY = 1,
        SO_REUSEADDR = 2,
        SO_TYPE = 3,
        SO_ERROR = 4,
        SO_SNDBUF = 7,
        SO_RCVBUF = 8,
        SO_KEEPALIVE = 9,
        SO_REUSEPORT = 15,
        SO_PEERCRED = 17
    };
    unix_socket_slot_t *slot = unix_for_fd(compat_task(), fd);
    if (!slot) return compat_set_errno(EBADF);
    if (!value || !length) return compat_set_errno(EFAULT);
    if (level == IPPROTO_TCP) {
        if (*length < sizeof(int)) return compat_set_errno(EINVAL);
        *(int *)value = (option == TCP_NODELAY) ? 1 : 0;
        *length = sizeof(int);
        return 0;
    }
    if (level != SOL_SOCKET) return compat_set_errno(ENOPROTOOPT);

    if (option == SO_TYPE || option == SO_ERROR || option == SO_REUSEADDR ||
        option == SO_REUSEPORT || option == SO_KEEPALIVE ||
        option == SO_SNDBUF || option == SO_RCVBUF) {
        if (*length < sizeof(int)) return compat_set_errno(EINVAL);
        int out = 0;
        if (option == SO_TYPE) out = slot->type;
        else if (option == SO_REUSEADDR) out = 1;
        else if (option == SO_REUSEPORT) out = slot->reuseport ? 1 : 0;
        else if (option == SO_SNDBUF || option == SO_RCVBUF) out = (int)UNIX_SOCKET_BUFFER;
        *(int *)value = out;
        *length = sizeof(int);
        return 0;
    }
    if (option == SO_PEERCRED) {
        struct {
            int pid;
            uint32_t uid;
            uint32_t gid;
        } credentials;
        if (*length < sizeof(credentials)) return compat_set_errno(EINVAL);
        credentials.pid = 0;
        credentials.uid = 0;
        credentials.gid = 0;
        if (slot->peer >= 0 && slot->peer < UNIX_SOCKET_SLOTS &&
            unix_socket_slots[slot->peer].used)
            credentials.pid = (int)unix_socket_slots[slot->peer].owner_pid;
        memcpy(value, &credentials, sizeof(credentials));
        *length = sizeof(credentials);
        return 0;
    }
    return compat_set_errno(ENOPROTOOPT);
}

int linux_compat_unix_setsockopt(int fd, int level, int option,
                                 const void *value, uint32_t length) {
    enum {
        SOL_SOCKET = 1,
        IPPROTO_TCP = 6,
        SO_REUSEADDR = 2,
        SO_SNDBUF = 7,
        SO_RCVBUF = 8,
        SO_KEEPALIVE = 9,
        SO_LINGER = 13,
        SO_REUSEPORT = 15,
        SO_PASSCRED = 16,
        SO_RCVTIMEO = 20,
        SO_SNDTIMEO = 21
    };
    unix_socket_slot_t *slot = unix_for_fd(compat_task(), fd);
    if (!slot) return compat_set_errno(EBADF);
    if (!value || length < sizeof(int)) return compat_set_errno(EINVAL);
    if (level == IPPROTO_TCP) return 0;
    if (level != SOL_SOCKET) return compat_set_errno(ENOPROTOOPT);
    if (option == SO_REUSEPORT) {
        slot->reuseport = (*(const int *)value) ? 1 : 0;
        return 0;
    }
    if (option == SO_PASSCRED || option == SO_RCVBUF || option == SO_SNDBUF ||
        option == SO_REUSEADDR || option == SO_KEEPALIVE ||
        option == SO_LINGER || option == SO_RCVTIMEO || option == SO_SNDTIMEO) {
        return 0;
    }
    return compat_set_errno(ENOPROTOOPT);
}

int linux_compat_unix_shutdown(int fd, int how) {
    unix_socket_slot_t *slot = unix_for_fd(compat_task(), fd);
    if (!slot) return compat_set_errno(EBADF);
    if (how < 0 || how > 2) return compat_set_errno(EINVAL);
    if (how == 0 || how == 2) slot->read_shutdown = 1;
    if (how == 1 || how == 2) slot->write_shutdown = 1;
    __atomic_fetch_add(&slot->in_seq, 1, __ATOMIC_RELEASE);
    __atomic_fetch_add(&slot->out_seq, 1, __ATOMIC_RELEASE);
    if (slot->peer >= 0 && slot->peer < UNIX_SOCKET_SLOTS &&
        unix_socket_slots[slot->peer].used) {
        __atomic_fetch_add(&unix_socket_slots[slot->peer].in_seq, 1, __ATOMIC_RELEASE);
        __atomic_fetch_add(&unix_socket_slots[slot->peer].out_seq, 1, __ATOMIC_RELEASE);
    }
    linux_compat_epoll_notify();
    return 0;
}

int linux_compat_unix_send_rights(int fd, const int *fds, size_t count) {
    if (!fds || !count || count > UNIX_RIGHTS_MAX_FDS)
        return compat_set_errno(EINVAL);
    task_t *task = compat_task();
    unix_socket_slot_t *sender = unix_for_fd(task, fd);
    if (!sender) return compat_set_errno(EBADF);
    if (sender->peer < 0 || sender->peer >= UNIX_SOCKET_SLOTS ||
        !unix_socket_slots[sender->peer].used)
        return compat_set_errno(ENOTCONN);
    unix_socket_slot_t *receiver = &unix_socket_slots[sender->peer];
    if (receiver->rights_count >= UNIX_RIGHTS_QUEUE)
        return compat_set_errno(EAGAIN);

    fd_entry_t *entries =
        (fd_entry_t *)kcalloc(count, sizeof(fd_entry_t));
    if (!entries) return compat_set_errno(ENOMEM);
    size_t retained = 0;
    for (; retained < count; retained++) {
        fd_entry_t *entry = compat_fd(task, fds[retained]);
        if (!entry || compat_entry_retain(entry) < 0) break;
        entries[retained] = *entry;
    }
    if (retained != count) {
        for (size_t i = 0; i < retained; i++)
            compat_entry_release(&entries[i]);
        kfree(entries);
        return -1;
    }

    unix_rights_message_t *message =
        &receiver->rights[receiver->rights_write];
    message->entries = entries;
    message->count = (uint8_t)count;
    receiver->rights_write =
        (uint8_t)((receiver->rights_write + 1) % UNIX_RIGHTS_QUEUE);
    receiver->rights_count++;
    __atomic_fetch_add(&receiver->in_seq, 1, __ATOMIC_RELEASE);
    return 0;
}

int linux_compat_unix_recv_rights(int fd, int *fds, size_t capacity,
                                  size_t *received, int *truncated) {
    if (!received || !truncated || (!fds && capacity))
        return compat_set_errno(EFAULT);
    *received = 0;
    *truncated = 0;
    task_t *task = compat_task();
    unix_socket_slot_t *receiver = unix_for_fd(task, fd);
    if (!receiver) return compat_set_errno(EBADF);
    if (!receiver->rights_count) return 0;

    while (receiver->rights_count > 0) {
        unix_rights_message_t *message =
            &receiver->rights[receiver->rights_read];
        if (*received > 0 && *received + message->count > capacity)
            break;
        for (uint8_t i = 0; i < message->count; i++) {
            int new_fd = -1;
            if (*received < capacity) {
                for (int candidate = 3; candidate < POSIX_MAX_FDS; candidate++) {
                    if (!__atomic_test_and_set(&task->fd_table->entries[candidate].used, __ATOMIC_ACQUIRE)) {
                        new_fd = candidate;
                        break;
                    }
                }
            }
            if (new_fd < 0) {
                *truncated = 1;
                compat_entry_release(&message->entries[i]);
                continue;
            }
            task->fd_table->entries[new_fd] = message->entries[i];
            task->fd_table->entries[new_fd].used = true;
            linux_fdid_record(new_fd, "scm");
            if (!strncmp(task->fd_table->entries[new_fd].path, "/dev/shm/", 9))
                shm_trace_push("scm", task->fd_table->entries[new_fd].path, new_fd,
                               task->fd_table->entries[new_fd].flags, 0, 0);
            fds[(*received)++] = new_fd;
        }
        kfree(message->entries);
        memset(message, 0, sizeof(*message));
        receiver->rights_read =
            (uint8_t)((receiver->rights_read + 1) % UNIX_RIGHTS_QUEUE);
        receiver->rights_count--;
        __atomic_fetch_add(&receiver->in_seq, 1, __ATOMIC_RELEASE);
        if (*truncated) break;
    }
    return 0;
}

/* ── /dev/shm：用 memfd slot 当内存后备 ──────────────────────
 *
 * Chromium 的 PlatformSharedMemoryRegion 在 Linux 上直接 open
 * /dev/shm/.org.chromium.Chromium.XXXXXX（它**不**调 memfd_create，实测日志里
 * 一条 [MEMFD] 都没有），而本镜像的 /dev/shm 是只读 ext2 上的目录，创建失败后
 * 把 ENOSPC 报给 Chromium —— 于是没有共享内存、没有 SoftwareOutputDevice 位图、
 * 没有 wl_shm buffer，合成器永远等不到 attach。
 *
 * 这里把 /dev/shm/<name> 落到 memfd slot 上：open 建 slot、ftruncate/mmap/read/
 * write 全部走已有的 FD_MEMFD 分支（syscall.c 里那些分支都是现成的），unlink
 * 只是把名字解绑（Chromium 是 open 完立刻 unlink、只留 fd）。 */
/* 名字表容量。
 *
 * 这张表同时装两类条目：
 *   /dev/shm/<name>  —— 名字是去掉前缀的短名（Chromium open 完立刻 unlink）
 *   /tmp/<全路径>    —— 普通文件语义，名字是**完整路径**
 *
 * 原来的 64 项 / 96 字节太小：
 *   - Chromium 的 user-data-dir 会在 /tmp 下建几十上百个文件（Cookies、
 *     History、Preferences、Cache、Service Worker …），64 项很快用完；
 *   - 名字按全路径存，"/tmp/udd3/Default/Service Worker/CacheStorage/…"
 *     轻松超过 96 字节 → ENAMETOOLONG，文件根本建不出来。
 *
 * 名字表满的时候不能静默丢名字：丢了名字，下次 open 同一路径就会另建
 * 一个 slot，写进去的数据再也读不回来（crashpad 的 settings.dat 就是
 * 这样变成"magic 不对"的）。所以满了要按 LRU 回收一条"没有 fd、也没有
 * 映射"的旧条目 —— 相当于 tmpfs 在内存压力下丢掉最久没用的文件。 */
#define LINUX_SHM_NAME_MAX 256
#define LINUX_SHM_NAMES    512
#define LINUX_O_CREAT      0x40
#define LINUX_O_EXCL       0x80
#define LINUX_O_TRUNC      0x200

typedef struct {
    int used;
    int slot;
    uint64_t lru;                  /* 最近一次被 open 的序号 */
    char name[LINUX_SHM_NAME_MAX];
} shm_name_t;

static shm_name_t shm_names[LINUX_SHM_NAMES];
static uint64_t shm_lru_clock;

/* 只认 /dev/shm：Chromium 的共享内存与 wl_shm 缓冲都经由
 * /dev/shm/.org.chromium.Chromium.XXXXXX 创建，而 wl_buffer_read 依赖
 * FD_MEMFD 直接按物理页读像素。 */
static int memfile_prefix(const char *path, const char **suffix) {
    if (!path) return 0;
    if (strncmp(path, "/dev/shm/", 9) == 0 && path[9]) {
        if (suffix) *suffix = path + 9;
        return 1;
    }
    return 0;
}

int linux_compat_shm_is_path(const char *path) {
    return memfile_prefix(path, NULL);
}

/* ── /tmp 的"普通文件"覆盖层 ─────────────────────────────────
 *
 * /tmp 不能整体接进 memfd 名字表：ProcessSingleton 要在 /tmp 里建 0700
 * 目录、AF_UNIX socket、符号链接，这些都要真实 VFS 语义（早先整体接管后
 * mkdir 变成空操作，bind 落在不存在的目录上，反而死得更早）。
 *
 * 但"普通文件写不进去"是硬伤：只读 ext2 上 open(O_CREAT) 直接 ENOSPC，
 * 而 Chromium/Electron 在 /tmp 下要建 profile 文件、缓存、崩溃报告——
 * 一步失败就 LOG(FATAL)。所以这里按"是不是普通文件"分流：
 *
 *   路径在 /tmp 下 且 磁盘上不是目录/符号链接 且 目标是普通文件
 *       → 落到 memfd slot（内存后备，可读可写可 mmap）
 *   /tmp 下的目录、符号链接、socket
 *       → 照旧走真实 VFS
 *
 * 预检用 lstat：已存在的目录/链接一律让路；不存在的路径按"普通文件"处理
 * ——调用方 open(O_CREAT) 就是要建文件。 */
static int tmp_memfile_prefix(const char *path, const char **suffix) {
    /* /tmp 已挂载真实 tmpfs（256 MiB），不能再用 memfd 名字表劫持 /tmp 下的普通文件，
     * 否则 ls/getdents64/KIO/FolderView 完全看不到 /tmp/home/Desktop 下的 .desktop 等文件。 */
    (void)path;
    (void)suffix;
    return 0;
}

/* 覆盖层统一入口：/dev/shm 与 /tmp 普通文件两类。 */
int linux_compat_overlay_is_path(const char *path) {
    return memfile_prefix(path, NULL) || tmp_memfile_prefix(path, NULL);
}

/* 从 open flags 里取真正的访问模式（O_RDONLY / O_WRONLY / O_RDWR）。
 *
 * 覆盖层的 fd 必须按**调用方请求的模式**记账，不能一律 O_RDWR。
 *
 * 为什么：Chromium 的 base::File::Open 在打开成功之后还会
 * fcntl(fd, F_GETFL) 把返回值的低 2 位（O_ACCMODE）跟它请求的模式
 * 比对，不一致就判定"打开失败"并 CHECK 崩溃。反汇编确认这条路径：
 *   0x1109cd4cd0: mov $0x3,%esi        ; F_GETFL
 *                  and $0x3,%eax        ; O_ACCMODE
 *                  cmp  %r15d,%eax      ; 与期望模式比
 *                  cmovne ...           ; 不等 → 返回值高 32 位 = 1
 *
 * 覆盖层原来一律记 O_RDWR，于是 Chromium 以 O_RDONLY(0) 重开
 * /dev/shm/.org.chromium.Chromium.* 时，拿到的是 O_RDWR(2)，
 * 比对失败 → "打开失败" → CHECK 崩溃（int3）。
 *
 * O_ACCMODE 只有 3 个合法值，3 本身是非法的，兜底当 O_RDWR。 */
static int overlay_access_mode(int flags) {
    switch (flags & O_ACCMODE) {
    case O_RDONLY: return O_RDONLY;
    case O_WRONLY: return O_WRONLY;
    case O_RDWR:   return O_RDWR;
    default:       return O_RDWR;
    }
}

/* 覆盖层 fd 的完整 flags：访问模式 + 请求了 O_CLOEXEC 才带上它。 */
static int overlay_fd_flags(int flags) {
    return overlay_access_mode(flags) | ((flags & 0x80000) ? O_CLOEXEC : 0);
}

static int overlay_prefix(const char *path, const char **suffix) {
    if (memfile_prefix(path, suffix)) return 1;
    return tmp_memfile_prefix(path, suffix);
}

static int memfd_slot_index(const memfd_slot_t *slot) {
    if (!slot) return -1;
    for (int i = 0; i < LINUX_MEMFD_SLOTS; i++)
        if (&memfd_slots[i] == slot) return i;
    return -1;
}

/* ── 具名共享内存 / memfd 的 open 轨迹（诊断，不受预算限制） ────────
 *
 * 背景：Chromium 的 base::subtle::PlatformSharedMemoryRegion 在
 * kReadWrite 模式下用
 *     name = "metrics-shmem-handle"（实测 bt[4] 的 rodata 就是它）
 * 打开/创建一个具名共享内存，然后**校验 fd 的 F_GETFL & O_ACCMODE 等于
 * 它请求的模式**（不等即 int3;ud2）。HBOS 把 /dev/shm/<name> 截到 memfd slot
 * 上，所以"它到底拿到什么 fd、记账成了什么模式、这个号码之前属于谁"
 * 必须能一眼看到 —— 而 [OPEN-TRACE] 是 16 条的，早期事件早被刷掉。
 *
 * 这个环**不设预算**，把四类事件按时间顺序记在同一个 512 槽环里：
 *   shm-open / shm-fail  —— 每次 open("/dev/shm/<name>")，**只有**这个前缀；
 *                           /tmp、/run 的覆盖层文件也走同一个入口，不过滤
 *                           一条 Chromium 启动就能把环冲垮（实测两轮）
 *   memfd                —— 每次 linux_compat_memfd_create
 *   devnull              —— 每次 open("/dev/null")（syscall.c 上报，见
 *                           linux_shm_trace_note；fd 号复用的另一半证据）
 *   close                —— 路径在 /dev/shm 或 /dev/null 的条目
 * 只在崩溃 dump 时打印，运行期零串口输出。 */
#define LINUX_SHM_TRACE_SLOTS 512
typedef struct {
    int used;
    int pid;
    int fd;
    int req_flags;
    int accmode;
    int aux;            /* 事件附加数据：dup2 记源 fd，其余为 0 */
    char event[12];
    char path[72];
} linux_shm_trace_t;
static linux_shm_trace_t g_shm_trace[LINUX_SHM_TRACE_SLOTS];
static uint32_t g_shm_trace_next;

static void shm_trace_push(const char *event, const char *path, int fd,
                           int req_flags, int accmode, int aux) {
    linux_shm_trace_t *slot =
        &g_shm_trace[g_shm_trace_next % LINUX_SHM_TRACE_SLOTS];
    g_shm_trace_next++;
    slot->used = 1;
    slot->pid = (int)task_get_process_id();
    slot->fd = fd;
    slot->req_flags = req_flags;
    slot->accmode = accmode;
    slot->aux = aux;
    fdid_copy(slot->event, sizeof(slot->event), event ? event : "?");
    fdid_copy(slot->path, sizeof(slot->path), path);
}

/** 打印具名共享内存 / memfd / 相关 close 的时间线（最旧在前）。 */
void linux_shm_trace_dump(void) {
    if (!g_shm_trace_next) {
        console_puts("[SHM-OPEN] no named shared memory activity recorded\n");
        return;
    }
    uint32_t total = g_shm_trace_next;
    uint32_t count = total < LINUX_SHM_TRACE_SLOTS ? total
                                                   : LINUX_SHM_TRACE_SLOTS;
    uint32_t start = total - count;
    for (uint32_t i = 0; i < count; i++) {
        const linux_shm_trace_t *slot =
            &g_shm_trace[(start + i) % LINUX_SHM_TRACE_SLOTS];
        int is_memfd = !strcmp(slot->event, "memfd");
        int is_close = !strcmp(slot->event, "close");
        int is_devnull = !strcmp(slot->event, "devnull");
        int is_dup2 = !strncmp(slot->event, "dup2", 4);
        console_puts(is_memfd ? "[MEMFD-CREATE] "
                              : (is_close ? "[SHM-CLOSE] "
                                          : (is_devnull ? "[DEVNULL-OPEN] "
                                                        : (is_dup2 ? "[DUP2] "
                                                                   : "[SHM-OPEN] "))));
        console_puts("pid=");
        compat_put_dec((unsigned int)slot->pid);
        console_puts(" fd=");
        if (slot->fd < 0) console_putchar('-');
        compat_put_dec((unsigned int)(slot->fd < 0 ? -slot->fd : slot->fd));
        console_puts(" ev=");
        console_puts(slot->event);
        console_puts(" req=0x");
        linux_ipc_put_hex((uint64_t)(unsigned)slot->req_flags);
        console_puts(" accmode=");
        compat_put_dec((unsigned int)slot->accmode);
        if (!strcmp(slot->event, "dup2")) {
            console_puts(" src=");
            if (slot->aux < 0) console_putchar('-');
            compat_put_dec((unsigned int)(slot->aux < 0 ? -slot->aux
                                                        : slot->aux));
        }
        if (slot->path[0]) {
            console_puts(" path=");
            console_puts(slot->path);
        }
        if (i + 1 == count) console_puts("  <-- last");
        console_putchar('\n');
    }
}

/** 把一条"值得追踪的 fd 生命周期"事件塞进 [SHM-OPEN] 环。
 *
 * 目前只有 open("/dev/null") 从 syscall.c 走这里：fd 号复用的完整证据需要
 * "谁关掉了 shm、谁紧接着拿走了同一个号码"，缺了 /dev/null 的开点就只能看
 * 到半条链。其它事件的入口各自在本文件里直接 push。
 *
 * 不变量：path 可为 NULL；fd 允许 <0（表示失败，dump 时会带负号打印）。 */
void linux_shm_trace_note(const char *event, const char *path, int fd,
                          int flags) {
    shm_trace_push(event, path, fd, flags, flags & 3, 0);
}

/** 记一次 dup2：源 fd 号单独存进 aux。
 *
 * 为什么非要源号码：Chromium 把共享内存句柄的**目标** fd 号写死在命令行里
 * （3/4/7），实际搬运靠 dup2。看到 `dup2(?, 7)` 时，源到底是共享内存还是
 * /dev/null，直接决定"是 remap 顺序错了"还是"父进程压根没建出 region"。 */
void linux_shm_trace_dup2(int oldfd, int newfd, const char *src_path,
                          int flags) {
    shm_trace_push("dup2", src_path, newfd, flags, flags & 3, oldfd);
}

static int linux_compat_shm_open_impl(const char *path, int flags) {
    if (g_shm_dbg > 0) {
        g_shm_dbg--;
        console_puts("[SHM] open ");
        console_puts(path ? path : "(null)");
        console_puts(" flags=");
        compat_put_dec((unsigned int)flags);
        console_puts("\n");
    }
    const char *name = NULL;
    if (!overlay_prefix(path, &name) || !name)
        return compat_set_errno(EINVAL);
    if (strlen(name) >= LINUX_SHM_NAME_MAX)
        return compat_set_errno(36) /* ENAMETOOLONG */;

    for (int i = 0; i < LINUX_SHM_NAMES; i++) {
        if (!shm_names[i].used || strcmp(shm_names[i].name, name) != 0) continue;
        if (flags & LINUX_O_EXCL) return compat_set_errno(EEXIST);
        int slot = shm_names[i].slot;
        if (slot < 0 || slot >= LINUX_MEMFD_SLOTS || !memfd_slots[slot].used) {
            /* 名字还挂着但 slot 已经没了 —— 这是**不一致状态**，不是
             * "文件不存在"。
             *
             * 以前这里直接 ENOENT 早退，后果是 Chromium 写完 crashpad 的
             * settings.dat（fd 一 close，slot 就被 memfd_maybe_reset 回收）
             * 之后再打开同一个路径必然 ENOENT，日志里就是：
             *   open /tmp/.config/chromium/Crash Reports/settings.dat:
             *   No such file or directory (2)
             * 于是 crashpad 读到空/残缺内容 →
             *   "Settings magic is not 1129342067"
             *
             * 现在 slot 靠 name_refs 保活（名字在，内容就在），这个分支
             * 理论上不该再发生；但万一发生，要按"重建这个文件"处理，
             * 而不是报 ENOENT。 */
            shm_names[i].used = 0;
            shm_names[i].name[0] = '\0';
            shm_names[i].slot = -1;
            break;
        }
        memfd_slots[slot].refs++;
        memfd_slots[slot].lru = ++shm_lru_clock;
        if (flags & LINUX_O_TRUNC) {
            /* O_TRUNC：把内容清零但保留名字条目。
             * ftruncate 到 0 会走 shrink 路径（有映射时只改 size），
             * 这里直接清页更干净：文件立刻变空，且映射方看到的是零。 */
            memfd_slot_t *slot_ptr = &memfd_slots[slot];
            for (uint32_t p = 0; p < slot_ptr->page_count; p++)
                memset((void *)(uintptr_t)slot_ptr->pages[p], 0, PAGE_SIZE);
            slot_ptr->size = 0;
        }
        int fd = compat_fd_alloc(compat_task(), FD_MEMFD, slot,
                                 overlay_fd_flags(flags));
        if (fd < 0) memfd_slots[slot].refs--;
        else {
            /* 记下路径：fd 表诊断时能看出这个 fd 是哪个 shm/tmp 文件。 */
            fd_entry_t *e = compat_fd(compat_task(), fd);
            if (e) {
                size_t n = 0;
                while (path[n] && n + 1 < sizeof(e->path)) { e->path[n] = path[n]; n++; }
                e->path[n] = '\0';
            }
        }
        return fd;
    }

    if (!(flags & LINUX_O_CREAT)) return compat_set_errno(ENOENT);

    /* 名字表满了：按 LRU 回收一条"没有 fd、也没有映射"的旧条目。
     *
     * 原来的代码是**静默丢掉名字**（for 循环找不到空位就 break，什么都
     * 不做），后果极其隐蔽：名字没登记 → 下次 open 同一路径会另建一个
     * slot → 上次写进去的数据再也读不回来。Chromium 的 user-data-dir
     * 文件数轻松过百，64 项的名字表必然被撑爆，于是 crashpad 的
     * settings.dat 写完就读不回来。 */
    int free_index = -1;
    for (int i = 0; i < LINUX_SHM_NAMES; i++) {
        if (!shm_names[i].used) { free_index = i; break; }
    }
    if (free_index < 0) {
        uint64_t oldest = UINT64_MAX;
        for (int i = 0; i < LINUX_SHM_NAMES; i++) {
            if (!shm_names[i].used) continue;
            int s = shm_names[i].slot;
            if (s < 0 || s >= LINUX_MEMFD_SLOTS) continue;
            memfd_slot_t *slot_ptr = &memfd_slots[s];
            /* 只回收没人用的：既没有 fd，也没有 mmap */
            if (slot_ptr->refs || slot_ptr->map_refs) continue;
            if (slot_ptr->lru < oldest) { oldest = slot_ptr->lru; free_index = i; }
        }
        if (free_index < 0)
            return compat_set_errno(ENFILE); /* 全都是活的：只能报满 */
        /* 回收这一条：摘名字 + 放掉 slot */
        int s = shm_names[free_index].slot;
        if (s >= 0 && s < LINUX_MEMFD_SLOTS) {
            memfd_slot_t *slot_ptr = &memfd_slots[s];
            if (slot_ptr->name_refs) slot_ptr->name_refs--;
            memfd_maybe_reset(slot_ptr);
        }
        shm_names[free_index].used = 0;
        shm_names[free_index].name[0] = '\0';
        shm_names[free_index].slot = -1;
    }

    int fd = linux_compat_memfd_create(name,
             (flags & 0x80000) ? LINUX_MFD_CLOEXEC : 0);
    if (fd < 0) return fd;
    /* memfd_create 本身在 Linux 上恒为 O_RDWR，但 shm_open 走的是
     * open(2) 语义 —— 用 O_RDONLY|O_CREAT 新建的文件，读回来的 fd
     * 就该是 O_RDONLY。这里按调用方的请求模式改写记账，
     * 否则 Chromium 的 base::File::Open 校验 F_GETFL 时会判失败。 */
    fd_entry_t *created = compat_fd(compat_task(), fd);
    if (created) {
        created->flags = overlay_fd_flags(flags);
        size_t n = 0;
        while (path[n] && n + 1 < sizeof(created->path)) { created->path[n] = path[n]; n++; }
        created->path[n] = '\0';
    }
    int slot = memfd_slot_index(memfd_for_fd(compat_task(), fd));
    if (slot >= 0) {
        shm_names[free_index].used = 1;
        shm_names[free_index].slot = slot;
        shm_names[free_index].lru = ++shm_lru_clock;
        size_t n = 0;
        while (name[n] && n + 1 < LINUX_SHM_NAME_MAX) {
            shm_names[free_index].name[n] = name[n];
            n++;
        }
        shm_names[free_index].name[n] = '\0';
        /* 名字表持有 slot 一个引用：文件在名字还在期间不能被回收。
         * 这就是"普通文件 close 后内容仍在"的实现。 */
        memfd_slots[slot].name_refs++;
        memfd_slots[slot].lru = shm_lru_clock;
    }
    return fd;
}

/* 覆盖层 open 的对外入口：只做"记录 + 记账校验"，实现仍在 _impl 里。
 * 记账必须等于请求的访问模式（Chromium 用 F_GETFL 比对），不等就是
 * overlay_fd_flags 的真 bug，直接打出来。 */
int linux_compat_shm_open(const char *path, int flags) {
    /* 只有 /dev/shm/<name> 才算"具名共享内存"：/tmp、/run 的覆盖层文件也走
     * 这个入口（它们同样是 memfd 后端），但那些是普通文件开合，一条
     * Chromium 启动就有上百个。不过滤的话环照样被冲垮。 */
    int traced = path && !strncmp(path, "/dev/shm/", 9);
    int fd = linux_compat_shm_open_impl(path, flags);
    if (fd < 0) {
        if (traced) shm_trace_push("shm-fail", path, -1, flags, 0, 0);
        return fd;
    }
    fd_entry_t *entry = compat_fd(compat_task(), fd);
    int accmode = entry ? (entry->flags & 3) : 0;
    if (traced) shm_trace_push("shm-open", path, fd, flags, accmode, 0);
    if ((flags & 3) != 3 && accmode != (flags & 3)) {
        console_puts("[SHM-OPEN] ACCOUNT-MISMATCH fd=");
        compat_put_dec((unsigned int)fd);
        console_puts(" req=0x");
        linux_ipc_put_hex((uint64_t)(unsigned)flags);
        console_puts(" got_accmode=");
        compat_put_dec((unsigned int)accmode);
        console_puts(" path=");
        console_puts(path ? path : "(null)");
        console_putchar('\n');
    }
    return fd;
}

/* 查一个 /dev/shm 名字当前对应的内存槽大小。
 *
 * 不变量：成功返回 0 并（在 size 非 NULL 时）写出字节数；失败返回 -1
 * 并把 errno 置为 EINVAL（不是 shm 前缀）或 ENOENT（名字未登记）。
 * 前置条件：path 可为 NULL（返回 EINVAL）。size 可为 NULL，表示只判存在性
 * —— access/faccessat 就是这样用的。
 *
 * 为什么需要它：`shm_open` 建出来的对象没有普通 inode，`stat()` 走 ext2
 * 会直接 ENOENT，Chromium 探测 `/dev/shm/.org.chromium.*` 时会被判成
 * "共享内存不可用"而降级。这里按名字表回填大小，等价于 tmpfs 的 stat。 */
int linux_compat_shm_stat(const char *path, uint64_t *size) {
    const char *name = NULL;
    if (!overlay_prefix(path, &name) || !name) return compat_set_errno(EINVAL);
    for (int i = 0; i < LINUX_SHM_NAMES; i++) {
        if (!shm_names[i].used || strcmp(shm_names[i].name, name) != 0) continue;
        int slot = shm_names[i].slot;
        if (slot < 0 || slot >= LINUX_MEMFD_SLOTS || !memfd_slots[slot].used)
            return compat_set_errno(ENOENT);
        if (size) *size = memfd_slots[slot].size;
        return 0;
    }
    return compat_set_errno(ENOENT);
}

int linux_compat_shm_unlink(const char *path) {
    const char *name = NULL;
    if (!overlay_prefix(path, &name) || !name) return compat_set_errno(EINVAL);
    for (int i = 0; i < LINUX_SHM_NAMES; i++) {
        if (!shm_names[i].used || strcmp(shm_names[i].name, name) != 0) continue;
        /* 名字没了 → 文件"被删除"。但**只要还有 fd 或 mmap，
         * 内容就得留着**（POSIX 语义：unlink 只是摘名字）。
         * 名字表这一个引用同时要放掉，slot 才可能被真正回收。 */
        int slot = shm_names[i].slot;
        shm_names[i].used = 0;
        shm_names[i].name[0] = '\0';
        shm_names[i].slot = -1;
        if (slot >= 0 && slot < LINUX_MEMFD_SLOTS) {
            memfd_slot_t *slot_ptr = &memfd_slots[slot];
            if (slot_ptr->name_refs) slot_ptr->name_refs--;
            memfd_maybe_reset(slot_ptr);
        }
        return 0;
    }
    return compat_set_errno(ENOENT);
}

int linux_compat_shm_rename(const char *oldpath, const char *newpath) {
    const char *oldname = NULL, *newname = NULL;
    if (!overlay_prefix(oldpath, &oldname) || !oldname ||
        !overlay_prefix(newpath, &newname) || !newname) {
        return compat_set_errno(EINVAL);
    }
    int old_idx = -1;
    for (int i = 0; i < LINUX_SHM_NAMES; i++) {
        if (shm_names[i].used && strcmp(shm_names[i].name, oldname) == 0) {
            old_idx = i;
            break;
        }
    }
    if (old_idx < 0) return compat_set_errno(ENOENT);
    if (strcmp(oldname, newname) == 0) return 0;
    size_t nlen = strlen(newname);
    if (nlen >= sizeof(shm_names[old_idx].name)) {
        return compat_set_errno(36 /* ENAMETOOLONG */);
    }
    /* 若目标已存在，先按 POSIX 语义摘掉旧目标的名字引用。 */
    for (int i = 0; i < LINUX_SHM_NAMES; i++) {
        if (i == old_idx || !shm_names[i].used) continue;
        if (strcmp(shm_names[i].name, newname) == 0) {
            int slot = shm_names[i].slot;
            shm_names[i].used = 0;
            shm_names[i].name[0] = '\0';
            shm_names[i].slot = -1;
            if (slot >= 0 && slot < LINUX_MEMFD_SLOTS) {
                memfd_slot_t *slot_ptr = &memfd_slots[slot];
                if (slot_ptr->name_refs) slot_ptr->name_refs--;
                memfd_maybe_reset(slot_ptr);
            }
            break;
        }
    }
    memcpy(shm_names[old_idx].name, newname, nlen + 1);
    return 0;
}

static int linux_compat_memfd_create_impl(const char *name, unsigned int flags) {
    if (!name) return compat_set_errno(EFAULT);
    if (flags & ~(LINUX_MFD_CLOEXEC | LINUX_MFD_ALLOW_SEALING |
                  LINUX_MFD_NOEXEC_SEAL | LINUX_MFD_EXEC))
        return compat_set_errno(EINVAL);
    /* Linux：两个互斥的 exec 语义同时给就是 EINVAL。 */
    if ((flags & (LINUX_MFD_NOEXEC_SEAL | LINUX_MFD_EXEC)) ==
        (LINUX_MFD_NOEXEC_SEAL | LINUX_MFD_EXEC))
        return compat_set_errno(EINVAL);
    /* Linux limits the debug name to 249 bytes.  No pathname is created. */
    size_t length = 0;
    while (name[length] && length <= 249) length++;
    if (length > 249) return compat_set_errno(EINVAL);

    for (uint32_t i = 0; i < LINUX_MEMFD_SLOTS; i++) {
        if (memfd_slots[i].used) continue;
        memset(&memfd_slots[i], 0, sizeof(memfd_slots[i]));
        memfd_slots[i].used = 1;
        memfd_slots[i].refs = 1;
        memfd_slots[i].flags = flags;
        int fd = compat_fd_alloc(
            compat_task(), FD_MEMFD, i,
            O_RDWR | ((flags & LINUX_MFD_CLOEXEC) ? O_CLOEXEC : 0));
        if (fd < 0) {
            memset(&memfd_slots[i], 0, sizeof(memfd_slots[i]));
            if (g_memfd_dbg > 0) {
                g_memfd_dbg--;
                console_puts("[MEMFD] fd_alloc failed slot=");
                compat_put_dec(i);
                console_puts("\n");
            }
        }
        return fd;
    }
    if (g_memfd_dbg > 0) {
        g_memfd_dbg--;
        console_puts("[MEMFD] out of slots (ENFILE), slots=");
        compat_put_dec(LINUX_MEMFD_SLOTS);
        console_puts("\n");
    }
    console_puts("[COMPAT-FULL] memfd_slots\n");
    return compat_set_errno(ENFILE);
}

/* memfd_create 的对外入口：记录 name/fd/flags（用来确认这条路径到底有没有
 * 被 Chromium 用到 —— 历史日志里 [MEMFD] 一条都没有）。 */
int linux_compat_memfd_create(const char *name, unsigned int flags) {
    int fd = linux_compat_memfd_create_impl(name, flags);
    shm_trace_push("memfd", name, fd, (int)flags, fd >= 0 ? 2 : 0, 0);
    return fd;
}

int linux_compat_memfd_truncate(int fd, uint64_t size) {
    memfd_slot_t *slot = memfd_for_fd(compat_task(), fd);
    if (!slot) return compat_set_errno(EBADF);
    if (size > LINUX_MEMFD_MAX_SIZE) return compat_set_errno(EFBIG);
    uint32_t wanted =
        (uint32_t)((size + PAGE_SIZE - 1) / PAGE_SIZE);
    if (wanted == slot->page_count) {
        slot->size = size;
        return 0;
    }

    /* 缩小：**必须成功**，只把逻辑长度改小。
     *
     * 以前这里在有映射时直接 -EBUSY，Chromium 的共享内存创建路径
     * （base::SharedMemory / mojo 的 shm 池）就是 ftruncate 到目标大小，
     * 于是日志里刷：
     *   [FDERR] nr=77 fd=37 ret=-16        <-- ftruncate 被拒
     *   ftruncate: Device or resource busy (16)
     * crashpad 的 settings.dat 也跟着写不动。
     *
     * 直接照 Linux 语义放行不能只删那三行：映射是**直接持有物理页指针**的
     * （mmap 时把 slot->pages[i] 填进页表），如果缩小时 pmm_free_page 掉
     * 已经映射出去的页，映射方会访问到已回收的物理页 —— 真实 UAF。
     * 所以：逻辑 size 立即变，但**页只回收无映射时能回收的那部分**；
     * 有映射时保留页，等 munmap 后由 memfd_maybe_free 收尾。 */
    uint32_t keep_pages = slot->page_count;
    if (slot->map_refs && wanted < keep_pages) {
        /* 有映射：不动物理页，只裁逻辑长度。
         * 映射区间仍然合法（页还在），越界访问依赖调用方自觉 ——
         * 与 Linux 上"缩容后访问被 mmap 覆盖的尾部可能 SIGBUS"等价。 */
        slot->size = size;
        return 0;
    }

    if (wanted == 0) {
        for (uint32_t i = 0; i < slot->page_count; i++)
            pmm_free_page(slot->pages[i]);
        kfree(slot->pages);
        slot->pages = NULL;
        slot->page_count = 0;
        slot->size = 0;
        return 0;
    }

    uint64_t *new_pages = (uint64_t *)kcalloc(wanted, sizeof(uint64_t));
    if (!new_pages) return compat_set_errno(ENOMEM);
    uint32_t keep = wanted < slot->page_count ? wanted : slot->page_count;
    for (uint32_t i = 0; i < keep; i++) new_pages[i] = slot->pages[i];

    uint32_t allocated = keep;
    for (; allocated < wanted; allocated++) {
        uint64_t physical = pmm_alloc_page();
        if (!physical) {
            for (uint32_t j = keep; j < allocated; j++)
                pmm_free_page(new_pages[j]);
            kfree(new_pages);
            return compat_set_errno(ENOMEM);
        }
        new_pages[allocated] = physical;
        memset((void *)(uintptr_t)physical, 0, PAGE_SIZE);
    }
    for (uint32_t i = wanted; i < slot->page_count; i++)
        pmm_free_page(slot->pages[i]);
    kfree(slot->pages);
    slot->pages = new_pages;
    slot->page_count = wanted;
    slot->size = size;
    return 0;
}

int linux_compat_memfd_size(int fd, uint64_t *size) {
    memfd_slot_t *slot = memfd_for_fd(compat_task(), fd);
    if (!slot) return compat_set_errno(EBADF);
    if (!size) return compat_set_errno(EFAULT);
    *size = slot->size;
    return 0;
}

int linux_compat_memfd_read_at(int fd, uint64_t offset,
                               void *buffer, size_t count) {
    memfd_slot_t *slot = memfd_for_fd(compat_task(), fd);
    if (!slot) return compat_set_errno(EBADF);
    if ((!buffer && count) || offset > slot->size ||
        count > slot->size - offset)
        return compat_set_errno(EINVAL);
    uint8_t *output = (uint8_t *)buffer;
    size_t copied = 0;
    while (copied < count) {
        uint64_t position = offset + copied;
        uint32_t page = (uint32_t)(position / PAGE_SIZE);
        size_t within = (size_t)(position % PAGE_SIZE);
        size_t chunk = PAGE_SIZE - within;
        if (chunk > count - copied) chunk = count - copied;
        memcpy(output + copied,
               (const uint8_t *)(uintptr_t)slot->pages[page] + within,
               chunk);
        copied += chunk;
    }
    return 0;
}

int linux_compat_memfd_map(int fd, uint64_t address, size_t length,
                           uint64_t offset, int writable,
                           uint32_t *backing_id) {
    task_t *task = compat_task();
    memfd_slot_t *slot = memfd_for_fd(task, fd);
    fd_entry_t *entry = compat_fd(task, fd);
    if (!slot || !entry) return compat_set_errno(EBADF);
    if (!address || !length || (address & (PAGE_SIZE - 1)) ||
        (offset & (PAGE_SIZE - 1)))
        return compat_set_errno(EINVAL);
    if (offset > slot->size || length > slot->size - offset)
        return compat_set_errno(EINVAL);

    uint32_t first_page = (uint32_t)(offset / PAGE_SIZE);
    uint32_t page_count =
        (uint32_t)((length + PAGE_SIZE - 1) / PAGE_SIZE);
    uint64_t page_flags = VMM_P | VMM_U | (writable ? VMM_W : 0);
    uint32_t mapped = 0;
    for (; mapped < page_count; mapped++) {
        if (vmm_map_page(address + (uint64_t)mapped * PAGE_SIZE,
                         slot->pages[first_page + mapped],
                         page_flags) != 0)
            break;
    }
    if (mapped != page_count) {
        while (mapped)
            vmm_unmap_page(address + (uint64_t)--mapped * PAGE_SIZE);
        return compat_set_errno(ENOMEM);
    }
    if (slot->map_refs < UINT32_MAX) slot->map_refs++;
    if (backing_id) *backing_id = entry->compat_id;
    return 0;
}

int linux_compat_memfd_write_at(int fd, uint64_t offset,
                                const void *buffer, size_t count) {
    task_t *task = compat_task();
    memfd_slot_t *slot = memfd_for_fd(task, fd);
    if (!slot) return compat_set_errno(EBADF);
    if (!buffer && count) return compat_set_errno(EFAULT);
    if (!count) return 0;

    uint64_t end = offset + count;
    if (end < offset) return compat_set_errno(EINVAL);
    if (end > slot->size && linux_compat_memfd_truncate(fd, end) < 0)
        return -1;

    size_t done = 0;
    while (done < count) {
        uint64_t position = offset + done;
        uint32_t page = (uint32_t)(position / PAGE_SIZE);
        uint32_t within = (uint32_t)(position % PAGE_SIZE);
        size_t take = PAGE_SIZE - within;
        if (take > count - done) take = count - done;
        if (page >= slot->page_count) break;
        memcpy((uint8_t *)(uintptr_t)slot->pages[page] + within,
               (const uint8_t *)buffer + done, take);
        done += take;
    }
    if (end > slot->size) slot->size = end;
    return (int)done;
}

void linux_compat_memfd_unmap(uint32_t backing_id) {
    if (backing_id >= LINUX_MEMFD_SLOTS) return;
    memfd_slot_t *slot = &memfd_slots[backing_id];
    if (!slot->used) return;
    if (slot->map_refs) slot->map_refs--;
    memfd_maybe_reset(slot);
}

int linux_compat_memfd_retain_map(uint32_t backing_id) {
    if (backing_id >= LINUX_MEMFD_SLOTS) return compat_set_errno(EINVAL);
    memfd_slot_t *slot = &memfd_slots[backing_id];
    if (!slot->used || slot->map_refs == UINT32_MAX)
        return compat_set_errno(EINVAL);
    slot->map_refs++;
    return 0;
}

/* ── MAP_SHARED 普通文件的共享页 ────────────────────────────────────
 *
 * Linux 里同一文件被 mmap(MAP_SHARED) 多次，所有映射看到同一份物理页，
 * 一端写另一端立刻可见。HBOS 原先把它退化成"每张映射各自一份私有快照"，
 * 于是 Chromium 用 /dev/shm 文件做 IPC 共享缓冲时写端与读端互不可见：
 * 实测 headless 的命令页拿到空 HTML，脚本没加载，DevTools 报
 * "executeCommands is not defined"，浏览器随即干净退出、不输出 DOM。
 *
 * 这里按 (文件节点, 文件内页号) 共享物理页，并做引用计数。物理页不设
 * VMM_OWNED，卸载映射时由本表决定何时真正释放。
 */
#ifndef PAGE_SIZE
#define PAGE_SIZE 4096
#endif
#define SHM_BUCKETS 4096

typedef struct shm_page {
    struct shm_page *next;
    struct vfs_node *node;
    uint64_t index;
    uint64_t phys;
    uint32_t refs;
} shm_page_t;

/* 按 (文件节点, 文件内页号) 散列。用动态链表而不是定长数组：一个 20MB 的
 * resources.pak 就要近 5000 页，定长表会被挤爆（实测 mmap 直接 ENOMEM，
 * DataPack 加载失败）。 */
static shm_page_t *shm_buckets[SHM_BUCKETS];
/* 引用归零的共享文件页**不立即释放**，留在表里当页缓存；
 * 物理内存紧张时由 linux_compat_shm_reclaim() 统一回收。
 * 这样同一份 .so 在多个进程反复 map/unmap 之间不必重新读盘。 */
static uint64_t g_shm_cached_pages = 0;

/* 共享页表的全局锁。
 *
 * 多核并发映射同一个共享库时，两个核会同时进入 linux_compat_shm_page()：
 * 都查不到条目、都 kmalloc 新条目、都往同一个散列桶头插 —— 链表指针互相
 * 覆盖，链被破坏，之后遍历就是死循环或读到野指针。
 * 实测 -smp 2 下会在加载共享库（libselinux 等）时直接卡死，而单核正常。
 * 这段是低频路径（每次 mmap 一页一次），用一把全局自旋锁足够。 */
static spinlock_t g_shm_lock;
uint64_t linux_compat_shm_reclaim(uint64_t want);

static uint64_t shm_lock_irqsave(void) {
    uint64_t flags;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
    spinlock_acquire(&g_shm_lock);
    return flags;
}

static void shm_unlock_irqrestore(uint64_t flags) {
    spinlock_release(&g_shm_lock);
    if (flags & 0x200) __asm__ volatile("sti" ::: "memory");
}

/* ---- 共享页表条目的专用 slab ----------------------------------------
 * 为什么不用 kmalloc：内核堆是 2MB 的固定 BSS 池（HEAP_POOL_SIZE）。
 * 共享页缓存要给"每个 (文件,页号)"存一条 40 字节的元数据，KWin 光加载
 * 共享库就要几万页 —— 40B × 几万 ≈ 2MB，直接把堆池吃光，随后连
 * libicui18n.so.76（3.7MB）都映射不了（实测 err=12，而内存只用了 25%）。
 * 所以这里从 PMM 取整页、自己切成条目，不占那块固定堆。 */
static shm_page_t *g_shm_free_list = 0;

static void shm_entry_add_slab(uint64_t page) {
    uint8_t *base = (uint8_t *)(uintptr_t)page;
    size_t n = PAGE_SIZE / sizeof(shm_page_t);
    for (size_t i = 0; i < n; i++) {
        shm_page_t *e = (shm_page_t *)(void *)(base + i * sizeof(shm_page_t));
        e->next = g_shm_free_list;
        g_shm_free_list = e;
    }
}

static shm_page_t *shm_entry_alloc(void) {
    if (!g_shm_free_list) return NULL;
    shm_page_t *e = g_shm_free_list;
    g_shm_free_list = e->next;
    e->next = 0;
    return e;
}

static void shm_entry_free(shm_page_t *e) {
    if (!e) return;
    e->next = g_shm_free_list;
    g_shm_free_list = e;
}

#define SHM_CACHE_MAX_PAGES 8192u     /* 最多缓存 32MB，超出即回收 */

static unsigned shm_hash(struct vfs_node *node, uint64_t index) {
    uint64_t key = ((uint64_t)(uintptr_t)node >> 4) ^ (index * 0x9e3779b97f4a7c15ULL);
    return (unsigned)(key & (SHM_BUCKETS - 1));
}

static shm_page_t *shm_find(struct vfs_node *node, uint64_t index) {
    if (!node) return NULL;
    for (shm_page_t *entry = shm_buckets[shm_hash(node, index)]; entry;
         entry = entry->next) {
        if (entry->node == node && entry->index == index) return entry;
    }
    return NULL;
}

uint64_t linux_compat_shm_lookup(struct vfs_node *node, uint64_t page_index) {
    uint64_t flags = shm_lock_irqsave();
    shm_page_t *entry = shm_find(node, page_index);
    uint64_t phys = entry ? entry->phys : 0;
    shm_unlock_irqrestore(flags);
    return phys;
}

void linux_compat_shm_update(struct vfs_node *node, uint32_t offset,
                             const void *data, uint32_t count) {
    uint64_t flags = shm_lock_irqsave();
    uint32_t done = 0;
    while (done < count) {
        uint64_t position = (uint64_t)offset + done;
        uint32_t in_page = position & (PAGE_SIZE - 1);
        uint32_t chunk = PAGE_SIZE - in_page;
        if (chunk > count - done) chunk = count - done;
        shm_page_t *entry = shm_find(node, position / PAGE_SIZE);
        if (entry) memcpy((void *)(uintptr_t)(entry->phys + in_page),
                           (const uint8_t *)data + done, chunk);
        done += chunk;
    }
    shm_unlock_irqrestore(flags);
}

uint64_t linux_compat_shm_page(struct vfs_node *node, uint64_t page_index,
                               void *private_data, int *created) {
    (void)private_data;
    if (created) *created = 0;
    if (!node) return 0;
    uint64_t flags = shm_lock_irqsave();
    shm_page_t *entry = shm_find(node, page_index);
    if (entry) {
        if (!entry->refs && g_shm_cached_pages) g_shm_cached_pages--;
        if (entry->refs != UINT32_MAX) entry->refs++;
        uint64_t phys = entry->phys;
        shm_unlock_irqrestore(flags);
        return phys;
    }
    uint64_t reclaim = g_shm_cached_pages > SHM_CACHE_MAX_PAGES ?
        g_shm_cached_pages - SHM_CACHE_MAX_PAGES : 0;
    shm_unlock_irqrestore(flags);
    if (reclaim) (void)linux_compat_shm_reclaim(reclaim);

    /* VFS I/O can yield. Never hold this spinlock across I/O or PMM
     * allocation (the latter may invoke the page-cache reclaim hook). */
    uint64_t phys = pmm_alloc_page();
    if (!phys) return 0;
    memset((void *)(uintptr_t)phys, 0, PAGE_SIZE);
    uint64_t offset = page_index * PAGE_SIZE;
    if (node->size > offset) {
        uint64_t available = node->size - offset;
        uint32_t want = available > PAGE_SIZE ? PAGE_SIZE : (uint32_t)available;
        if (vfs_read(node, (uint32_t)offset, (void *)(uintptr_t)phys, want) != (int)want) {
            pmm_free_page(phys);
            return 0;
        }
    }

    flags = shm_lock_irqsave();
    while (!g_shm_free_list) {
        shm_unlock_irqrestore(flags);
        uint64_t slab = pmm_alloc_page();
        if (!slab) { pmm_free_page(phys); return 0; }
        flags = shm_lock_irqsave();
        shm_entry_add_slab(slab);
    }
    /* Another core may have populated the same page while we read it. */
    entry = shm_find(node, page_index);
    if (entry) {
        if (!entry->refs && g_shm_cached_pages) g_shm_cached_pages--;
        if (entry->refs != UINT32_MAX) entry->refs++;
        uint64_t winner = entry->phys;
        shm_unlock_irqrestore(flags);
        pmm_free_page(phys);
        return winner;
    }
    shm_page_t *fresh = shm_entry_alloc();
    fresh->node = node;
    fresh->index = page_index;
    fresh->phys = phys;
    fresh->refs = 1;
    unsigned bucket = shm_hash(node, page_index);
    fresh->next = shm_buckets[bucket];
    shm_buckets[bucket] = fresh;
    shm_unlock_irqrestore(flags);
    if (created) *created = 1;
    return phys;
}

void linux_compat_shm_unmap(struct vfs_node *node, uint64_t backing_offset,
                            uint64_t bytes) {
    if (!node || !bytes) return;
    uint64_t flags = shm_lock_irqsave();
    uint64_t first = backing_offset / PAGE_SIZE;
    uint64_t pages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
    for (uint64_t i = 0; i < pages; i++) {
        unsigned bucket = shm_hash(node, first + i);
        shm_page_t **link = &shm_buckets[bucket];
        while (*link) {
            shm_page_t *entry = *link;
            if (entry->node != node || entry->index != first + i) {
                link = &entry->next;
                continue;
            }
            if (entry->refs > 1) { entry->refs--; break; }
            /* 归零：保留为页缓存，等压力回收。 */
            if (entry->refs) {
                entry->refs = 0;
                g_shm_cached_pages++;
            }
            break;
        }
    }
    shm_unlock_irqrestore(flags);
}

/**
 * Detach every shm page-cache entry associated with `node` (freeing zero-ref
 * cached pages and leaving in-use mapped pages pinned in existing VMAs so a
 * subsequent reuse of `node` cannot collide or overwrite live mappings).
 */
void linux_compat_shm_invalidate(struct vfs_node *node) {
    if (!node) return;
    uint64_t flags = shm_lock_irqsave();
    for (unsigned b = 0; b < SHM_BUCKETS; b++) {
        shm_page_t **link = &shm_buckets[b];
        while (*link) {
            shm_page_t *entry = *link;
            if (entry->node != node) {
                link = &entry->next;
                continue;
            }
            *link = entry->next;
            if (entry->refs == 0) {
                pmm_free_page(entry->phys);
                if (g_shm_cached_pages) g_shm_cached_pages--;
            }
            shm_entry_free(entry);
        }
    }
    shm_unlock_irqrestore(flags);
}

/**
 * 回收引用归零的共享文件页缓存。
 * @param want 期望回收的页数（0 表示按上限策略回收）
 * @return 实际回收的页数
 */
uint64_t linux_compat_shm_reclaim(uint64_t want) {
    uint64_t flags = shm_lock_irqsave();
    uint64_t freed = 0;
    for (unsigned b = 0; b < SHM_BUCKETS && (!want || freed < want); b++) {
        shm_page_t **link = &shm_buckets[b];
        while (*link && (!want || freed < want)) {
            shm_page_t *entry = *link;
            if (entry->refs != 0) { link = &entry->next; continue; }
            *link = entry->next;
            pmm_free_page(entry->phys);
            shm_entry_free(entry);
            if (g_shm_cached_pages) g_shm_cached_pages--;
            freed++;
        }
    }
    shm_unlock_irqrestore(flags);
    return freed;
}

static uint64_t futex_lock_irqsave(void) {
    uint64_t flags;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
    spinlock_acquire(&futex_lock);
    return flags;
}

static void futex_unlock_irqrestore(uint64_t flags) {
    spinlock_release(&futex_lock);
    if (flags & 0x200) __asm__ volatile("sti" ::: "memory");
}

/* Flat waiter table with lock-free zero-waiter fast exit on FUTEX_WAKE. */
static void futex_key_of(uint32_t *address, int is_private,
                         uint32_t **out_addr, uint64_t *out_pml4) {
    task_t *task = compat_task();
    uint32_t *key_addr = address;
    uint64_t key_pml4 = (task && task->mm) ? task->mm->pml4_phys : 0;
    if (!is_private) {
        uint64_t phys = vmm_virt_to_phys((uint64_t)(uintptr_t)address);
        if (phys) {
            key_addr = (uint32_t *)(uintptr_t)phys;
            key_pml4 = 1; /* shared physical-address namespace */
        }
    }
    *out_addr = key_addr;
    *out_pml4 = key_pml4;
}

/* Wake up to `max_wake` waiters matching `(key_addr, key_pml4, bitset)`. */
static uint32_t futex_wake_key(uint32_t *key_addr, uint64_t key_pml4,
                               uint32_t max_wake, uint32_t bitset) {
    if (max_wake == 0 ||
        __atomic_load_n(&g_futex_active_waiters, __ATOMIC_ACQUIRE) == 0)
        return 0;
    uint64_t irq = futex_lock_irqsave();
    uint32_t waking = 0;
    uint32_t wake_ids[MAX_TASKS];
    for (unsigned int i = 0; i < MAX_TASKS && waking < max_wake; i++) {
        futex_waiter_t *waiter = &futex_waiters[i];
        if (!waiter->used || waiter->woken ||
            waiter->address != key_addr ||
            waiter->pml4 != key_pml4 ||
            !(waiter->bitset & bitset))
            continue;
        __atomic_store_n(&waiter->woken, 1, __ATOMIC_RELEASE);
        wake_ids[waking++] = waiter->task_id;
    }
    futex_unlock_irqrestore(irq);
    for (uint32_t i = 0; i < waking; i++)
        task_wake_by_id(wake_ids[i]);
    return waking;
}

int linux_compat_futex6(uint32_t *address, int operation, uint32_t value,
                        const void *opaque_timeout, uint32_t *address2,
                        uint32_t bitset) {
    struct linux_timespec {
        int64_t tv_sec;
        int64_t tv_nsec;
    };
    const struct linux_timespec *timeout =
        (const struct linux_timespec *)opaque_timeout;

    if (!address || ((uintptr_t)address & (sizeof(uint32_t) - 1)))
        return compat_set_errno(EINVAL);

    int is_private = (operation & 128) != 0;
    int command = operation & LINUX_FUTEX_COMMAND_MASK;
    int bitset_wait = command == LINUX_FUTEX_WAIT_BITSET;
    int bitset_wake = command == LINUX_FUTEX_WAKE_BITSET;
    if ((bitset_wait || bitset_wake) && bitset == 0)
        return compat_set_errno(EINVAL);
    if (!bitset_wait && !bitset_wake &&
        command != LINUX_FUTEX_WAKE_OP &&
        command != LINUX_FUTEX_CMP_REQUEUE)
        bitset = LINUX_FUTEX_BITSET_MATCH_ANY;

    if (command == LINUX_FUTEX_WAKE || bitset_wake) {
        if (value == 0 ||
            __atomic_load_n(&g_futex_active_waiters, __ATOMIC_ACQUIRE) == 0)
            return 0;
        uint32_t *key_addr = NULL;
        uint64_t key_pml4 = 0;
        futex_key_of(address, is_private, &key_addr, &key_pml4);
        return (int)futex_wake_key(key_addr, key_pml4, value, bitset);
    }

    if (command == LINUX_FUTEX_WAKE_OP) {
        if (!address2 || ((uintptr_t)address2 & (sizeof(uint32_t) - 1)))
            return compat_set_errno(EINVAL);
        uint32_t encoded = bitset;
        int op = (int)((encoded >> 28) & 7u);
        int cmp = (int)((encoded >> 24) & 0xfu);
        int32_t oparg = ((int32_t)(encoded << 8)) >> 20;
        int32_t cmparg = ((int32_t)(encoded << 20)) >> 20;
        if (encoded & (1u << 31))
            oparg = (int32_t)(1u << (oparg & 31));
        if (op > 4 || cmp > 5)
            return compat_set_errno(ENOSYS);

        int32_t oldval = 0;
        uint32_t cur = __atomic_load_n(address2, __ATOMIC_RELAXED);
        for (;;) {
            uint32_t nval = cur;
            switch (op) {
            case 0: nval = (uint32_t)oparg; break;
            case 1: nval = (uint32_t)((int32_t)cur + oparg); break;
            case 2: nval = cur | (uint32_t)oparg; break;
            case 3: nval = cur & ~(uint32_t)oparg; break;
            case 4: nval = cur ^ (uint32_t)oparg; break;
            }
            if (__atomic_compare_exchange_n(address2, &cur, nval, 0,
                                            __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {
                oldval = (int32_t)cur;
                break;
            }
        }
        uint32_t *k1_addr = NULL;
        uint64_t k1_pml4 = 0;
        futex_key_of(address, is_private, &k1_addr, &k1_pml4);
        uint32_t woken = futex_wake_key(k1_addr, k1_pml4, value,
                                        LINUX_FUTEX_BITSET_MATCH_ANY);
        int do_wake2 = 0;
        switch (cmp) {
        case 0: do_wake2 = (oldval == cmparg); break;
        case 1: do_wake2 = (oldval != cmparg); break;
        case 2: do_wake2 = (oldval <  cmparg); break;
        case 3: do_wake2 = (oldval <= cmparg); break;
        case 4: do_wake2 = (oldval >  cmparg); break;
        case 5: do_wake2 = (oldval >= cmparg); break;
        }
        if (do_wake2) {
            uint32_t val2 = (uint32_t)(uintptr_t)opaque_timeout;
            uint32_t *k2_addr = NULL;
            uint64_t k2_pml4 = 0;
            futex_key_of(address2, is_private, &k2_addr, &k2_pml4);
            woken += futex_wake_key(k2_addr, k2_pml4, val2,
                                    LINUX_FUTEX_BITSET_MATCH_ANY);
        }
        return (int)woken;
    }

    if (command == LINUX_FUTEX_REQUEUE || command == LINUX_FUTEX_CMP_REQUEUE) {
        if (!address2 || ((uintptr_t)address2 & (sizeof(uint32_t) - 1)))
            return compat_set_errno(EINVAL);
        uint32_t *k1_addr = NULL, *k2_addr = NULL;
        uint64_t k1_pml4 = 0, k2_pml4 = 0;
        futex_key_of(address, is_private, &k1_addr, &k1_pml4);
        futex_key_of(address2, is_private, &k2_addr, &k2_pml4);
        uint32_t val2 = (uint32_t)(uintptr_t)opaque_timeout;
        uint64_t irq = futex_lock_irqsave();
        if (command == LINUX_FUTEX_CMP_REQUEUE &&
            __atomic_load_n(address, __ATOMIC_ACQUIRE) != bitset) {
            futex_unlock_irqrestore(irq);
            return compat_set_errno(EAGAIN);
        }
        uint32_t waking = 0, requeued = 0;
        uint32_t wake_ids[MAX_TASKS];
        for (unsigned int i = 0; i < MAX_TASKS; i++) {
            futex_waiter_t *waiter = &futex_waiters[i];
            if (!waiter->used || waiter->woken ||
                waiter->address != k1_addr || waiter->pml4 != k1_pml4)
                continue;
            if (waking < value) {
                __atomic_store_n(&waiter->woken, 1, __ATOMIC_RELEASE);
                wake_ids[waking++] = waiter->task_id;
            } else if (requeued < val2) {
                waiter->address = k2_addr;
                waiter->pml4 = k2_pml4;
                requeued++;
            } else {
                break;
            }
        }
        futex_unlock_irqrestore(irq);
        for (uint32_t i = 0; i < waking; i++)
            task_wake_by_id(wake_ids[i]);
        return (int)(command == LINUX_FUTEX_CMP_REQUEUE ? (waking + requeued) : waking);
    }
    if (command != LINUX_FUTEX_WAIT && !bitset_wait)
        return compat_set_errno(ENOSYS);
    if ((operation & LINUX_FUTEX_CLOCK_REALTIME) && !bitset_wait)
        return compat_set_errno(ENOSYS);
    if (__atomic_load_n(address, __ATOMIC_ACQUIRE) != value)
        return compat_set_errno(EAGAIN);

    int timeout_ms = -1;
    uint64_t absolute_deadline = UINT64_MAX;
    if (timeout) {
        if (timeout->tv_sec < 0 || timeout->tv_nsec < 0 ||
            timeout->tv_nsec >= 1000000000LL)
            return compat_set_errno(EINVAL);
        uint64_t millis = (uint64_t)timeout->tv_sec * 1000ULL +
                          ((uint64_t)timeout->tv_nsec + 999999ULL) / 1000000ULL;
        if (bitset_wait) {
            uint32_t frequency = pit_get_frequency_hz();
            absolute_deadline = frequency ?
                ((uint64_t)timeout->tv_sec * frequency +
                 ((uint64_t)timeout->tv_nsec * frequency +
                  999999999ULL) / 1000000000ULL) : 0;
            timeout_ms = 0;
        } else {
            timeout_ms = millis > INT32_MAX ? INT32_MAX : (int)millis;
        }
    }

    uint32_t *key_addr = NULL;
    uint64_t key_pml4 = 0;
    futex_key_of(address, is_private, &key_addr, &key_pml4);
    uint64_t irq = futex_lock_irqsave();
    if (__atomic_load_n(address, __ATOMIC_ACQUIRE) != value) {
        futex_unlock_irqrestore(irq);
        return compat_set_errno(EAGAIN);
    }
    futex_waiter_t *waiter = NULL;
    for (unsigned int i = 0; i < MAX_TASKS; i++) {
        if (futex_waiters[i].used) continue;
        waiter = &futex_waiters[i];
        memset(waiter, 0, sizeof(*waiter));
        waiter->used = 1;
        waiter->task_id = compat_task() ? compat_task()->id : 0;
        waiter->bitset = bitset;
        waiter->address = key_addr;
        waiter->pml4 = key_pml4;
        __atomic_fetch_add(&g_futex_active_waiters, 1, __ATOMIC_RELEASE);
        break;
    }
    futex_unlock_irqrestore(irq);
    if (!waiter) {
        console_puts("[COMPAT-FULL] futex_waiters\n");
        return compat_set_errno(EAGAIN);
    }
    uint64_t deadline = timeout_deadline(timeout_ms);

    int result = 0;
    uint32_t spins = 0;
    for (;;) {
        if (__atomic_load_n(address, __ATOMIC_ACQUIRE) != value) break;
        if (__atomic_load_n(&waiter->woken, __ATOMIC_ACQUIRE)) break;
        int expired = bitset_wait && timeout ?
            (int64_t)(pit_get_ticks() - absolute_deadline) >= 0 :
            timeout_expired(timeout_ms, deadline);
        if (expired) {
            result = compat_set_errno(ETIMEDOUT);
            break;
        }
        if (spins++ < 8U) task_yield();
        else task_sleep_ticks(1);
    }

    irq = futex_lock_irqsave();
    memset(waiter, 0, sizeof(*waiter));
    __atomic_fetch_sub(&g_futex_active_waiters, 1, __ATOMIC_RELEASE);
    futex_unlock_irqrestore(irq);
    return result;
}

int linux_compat_futex(uint32_t *address, int operation, uint32_t value,
                       const void *timeout) {
    return linux_compat_futex6(address, operation, value, timeout, NULL,
                               LINUX_FUTEX_BITSET_MATCH_ANY);
}
