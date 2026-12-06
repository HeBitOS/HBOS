/**
 * @file    syscall.c
 * @brief   HBOS 系统调用分发器
 *
 * 接收来自 int 0x80 汇编 stub 的系统调用帧，
 * 根据系统调用号分发到对应的 POSIX 实现函数。
 *
 * 返回值约定:
 *   - 成功: 返回非负值（具体含义因调用而异）
 *   - 失败: 返回负的 errno 值（如 -ENOENT）
 */

#include "tty.h"
#include <stdint.h>

#include "errno.h"
#include "fcntl.h"
#include "sys/stat.h"
#include "sys/wait.h"
#include "sys/dirent.h"
#include "syscall.h"
#include "unistd.h"
#include "core/task.h"
#include "core/cpu.h"
#include "core/vmm.h"
#include "core/pmm.h"
#include "smp.h"
#include "fd.h"
#include "string.h"
#include "acpi.h"
#include "rtc.h"
#include "net.h"
#include "signal.h"
#include "fs.h"
#include "graphics/graphics.h"   /* console_puts/console_putchar：syscall 跟踪日志 */
#include "core/heap.h"
#include "elf.h"
#include "user/ldso.h"
#include "user/hax_app.h"
#include "vfs.h"
#include "version.h"
#include "app/api/gui_service.h"
#include "tls.h"
#include "https.h"
#include "linux_compat.h"

#define SYSCALL_HTTPS_MAX_SIZE (2u * 1024u * 1024u)

/* 跟踪辅助：定义在 linux_syscall_dispatch_frame 之前，clone/mmap 等更早
 * 的路径也要用，这里前置声明。 */
static void trace_put_udec(uint64_t value);
static void trace_put_hex(uint64_t value);


/**
 * 将 POSIX 函数返回值转换为系统调用返回值
 * POSIX 函数通过 errno 全局变量报告错误，
 * 系统调用通过负返回值报告错误。
 */
static uint64_t finish_syscall(long ret) {
    if (ret < 0 && errno > 0)
        return (uint64_t)(-(int64_t)errno);
    return (uint64_t)ret;
}

static uint64_t vm_protection_flags(int protection) {
    uint64_t flags = VMM_P;
    if (protection != 0) flags |= VMM_U;
    if (protection & 0x02) flags |= VMM_W;  /* PROT_WRITE */
    if (!(protection & 0x04)) flags |= VMM_NX; /* !PROT_EXEC */
    return flags;
}

static int protect_user_range(uint64_t address, size_t length,
                              int protection) {
    if (!length || (address & (PAGE_SIZE - 1)) ||
        (protection & ~0x07) ||
        address >= 0x0000800000000000ULL ||
        length > 0x0000800000000000ULL - address)
        return -EINVAL;
    uint64_t rounded = (uint64_t)length;
    if (rounded > UINT64_MAX - (PAGE_SIZE - 1)) return -EINVAL;
    rounded = (rounded + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
    /* 未提交的页跳过保护变更（Linux 对未映射页的 mprotect 只是登记，
     * 不会失败）。原来任何一页没有物理页就整调用 -ENOMEM。 */
    for (uint64_t offset = 0; offset < rounded; offset += PAGE_SIZE) {
        if (!vmm_get_phys(address + offset)) continue;
        (void)0;
    }
    uint64_t flags = vm_protection_flags(protection);
    vmm_protect_range(address, rounded, flags);
    return 0;
}

/*
 * Structures crossing the native Linux x86-64 syscall boundary must not be
 * passed straight to HBOS.  Keeping these small adapters here avoids a
 * second VFS/socket implementation while preserving the byte-for-byte ABI
 * expected by unmodified musl/glibc binaries.
 */
typedef struct {
    uint64_t st_dev;
    uint64_t st_ino;
    uint64_t st_nlink;
    uint32_t st_mode;
    uint32_t st_uid;
    uint32_t st_gid;
    uint32_t pad0;
    uint64_t st_rdev;
    int64_t st_size;
    int64_t st_blksize;
    int64_t st_blocks;
    int64_t st_atime;
    int64_t st_atime_nsec;
    int64_t st_mtime;
    int64_t st_mtime_nsec;
    int64_t st_ctime;
    int64_t st_ctime_nsec;
    int64_t reserved[3];
} linux_x86_stat_t;

/* statx(2) 结构（kernel uapi/linux/stat.h）。glibc 2.28+ 的 fstatat/stat
 * 会优先走这条，Chromium 的 file_util 也在用。字段顺序与内核一模一样，
 * 唯一要小心的是 stx_mask 必须与真正填过的字段对上，否则调用方会读垃圾。 */
typedef struct {
    uint32_t stx_mask;
    uint32_t stx_blksize;
    uint64_t stx_attributes;
    uint32_t stx_nlink;
    uint32_t stx_uid;
    uint32_t stx_gid;
    uint16_t stx_mode;
    uint16_t __spare0;
    uint64_t stx_ino;
    uint64_t stx_size;
    uint64_t stx_blocks;
    uint64_t stx_attributes_mask;
    struct { int64_t tv_sec; uint32_t tv_nsec; int32_t __res; } stx_atime;
    struct { int64_t tv_sec; uint32_t tv_nsec; int32_t __res; } stx_btime;
    struct { int64_t tv_sec; uint32_t tv_nsec; int32_t __res; } stx_ctime;
    struct { int64_t tv_sec; uint32_t tv_nsec; int32_t __res; } stx_mtime;
    uint32_t stx_rdev_major, stx_rdev_minor;
    uint32_t stx_dev_major, stx_dev_minor;
    uint64_t stx_mnt_id;
    uint32_t stx_dio_mem_align;
    uint32_t stx_dio_offset_align;
    uint64_t __spare3[12];
} linux_x86_statx_t;

#define HBOS_STATX_BASIC_STATS 0x7ffu

typedef struct {
    void *base;
    uint64_t length;
} linux_x86_iovec_t;

typedef struct {
    void *name;
    uint32_t name_length;
    uint32_t name_padding;
    linux_x86_iovec_t *vectors;
    uint64_t vector_count;
    void *control;
    uint64_t control_length;
    int32_t flags;
    uint32_t flags_padding;
} linux_x86_msghdr_t;

typedef struct {
    uint64_t length;
    int32_t level;
    int32_t type;
} linux_x86_cmsghdr_t;

typedef struct {
    uint64_t handler;
    uint64_t flags;
    uint64_t restorer;
    uint64_t mask;
} linux_x86_sigaction_t;

/* Linux x86-64 rt_sigframe ABI (glibc-visible layout).  The ucontext below
 * uses the kernel layout: glibc reads uc_flags..uc_sigmask at the same
 * offsets, treats the 120 pad bytes as the growth area of its own 1024-bit
 * sigset_t, and never looks at the trailing __fpregs_mem pointer unless it
 * restores FP state via setcontext (we do not save FPU state, so it stays
 * NULL and uc_flags stays 0).  Offsets were verified against glibc 2.43
 * x86-64 headers and a live host probe. */
typedef struct {
    uint64_t ss_sp;
    uint32_t ss_flags;
    uint32_t ss_pad;
    uint64_t ss_size;
} linux_x86_stack_t;

typedef struct {
    int32_t si_signo;
    int32_t si_errno;
    int32_t si_code;
    int32_t si_pad0;
    union {
        uint8_t raw[112];
        struct {
            int32_t si_pid;
            int32_t si_uid;
        } kill_field;
        struct {
            void *si_addr;
            int16_t si_addr_lsb;
        } fault_field;
    } si_fields;
} linux_x86_siginfo_t;

typedef struct {
    uint64_t gregs[23];   /* REG_R8 .. REG_CR2, see LINUX_REG_* below */
    void *fpregs;         /* always NULL: FPU state is not saved */
    uint64_t reserved[8];
} linux_x86_mcontext_t;

typedef struct {
    uint64_t uc_flags;
    void *uc_link;
    linux_x86_stack_t uc_stack;
    linux_x86_mcontext_t uc_mcontext;
    uint64_t uc_sigmask;  /* kernel sigset (64 signals); pad follows */
    uint8_t uc_unused[120];
    void *uc_fpregs_mem;  /* kernel layout only, unused */
} linux_x86_ucontext_t;

typedef struct {
    void *pretcode;
    linux_x86_ucontext_t uc;
    linux_x86_siginfo_t info;
} linux_x86_rt_sigframe_t;

typedef struct {
    int64_t uptime;
    uint64_t loads[3];
    uint64_t totalram;
    uint64_t freeram;
    uint64_t sharedram;
    uint64_t bufferram;
    uint64_t totalswap;
    uint64_t freeswap;
    uint16_t procs;
    uint16_t pad;
    uint32_t alignment_pad;
    uint64_t totalhigh;
    uint64_t freehigh;
    uint32_t mem_unit;
    uint32_t reserved;
} linux_x86_sysinfo_t;

typedef struct {
    uint64_t current;
    uint64_t maximum;
} linux_x86_rlimit64_t;

typedef struct {
    int64_t seconds;
    int64_t microseconds;
} linux_x86_timeval_t;

typedef struct {
    linux_x86_timeval_t user_time;
    linux_x86_timeval_t system_time;
    int64_t max_resident_set;
    int64_t integral_shared_memory;
    int64_t integral_unshared_data;
    int64_t integral_unshared_stack;
    int64_t minor_faults;
    int64_t major_faults;
    int64_t swaps;
    int64_t block_inputs;
    int64_t block_outputs;
    int64_t messages_sent;
    int64_t messages_received;
    int64_t signals_received;
    int64_t voluntary_switches;
    int64_t involuntary_switches;
} linux_x86_rusage_t;

_Static_assert(sizeof(linux_x86_sysinfo_t) == 112,
               "Linux x86-64 sysinfo ABI size");
_Static_assert(sizeof(linux_x86_rusage_t) == 144,
               "Linux x86-64 rusage ABI size");

static uint64_t linux_sysinfo(linux_x86_sysinfo_t *information) {
    if (!information) return (uint64_t)(-EFAULT);
    memset(information, 0, sizeof(*information));
    uint32_t frequency = pit_get_frequency_hz();
    information->uptime = frequency ?
        (int64_t)(pit_get_ticks() / frequency) : 0;
    information->totalram = pmm_get_total_mem();
    information->freeram = pmm_get_free_mem();
    int processes = task_get_count();
    information->procs = processes > UINT16_MAX ? UINT16_MAX :
                         (uint16_t)processes;
    information->mem_unit = 1;
    return 0;
}

static int linux_user_range_writable(uint64_t address, uint64_t length);
static int linux_user_range_mapped(uint64_t address, uint64_t length);

static uint64_t linux_prlimit64(int pid, unsigned int resource,
                                const linux_x86_rlimit64_t *new_limit,
                                linux_x86_rlimit64_t *old_limit) {
    if (pid != 0 && (uint32_t)pid != task_get_process_id())
        return (uint64_t)(-ESRCH);
    if (resource >= 16) return (uint64_t)(-EINVAL);
    /* 目标缓冲区必须"已映射且可写"。这不只是防御性检查：Chromium 的
     * base::internal::CheckMemoryReadOnly() 故意把一个只读页当输出缓冲区
     * 传进来（写成功就说明这页不是只读的），并且要求返回 -1/EFAULT。
     * 内核若不做页权限检查，prlimit64 会返回 0，它的 CHECK 立刻 int3。
     * 顺带一提：CR0.WP 没开，ring0 真正写只读页不会 #PF，所以这类校验
     * 只能落在系统调用入口上。 */
    if (old_limit &&
        !linux_user_range_writable((uint64_t)(uintptr_t)old_limit,
                                   sizeof(*old_limit)))
        return (uint64_t)(-EFAULT);
    if (new_limit &&
        !linux_user_range_mapped((uint64_t)(uintptr_t)new_limit,
                                 sizeof(*new_limit)))
        return (uint64_t)(-EFAULT);
    const uint64_t infinity = UINT64_MAX;
    linux_x86_rlimit64_t value = {infinity, infinity};
    switch (resource) {
        case 2: /* RLIMIT_DATA */
            value.current = value.maximum = TASK_USER_HEAP_SIZE;
            break;
        case 3: /* RLIMIT_STACK */
            value.current = value.maximum = 1024ULL * 1024ULL;
            break;
        case 6: /* RLIMIT_NPROC */
            value.current = value.maximum = MAX_TASKS;
            break;
        case 7: /* RLIMIT_NOFILE */
            value.current = value.maximum = POSIX_MAX_FDS;
            break;
        default:
            break;
    }
    if (old_limit) *old_limit = value;
    if (new_limit && (new_limit->current != value.current ||
                      new_limit->maximum != value.maximum))
        return (uint64_t)(-EPERM);
    return 0;
}

static uint64_t linux_getrusage(int who, linux_x86_rusage_t *usage) {
    if (!usage) return (uint64_t)(-EFAULT);
    if (!linux_user_range_writable((uint64_t)(uintptr_t)usage, sizeof(*usage)))
        return (uint64_t)(-EFAULT);
    if (who != 0 && who != -1 && who != 1)
        return (uint64_t)(-EINVAL);
    memset(usage, 0, sizeof(*usage));
    task_t *cur = task_current();
    if (cur) {
        if (who == -1) {
            uint64_t pages = __atomic_load_n(&cur->child_peak_rss_pages,
                                             __ATOMIC_RELAXED);
            usage->max_resident_set = (int64_t)(pages * (PAGE_SIZE / 1024ULL));
        } else if (cur->mm) {
            uint64_t pages = __atomic_load_n(&cur->mm->peak_rss_pages,
                                             __ATOMIC_RELAXED);
            usage->max_resident_set = (int64_t)(pages * (PAGE_SIZE / 1024ULL));
        }
    }
    return 0;
}

static uint64_t linux_prctl(uint64_t option, uint64_t argument2,
                            uint64_t argument3, uint64_t argument4,
                            uint64_t argument5) {
    (void)argument3;
    (void)argument4;
    (void)argument5;
    task_t *task = task_current();
    if (!task) return (uint64_t)(-ESRCH);
    switch (option) {
        case 1: /* PR_SET_PDEATHSIG */
            if (argument2 >= _NSIG) return (uint64_t)(-EINVAL);
            task->parent_death_signal = (uint8_t)argument2;
            return 0;
        case 2: /* PR_GET_PDEATHSIG */
            if (!argument2) return (uint64_t)(-EFAULT);
            *(int *)(uintptr_t)argument2 = task->parent_death_signal;
            return 0;
        case 3: /* PR_GET_DUMPABLE */
            return task->dumpable ? 1 : 0;
        case 4: /* PR_SET_DUMPABLE */
            if (argument2 > 1) return (uint64_t)(-EINVAL);
            task->dumpable = argument2 != 0;
            return 0;
        case 15: { /* PR_SET_NAME */
            if (!argument2) return (uint64_t)(-EFAULT);
            const char *name = (const char *)(uintptr_t)argument2;
            size_t length = strnlen(name, 15);
            memcpy(task->name, name, length);
            task->name[length] = '\0';
            return 0;
        }
        case 16: /* PR_GET_NAME */
            if (!argument2) return (uint64_t)(-EFAULT);
            memset((void *)(uintptr_t)argument2, 0, 16);
            strncpy((char *)(uintptr_t)argument2, task->name, 15);
            return 0;
        case 21: /* PR_GET_SECCOMP */
            return 0;
        case 22: /* PR_SET_SECCOMP: --no-sandbox 下不装过滤器 */
            return 0;
        case 29: /* PR_SET_TIMERSLACK */
            return 0;
        case 30: /* PR_GET_TIMERSLACK */
            return 50000;                       /* 内核默认 50us */
        case 36: /* PR_SET_CHILD_SUBREAPER */
            task->child_subreaper = argument2 != 0;
            return 0;
        case 37: /* PR_GET_CHILD_SUBREAPER */
            if (!argument2) return (uint64_t)(-EFAULT);
            *(int *)(uintptr_t)argument2 = task->child_subreaper ? 1 : 0;
            return 0;
        case 41: /* PR_SET_THP_DISABLE */
        case 42: /* PR_GET_THP_DISABLE */
            return 0;
        case 23: /* PR_CAPBSET_READ: no ambient capabilities */
            return 0;
        case 38: /* PR_SET_NO_NEW_PRIVS */
            if (argument2 != 1 || argument3 || argument4 || argument5)
                return (uint64_t)(-EINVAL);
            task->no_new_privs = true;
            return 0;
        case 39: /* PR_GET_NO_NEW_PRIVS */
            if (argument2 || argument3 || argument4 || argument5)
                return (uint64_t)(-EINVAL);
            return task->no_new_privs ? 1 : 0;
        /* PR_SET_VMA = 0x53564d41（连字符构成 "VM A" 的 ASCII 拼法）。
         * Chromium 的 PartitionAlloc 每次建池都会
         *   prctl(PR_SET_VMA, PR_SET_VMA_ANON_NAME, addr, len, name)
         * 给匿名映射起名字（Linux 5.17+）。原来落到 default 返回 EINVAL，
         * 实测 r85 里 renderer/utility 每轮刷一串
         *   [ERRNO] nr=157 ... EINVAL      (a0=0x53564D41, a1=0)
         * 命名是纯诊断功能，接受并忽略即可；拒绝反而让上层把这条路径
         * 当成"prctl 不可用"而降级。 */
        case 0x53564d41ULL: /* PR_SET_VMA */
            return 0;
        default:
            return (uint64_t)(-EINVAL);
    }
}

static uint64_t linux_tgkill(int tgid, int tid, int signal_number) {
    if (tgid <= 0 || tid <= 0 || signal_number < 0 ||
        signal_number >= _NSIG)
        return (uint64_t)(-EINVAL);
    const task_t *target = task_get_by_id((uint32_t)tid);
    if (!target || target->state == TASK_TERMINATED ||
        target->thread_group_id != (uint32_t)tgid)
        return (uint64_t)(-ESRCH);
    if (signal_number == 0) return 0;
    return task_kill((uint32_t)tid, signal_number) == 0 ? 0 :
           (uint64_t)(-ESRCH);
}

typedef struct {
    int64_t seconds;
    int64_t nanoseconds;
} linux_x86_timespec_t;

static inline uint64_t hbos_rdtsc(void) {
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static inline void hbos_cpuid(uint32_t leaf, uint32_t *eax, uint32_t *ebx,
                              uint32_t *ecx, uint32_t *edx) {
    __asm__ volatile("cpuid"
                     : "=a"(*eax), "=b"(*ebx), "=c"(*ecx), "=d"(*edx)
                     : "a"(leaf), "c"(0));
}

static uint64_t detect_tsc_hz(void) {
    uint32_t eax, ebx, ecx, edx;
    hbos_cpuid(0, &eax, &ebx, &ecx, &edx);
    uint32_t max_basic = eax;
    if (max_basic >= 0x15U) {
        hbos_cpuid(0x15U, &eax, &ebx, &ecx, &edx);
        if (eax > 0 && ebx > 0) {
            uint64_t crystal = ecx ? (uint64_t)ecx : 24000000ULL;
            return (crystal * (uint64_t)ebx) / (uint64_t)eax;
        }
    }
    hbos_cpuid(0x40000000U, &eax, &ebx, &ecx, &edx);
    if (eax >= 0x40000010U &&
        ebx == 0x4b4d564bU && ecx == 0x564b4d56U && edx == 0x4dU) {
        hbos_cpuid(0x40000010U, &eax, &ebx, &ecx, &edx);
        if (eax > 0) return (uint64_t)eax * 1000ULL;
    }
    if (max_basic >= 0x16U) {
        hbos_cpuid(0x16U, &eax, &ebx, &ecx, &edx);
        if ((eax & 0xFFFFU) > 0) return (uint64_t)(eax & 0xFFFFU) * 1000000ULL;
    }
    uint64_t rflags = 0;
    __asm__ volatile("pushfq; pop %0" : "=r"(rflags));
    __asm__ volatile("sti" ::: "memory");
    uint32_t freq = pit_get_frequency_hz();
    if (!freq) freq = 100;
    uint64_t t0 = pit_get_ticks();
    while (pit_get_ticks() == t0) __asm__ volatile("pause");
    uint64_t r0 = hbos_rdtsc();
    uint64_t t1 = pit_get_ticks();
    while (pit_get_ticks() < t1 + 5) __asm__ volatile("pause");
    uint64_t r1 = hbos_rdtsc();
    if (!(rflags & 0x200ULL)) __asm__ volatile("cli" ::: "memory");
    uint64_t hz = ((r1 - r0) * (uint64_t)freq) / 5ULL;
    return hz ? hz : 2000000000ULL;
}

static uint64_t g_cached_tsc_hz;
static volatile int g_tsc_hz_state; /* 0=uninit, 1=initing, 2=ready */

uint64_t linux_get_tsc_hz(void) {
    if (__atomic_load_n(&g_tsc_hz_state, __ATOMIC_ACQUIRE) == 2 &&
        g_cached_tsc_hz > 0)
        return g_cached_tsc_hz;
    uint64_t hz = detect_tsc_hz();
    int expected = 0;
    if (__atomic_compare_exchange_n(&g_tsc_hz_state, &expected, 2, 0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
        g_cached_tsc_hz = hz;
    }
    return g_cached_tsc_hz ? g_cached_tsc_hz : hz;
}

static inline uint64_t ticks_to_ns_fast(uint64_t count, uint64_t hz) {
    if (!hz) return 0;
    uint64_t secs = count / hz;
    uint64_t rem = count % hz;
    uint64_t rem_ns = (hz <= (UINT64_MAX / 1000000000ULL))
        ? ((rem * 1000000000ULL) / hz)
        : (uint64_t)(((__uint128_t)rem * 1000000000ULL) / hz);
    return secs * 1000000000ULL + rem_ns;
}

static int linux_clock_now(int clock_id, linux_x86_timespec_t *time) {
    static uint64_t realtime_epoch_base;
    static uint64_t realtime_ns_base;
    static bool realtime_initialized;
    static uint64_t tsc_hz;
    static uint64_t tsc_base;
    static uint64_t mono_base_ns;
    static volatile int tsc_state; /* 0=uninit, 1=initing, 2=ready */
    if (!time) return -EFAULT;

    if (__atomic_load_n(&tsc_state, __ATOMIC_ACQUIRE) != 2) {
        int expected = 0;
        if (__atomic_compare_exchange_n(&tsc_state, &expected, 1, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            uint32_t frequency = pit_get_frequency_hz();
            uint64_t ticks = pit_get_ticks();
            mono_base_ns = ticks_to_ns_fast(ticks, frequency);
            tsc_hz = detect_tsc_hz();
            g_cached_tsc_hz = tsc_hz;
            __atomic_store_n(&g_tsc_hz_state, 2, __ATOMIC_RELEASE);
            tsc_base = hbos_rdtsc();
            console_puts("[TSC] hz=");
            trace_put_udec(tsc_hz);
            console_putchar('\n');
            __atomic_store_n(&tsc_state, 2, __ATOMIC_RELEASE);
        } else {
            while (__atomic_load_n(&tsc_state, __ATOMIC_ACQUIRE) != 2)
                __asm__ volatile("pause");
        }
    }

    uint64_t now_tsc = hbos_rdtsc();
    uint64_t delta = (now_tsc >= tsc_base) ? (now_tsc - tsc_base) : 0;
    uint64_t mono_ns = mono_base_ns + ticks_to_ns_fast(delta, tsc_hz);

    switch (clock_id) {
        case 0: /* CLOCK_REALTIME */
        case 5: /* CLOCK_REALTIME_COARSE */
            if (!realtime_initialized) {
                realtime_epoch_base = rtc_timestamp();
                realtime_ns_base = mono_ns;
                realtime_initialized = true;
            }
            {
                uint64_t elapsed_ns = (mono_ns >= realtime_ns_base) ?
                    (mono_ns - realtime_ns_base) : 0;
                time->seconds = (int64_t)(realtime_epoch_base +
                                           elapsed_ns / 1000000000ULL);
                time->nanoseconds = (clock_id == 5) ? 0 :
                    (int64_t)(elapsed_ns % 1000000000ULL);
            }
            return 0;
        case 1: /* CLOCK_MONOTONIC */
        case 2: /* CLOCK_PROCESS_CPUTIME_ID */
        case 3: /* CLOCK_THREAD_CPUTIME_ID */
        case 4: /* CLOCK_MONOTONIC_RAW */
        case 6: /* CLOCK_MONOTONIC_COARSE */
        case 7: /* CLOCK_BOOTTIME */
            time->seconds = (int64_t)(mono_ns / 1000000000ULL);
            time->nanoseconds = (clock_id == 6) ? 0 :
                (int64_t)(mono_ns % 1000000000ULL);
            return 0;
        default:
            return -EINVAL;
    }
}

static uint64_t linux_clock_gettime(int clock_id,
                                    linux_x86_timespec_t *time) {
    if (clock_id < 0) clock_id = 1; /* dynamic CPU clock IDs (pthread_getcpuclockid) */
    int result = linux_clock_now(clock_id, time);
    return result < 0 ? (uint64_t)(int64_t)result : 0;
}

static uint64_t linux_clock_nanosleep(int clock_id, int flags,
                                      const void *request,
                                      void *remaining) {
    const linux_x86_timespec_t *duration =
        (const linux_x86_timespec_t *)request;
    linux_x86_timespec_t *left = (linux_x86_timespec_t *)remaining;
    if (!duration) return (uint64_t)(-EFAULT);
    if ((clock_id != 0 && clock_id != 1) || (flags & ~1) ||
        duration->seconds < 0 || duration->nanoseconds < 0 ||
        duration->nanoseconds >= 1000000000LL)
        return (uint64_t)(-EINVAL);

    uint64_t milliseconds;
    if (flags & 1) {
        linux_x86_timespec_t now;
        int result = linux_clock_now(clock_id, &now);
        if (result < 0) return (uint64_t)(int64_t)result;
        if (duration->seconds < now.seconds ||
            (duration->seconds == now.seconds &&
             duration->nanoseconds <= now.nanoseconds)) {
            milliseconds = 0;
        } else {
            uint64_t seconds = (uint64_t)(duration->seconds - now.seconds);
            int64_t nanos = duration->nanoseconds - now.nanoseconds;
            if (nanos < 0) {
                seconds--;
                nanos += 1000000000LL;
            }
            if (seconds > UINT64_MAX / 1000ULL)
                return (uint64_t)(-EINVAL);
            milliseconds = seconds * 1000ULL +
                           ((uint64_t)nanos + 999999ULL) / 1000000ULL;
        }
    } else {
        if ((uint64_t)duration->seconds > UINT64_MAX / 1000ULL)
            return (uint64_t)(-EINVAL);
        milliseconds = (uint64_t)duration->seconds * 1000ULL +
                       ((uint64_t)duration->nanoseconds + 999999ULL) /
                       1000000ULL;
    }
    if (milliseconds > 0) {
        while (milliseconds > 60000ULL) {
            uint64_t t = pit_ticks_from_ms(60000U);
            task_sleep_ticks(t ? t : 1);
            milliseconds -= 60000ULL;
        }
        uint64_t t = pit_ticks_from_ms((uint32_t)milliseconds);
        task_sleep_ticks(t ? t : 1);
    } else if (!(flags & 1) && duration->nanoseconds >= 1000LL) {
        usleep((useconds_t)(duration->nanoseconds / 1000LL));
    }
    if (left) memset(left, 0, sizeof(*left));
    return 0;
}

/* 判断一段用户虚拟地址是否还能分配。
 *
 * 只查 vmm_get_phys() 是不够的：Chromium 的 PartitionAlloc 启动时先
 * mmap(NULL, 32 GiB, PROT_NONE) 预留地址池，而我们为了不占 32 GiB 物理
 * 内存，对 PROT_NONE 只登记 VMA、不建页表——于是池子里每一页
 * vmm_get_phys() 都是 0，"看起来全空"。接下来的普通 mmap 从
 * 0x100000000000 往上扫，第一步就落进池子内部，随后 PA 用
 * mprotect(PROT_READ|WRITE) 提交池内页时，同一段 VA 上就有了两份互不
 * 知情的使用者：堆元数据互相踩 → partition_alloc 报
 * DoubleFreeOrCorruptionDetected / OnNoMemory。
 *
 * 正确做法是把已有 VMA 的覆盖范围也算作"已占用"。 */
static int linux_va_range_free(task_t *owner, uint64_t address, size_t pages) {
    if (!pages || address >= 0x0000800000000000ULL) return 0;
    uint64_t span = (uint64_t)pages * PAGE_SIZE;
    if (span > 0x0000800000000000ULL - address) return 0;
    uint64_t end = address + span;
    if (owner && owner->mm) {
        for (vm_area_t *area = owner->mm->areas; area; area = area->next) {
            if (address < area->end && end > area->start) return 0;
        }
    }
    for (uint64_t va = address; va < end; va += PAGE_SIZE)
        if (vmm_get_phys(va)) return 0;
    return 1;
}

/* 在 [0x100000000000, limit) 里找一段没有任何 VMA 覆盖的空洞。
 *
 * 不能逐页扫：PartitionAlloc 那个 32 GiB 预留区就有 840 万页，TCG 下每
 * 次 mmap 扫一遍等于卡死。这里改成"按 VMA 跳跃"：撞到哪个区就跳到它的
 * 末尾，只有确认无 VMA 覆盖时才逐页核对残留页表项。 */
static uint64_t linux_va_find_free_aligned(task_t *owner, size_t pages,
                                           uint64_t limit, uint64_t align) {
    if (align < PAGE_SIZE) align = PAGE_SIZE;
    uint64_t align_mask = align - 1;
    uint64_t span = (uint64_t)pages * PAGE_SIZE;
    uint64_t candidate = (0x0000100000000000ULL + align_mask) & ~align_mask;
    for (int hops = 0; hops < 65536; hops++) {
        if (candidate >= limit || span >= limit - candidate) return 0;
        uint64_t skip_to = 0;
        if (owner && owner->mm) {
            for (vm_area_t *area = owner->mm->areas; area; area = area->next) {
                if (area->start < candidate + span && area->end > candidate) {
                    if (area->end > skip_to) skip_to = area->end;
                }
            }
        }
        if (skip_to) {
            candidate = (skip_to + align_mask) & ~align_mask;
            continue;
        }
        uint64_t mapped = 0;
        for (uint64_t va = candidate; va < candidate + span; va += PAGE_SIZE) {
            if (vmm_get_phys(va)) { mapped = va; break; }
        }
        if (!mapped) return candidate;
        candidate = (mapped + PAGE_SIZE + align_mask) & ~align_mask;
    }
    return 0;
}

static uint64_t linux_va_find_free(task_t *owner, size_t pages,
                                   uint64_t limit) {
    return linux_va_find_free_aligned(owner, pages, limit, PAGE_SIZE);
}

static uint64_t linux_madvise(uint64_t address, uint64_t length, int advice) {
    task_mm_t *locked_mm __attribute__((cleanup(task_mm_unlock))) =
        task_mm_lock_current();
    if (address & (PAGE_SIZE - 1)) return (uint64_t)(-EINVAL);
    if (!length) return 0;
    if (address >= 0x0000800000000000ULL ||
        length > 0x0000800000000000ULL - address ||
        length > UINT64_MAX - (PAGE_SIZE - 1))
        return (uint64_t)(-EINVAL);
    uint64_t rounded = (length + PAGE_SIZE - 1) &
                       ~(uint64_t)(PAGE_SIZE - 1);
    /* madvise 是**建议性**调用：不能因为 advice 不认识就返回 EINVAL。
     * 实测 Chromium 156 会带 0x66/0xffffffff 这种非标准值过来，还会用
     * MADV_WIPEONFORK(18)（PartitionAlloc 给元数据区用），原来一律 EINVAL，
     * 拿到非 0 返回的调用方直接走 CHECK。认识的那几个照旧处理，其余当
     * no-op 返回成功。 */
    if (advice != 4 /* MADV_DONTNEED */ && advice != 8 /* MADV_FREE */) {
        return 0;
    }
    /* 不能因为区间里有"没提交的页"就返回 ENOMEM：Linux 的 madvise 允许
     * 区间里有洞(未映射页)，只是忽略它们。PartitionAlloc 的
     * DecommitSystemPages 会对"预留但未提交"的区间调 madvise(DONTNEED)，
     * 返回非 0 直接触发它的 CHECK → int3。 */
    if (advice == 4 || advice == 8) {
        task_t *current = task_current();
        if (current && current->mm) {
            bool all_anon = true;
            for (uint64_t off = 0; off < rounded; ) {
                uint64_t va = address + off;
                vm_area_t *hit = NULL;
                for (vm_area_t *area = current->mm->areas; area;
                     area = area->next) {
                    if (va >= area->start && va < area->end) {
                        hit = area;
                        break;
                    }
                }
                if (hit && hit->backing_type != VM_BACKING_ANONYMOUS) {
                    all_anon = false;
                    break;
                }
                if (hit && hit->end > va) {
                    uint64_t step = hit->end - va;
                    if (step > rounded - off) step = rounded - off;
                    off += step;
                } else {
                    off += PAGE_SIZE;
                }
            }
            if (all_anon && advice == 4) {
                size_t freed = vmm_release_range(
                    address, (size_t)(rounded / PAGE_SIZE));
                if (freed) task_mm_rss_sub(current->mm, freed);
                return 0;
            }
        }
        for (uint64_t offset = 0; offset < rounded; offset += PAGE_SIZE) {
            uint64_t virtual_page = address + offset;
            bool file_snapshot = false;
            for (vm_area_t *area = current && current->mm ?
                     current->mm->areas : NULL;
                 area; area = area->next) {
                if (virtual_page >= area->start && virtual_page < area->end) {
                    file_snapshot =
                        area->backing_type == VM_BACKING_VFS_PRIVATE ||
                        area->backing_type == VM_BACKING_VFS_SHARED;
                    break;
                }
            }
            if (!file_snapshot &&
                (vmm_get_page_flags(virtual_page) & VMM_OWNED)) {
                int private_result = vmm_make_page_private(virtual_page);
                if (private_result < 0) return -ENOMEM;
                uint64_t physical = vmm_get_phys(virtual_page) &
                                    ~(uint64_t)(PAGE_SIZE - 1);
                memset((void *)(uintptr_t)physical, 0, PAGE_SIZE);
            }
        }
    }
    return 0;
}

typedef struct {
    hbos_syscall_frame_t call;
    uint64_t rcx;
    uint64_t r11;
    uint64_t rbx;
    uint64_t rbp;
    uint64_t r12;
    uint64_t r13;
    uint64_t r14;
    uint64_t r15;
    uint64_t rip;
    uint64_t cs;
    uint64_t rflags;
    uint64_t rsp;
    uint64_t ss;
} linux_x86_syscall_return_frame_t;

/* Called only if the architectural return selectors were corrupted. Keep this
 * on the serial-only panic path: the regular console and scheduler may be the
 * source of the corruption. */
void linux_syscall_bad_return_frame(
    const linux_x86_syscall_return_frame_t *frame) {
    task_t *task = task_current();
    __asm__ volatile("cli" ::: "memory");
    smp_panic_puts("\n[BAD_LINUX_IRET] task=");
    if (task) smp_panic_puts(task->name);
    else smp_panic_puts("<none>");
    smp_panic_puts(" pid=");
    smp_panic_hex(task ? task_get_process_id() : 0);
    smp_panic_puts(" rip="); smp_panic_hex(frame->rip);
    smp_panic_puts(" cs="); smp_panic_hex(frame->cs);
    smp_panic_puts(" flags="); smp_panic_hex(frame->rflags);
    smp_panic_puts(" rsp="); smp_panic_hex(frame->rsp);
    smp_panic_puts(" ss="); smp_panic_hex(frame->ss);
    smp_panic_puts(" retval="); smp_panic_hex(frame->call.nr);
    smp_panic_puts("\n");
    for (;;) __asm__ volatile("hlt");
}

#define LINUX_SA_RESTORER  0x04000000ULL
#define LINUX_SA_SIGINFO   0x00000004ULL
#define LINUX_SA_ONSTACK   0x08000000ULL
#define LINUX_SA_NODEFER   0x40000000ULL
#define LINUX_SA_RESETHAND 0x80000000ULL

#define LINUX_SS_ONSTACK   1U
#define LINUX_SS_DISABLE   2U
#define LINUX_MINSIGSTKSZ  2048U

#define LINUX_SI_USER      0
#define LINUX_SEGV_MAPERR  1
#define LINUX_SEGV_ACCERR  2

/* F_GETFL / F_SETFL 的状态位规则统一定义在 src/fd.h（fd_getfl_flags /
 * fd_setfl_apply / fd_accmode_of）：那里是唯一实现，宿主单测
 * tests/host/test_fd_accmode.c 直接验证同一份代码。这里保留旧名字只为
 * 少改调用点。 */
#define LINUX_F_GETFL_MASK FD_GETFL_MASK
#define LINUX_F_SETFL_MASK FD_SETFL_MASK

/* mcontext.gregs[] indices, matching glibc's REG_* enum. */
#define LINUX_REG_R8       0
#define LINUX_REG_R9       1
#define LINUX_REG_R10      2
#define LINUX_REG_R11      3
#define LINUX_REG_R12      4
#define LINUX_REG_R13      5
#define LINUX_REG_R14      6
#define LINUX_REG_R15      7
#define LINUX_REG_RDI      8
#define LINUX_REG_RSI      9
#define LINUX_REG_RBP      10
#define LINUX_REG_RBX      11
#define LINUX_REG_RDX      12
#define LINUX_REG_RAX      13
#define LINUX_REG_RCX      14
#define LINUX_REG_RSP      15
#define LINUX_REG_RIP      16
#define LINUX_REG_EFL      17
#define LINUX_REG_CSGSFS   18
#define LINUX_REG_ERR      19
#define LINUX_REG_TRAPNO   20
#define LINUX_REG_OLDMASK  21
#define LINUX_REG_CR2      22

#define LINUX_FPSTATE_SIZE     2688U
#define LINUX_FP_XSTATE_MAGIC1 0x46505853U

/* rt_sigframe footprint: pretcode + ucontext + siginfo.  The delivery rsp
 * is computed so the handler is entered ABI-aligned (rsp % 16 == 8), like
 * the legacy single-argument path. */
#define LINUX_RT_FRAME_SIZE \
    (sizeof(linux_x86_rt_sigframe_t))
#define LINUX_SIGINFO_NEST_MAX 8

int task_handle_demand_fault(uint64_t fault_addr, uint64_t err_code) {
    if (fault_addr < PAGE_SIZE || fault_addr >= 0x0000800000000000ULL)
        return 0;
    task_mm_t *mm = task_mm_lock_current();
    if (!mm) return 0;

    if (vmm_get_phys(fault_addr)) {
        task_mm_unlock(&mm);
        return 1;
    }

    vm_area_t *found = NULL;
    for (vm_area_t *a = mm->areas; a; a = a->next) {
        if (fault_addr >= a->start && fault_addr < a->end) {
            found = a;
            break;
        }
    }
    if (!found && mm->user_heap_start &&
        fault_addr >= mm->user_heap_start && fault_addr < mm->user_brk) {
        uint64_t va_4k = fault_addr & ~(uint64_t)(PAGE_SIZE - 1);
        uint64_t phys = pmm_alloc_page();
        if (!phys) {
            task_mm_unlock(&mm);
            return -1;
        }
        memset((void *)(uintptr_t)phys, 0, PAGE_SIZE);
        if (vmm_map_page(va_4k, phys,
                         VMM_P | VMM_U | VMM_W | VMM_OWNED | VMM_NX) != 0) {
            pmm_free_page(phys);
            task_mm_unlock(&mm);
            return -1;
        }
        task_mm_rss_add(mm, 1);
        task_mm_unlock(&mm);
        return 1;
    }
    if (!found || found->prot == 0 ||
        ((err_code & 0x02U) && !(found->prot & 0x02U))) {
        task_mm_unlock(&mm);
        return 0;
    }

    if (found->backing_type == VM_BACKING_VFS_PRIVATE && found->backing_node) {
        vfs_node_t *node = found->backing_node;
        uint64_t va_4k = fault_addr & ~(uint64_t)(PAGE_SIZE - 1);
        uint64_t file_off = found->backing_offset + (va_4k - found->start);
        uint64_t flags = VMM_P | VMM_U | VMM_OWNED;
        if (found->prot & 0x02U) flags |= VMM_W;
        if (!(found->prot & 0x04U)) flags |= VMM_NX;
        task_mm_unlock(&mm);

        uint64_t phys = pmm_alloc_page();
        if (!phys) return -1;
        memset((void *)(uintptr_t)phys, 0, PAGE_SIZE);
        uint32_t copy = PAGE_SIZE;
        if (file_off < node->size) {
            uint64_t avail = node->size - file_off;
            if (avail < copy) copy = (uint32_t)avail;
        } else {
            copy = 0;
        }
        if (copy) {
            uint64_t irq_flags;
            __asm__ volatile("pushfq; popq %0" : "=r"(irq_flags) :: "memory");
            if ((err_code & 0x04U) && !(irq_flags & 0x200ULL))
                __asm__ volatile("sti" ::: "memory");
            int got = vfs_read(node, (uint32_t)file_off,
                               (void *)(uintptr_t)phys, copy);
            if ((err_code & 0x04U) && !(irq_flags & 0x200ULL))
                __asm__ volatile("cli" ::: "memory");
            if (got < 0 || (uint32_t)got != copy) {
                pmm_free_page(phys);
                return -1;
            }
        }

        mm = task_mm_lock_current();
        if (!mm) {
            pmm_free_page(phys);
            return -1;
        }
        if (vmm_get_phys(va_4k)) {
            pmm_free_page(phys);
            task_mm_unlock(&mm);
            return 1;
        }
        if (vmm_map_page(va_4k, phys, flags) != 0) {
            pmm_free_page(phys);
            task_mm_unlock(&mm);
            return -1;
        }
        task_mm_rss_add(mm, 1);
        task_mm_unlock(&mm);
        return 1;
    }

    if (found->backing_type != VM_BACKING_ANONYMOUS) {
        task_mm_unlock(&mm);
        return 0;
    }

    uint64_t flags = VMM_P | VMM_U | VMM_OWNED;
    if (found->prot & 0x02U) flags |= VMM_W;
    if (!(found->prot & 0x04U)) flags |= VMM_NX;

    if ((found->end - found->start) >= (68ULL * 1024 * 1024)) {
        uint64_t va_2m = fault_addr & ~0x1FFFFFULL;
        if (va_2m >= found->start && va_2m + 0x200000ULL <= found->end &&
            !vmm_pde_present(va_2m)) {
            uint64_t phys = pmm_alloc_aligned_blocks(512, 512);
            if (phys) {
                memset((void *)(uintptr_t)phys, 0, 0x200000ULL);
                if (vmm_map_huge_2mb(va_2m, phys, flags) == 0) {
                    task_mm_rss_add(mm, 512);
                    task_mm_unlock(&mm);
                    return 1;
                }
                pmm_free_blocks(phys, 512);
            }
        }
    }

    uint64_t va_4k = fault_addr & ~(uint64_t)(PAGE_SIZE - 1);
    uint64_t phys = pmm_alloc_page();
    if (!phys) {
        task_mm_unlock(&mm);
        return -1;
    }
    memset((void *)(uintptr_t)phys, 0, PAGE_SIZE);
    if (vmm_map_page(va_4k, phys, flags) != 0) {
        pmm_free_page(phys);
        task_mm_unlock(&mm);
        return -1;
    }
    task_mm_rss_add(mm, 1);
    task_mm_unlock(&mm);
    return 1;
}

static int linux_user_range_mapped(uint64_t address, uint64_t length) {
    if (!address || !length || address >= 0x0000800000000000ULL ||
        length > 0x0000800000000000ULL - address)
        return 0;
    uint64_t end = address + length - 1;
    for (uint64_t page = address & ~0xfffULL;; page += 0x1000ULL) {
        if (!vmm_get_phys(page) && task_handle_demand_fault(page, 0) <= 0)
            return 0;
        if (page >= (end & ~0xfffULL)) break;
    }
    return 1;
}

static int linux_user_range_writable(uint64_t address, uint64_t length) {
    if (!linux_user_range_mapped(address, length)) return 0;
    uint64_t end = address + length - 1;
    for (uint64_t page = address & ~0xfffULL;; page += 0x1000ULL) {
        uint64_t flags = vmm_get_page_flags(page);
        if ((flags & (VMM_U | VMM_W)) != (VMM_U | VMM_W)) return 0;
        if (page >= (end & ~0xfffULL)) break;
    }
    return 1;
}

typedef struct {
    uint64_t flags;
    uint64_t pidfd;
    uint64_t child_tid;
    uint64_t parent_tid;
    uint64_t exit_signal;
    uint64_t stack;
    uint64_t stack_size;
    uint64_t tls;
    uint64_t set_tid;
    uint64_t set_tid_size;
    uint64_t cgroup;
} linux_x86_clone_args_t;

/* 排错开关读取（定义在 linux_clone3 附近的开关区）。
 * 单独前置声明是因为 linux_clone_args 比它先用到。 */
static int linux_debug_flag(int which);

#define LINUX_CLONE_ARGS_SIZE_VER0 64U
#define LINUX_CLONE_ARGS_SIZE_VER2 88U

/* 子进程/子线程的初始寄存器现场。
 * 两条路径在这里**没有区别**：都用 call.a0..a5 里保存的 syscall 时刻用户
 * 寄存器。区别只在 RSP（fork 用父进程 rsp，线程用新栈顶）上，由调用者传。 */
static void linux_clone_context_from_frame(
    const linux_x86_syscall_return_frame_t *frame, uint64_t stack,
    hbos_linux_clone_context_t *context) {
    memset(context, 0, sizeof(*context));
    context->rip = frame->rip;
    context->rsp = stack;
    context->rflags = frame->rflags;
    /* syscall 入口把用户寄存器原样压进 call.a0..a5（见 interrupt_asm.asm
     * 的 linux_syscall_entry：push rdi / rsi / rdx / r10 / r8 / r9），所以
     * 这六个槽位里就是 syscall 那一刻的**真值**，fork 与线程两种路径通用。
     *
     * fork 子进程从 __clone 返回到 `leave` 时会 pop rbp，一旦这里被灌成
     * clone 的参数（比如 a0 = SIGCHLD 标志），rbp 就是垃圾，`pop rbp`
     * 立刻读野地址 → SIGSEGV addr=0 err=P|U。zygote 每次 fork 都死在那里，
     * 父进程只看到 "Cannot communicate with zygote"。 */
    context->rdi = frame->call.a0;
    context->rsi = frame->call.a1;
    context->rdx = frame->call.a2;
    context->r10 = frame->call.a3;
    context->r8 = frame->call.a4;
    context->r9 = frame->call.a5;
    context->rbx = frame->rbx;
    context->rbp = frame->rbp;
    context->r12 = frame->r12;
    context->r13 = frame->r13;
    context->r14 = frame->r14;
    context->r15 = frame->r15;
}

/* clone(clone_args 版) 与 nr=56 clone 共用实现，见函数体内注释。 */
static uint64_t linux_clone_args(linux_x86_syscall_return_frame_t *frame,
                                 uint64_t flags, uint64_t stack,
                                 uint64_t parent_tid, uint64_t child_tid,
                                 uint64_t tls);

static uint64_t linux_clone(linux_x86_syscall_return_frame_t *frame) {
    if (!frame) return (uint64_t)(-EFAULT);
    return linux_clone_args(frame, frame->call.a0, frame->call.a1,
                            frame->call.a2, frame->call.a3, frame->call.a4);
}

static uint64_t linux_fork(linux_x86_syscall_return_frame_t *frame) {
    if (!frame || !linux_user_range_mapped(frame->rip, 1) ||
        !linux_user_range_mapped(frame->rsp, 1))
        return (uint64_t)(-EFAULT);
    hbos_linux_clone_context_t context;
    linux_clone_context_from_frame(frame, frame->rsp, &context);
    /* vfork 语义的子进程：没有 CLONE_CHILD_SETTID，但 clear_child_tid 由
     * task_fork_common 从父进程继承（Linux 语义）。 */
    int pid = task_fork_linux(&context);
    /* zygote 走的就是这条路：父进程 curl 到 pid 之后立刻往管道里写请求，
     * 子进程则 exec 成 zygote。子进程从 __clone 返回到哪里、返回后寄存器
     * 是否还是 syscall 那一刻的样子，是排查 "Cannot communicate with
     * zygote" 的第一现场，这里固定打一行（量小，不影响性能）。 */
    extern int linux_debug_syscall_dump;
    if (linux_debug_syscall_dump) {
        console_puts("[FORK] pid=");
        trace_put_udec(pid);
        console_puts(" rip=0x");
        trace_put_hex(frame->rip);
        console_puts(" rsp=0x");
        trace_put_hex(frame->rsp);
        console_puts(" rbp=0x");
        trace_put_hex(frame->rbp);
        console_putchar('\n');
    }
    return pid < 0 ? (uint64_t)(-EAGAIN) : (uint64_t)pid;
}

/* clone/clone3 共用实现。参数显式传入，**不要**写回 frame 的 a0..a4：
 * 子线程恢复时那些槽位会被当成父线程的 rdi/rsi/rdx/r10/r8 还原，glibc 的
 * pthread 包装器把线程入口函数放在这些寄存器里，一冲就跳到野地址。 */
static uint64_t linux_clone_args(linux_x86_syscall_return_frame_t *frame,
                                 uint64_t flags, uint64_t stack,
                                 uint64_t parent_tid, uint64_t child_tid,
                                 uint64_t tls) {
    enum {
        CLONE_VM = 0x00000100,
        CLONE_FS = 0x00000200,
        CLONE_FILES = 0x00000400,
        CLONE_SIGHAND = 0x00000800,
        CLONE_THREAD = 0x00010000,
        CLONE_SYSVSEM = 0x00040000,
        CLONE_SETTLS = 0x00080000,
        CLONE_PARENT_SETTID = 0x00100000,
        CLONE_CHILD_CLEARTID = 0x00200000,
        CLONE_DETACHED = 0x00400000,
        CLONE_CHILD_SETTID = 0x01000000
    };
    const uint64_t required = CLONE_VM | CLONE_FILES |
                              CLONE_SIGHAND | CLONE_THREAD;
    const uint64_t supported = required | CLONE_FS | CLONE_SYSVSEM |
                               CLONE_SETTLS | CLONE_PARENT_SETTID |
                               CLONE_CHILD_CLEARTID | CLONE_CHILD_SETTID |
                               CLONE_DETACHED;
    if (!frame) return (uint64_t)(-EFAULT);
    /* 不带 CLONE_VM 的 clone 是**进程 fork**，不是线程（glibc 的
     * fork() 就是用 clone(SIGCHLD|CLONE_CHILD_SETTID|CLEARTID) 实现的）。
     * 原来把 CLONE_VM|CLONE_FILES|CLONE_SIGHAND|CLONE_THREAD 全列为必需位，
     * 于是一切 fork 都返回 EINVAL —— crashpad 起子进程第一步就死在这里。
     * posix_spawn 走的是 clone(CLONE_VM|CLONE_VFORK|SIGCHLD)，也没有
     * CLONE_THREAD；同样按 fork 处理（子进程马上 exec，共享地址空间只是
     * vfork 的性能优化，复制一份语义等价）。 */
    if ((flags & CLONE_THREAD) == 0) {
        /* fork 型的 CLONE_CHILD_SETTID / CLEARTID 目标指针要先验一遍，
         * 否则内核会往用户地址里写（退出时 clear_child_tid 唤醒 futex）。
         * zygote 用 clone3 传的是 fs:0x2d0，正常情况下当然映射着；但为了
         * 区分"地址真没映射"和"我们把它误判了"，A/B 开关见
         * LINUX_DEBUG_FORK_CLEARTID。 */
        if ((flags & (CLONE_CHILD_SETTID | CLONE_CHILD_CLEARTID)) &&
            !linux_debug_flag(LINUX_DEBUG_FORK_CLEARTID) &&
            !linux_user_range_mapped(child_tid, sizeof(uint32_t))) {
            console_puts("[FORK] EFAULT child_tid=0x");
            trace_put_hex(child_tid);
            console_puts(" fl=0x");
            trace_put_hex(flags);
            console_putchar('\n');
            return (uint64_t)(-EFAULT);
        }
        hbos_linux_clone_context_t context;
        linux_clone_context_from_frame(
            frame, stack ? stack : frame->rsp, &context);
        /* CLONE_CHILD_SETTID 是"往子进程的 pthread_t 槽里写子进程 tid"。
         * Linux 在 fork 返回到用户态**之前**就写好了，所以子进程第一行
         * 读这个槽必须是自己的 pid。内核这边只有 task_fork_common 分配
         * id 之后才知道 pid，于是把目标地址塞进 context 让它代写。 */
        if ((flags & CLONE_CHILD_SETTID) && child_tid) {
            context.child_tid_slot = child_tid;
            context.child_tid_written = 1;
        }
        int forked = task_fork_linux(&context);
        if (forked < 0) return (uint64_t)(-EAGAIN);
        /* 单步探针：让子进程执行完第一条用户指令就抛 #DB，用来确认它
         * 究竟有没有真正落到用户态、落点是不是 _Fork 的恢复点。 */
        if (linux_debug_flag(LINUX_DEBUG_STEP_CHILD)) {
            extern int task_debug_single_step;
            task_debug_single_step = 1;
        }
        /* zygote 就走这条道。子进程被调度起来却一条 syscall 都没有时，
         * 必须知道内核交给它的 rip/rsp 究竟是什么 —— 是 libc 的 __clone
         * 返回点，还是已经被谁改掉了。 */
        extern int linux_debug_syscall_dump;
        if (linux_debug_syscall_dump) {
            console_puts("[FORK] pid=");
            trace_put_udec(forked);
            console_puts(" rip=0x");
            trace_put_hex(frame->rip);
            console_puts(" rsp=0x");
            trace_put_hex(frame->rsp);
            console_puts(" rbp=0x");
            trace_put_hex(frame->rbp);
            console_puts(" fl=0x");
            trace_put_hex(flags);
            /* 附上 PIT tick，用来量"从 fork 到 execve"实际花了多少时间。
             * zygote 握手是硬超时，只有知道真实耗时才能判断是内核慢还是
             * 根本走错了路（TCG 下 100Hz 的 tick 精度足够）。 */
            console_puts(" t=");
            trace_put_udec(pit_get_ticks());
            console_putchar('\n');
        }
        /* CLONE_PARENT_SETTID / CLONE_CHILD_SETTID：父进程侧当场写；子进程侧
         * 那份在 task_fork_common 里已经写过（子任务 id 分配完才知道）。
         * 不写的话 glibc 的 fork() 拿到的 tid 槽是旧值，pthread_atfork 之后
         * 任何依赖它判"我在子进程里吗"的逻辑都会失效。 */
        if (flags & CLONE_PARENT_SETTID)
            __atomic_store_n((uint32_t *)(uintptr_t)parent_tid,
                             (uint32_t)forked, __ATOMIC_RELEASE);
        return (uint64_t)forked;
    }
    if ((flags & required) != required || (flags & ~supported) != 0)
        return (uint64_t)(-EINVAL);
    /* pthread_create 传的是新线程栈的**最高地址**（栈向下生长），
     * 这个地址本身通常在映射之外——第一个 push 才落到映射内。原来直接
     * 校验 stack 是否已映射，于是所有 pthread_create 都返回 EFAULT
     * （Chromium 报 "pthread_create: Bad address (14)"）。校验栈顶下方
     * 一个字即可。 */
    if (!linux_user_range_mapped(frame->rip, 1) ||
        stack < 8 || !linux_user_range_mapped(stack - 8, 8))
        return (uint64_t)(-EFAULT);
    /* 三处参数地址校验分开打日志：pthread_create 报 EFAULT(14) 时，
     * 不打出来根本不知道是哪个指针被拒。 */
    if ((flags & CLONE_SETTLS) &&
        !linux_user_range_mapped(tls, 1)) {
        console_puts("[CLONE] EFAULT tls=0x");
        trace_put_hex(tls);
        console_puts(" flags=0x");
        trace_put_hex(flags);
        console_putchar('\n');
        return (uint64_t)(-EFAULT);
    }
    if ((flags & CLONE_PARENT_SETTID) &&
        !linux_user_range_mapped(parent_tid, sizeof(uint32_t))) {
        console_puts("[CLONE] EFAULT parent_tid=0x");
        trace_put_hex(parent_tid);
        console_putchar('\n');
        return (uint64_t)(-EFAULT);
    }
    if ((flags & (CLONE_CHILD_SETTID | CLONE_CHILD_CLEARTID)) &&
        !linux_user_range_mapped(child_tid, sizeof(uint32_t))) {
        console_puts("[CLONE] EFAULT child_tid=0x");
        trace_put_hex(child_tid);
        console_puts(" flags=0x");
        trace_put_hex(flags);
        console_putchar('\n');
        return (uint64_t)(-EFAULT);
    }

    hbos_clone_request_t request = {
        .version = HBOS_CLONE_REQUEST_VERSION,
        .size = sizeof(request),
        /* CLONE_DETACHED is a historical no-op in Linux and musl still
         * supplies it.  Validate it above, then omit it from HBOS's compact
         * internal clone contract. */
        .flags = flags & ~(uint64_t)CLONE_DETACHED,
        .entry = frame->rip,
        .stack = stack,
        .argument = 0,
        .tls = tls,
        .parent_tid = parent_tid,
        .child_tid = child_tid,
        .clear_child_tid = child_tid
    };
    hbos_linux_clone_context_t context;
    linux_clone_context_from_frame(frame, stack, &context);
    int tid = task_clone_linux_thread(&request, &context);
    return tid < 0 ? (uint64_t)(-EAGAIN) : (uint64_t)tid;
}

/* 排错开关：登录 shell 里 `setenv 1` 之后，clone3 的原始参数会打到串口。
 * A/B 一次就能区分"库不开 rseq 就不崩"和"exclude 位没被尊重"。 */
static int hbos_trace_clone3;
static int hbos_debug_fork_cleartid;
static int hbos_debug_step_child;
static int hbos_debug_trace_resume;
/* 把用户程序写到 stderr 的内容转发到控制台（`setenv stderr 1`）。
 * 动态链接器以 127 退出时，缺库的具体原因只写在这里。 */
static int linux_debug_stderr_echo;
/* 用户态 TRAP 时是否 dump 最近 syscall 环形缓冲（`setenv syscdump 1`）。 */
int linux_debug_syscall_dump;
/* tracepid 模式下"只报失败 syscall"的预算，见 linux_syscall_dispatch_frame。 */
static int g_syserr_budget = 400;
/* [GETCWD] 诊断预算（见 HBOS_SYS_GETCWD）。 */
static int g_getcwd_dbg = 0;
/* 按 pid 实时追踪 syscall（`setenv tracepid <pid>`），0 = 关闭。 */
static int hbos_trace_pid;

static int linux_debug_flag(int which) {
    if (which == LINUX_DEBUG_FORK_CLEARTID) return hbos_debug_fork_cleartid;
    if (which == LINUX_DEBUG_STEP_CHILD) return hbos_debug_step_child;
    return 0;
}

/* 定义在 src/core/task.c，与 clone3 日志同步开关。 */
extern int task_debug_trace_clone;

/* 按 pid 实时追踪 syscall，见 linux_syscall_dispatch_frame 里的用法。 */
void linux_debug_set_trace_pid(int pid) {
    hbos_trace_pid = pid;
}

void linux_debug_set_flag(int which, int value) {    if (which == LINUX_DEBUG_TRACE_CLONE3) {
        hbos_trace_clone3 = !!value;
        task_debug_trace_clone = !!value;
    } else if (which == LINUX_DEBUG_FORK_CLEARTID) {
        hbos_debug_fork_cleartid = !!value;
    } else if (which == LINUX_DEBUG_STEP_CHILD) {
        hbos_debug_step_child = !!value;
    } else if (which == LINUX_DEBUG_TRACE_RESUME) {
        extern int task_debug_trace_resume;
        hbos_debug_trace_resume = !!value;
        task_debug_trace_resume = !!value;
    } else if (which == LINUX_DEBUG_STDERR_ECHO) {
        linux_debug_stderr_echo = !!value;
    } else if (which == LINUX_DEBUG_SYSCALL_DUMP) {
        linux_debug_syscall_dump = !!value;
    }
}

static uint64_t linux_clone3(linux_x86_syscall_return_frame_t *frame,
                             const void *arguments, uint64_t size) {
    enum {
        CLONE_VM = 0x00000100,
        CLONE_FS = 0x00000200,
        CLONE_FILES = 0x00000400,
        CLONE_SIGHAND = 0x00000800,
        CLONE_VFORK = 0x00004000,
        CLONE_THREAD = 0x00010000,
        CLONE_SYSVSEM = 0x00040000,
        CLONE_SETTLS = 0x00080000,
        CLONE_PARENT_SETTID = 0x00100000,
        CLONE_CHILD_CLEARTID = 0x00200000,
        CLONE_CHILD_SETTID = 0x01000000,
        CLONE_CLEAR_SIGHAND = 0x100000000ULL
    };
    const uint64_t thread_required = CLONE_VM | CLONE_FILES |
                                     CLONE_SIGHAND | CLONE_THREAD;
    /* fork/posix_spawn 型 clone3（不带 CLONE_THREAD）：允许 CLONE_VM|CLONE_VFORK
     * （与 linux_clone_args 保持一致，否则 glibc posix_spawn/system() 报 EINVAL）。 */
    const uint64_t fork_allowed = CLONE_VM | CLONE_VFORK | CLONE_FS |
                                  CLONE_CHILD_SETTID | CLONE_CHILD_CLEARTID |
                                  CLONE_PARENT_SETTID | CLONE_CLEAR_SIGHAND;
    const uint64_t supported = thread_required | CLONE_FS | CLONE_SYSVSEM |
                               CLONE_SETTLS | CLONE_PARENT_SETTID |
                               CLONE_CHILD_CLEARTID | CLONE_CHILD_SETTID;
    if (!frame || !arguments || size < LINUX_CLONE_ARGS_SIZE_VER0)
        return (uint64_t)(-EINVAL);
    if (size > PAGE_SIZE ||
        !linux_user_range_mapped((uint64_t)(uintptr_t)arguments, size))
        return (uint64_t)(-EFAULT);

    linux_x86_clone_args_t args;
    memset(&args, 0, sizeof(args));
    uint64_t copied = size < sizeof(args) ? size : sizeof(args);
    memcpy(&args, arguments, (size_t)copied);
    if (hbos_trace_clone3) {
        console_puts("[CLONE3] size=");
        trace_put_udec(size);
        console_puts(" flags=0x");
        trace_put_hex(args.flags);
        console_puts(" exit_sig=0x");
        trace_put_hex(args.exit_signal);
        console_puts(" stack=0x");
        trace_put_hex(args.stack);
        console_puts("+0x");
        trace_put_hex(args.stack_size);
        console_puts(" tls=0x");
        trace_put_hex(args.tls);
        console_puts(" ctid=0x");
        trace_put_hex(args.child_tid);
        console_putchar('\n');
    }
    if (size > LINUX_CLONE_ARGS_SIZE_VER2) {
        const uint8_t *tail =
            (const uint8_t *)arguments + LINUX_CLONE_ARGS_SIZE_VER2;
        for (uint64_t i = LINUX_CLONE_ARGS_SIZE_VER2; i < size; i++)
            if (tail[i - LINUX_CLONE_ARGS_SIZE_VER2] != 0)
                return (uint64_t)(-E2BIG);
    }
    /* fork/vfork 型（不带 CLONE_THREAD）先分流。 */
    if ((args.flags & CLONE_THREAD) == 0) {
        if (args.flags & ~fork_allowed) return (uint64_t)(-EINVAL);
        if (args.exit_signal != 0 &&
            args.exit_signal != SIGCHLD) return (uint64_t)(-EINVAL);
        if (args.stack &&
            (!args.stack_size || args.stack > UINT64_MAX - args.stack_size))
            return (uint64_t)(-EINVAL);
        uint64_t child_stack =
            args.stack ? (args.stack + args.stack_size) : frame->rsp;
        return linux_clone_args(
            frame, args.flags | (args.exit_signal & 0xffULL),
            child_stack, args.parent_tid, args.child_tid, args.tls);
    }
    if ((args.flags & thread_required) != thread_required ||
        (args.flags & ~supported) != 0 || args.exit_signal != 0 ||
        args.set_tid || args.set_tid_size || !args.stack ||
        !args.stack_size || args.stack > UINT64_MAX - args.stack_size)
        return (uint64_t)(-EINVAL);
    /* pidfd and cgroup are interpreted only when CLONE_PIDFD or
     * CLONE_INTO_CGROUP is present.  Both flags are excluded by the
     * supported mask above, but glibc legitimately leaves pidfd pointing at
     * parent_tid without CLONE_PIDFD; Linux ignores that inactive field. */
    /* clone3 与 clone 只是参数打包方式不同（clone_args 结构体 vs 寄存器）。
     * 摊平成寄存器形态后复用 linux_clone()——那条路径已经处理过
     * fork/vfork/线程栈顶这三类形态，没必要再维护第二套校验。
     *
     * 注意 stack 的语义分两种（fork 那种已在上面的提前返回里处理）：
     *   - 线程（有 CLONE_VM）必须显式给栈：glibc/musl 传栈基址 + 大小，
     *     子线程从 stack+size 开始长。 */
    uint64_t stack_top = args.stack + args.stack_size;
    return linux_clone_args(frame,
                            args.flags | (args.exit_signal & 0xffULL),
                            stack_top, args.parent_tid, args.child_tid,
                            args.tls);
}

/* rt_sigtimedwait(set, info, timeout, sigsetsize)。
 *
 * Chromium 的 base::Watchdog / MessagePump 用它等 SIGCHLD（单进程模式下
 * 还要等内部线程死亡）。HBOS 的信号模型是 task_t.sig_pending 的位图，
 * 没有 sigqueue 排队，所以这里就是"扫一遍位图，命中就摘掉并返回"。
 * timeout 为 NULL 时阻塞等待（用 task_yield 让出 CPU）；有 timeout 时
 * 轮询到截止时刻返回 -EAGAIN —— 协作式调度下轮询是唯一不引入新宿主的
 * 办法，而调用方本来就准备好了超时分支。 */
static uint64_t linux_sigset_has(const void *set, int sig) {
    if (!set) return 0;
    const uint64_t *bits = (const uint64_t *)set;
    unsigned int index = (unsigned int)(sig - 1);
    return (bits[index / 64] >> (index % 64)) & 1ULL;
}

static uint64_t linux_rt_sigtimedwait(const void *set, void *info,
                                      const linux_x86_timespec_t *timeout) {
    if (!set) return (uint64_t)(-EFAULT);
    task_t *current = task_current();
    if (!current) return (uint64_t)(-EINVAL);

    uint64_t deadline_ms = 0;
    int has_deadline = 0;
    if (timeout) {
        linux_x86_timespec_t now;
        if (linux_clock_now(0, &now) == 0) {
            int64_t ms = (int64_t)timeout->seconds * 1000 +
                         (int64_t)timeout->nanoseconds / 1000000;
            if (ms < 0) ms = 0;
            deadline_ms = (uint64_t)((int64_t)(now.seconds * 1000 +
                                               now.nanoseconds / 1000000) + ms);
            has_deadline = 1;
        }
    }

    for (;;) {
        for (int sig = 1; sig < _NSIG; sig++) {
            if (!linux_sigset_has(set, sig)) continue;
            unsigned int index = (unsigned int)(sig - 1);
            if (!(current->sig_pending.sig[index / 64] &
                  (1ULL << (index % 64))))
                continue;
            current->sig_pending.sig[index / 64] &= ~(1ULL << (index % 64));
            if (info) {
                /* Linux 的 siginfo_t 前三个 4 字节是 si_signo/si_errno/si_code。 */
                uint32_t *raw = (uint32_t *)info;
                memset(info, 0, 128);
                raw[0] = (uint32_t)sig;
                raw[1] = 0;
                raw[2] = 0;                       /* SI_USER */
            }
            return (uint64_t)sig;
        }
        if (has_deadline) {
            linux_x86_timespec_t now;
            if (linux_clock_now(0, &now) == 0) {
                uint64_t now_ms = (uint64_t)(now.seconds * 1000 +
                                             now.nanoseconds / 1000000);
                if (now_ms >= deadline_ms) return (uint64_t)(-EAGAIN);
            }
        }
        task_yield();
    }
}

static uint64_t linux_rt_sigaction(int signal_number,
                                   const linux_x86_sigaction_t *action,
                                   linux_x86_sigaction_t *old_action,
                                   uint64_t signal_set_size) {
    if (signal_set_size != sizeof(uint64_t))
        return (uint64_t)(-EINVAL);
    if (signal_number <= 0 || signal_number >= _NSIG)
        return (uint64_t)(-EINVAL);
    task_t *task = task_current();
    if (!task) return (uint64_t)(-ESRCH);
    if (old_action) {
        memset(old_action, 0, sizeof(*old_action));
        old_action->handler =
            (uint64_t)(uintptr_t)task->sig_handler[signal_number];
        old_action->flags = task->sig_action_flags[signal_number];
        old_action->restorer = task->sig_action_restorer[signal_number];
        old_action->mask = task->sig_action_mask[signal_number];
    }
    /* SIGKILL / SIGSTOP 不可捕获、不可忽略，Linux 对它们的 rt_sigaction
     * 返回 EINVAL —— 但**只查 act，不查 oldact**：只要 act 为空（纯查询），
     * 这两个信号也能正常读回 SIG_DFL/空掩码。原来的代码把这两个信号的
     * 判断提到了填 old_action 之前，于是 glibc 的
     *   sigaction(SIGSTOP, NULL, &old)
     * 拿到 EINVAL，而 old 还是调用方的未初始化栈内存。
     * 子进程在 fork 之后要连续做十几次 sigaction，其中就有对 SIGKILL 的
     * 查询；EINVAL 让它走错误恢复路径，白白多绕一圈。 */
    if ((signal_number == SIGKILL || signal_number == SIGSTOP) && action)
        return (uint64_t)(-EINVAL);
    if (signal_number == SIGKILL || signal_number == SIGSTOP)
        return 0;
    if (action) {
        /* Linux 的 rt_sigaction 从不校验 handler/restorer 地址，只原样存。
         * 我们原来对 >= 0x800000000000 的地址返回 EFAULT，Chromium fork 出的
         * 子进程在 ResetChildSignalHandlersToDefaults() 里吃到 -EFAULT，随即
         * RAW_LOG(FATAL,"sigaction (set) failed.") → int3，表现成"每个子进程
         * 起来就崩"。改成只记录不拒绝；前 8 次打出原始字段，顺便确认 32 字节
         * 布局（handler/flags/restorer/mask）与 glibc 一致。 */
        /* 前几条打一次原始字段，用来核对 32 字节布局（handler/flags/
         * restorer/mask）与 glibc 是否一致。原来这里是"前 8 次全打"，
         * 而 fork 出来的子进程要连续做十几次 sigaction —— 串口在 QEMU
         * 里是逐字符模拟的，几十行日志就足以把 zygote 握手拖到超时。
         * 降到 2 次，够核对布局，又不会给热路径加负担。 */
        static int sigaction_logs;
        if (signal_number == 17 && task->id >= 95 && sigaction_logs < 20) {
            sigaction_logs++;
            console_puts("[SIGACT17] pid=");
            trace_put_udec(task->id);
            console_puts(" h=");
            trace_put_hex(action->handler);
            console_puts(" f=");
            trace_put_hex(action->flags);
            console_puts(" r=");
            trace_put_hex(action->restorer);
            console_puts(" m=");
            trace_put_hex(action->mask);
            console_putchar('\n');
        }
        task->sig_handler[signal_number] =
            (void (*)(int))(uintptr_t)action->handler;
        task->sig_action_flags[signal_number] = action->flags;
        task->sig_action_restorer[signal_number] = action->restorer;
        task->sig_action_mask[signal_number] = action->mask &
            ~((1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1)));
    }
    return 0;
}

/* Whether rsp currently lies inside the installed alternate signal stack. */
static int linux_on_altstack(const task_t *task, uint64_t rsp) {
    if (task->sig_altstack_flags & LINUX_SS_DISABLE) return 0;
    uint64_t sp = task->sig_altstack_sp;
    uint64_t size = task->sig_altstack_size;
    return size > 0 && rsp >= sp && rsp < sp + size;
}
/* sigaltstack(2): query and/or install the alternate signal stack.  The
 * full syscall frame is needed to answer "currently executing on it?" the
 * same way Linux does -- from the user rsp at syscall entry. */
static uint64_t linux_sigaltstack(const linux_x86_stack_t *user_ss,
                                  linux_x86_stack_t *user_old,
                                  linux_x86_syscall_return_frame_t *frame) {
    task_t *task = task_current();
    if (!task) return (uint64_t)(-ESRCH);

    uint32_t current_flags = 0;
    if (task->sig_altstack_flags & LINUX_SS_DISABLE) {
        current_flags = LINUX_SS_DISABLE;
    } else if (linux_on_altstack(task, frame->rsp)) {
        current_flags = LINUX_SS_ONSTACK;
    }

    if (user_old) {
        if (!linux_user_range_writable((uint64_t)(uintptr_t)user_old,
                                       sizeof(*user_old)))
            return (uint64_t)(-EFAULT);
        user_old->ss_sp = task->sig_altstack_sp;
        user_old->ss_flags = current_flags;
        user_old->ss_pad = 0;
        user_old->ss_size = task->sig_altstack_size;
    }

    if (!user_ss) return 0;
    if (!linux_user_range_mapped((uint64_t)(uintptr_t)user_ss,
                                 sizeof(*user_ss)))
        return (uint64_t)(-EFAULT);

    uint32_t new_flags = user_ss->ss_flags;
    if (new_flags == LINUX_SS_DISABLE) {
        if (current_flags & LINUX_SS_ONSTACK)
            return (uint64_t)(-EPERM);
        task->sig_altstack_sp = 0;
        task->sig_altstack_size = 0;
        task->sig_altstack_flags = LINUX_SS_DISABLE;
        return 0;
    }
    if (new_flags != 0)
        return (uint64_t)(-EINVAL);
    if (user_ss->ss_size < LINUX_MINSIGSTKSZ)
        return (uint64_t)(-ENOMEM);
    if (current_flags & LINUX_SS_ONSTACK)
        return (uint64_t)(-EPERM);
    task->sig_altstack_sp = (uint64_t)(uintptr_t)user_ss->ss_sp;
    task->sig_altstack_size = user_ss->ss_size;
    task->sig_altstack_flags = 0;
    return 0;
}


/* Shared post-frame bookkeeping for both delivery paths: consume the
 * pending bit, apply the handler mask (SA_NODEFER) and SA_RESETHAND. */
static void linux_signal_consume(task_t *task, int signal_number,
                                 uint64_t flags) {
    uint64_t pending_bit = 1ULL << (signal_number - 1);
    task->sig_pending.sig[0] &= ~pending_bit;
    task->sig_blocked.sig[0] |= task->sig_action_mask[signal_number];
    if (!(flags & LINUX_SA_NODEFER))
        task->sig_blocked.sig[0] |= pending_bit;
    task->sig_blocked.sig[0] &=
        ~((1ULL << (SIGKILL - 1)) | (1ULL << (SIGSTOP - 1)));
    if (flags & LINUX_SA_RESETHAND) {
        task->sig_handler[signal_number] = SIG_DFL;
        task->sig_action_flags[signal_number] = 0;
        task->sig_action_restorer[signal_number] = 0;
        task->sig_action_mask[signal_number] = 0;
    }
}

typedef struct {
    uint64_t handler_rsp;
    void *siginfo_address;
    void *ucontext_address;
} linux_siginfo_built_t;

static void linux_fpu_save_user(uint8_t *fp64) {
    extern uint32_t g_cpu_xsave_mask;
    memset(fp64, 0, LINUX_FPSTATE_SIZE);
    if (g_cpu_xsave_mask) {
        uint32_t lo = g_cpu_xsave_mask, hi = 0;
        __asm__ volatile("xsave64 (%0)" :: "r"(fp64), "a"(lo), "d"(hi) : "memory");
        uint32_t sw_magic1 = LINUX_FP_XSTATE_MAGIC1;
        uint32_t ext_size = LINUX_FPSTATE_SIZE;
        uint64_t xfeat = (uint64_t)g_cpu_xsave_mask;
        memcpy(fp64 + 464, &sw_magic1, 4);
        memcpy(fp64 + 468, &ext_size, 4);
        memcpy(fp64 + 472, &xfeat, 8);
        memcpy(fp64 + 480, &ext_size, 4);
    } else {
        __asm__ volatile("fxsave (%0)" :: "r"(fp64) : "memory");
    }
}

static void linux_fpu_reset_for_handler(void) {
    extern uint32_t g_cpu_xsave_mask;
    uint8_t clean[576] __attribute__((aligned(64)));
    memset(clean, 0, sizeof(clean));
    uint16_t fcw = 0x037FU;
    uint32_t mxcsr = 0x1F80U;
    memcpy(clean + 0, &fcw, 2);
    memcpy(clean + 24, &mxcsr, 4);
    if (g_cpu_xsave_mask) {
        uint32_t lo = g_cpu_xsave_mask, hi = 0;
        /* xstate_bv=0 resets all XSAVE-managed components (x87/SSE/AVX). */
        __asm__ volatile("xrstor64 (%0)" :: "r"(clean), "a"(lo), "d"(hi) : "memory");
    } else {
        __asm__ volatile("fxrstor (%0)" :: "r"(clean) : "memory");
    }
}

static void linux_fpu_restore_user(const void *user_fp) {
    extern uint32_t g_cpu_xsave_mask;
    if (!user_fp) return;
    uint64_t addr = (uint64_t)(uintptr_t)user_fp;
    if (addr < PAGE_SIZE || (addr & 15ULL) != 0) return;
    size_t sz = g_cpu_xsave_mask ? LINUX_FPSTATE_SIZE : 512U;
    if (!linux_user_range_mapped(addr, sz)) return;
    uint8_t fp_buf[LINUX_FPSTATE_SIZE] __attribute__((aligned(64)));
    memcpy(fp_buf, (const void *)(uintptr_t)addr, sz);

    /* Sanitize MXCSR and XSAVE header so forged user frames cannot #GP. */
    uint32_t mxcsr = 0, mxcsr_mask = 0;
    memcpy(&mxcsr, fp_buf + 24, 4);
    memcpy(&mxcsr_mask, fp_buf + 28, 4);
    if (mxcsr_mask == 0) mxcsr_mask = 0xFFBFU;
    mxcsr &= mxcsr_mask;
    memcpy(fp_buf + 24, &mxcsr, 4);

    if (g_cpu_xsave_mask) {
        uint64_t xbv = 0, xcbv = 0;
        memcpy(&xbv, fp_buf + 512, 8);
        xbv &= (uint64_t)g_cpu_xsave_mask;
        memcpy(fp_buf + 512, &xbv, 8);
        memcpy(fp_buf + 520, &xcbv, 8);
        uint32_t lo = g_cpu_xsave_mask, hi = 0;
        __asm__ volatile("xrstor64 (%0)" :: "r"(fp_buf), "a"(lo), "d"(hi) : "memory");
    } else {
        __asm__ volatile("fxrstor (%0)" :: "r"(fp_buf) : "memory");
    }
}

/* Build an SA_SIGINFO rt_sigframe and fill the task signal state.  gregs[]
 * holds the interrupted user context (REG_R8..REG_CR2 slots); si_code/cr2/
 * err_code/trapno describe the delivery cause.  On success the caller must
 * rewrite its own return frame so the handler runs with rdi=signo,
 * rsi=&siginfo, rdx=&ucontext, rip=handler, rsp=handler_rsp. */
static int linux_siginfo_deliver(task_t *task, int signal_number,
                                 uint64_t flags, uint64_t restorer,
                                 uint64_t user_rsp, int si_code,
                                 uint64_t cr2, uint64_t err_code,
                                 uint64_t trapno, const uint64_t gregs[23],
                                 linux_siginfo_built_t *out) {
    uint64_t base_rsp = user_rsp;
    if ((flags & LINUX_SA_ONSTACK) &&
        !(task->sig_altstack_flags & LINUX_SS_DISABLE) &&
        task->sig_altstack_size >= LINUX_MINSIGSTKSZ &&
        !linux_on_altstack(task, user_rsp)) {
        base_rsp = task->sig_altstack_sp + task->sig_altstack_size;
    }

    if (base_rsp < 128 + LINUX_FPSTATE_SIZE + LINUX_RT_FRAME_SIZE + 128)
        return -1;
    uint64_t fp_addr = (base_rsp - 128 - LINUX_FPSTATE_SIZE) & ~63ULL;
    uint64_t signal_rsp = ((fp_addr - LINUX_RT_FRAME_SIZE) & ~15ULL) + 8;
    if (signal_rsp < 128 || fp_addr <= signal_rsp ||
        !linux_user_range_writable(signal_rsp,
                                   (fp_addr + LINUX_FPSTATE_SIZE) - signal_rsp))
        return -1;

    uint8_t fp_kernel[LINUX_FPSTATE_SIZE] __attribute__((aligned(64)));
    linux_fpu_save_user(fp_kernel);
    memcpy((void *)(uintptr_t)fp_addr, fp_kernel, LINUX_FPSTATE_SIZE);
    linux_fpu_reset_for_handler();

    linux_x86_rt_sigframe_t *sigframe =
        (linux_x86_rt_sigframe_t *)(uintptr_t)signal_rsp;
    memset(sigframe, 0, sizeof(*sigframe));
    sigframe->pretcode = (void *)(uintptr_t)restorer;
    /* uc_stack mirrors Linux: ss_flags reflects the *interrupted* rsp. */
    sigframe->uc.uc_stack.ss_sp = task->sig_altstack_sp;
    sigframe->uc.uc_stack.ss_flags =
        linux_on_altstack(task, user_rsp) ? LINUX_SS_ONSTACK : 0;
    sigframe->uc.uc_stack.ss_size = task->sig_altstack_size;
    /* gregs is an array parameter: it decays to a pointer, so the size
     * must come from the target member, not sizeof(gregs). */
    memcpy(sigframe->uc.uc_mcontext.gregs, gregs,
           sizeof(sigframe->uc.uc_mcontext.gregs));
    sigframe->uc.uc_mcontext.gregs[LINUX_REG_ERR] = err_code;
    sigframe->uc.uc_mcontext.gregs[LINUX_REG_TRAPNO] = trapno;
    sigframe->uc.uc_mcontext.gregs[LINUX_REG_CR2] = cr2;
    sigframe->uc.uc_mcontext.gregs[LINUX_REG_OLDMASK] =
        task->sig_blocked.sig[0];
    sigframe->uc.uc_mcontext.fpregs = (void *)(uintptr_t)fp_addr;
    sigframe->uc.uc_sigmask = task->sig_blocked.sig[0];
    sigframe->info.si_signo = signal_number;
    sigframe->info.si_errno = 0;
    sigframe->info.si_code = si_code;
    if (signal_number == SIGSEGV) {
        sigframe->info.si_fields.fault_field.si_addr =
            (void *)(uintptr_t)cr2;
        sigframe->info.si_fields.fault_field.si_addr_lsb = 0;
    } else {
        sigframe->info.si_fields.kill_field.si_pid =
            (int32_t)task->sig_last_sender_pid;
        sigframe->info.si_fields.kill_field.si_uid = 0;
    }

    linux_signal_consume(task, signal_number, flags);
    task->sig_siginfo_depth++;

    out->handler_rsp = signal_rsp;
    out->siginfo_address = &sigframe->info;
    out->ucontext_address = &sigframe->uc;
    return 0;
}

static uint64_t linux_rt_sigreturn(hbos_syscall_frame_t *syscall_frame) {
    task_t *task = task_current();
    if (!task) return (uint64_t)(-ESRCH);
    linux_x86_syscall_return_frame_t *frame =
        (linux_x86_syscall_return_frame_t *)syscall_frame;

    if (task->sig_siginfo_depth > 0) {
        /* SA_SIGINFO frame: the handler's ret popped pretcode, so the
         * ucontext begins at the current user rsp.  Validate the whole
         * region before trusting any register it contains; a forged frame
         * must not be able to inject kernel state. */
        uint64_t ucontext_address = frame->rsp;
        if (ucontext_address < PAGE_SIZE ||
            !linux_user_range_writable(ucontext_address,
                                       sizeof(linux_x86_ucontext_t)))
            return (uint64_t)(-EFAULT);
        linux_x86_ucontext_t *uc =
            (linux_x86_ucontext_t *)(uintptr_t)ucontext_address;
        const uint64_t *gregs = uc->uc_mcontext.gregs;
        uint64_t rip = gregs[LINUX_REG_RIP];
        uint64_t rsp = gregs[LINUX_REG_RSP];
        if (!linux_user_range_mapped(rip, 1) || rsp >= 0x0000800000000000ULL)
            return (uint64_t)(-EFAULT);

        linux_fpu_restore_user(uc->uc_mcontext.fpregs);

        frame->call.nr = gregs[LINUX_REG_RAX];
        frame->call.a0 = gregs[LINUX_REG_RDI];
        frame->call.a1 = gregs[LINUX_REG_RSI];
        frame->call.a2 = gregs[LINUX_REG_RDX];
        frame->call.a3 = gregs[LINUX_REG_R10];
        frame->call.a4 = gregs[LINUX_REG_R8];
        frame->call.a5 = gregs[LINUX_REG_R9];
        frame->rbx = gregs[LINUX_REG_RBX];
        frame->rbp = gregs[LINUX_REG_RBP];
        frame->r12 = gregs[LINUX_REG_R12];
        frame->r13 = gregs[LINUX_REG_R13];
        frame->r14 = gregs[LINUX_REG_R14];
        frame->r15 = gregs[LINUX_REG_R15];
        frame->rcx = gregs[LINUX_REG_RCX];
        frame->r11 = gregs[LINUX_REG_R11];
        frame->rip = rip;
        frame->rflags = gregs[LINUX_REG_EFL];
        frame->rsp = rsp;
        /* Never let a user frame claim a privileged code segment.
         * Parenthesize SEL_UCODE: the cpu.h macro ends with `| 3`. */
        if (((gregs[LINUX_REG_CSGSFS] >> 32) & 0xffff) ==
            (SEL_UCODE))
            frame->cs = SEL_UCODE;
        task->sig_blocked.sig[0] = uc->uc_sigmask;
        task->sig_siginfo_depth--;
        task->sig_suppress_delivery = true;
        return gregs[LINUX_REG_RAX];
    }

    if (!task->sig_frame_active)
        return (uint64_t)(-EINVAL);
    frame->call.nr = task->sig_saved_rax;
    frame->call.a0 = task->sig_saved_args[0];
    frame->call.a1 = task->sig_saved_args[1];
    frame->call.a2 = task->sig_saved_args[2];
    frame->call.a3 = task->sig_saved_args[3];
    frame->call.a4 = task->sig_saved_args[4];
    frame->call.a5 = task->sig_saved_args[5];
    frame->rbx = task->sig_saved_callee[0];
    frame->rbp = task->sig_saved_callee[1];
    frame->r12 = task->sig_saved_callee[2];
    frame->r13 = task->sig_saved_callee[3];
    frame->r14 = task->sig_saved_callee[4];
    frame->r15 = task->sig_saved_callee[5];
    frame->rcx = task->sig_saved_rcx;
    frame->r11 = task->sig_saved_r11;
    frame->rip = task->sig_saved_rip;
    frame->rflags = task->sig_saved_rflags;
    frame->rsp = task->sig_saved_rsp;
    task->sig_blocked = task->sig_saved_blocked;
    task->sig_frame_active = false;
    task->sig_suppress_delivery = true;
    return task->sig_saved_rax;
}

/* Called by linux_syscall_entry after the syscall result has been written
 * into frame->call.nr.  This is the first safe place where both the current
 * user return context and the target address space are available. */
void linux_signal_prepare_return(hbos_syscall_frame_t *syscall_frame) {
    task_t *task = task_current();
    if (!task || !syscall_frame) return;
    if (task->sig_suppress_delivery) {
        task->sig_suppress_delivery = false;
        return;
    }
    if (task->sig_frame_active) return;

    uint64_t deliverable =
        task->sig_pending.sig[0] & ~task->sig_blocked.sig[0];
    if (!deliverable) return;
    int signal_number = 0;
    while (deliverable) {
        int signal = __builtin_ctzll(deliverable) + 1;
        if (task->sig_handler[signal] != SIG_DFL &&
            task->sig_handler[signal] != SIG_IGN) {
            signal_number = signal;
            break;
        }
        deliverable &= deliverable - 1;
    }
    if (!signal_number) return;

    uint64_t flags = task->sig_action_flags[signal_number];
    uint64_t restorer = task->sig_action_restorer[signal_number];
    uint64_t handler =
        (uint64_t)(uintptr_t)task->sig_handler[signal_number];
    if (!(flags & LINUX_SA_RESTORER) || !restorer) return;

    linux_x86_syscall_return_frame_t *frame =
        (linux_x86_syscall_return_frame_t *)syscall_frame;
    if (frame->rsp < 136) return;

    static int sigdeliv_logs;
    if (signal_number == 17 && task->id >= 95 && sigdeliv_logs < 20) {
        sigdeliv_logs++;
        console_puts("[SIGDELIV17] pid=");
        trace_put_udec(task->id);
        console_puts(" h=");
        trace_put_hex(handler);
        console_puts(" r=");
        trace_put_hex(restorer);
        console_puts(" rip=");
        trace_put_hex(frame->rip);
        console_putchar('\n');
    }

    if (flags & LINUX_SA_SIGINFO) {
        if (task->sig_siginfo_depth >= LINUX_SIGINFO_NEST_MAX) return;
        uint64_t gregs[23];
        memset(gregs, 0, sizeof(gregs));
        gregs[LINUX_REG_R8]  = frame->call.a4;
        gregs[LINUX_REG_R9]  = frame->call.a5;
        gregs[LINUX_REG_R10] = frame->call.a3;
        gregs[LINUX_REG_R11] = frame->r11;
        gregs[LINUX_REG_R12] = frame->r12;
        gregs[LINUX_REG_R13] = frame->r13;
        gregs[LINUX_REG_R14] = frame->r14;
        gregs[LINUX_REG_R15] = frame->r15;
        gregs[LINUX_REG_RDI] = frame->call.a0;
        gregs[LINUX_REG_RSI] = frame->call.a1;
        gregs[LINUX_REG_RBP] = frame->rbp;
        gregs[LINUX_REG_RBX] = frame->rbx;
        gregs[LINUX_REG_RDX] = frame->call.a2;
        gregs[LINUX_REG_RAX] = frame->call.nr;
        gregs[LINUX_REG_RCX] = frame->rcx;
        gregs[LINUX_REG_RSP] = frame->rsp;
        gregs[LINUX_REG_RIP] = frame->rip;
        gregs[LINUX_REG_EFL] = frame->rflags;
        gregs[LINUX_REG_CSGSFS] = (uint64_t)frame->cs << 32;

        linux_siginfo_built_t built;
        if (linux_siginfo_deliver(task, signal_number, flags, restorer,
                                  frame->rsp, LINUX_SI_USER, 0, 0, 0, gregs,
                                  &built) < 0)
            return;
        frame->call.nr = 0;
        frame->call.a0 = (uint64_t)signal_number;
        frame->call.a1 = (uint64_t)(uintptr_t)built.siginfo_address;
        frame->call.a2 = (uint64_t)(uintptr_t)built.ucontext_address;
        frame->call.a3 = 0;
        frame->call.a4 = 0;
        frame->call.a5 = 0;
        frame->rip = handler;
        frame->rsp = built.handler_rsp;
        return;
    }

    if (task->sig_siginfo_depth > 0) return;
    uint64_t signal_rsp = ((frame->rsp - 128) & ~15ULL) - 8;
    if (!linux_user_range_writable(signal_rsp, sizeof(uint64_t))) return;
    *(uint64_t *)(uintptr_t)signal_rsp = restorer;

    task->sig_saved_rax = frame->call.nr;
    task->sig_saved_args[0] = frame->call.a0;
    task->sig_saved_args[1] = frame->call.a1;
    task->sig_saved_args[2] = frame->call.a2;
    task->sig_saved_args[3] = frame->call.a3;
    task->sig_saved_args[4] = frame->call.a4;
    task->sig_saved_args[5] = frame->call.a5;
    task->sig_saved_callee[0] = frame->rbx;
    task->sig_saved_callee[1] = frame->rbp;
    task->sig_saved_callee[2] = frame->r12;
    task->sig_saved_callee[3] = frame->r13;
    task->sig_saved_callee[4] = frame->r14;
    task->sig_saved_callee[5] = frame->r15;
    task->sig_saved_rcx = frame->rcx;
    task->sig_saved_r11 = frame->r11;
    task->sig_saved_rip = frame->rip;
    task->sig_saved_rflags = frame->rflags;
    task->sig_saved_rsp = frame->rsp;
    task->sig_saved_blocked = task->sig_blocked;
    task->sig_frame_active = true;

    linux_signal_consume(task, signal_number, flags);

    frame->call.nr = 0;
    frame->call.a0 = (uint64_t)signal_number;
    frame->call.a1 = 0;
    frame->call.a2 = 0;
    frame->call.a3 = 0;
    frame->call.a4 = 0;
    frame->call.a5 = 0;
    frame->rip = handler;
    frame->rsp = signal_rsp;
}

int linux_signal_prepare_exception(void *exception_frame,
                                   int signal_number, uint64_t cr2,
                                   uint64_t err_code) {
    isr_regs_t *frame = (isr_regs_t *)exception_frame;
    task_t *task = task_current();
    if (!frame || !task || (frame->cs & 3) != 3 ||
        signal_number <= 0 || signal_number >= _NSIG ||
        task->sig_frame_active)
        return -1;

    uint64_t pending_bit = 1ULL << (signal_number - 1);
    uint64_t flags = task->sig_action_flags[signal_number];
    uint64_t handler =
        (uint64_t)(uintptr_t)task->sig_handler[signal_number];
    uint64_t restorer = task->sig_action_restorer[signal_number];
    if (handler <= 1 || (task->sig_blocked.sig[0] & pending_bit) ||
        !(flags & LINUX_SA_RESTORER) || !restorer ||
        !linux_user_range_mapped(handler, 1) ||
        !linux_user_range_mapped(restorer, 1) || frame->rsp < 136)
        return -1;

    if (flags & LINUX_SA_SIGINFO) {
        if (task->sig_siginfo_depth >= LINUX_SIGINFO_NEST_MAX) return -1;
        uint64_t gregs[23];
        memset(gregs, 0, sizeof(gregs));
        gregs[LINUX_REG_R8]  = frame->r8;
        gregs[LINUX_REG_R9]  = frame->r9;
        gregs[LINUX_REG_R10] = frame->r10;
        gregs[LINUX_REG_R11] = frame->r11;
        gregs[LINUX_REG_R12] = frame->r12;
        gregs[LINUX_REG_R13] = frame->r13;
        gregs[LINUX_REG_R14] = frame->r14;
        gregs[LINUX_REG_R15] = frame->r15;
        gregs[LINUX_REG_RDI] = frame->rdi;
        gregs[LINUX_REG_RSI] = frame->rsi;
        gregs[LINUX_REG_RBP] = frame->rbp;
        gregs[LINUX_REG_RBX] = frame->rbx;
        gregs[LINUX_REG_RDX] = frame->rdx;
        gregs[LINUX_REG_RAX] = frame->rax;
        gregs[LINUX_REG_RCX] = frame->rcx;
        gregs[LINUX_REG_RSP] = frame->rsp;
        gregs[LINUX_REG_RIP] = frame->rip;
        gregs[LINUX_REG_EFL] = frame->rflags;
        gregs[LINUX_REG_CSGSFS] = (uint64_t)frame->cs << 32;
        gregs[LINUX_REG_ERR] = err_code;
        gregs[LINUX_REG_TRAPNO] = 14;
        gregs[LINUX_REG_CR2] = cr2;

        int si_code = (signal_number == SIGSEGV)
                          ? ((cr2 == 0 && (err_code & 0x4) == 0) ? 0x80 /* SI_KERNEL (#GP) */
                                      : ((err_code & 0x1) ? LINUX_SEGV_ACCERR
                                                          : LINUX_SEGV_MAPERR))
                          : 1;
        linux_siginfo_built_t built;
        if (linux_siginfo_deliver(task, signal_number, flags, restorer,
                                  frame->rsp, si_code, cr2, err_code, 14,
                                  gregs, &built) < 0)
            return -1;
        frame->rdi = (uint64_t)signal_number;
        frame->rsi = (uint64_t)(uintptr_t)built.siginfo_address;
        frame->rdx = (uint64_t)(uintptr_t)built.ucontext_address;
        frame->rip = handler;
        frame->rsp = built.handler_rsp;
        return 1;
    }

    if (task->sig_siginfo_depth > 0) return -1;
    uint64_t signal_rsp = ((frame->rsp - 128) & ~15ULL) - 8;
    if (!linux_user_range_writable(signal_rsp, sizeof(uint64_t)))
        return -1;
    *(uint64_t *)(uintptr_t)signal_rsp = restorer;

    task->sig_saved_rax = frame->rax;
    task->sig_saved_args[0] = frame->rdi;
    task->sig_saved_args[1] = frame->rsi;
    task->sig_saved_args[2] = frame->rdx;
    task->sig_saved_args[3] = frame->r10;
    task->sig_saved_args[4] = frame->r8;
    task->sig_saved_args[5] = frame->r9;
    task->sig_saved_callee[0] = frame->rbx;
    task->sig_saved_callee[1] = frame->rbp;
    task->sig_saved_callee[2] = frame->r12;
    task->sig_saved_callee[3] = frame->r13;
    task->sig_saved_callee[4] = frame->r14;
    task->sig_saved_callee[5] = frame->r15;
    task->sig_saved_rcx = frame->rcx;
    task->sig_saved_r11 = frame->r11;
    task->sig_saved_rip = frame->rip;
    task->sig_saved_rflags = frame->rflags;
    task->sig_saved_rsp = frame->rsp;
    task->sig_saved_blocked = task->sig_blocked;
    task->sig_frame_active = true;

    linux_signal_consume(task, signal_number, flags);

    frame->rdi = (uint64_t)signal_number;
    frame->rsi = 0;
    frame->rdx = 0;
    frame->rip = handler;
    frame->rsp = signal_rsp;
    return 1;
}

static void linux_copy_stat(linux_x86_stat_t *output,
                            const struct stat *input) {
    memset(output, 0, sizeof(*output));
    output->st_dev = input->st_dev;
    output->st_ino = input->st_ino;
    output->st_nlink = input->st_nlink;
    output->st_mode = input->st_mode;
    output->st_uid = input->st_uid;
    output->st_gid = input->st_gid;
    output->st_rdev = input->st_rdev;
    output->st_size = input->st_size;
    output->st_blksize = 4096;
    output->st_blocks =
        input->st_size > 0 ? (input->st_size + 511) / 512 : 0;
    output->st_atime = input->st_atime;
    output->st_mtime = input->st_mtime;
    output->st_ctime = input->st_ctime;
}

static uint64_t linux_statx_impl(int dirfd, const char *path, int flags,
                                 linux_x86_statx_t *output);

static uint64_t linux_stat_path(const char *path, linux_x86_stat_t *output) {
    if (!path || !output) return (uint64_t)(-EFAULT);
    struct stat native;
    if (linux_compat_overlay_is_path(path)) {
        uint64_t shm_size = 0;
        if (linux_compat_shm_stat(path, &shm_size) < 0)
            return (uint64_t)(-(errno > 0 ? errno : ENOENT));
        memset(&native, 0, sizeof(native));
        native.st_dev = 3;
        native.st_ino = 1;
        native.st_mode = S_IFREG | S_IRUSR | S_IWUSR;
        native.st_nlink = 1;
        native.st_size = (off_t)shm_size;
        linux_copy_stat(output, &native);
        return 0;
    }
    if (stat(path, &native) < 0)
        return (uint64_t)(-(errno > 0 ? errno : EIO));
    linux_copy_stat(output, &native);
    return 0;
}

static uint64_t linux_lstat_path(const char *path, linux_x86_stat_t *output) {
    if (!path || !output) return (uint64_t)(-EFAULT);
    struct stat native;
    if (linux_compat_overlay_is_path(path)) {
        uint64_t shm_size = 0;
        if (linux_compat_shm_stat(path, &shm_size) < 0)
            return (uint64_t)(-(errno > 0 ? errno : ENOENT));
        memset(&native, 0, sizeof(native));
        native.st_dev = 3;
        native.st_ino = 1;
        native.st_mode = S_IFREG | S_IRUSR | S_IWUSR;
        native.st_nlink = 1;
        native.st_size = (off_t)shm_size;
        linux_copy_stat(output, &native);
        return 0;
    }
    if (lstat(path, &native) < 0)
        return (uint64_t)(-(errno > 0 ? errno : EIO));
    linux_copy_stat(output, &native);
    return 0;
}

static uint64_t linux_fstat_fd(int fd, linux_x86_stat_t *output) {
    if (!output) return (uint64_t)(-EFAULT);
    struct stat native;
    task_t *current = task_current();
    if (current && current->fd_table && fd >= 0 && fd < POSIX_MAX_FDS &&
        current->fd_table->entries[fd].used &&
        (current->fd_table->entries[fd].type == FD_MEMFD ||
         current->fd_table->entries[fd].type == FD_INOTIFY)) {
        if (current->fd_table->entries[fd].type == FD_INOTIFY) {
            memset(&native, 0, sizeof(native));
            native.st_dev = 4;
            native.st_ino =
                (ino_t)(current->fd_table->entries[fd].compat_id + 1);
            native.st_mode = S_IFREG | S_IRUSR | S_IWUSR;
            native.st_nlink = 1;
            linux_copy_stat(output, &native);
            return 0;
        }
        uint64_t size;
        if (linux_compat_memfd_size(fd, &size) < 0)
            return (uint64_t)(-(errno > 0 ? errno : EBADF));
        memset(&native, 0, sizeof(native));
        native.st_dev = 3;
        native.st_ino = (ino_t)(current->fd_table->entries[fd].compat_id + 1);
        native.st_mode = S_IFREG | S_IRUSR | S_IWUSR;
        native.st_nlink = 1;
        native.st_size = (off_t)size;
        linux_copy_stat(output, &native);
        return 0;
    }
    if (fstat(fd, &native) < 0)
        return (uint64_t)(-(errno > 0 ? errno : EIO));
    linux_copy_stat(output, &native);
    return 0;
}

static int64_t linux_native_call(uint64_t number, uint64_t a0, uint64_t a1,
                                 uint64_t a2, uint64_t a3, uint64_t a4,
                                 uint64_t a5) {
    hbos_syscall_frame_t native = {
        .nr = number, .a0 = a0, .a1 = a1, .a2 = a2,
        .a3 = a3, .a4 = a4, .a5 = a5
    };
    return (int64_t)syscall_dispatch_frame(&native);
}

/* 最近若干次 open/openat 的环形缓冲（成功与失败都记）。
 *
 * 为什么需要：Chromium 里 base::File::Open 失败会走 CHECK() 直接 int3，
 * 串口上只看到断点地址。而 Chromium 启动时 dlopen 会**成百上千次**探测
 * 不存在的库路径（全是 ENOENT，正常现象），把真正失败的那次淹没在
 * 噪音里。所以这里保留最近 N 条 open 记录，崩溃时一次性倒出来 ——
 * 最后一条就是肇事的那个。
 *
 * 存的是"路径 + 结果"，不存别的：路径要能看出是 /tmp、/dev/shm 还是
 * /proc/self/fd 这类特殊位置。 */
#define LINUX_OPEN_TRACE_SLOTS 16

typedef struct {
    int used;
    int ok;
    int error;
    int pid;                     /**< 发起 open 的进程号 */
    int fd;                      /**< 成功时的 fd 号（失败为 -1） */
    uint32_t flags;
    char path[192];
} linux_open_trace_t;

static linux_open_trace_t linux_open_trace[LINUX_OPEN_TRACE_SLOTS];
static uint32_t linux_open_trace_next;

static void linux_open_trace_record(const char *path, int flags, int ok,
                                    int error, int fd) {
    linux_open_trace_t *slot =
        &linux_open_trace[linux_open_trace_next % LINUX_OPEN_TRACE_SLOTS];
    linux_open_trace_next++;
    slot->used = 1;
    slot->ok = ok;
    slot->error = error;
    slot->pid = task_get_process_id();
    slot->fd = fd;
    slot->flags = (uint32_t)flags;
    slot->path[0] = '\0';
    if (path) {
        size_t i = 0;
        while (path[i] && i < sizeof(slot->path) - 1) {
            slot->path[i] = path[i];
            i++;
        }
        slot->path[i] = '\0';
    }
}

/** 打印最近的 open 记录（按时间顺序，从旧到新）。 */
void linux_open_trace_dump(void) {
    console_puts("[OPEN-TRACE] last opens:\n");
    uint32_t total = linux_open_trace_next;
    uint32_t count = total < LINUX_OPEN_TRACE_SLOTS ? total
                                                     : LINUX_OPEN_TRACE_SLOTS;
    uint32_t start = total - count;
    for (uint32_t i = 0; i < count; i++) {
        const linux_open_trace_t *slot =
            &linux_open_trace[(start + i) % LINUX_OPEN_TRACE_SLOTS];
        console_puts("[OPEN-TRACE] pid=");
        trace_put_udec((uint64_t)slot->pid);
        console_putchar(' ');
        console_puts(slot->ok ? "ok   " : "FAIL ");
        console_puts(slot->path);
        console_puts(" flags=0x");
        trace_put_hex(slot->flags);
        if (slot->ok) {
            console_puts(" fd=");
            trace_put_udec((uint64_t)slot->fd);
        } else {
            console_puts(" errno=");
            trace_put_udec((uint64_t)slot->error);
        }
        console_putchar('\n');
    }
}

/* ── 失败 syscall 的 errno 环形缓冲 ─────────────────────────────
 *
 * 为什么需要它：Chromium 的 browser 进程在 0x1103928A69 处
 *   cmp $0x20,%eax   ; EPIPE
 *   je  ok
 *   cmp $0x68,%eax   ; ECONNRESET
 *   jne int3;ud2     ; IMMEDIATE_CRASH
 * 只放行 EPIPE(32) / ECONNRESET(104) 两个 errno。要修它就必须知道
 * **HBOS 那条路径实际返回了哪个 errno**，而现有 [FDERR] 只覆盖固定的
 * 十几个 nr、预算 80 条，早就被启动期噪声吃光了（r85/base-r1 日志里
 * 一条都没有）。
 *
 * 这里改成：所有返回负值的 Linux syscall 都进环形缓冲（跳过 ENOENT，
 * 那是"库路径探测"的噪声），**不往串口写任何东西**，只在用户态异常时
 * 随 fd 表一起 dump。所以对时间线没有影响，也不需要额外开关。
 * 前置条件：只在 linux_syscall_dispatch_frame 的出口调用一次。 */
#define LINUX_ERRNO_TRACE_SLOTS 24

typedef struct {
    int used;
    int pid;
    uint64_t number;
    uint64_t a0;
    uint64_t a1;
    int64_t result;
    char path[40];      /**< 路径类 syscall 的路径快照（调用当场复制） */
} linux_errno_trace_t;

static linux_errno_trace_t linux_errno_trace[LINUX_ERRNO_TRACE_SLOTS];
static uint32_t linux_errno_trace_next;
/* 按 errno 值留"最后一次"——环形缓冲会被别的进程挤掉，而 Chromium 崩溃时
 * 读的往往是对象里**缓存**的错误码（见 0x1103518850：加锁读 this+0x68）。
 * 于是"最后一次 EINVAL 是哪条 syscall"比"最近 24 条失败"更可能命中。 */
#define LINUX_ERRNO_LAST_SLOTS 8
static linux_errno_trace_t linux_errno_last[LINUX_ERRNO_LAST_SLOTS];

static const char *linux_errno_name(int64_t error) {
    switch ((int)-error) {
    case 1:   return "EPERM";
    case 2:   return "ENOENT";
    case 5:   return "EIO";
    case 9:   return "EBADF";
    case 11:  return "EAGAIN";
    case 13:  return "EACCES";
    case 14:  return "EFAULT";
    case 16:  return "EBUSY";
    case 19:  return "ENODEV";
    case 22:  return "EINVAL";
    case 32:  return "EPIPE";
    case 38:  return "ENOSYS";
    case 88:  return "ENOTSOCK";
    case 95:  return "EOPNOTSUPP";
    case 104: return "ECONNRESET";
    case 107: return "ENOTCONN";
    case 110: return "ETIMEDOUT";
    case 111: return "ECONNREFUSED";
    default:  return "?";
    }
}

/* 路径类 syscall 的路径参数在哪个寄存器。只登记真正需要的几个：
 * 记录发生在 syscall 退出的那一刻，用户缓冲还可能已经被释放，所以必须
 * 当场复制（和 [OPEN-TRACE] 同一套理由）。 */
static uint64_t linux_errno_path_argument(uint64_t number, uint64_t a0,
                                          uint64_t a1) {
    switch (number) {
    case 2:  case 4:  case 21: case 80: case 89: case 90:
        return a0;                       /* open/stat/access/chdir/readlink/chmod */
    case 257: case 259: case 267:        /* openat/newfstatat/readlinkat */
        return a1;
    default:
        return 0;
    }
}

static void linux_errno_copy_path(uint64_t pointer, char *out, uint32_t capacity) {
    uint32_t i = 0;
    if (!out || !capacity) return;
    out[0] = '\0';
    if (!pointer || pointer >= 0x0000800000000000ULL) return;
    if (!vmm_get_phys(pointer & ~(uint64_t)(PAGE_SIZE - 1))) return;
    while (i + 1 < capacity) {
        char c = *(volatile char *)(uintptr_t)(pointer + i);
        if (!c) break;
        out[i++] = c;
    }
    out[i] = '\0';
}

/** 这些 (syscall, errno) 组合是**正常现象**，不是线索，别占用环。
 *
 * 这张表是踩出来的：24 槽的环里，Chromium 一条启动就能塞进几十条
 * futex 的 ETIMEDOUT（正常超时）、recvmsg 的 EAGAIN（非阻塞空读）、
 * ioctl 的 ENOTTY（能力探测）、readlink 打在普通文件上的 EINVAL ——
 * 真正想看的那条 EINVAL 反而被挤掉了（实测崩溃 2 就是这样丢的）。
 *
 * 注意只滤"已经确认过语义正确"的组合，不要因为吵就滤掉没查清的。 */
static int linux_errno_is_noise(uint64_t number, int64_t result) {
    int err = (int)-result;
    switch (number) {
        case 202:                        /* futex：超时 / 被唤醒 */
            return err == 110 || err == 11 || err == 4;
        case 0: case 1:                  /* read / write */
        case 45: case 46: case 47:       /* recvfrom / sendmsg / recvmsg */
            return err == 11 || err == 4;
        case 7: case 232:                /* poll / epoll_wait */
            return err == 4;
        case 16:                         /* ioctl 能力探测 */
            return err == 25;            /* ENOTTY */
        case 13:                         /* rt_sigaction：未实现的信号 */
        case 89: case 267:               /* readlink(at) 打在普通文件上 */
            return err == 22;            /* EINVAL，Linux 同样这么报 */
        case 334:                        /* rseq 能力探测 */
            return err == 38;            /* ENOSYS */
        default:
            return 0;
    }
}

static void linux_errno_trace_record(uint64_t number, uint64_t a0,
                                     uint64_t a1, int64_t result) {
    if (result >= 0 || result == -ENOENT) return;
    if (linux_errno_is_noise(number, result)) return;
    linux_errno_trace_t *slot =
        &linux_errno_trace[linux_errno_trace_next % LINUX_ERRNO_TRACE_SLOTS];
    linux_errno_trace_next++;
    slot->used = 1;
    slot->pid = task_get_process_id();
    slot->number = number;
    slot->a0 = a0;
    slot->a1 = a1;
    slot->result = result;
    linux_errno_copy_path(linux_errno_path_argument(number, a0, a1),
                          slot->path, sizeof(slot->path));
    /* 按 (pid, errno) 双键留存：不同进程的 EINVAL 不能互相覆盖 ——
     * 实测 renderer 的 prctl/readlink 噪声会把 browser 的 EINVAL 顶掉。 */
    {
        uint32_t base = ((uint32_t)(-result) * 31u +
                         (uint32_t)slot->pid) % LINUX_ERRNO_LAST_SLOTS;
        linux_errno_trace_t *target = &linux_errno_last[base];
        for (uint32_t i = 0; i < LINUX_ERRNO_LAST_SLOTS; i++) {
            linux_errno_trace_t *candidate =
                &linux_errno_last[(base + i) % LINUX_ERRNO_LAST_SLOTS];
            if (!candidate->used ||
                (candidate->pid == slot->pid &&
                 candidate->result == slot->result)) {
                target = candidate;
                break;
            }
        }
        *target = *slot;
    }
}

/** 打印最近的失败 syscall（最旧在前，最后一条即崩溃前那一次）。 */
void linux_errno_trace_dump(void) {
    if (!linux_errno_trace_next) {
        console_puts("[ERRNO] no failed syscall recorded\n");
        return;
    }
    console_puts("[ERRNO] last failed syscalls (oldest first):\n");
    uint32_t total = linux_errno_trace_next;
    uint32_t count = total < LINUX_ERRNO_TRACE_SLOTS ? total
                                                     : LINUX_ERRNO_TRACE_SLOTS;
    uint32_t start = total - count;
    for (uint32_t i = 0; i < count; i++) {
        const linux_errno_trace_t *slot =
            &linux_errno_trace[(start + i) % LINUX_ERRNO_TRACE_SLOTS];
        int self_pid = task_get_process_id();
        console_puts("[ERRNO] pid=");
        trace_put_udec((uint64_t)slot->pid);
        if (slot->pid == self_pid) console_putchar('*');  /* 崩溃进程自己的 */
        console_puts(" nr=");
        trace_put_udec(slot->number);
        console_puts(slot->number == 157 ? " opt=0x" : " a0=0x");
        trace_put_hex(slot->a0);
        console_puts(" a1=0x");
        trace_put_hex(slot->a1);
        if (slot->path[0]) {
            console_puts(" path=\"");
            console_puts(slot->path);
            console_putchar('"');
        }
        console_puts(" errno=");
        trace_put_udec((uint64_t)(-slot->result));
        console_putchar(' ');
        console_puts(linux_errno_name(slot->result));
        if (i + 1 == count) console_puts("  <-- last before trap");
        console_putchar('\n');
    }
    /* Chromium 那条判定读的是对象里的**缓存错误码**（不是紧跟的这次
     * syscall），所以把崩溃进程自己的历史单独再列一遍：环形缓冲是全局
     * 的，别的进程一吵就把它挤掉了。 */
    console_puts("[ERRNO] last failure per (pid, errno):\n");
    for (uint32_t i = 0; i < LINUX_ERRNO_LAST_SLOTS; i++) {
        const linux_errno_trace_t *last = &linux_errno_last[i];
        if (!last->used) continue;
        console_puts("[ERRNO]  errno=");
        trace_put_udec((uint64_t)(-last->result));
        console_putchar(' ');
        console_puts(linux_errno_name(last->result));
        console_puts(" pid=");
        trace_put_udec((uint64_t)last->pid);
        console_puts(" nr=");
        trace_put_udec(last->number);
        console_puts(" a0=0x");
        trace_put_hex(last->a0);
        if (last->path[0]) {
            console_puts(" path=\"");
            console_puts(last->path);
            console_putchar('"');
        }
        console_putchar('\n');
    }
    int self_pid = task_get_process_id();
    uint32_t shown = 0;
    console_puts("[ERRNO] failures of the trapping pid only (newest first):\n");
    for (uint32_t i = 0; i < count && shown < 6; i++) {
        const linux_errno_trace_t *slot =
            &linux_errno_trace[(start + count - 1 - i) % LINUX_ERRNO_TRACE_SLOTS];
        if (slot->pid != self_pid) continue;
        console_puts("[ERRNO]  pid=");
        trace_put_udec((uint64_t)slot->pid);
        console_puts(" nr=");
        trace_put_udec(slot->number);
        console_puts(" errno=");
        trace_put_udec((uint64_t)(-slot->result));
        console_putchar(' ');
        console_puts(linux_errno_name(slot->result));
        if (slot->path[0]) {
            console_puts(" path=\"");
            console_puts(slot->path);
            console_putchar('"');
        }
        console_putchar('\n');
        shown++;
    }
}

/* ── open 的 flags 传递链校验 + /dev/null 请求侧记录 ─────────────
 *
 * 为什么要有这两样：Chromium 的 base::File 在 open/接管 fd 之后做
 *   fcntl(fd, F_GETFL) & O_ACCMODE  ==  它请求的访问模式
 * 不等即 int3。已知现场（r85）：fd=7 是 /dev/null、账上 accmode=0，
 * 而包装层的期望值来自调用点的**常量 2**（反汇编：0x1109cc3fc4
 * `mov $0x2,%ecx` → 0x1109cc4110 的 `mov %ecx,%r14d` → 0x1109cd39d0
 * 的 `mov %edx,%r12d` → 包装层 0x1109cd3810 的
 * `test %r15d;setne sil;add esi,esi` = 期望 O_RDWR）。
 *
 * 于是只剩两种可能：(A) Chromium 自己把一个 O_RDONLY 的 /dev/null 当成
 * 可写句柄；(B) flags 在到达 posix open() 之前被改写。这里把三处值都留下：
 *   ① Linux syscall 入口的 flags（nr 2 的 a1 / nr 257 的 a2）
 *   ② HBOS_SYS_OPEN 实际收到的 f->a1（就是交给 open() 的那一份）
 *   ③ open 成功后 fd 条目里记下的 accmode
 * ①②不等 = 传递链被改写；②③不等 = 记账被改写；都相等 = 客户端自己的预期问题。
 * 同时把**每一次 /dev/null 的请求**（fd + flags + pid）记进 8 槽环，
 * 因为肇事 fd 往往是祖先进程早期开的，普通的 open 环形缓冲早被刷掉了。 */
static int g_open_entry_valid;
static int g_open_entry_flags;
static int g_openflags_budget = 8;

#define LINUX_DEVNULL_SLOTS 32
static struct {
    int used;
    int pid;
    int fd;
    int flags;
} g_devnull_ring[LINUX_DEVNULL_SLOTS];
static uint32_t g_devnull_next;

static void linux_devnull_record(int fd, int flags) {
    uint32_t index = g_devnull_next % LINUX_DEVNULL_SLOTS;
    g_devnull_next++;
    g_devnull_ring[index].used = 1;
    g_devnull_ring[index].pid = task_get_process_id();
    g_devnull_ring[index].fd = fd;
    g_devnull_ring[index].flags = flags;
}

void linux_devnull_dump(void) {
    if (!g_devnull_next) {
        console_puts("[DEVNULL-REQ] no /dev/null open recorded\n");
        return;
    }
    uint32_t total = g_devnull_next;
    uint32_t count = total < LINUX_DEVNULL_SLOTS ? total : LINUX_DEVNULL_SLOTS;
    uint32_t start = total - count;
    console_puts("[DEVNULL-REQ] /dev/null opens (oldest first):\n");
    for (uint32_t i = 0; i < count; i++) {
        const typeof(g_devnull_ring[0]) *slot =
            &g_devnull_ring[(start + i) % LINUX_DEVNULL_SLOTS];
        console_puts("[DEVNULL-REQ] pid=");
        trace_put_udec((uint64_t)slot->pid);
        console_puts(" fd=");
        trace_put_udec((uint64_t)slot->fd);
        console_puts(" flags=0x");
        trace_put_hex((uint64_t)(unsigned)slot->flags);
        console_puts(" req_accmode=");
        trace_put_udec((uint64_t)(slot->flags & O_ACCMODE));
        if (i + 1 == count) console_puts("  <-- last");
        console_putchar('\n');
    }
}

/* ── fcntl(F_GETFL) 追踪 ────────────────────────────────────────
 *
 * Chromium 的 base::File 在接管一个 fd 之后会
 *   fcntl(fd, F_GETFL) & O_ACCMODE  ==  它以为的访问模式
 * 不一致就判定"打开失败"并 IMMEDIATE_CRASH（int3;ud2）。
 *
 * 崩溃现场只剩一个 int3 地址，所以每条记录必须自带**身份**：
 *   pid        —— 环形缓冲是全局的。不记 pid 就会把别的进程的 fd 当成
 *                 肇事者（实测 r85：renderer 的 fd 7 是 /dev/null，
 *                 browser 的 fd 7 是 BrowserMetrics 文件）。
 *   type/path  —— 同一个号码在不同进程里是完全不同的东西。
 * 排查顺序：最后一条 F_GETFL 的 fd → 它的 type/path → 再看 [FD-TABLE]
 * 与 [FDID] 判断这个 fd 是 open 造的还是 dup2/SCM_RIGHTS 搬过来的。 */
#define LINUX_GETFL_TRACE_SLOTS 16

typedef struct {
    int used;
    int pid;                     /**< 发起调用的进程号 */
    int fd;
    int returned;                /**< F_GETFL 的返回值 */
    int expected;                /**< 调用方期望的 O_ACCMODE，-1 = 未知 */
    int type;                    /**< 调用瞬间该 fd 的条目类型 */
    char path[48];               /**< 调用瞬间该 fd 的路径（身份） */
} linux_getfl_trace_t;

static linux_getfl_trace_t linux_getfl_trace[LINUX_GETFL_TRACE_SLOTS];
static uint32_t linux_getfl_trace_next;

static void trace_copy_str(char *dst, uint32_t capacity, const char *src) {
    uint32_t i = 0;
    if (!dst || !capacity) return;
    if (src) {
        while (src[i] && i + 1 < capacity) { dst[i] = src[i]; i++; }
    }
    dst[i] = '\0';
}

static void linux_getfl_trace_record(int fd, int returned, int expected) {
    linux_getfl_trace_t *slot =
        &linux_getfl_trace[linux_getfl_trace_next % LINUX_GETFL_TRACE_SLOTS];
    linux_getfl_trace_next++;
    memset(slot, 0, sizeof(*slot));
    slot->used = 1;
    slot->pid = task_get_process_id();
    slot->fd = fd;
    slot->returned = returned;
    slot->expected = expected;
    task_t *cur = task_current();
    if (cur && cur->fd_table && fd >= 0 && fd < POSIX_MAX_FDS &&
        cur->fd_table->entries[fd].used) {
        slot->type = cur->fd_table->entries[fd].type;
        trace_copy_str(slot->path, sizeof(slot->path),
                       cur->fd_table->entries[fd].path);
    }
}

/** 打印最近的 F_GETFL 记录（最旧在前，最后一条即肇事者）。 */
void linux_getfl_trace_dump(void) {
    if (!linux_getfl_trace_next) return;
    console_puts("[GETFL-TRACE] last F_GETFL:\n");
    uint32_t total = linux_getfl_trace_next;
    uint32_t count = total < LINUX_GETFL_TRACE_SLOTS ? total
                                                     : LINUX_GETFL_TRACE_SLOTS;
    uint32_t start = total - count;
    for (uint32_t i = 0; i < count; i++) {
        const linux_getfl_trace_t *slot =
            &linux_getfl_trace[(start + i) % LINUX_GETFL_TRACE_SLOTS];
        console_puts("[GETFL-TRACE] pid=");
        trace_put_udec((uint64_t)slot->pid);
        console_puts(" fd=");
        trace_put_udec((uint64_t)slot->fd);
        console_puts(" type=");
        trace_put_udec((uint64_t)slot->type);
        console_puts(" ret=0x");
        trace_put_hex((uint64_t)(unsigned)slot->returned);
        console_puts(" accmode=");
        trace_put_udec((uint64_t)(slot->returned & O_ACCMODE));
        console_puts(" expected=");
        if (slot->expected < 0) console_putchar('-');
        trace_put_udec((uint64_t)(slot->expected < 0 ? 1 : slot->expected));
        if (slot->path[0]) {
            console_puts(" path=");
            console_puts(slot->path);
        }
        if (slot->expected >= 0 &&
            (slot->returned & O_ACCMODE) != slot->expected)
            console_puts("  <-- MISMATCH");
        else if (i + 1 == count)
            console_puts("  <-- last before trap");
        console_putchar('\n');
    }
}

/* 记录 open/openat 的失败（路径 + flags + errno）。
 *
 * Chromium 里 base::File::Open 失败会走 CHECK() 直接 int3 崩掉，串口上
 * 只看得到一个断点地址，看不出是哪个路径没打开。把这行打进日志才能把
 * "崩溃点" 翻译成 "哪个文件没找到"。
 *
 * 只记失败，不记成功 —— 成功路径太吵，会把关键行冲掉。 */
static void linux_open_fail_log(const char *path, int flags, int error) {
    if (!linux_debug_syscall_dump) return;
    static volatile uint32_t budget = 128;
    if (error == ENOENT || error == EEXIST || error == ENOTDIR) return;
    uint32_t remaining = __atomic_load_n(&budget, __ATOMIC_RELAXED);
    while (remaining && !__atomic_compare_exchange_n(
               &budget, &remaining, remaining - 1, 0,
               __ATOMIC_RELAXED, __ATOMIC_RELAXED)) { }
    if (!remaining) return;
    console_puts("[OPEN-FAIL] path=");
    console_puts(path ? path : "(null)");
    console_puts(" flags=0x");
    trace_put_hex((uint64_t)flags);
    console_puts(" errno=");
    trace_put_udec((uint64_t)error);
    console_putchar('\n');
}

/* fd 类型的可读名（诊断用）。 */
static const char *linux_fd_type_name(int type) {
    switch (type) {
    case FD_FILE:    return "FILE";
    case FD_SOCKET:  return "SOCKET";
    case FD_PIPE:    return "PIPE";
    case FD_EVENT:   return "EVENT";
    case FD_EPOLL:   return "EPOLL";
    case FD_UNIX:    return "UNIX";
    case FD_MEMFD:   return "MEMFD";
    case FD_INOTIFY: return "INOTIFY";
    case FD_TIMER:   return "TIMER";
    case FD_SIGNALFD:return "SIGNALFD";
    default:         return "?";
    }
}

/** 打印当前进程的 fd 表（用户态异常时调用）。
 *
 * Chromium 的 base::File 有两条独立的失败路径：
 *   1. open 失败 —— 走 open trace 能看到路径；
 *   2. open 成功但 **F_GETFL 校验访问模式**失败 —— 走 fd 表才能定位。
 * 第 2 条只在有"某个 fd 拿在手上"时发生（比如 Mojo 从父进程继承来的
 * 通道 fd），open trace 里根本没有它的记录，必须靠 fd 表反查。
 *
 * 不变量：无返回值；只往串口写，不改任何状态。
 * 前置条件：当前任务存在（有 fd 表）。 */
/* fd 出处标签的短名，只用于 [TRAP-CTX]/[FD-TABLE] 诊断。 */
static const char *fd_origin_name(uint8_t origin) {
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

/**
 * 用户态陷阱时打印"肇事 fd"的上下文。
 *
 * 为什么需要：renderer 的 base::File::Open 校验失败是 int3，现场唯一能
 * 指认"哪个 fd、什么访问模式"的线索在 rdi —— Chromium 的 fcntl 包装只把
 * F_GETFL 写进 esi，rdi 保留被检查的 fd 号（r85 现场已证 rdi=7、
 * F_GETFL 返回 O_RDONLY 而期望 O_RDWR）。但并非所有 int3 的 rdi 都是 fd
 * （0x1103928A69 那条的 rdi 是缓存的 errno），所以 fd 号不合法时明确打印
 * fd=invalid，避免把无关的寄存器值误读成 fd。
 */
void linux_trap_fd_context(uint64_t rip, uint64_t fd_candidate,
                           uint64_t arg_rsi, uint64_t arg_rdx,
                           uint64_t arg_rcx, uint64_t arg_r8,
                           uint64_t arg_r9) {
    console_puts("[TRAP-CTX] rip=0x");
    trace_put_hex(rip);
    /* rdi 未必就是 fd：把六个整数参数寄存器全打出来，避免再靠猜。
     * （实测同一条 CHECK 两次落在 fd=7 与 fd=0，说明 rdi 的来源不稳定。） */
    console_puts(" args rdi=0x");
    trace_put_hex(fd_candidate);
    console_puts(" rsi=0x");
    trace_put_hex(arg_rsi);
    console_puts(" rdx=0x");
    trace_put_hex(arg_rdx);
    console_puts(" rcx=0x");
    trace_put_hex(arg_rcx);
    console_puts(" r8=0x");
    trace_put_hex(arg_r8);
    console_puts(" r9=0x");
    trace_put_hex(arg_r9);
    task_t *cur = task_current();
    if (!cur || !cur->fd_table || fd_candidate >= POSIX_MAX_FDS) {
        console_puts(" fd=invalid\n");
        return;
    }
    const fd_entry_t *e = &cur->fd_table->entries[fd_candidate];
    if (!e->used) {
        console_puts(" fd=invalid\n");
        return;
    }
    console_puts(" fd=");
    trace_put_udec(fd_candidate);
    console_puts(" accmode=");
    trace_put_udec((uint64_t)(e->flags & O_ACCMODE));
    console_puts(" type=");
    console_puts(linux_fd_type_name(e->type));
    console_puts(" via=");
    console_puts(fd_origin_name(e->origin));
    if (e->path[0]) {
        console_puts(" path=");
        console_puts(e->path);
    }
    console_putchar('\n');
}

/** 打印 exec 现场的低号 fd（3..12）。
 *
 * 存在的理由：Chromium 把共享内存句柄的号码写死在子进程命令行里
 * （--pseudonymization-salt-handle=7 之类），撞了就会在子进程里拿到
 * 完全不相干的东西。只有"父进程 spawn 那一刻 fd 3..12 是什么"能判定
 * 是号码被抢了还是压根没建出来 —— crash dump 里的 fd 表是**事后**的，
 * 答不了这个问题。 */
void linux_exec_fd_snapshot(void) {
    if (!linux_debug_syscall_dump) return;
    static unsigned budget = 12;
    task_t *cur = task_current();
    if (!cur || !cur->fd_table || !budget) return;
    budget--;
    console_puts("[EXEC-FD]");
    /* 从 fd 0 开始打：Konsole 空白的排查里最关键的一行就是"execve 那一
     * 刻 fd 0/1/2 到底还活着吗、指向哪个节点"。原来从 3 起，恰好把
     * 标准输入输出漏掉，于是只能靠 bash 的报错反推。 */
    for (int fd = 0; fd <= 12; fd++) {
        const fd_entry_t *e = &cur->fd_table->entries[fd];
        console_puts(" ");
        trace_put_udec((uint64_t)fd);
        console_puts(":");
        if (!e->used) {
            console_putchar('-');
            continue;
        }
        console_puts(linux_fd_type_name(e->type));
        console_puts("/");
        trace_put_udec((uint64_t)(e->flags & O_ACCMODE));
        if (e->path[0]) {
            console_puts("=");
            for (int i = 0; e->path[i] && i < 48; i++)
                console_putchar(e->path[i]);
        }
    }
    console_putchar('\n');
}

void linux_fd_table_dump(void) {
    task_t *cur = task_current();
    if (!cur || !cur->fd_table) {
        console_puts("[FD-TABLE] no fd table\n");
        return;
    }
    console_puts("[FD-TABLE] open fds:\n");
    for (int fd = 0; fd < POSIX_MAX_FDS; fd++) {
        const fd_entry_t *e = &cur->fd_table->entries[fd];
        if (!e->used) continue;
        console_puts("[FD-TABLE] fd=");
        trace_put_udec((uint64_t)fd);
        console_puts(" type=");
        console_puts(linux_fd_type_name(e->type));
        console_puts(" flags=0x");
        trace_put_hex((uint64_t)(unsigned)e->flags);
        console_puts(" accmode=");
        trace_put_udec((uint64_t)(e->flags & O_ACCMODE));
        {
            int owner = 0;
            console_puts(" via=");
            console_puts(linux_fdid_event_of(fd, &owner));
        }
        if (e->path[0]) {
            console_puts(" path=");
            console_puts(e->path);
        }
        console_putchar('\n');
    }
    linux_fdid_dump();
    linux_devnull_dump();
    linux_shm_trace_dump();
    /* 文件类 fd 各打一条出身链：Chromium 的 base::File 校验针对的就是这些
     * fd（实测肇事者是 /dev/null），而 open trace 只有 16 条、早被 dlopen
     * 探测冲掉了。链最多 8 跳，靠 inherit 的 parent_pid 串起来。 */
    for (int fd = 0; fd < POSIX_MAX_FDS; fd++) {
        if (!cur->fd_table->entries[fd].used) continue;
        if (cur->fd_table->entries[fd].type != FD_FILE) continue;
        linux_fdid_chain_dump(fd, 8);
    }
    linux_errno_trace_dump();
}

/* Resolve symlinks in the parent directory of `path` while keeping the leaf
 * component intact so O_CREAT / O_NOFOLLOW opens under symlinked dirs succeed. */
static void linux_resolve_parent_symlinks(char path[VFS_MAX_NAME]) {
    if (!path || path[0] != '/') return;
    size_t len = strlen(path);
    while (len > 1 && path[len - 1] == '/') {
        path[--len] = '\0';
    }
    char *slash = NULL;
    for (size_t i = len; i > 0; i--) {
        if (path[i - 1] == '/') {
            slash = &path[i - 1];
            break;
        }
    }
    if (!slash || slash == path) return;
    size_t parent_len = (size_t)(slash - path);
    const char *leaf = slash + 1;
    size_t leaf_len = strlen(leaf);
    if (!leaf_len || parent_len >= VFS_MAX_NAME) return;
    char parent[VFS_MAX_NAME];
    memcpy(parent, path, parent_len);
    parent[parent_len] = '\0';
    char resolved_parent[VFS_MAX_NAME];
    if (vfs_resolve_symlinks(parent, resolved_parent, sizeof(resolved_parent)) != 0)
        return;
    size_t rlen = strlen(resolved_parent);
    if (rlen == 0) return;
    size_t need = rlen + (rlen > 1 ? 1u : 0u) + leaf_len + 1u;
    if (need > VFS_MAX_NAME) return;
    if (rlen == 1 && resolved_parent[0] == '/') {
        path[0] = '/';
        memcpy(path + 1, leaf, leaf_len + 1);
    } else {
        memcpy(path, resolved_parent, rlen);
        path[rlen] = '/';
        memcpy(path + rlen + 1, leaf, leaf_len + 1);
    }
}

/* Resolve a Linux *at pathname without adding a second VFS path model.
 * Absolute paths intentionally ignore dirfd, matching Linux.  Relative
 * paths reuse the canonical path already retained by HBOS directory fds. */
static int linux_resolve_at_path(int dirfd, const char *path,
                                 char output[VFS_MAX_NAME]) {
    if (!path) return -EFAULT;
    if (!path[0]) return -ENOENT;
    if (path[0] == '/')
        return vfs_resolve_path("/", path, output, VFS_MAX_NAME) < 0 ?
            -EINVAL : 0;

    const char *base = NULL;
    char cwd[VFS_MAX_NAME];
    if (dirfd == -100) { /* AT_FDCWD */
        if (!getcwd(cwd, sizeof(cwd))) return -EIO;
        base = cwd;
    } else {
        task_t *current = task_current();
        if (!current || !current->fd_table || dirfd < 0 ||
            dirfd >= POSIX_MAX_FDS ||
            !current->fd_table->entries[dirfd].used)
            return -EBADF;
        fd_entry_t *entry = &current->fd_table->entries[dirfd];
        if (!entry->node || entry->node->type != VFS_NODE_DIR)
            return -ENOTDIR;
        if (!entry->path[0]) return -ENOENT;
        base = entry->path;
    }
    return vfs_resolve_path(base, path, output, VFS_MAX_NAME) < 0 ?
        -EINVAL : 0;
}

static uint64_t linux_newfstatat(int dirfd, const char *path,
                                 linux_x86_stat_t *output, int flags) {
    const int supported = AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW | 0x800;
    if (flags & ~supported) return (uint64_t)(-EINVAL);
    if (!path || !output) return (uint64_t)(-EFAULT);
    if (!path[0]) {
        if (!(flags & AT_EMPTY_PATH)) return (uint64_t)(-ENOENT);
        if (dirfd != AT_FDCWD) return linux_fstat_fd(dirfd, output);
        char cwd[VFS_MAX_NAME];
        if (!getcwd(cwd, sizeof(cwd)))
            return (uint64_t)(-(errno > 0 ? errno : EIO));
        return linux_stat_path(cwd, output);
    }
    char resolved[VFS_MAX_NAME];
    int status = linux_resolve_at_path(dirfd, path, resolved);
    if (status < 0) return (uint64_t)(int64_t)status;
    return (flags & AT_SYMLINK_NOFOLLOW) ?
        linux_lstat_path(resolved, output) : linux_stat_path(resolved, output);
}

static uint64_t linux_vector_io(int fd, const linux_x86_iovec_t *vectors,
                                uint64_t count, int write_operation) {
    if ((!vectors && count) || count > 1024)
        return (uint64_t)(count > 1024 ? -EINVAL : -EFAULT);
    /* 用户程序以 127 退出（动态链接器找不到库）时，真正的原因只写在它输出到
     * stderr 的那几行里。内核此前只打印 syscall 参数、看不到内容，排查只能靠
     * 猜"缺哪个库"。这里把 stderr 内容原样转发到控制台。
     * 默认关闭，`setenv stderr 1` 打开。 */
    if (write_operation && fd == 2 && linux_debug_stderr_echo) {
        for (uint64_t i = 0; i < count && i < 8; i++) {
            if (!vectors[i].base || !vectors[i].length) continue;
            uint64_t n = vectors[i].length;
            if (n > 1024) n = 1024;
            console_puts("[STDERR] ");
            const char *text = (const char *)(uintptr_t)vectors[i].base;
            for (uint64_t k = 0; k < n; k++) {
                char ch = text[k];
                console_putchar(ch == '\n' ? '|' : ch);
            }
            console_putchar('\n');
        }
    }
    if (write_operation && count > 1 && count <= 64) {
        size_t total_len = 0;
        int valid = 1;
        for (uint64_t i = 0; i < count; i++) {
            if (!vectors[i].base && vectors[i].length) { valid = 0; break; }
            if (vectors[i].length > 4096U - total_len) { total_len = 4097U; break; }
            total_len += (size_t)vectors[i].length;
        }
        if (valid && total_len > 0 && total_len <= 4096U) {
            uint8_t coalesced[4096];
            size_t off = 0;
            for (uint64_t i = 0; i < count; i++) {
                if (!vectors[i].length) continue;
                memcpy(coalesced + off,
                       (const void *)(uintptr_t)vectors[i].base,
                       (size_t)vectors[i].length);
                off += (size_t)vectors[i].length;
            }
            return (uint64_t)linux_native_call(
                HBOS_SYS_WRITE, (uint64_t)fd, (uint64_t)(uintptr_t)coalesced,
                (uint64_t)total_len, 0, 0, 0);
        }
    }
    int64_t total = 0;
    for (uint64_t i = 0; i < count; i++) {
        if (!vectors[i].base && vectors[i].length)
            return total ? (uint64_t)total : (uint64_t)(-EFAULT);
        if (vectors[i].length > (uint64_t)(INT64_MAX - total))
            return total ? (uint64_t)total : (uint64_t)(-EINVAL);
        int64_t result = linux_native_call(
            write_operation ? HBOS_SYS_WRITE : HBOS_SYS_READ,
            (uint64_t)fd, (uint64_t)(uintptr_t)vectors[i].base,
            vectors[i].length, 0, 0, 0);
        if (result < 0) return total ? (uint64_t)total : (uint64_t)result;
        total += result;
        if ((uint64_t)result < vectors[i].length) break;
    }
    return (uint64_t)total;
}

static uint64_t linux_pread64(int fd, void *buffer, uint64_t count,
                              uint64_t offset) {
    if (!buffer && count) return (uint64_t)(-EFAULT);
    if (count > INT32_MAX) return (uint64_t)(-EINVAL);
    task_t *current = task_current();
    if (!current || !current->fd_table || fd < 0 || fd >= POSIX_MAX_FDS)
        return (uint64_t)(-EBADF);
    fd_entry_t *entry = &current->fd_table->entries[fd];
    if (!entry->used) return (uint64_t)(-EBADF);

    if (entry->type == FD_MEMFD) {
        uint64_t size;
        if (linux_compat_memfd_size(fd, &size) < 0)
            return (uint64_t)(-EBADF);
        if (offset >= size) return 0;
        uint64_t available = size - offset;
        if (count > available) count = available;
        if (linux_compat_memfd_read_at(fd, offset, buffer, (size_t)count) < 0)
            return (uint64_t)(-EIO);
        return count;
    }

    if (entry->type != FD_FILE || !entry->node)
        return (uint64_t)(-ESPIPE);
    if (offset > UINT32_MAX) return 0;
    int result = vfs_read(entry->node, (uint32_t)offset, buffer,
                          (uint32_t)count);
    return result < 0 ? (uint64_t)(-EIO) : (uint64_t)result;
}

static int64_t linux_socket_io_write(int fd, const void *buffer,
                                     size_t count);
static int64_t linux_socket_io_read(int fd, void *buffer, size_t count);

/* Page-cache direct sendfile with 64 KiB PMM fallback and 256 KiB transfer cap per call. */
static int64_t linux_sendfile(int out_fd, int in_fd, uint64_t offset_ptr,
                              uint64_t count) {
    if (out_fd < 0 || out_fd >= POSIX_MAX_FDS ||
        in_fd < 0 || in_fd >= POSIX_MAX_FDS)
        return -EBADF;
    task_t *task = task_current();
    if (!task || !task->fd_table ||
        !task->fd_table->entries[in_fd].used ||
        !task->fd_table->entries[out_fd].used)
        return -EBADF;
    if (count == 0) return 0;

    fd_entry_t *input = &task->fd_table->entries[in_fd];
    fd_entry_t *output = &task->fd_table->entries[out_fd];
    uint64_t max_transfer = count > 262144ULL ? 262144ULL : count;
    int64_t total_sent = 0;

    if (input->type == FD_FILE && input->node &&
        input->node->type == VFS_NODE_FILE) {
        off_t user_off = 0;
        uint64_t cur_off = 0;
        if (offset_ptr) {
            user_off = *(off_t *)(uintptr_t)offset_ptr;
            if (user_off < 0) return -EINVAL;
            cur_off = (uint64_t)user_off;
        } else {
            cur_off = (uint64_t)input->offset;
        }
        while ((uint64_t)total_sent < max_transfer &&
               cur_off < input->node->size) {
            uint64_t pg_idx = cur_off / PAGE_SIZE;
            size_t in_page = (size_t)(cur_off % PAGE_SIZE);
            uint64_t avail_file = input->node->size - cur_off;
            size_t chunk = PAGE_SIZE - in_page;
            uint64_t rem = max_transfer - (uint64_t)total_sent;
            if ((uint64_t)chunk > avail_file) chunk = (size_t)avail_file;
            if ((uint64_t)chunk > rem) chunk = (size_t)rem;
            if (chunk == 0) break;

            int created = 0;
            uint64_t phys = linux_compat_shm_page(
                input->node, pg_idx, input->node->private_data, &created);
            if (!phys) {
                return total_sent > 0 ? total_sent : -ENOMEM;
            }
            const uint8_t *src = (const uint8_t *)(uintptr_t)phys + in_page;
            int64_t sent;
            if (output->type == FD_SOCKET)
                sent = linux_socket_io_write(out_fd, src, chunk);
            else if (output->type == FD_UNIX || output->type == FD_PIPE ||
                     output->type == FD_EVENT || output->type == FD_MEMFD ||
                     output->type == FD_INOTIFY)
                sent = linux_compat_write(out_fd, src, chunk);
            else {
                sent = write(out_fd, src, chunk);
                if (sent < 0) sent = -errno;
            }
            linux_compat_shm_unmap(input->node, pg_idx * PAGE_SIZE, PAGE_SIZE);
            if (sent <= 0) {
                return total_sent > 0 ? total_sent : sent;
            }
            total_sent += sent;
            cur_off += (uint64_t)sent;
            if ((size_t)sent < chunk) break;
        }
        if (total_sent > 0) {
            if (offset_ptr)
                *(off_t *)(uintptr_t)offset_ptr = (off_t)cur_off;
            else
                input->offset = (uint32_t)cur_off;
        }
        return total_sent;
    }

    const size_t buf_pages = 16U;
    const size_t buffer_size = buf_pages * PAGE_SIZE;
    uint64_t phys = pmm_alloc_blocks(buf_pages);
    if (!phys) return -ENOMEM;
    uint8_t *buffer = (uint8_t *)(uintptr_t)phys;
    size_t want = max_transfer > buffer_size ? buffer_size : (size_t)max_transfer;
    int64_t got;
    if (offset_ptr) {
        off_t offset = *(off_t *)(uintptr_t)offset_ptr;
        if (offset < 0) { pmm_free_blocks(phys, buf_pages); return -EINVAL; }
        got = (int64_t)linux_pread64(in_fd, buffer, want, (uint64_t)offset);
    } else if (input->type == FD_SOCKET) {
        got = linux_socket_io_read(in_fd, buffer, want);
    } else if (input->type == FD_UNIX || input->type == FD_PIPE ||
               input->type == FD_EVENT || input->type == FD_MEMFD ||
               input->type == FD_INOTIFY || input->type == FD_TIMER ||
               input->type == FD_SIGNALFD) {
        got = linux_compat_read(in_fd, buffer, want);
    } else {
        got = read(in_fd, buffer, want);
        if (got < 0) got = -errno;
    }
    if (got <= 0) {
        pmm_free_blocks(phys, buf_pages);
        return got;
    }

    int64_t sent;
    if (output->type == FD_SOCKET)
        sent = linux_socket_io_write(out_fd, buffer, (size_t)got);
    else if (output->type == FD_UNIX || output->type == FD_PIPE ||
             output->type == FD_EVENT || output->type == FD_MEMFD ||
             output->type == FD_INOTIFY)
        sent = linux_compat_write(out_fd, buffer, (size_t)got);
    else {
        sent = write(out_fd, buffer, (size_t)got);
        if (sent < 0) sent = -errno;
    }
    if (sent > 0 && offset_ptr)
        *(off_t *)(uintptr_t)offset_ptr += (off_t)sent;
    pmm_free_blocks(phys, buf_pages);
    return sent;
}

/* pwrite64：sqlite 的 xWrite 走的就是它（日志里 nr=18 标 unimplemented
 * 之后，History/UKM 数据库立刻 "disk I/O error"）。与 pread64 对称：memfd
 * 走兼容层，普通文件直接 vfs_write，偏移由参数给、不动 fd 的当前位置。 */
static uint64_t linux_pwrite64(int fd, const void *buffer, uint64_t count,
                               uint64_t offset) {
    if (!buffer && count) return (uint64_t)(-EFAULT);
    if (count > INT32_MAX) return (uint64_t)(-EINVAL);
    task_t *current = task_current();
    if (!current || !current->fd_table || fd < 0 || fd >= POSIX_MAX_FDS)
        return (uint64_t)(-EBADF);
    fd_entry_t *entry = &current->fd_table->entries[fd];
    if (!entry->used) return (uint64_t)(-EBADF);
    if (entry->type == FD_MEMFD) {
        /* memfd 的 pwrite：软件光栅/共享位图用它写共享内存。
         * 原来一律返回 -EIO，等于把共享内存写通道关死。 */
        int written = linux_compat_memfd_write_at(fd, offset, buffer,
                                                  (size_t)count);
        return written < 0 ? (uint64_t)(-(errno > 0 ? errno : EIO))
                           : (uint64_t)written;
    }
    if (entry->type != FD_FILE || !entry->node)
        return (uint64_t)(-ESPIPE);
    if (offset > UINT32_MAX || count > UINT32_MAX - offset)
        return (uint64_t)(-EFBIG);
    int result = vfs_write(entry->node, (uint32_t)offset, buffer,
                           (uint32_t)count);
    if (result < 0) return (uint64_t)(-EIO);
    return (uint64_t)result;
}

/* fallocate(fd, mode, offset, len)：sqlite/Chromium 用来预分配文件尾部。
 * 只支持"分配/保持大小"这一档；打洞（PUNCH_HOLE）按"读出来就是 0"处理，
 * 不真回收块。 */
static uint64_t linux_fallocate(int fd, int mode, uint64_t offset,
                                uint64_t length) {
    const int KEEP_SIZE = 0x01;
    const int PUNCH_HOLE = 0x02;
    task_t *current = task_current();
    if (!current || !current->fd_table || fd < 0 || fd >= POSIX_MAX_FDS ||
        !current->fd_table->entries[fd].used)
        return (uint64_t)(-EBADF);
    fd_entry_t *entry = &current->fd_table->entries[fd];
    if (length == 0) return (uint64_t)(-EINVAL);
    if (offset > UINT32_MAX || length > UINT32_MAX ||
        offset + length > UINT32_MAX)
        return (uint64_t)(-EFBIG);
    if (mode & PUNCH_HOLE) return 0;
    if (mode != 0 && mode != KEEP_SIZE) return (uint64_t)(-EOPNOTSUPP);
    if (entry->type == FD_MEMFD) {
        uint64_t size = 0;
        if (linux_compat_memfd_size(fd, &size) < 0)
            return (uint64_t)(-EBADF);
        if (!(mode & KEEP_SIZE) && offset + length > size)
            return linux_compat_memfd_truncate(fd, offset + length) < 0
                ? (uint64_t)(-EIO) : 0;
        return 0;
    }
    if (entry->type != FD_FILE || !entry->node)
        return (uint64_t)(-ESPIPE);
    if (mode & KEEP_SIZE) return 0;
    if (offset + length > entry->node->size &&
        vfs_truncate(entry->node, (uint32_t)(offset + length)) < 0)
        return (uint64_t)(-EIO);
    return 0;
}

static fd_entry_t *linux_udp_entry(int fd) {
    task_t *task = task_current();
    if (!task || !task->fd_table || fd < 0 || fd >= POSIX_MAX_FDS) return NULL;
    fd_entry_t *entry = &task->fd_table->entries[fd];
    return entry->used && entry->type == FD_UDP ? entry : NULL;
}

static int linux_udp_address(const void *address, uint64_t length,
                             uint32_t *ip, uint16_t *port) {
    if (!address || length < 8) return -EINVAL;
    const uint8_t *bytes = address;
    if (bytes[0] != 2 || bytes[1] != 0) return -EAFNOSUPPORT;
    *port = ((uint16_t)bytes[2] << 8) | bytes[3];
    *ip = ((uint32_t)bytes[4] << 24) | ((uint32_t)bytes[5] << 16) |
          ((uint32_t)bytes[6] << 8) | bytes[7];
    return 0;
}

static void linux_udp_export(void *address, uint32_t *length,
                             uint32_t ip, uint16_t port) {
    if (!address || !length) return;
    uint8_t bytes[16] = {2, 0, (uint8_t)(port >> 8), (uint8_t)port,
        (uint8_t)(ip >> 24), (uint8_t)(ip >> 16), (uint8_t)(ip >> 8),
        (uint8_t)ip};
    uint32_t count = *length < sizeof(bytes) ? *length : sizeof(bytes);
    memcpy(address, bytes, count);
    *length = sizeof(bytes);
}

static void linux_ipv4_be_export(void *address, uint32_t *length,
                                 uint32_t ip_be32, uint16_t port_host) {
    if (!address || !length) return;
    uint8_t bytes[16] = {2, 0, (uint8_t)(port_host >> 8), (uint8_t)port_host};
    memcpy(bytes + 4, &ip_be32, sizeof(ip_be32));
    uint32_t count = *length < sizeof(bytes) ? *length : sizeof(bytes);
    memcpy(address, bytes, count);
    *length = sizeof(bytes);
}

static uint64_t linux_udp_io(int fd, void *data, uint64_t count, int flags,
                             void *address, uint64_t address_arg,
                             int send_operation) {
    fd_entry_t *entry = linux_udp_entry(fd);
    if (!entry) return (uint64_t)-EBADF;
    if (!data && count) return (uint64_t)-EFAULT;
    uint32_t ip = 0;
    uint16_t port = 0;
    if (send_operation) {
        if (address) {
            int error = linux_udp_address(address, address_arg, &ip, &port);
            if (error) return (uint64_t)(int64_t)error;
        }
        return (uint64_t)(int64_t)net_udp_send((int)entry->compat_id, ip,
                                                port, data, (size_t)count);
    }
    for (;;) {
        net_pump();
        int received = net_udp_recv((int)entry->compat_id, data,
                                    (size_t)count, &ip, &port, flags & 2);
        if (received != -EAGAIN) {
            if (received >= 0 && address && address_arg)
                linux_udp_export(address, (uint32_t *)(uintptr_t)address_arg,
                                 ip, port);
            return (uint64_t)(int64_t)received;
        }
        if ((entry->flags & O_NONBLOCK) || (flags & 0x40))
            return (uint64_t)-EAGAIN;
        task_yield();
    }
}

static uint64_t linux_message_io(int fd, linux_x86_msghdr_t *message,
                                 int flags, int send_operation) {
    if (!message || (!message->vectors && message->vector_count))
        return (uint64_t)(-EFAULT);
    if (message->vector_count > 1024) return (uint64_t)(-EINVAL);
    if (linux_compat_netlink_is(fd)) {
        size_t capacity = 0;
        for (uint64_t i = 0; i < message->vector_count; i++) {
            if (message->vectors[i].length > 65536 - capacity)
                return (uint64_t)(-EMSGSIZE);
            capacity += (size_t)message->vectors[i].length;
        }
        uint8_t *buffer = kmalloc(capacity ? capacity : 1);
        if (!buffer) return (uint64_t)(-ENOMEM);
        size_t offset = 0;
        if (send_operation) {
            for (uint64_t i = 0; i < message->vector_count; i++) {
                size_t n = (size_t)message->vectors[i].length;
                if (!message->vectors[i].base && n) {
                    kfree(buffer);
                    return (uint64_t)(-EFAULT);
                }
                memcpy(buffer + offset, message->vectors[i].base, n);
                offset += n;
            }
        }
        uint32_t name_length = (uint32_t)message->name_length;
        long result = send_operation ?
            linux_compat_netlink_sendto(fd, buffer, capacity, flags,
                message->name, (size_t)message->name_length) :
            linux_compat_netlink_recvfrom(fd, buffer, capacity, flags,
                message->name, &name_length);
        if (!send_operation && result >= 0) {
            offset = 0;
            for (uint64_t i = 0; i < message->vector_count &&
                                  offset < (size_t)result; i++) {
                size_t n = (size_t)message->vectors[i].length;
                if (!message->vectors[i].base && n) break;
                if (n > (size_t)result - offset)
                    n = (size_t)result - offset;
                memcpy(message->vectors[i].base, buffer + offset, n);
                offset += n;
            }
            message->name_length = name_length;
            message->control_length = 0;
            message->flags = 0;
        }
        kfree(buffer);
        return (uint64_t)(int64_t)result;
    }
    if (linux_udp_entry(fd)) {
        size_t capacity = 0;
        for (uint64_t i = 0; i < message->vector_count; i++) {
            if (message->vectors[i].length > 65536 - capacity)
                return (uint64_t)-EMSGSIZE;
            capacity += (size_t)message->vectors[i].length;
        }
        uint8_t *buffer = kmalloc(capacity ? capacity : 1);
        if (!buffer) return (uint64_t)-ENOMEM;
        size_t offset = 0;
        if (send_operation) {
            for (uint64_t i = 0; i < message->vector_count; i++) {
                size_t n = (size_t)message->vectors[i].length;
                memcpy(buffer + offset, message->vectors[i].base, n);
                offset += n;
            }
        }
        uint64_t result = linux_udp_io(fd, buffer, capacity, flags,
            message->name, send_operation ? message->name_length :
            (uint64_t)(uintptr_t)&message->name_length, send_operation);
        if (!send_operation && (int64_t)result >= 0) {
            offset = 0;
            for (uint64_t i = 0; i < message->vector_count && offset < result; i++) {
                size_t n = (size_t)message->vectors[i].length;
                if (n > result - offset) n = (size_t)result - offset;
                memcpy(message->vectors[i].base, buffer + offset, n);
                offset += n;
            }
            message->control_length = 0;
            message->flags = 0;
        }
        kfree(buffer);
        return result;
    }
    int rights[64];
    uint64_t control_capacity = message->control_length;
    task_t *current = task_current();
    int unix_fd = current && current->fd_table && fd >= 0 &&
        fd < POSIX_MAX_FDS && current->fd_table->entries[fd].used &&
        current->fd_table->entries[fd].type == FD_UNIX;
    if (send_operation && message->control && message->control_length) {
        if (message->control_length < sizeof(linux_x86_cmsghdr_t))
            return (uint64_t)(-EINVAL);
        /* 按 CMSG_NXTHDR 的规则**遍历所有** control message，而不是只看
         * 第一条。Linux 对不认识的 cmsg 类型是**静默忽略**（只有 SCM_RIGHTS
         * 会被内核处理），原来这里一律返回 EOPNOTSUPP，于是 Chromium 给
         * zygote 发消息时（control 里不止 SCM_RIGHTS，还带着
         * SCM_CREDENTIALS 之类）直接失败 —— 父进程随即判定 "Cannot
         * communicate with zygote"。 */
        uint8_t *cursor = (uint8_t *)message->control;
        uint8_t *control_end = cursor + message->control_length;
        while (cursor + sizeof(linux_x86_cmsghdr_t) <= control_end) {
            linux_x86_cmsghdr_t *header = (linux_x86_cmsghdr_t *)cursor;
            if (header->length < sizeof(*header))
                return (uint64_t)(-EINVAL);
            if (cursor + header->length > control_end) break;
            if (header->level == 1 /* SOL_SOCKET */ &&
                header->type == 1  /* SCM_RIGHTS */) {
                if ((header->length - sizeof(*header)) % sizeof(int))
                    return (uint64_t)(-EINVAL);
                size_t count =
                    (size_t)((header->length - sizeof(*header)) / sizeof(int));
                if (!count || count > 64) return (uint64_t)(-EINVAL);
                memcpy(rights, cursor + sizeof(*header), count * sizeof(int));
                if (linux_compat_unix_send_rights(fd, rights, count) < 0)
                    return (uint64_t)(-(errno > 0 ? errno : EINVAL));
            } else {
                /* 其它 cmsg（SCM_CREDENTIALS 等）：Linux 忽略，我们也忽略。 */
            }
            uint64_t advance = (header->length + sizeof(uint64_t) - 1) &
                               ~(uint64_t)(sizeof(uint64_t) - 1);
            if (!advance) break;
            cursor += advance;
        }
    } else if (send_operation && message->control_length) {
        return (uint64_t)(-EFAULT);
    }
    if (send_operation && message->name && message->name_length) {
        int64_t connected = linux_native_call(
            HBOS_SYS_CONNECT, (uint64_t)fd,
            (uint64_t)(uintptr_t)message->name, message->name_length,
            0, 0, 0);
        if (connected < 0 && connected != -EISCONN)
            return (uint64_t)connected;
    }
    if (!send_operation) {
        message->flags = 0;
        message->name_length = 0;
    }

    int64_t total = 0;
    for (uint64_t i = 0; i < message->vector_count; i++) {
        linux_x86_iovec_t *vector = &message->vectors[i];
        if (!vector->base && vector->length)
            return total ? (uint64_t)total : (uint64_t)(-EFAULT);
        int vector_flags = flags;
        if (!send_operation && total) vector_flags |= 0x40; /* MSG_DONTWAIT */
        int64_t result = linux_native_call(
            send_operation ? HBOS_SYS_SEND : HBOS_SYS_RECV,
            (uint64_t)fd, (uint64_t)(uintptr_t)vector->base,
            vector->length, (uint64_t)vector_flags, 0, 0);
        if (result < 0) {
            if (!send_operation && total && result == -EAGAIN) break;
            return total ? (uint64_t)total : (uint64_t)result;
        }
        total += result;
        if ((uint64_t)result < vector->length) break;
    }
    if (!send_operation && unix_fd) {
        size_t received = 0;
        int truncated = 0;
        int *output_fds = NULL;
        size_t fd_capacity = 0;
        if (message->control &&
            control_capacity >= sizeof(linux_x86_cmsghdr_t)) {
            output_fds = (int *)((uint8_t *)message->control +
                                 sizeof(linux_x86_cmsghdr_t));
            fd_capacity =
                (size_t)((control_capacity -
                          sizeof(linux_x86_cmsghdr_t)) / sizeof(int));
            if (fd_capacity > 64) fd_capacity = 64;
        }
        if (linux_compat_unix_recv_rights(
                fd, output_fds, fd_capacity, &received, &truncated) < 0)
            return total ? (uint64_t)total
                         : (uint64_t)(-(errno > 0 ? errno : EINVAL));
        if (received && message->control) {
            linux_x86_cmsghdr_t *header =
                (linux_x86_cmsghdr_t *)message->control;
            header->length = sizeof(*header) + received * sizeof(int);
            header->level = 1;
            header->type = 1;
            message->control_length =
                (header->length + 7) & ~(uint64_t)7;
            if (message->control_length > control_capacity)
                message->control_length = control_capacity;
        } else {
            message->control_length = 0;
        }
        if (truncated) message->flags |= 0x08; /* MSG_CTRUNC */
    } else if (!send_operation) {
        message->control_length = 0;
    }
    return (uint64_t)total;
}

static uint64_t linux_getdents64(int fd, void *buffer, uint64_t count) {
    if (!buffer) return (uint64_t)(-EFAULT);
    task_t *current = task_current();
    if (!current || !current->fd_table || fd < 0 || fd >= POSIX_MAX_FDS ||
        !current->fd_table->entries[fd].used)
        return (uint64_t)(-EBADF);
    fd_entry_t *entry = &current->fd_table->entries[fd];
    if (!entry->node || entry->node->type != VFS_NODE_DIR)
        return (uint64_t)(-ENOTDIR);
    if (!entry->path[0]) return 0;

    char dir_buf[VFS_MAX_NAME];
    const char *dir_path = entry->path;
    if (vfs_resolve_symlinks(entry->path, dir_buf, sizeof(dir_buf)) == 0)
        dir_path = dir_buf;

    uint64_t written = 0;
    int is_virtual_dir =
        strcmp(dir_path, "/") == 0 ||
        strcmp(dir_path, "/dev") == 0 ||
        strcmp(dir_path, "/proc") == 0 ||
        strcmp(dir_path, "/sys") == 0 ||
        strncmp(dir_path, "/dev/", 5) == 0 ||
        strncmp(dir_path, "/proc/", 6) == 0 ||
        strncmp(dir_path, "/sys/", 5) == 0;
    vfs_fs_lock();
    if (is_virtual_dir) {
        for (;;) {
            char name[VFS_MAX_NAME];
            uint32_t type;
            if (vfs_readdir_at(dir_path, entry->offset, name, &type) < 0)
                break;
            size_t name_length = strlen(name) + 1;
            uint64_t record_length = (19 + name_length + 7) & ~(uint64_t)7;
            if (written + record_length > count) break;
            uint8_t *record = (uint8_t *)buffer + written;
            memset(record, 0, (size_t)record_length);
            *(uint64_t *)(record + 0) = entry->offset + 1;
            *(int64_t *)(record + 8) = (int64_t)(entry->offset + 1);
            *(uint16_t *)(record + 16) = (uint16_t)record_length;
            record[18] = type == VFS_NODE_DIR ? DT_DIR :
                         (type == VFS_NODE_SYMLINK ? DT_LNK :
                          (type == VFS_NODE_CHARDEV ? 2 : DT_REG));
            memcpy(record + 19, name, name_length);
            entry->offset++;
            written += record_length;
        }
        vfs_fs_unlock();
        return written;
    }

    /*
     * 顺序游标读取，避免 O(n²)。
     *
     * 原实现每轮调用 vfs_readdir_at(entry->path, entry->offset)，而该函数
     * 内部为取第 offset 项要从 0 重扫到 offset（每次还各自 opendir/closedir）。
     * 列一个 n 项目录就是 O(n²) 次底层 readdir。改为只 opendir 一次、用
     * vfs_readdir 顺序推进：整体 O(n)。
     *
     * 同时必须用 vfs_fs_lock() 包住整段 opendir..closedir：fs_readdir_skip /
     * vfs_tmpfs_readdir_pos / vfs_root_readdir_pos 是全局单游标，若不持锁保护，
     * 并发线程（如 Java ForkJoinPool 扫描 mods/）会互相重置游标导致丢文件。
     */
    if (vfs_opendir(dir_path) < 0) {
        vfs_fs_unlock();
        return 0;
    }
    for (uint32_t skip = 0; skip < entry->offset; skip++) {
        char scratch[VFS_MAX_NAME];
        uint32_t scratch_type;
        if (vfs_readdir(dir_path, scratch, &scratch_type) < 0) {
            vfs_closedir(dir_path);
            vfs_fs_unlock();
            return written;
        }
    }
    for (;;) {
        char name[VFS_MAX_NAME];
        uint32_t type;
        if (vfs_readdir(dir_path, name, &type) < 0)
            break;
        size_t name_length = strlen(name) + 1;
        uint64_t record_length = (19 + name_length + 7) & ~(uint64_t)7;
        if (written + record_length > count) break;
        uint8_t *record = (uint8_t *)buffer + written;
        memset(record, 0, (size_t)record_length);
        *(uint64_t *)(record + 0) = entry->offset + 1;
        *(int64_t *)(record + 8) = (int64_t)(entry->offset + 1);
        *(uint16_t *)(record + 16) = (uint16_t)record_length;
        record[18] = type == VFS_NODE_DIR ? DT_DIR :
                     (type == VFS_NODE_SYMLINK ? DT_LNK :
                      (type == VFS_NODE_CHARDEV ? 2 : DT_REG));
        memcpy(record + 19, name, name_length);
        entry->offset++;
        written += record_length;
    }
    vfs_closedir(dir_path);   /* 与上面的 vfs_opendir 配对 */
    vfs_fs_unlock();
    return written;
}

/* ── 未实现 Linux 系统调用的串口跟踪（C3 起步工具）─────────────────
 *
 * 大型程序（Chromium / glib / NSS）不能靠猜补 syscall：先让内核把它调用了
 * 什么号、带什么参数打到串口，再按"出现顺序 → 致命性"逐个补。每个号最多
 * 打 4 次，避免 poll 循环把串口刷爆；同号后续调用静默（仍返回 -ENOSYS）。
 * 需要完整轨迹时把 HBOS_TRACE_ALL_LINUX_SYSCALLS 打开（音量很大）。 */
#define HBOS_TRACE_ALL_LINUX_SYSCALLS 0

static void trace_put_udec(uint64_t value) {
    char digits[24];
    int n = 0;
    do {
        digits[n++] = (char)('0' + (int)(value % 10));
        value /= 10;
    } while (value);
    while (n--) console_putchar(digits[n]);
}

static void trace_put_hex(uint64_t value) {
    static const char hex[] = "0123456789abcdef";
    char digits[16];
    int n = 0;
    do {
        digits[n++] = hex[value & 0xf];
        value >>= 4;
    } while (value);
    console_puts("0x");
    while (n--) console_putchar(digits[n]);
}

static void trace_buffer_udec(char *buffer, uint32_t *length, uint64_t value) {
    char digits[24];
    uint32_t count = 0;
    do {
        digits[count++] = (char)('0' + (int)(value % 10));
        value /= 10;
    } while (value);
    while (count) buffer[(*length)++] = digits[--count];
}

static void trace_buffer_hex(char *buffer, uint32_t *length, uint64_t value) {
    static const char hex[] = "0123456789abcdef";
    char digits[16];
    uint32_t count = 0;
    do {
        digits[count++] = hex[value & 0xf];
        value >>= 4;
    } while (value);
    buffer[(*length)++] = '0';
    buffer[(*length)++] = 'x';
    while (count) buffer[(*length)++] = digits[--count];
}

/* 静默 exit(0) 时只有"谁调用的"能定位。Linux syscall 返回帧的栈布局
 * （见 src/core/interrupt_asm.asm linux_syscall_entry）在 a0..a5 之后还
 * 依次保存 rcx/r11/rbx/rbp/r12..r15/rip/cs/rflags/rsp/ss，所以能从这里
 * 取回用户态 rip/rbp 并走一遍 RBP 链。Chromium 的 x86_64 版本带帧指针，
 * 链基本完整；链断掉时退化为扫描用户栈上的代码地址。 */
static void linux_user_backtrace(hbos_syscall_frame_t *frame,
                                 const char *tag) {
    const uint64_t *slots = (const uint64_t *)frame;
    uint64_t rip = slots[15];
    uint64_t rbp = slots[10];
    uint64_t rsp = slots[18];

    console_puts("  [");
    console_puts(tag);
    console_puts("-BT] rip=");
    trace_put_hex(rip);
    console_putchar('\n');

    int depth = 0;
    uint64_t cursor = rbp;
    while (depth < 24 && linux_user_range_mapped(cursor, 16)) {
        uint64_t next = *(volatile uint64_t *)(uintptr_t)cursor;
        uint64_t ret = *(volatile uint64_t *)(uintptr_t)(cursor + 8);
        if (!ret) break;
        console_puts("  [");
        console_puts(tag);
        console_puts("-BT] bt[");
        trace_put_udec((uint64_t)depth);
        console_puts("]=");
        trace_put_hex(ret);
        console_putchar('\n');
        depth++;
        if (next <= cursor) break;
        cursor = next;
    }
    if (depth >= 2) return;

    /* 帧指针缺失时的兜底：用户栈上落在 PIE 代码段的值当返回地址看。
     * Chromium 主程序映射在 0x1100000000 起的地址空洞里。 */
    uint64_t sp = rsp & ~7ULL;
    int shown = 0;
    for (int i = 0; i < 192 && shown < 16; i++, sp += 8) {
        if (!linux_user_range_mapped(sp, 8)) break;
        uint64_t value = *(volatile uint64_t *)(uintptr_t)sp;
        if (value < 0x1100000000ULL || value >= 0x1200000000ULL) continue;
        console_puts("  [");
        console_puts(tag);
        console_puts("-SCAN] sp+");
        trace_put_udec((uint64_t)i * 8);
        console_puts("=");
        trace_put_hex(value);
        console_putchar('\n');
        shown++;
    }
}

static void linux_trace_unimplemented(uint64_t number,
                                      const hbos_syscall_frame_t *frame) {
    static uint16_t seen[512];
    if (number < sizeof(seen) / sizeof(seen[0])) {
        if (seen[number] >= 4) return;
        seen[number]++;
    }
    char line[256];
    uint32_t length = 0;
    const uint64_t *slots = (const uint64_t *)frame;
    memcpy(line + length, "[LINUX_SYSCALL] unimplemented pid=", 34);
    length += 34;
    trace_buffer_udec(line, &length, task_get_process_id());
    memcpy(line + length, " tid=", 5); length += 5;
    trace_buffer_udec(line, &length, task_get_id());
    memcpy(line + length, " cpu=", 5); length += 5;
    trace_buffer_udec(line, &length, (uint64_t)(uint32_t)smp_cpu_index());
    memcpy(line + length, " nr=", 4); length += 4;
    trace_buffer_udec(line, &length, number);
    memcpy(line + length, " rip=", 5); length += 5;
    trace_buffer_hex(line, &length, slots[15]);
    memcpy(line + length, " a0=", 4); length += 4;
    trace_buffer_hex(line, &length, frame->a0);
    memcpy(line + length, " a1=", 4); length += 4;
    trace_buffer_hex(line, &length, frame->a1);
    memcpy(line + length, " a2=", 4); length += 4;
    trace_buffer_hex(line, &length, frame->a2);
    memcpy(line + length, " a3=", 4); length += 4;
    trace_buffer_hex(line, &length, frame->a3);
    line[length++] = '\n';
    console_write(line, length);
}

/* 文件映射失败的诊断输出。Chromium 的 MemoryMappedFile 只报
 * "Invalid file descriptor to ICU data received."，具体是 mmap 的哪一步
 * 失败看不出来；把参数原样打出来，一眼能对上是 fd 无效、文件类型不对、
 * offset 越界，还是分配物理页失败。 */
static void mmap_log_failure(int fd, size_t length, int prot, int flags,
                             uint64_t offset, uint64_t file_size, int error) {
    console_puts("[MMAP] fail err=");
    trace_put_udec((uint64_t)(-(int64_t)error));
    console_puts(" fd=");
    trace_put_udec((uint64_t)(unsigned)fd);
    console_puts(" len=");
    trace_put_udec(length);
    console_puts(" prot=");
    trace_put_udec((uint64_t)(unsigned)prot);
    console_puts(" flags=");
    trace_put_hex((uint64_t)(unsigned)flags);
    console_puts(" off=");
    trace_put_udec(offset);
    console_puts(" size=");
    trace_put_udec(file_size);
    console_putchar('\n');
}

typedef struct {
    int64_t  f_type;
    int64_t  f_bsize;    int64_t  f_blocks;
    int64_t  f_bfree;
    int64_t  f_bavail;
    int64_t  f_files;
    int64_t  f_ffree;
    int32_t  f_fsid[2];
    int64_t  f_namelen;
    int64_t  f_frsize;
    int64_t  f_flags;
    int64_t  f_spare[4];
} linux_x86_statfs_t;

/* Linux fcntl 语义适配（见下方 case 72 的说明）。
 * 与 HBOS 原生 fcntl 的编号不同，必须单独实现：
 *   0=F_DUPFD 1=F_GETFD 2=F_SETFD 3=F_GETFL 4=F_SETFL 1030=F_DUPFD_CLOEXEC */
static uint64_t linux_fcntl(int fd, int cmd, long argument) {
    task_t *cur = task_current();
    if (!cur || !cur->fd_table || fd < 0 || fd >= POSIX_MAX_FDS)
        return (uint64_t)(-EBADF);
    if (!cur->fd_table->entries[fd].used) {
        /* 进程初始 fd 0/1/2 在未显式重定向前直接落到内核 console，
         * Linux/Node.js (node::PlatformInit) 会在启动时对 0/1/2 调
         * fcntl(fd, F_GETFL) 并断言返回值 != -1。按 /dev/console 的
         * O_RDWR 状态返回，防止 Node.js / Electron 断言崩溃。 */
        if (fd >= 0 && fd <= 2) {
            if (cmd == 1) return 0;              /* F_GETFD */
            if (cmd == 2) return 0;              /* F_SETFD */
            if (cmd == 3) return 2;              /* F_GETFL -> O_RDWR */
            if (cmd == 4) return 0;              /* F_SETFL */
        }
        return (uint64_t)(-EBADF);
    }
    fd_entry_t *entry = &cur->fd_table->entries[fd];
    switch (cmd) {
        case 0:                                       /* F_DUPFD */
        case 1030: {                                  /* F_DUPFD_CLOEXEC */
            int lowest = argument > 0 ? (int)argument : 0;
            if (lowest < 3) lowest = 3;
            for (int i = lowest; i < POSIX_MAX_FDS; i++) {
                if (!__atomic_test_and_set(&cur->fd_table->entries[i].used, __ATOMIC_ACQUIRE)) {
                    cur->fd_table->entries[i] = *entry;
                    /* F_DUPFD 复制的是"文件描述符"，不是"打开标志"：
                     * Linux 上 F_DUPFD 的新 fd **不带** FD_CLOEXEC，只有
                     * F_DUPFD_CLOEXEC 才带（两者实测都确认过）。这里原来
                     * 无条件保留源条目的 O_CLOEXEC，等于把 F_DUPFD 变成了
                     * F_DUPFD_CLOEXEC —— exec 之后那条 fd 就消失了。 */
                    if (cmd == 1030)
                        cur->fd_table->entries[i].flags |= O_CLOEXEC;
                    else
                        cur->fd_table->entries[i].flags &= ~O_CLOEXEC;
                    linux_compat_retain(i);
                    linux_fdid_record(i, "fdup");
                    return (uint64_t)i;
                }
            }
            /* 请求的下限超出本进程 fd 表容量时的回退。
             * Linux 里 arg 只是"希望不小于这个号"，Chromium 子进程启动时
             * 会 F_DUPFD_CLOEXEC(fd, 512)，而 HBOS 的 POSIX_MAX_FDS 远小于
             * 512 —— 原来直接 -EMFILE，它就把 IPC 通道判为建立失败、
             * 放弃整个子进程（GPU process launch failed: error_code=1002）。
             * 返回一个可用 fd 比返回错误安全得多：调用方要的是"一条可用的
             * 通道"，具体号码它并不关心。 */
            for (int i = 3; i < lowest && i < POSIX_MAX_FDS; i++) {
                if (!__atomic_test_and_set(&cur->fd_table->entries[i].used, __ATOMIC_ACQUIRE)) {
                    cur->fd_table->entries[i] = *entry;
                    /* 同上面的解释：F_DUPFD 不带 FD_CLOEXEC，
                     * 只有 F_DUPFD_CLOEXEC 才带。 */
                    if (cmd == 1030)
                        cur->fd_table->entries[i].flags |= O_CLOEXEC;
                    else
                        cur->fd_table->entries[i].flags &= ~O_CLOEXEC;
                    linux_compat_retain(i);
                    linux_fdid_record(i, "fdup");
                    return (uint64_t)i;
                }
            }
            return (uint64_t)(-EMFILE);
        }
        case 1:                                       /* F_GETFD */
            return (uint64_t)(unsigned)fd_getfd_flags(entry->flags);
        case 2:                                       /* F_SETFD */
            /* 只改 FD_CLOEXEC。以前这里是 `return 0;`（"未跟踪"），于是
             * Chromium 给共享内存 fd 清 CLOEXEC 的 fcntl 变成空操作，
             * exec 时按 entry->flags 里的 O_CLOEXEC 把它们全关了 ——
             * 而父进程是按号码把 fd 写进子进程命令行的。 */
            entry->flags = fd_setfd_apply(entry->flags, (int)argument);
            return 0;
        case 3:                                       /* F_GETFL */
            /* Linux 的 F_GETFL 只返回**状态位**：访问模式 + O_APPEND /
             * O_NONBLOCK 之类；O_CREAT / O_EXCL / O_TRUNC 这些"创建期"
             * 标志不返回。我们内部 entry->flags 记的是 open 时的原始
             * flags，直接透出去会让调用方看到 Linux 上看不到的位。
             *
             * Chromium 的 base::File::Open 打开后会
             * fcntl(fd, F_GETFL) 并把低 2 位（O_ACCMODE）跟它请求的
             * 访问模式比对，不一致就判定打开失败并 CHECK 崩溃。
             * 这里把 (fd, 返回值) 记进环形缓冲，崩溃时能直接看到
             * "哪个 fd 返回了什么模式"。 */
            {
                int fl = fd_getfl_flags(entry->flags);
                linux_getfl_trace_record(fd, fl, -1);
                return (uint64_t)(unsigned)fl;
            }
        case 4:                                       /* F_SETFL */
            /* 只改可改的状态位，访问模式保持不变。 */
            entry->flags = fd_setfl_apply(entry->flags, (int)argument);
            return 0;
        /* 记录锁：sqlite（Chromium 的 History/UKM/Cookies 全是 sqlite）在
         * xLock 里必须拿到 F_SETLK 的成功返回，否则 unixError 把 EINVAL
         * 折成 SQLITE_IOERR，日志里就是 "disk I/O error"，紧接着
         * HistoryService::Init 失败 → TerminateCurrentProcessImmediately(0)
         * （单进程模式"静默 exit(0)"的真凶）。HBOS 目前没有跨进程文件锁
         * 语义，先按"总能拿到锁"处理；F_GETLK 报告无人持锁。 */
        case 5:                                       /* F_GETLK */
        case 36: {                                    /* F_OFD_GETLK */
            /* struct flock: short type/whence; off_t start/len; pid_t pid */
            uint32_t *lock = (uint32_t *)argument;
            if (!lock ||
                !linux_user_range_writable((uint64_t)(uintptr_t)lock, 32))
                return (uint64_t)(-EFAULT);
            *(uint16_t *)lock = 2;                    /* F_UNLCK */
            return 0;
        }
        case 6:                                       /* F_SETLK */
        case 7:                                       /* F_SETLKW */
        case 37:                                      /* F_OFD_SETLK */
        case 38:                                      /* F_OFD_SETLKW */
            if (!argument ||
                !linux_user_range_mapped((uint64_t)(uintptr_t)argument, 32))
                return (uint64_t)(-EFAULT);
            return 0;
        /* 管道容量查询/设置（fcntl cmd 1032/1033）。
         * Chromium 的 IPC 通道建好后会 F_GETPIPE_SZ 来决定读缓冲大小，
         * 原来落到 default 返回 EINVAL，它就把这条通道判为不可用 ——
         * 表现为 GPU 子进程 exec 成功后立刻被判 "launch failed"，
         * 日志里只有一行 [FDERR] nr=72 cmd=1033 ret=-22，极难联想。
         * HBOS 的管道没有容量概念，报一个固定值并接受设置请求即可。 */
        /* fcntl 的 Linux 专用命令（基址 F_LINUX_SPECIFIC_BASE=1024）：
         *   1031 F_SETPIPE_SZ   1032 F_GETPIPE_SZ
         *   1033 F_ADD_SEALS    1034 F_GET_SEALS
         * 之前把 1033 当成 pipe size 返回了 65536 —— 它其实是 memfd 的
         * F_ADD_SEALS，约定成功后返回 0。Chromium 建共享内存时用
         * `fcntl(fd, F_ADD_SEALS, ...) != 0` 判成败，拿到 65536 就判定
         * 失败，于是 SharedMemory / 截图回读这条链路直接不可用。 */
        case 8:                                       /* F_SETOWN */
        case 10:                                      /* F_SETSIG */
            return 0;
        case 9:                                       /* F_GETOWN */
            return (uint64_t)task_get_process_id();
        case 11:                                      /* F_GETSIG */
            return 0;
        case 1031:                                    /* F_SETPIPE_SZ */
            return argument > 0 ? (uint64_t)argument : 65536;
        case 1032:                                    /* F_GETPIPE_SZ */
            return 65536;
        case 1033:                                    /* F_ADD_SEALS */
            return 0;
        case 1034:                                    /* F_GET_SEALS */
            return 0;
        default:
            return (uint64_t)(-EINVAL);
    }
}

/* statx(dirfd, path, flags, mask, buf)。不需要真的支持 mask 过滤：内核
 * 惯例是"能填的都填，stx_mask 报告实际填了哪些"，调用方按 mask 取值。 */
static uint64_t linux_statx_impl(int dirfd, const char *path, int flags,
                            linux_x86_statx_t *output) {
    if (!output) return (uint64_t)(-EFAULT);
    if (flags & ~(0x100u | 0x200u | 0x400u | 0x800u | 0x1000u))
        return (uint64_t)(-EINVAL);         /* AT_SYMLINK_NOFOLLOW/EMPTY_PATH/… */

    char resolved[VFS_MAX_NAME];
    if (!path || !path[0]) {
        /* AT_EMPTY_PATH：对 dirfd 本身做 fstat */
        if (!(flags & 0x1000u)) return (uint64_t)(-ENOENT);
        linux_x86_stat_t st;
        uint64_t rc = linux_fstat_fd(dirfd, &st);
        if (rc) return rc;
        memset(output, 0, sizeof(*output));
        output->stx_mask = HBOS_STATX_BASIC_STATS;
        output->stx_blksize = (uint32_t)st.st_blksize;
        output->stx_nlink = (uint32_t)st.st_nlink;
        output->stx_uid = st.st_uid;
        output->stx_gid = st.st_gid;
        output->stx_mode = (uint16_t)st.st_mode;
        output->stx_ino = st.st_ino;
        output->stx_size = (uint64_t)st.st_size;
        output->stx_blocks = (uint64_t)st.st_blocks;
        output->stx_atime.tv_sec = st.st_atime;
        output->stx_mtime.tv_sec = st.st_mtime;
        output->stx_ctime.tv_sec = st.st_ctime;
        output->stx_dev_major = 8;
        return 0;
    }
    int resolved_rc = linux_resolve_at_path(dirfd, path, resolved);
    if (resolved_rc < 0) return (uint64_t)(int64_t)resolved_rc;

    linux_x86_stat_t st;
    uint64_t rc = (flags & 0x100u) ? linux_lstat_path(resolved, &st)
                                   : linux_stat_path(resolved, &st);
    if (rc) return rc;
    memset(output, 0, sizeof(*output));
    output->stx_mask = HBOS_STATX_BASIC_STATS;
    output->stx_blksize = (uint32_t)st.st_blksize;
    output->stx_nlink = (uint32_t)st.st_nlink;
    output->stx_uid = st.st_uid;
    output->stx_gid = st.st_gid;
    output->stx_mode = (uint16_t)st.st_mode;
    output->stx_ino = st.st_ino;
    output->stx_size = (uint64_t)st.st_size;
    output->stx_blocks = (uint64_t)st.st_blocks;
    output->stx_atime.tv_sec = st.st_atime;
    output->stx_mtime.tv_sec = st.st_mtime;
    output->stx_ctime.tv_sec = st.st_ctime;
    output->stx_dev_major = 8;
    output->stx_dev_minor = (uint32_t)(st.st_dev & 0xff);
    output->stx_rdev_major = (uint32_t)((st.st_rdev >> 8) & 0xfffU);
    output->stx_rdev_minor = (uint32_t)(st.st_rdev & 0xffU);
    return 0;
}

/* ── write(2)/read(2) 打在 socket fd 上 ─────────────────────────
 *
 * 为什么要有这条分支：AF_INET socket 的 fd 条目里 node 指向
 * net_tcp_conn_t（不是 vfs_node_t），落到 posix write()/read() 会执行
 * vfs_write(node->ops) —— node->ops 是垃圾指针。轻则把 ENOSPC/EFAULT 之类
 * 无关 errno 甩给调用方，重则内核取指跑飞。
 *
 * 为什么一定是 EPIPE / ECONNRESET：Chromium 的 socket 写失败处理只接受
 * 这两个 errno（ZeroStateSuggestionsPageData 的超时分支对其它 errno 直接
 * `__builtin_trap()` → ud2）。Linux 语义：对端已关闭时 write() → EPIPE，
 * read() 在连接被重置时 → ECONNRESET。照抄即可，不需要新状态机。
 *
 * 不变量：只读 fd 条目与连接状态，不改任何字段；失败返回负 errno。 */
static int64_t linux_socket_io_write(int fd, const void *buffer,
                                     size_t count) {
    task_t *cur = task_current();
    if (!cur || !cur->fd_table || fd < 0 || fd >= POSIX_MAX_FDS ||
        !cur->fd_table->entries[fd].used)
        return -EBADF;
    if (!buffer && count) return -EFAULT;
    if (!count) return 0;
    fd_entry_t *entry = &cur->fd_table->entries[fd];
    if (entry->type == FD_UNIX)
        return linux_compat_unix_send(fd, buffer, count, 0);
    net_tcp_conn_t *conn = (net_tcp_conn_t *)entry->node;
    if (!conn) return -EPIPE;
    if (net_tcp_finish_connect(conn) == 1) return -EAGAIN;
    if (count && !linux_user_range_mapped((uint64_t)buffer, count)) return -EFAULT;
    int ret = net_tcp_send(conn, (const uint8_t *)buffer, (uint32_t)count);
    if (ret < 0) return -EPIPE;
    return (int64_t)count;
}

static int64_t linux_socket_io_read(int fd, void *buffer, size_t count) {
    task_t *cur = task_current();
    if (!cur || !cur->fd_table || fd < 0 || fd >= POSIX_MAX_FDS ||
        !cur->fd_table->entries[fd].used)
        return -EBADF;
    if (!buffer && count) return -EFAULT;
    if (!count) return 0;
    fd_entry_t *entry = &cur->fd_table->entries[fd];
    if (entry->type == FD_UNIX)
        return linux_compat_unix_recv(fd, buffer, count, 0);
    net_tcp_conn_t *conn = (net_tcp_conn_t *)entry->node;
    if (!conn) {
        /* 诊断：fd 还标着 FD_SOCKET 但 node 已经空了 —— 上层会看到
         * ECONNRESET（Chromium 显示 ERR_CONNECTION_RESET）。
         * 打印出来区分"连接真被重置"与"fd 槽被提前清空"。 */
        static int no_conn_dbg;
        if (no_conn_dbg < 8) {
            no_conn_dbg++;
            console_puts("[SOCK] read on fd ");
            { char b[8]; int i=0, v=fd; char t[8]; int j=0;
              if (!v) b[i++]='0';
              else { while (v) { t[j++]=(char)('0'+v%10); v/=10; }
                     while (j) b[i++]=t[--j]; }
              b[i]=0; console_puts(b); }
            console_puts(": node is NULL -> ECONNRESET\n");
        }
        return -ECONNRESET;
    }
    if (net_tcp_finish_connect(conn) == 1) return -EAGAIN;
    uint32_t got = 0;
    uint32_t rounds = (entry->flags & O_NONBLOCK) ? 0 : 10;
    int ret = net_tcp_recv(conn, (uint8_t *)buffer, (uint32_t)count, &got, rounds);
    {
        static int rx_dbg;
        if (rx_dbg < 20) {
            rx_dbg++;
            console_puts("[SOCK-RX] fd=");
            { char b[8]; int i2=0,v2=fd; char t2[8]; int j2=0;
              if(!v2) b[i2++]='0';
              else { while(v2){t2[j2++]=(char)('0'+v2%10);v2/=10;} while(j2) b[i2++]=t2[--j2]; }
              b[i2]=0; console_puts(b); }
            console_puts(" want=");
            { char b[12]; int i2=0; uint64_t v2=count; char t2[12]; int j2=0;
              if(!v2) b[i2++]='0';
              else { while(v2){t2[j2++]=(char)('0'+v2%10);v2/=10;} while(j2) b[i2++]=t2[--j2]; }
              b[i2]=0; console_puts(b); }
            console_puts(" got=");
            { char b[12]; int i2=0; uint64_t v2=got; char t2[12]; int j2=0;
              if(!v2) b[i2++]='0';
              else { while(v2){t2[j2++]=(char)('0'+v2%10);v2/=10;} while(j2) b[i2++]=t2[--j2]; }
              b[i2]=0; console_puts(b); }
            console_puts(" ret=");
            console_puts(ret < 0 ? "neg" : "ok");
            console_puts("\n");
        }
    }
    if (ret < 0) {
        static int rst_dbg2;
        if (rst_dbg2 < 8) {
            rst_dbg2++;
            console_puts("[SOCK] net_tcp_recv<0 -> ECONNRESET (conn rst/fin state)\n");
        }
        return -ECONNRESET;
    }
    /* Empty receive buffer is EAGAIN only while the peer is still open.
     * Once FIN has been consumed, Linux recv() returns 0 (EOF); reporting
     * EAGAIN here leaves Chromium waiting forever for the response to finish. */
    if (got == 0)
        return net_tcp_conn_open(conn) ? -EAGAIN : 0;
    return (int64_t)got;
}

static uint64_t linux_dispatch_body(hbos_syscall_frame_t *linux_frame) {
    if (!linux_frame) return (uint64_t)(-EFAULT);
    task_t *diag_cur = task_current();
    if (diag_cur) {
        diag_cur->last_syscall_nr = linux_frame->nr;
        diag_cur->last_syscall_a0 = linux_frame->a0;
    }
    hbos_syscall_frame_t native = *linux_frame;

    switch (linux_frame->nr) {
        case 0:   native.nr = HBOS_SYS_READ; break;
        case 1:
            /* write(2, ...) 是动态链接器和 Chromium 报错的主要通道，
             * 而 writev 走的是 linux_vector_io，两条路都要能看见内容，
             * 否则 stderr 回显会漏掉最关键的那几行。 */
            if (linux_frame->a0 == 2 && linux_debug_stderr_echo &&
                linux_frame->a2) {
                const char *text = (const char *)(uintptr_t)linux_frame->a1;
                uint64_t n = linux_frame->a2;
                if (n > 1024) n = 1024;
                console_puts("[STDERR] ");
                for (uint64_t k = 0; k < n; k++) {
                    char ch = text[k];
                    console_putchar(ch == '\n' ? '|' : ch);
                }
                console_putchar('\n');
            }
            native.nr = HBOS_SYS_WRITE;
            break;
        case 2: {                                     /* open(path, flags, mode) */
            char path[VFS_MAX_NAME];
            int resolved = linux_resolve_at_path(
                -100, (const char *)(uintptr_t)linux_frame->a0, path);
            if (resolved < 0) return (uint64_t)(int64_t)resolved;
            if ((linux_frame->a1 & O_CREAT) != 0)
                linux_resolve_parent_symlinks(path);
            if (linux_compat_overlay_is_path(path)) {
                g_open_entry_valid = 0;
                int fd = linux_compat_shm_open(path, (int)linux_frame->a1);
                if (fd < 0) {
                    linux_open_trace_record(path, (int)linux_frame->a1, 0,
                                            errno, -1);
                    linux_open_fail_log(path, (int)linux_frame->a1, errno);
                    return (uint64_t)(-(errno > 0 ? errno : EIO));
                }
                g_open_entry_valid = 0;
                linux_open_trace_record(path, (int)linux_frame->a1, 1, 0, fd);
                linux_fdid_record(fd, "shm-open");
                return (uint64_t)fd;
            }
            g_open_entry_valid = 1;
            g_open_entry_flags = (int)linux_frame->a1;
            int64_t open_rc = linux_native_call(
                HBOS_SYS_OPEN, (uint64_t)path, linux_frame->a1,
                linux_frame->a2, 0, 0, 0);
            if (open_rc < 0) {
                int err = errno > 0 ? errno : (int)-open_rc;
                linux_open_trace_record(path, (int)linux_frame->a1, 0, err, -1);
                linux_open_fail_log(path, (int)linux_frame->a1, err);
            } else {
                linux_open_trace_record(path, (int)linux_frame->a1, 1, 0,
                                        (int)open_rc);
            }
            return (uint64_t)open_rc;
        }
        case 3:   native.nr = HBOS_SYS_CLOSE; break;
        case 4:
            return linux_stat_path(
                (const char *)linux_frame->a0,
                (linux_x86_stat_t *)linux_frame->a1);
        case 5:
            return linux_fstat_fd(
                (int)linux_frame->a0,
                (linux_x86_stat_t *)linux_frame->a1);
        case 6:
            return linux_lstat_path(
                (const char *)linux_frame->a0,
                (linux_x86_stat_t *)linux_frame->a1);
        case 7:   native.nr = HBOS_SYS_POLL; break;
        /* 271 = ppoll。实测 Chromium 的事件循环主等待点就在这条上，
         * 缺了它浏览器起不来（日志里刷 "unimplemented nr=271"）。 */
        case 271: native.nr = HBOS_SYS_PPOLL; break;
        /* 270 = pselect6。bash 在交互式 shell 里用它等待键盘输入；
         * 缺了它会刷 "unimplemented nr=270"，Konsole 里敲键没反应。 */
        case 270: native.nr = HBOS_SYS_PSELECT6; break;

        /* 444/445/446 = landlock（LSM 沙箱）。HBOS 没有 LSM。
         *
         * 必须返回 **ENOSYS**，不能返回 EPERM/EOPNOTSUPP：
         * ENOSYS 的语义是"这个内核根本没有这个系统调用"，Chromium 会
         * 判定不支持、安静地走无沙箱路径；而 EPERM 会被理解成"支持但
         * 不让你用"，沙箱初始化直接失败，进程 FATAL 退出。
         *
         * 三个一起挡掉：只挡 create_ruleset 的话，add_rule / restrict_self
         * 还是会被记进 unimplemented 日志，看着像还有活没干完。 */
        case 444:  /* landlock_create_ruleset */
        case 445:  /* landlock_add_rule */
        case 446:  /* landlock_restrict_self */
            return (uint64_t)(-ENOSYS);
        case 8:   native.nr = HBOS_SYS_LSEEK; break;
        case 9:   native.nr = HBOS_SYS_MMAP; break;
        case 10:  native.nr = HBOS_SYS_MPROTECT; break;
        case 11:  native.nr = HBOS_SYS_MUNMAP; break;
        case 12:  native.nr = HBOS_SYS_BRK; break;
        case 128: {                                   /* rt_sigtimedwait */
            if (linux_frame->a3 != sizeof(uint64_t))
                return (uint64_t)(-EINVAL);
            return linux_rt_sigtimedwait(
                (const void *)(uintptr_t)linux_frame->a0,
                (void *)(uintptr_t)linux_frame->a1,
                (const linux_x86_timespec_t *)(uintptr_t)linux_frame->a2);
        }
        case 130:                                     /* rt_sigsuspend */
            task_yield();
            return (uint64_t)(-EINTR);
        case 13:
            return linux_rt_sigaction(
                (int)linux_frame->a0,
                (const linux_x86_sigaction_t *)linux_frame->a1,
                (linux_x86_sigaction_t *)linux_frame->a2,
                linux_frame->a3);
        case 14:
            if (linux_frame->a3 != sizeof(uint64_t))
                return (uint64_t)(-EINVAL);
            native.nr = HBOS_SYS_SIGPROCMASK;
            break;
        case 15:
            return linux_rt_sigreturn(linux_frame);
        case 16:  native.nr = HBOS_SYS_IOCTL; break;
        case 17:
            return linux_pread64((int)linux_frame->a0,
                                 (void *)linux_frame->a1,
                                 linux_frame->a2, linux_frame->a3);
        case 18:
            return linux_pwrite64((int)linux_frame->a0,
                                  (const void *)linux_frame->a1,
                                  linux_frame->a2, linux_frame->a3);
        case 19:
            return linux_vector_io(
                (int)linux_frame->a0,
                (const linux_x86_iovec_t *)linux_frame->a1,
                linux_frame->a2, 0);
        case 20:
            return linux_vector_io(
                (int)linux_frame->a0,
                (const linux_x86_iovec_t *)linux_frame->a1,
                linux_frame->a2, 1);
        case 21: {                                    /* access */
            const char *p = (const char *)(uintptr_t)linux_frame->a0;
            if (p && linux_compat_overlay_is_path(p)) {
                return linux_compat_shm_stat(p, NULL) == 0 ?
                    0 : (uint64_t)(-(errno > 0 ? errno : ENOENT));
            }
            native.nr = HBOS_SYS_ACCESS;
            break;
        }
        case 22:  native.nr = HBOS_SYS_PIPE; break;
        case 24:  native.nr = HBOS_SYS_SCHED_YIELD; break;
        /* mremap(old, old_size, new_size, flags, new_addr)：Linux 原生参数
         * 顺序与 HBOS_SYS_MREMAP 完全一致，直接透传。glibc 的大块
         * realloc/calloc 会走这里。 */
        case 25:  native.nr = HBOS_SYS_MREMAP; break;
        case 28:
            return linux_madvise(linux_frame->a0, linux_frame->a1,
                                 (int)linux_frame->a2);
        case 32:  native.nr = HBOS_SYS_DUP; break;
        case 33:  native.nr = HBOS_SYS_DUP2; break;
        case 35:  native.nr = HBOS_SYS_NANOSLEEP; break;
        case 39:  native.nr = HBOS_SYS_GETPID; break;
        case 40:  return (uint64_t)linux_sendfile(
                      (int)linux_frame->a0, (int)linux_frame->a1,
                      linux_frame->a2, linux_frame->a3);
        case 41:  native.nr = HBOS_SYS_SOCKET; break;
        case 42:
            if (linux_udp_entry((int)linux_frame->a0)) {
                uint32_t ip; uint16_t port;
                int r=linux_udp_address((void *)linux_frame->a1,linux_frame->a2,&ip,&port);
                fd_entry_t *e=linux_udp_entry((int)linux_frame->a0);
                return (uint64_t)(int64_t)(r?r:net_udp_connect((int)e->compat_id,ip,port));
            }
            native.nr = HBOS_SYS_CONNECT; break;
        case 43:  native.nr = HBOS_SYS_ACCEPT; break;
        case 44:
            if (linux_udp_entry((int)linux_frame->a0))
                return linux_udp_io((int)linux_frame->a0,
                    (void *)linux_frame->a1, linux_frame->a2,
                    (int)linux_frame->a3, (void *)linux_frame->a4,
                    linux_frame->a5, 1);
            if (linux_compat_netlink_is((int)linux_frame->a0))
                return (uint64_t)(int64_t)linux_compat_netlink_sendto(
                    (int)linux_frame->a0, (const void *)linux_frame->a1,
                    (size_t)linux_frame->a2, (int)linux_frame->a3,
                    (const void *)linux_frame->a4,
                    (size_t)linux_frame->a5);
            native.nr = HBOS_SYS_SEND; break;
        case 45:
            if (linux_udp_entry((int)linux_frame->a0))
                return linux_udp_io((int)linux_frame->a0,
                    (void *)linux_frame->a1, linux_frame->a2,
                    (int)linux_frame->a3, (void *)linux_frame->a4,
                    linux_frame->a5, 0);
            if (linux_compat_netlink_is((int)linux_frame->a0))
                return (uint64_t)(int64_t)linux_compat_netlink_recvfrom(
                    (int)linux_frame->a0, (void *)linux_frame->a1,
                    (size_t)linux_frame->a2, (int)linux_frame->a3,
                    (void *)linux_frame->a4,
                    (uint32_t *)(uintptr_t)linux_frame->a5);
            native.nr = HBOS_SYS_RECV; break;
        case 46:
            if(linux_udp_entry((int)linux_frame->a0))
                return linux_message_io((int)linux_frame->a0,(linux_x86_msghdr_t *)linux_frame->a1,(int)linux_frame->a2,1);
            return linux_message_io(
                (int)linux_frame->a0,
                (linux_x86_msghdr_t *)linux_frame->a1,
                (int)linux_frame->a2, 1);
        case 47:
            if(linux_udp_entry((int)linux_frame->a0))
                return linux_message_io((int)linux_frame->a0,(linux_x86_msghdr_t *)linux_frame->a1,(int)linux_frame->a2,0);
            return linux_message_io(
                (int)linux_frame->a0,
                (linux_x86_msghdr_t *)linux_frame->a1,
                (int)linux_frame->a2, 0);
        case 48:  native.nr = HBOS_SYS_SHUTDOWN; break;
        case 49:  native.nr = HBOS_SYS_BIND; break;
        case 50:  native.nr = HBOS_SYS_LISTEN; break;
        case 51:  native.nr = HBOS_SYS_GETSOCKNAME; break;
        case 52:  native.nr = HBOS_SYS_GETPEERNAME; break;
        case 53:  native.nr = HBOS_SYS_SOCKETPAIR; break;
        case 54:  native.nr = HBOS_SYS_SETSOCKOPT; break;
        case 55:  native.nr = HBOS_SYS_GETSOCKOPT; break;
        case 56:
            return linux_clone(
                (linux_x86_syscall_return_frame_t *)linux_frame);
        case 57:
            return linux_fork(
                (linux_x86_syscall_return_frame_t *)linux_frame);
        case 58:
            return linux_fork(
                (linux_x86_syscall_return_frame_t *)linux_frame);
        case 59:  native.nr = HBOS_SYS_EXECVE; break;
        case 60:
        case 231:
            /* 静默退出最难查：不知道是哪个线程、拿什么码退的。主线程
             * 退出时连最近的系统调用轨迹一起打出来。 */
            console_puts("[EXIT] pid=");
            trace_put_udec(task_get_id());
            console_puts(" code=");
            trace_put_udec(linux_frame->a0 & 0xFF);
            console_putchar('\n');
            /* 退出时的用户栈回溯默认关闭：它要直接读用户内存（可能触发缺页，
             * 又走回退出路径），在 -smp 2 下实测会让系统静止 —— 加打印反而
             * "不卡"，说明是时序敏感的再入问题。排查静默退出时可临时改回 1。 */
            if (0 && task_get_id() == task_get_process_id()) {
                linux_user_backtrace(linux_frame, "EXIT");
                if (linux_debug_syscall_dump) linux_syscall_trace_dump();
            }
            native.nr = HBOS_SYS_EXIT; break;
        case 61:  native.nr = HBOS_SYS_WAITPID; break;
        case 62:  native.nr = HBOS_SYS_KILL; break;
        case 63:  native.nr = HBOS_SYS_UNAME; break;
        case 72:
            return linux_fcntl((int)linux_frame->a0, (int)linux_frame->a1,
                               (long)linux_frame->a2);
        case 77:  native.nr = HBOS_SYS_FTRUNCATE; break;
        case 79:  native.nr = HBOS_SYS_GETCWD; break;
        case 80:  native.nr = HBOS_SYS_CHDIR; break;
        case 81: {                                    /* fchdir(fd) */
            int fd = (int)linux_frame->a0;
            task_t *cur = task_current();
            if (fd < 0 || fd >= POSIX_MAX_FDS || !cur ||
                !cur->fd_table->entries[fd].used) {
                return (uint64_t)(-EBADF);
            }
            if (cur->fd_table->entries[fd].type != FD_FILE ||
                !cur->fd_table->entries[fd].path[0]) {
                return (uint64_t)(-ENOTDIR);
            }
            return finish_syscall((long)chdir(cur->fd_table->entries[fd].path));
        }
        case 82: {                                    /* rename */
            native.nr = HBOS_SYS_RENAME;
            native.a2 = 0;
            break;
        }
        case 83:  native.nr = HBOS_SYS_MKDIR; break;
        case 84:  native.nr = HBOS_SYS_RMDIR; break;
        /* link(): VFS 没有硬链接。返回 EPERM（Linux 在文件系统不支持硬链接
         * 时的标准错误）比 ENOSYS 更安全——ENOSYS 会让调用方判定"内核太老"
         * 而走另一条兜底路径。 */
        case 86:  return (uint64_t)(-EPERM);
        case 87: {                                    /* unlink：覆盖层走内存后备 */
            const char *p = (const char *)(uintptr_t)linux_frame->a0;
            if (p && linux_compat_overlay_is_path(p)) {
                /* 覆盖层里的文件是虚拟的：解绑成不成功都当成功，否则只读
                 * ext2 会返回 EPERM 把上层打死（ProcessSingleton 要的正是
                 * "删掉上一次的锁一定成功"）。 */
                (void)linux_compat_shm_unlink(p);
                return 0;
            }
            native.nr = HBOS_SYS_UNLINK;
            break;
        }
        case 88:  native.nr = HBOS_SYS_SYMLINK; break;
        case 89: {                                     /* readlink(path, buf, bufsiz) */
            const char *p = (const char *)(uintptr_t)linux_frame->a0;
            if (p && linux_compat_overlay_is_path(p)) {
                return linux_compat_shm_stat(p, NULL) == 0 ?
                    (uint64_t)(-EINVAL) : (uint64_t)(-ENOENT);
            }
            native.nr = HBOS_SYS_READLINK;
            break;
        }
        case 90: {                                     /* chmod(path, mode) */
            const char *p = (const char *)(uintptr_t)linux_frame->a0;
            if (p && linux_compat_overlay_is_path(p)) return 0;
            native.nr = HBOS_SYS_CHMOD;
            break;
        }
        case 91:                                       /* fchmod(fd, mode) */
            return 0;                                  /* 权限模型暂不区分 */
        case 95:                                       /* umask(mask) */
            return 022;
        case 92: {                                     /* chown(path, uid, gid) */
            const char *p = (const char *)(uintptr_t)linux_frame->a0;
            if (p && linux_compat_overlay_is_path(p)) return 0;
            native.nr = HBOS_SYS_CHOWN;
            break;
        }
        /* fchown/lchown：HBOS 的权限模型只有单用户，属主一律 root 且不可改；
         * 直接成功比 ENOSYS 安全（Chromium 装扩展/复制 profile 时会调）。 */
        case 93:
        case 94:
            return 0;
        case 96:  native.nr = HBOS_SYS_GETTOD; break;
        case 285:
            return linux_fallocate((int)linux_frame->a0,
                                   (int)linux_frame->a1,
                                   linux_frame->a2, linux_frame->a3);
        case 98:
            return linux_getrusage(
                (int)linux_frame->a0,
                (linux_x86_rusage_t *)linux_frame->a1);
        case 99:
            return linux_sysinfo((linux_x86_sysinfo_t *)linux_frame->a0);
        case 102: native.nr = HBOS_SYS_GETUID; break;
        case 104: native.nr = HBOS_SYS_GETGID; break;
        case 107: native.nr = HBOS_SYS_GETEUID; break;
        case 108: native.nr = HBOS_SYS_GETEGID; break;
        case 110: native.nr = HBOS_SYS_GETPPID; break;
        case 115: native.nr = HBOS_SYS_GETGROUPS; break;
        case 105:                                     /* setuid */
        case 106:                                     /* setgid */
            return 0;
        case 116: native.nr = HBOS_SYS_SETGROUPS; break;
        case 121: native.nr = HBOS_SYS_GETPGID; break;
        case 131:
            return linux_sigaltstack(
                (const linux_x86_stack_t *)linux_frame->a0,
                (linux_x86_stack_t *)linux_frame->a1,
                (linux_x86_syscall_return_frame_t *)linux_frame);
        case 157:
            return linux_prctl(linux_frame->a0, linux_frame->a1,
                               linux_frame->a2, linux_frame->a3,
                               linux_frame->a4);
        case 158: native.nr = HBOS_SYS_ARCH_PRCTL; break;
        case 186: native.nr = HBOS_SYS_GETTID; break;
        case 201: {
            linux_x86_timespec_t now;
            int result = linux_clock_now(0, &now);
            if (result < 0) return (uint64_t)(int64_t)result;
            if (linux_frame->a0)
                *(int64_t *)(uintptr_t)linux_frame->a0 = now.seconds;
            return (uint64_t)now.seconds;
        }
        case 202: native.nr = HBOS_SYS_FUTEX; break;
        case 217:
            return linux_getdents64(
                (int)linux_frame->a0, (void *)linux_frame->a1,
                linux_frame->a2);
        case 218: native.nr = HBOS_SYS_SET_TID_ADDRESS; break;
        case 228:
            return linux_clock_gettime(
                (int)linux_frame->a0,
                (linux_x86_timespec_t *)linux_frame->a1);
        case 230:
            return linux_clock_nanosleep(
                (int)linux_frame->a0, (int)linux_frame->a1,
                (const void *)linux_frame->a2,
                (void *)linux_frame->a3);
        case 232: native.nr = HBOS_SYS_EPOLL_WAIT; break;
        case 233: native.nr = HBOS_SYS_EPOLL_CTL; break;
        case 234:
            return linux_tgkill((int)linux_frame->a0,
                                (int)linux_frame->a1,
                                (int)linux_frame->a2);
        /* io_uring is not implemented by HBOS.  Return ENOSYS explicitly so
         * modern Chromium/Electron falls back to epoll/threaded I/O instead
         * of reaching the generic unimplemented-syscall path. */
        case 425: /* io_uring_setup */
        case 426: /* io_uring_enter */
        case 427: /* io_uring_register */
            return (uint64_t)(-ENOSYS);
        case 247: {                                   /* waitid */
            int idtype = (int)linux_frame->a0;
            uint32_t id = (uint32_t)linux_frame->a1;
            uint8_t *infop = (uint8_t *)(uintptr_t)linux_frame->a2;
            int options = (int)linux_frame->a3;
            int32_t target_pid = -1;
            if (idtype == 0 /* P_ALL */) {
                target_pid = -1;
            } else if (idtype == 1 /* P_PID */) {
                if (id == 0) return (uint64_t)(-EINVAL);
                target_pid = (int32_t)id;
            } else if (idtype == 2 /* P_PGID */) {
                if (id == 0) return (uint64_t)(-EINVAL);
                target_pid = -(int32_t)id;
            } else {
                return (uint64_t)(-EINVAL);
            }
            if (infop &&
                !linux_user_range_writable((uint64_t)(uintptr_t)infop, 128))
                return (uint64_t)(-EFAULT);
            int wst = 0;
            uint32_t reaped_pid = 0;
            int wopts = (options & 1) | ((options & 2) ? 2 : 0);
            int ret = task_wait_child(target_pid, wopts, &wst, &reaped_pid);
            if (ret < 0) return (uint64_t)(-ECHILD);
            if (infop) {
                memset(infop, 0, 128);
                if (reaped_pid != 0) {
                    int32_t signo = 17; /* SIGCHLD */
                    int32_t code = ((wst & 0xff) == 0x7f) ? 5 : 1;
                    int32_t st = (wst >> 8) & 0xff;
                    memcpy(infop + 0, &signo, 4);
                    memcpy(infop + 8, &code, 4);
                    memcpy(infop + 16, &reaped_pid, 4);
                    memcpy(infop + 24, &st, 4);
                }
            }
            return 0;
        }
        case 253: {
            int result = linux_compat_inotify_init1(0);
            return result < 0 ? (uint64_t)(-(errno > 0 ? errno : EIO)) :
                                (uint64_t)result;
        }
        case 254: {
            int result = linux_compat_inotify_add_watch(
                (int)linux_frame->a0, (const char *)linux_frame->a1,
                (uint32_t)linux_frame->a2);
            return result < 0 ? (uint64_t)(-(errno > 0 ? errno : EIO)) :
                                (uint64_t)result;
        }
        case 255: {
            int result = linux_compat_inotify_rm_watch(
                (int)linux_frame->a0, (int)linux_frame->a1);
            return result < 0 ? (uint64_t)(-(errno > 0 ? errno : EIO)) :
                                (uint64_t)result;
        }
        case 257: {
            char path[VFS_MAX_NAME];
            int resolved = linux_resolve_at_path(
                (int)linux_frame->a0, (const char *)linux_frame->a1, path);
            if (resolved < 0) return (uint64_t)(int64_t)resolved;
            if ((linux_frame->a2 & O_CREAT) != 0)
                linux_resolve_parent_symlinks(path);
            /* /dev/shm 下的文件走内存后备（memfd slot）。 */
            if (linux_compat_overlay_is_path(path)) {
                g_open_entry_valid = 0;
                int fd = linux_compat_shm_open(path, (int)linux_frame->a2);
                if (fd < 0) {
                    linux_open_trace_record(path, (int)linux_frame->a2, 0,
                                            errno, -1);
                    linux_open_fail_log(path, (int)linux_frame->a2, errno);
                    return (uint64_t)(-(errno > 0 ? errno : EIO));
                }
                linux_open_trace_record(path, (int)linux_frame->a2, 1, 0, fd);
                return (uint64_t)fd;
            }
            g_open_entry_valid = 1;
            g_open_entry_flags = (int)linux_frame->a2;
            int64_t openat_rc = linux_native_call(
                HBOS_SYS_OPEN, (uint64_t)path, linux_frame->a2,
                linux_frame->a3, 0, 0, 0);
            if (openat_rc < 0) {
                int err = errno > 0 ? errno : (int)-openat_rc;
                linux_open_trace_record(path, (int)linux_frame->a2, 0, err, -1);
                linux_open_fail_log(path, (int)linux_frame->a2, err);
            } else {
                linux_open_trace_record(path, (int)linux_frame->a2, 1, 0,
                                        (int)openat_rc);
            }
            return (uint64_t)openat_rc;
        }
        case 258: {                                   /* mkdirat */
            char path[VFS_MAX_NAME];
            int resolved = linux_resolve_at_path(
                (int)linux_frame->a0, (const char *)linux_frame->a1, path);
            if (resolved < 0) return (uint64_t)(int64_t)resolved;
            return (uint64_t)linux_native_call(
                HBOS_SYS_MKDIR, (uint64_t)path, linux_frame->a2,
                0, 0, 0, 0);
        }
        case 260:                                     /* fchownat */
            return 0;
        case 262: {
            return linux_newfstatat(
                (int)linux_frame->a0, (const char *)linux_frame->a1,
                (linux_x86_stat_t *)linux_frame->a2,
                (int)linux_frame->a3);
        }
        case 264: {
            char old_path[VFS_MAX_NAME];
            char new_path[VFS_MAX_NAME];
            int resolved = linux_resolve_at_path(
                (int)linux_frame->a0, (const char *)linux_frame->a1,
                old_path);
            if (resolved < 0) return (uint64_t)(int64_t)resolved;
            resolved = linux_resolve_at_path(
                (int)linux_frame->a2, (const char *)linux_frame->a3,
                new_path);
            if (resolved < 0) return (uint64_t)(int64_t)resolved;
            return (uint64_t)linux_native_call(
                HBOS_SYS_RENAME, (uint64_t)old_path, (uint64_t)new_path,
                0, 0, 0, 0);
        }
        case 265:                                     /* linkat */
            return (uint64_t)(-EPERM);
        case 266: {
            char link_path[VFS_MAX_NAME];
            int resolved = linux_resolve_at_path(
                (int)linux_frame->a1, (const char *)linux_frame->a2,
                link_path);
            if (resolved < 0) return (uint64_t)(int64_t)resolved;
            return (uint64_t)linux_native_call(
                HBOS_SYS_SYMLINK, linux_frame->a0, (uint64_t)link_path,
                0, 0, 0, 0);
        }
        case 267: {
            char path[VFS_MAX_NAME];
            int resolved = linux_resolve_at_path(
                (int)linux_frame->a0, (const char *)linux_frame->a1, path);
            if (resolved < 0) return (uint64_t)(int64_t)resolved;
            if (linux_compat_overlay_is_path(path)) {
                return linux_compat_shm_stat(path, NULL) == 0 ?
                    (uint64_t)(-EINVAL) : (uint64_t)(-ENOENT);
            }
            return (uint64_t)linux_native_call(
                HBOS_SYS_READLINK, (uint64_t)path, linux_frame->a2,
                linux_frame->a3, 0, 0, 0);
        }
        case 268:                                     /* fchmodat */
        case 452: {                                   /* fchmodat2 */
            char path[VFS_MAX_NAME];
            int resolved = linux_resolve_at_path(
                (int)linux_frame->a0, (const char *)linux_frame->a1, path);
            if (resolved < 0) return (uint64_t)(int64_t)resolved;
            if (linux_compat_overlay_is_path(path)) return 0;
            return (uint64_t)linux_native_call(
                HBOS_SYS_CHMOD, (uint64_t)path, linux_frame->a2,
                0, 0, 0, 0);
        }
        case 273: native.nr = HBOS_SYS_SET_ROBUST_LIST; break;
        case 274: native.nr = HBOS_SYS_GET_ROBUST_LIST; break;
        case 281: native.nr = HBOS_SYS_EPOLL_WAIT; break;
        case 213: {                                   /* epoll_create(size) */
            if ((int)linux_frame->a0 <= 0)
                return (uint64_t)(-EINVAL);
            native.nr = HBOS_SYS_EPOLL_CREATE1;
            native.a0 = 0;
            break;
        }
        /* timerfd：Chromium 的帧调度/延时任务全靠它。原来 283/286/287
         * 根本没映射，直接落到 unimplemented 返回 ENOSYS —— 表现是
         * --screenshot 永远等不到合成器产帧而挂死（进程停在 task_yield
         * 空转），而 --dump-dom 不需要帧所以正常。 */
        case 283: native.nr = HBOS_SYS_TIMERFD_CREATE; break;
        case 286: native.nr = HBOS_SYS_TIMERFD_SETTIME; break;
        case 287: native.nr = HBOS_SYS_TIMERFD_GETTIME; break;
        case 288: {
            int flags = (int)linux_frame->a3;
            if (flags & ~(0x800 | 0x80000))
                return (uint64_t)(-EINVAL);
            int64_t accepted = linux_native_call(
                HBOS_SYS_ACCEPT, linux_frame->a0, linux_frame->a1,
                linux_frame->a2, 0, 0, 0);
            if (accepted < 0) return (uint64_t)accepted;
            task_t *current = task_current();
            if (current && current->fd_table &&
                accepted < POSIX_MAX_FDS) {
                current->fd_table->entries[accepted].flags |= flags;
            }
            return (uint64_t)accepted;
        }
        case 290: native.nr = HBOS_SYS_EVENTFD2; break;
        case 291: native.nr = HBOS_SYS_EPOLL_CREATE1; break;
        case 292:
            if (linux_frame->a0 == linux_frame->a1 ||
                (linux_frame->a2 & ~O_CLOEXEC))
                return (uint64_t)(-EINVAL);
            native.nr = HBOS_SYS_DUP2;
            break;
        case 293: native.nr = HBOS_SYS_PIPE2; break;
        case 294: {
            int result = linux_compat_inotify_init1((int)linux_frame->a0);
            return result < 0 ? (uint64_t)(-(errno > 0 ? errno : EIO)) :
                                (uint64_t)result;
        }
        case 302:
            return linux_prlimit64(
                (int)linux_frame->a0, (unsigned int)linux_frame->a1,
                (const linux_x86_rlimit64_t *)linux_frame->a2,
                (linux_x86_rlimit64_t *)linux_frame->a3);
        case 316: {
            if (linux_frame->a4 & ~1ULL)
                return (uint64_t)(-EOPNOTSUPP);
            char old_path[VFS_MAX_NAME];
            char new_path[VFS_MAX_NAME];
            int resolved = linux_resolve_at_path(
                (int)linux_frame->a0, (const char *)linux_frame->a1,
                old_path);
            if (resolved < 0) return (uint64_t)(int64_t)resolved;
            resolved = linux_resolve_at_path(
                (int)linux_frame->a2, (const char *)linux_frame->a3,
                new_path);
            if (resolved < 0) return (uint64_t)(int64_t)resolved;
            return (uint64_t)linux_native_call(
                HBOS_SYS_RENAME, (uint64_t)old_path, (uint64_t)new_path,
                linux_frame->a4, 0, 0, 0);
        }
        case 309: {                                   /* getcpu */
            uint32_t *cpu_p = (uint32_t *)(uintptr_t)linux_frame->a0;
            uint32_t *node_p = (uint32_t *)(uintptr_t)linux_frame->a1;
            if (cpu_p) *cpu_p = smp_cpu_index();
            if (node_p) *node_p = 0;
            return 0;
        }
        case 318: native.nr = HBOS_SYS_GETRANDOM; break;
        case 332:                                     /* statx */
            return linux_statx_impl((int)linux_frame->a0,
                               (const char *)(uintptr_t)linux_frame->a1,
                               (int)linux_frame->a2,
                               (linux_x86_statx_t *)(uintptr_t)linux_frame->a4);
        case 319: {
            int fd = linux_compat_memfd_create(
                (const char *)linux_frame->a0,
                (unsigned int)linux_frame->a1);
            return fd < 0 ? (uint64_t)(-(errno > 0 ? errno : EIO))
                          : (uint64_t)fd;
        }
        /* ── C3：Chromium/glib/NSS 启动路径上常见但此前缺失的调用 ─────
         * 这些要么是"查询能力"，要么是"无实际语义的加固操作"。在
         * --no-sandbox 的单进程场景里，返回合理的兼容值比返回 -ENOSYS
         * 更接近 Linux 行为（后者会让 glib 直接 abort）。 */

        /* 文件锁：HBOS 单用户、无并发写者，直接成功 */
        case 73: native.nr = HBOS_SYS_SYNC; break;   /* flock: 走同步后返回 0 */
        case 74:
        case 75:
        case 221: return 0;                           /* fsync / fdatasync / fadvise64 */
        case 326: return (uint64_t)(-ENOSYS);         /* copy_file_range: caller falls back to read/write */

        case 303:                                     /* name_to_handle_at */
        case 304:                                     /* open_by_handle_at */
            return (uint64_t)(-EOPNOTSUPP);
        case 307: {                                   /* sendmmsg */
            typedef struct {
                linux_x86_msghdr_t msg_hdr;
                uint32_t msg_len;
                uint32_t pad;
            } linux_x86_mmsghdr_t;
            int fd = (int)linux_frame->a0;
            linux_x86_mmsghdr_t *msgvec =
                (linux_x86_mmsghdr_t *)(uintptr_t)linux_frame->a1;
            uint32_t vlen = (uint32_t)linux_frame->a2;
            int flags = (int)linux_frame->a3;
            if (!msgvec && vlen) return (uint64_t)(-EFAULT);
            if (vlen > 1024) vlen = 1024;
            uint32_t sent = 0;
            for (; sent < vlen; sent++) {
                int64_t rc = (int64_t)linux_message_io(
                    fd, &msgvec[sent].msg_hdr, flags, 1);
                if (rc < 0)
                    return sent ? (uint64_t)sent : (uint64_t)rc;
                msgvec[sent].msg_len = (uint32_t)rc;
            }
            return (uint64_t)sent;
        }
        case 85: {                                    /* creat(path, mode) */
            char path[VFS_MAX_NAME];
            int resolved = linux_resolve_at_path(
                -100, (const char *)linux_frame->a0, path);
            if (resolved < 0) return (uint64_t)(int64_t)resolved;
            linux_resolve_parent_symlinks(path);
            if (linux_compat_overlay_is_path(path)) {
                int fd = linux_compat_shm_open(path, 0x40 | 0x1 | 0x200);
                return fd < 0 ? (uint64_t)(-(errno > 0 ? errno : EIO))
                              : (uint64_t)fd;
            }
            return (uint64_t)linux_native_call(
                HBOS_SYS_OPEN, (uint64_t)path,
                O_CREAT | O_WRONLY | O_TRUNC, linux_frame->a1, 0, 0, 0);
        }
        case 140:                                     /* getpriority */
        case 141:                                     /* setpriority */
            return 0;
        case 149:                                     /* mlock */
        case 150:                                     /* munlock */
        case 151:                                     /* mlockall */
        case 152:                                     /* munlockall */
            return 0;

        case 97: {                                    /* getrlimit */
            linux_x86_rlimit64_t *out =
                (linux_x86_rlimit64_t *)linux_frame->a1;
            return linux_prlimit64(0, (unsigned int)linux_frame->a0,
                                   NULL, out);
        }
        case 160:                                     /* setrlimit */
            return linux_prlimit64(0, (unsigned int)linux_frame->a0,
                                   (const linux_x86_rlimit64_t *)
                                       linux_frame->a1, NULL);

        /* 能力集：没有 capability 模型，报告"零能力" */
        case 125: {                                   /* capget */
            struct cap_header {
                uint32_t version;
                int32_t pid;
            } *header = (struct cap_header *)(uintptr_t)linux_frame->a0;
            uint32_t *data = (uint32_t *)(uintptr_t)linux_frame->a1;
            if (!header) return (uint64_t)(-EFAULT);
            if (header->version != 0x20080522) {      /* _LINUX_CAPABILITY_VERSION_3 */
                header->version = 0x20080522;
                return (uint64_t)(-EINVAL);
            }
            if (!data) return (uint64_t)(-EFAULT);
            for (int i = 0; i < 6; i++) data[i] = 0;  /* 2 × cap_data */
            return 0;
        }
        case 126:                                     /* capset */
            return 0;
        case 117:                                     /* setresuid */
        case 119:                                     /* setresgid */
            return 0;
        case 118: {                                   /* getresuid */
            uint32_t *ruid = (uint32_t *)(uintptr_t)linux_frame->a0;
            uint32_t *euid = (uint32_t *)(uintptr_t)linux_frame->a1;
            uint32_t *suid = (uint32_t *)(uintptr_t)linux_frame->a2;
            if (ruid) *ruid = 0;
            if (euid) *euid = 0;
            if (suid) *suid = 0;
            return 0;
        }
        case 120: {                                   /* getresgid */
            uint32_t *rgid = (uint32_t *)(uintptr_t)linux_frame->a0;
            uint32_t *egid = (uint32_t *)(uintptr_t)linux_frame->a1;
            uint32_t *sgid = (uint32_t *)(uintptr_t)linux_frame->a2;
            if (rgid) *rgid = 0;
            if (egid) *egid = 0;
            if (sgid) *sgid = 0;
            return 0;
        }
        /* 进程组 / 会话：crashpad 起子进程后立刻 setsid()，zygote 也依赖
         * 它把子进程从父会话摘出去。HBOS 没有真正的会话模型，返回一个
         * 稳定的标识即可（调用方只用返回值判错）。 */
        case 109: {                                   /* setpgid */
            int r = task_setpgid((uint32_t)linux_frame->a0, (uint32_t)linux_frame->a1);
            return r == 0 ? 0 : (uint64_t)(r == -3 ? -ESRCH : -EPERM);
        }
        case 111: return (uint64_t)task_getpgid(0);   /* getpgrp */
        case 112: {                                   /* setsid */
            int r = task_setsid();
            return r < 0 ? (uint64_t)(-EPERM) : (uint64_t)r;
        }
        case 124: {                                   /* getsid */
            int r = task_getsid((uint32_t)linux_frame->a0);
            return r < 0 ? (uint64_t)(-ESRCH) : (uint64_t)r;
        }
        case 122: return (uint64_t)(uint32_t)linux_frame->a0;  /* setfsuid */
        case 123: return (uint64_t)(uint32_t)linux_frame->a0;  /* setfsgid */

        /* seccomp 在 --no-sandbox 下没有过滤器要装；返回成功比 ENOSYS
         * 更安全（调用方通常不检查返回值，但 glib 会记录错误）。 */
        case 317: return 0;

        case 324: return 0;                           /* membarrier: 单核等价 no-op */

        /* sched_* 一族：HBOS 无调度策略/优先级概念，返回"成功 + 默认值"。
         * 返回 ENOSYS 会让 glib 的 thread priority 设置直接失败，进而
         * 在初始化线程池时 CHECK。 */
        case 143: return 0;                           /* sched_setparam */
        case 144: {                                   /* sched_getparam */
            uint32_t *param = (uint32_t *)(uintptr_t)linux_frame->a1;
            if (!param) return (uint64_t)(-EFAULT);
            *param = 0;                               /* sched_priority = 0 */
            return 0;
        }
        case 145: return 0;                           /* sched_setscheduler */
        case 146: return 0;                           /* sched_getscheduler -> SCHED_OTHER */
        case 147: return 0;                           /* sched_get_priority_max */
        case 148: return 0;                           /* sched_get_priority_min */
        /* 314/315 sched_setattr/sched_getattr。原先把 315 误标成 229，导致
         * sched_getattr 一直是 ENOSYS，而真正的 229（clock_getres）反而被
         * 当成 no-op 返回成功却不写缓冲区——调用方拿到未初始化的分辨率。 */
        case 314: return 0;                           /* sched_setattr */
        case 315: {                                   /* sched_getattr */
            struct { uint32_t size; int32_t policy; uint64_t flags;
                     int32_t nice; uint32_t priority;
                     uint64_t runtime, deadline, period; } *attr =
                (void *)(uintptr_t)linux_frame->a2;
            uint32_t size = (uint32_t)linux_frame->a1;
            if (!attr || size < 8) return (uint64_t)(-EINVAL);
            if (size > sizeof(*attr)) size = sizeof(*attr);
            memset(attr, 0, size);                    /* SCHED_OTHER, nice 0 */
            attr->size = size;
            return 0;
        }
        /* 312 kcmp(pid1, pid2, type, idx1, idx2): Mesa virgl 使用 KCMP_FILE(0)
         * 判定两个 DRM fd 是否指向同一打开文件描述。 */
        case 312: {
            int32_t pid1 = (int32_t)linux_frame->a0;
            int32_t pid2 = (int32_t)linux_frame->a1;
            int type = (int)linux_frame->a2;
            uint64_t idx1 = linux_frame->a3;
            uint64_t idx2 = linux_frame->a4;
            if (type != 0) return (uint64_t)(-EINVAL);
            task_t *cur = task_current();
            if (!cur || !cur->fd_table) return (uint64_t)(-ESRCH);
            if ((pid1 != (int32_t)cur->id && pid1 != (int32_t)cur->thread_group_id) ||
                (pid2 != (int32_t)cur->id && pid2 != (int32_t)cur->thread_group_id))
                return (uint64_t)(-ESRCH);
            if (idx1 >= POSIX_MAX_FDS || idx2 >= POSIX_MAX_FDS)
                return (uint64_t)(-EBADF);
            const fd_entry_t *e1 = &cur->fd_table->entries[idx1];
            const fd_entry_t *e2 = &cur->fd_table->entries[idx2];
            if (!e1->used || !e2->used) return (uint64_t)(-EBADF);
            if (idx1 == idx2) return 0;
            if (e1->open_id && e2->open_id) {
                if (e1->open_id == e2->open_id) return 0;
                return e1->open_id < e2->open_id ? 1ULL : 2ULL;
            }
            if (e1->type == e2->type && e1->node == e2->node &&
                e1->compat_id == e2->compat_id)
                return (uintptr_t)e1 < (uintptr_t)e2 ? 1ULL : 2ULL;
            return (uintptr_t)e1 < (uintptr_t)e2 ? 1ULL : 2ULL;
        }
        /* 297 rt_tgsigqueueinfo(tgid, tid, sig, siginfo*)：Chromium 自举崩溃
         * 上报时用它把自己重新打死。这里按 tgkill 语义投递，等价于内核在
         * 单进程下的效果。 */
        case 297: {
            int sig = (int)linux_frame->a2;
            if (sig < 0 || sig > 64) return (uint64_t)(-EINVAL);
            if (sig == 0) return 0;
            return linux_tgkill((int)linux_frame->a0,
                                (int)linux_frame->a1, sig);
        }
        /* 229 clock_getres：填一个 1ns 的高分辨率值，别留未初始化内存。 */
        case 229: {
            linux_x86_timespec_t *res =
                (linux_x86_timespec_t *)(uintptr_t)linux_frame->a1;
            int clock_id = (int)linux_frame->a0;
            if (clock_id < 0 || clock_id > 11)
                return (uint64_t)(-EINVAL);
            if (res) {
                res->seconds = 0;
                res->nanoseconds = 1;
            }
            return 0;
        }
        case 203: {                                   /* sched_setaffinity */
            int pid = (int)linux_frame->a0;
            size_t size = (size_t)linux_frame->a1;
            const uint8_t *mask_ptr = (const uint8_t *)(uintptr_t)linux_frame->a2;
            if (!mask_ptr || size == 0) return (uint64_t)(-EINVAL);
            size_t copy_n = size > sizeof(uint64_t) ? sizeof(uint64_t) : size;
            if (!linux_user_range_mapped((uint64_t)(uintptr_t)mask_ptr, copy_n))
                return (uint64_t)(-EFAULT);
            uint64_t mask = 0;
            memcpy(&mask, mask_ptr, copy_n);
            return (uint64_t)(int64_t)task_set_affinity(pid, mask);
        }
        case 204: {                                   /* sched_getaffinity */
            int pid = (int)linux_frame->a0;
            size_t size = (size_t)linux_frame->a1;
            uint8_t *mask_ptr = (uint8_t *)(uintptr_t)linux_frame->a2;
            if (!mask_ptr || size < sizeof(uint64_t)) return (uint64_t)(-EINVAL);
            if (size > 128) size = 128;
            if (!linux_user_range_writable((uint64_t)(uintptr_t)mask_ptr, size))
                return (uint64_t)(-EFAULT);
            uint64_t mask = task_get_affinity(pid);
            if (!mask) return (uint64_t)(-ESRCH);
            memset(mask_ptr, 0, size);
            memcpy(mask_ptr, &mask, sizeof(mask));
            return 8;
        }

        case 137:                                     /* statfs */
        case 138: {                                   /* fstatfs */
            /* 两个调用的缓冲区都在 a1：statfs(path, buf) / fstatfs(fd, buf) */
            linux_x86_statfs_t *out =
                (linux_x86_statfs_t *)(uintptr_t)linux_frame->a1;
            if (!out) return (uint64_t)(-EFAULT);
            memset(out, 0, sizeof(*out));
            uint32_t capacity = fs_capacity_bytes();
            out->f_type = 0xEF53;                     /* EXT2_SUPER_MAGIC */
            out->f_bsize = 4096;
            out->f_frsize = 4096;
            out->f_blocks = capacity / 4096;
            out->f_bfree = (capacity / 4096) / 2;
            out->f_bavail = out->f_bfree;
            out->f_files = MAX_FILES;
            out->f_ffree = MAX_FILES / 2;
            out->f_namelen = MAX_FILENAME - 1;
            return 0;
        }

        case 263: {                                   /* unlinkat */
            char path[VFS_MAX_NAME];
            int resolved = linux_resolve_at_path(
                (int)linux_frame->a0, (const char *)linux_frame->a1, path);
            if (resolved < 0) return (uint64_t)(int64_t)resolved;
            uint64_t flags = linux_frame->a2;
            if (flags & ~(uint64_t)0x200)
                return (uint64_t)(-EINVAL);
            if (!(flags & 0x200) && linux_compat_overlay_is_path(path)) {
                /* 覆盖层里的东西本来就"不存在"：解绑成不成功都当成功。只读
                 * ext2 返回 EPERM 会把上层直接打死，而这里没有真实文件可留。 */
                (void)linux_compat_shm_unlink(path);
                return 0;
            }
            return (uint64_t)linux_native_call(
                flags & 0x200 ? HBOS_SYS_RMDIR : HBOS_SYS_UNLINK,
                (uint64_t)path, 0, 0, 0, 0, 0);
        }
        case 269:                                     /* faccessat */
        case 439: {                                   /* faccessat2 */
            char path[VFS_MAX_NAME];
            int resolved = linux_resolve_at_path(
                (int)linux_frame->a0, (const char *)linux_frame->a1, path);
            if (resolved < 0) return (uint64_t)(int64_t)resolved;
            if (linux_compat_overlay_is_path(path)) {
                return linux_compat_shm_stat(path, NULL) == 0 ?
                    0 : (uint64_t)(-(errno > 0 ? errno : ENOENT));
            }
            return (uint64_t)linux_native_call(
                HBOS_SYS_ACCESS, (uint64_t)path, linux_frame->a2,
                linux_frame->a3, 0, 0, 0);
        }

        case 441: {                                   /* epoll_pwait2 */
            const linux_x86_timespec_t *timeout =
                (const linux_x86_timespec_t *)(uintptr_t)linux_frame->a3;
            int milliseconds = -1;
            if (timeout) {
                int64_t seconds = timeout->seconds;
                int64_t nanos = timeout->nanoseconds;
                if (seconds > 1000000) milliseconds = 1000000000;
                else {
                    milliseconds = (int)(seconds * 1000 +
                                         nanos / 1000000);
                    if (milliseconds < 0) milliseconds = 0;
                }
            }
            native.nr = HBOS_SYS_EPOLL_WAIT;
            native.a3 = (uint64_t)(int64_t)milliseconds;
            break;
        }

        case 434: {                                   /* pidfd_open */
            int pid = (int)linux_frame->a0;
            unsigned int flags = (unsigned int)linux_frame->a1;
            if (flags != 0) return (uint64_t)(-EINVAL);
            const task_t *target = pid > 0 ?
                task_get_by_id((uint32_t)pid) : NULL;
            if (!target) return (uint64_t)(-ESRCH);
            task_t *current = task_current();
            if (!current || !current->fd_table)
                return (uint64_t)(-ESRCH);
            for (int fd = 3; fd < POSIX_MAX_FDS; fd++) {
                fd_entry_t *entry = &current->fd_table->entries[fd];
                if (__atomic_test_and_set(&entry->used, __ATOMIC_ACQUIRE))
                    continue;
                memset((uint8_t *)entry + sizeof(entry->used), 0,
                       sizeof(*entry) - sizeof(entry->used));
                entry->used = true;
                entry->type = FD_PIDFD;
                entry->compat_id = (uint32_t)pid;
                entry->flags = O_RDONLY | O_CLOEXEC;
                linux_fdid_record(fd, "pidfd");
                return (uint64_t)fd;
            }
            return (uint64_t)(-EMFILE);
        }

        case 435:
            return linux_clone3(
                (linux_x86_syscall_return_frame_t *)linux_frame,
                (const void *)linux_frame->a0, linux_frame->a1);

        case 436: {                                   /* close_range */
            uint32_t first = (uint32_t)linux_frame->a0;
            uint32_t last = (uint32_t)linux_frame->a1;
            uint32_t flags = (uint32_t)linux_frame->a2;
            if (first > last || (flags & ~6u))
                return (uint64_t)(-EINVAL);
            task_t *current = task_current();
            if (!current || !current->fd_table)
                return (uint64_t)(-ESRCH);
            if (flags & 4u) {                         /* CLOSE_RANGE_CLOEXEC */
                if (last >= POSIX_MAX_FDS) last = POSIX_MAX_FDS - 1;
                for (uint32_t fd = first; fd <= last; fd++)
                    if (current->fd_table->entries[fd].used)
                        current->fd_table->entries[fd].flags |= O_CLOEXEC;
                return 0;
            }
            if (first >= POSIX_MAX_FDS) return 0;
            if (last >= POSIX_MAX_FDS) last = POSIX_MAX_FDS - 1;
            for (uint32_t fd = first; fd <= last; fd++) {
                if (!current->fd_table->entries[fd].used) continue;
                hbos_syscall_frame_t close_frame = *linux_frame;
                close_frame.nr = 3;
                close_frame.a0 = fd;
                (void)linux_dispatch_body(&close_frame);
            }
            return 0;
        }

        /* rseq(2)。glibc 2.35+ 在 `__libc_setup_tls` 里**每次** dlopen / exec
         * 都会调一次，按"返回 ENOSYS 就彻底关闭 rseq"处理。我们已经不再
         * 登记 rseq 特性位，所以这里返回 ENOSYS 是正确的落地（以前落到
         * default 分支，日志上看起来像"内核缺功能"）。 */
        case 334:
            return (uint64_t)(-ENOSYS);

        default:
            linux_trace_unimplemented(linux_frame->nr, linux_frame);
            return (uint64_t)(-ENOSYS);
    }
    return syscall_dispatch_frame(&native);
}

static uint64_t align_page_up(uint64_t value) {
    return (value + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
}

/* ── DRM（/dev/dri/card0）弱接口 ────────────────────────────────
 *
 * dumb buffer 的 mmap 必须映射**驱动持有的物理页**，而不是给一叠匿名清零页
 * —— 后者写上去永远到不了屏幕。这两个符号由 src/graphics/drm/ 提供强定义；
 * 没链接那个模块时这里的弱定义保证内核照常编过。 */
__attribute__((weak)) int drm_card_is_card_node(const vfs_node_t *node) {
    (void)node;
    return 0;
}
__attribute__((weak)) uint64_t drm_card_page_phys(const vfs_node_t *node,
                                                  uint64_t offset) {
    (void)node;
    (void)offset;
    return 0;
}
__attribute__((weak)) void drm_card_mmap_retain(uint64_t offset) {
    (void)offset;
}
__attribute__((weak)) void drm_card_mmap_release(uint64_t offset) {
    (void)offset;
}
__attribute__((weak)) int fbdev_is_node(vfs_node_t *node) {
    (void)node;
    return 0;
}
__attribute__((weak)) uint64_t fbdev_page_phys(vfs_node_t *node,
                                               uint64_t page_index) {
    (void)node;
    (void)page_index;
    return 0;
}

static void vm_area_drop_backing(vm_area_t *area) {
    if (!area) return;
    if (area->backing_type == VM_BACKING_MEMFD)
        linux_compat_memfd_unmap(area->backing_id);
    else if (area->backing_type == VM_BACKING_VFS_SHARED && area->backing_node)
        linux_compat_shm_unmap(area->backing_node, area->backing_offset,
                               area->end - area->start);
    else if (area->backing_type == VM_BACKING_DRM && area->backing_node &&
             drm_card_is_card_node(area->backing_node))
        drm_card_mmap_release(area->backing_offset);
}

/* Remove every VMA fragment intersecting [start,end), splitting a VMA when
 * the hole is strictly inside it.  Linux munmap accepts already-unmapped
 * pages, so absence of metadata is not an error. */
static int vm_unmap_area_range(task_mm_t *mm, uint64_t start, uint64_t end) {
    if (!mm || start >= end) return 0;

    size_t splits = 0;
    for (vm_area_t *area = mm->areas; area; area = area->next)
        if (start > area->start && end < area->end)
            splits++;

    vm_area_t *spares = NULL;
    while (splits--) {
        vm_area_t *spare = (vm_area_t *)kmalloc(sizeof(*spare));
        if (!spare) {
            while (spares) {
                vm_area_t *next = spares->next;
                kfree(spares);
                spares = next;
            }
            return -ENOMEM;
        }
        spare->next = spares;
        spares = spare;
    }

    vm_area_t **link = &mm->areas;
    while (*link) {
        vm_area_t *area = *link;
        if (end <= area->start || start >= area->end) {
            link = &area->next;
            continue;
        }
        uint64_t cut_start = start > area->start ? start : area->start;
        uint64_t cut_end = end < area->end ? end : area->end;
        size_t freed = vmm_release_range(
            cut_start, (size_t)((cut_end - cut_start) / PAGE_SIZE));
        if (freed) task_mm_rss_sub(mm, freed);

        if (cut_start == area->start && cut_end == area->end) {
            *link = area->next;
            vm_area_drop_backing(area);
            kfree(area);
        } else if (cut_start == area->start) {
            area->backing_offset += cut_end - area->start;
            area->start = cut_end;
            link = &area->next;
        } else if (cut_end == area->end) {
            area->end = cut_start;
            link = &area->next;
        } else {
            vm_area_t *right = spares;
            spares = spares->next;
            *right = *area;
            right->start = cut_end;
            right->backing_offset += cut_end - area->start;
            right->next = area->next;
            if (right->backing_type == VM_BACKING_MEMFD &&
                linux_compat_memfd_retain_map(right->backing_id) < 0) {
                kfree(right);
                while (spares) {
                    vm_area_t *next = spares->next;
                    kfree(spares);
                    spares = next;
                }
                return -EINVAL;
            }
            if (right->backing_type == VM_BACKING_DRM && right->backing_node &&
                drm_card_is_card_node(right->backing_node))
                drm_card_mmap_retain(right->backing_offset);
            area->end = cut_start;
            area->next = right;
            link = &right->next;
        }
    }
    while (spares) {
        vm_area_t *next = spares->next;
        kfree(spares);
        spares = next;
    }
    return 0;
}

static int vm_allocate_owned_pages(uint64_t address, size_t pages) {
    size_t mapped = 0;
    for (; mapped < pages; mapped++) {
        uint64_t page = address + mapped * PAGE_SIZE;
        if (!vmm_alloc_page_at(page, VMM_P | VMM_U | VMM_W)) break;
        memset((void *)(uintptr_t)page, 0, PAGE_SIZE);
    }
    if (mapped == pages) {
        task_t *cur = task_current();
        if (cur && cur->mm) task_mm_rss_add(cur->mm, pages);
        return 0;
    }
    (void)vmm_release_range(address, mapped);
    return -ENOMEM;
}

static int vm_allocate_owned_pages_huge(uint64_t address, size_t pages) {
    size_t mapped = 0;
    const uint64_t huge_bytes = 2ULL * 1024 * 1024;
    while (mapped + 512 <= pages &&
           ((address + mapped * PAGE_SIZE) & (huge_bytes - 1)) == 0) {
        uint64_t phys = pmm_alloc_aligned_blocks(512, 512);
        if (!phys) break;
        uint64_t va = address + mapped * PAGE_SIZE;
        if (vmm_map_huge_2mb(va, phys,
                             VMM_P | VMM_U | VMM_W | VMM_OWNED) != 0) {
            pmm_free_blocks(phys, 512);
            break;
        }
        memset((void *)(uintptr_t)va, 0, huge_bytes);
        mapped += 512;
    }
    for (; mapped < pages; mapped++) {
        uint64_t page = address + mapped * PAGE_SIZE;
        if (!vmm_alloc_page_at(page, VMM_P | VMM_U | VMM_W)) {
            (void)vmm_release_range(address, mapped);
            return -ENOMEM;
        }
        memset((void *)(uintptr_t)page, 0, PAGE_SIZE);
    }
    task_t *cur = task_current();
    if (cur && cur->mm) task_mm_rss_add(cur->mm, pages);
    return 0;
}

static int vm_fill_vfs_snapshot(vfs_node_t *node, uint64_t address,
                                size_t length, uint64_t file_offset) {
    if (!node || node->type != VFS_NODE_FILE) return -ENODEV;
    size_t copied = 0;
    while (copied < length && file_offset + copied < node->size) {
        size_t chunk = length - copied;
        uint64_t available = node->size - (file_offset + copied);
        if (chunk > PAGE_SIZE) chunk = PAGE_SIZE;
        if ((uint64_t)chunk > available) chunk = (size_t)available;
        int got = vfs_read(node, (uint32_t)(file_offset + copied),
                           (void *)(uintptr_t)(address + copied),
                           (uint32_t)chunk);
        if (got < 0) return -EIO;
        if ((size_t)got != chunk) return -EIO;
        copied += chunk;
    }
    return 0;
}

/* 只读文件映射的**共享**回填（Linux page cache 语义）。
 *
 * 原来只读映射（.so / .pak 等）走 vm_fill_vfs_snapshot，**每个进程各自
 * 分配一份物理页并读盘**：Chromium 有 6~7 个进程，每个都要映射几百 MB
 * 的共享库，内存被成倍放大 —— 实测 4GB guest 连映射 1.8MB 的
 * libxml2.so.2 都返回 ENOMEM，kickoff applet 加载失败、plasmashell 随后 SIGSEGV。
 *
 * 这里改为按 (node, page_index) 复用同一批物理页。任何异常都直接返回错误
 * （调用方按原来的失败路径处理），不做"失败后再退回私有快照"——
 * 因为部分页已经指向共享页，再写回私有内容会污染共享缓存。
 */
static int vm_fill_vfs_shared(vfs_node_t *node, uint64_t address,
                              size_t length, uint64_t file_offset) {
    if (!node || node->type != VFS_NODE_FILE) return -ENODEV;
    if (file_offset & (PAGE_SIZE - 1)) return -EINVAL;
    size_t pages = (length + PAGE_SIZE - 1) / PAGE_SIZE;
    uint64_t first_index = file_offset / PAGE_SIZE;
    for (size_t i = 0; i < pages; i++) {
        uint64_t va = address + i * PAGE_SIZE;
        int created = 0;
        uint64_t phys = linux_compat_shm_page(node, first_index + i,
                                              node->private_data, &created);
        if (!phys) return -ENOMEM;
        uint64_t old = vmm_get_phys(va);
        if (old == phys) continue;          /* 已经是共享页（页缓存命中） */
        if (old) vmm_release_page(va);      /* 释放刚分配的私有副本 */
        if (vmm_map_page(va, phys, VMM_P | VMM_U) != 0) return -ENOMEM;
    }
    return 0;
}

static int vm_fill_memfd_snapshot(int fd, uint64_t address,
                                  size_t length, uint64_t file_offset,
                                  uint64_t file_size) {
    size_t copy = length;
    if (file_offset >= file_size) copy = 0;
    else if ((uint64_t)copy > file_size - file_offset)
        copy = (size_t)(file_size - file_offset);
    return copy && linux_compat_memfd_read_at(
                       fd, file_offset, (void *)(uintptr_t)address, copy) < 0
        ? -(errno > 0 ? errno : EIO) : 0;
}

/* mprotect 同时承担"提交"语义：Linux 上对 PROT_NONE 预留区做
 * mprotect(RW) 只是改权限，等第一次写才分配物理页；HBOS 没有按需缺页
 * 分配，于是在这里一次性补齐该范围内的页。VMA 记录了类型，所以匿名页
 * 清零、文件页按 backing_offset 回填，语义与 mmap 时立即建页一致。 */
static int commit_and_protect_user_range(task_mm_t *mm, uint64_t address,
                                         size_t length, int protection) {
    if (!mm) return -ESRCH;
    if (!length || (address & (PAGE_SIZE - 1)) || (protection & ~0x07) ||
        address >= 0x0000800000000000ULL ||
        length > 0x0000800000000000ULL - address)
        return -EINVAL;

    uint64_t end = address + length;
    /* Split/update anonymous VMAs intersecting [address, end) so BOTH PROT_NONE->RW
     * upgrades and RW->PROT_NONE guard pages preserve lazy demand paging without
     * allocating every byte up front. */
    for (vm_area_t *area = mm->areas; area; ) {
        vm_area_t *next_area = area->next;
        if (area->backing_type == VM_BACKING_ANONYMOUS &&
            area->prot != (uint32_t)protection &&
            area->end > address && area->start < end) {
            uint64_t os = area->start > address ? area->start : address;
            uint64_t oe = area->end < end ? area->end : end;
            if (os == area->start && oe == area->end) {
                area->prot = (uint32_t)protection;
            } else if (os == area->start) {
                vm_area_t *suf = (vm_area_t *)kmalloc(sizeof(vm_area_t));
                if (suf) {
                    memset(suf, 0, sizeof(*suf));
                    suf->backing_type = VM_BACKING_ANONYMOUS;
                    suf->prot = area->prot;
                    suf->start = oe;
                    suf->end = area->end;
                    suf->next = area->next;
                    area->end = oe;
                    area->prot = (uint32_t)protection;
                    area->next = suf;
                }
            } else if (oe == area->end) {
                vm_area_t *suf = (vm_area_t *)kmalloc(sizeof(vm_area_t));
                if (suf) {
                    memset(suf, 0, sizeof(*suf));
                    suf->backing_type = VM_BACKING_ANONYMOUS;
                    suf->prot = (uint32_t)protection;
                    suf->start = os;
                    suf->end = area->end;
                    suf->next = area->next;
                    area->end = os;
                    area->next = suf;
                }
            } else {
                vm_area_t *mid = (vm_area_t *)kmalloc(sizeof(vm_area_t));
                vm_area_t *suf = (vm_area_t *)kmalloc(sizeof(vm_area_t));
                if (mid && suf) {
                    memset(mid, 0, sizeof(*mid));
                    memset(suf, 0, sizeof(*suf));
                    mid->backing_type = VM_BACKING_ANONYMOUS;
                    mid->prot = (uint32_t)protection;
                    mid->start = os;
                    mid->end = oe;
                    suf->backing_type = VM_BACKING_ANONYMOUS;
                    suf->prot = area->prot;
                    suf->start = oe;
                    suf->end = area->end;
                    suf->next = area->next;
                    mid->next = suf;
                    area->end = os;
                    area->next = mid;
                } else {
                    if (mid) kfree(mid);
                    if (suf) kfree(suf);
                }
            }
        }
        area = next_area;
    }
    for (uint64_t page = address; page < end; page += PAGE_SIZE) {
        if (vmm_get_phys(page)) continue;
        vm_area_t *area = NULL;
        for (vm_area_t *candidate = mm->areas; candidate;
             candidate = candidate->next) {
            if (page >= candidate->start && page < candidate->end) {
                area = candidate;
                break;
            }
        }
        /* 区间里出现"没有 VMA 覆盖"的页时，不要整调用失败：
         * PartitionAlloc 会 mmap(PROT_NONE) 预留一大片，再用 mprotect
         * 批量提交；批量范围里完全可能夹着没有独立 VMA 的页。以前这里
         * 直接 -ENOMEM，PA 以为提交成功、随后写进去就 SIGSEGV
         * （实测 PartitionBucket::SlowPathAlloc+0x7cf 写故障）。
         * 现在对这种页直接分配一个清零页提交，语义等同匿名内存。 */
        /* 区间里夹着"没有 VMA 覆盖"的页时跳过，而不是整调用失败，
         * 也**不要**在这里补分配物理页：PartitionAlloc 会 mprotect 一大片
         * 预留区，逐页补分配会瞬间把内存吃光（实测 6GB 仍然 OOM）。
         * 真正写入时再走缺页/COW 路径即可。 */
        if (!area) continue;
        /* memfd（共享内存）区域的页在 mmap 那一刻就由
         * linux_compat_memfd_map() 直接映射好了，这里不该再"提交"一次 ——
         * 原来一律返回 -ENOMEM，导致对共享内存段做 mprotect 必然失败，
         * Chromium 的 IPC 共享内存初始化随即报
         * "Corruption detected in shared-memory segment"。
         * 真出现空洞（不该发生）就跳过，让 mprotect 的权限变更照常生效，
         * 而不是把整段判死。 */
        if (area->backing_type == VM_BACKING_MEMFD) continue;
        if (area->backing_type == VM_BACKING_ANONYMOUS) continue;
        if (!vmm_alloc_page_at(page, VMM_P | VMM_U | VMM_W))
            return -ENOMEM;
        task_mm_rss_add(mm, 1);
        memset((void *)(uintptr_t)page, 0, PAGE_SIZE);
        if ((area->backing_type == VM_BACKING_VFS_PRIVATE ||
             area->backing_type == VM_BACKING_VFS_SHARED) &&
            area->backing_node) {
            uint64_t file_offset =
                area->backing_offset + (page - area->start);
            if (vm_fill_vfs_snapshot(area->backing_node, page, PAGE_SIZE,
                                     file_offset) < 0)
                return -EIO;
        }
    }
    /* 针对已知的 SIGSEGV 现场做定点诊断：主进程写 0x110DB95100 时页是只读的。
     * 若 mprotect 的区间覆盖这一页，把它前后权限打出来，判断是谁设成了只读。
     * 只在覆盖该页时打印，正常路径零输出。 */
    {
        const uint64_t watch = 0x110DB95100ULL & ~(uint64_t)(PAGE_SIZE - 1);
        uint64_t rstart = address & ~(uint64_t)(PAGE_SIZE - 1);
        uint64_t rend = (address + length + PAGE_SIZE - 1) &
                        ~(uint64_t)(PAGE_SIZE - 1);
        if (watch >= rstart && watch < rend) {
            console_puts("[MPROT] hit watch page addr=0x");
            trace_put_hex(address);
            console_puts(" len=0x");
            trace_put_hex(length);
            console_puts(" prot=");
            trace_put_udec((uint64_t)(unsigned)protection);
            console_puts(" before=0x");
            trace_put_hex(vmm_get_page_flags(watch));
            console_putchar('\n');
        }
    }
    return protect_user_range(address, length, protection);
}

static int map_user_heap_growth(uint64_t old_brk, uint64_t new_brk) {
    if (new_brk <= old_brk) return 0;
    if (new_brk > UINT64_MAX - (PAGE_SIZE - 1)) return -1;

    uint64_t va_start = old_brk & ~(uint64_t)(PAGE_SIZE - 1);
    uint64_t va_end = align_page_up(new_brk);
    uint64_t added = 0;
    for (uint64_t va = va_start; va < va_end; va += PAGE_SIZE) {
        if (vmm_get_phys(va)) continue;
        if (!vmm_alloc_page_at(va, VMM_P | VMM_W | VMM_U)) {
            for (uint64_t rollback = va_start;
                 rollback < va; rollback += PAGE_SIZE)
                vmm_release_page(rollback);
            return -1;
        }
        added++;
    }
    {
        task_t *cur = task_current();
        if (cur && cur->mm && added) task_mm_rss_add(cur->mm, added);
    }
    return 0;
}

static void unmap_user_heap_shrink(uint64_t old_brk, uint64_t new_brk) {
    if (new_brk >= old_brk) return;
    uint64_t release_start = align_page_up(new_brk);
    uint64_t release_end = align_page_up(old_brk);
    if (release_end > release_start) {
        size_t freed = vmm_release_range(
            release_start, (size_t)((release_end - release_start) / PAGE_SIZE));
        task_t *cur = task_current();
        if (cur && cur->mm && freed) task_mm_rss_sub(cur->mm, freed);
    }
}

static uint64_t user_sbrk(intptr_t increment) {
    task_mm_t *locked_mm __attribute__((cleanup(task_mm_unlock))) =
        task_mm_lock_current();
    task_t *cur = task_current();
    task_mm_t *mm = cur ? cur->mm : NULL;
    if (!mm || !mm->user_heap_start ||
        mm->user_heap_limit <= mm->user_heap_start)
        return (uint64_t)(-ENOMEM);

    uint64_t old_brk = mm->user_brk ? mm->user_brk : mm->user_heap_start;
    uint64_t new_brk = old_brk;

    if (increment > 0) {
        uint64_t inc = (uint64_t)increment;
        if (inc > mm->user_heap_limit - old_brk) return (uint64_t)(-ENOMEM);
        new_brk = old_brk + inc;
    } else if (increment < 0) {
        uint64_t dec = (uint64_t)(-(increment + 1)) + 1;
        if (dec > old_brk - mm->user_heap_start) return (uint64_t)(-ENOMEM);
        new_brk = old_brk - dec;
    }

    if (map_user_heap_growth(old_brk, new_brk) != 0)
        return (uint64_t)(-ENOMEM);
    unmap_user_heap_shrink(old_brk, new_brk);
    mm->user_brk = new_brk;
    return old_brk;
}

static uint64_t user_brk(uint64_t new_brk) {
    task_mm_t *locked_mm __attribute__((cleanup(task_mm_unlock))) =
        task_mm_lock_current();
    task_t *cur = task_current();
    task_mm_t *mm = cur ? cur->mm : NULL;
    if (!mm || !mm->user_heap_start ||
        mm->user_heap_limit <= mm->user_heap_start)
        return (uint64_t)(-ENOMEM);
    if (!new_brk) return mm->user_brk ? mm->user_brk : mm->user_heap_start;
    if (new_brk < mm->user_heap_start || new_brk > mm->user_heap_limit)
        return (uint64_t)(-ENOMEM);

    uint64_t old_brk = mm->user_brk ? mm->user_brk : mm->user_heap_start;
    if (map_user_heap_growth(old_brk, new_brk) != 0)
        return (uint64_t)(-ENOMEM);
    unmap_user_heap_shrink(old_brk, new_brk);
    mm->user_brk = new_brk;
    return new_brk;
}

/* /proc/<pid>/exe 是 Linux 的魔术符号链接:它指向该进程可执行文件的真实路径。
 *
 * HBOS 只在 readlink 里实现了它(src/lib/posix.c),VFS 侧并没有这个节点 ——
 * devfs_readdir 会把 "exe" 列出来(src/devfs.c),devfs_lookup 的文件分支却
 * 不含它,于是 vfs_lookup("/proc/<pid>/exe") 返回 NULL。后果是
 * execve("/proc/self/exe") 直接 ENOENT,而 Chromium 的 zygote / GPU 子进程
 * 正是靠 re-exec /proc/self/exe 起来的:base/process/launch_posix.cc 的子进程
 * 分支打 "LaunchProcess: failed to execvp:" 之后 _exit(127),父进程随即报
 * "GPU process launch failed"。
 *
 * 这里在 execve 入口按 Linux 语义把魔术链接展开成 task->exe_path。
 * 返回 1=已展开,0=不是 /proc/<pid>/exe,-1=是但它当前不可解析。
 */
static int proc_exe_resolve(const char *path, char *out, size_t out_size) {
    if (!path || !out || out_size < 2) return 0;
    if (strncmp(path, "/proc/", 6) != 0) return 0;
    const char *cursor = path + 6;
    const task_t *task;
    if (strncmp(cursor, "self/", 5) == 0) {
        task = task_current();
        cursor += 5;
    } else {
        uint32_t pid = 0;
        while (*cursor >= '0' && *cursor <= '9') {
            if (pid > 0xfffffU) return 0;
            pid = pid * 10U + (uint32_t)(*cursor - '0');
            cursor++;
        }
        if (!pid || *cursor != '/') return 0;
        task = task_get_by_id(pid);
        cursor++;
    }
    if (strcmp(cursor, "exe") != 0) return 0;
    if (!task) {
        console_puts("  [EXEC] /proc exe: no task\n");
        return -1;
    }
    if (task->state == TASK_TERMINATED) {
        console_puts("  [EXEC] /proc exe: task terminated\n");
        return -1;
    }
    if (task->exe_path[0] != '/') {
        console_puts("  [EXEC] /proc exe: exe_path invalid, id=");
        trace_put_udec((uint64_t)task->id);
        console_puts(" path='");
        for (int i = 0; i < 64 && task->exe_path[i]; i++)
            console_putchar(task->exe_path[i]);
        console_puts("'\n");
        return -1;
    }
    size_t used = 0;
    while (task->exe_path[used] && used + 1 < out_size) {
        out[used] = task->exe_path[used];
        used++;
    }
    out[used] = '\0';
    return used ? 1 : -1;
}

/**
 * 系统调用主分发函数
 * 由 interrupt_asm.asm 中的 syscall_int80_stub 调用
 *
 * @param f  系统调用帧（包含调用号和 6 个参数）
 * @return 系统调用返回值
 */
uint64_t syscall_dispatch_frame(hbos_syscall_frame_t *f) {
    if (!f) return (uint64_t)(-EFAULT);

    switch (f->nr) {
        // ============================================================
        // 文件 I/O (0-11)
        // ============================================================
        case HBOS_SYS_READ:
            /* socket 必须先分流：node 是 net_tcp_conn_t*，
             * 落到 posix write()/read() 会走 vfs_write(node->ops)。 */
            if (task_current() && (int)f->a0 >= 0 &&
                (int)f->a0 < POSIX_MAX_FDS &&
                task_current()->fd_table->entries[(int)f->a0].used &&
                task_current()->fd_table->entries[(int)f->a0].type ==
                    FD_SOCKET)
                return (uint64_t)linux_socket_io_read(
                    (int)f->a0, (void *)f->a1, (size_t)f->a2);
            if (task_current() && (int)f->a0 >= 0 &&
                (int)f->a0 < POSIX_MAX_FDS &&
                task_current()->fd_table->entries[(int)f->a0].used &&
                (task_current()->fd_table->entries[(int)f->a0].type == FD_EVENT ||
                 task_current()->fd_table->entries[(int)f->a0].type == FD_UNIX ||
                 task_current()->fd_table->entries[(int)f->a0].type == FD_MEMFD ||
                 task_current()->fd_table->entries[(int)f->a0].type == FD_INOTIFY ||
                 task_current()->fd_table->entries[(int)f->a0].type == FD_TIMER ||
                 task_current()->fd_table->entries[(int)f->a0].type == FD_SIGNALFD))
                return (uint64_t)linux_compat_read(
                    (int)f->a0, (void *)f->a1, (size_t)f->a2);
            return finish_syscall((long)read((int)f->a0, (void *)f->a1, (size_t)f->a2));

        case HBOS_SYS_WRITE:
            /* socket 必须先分流：node 是 net_tcp_conn_t*，
             * 落到 posix write()/read() 会走 vfs_write(node->ops)。 */
            if (task_current() && (int)f->a0 >= 0 &&
                (int)f->a0 < POSIX_MAX_FDS &&
                task_current()->fd_table->entries[(int)f->a0].used &&
                task_current()->fd_table->entries[(int)f->a0].type ==
                    FD_SOCKET)
                return (uint64_t)linux_socket_io_write(
                    (int)f->a0, (void *)f->a1, (size_t)f->a2);
            if (task_current() && (int)f->a0 >= 0 &&
                (int)f->a0 < POSIX_MAX_FDS &&
                task_current()->fd_table->entries[(int)f->a0].used &&
                (task_current()->fd_table->entries[(int)f->a0].type == FD_EVENT ||
                 task_current()->fd_table->entries[(int)f->a0].type == FD_UNIX ||
                 task_current()->fd_table->entries[(int)f->a0].type == FD_MEMFD ||
                 task_current()->fd_table->entries[(int)f->a0].type == FD_INOTIFY))
                return (uint64_t)linux_compat_write(
                    (int)f->a0, (const void *)f->a1, (size_t)f->a2);
            return finish_syscall((long)write((int)f->a0, (const void *)f->a1, (size_t)f->a2));

        case HBOS_SYS_OPEN: {
            /* fd 分配的**唯一出口**：open(2)、openat(257)、creat(85) 以及
             * 内核内部那些 linux_native_call(HBOS_SYS_OPEN, ...) 全都从这里
             * 出去。fd 出身记录必须挂在这里 —— 挂在某个 nr 的入口只能覆盖
             * 那一个 nr（实测 cf4：glibc 走 openat，open(2) 的记录点一次都
             * 没命中，导致 [FDID-CHAIN] 全是 (no record)）。 */
            const char *open_path = (const char *)f->a0;
            int requested = (int)f->a1;
            /* ① → ② 传递链校验：syscall 入口与这里收到的 flags 必须一致。 */
            if (g_open_entry_valid) {
                if (g_open_entry_flags != requested &&
                    g_openflags_budget > 0) {
                    g_openflags_budget--;
                    console_puts("[OPENFLAGS] REWRITTEN entry=0x");
                    trace_put_hex((uint64_t)(unsigned)g_open_entry_flags);
                    console_puts(" handed=0x");
                    trace_put_hex((uint64_t)(unsigned)requested);
                    console_puts(" path=");
                    console_puts(open_path ? open_path : "(null)");
                    console_putchar('\n');
                }
                g_open_entry_valid = 0;
            }
            if ((requested & 0x410000) == 0x410000) {
                errno = EOPNOTSUPP;
                return finish_syscall(-1);
            }
            int64_t opened = (int64_t)open(open_path, requested, (int)f->a2);
            if (opened >= 0) {
                linux_fdid_record((int)opened, "open");
                /* ② → ③ 记账校验：条目里的访问模式必须等于请求。 */
                task_t *cur = task_current();
                if (cur && cur->fd_table && opened < POSIX_MAX_FDS &&
                    cur->fd_table->entries[opened].used) {
                    int got = cur->fd_table->entries[opened].flags & O_ACCMODE;
                    if (got != (requested & O_ACCMODE) &&
                        g_openflags_budget > 0) {
                        g_openflags_budget--;
                        console_puts("[OPENFLAGS] ACCOUNT-MISMATCH fd=");
                        trace_put_udec((uint64_t)opened);
                        console_puts(" req=0x");
                        trace_put_hex((uint64_t)(unsigned)requested);
                        console_puts(" got_accmode=");
                        trace_put_udec((uint64_t)got);
                        console_puts(" path=");
                        console_puts(open_path ? open_path : "(null)");
                        console_putchar('\n');
                    }
                }
                if (open_path && !strcmp(open_path, "/dev/null")) {
                    linux_devnull_record((int)opened, requested);
                    /* 和 shm-open / shm-close 记进同一条时间线：判断"fd 号
                     * 复用"有没有发生，必须看到 shm 的关点与 /dev/null 的
                     * 开点紧挨着同一个号码。 */
                    linux_shm_trace_note("devnull", open_path, (int)opened,
                                         requested);
                }
            }
            return finish_syscall((long)opened);
        }

        case HBOS_SYS_CLOSE:
            /* close 记录必须在条目被清空之前：fd 号会被复用，
             * "关掉之后又被别人占用"是身份漂移的唯一证据。 */
            linux_fdid_close((int)f->a0);
            (void)linux_compat_close((int)f->a0);
            return finish_syscall((long)close((int)f->a0));

        case HBOS_SYS_LSEEK: {
            int fd = (int)f->a0;
            task_t *current = task_current();
            if (current && current->fd_table && fd >= 0 &&
                fd < POSIX_MAX_FDS &&
                current->fd_table->entries[fd].used &&
                current->fd_table->entries[fd].type == FD_INOTIFY)
                return (uint64_t)(-ESPIPE);
            if (current && current->fd_table && fd >= 0 &&
                fd < POSIX_MAX_FDS &&
                current->fd_table->entries[fd].used &&
                current->fd_table->entries[fd].type == FD_MEMFD) {
                uint64_t size;
                if (linux_compat_memfd_size(fd, &size) < 0)
                    return (uint64_t)(-EBADF);
                fd_entry_t *entry = &current->fd_table->entries[fd];
                int64_t base = (int)f->a2 == SEEK_SET ? 0 :
                    ((int)f->a2 == SEEK_CUR ? entry->offset :
                     ((int)f->a2 == SEEK_END ? (int64_t)size : -1));
                if (base < 0) return (uint64_t)(-EINVAL);
                int64_t next = base + (int64_t)f->a1;
                if (next < 0 || (uint64_t)next > size)
                    return (uint64_t)(-EINVAL);
                entry->offset = (uint32_t)next;
                return (uint64_t)next;
            }
            return finish_syscall((long)lseek((int)f->a0, (off_t)f->a1, (int)f->a2));
        }

        case HBOS_SYS_FSTAT: {
            int fd = (int)f->a0;
            task_t *current = task_current();
            if (current && current->fd_table && fd >= 0 &&
                fd < POSIX_MAX_FDS &&
                current->fd_table->entries[fd].used &&
                current->fd_table->entries[fd].type == FD_INOTIFY) {
                struct stat *output = (struct stat *)f->a1;
                if (!output) return (uint64_t)(-EFAULT);
                memset(output, 0, sizeof(*output));
                output->st_dev = 4;
                output->st_ino = (ino_t)(
                    current->fd_table->entries[fd].compat_id + 1);
                output->st_mode = S_IFREG | S_IRUSR | S_IWUSR;
                output->st_nlink = 1;
                return 0;
            }
            if (current && current->fd_table && fd >= 0 &&
                fd < POSIX_MAX_FDS &&
                current->fd_table->entries[fd].used &&
                current->fd_table->entries[fd].type == FD_MEMFD) {
                struct stat *output = (struct stat *)f->a1;
                uint64_t size;
                if (!output) return (uint64_t)(-EFAULT);
                if (linux_compat_memfd_size(fd, &size) < 0)
                    return (uint64_t)(-EBADF);
                memset(output, 0, sizeof(*output));
                output->st_dev = 3;
                output->st_ino = (ino_t)(current->fd_table->entries[fd].compat_id + 1);
                output->st_mode = S_IFREG | S_IRUSR | S_IWUSR;
                output->st_nlink = 1;
                output->st_size = (off_t)size;
                return 0;
            }
            return finish_syscall((long)fstat((int)f->a0, (struct stat *)f->a1));
        }

        case HBOS_SYS_STAT:
            return finish_syscall((long)(f->a2 ?
                lstat((const char *)f->a0, (struct stat *)f->a1) :
                stat((const char *)f->a0, (struct stat *)f->a1)));

        case HBOS_SYS_UNLINK:
            return finish_syscall((long)unlink((const char *)f->a0));

        case HBOS_SYS_ISATTY:
            return finish_syscall((long)isatty((int)f->a0));

        case HBOS_SYS_GETPID:
            return (uint64_t)getpid();

        case HBOS_SYS_SBRK:
            return user_sbrk((intptr_t)f->a0);

        case HBOS_SYS_EXIT: {
            // 实际终止当前任务
            int status = (int)f->a0;
            task_set_exit_status(status);
            task_exit();
            return 0;  // 不会到达这里
        }

        // ============================================================
        // 进程控制 (12-14)
        // ============================================================
        case HBOS_SYS_GETPPID:
            return (uint64_t)getppid();

        case HBOS_SYS_SLEEP:
            return finish_syscall((long)sleep((unsigned int)f->a0));

        case HBOS_SYS_USLEEP:
            return finish_syscall((long)usleep((useconds_t)f->a0));

        // ============================================================
        // 系统信息 (15-16)
        // ============================================================
        case HBOS_SYS_UNAME: {
            // uname: 返回系统信息到 utsname 结构
            // 结构定义在 sys/utsname.h 中
            struct utsname {
                char sysname[65];
                char nodename[65];
                char release[65];
                char version[65];
                char machine[65];
            };
            struct utsname *buf = (struct utsname *)f->a0;
            if (!buf) return (uint64_t)(-EFAULT);
            memset(buf, 0, sizeof(struct utsname));
            memcpy(buf->sysname, "HBOS", 5);
            memcpy(buf->nodename, "hbos", 5);
            {
                const char *rel = HBOS_VERSION_REL;
                const char *ver = "HBOS " HBOS_VERSION_REL;
                memcpy(buf->release, rel, strlen(rel) + 1);
                memcpy(buf->version, ver, strlen(ver) + 1);
            }
            memcpy(buf->machine, "x86_64", 7);
            return 0;
        }

        case HBOS_SYS_STATFS:
        case HBOS_SYS_FSTATFS: {
            /* Linux x86-64 struct statfs：12 个 long + 4 long spare = 128 字节 */
            long *buf = (long *)f->a1;
            if (!buf) return (uint64_t)(-EFAULT);
            memset(buf, 0, 128);
            buf[0] = 0x01021994L;      /* RAMFS_MAGIC */
            buf[1] = 4096;             /* f_bsize */
            buf[2] = 65536;            /* f_blocks (256MB) */
            buf[3] = 65536;            /* f_bfree */
            buf[4] = 65536;            /* f_bavail */
            buf[8] = 255;              /* f_namelen */
            return 0;
        }

        case HBOS_SYS_SIGNALFD:
            return finish_syscall(linux_compat_signalfd(
                (int)f->a0, (const void *)f->a1, (int)f->a3));

        case HBOS_SYS_SCHED_GETAFFINITY: {
            int pid = (int)f->a0;
            size_t len = (size_t)f->a1;
            unsigned long *mask = (unsigned long *)f->a2;
            if (!mask || !len) return (uint64_t)(-EINVAL);
            if (pid != 0) return (uint64_t)(-ESRCH);
            extern int smp_cpu_count(void);
            int ncpu = smp_cpu_count();
            if (ncpu < 1) ncpu = 1;
            memset(mask, 0, len);
            for (int i = 0; i < ncpu; i++) {
                if ((size_t)(i / (int)(sizeof(long) * 8)) * sizeof(long) < len)
                    mask[i / (int)(sizeof(long) * 8)] |=
                        1UL << (i % (int)(sizeof(long) * 8));
            }
            return (uint64_t)(len < (size_t)sizeof(long) * 8 ? len : (size_t)sizeof(long) * 8);
        }

        case HBOS_SYS_GETTOD: {
            struct timeval {
                uint64_t tv_sec;
                uint64_t tv_usec;
            };
            struct timeval *tv = (struct timeval *)f->a0;
            if (!tv) return (uint64_t)(-EFAULT);
            linux_x86_timespec_t now;
            int result = linux_clock_now(0, &now);
            if (result < 0) return (uint64_t)(int64_t)result;
            tv->tv_sec = (uint64_t)now.seconds;
            tv->tv_usec = (uint64_t)now.nanoseconds / 1000ULL;
            return 0;
        }

        // ============================================================
        // 文件系统扩展 (17-22)
        // ============================================================
        case HBOS_SYS_ACCESS: {
            return finish_syscall((long)access((const char *)f->a0, (int)f->a1));
        }

        case HBOS_SYS_FTRUNCATE: {
            int fd = (int)f->a0;
            task_t *current = task_current();
            if (current && current->fd_table && fd >= 0 &&
                fd < POSIX_MAX_FDS &&
                current->fd_table->entries[fd].used &&
                current->fd_table->entries[fd].type == FD_MEMFD) {
                int result = linux_compat_memfd_truncate(fd, f->a1);
                return result < 0
                    ? (uint64_t)(-(errno > 0 ? errno : EINVAL)) : 0;
            }
            return finish_syscall((long)ftruncate((int)f->a0, (off_t)f->a1));
        }

        case HBOS_SYS_MKDIR: {
            return finish_syscall((long)mkdir((const char *)f->a0, (mode_t)f->a1));
        }

        case HBOS_SYS_RMDIR: {
            return finish_syscall((long)rmdir((const char *)f->a0));
        }

        case HBOS_SYS_GETCWD: {
            char *buf = (char *)f->a0;
            size_t size = (size_t)f->a1;
            char *ret = getcwd(buf, size);
            /* 诊断：Chromium 的 PathService 取 DIR_CURRENT 失败时报
             * path_service.cc:264，需要确认这条 syscall 到底有没有被调、
             * 返回了什么。预算有限，打十几条就停。 */
            if (g_getcwd_dbg > 0) {
                g_getcwd_dbg--;
                console_puts("[GETCWD] size=");
                trace_put_udec((uint64_t)size);
                console_puts(" ret=");
                console_puts(ret ? ret : "(null)");
                console_putchar('\n');
            }
            if (!ret) return (uint64_t)(-(int64_t)errno);
            return (uint64_t)strlen(ret);
        }

        case HBOS_SYS_CHDIR: {
            return finish_syscall((long)chdir((const char *)f->a0));
        }

        // ============================================================
        // 文件描述符操作和时间 (23-26)
        // ============================================================
        case HBOS_SYS_DUP: {
            int oldfd = (int)f->a0;
            if (oldfd < 0 || oldfd >= POSIX_MAX_FDS)
                return (uint64_t)(-EBADF);
            task_t *cur = task_current();
            if (!cur || !cur->fd_table->entries[oldfd].used)
                return (uint64_t)(-EBADF);
            int newfd = -1;
            for (int i = 0; i < POSIX_MAX_FDS; i++) {
                if (!__atomic_test_and_set(&cur->fd_table->entries[i].used, __ATOMIC_ACQUIRE)) { newfd = i; break; }
            }
            if (newfd < 0) return (uint64_t)(-EMFILE);
            cur->fd_table->entries[newfd] = cur->fd_table->entries[oldfd];
            /* dup(2) 与 dup2(2) 一样**清掉**新 fd 的 FD_CLOEXEC（Linux
             * 语义，实测确认）。留着的话 shell/子进程 exec 后这条 fd 就
             * 没了 —— 见 HBOS_SYS_DUP2 那段注释里的 Konsole 终端案例。 */
            cur->fd_table->entries[newfd].flags &= ~O_CLOEXEC;
            linux_compat_retain(newfd);
            linux_fdid_record(newfd, "dup2");
            return (uint64_t)newfd;
        }

        case HBOS_SYS_GETEUID:
            return (uint64_t)geteuid();

        case HBOS_SYS_GETEGID:
            return (uint64_t)getegid();

        case HBOS_SYS_GETTID:
            // gettid: 返回线程 ID（当前 = 任务 ID）
            return (uint64_t)task_get_id();

        // ============================================================
        // 文件描述符操作扩展 (27-31)
        // ============================================================
        case HBOS_SYS_DUP2: {
            int oldfd = (int)f->a0;
            int newfd = (int)f->a1;
            if (oldfd < 0 || newfd < 0 || oldfd >= POSIX_MAX_FDS || newfd >= POSIX_MAX_FDS)
                return (uint64_t)(-EBADF);
            task_t *cur = task_current();
            if (!cur || !cur->fd_table->entries[oldfd].used)
                return (uint64_t)(-EBADF);
            if (oldfd == newfd) return (uint64_t)newfd;
            /* dup2 是 fd 号码"被顶掉"的唯一途径：Chromium 建子进程时先按
             * fds_to_remap 把要传的 fd 搬到目标号码，再把 /dev/null 铺到所有
             * "多余"的号码上；两边顺序一乱，共享内存 fd 就被 /dev/null 顶掉，
             * 但调用方手里还是那个号码 —— 这就是 renderer 里
             * int3 的来源。把"源路径 / 目标路径 涉及 shm 或 /dev/null"的
             * dup2 记进同一条时间线，好和 shm-open/close 对齐。 */
            {
                const fd_entry_t *src = &cur->fd_table->entries[oldfd];
                const fd_entry_t *dst = &cur->fd_table->entries[newfd];
                int src_interesting =
                    !strncmp(src->path, "/dev/shm/", 9) ||
                    !strcmp(src->path, "/dev/null");
                int dst_interesting =
                    dst->used && !strncmp(dst->path, "/dev/shm/", 9);
                if (dst_interesting || (src_interesting && newfd < 16)) {
                    linux_shm_trace_dup2(oldfd, newfd, src->path, src->flags);
                    /* 被顶掉的是谁，单独记一条。 */
                    if (dst_interesting)
                        linux_shm_trace_note("dup2hit", dst->path, newfd,
                                             src->flags);
                }
            }
            if (cur->fd_table->entries[newfd].used) {
                (void)linux_compat_close(newfd);
                close(newfd);
            }
            cur->fd_table->entries[newfd] = cur->fd_table->entries[oldfd];
            linux_compat_retain(newfd);
            /* dup2 **清掉**目标条目的 FD_CLOEXEC（Linux 语义，实测确认：
             * dup2 之后目标的 F_GETFD 恒为 0）。
             *
             * 这条是 Konsole 终端空白的直接原因。KDE 的 KPty::open() 在
             * openpty() 之后立刻对 master 和 slave 各做一次
             * fcntl(fd, F_SETFD, FD_CLOEXEC)，随后 KPtyProcess 在子进程里
             * 用 dup2(slave, 0/1/2) 把 slave 铺到标准输入输出上。
             * 原来 dup2 把 flags 原样复制（连 O_CLOEXEC 一起），于是
             * execve(/usr/bin/bash) 时 task_exec_inherit() 按 O_CLOEXEC
             * 关闭条目 —— fd 0/1/2 全被关掉，子进程的 bash 拿到的标准输入
             * 输出是空的：
             *   bash: cannot set terminal process group (46): Bad file descriptor
             *   bash: no job control in this shell
             *   [FDERR] nr=72 fd=0 cmd=3 arg=0 ret=-9        (EBADF)
             * 而且 posix write() 在 fd 1 未占用时会退回 console_write，
             * 所以提示符跑到了串口上，Konsole 窗口里一片空白。 */
            cur->fd_table->entries[newfd].flags &= ~O_CLOEXEC;
            return (uint64_t)newfd;
        }

        case HBOS_SYS_PIPE: {
            int *pipefd = (int *)f->a0;
            if (!pipefd) return (uint64_t)(-EFAULT);
            extern int pipe(int pipefd[2]);
            int ret = pipe(pipefd);
            if (ret < 0) return (uint64_t)(-errno);
            return 0;
        }

        case HBOS_SYS_FCNTL: {
            int fd = (int)f->a0;
            int cmd = (int)f->a1;
            long arg = (long)f->a2;
            if (fd < 0 || fd >= POSIX_MAX_FDS)
                return (uint64_t)(-EBADF);
            task_t *cur = task_current();
            if (!cur) return (uint64_t)(-EBADF);
            if (!cur->fd_table->entries[fd].used) {
                if (fd >= 0 && fd <= 2) {
                    if (cmd == 0) return 2; /* F_GETFL -> O_RDWR */
                    return 0;
                }
                return (uint64_t)(-EBADF);
            }
            switch (cmd) {
                case 0:   /* F_GETFL：只返回状态位，语义与 linux_fcntl 一致 */
                    {
                        int fl = fd_getfl_flags(
                            cur->fd_table->entries[fd].flags);
                        linux_getfl_trace_record(fd, fl, -1);
                        return (uint64_t)(unsigned)fl;
                    }
                case 1:   /* F_SETFL：只改可改的状态位，**不能动访问模式**。
                          * Linux 的 F_SETFL 不允许改 O_RDONLY/O_WRONLY/
                          * O_RDWR；原来这里整个 flags 被替换，调用方
                          * 传 O_NONBLOCK 就把访问模式抹成 0，
                          * 后续 base::File 再校验 F_GETFL 就对不上了。 */
                    cur->fd_table->entries[fd].flags =
                        fd_setfl_apply(cur->fd_table->entries[fd].flags,
                                       (int)arg);
                    return 0;
                case 2:   cur->fd_table->entries[fd].flags |= (int)arg; return 0;
                case 3:   cur->fd_table->entries[fd].flags &= ~(int)arg; return 0;
                default:  return (uint64_t)(-EINVAL);
            }
        }

        case HBOS_SYS_IOCTL: {
            int fd = (int)f->a0;
            if (fd < 0 || fd >= POSIX_MAX_FDS)
                return (uint64_t)(-EBADF);
            task_t *cur = task_current();
            if (!cur) return (uint64_t)(-EBADF);
            fd_entry_t *ie = &cur->fd_table->entries[fd];
            if (!ie->used) {
                if (fd <= 2) return (uint64_t)(long)tty_ioctl(0, (uint32_t)f->a1, (void *)f->a2);
                return (uint64_t)(-EBADF);
            }
            if ((uint32_t)f->a1 == 0x5421 /* FIONBIO */) {
                if (!f->a2) return (uint64_t)(-EFAULT);
                if (*(int *)f->a2) ie->flags |= O_NONBLOCK; else ie->flags &= ~O_NONBLOCK;
                return 0;
            }
            if ((uint32_t)f->a1 == 0x5452 /* FIOASYNC */) {
                if (!f->a2) return (uint64_t)(-EFAULT);
                return 0;
            }
            if (ie->type == FD_FILE && ie->node && ie->node->ops && ie->node->ops->ioctl) {
                int io_rc = ie->node->ops->ioctl(ie->node, (uint32_t)f->a1, (void *)f->a2);
                if (io_rc < 0 && drm_card_is_card_node(ie->node)) {
                    static unsigned drm_log_budget = 24;
                    if (drm_log_budget) {
                        drm_log_budget--;
                        console_puts("[DRM-IOCTL-FAIL] cmd=0x");
                        trace_put_hex((uint64_t)(uint32_t)f->a1);
                        console_puts(" nr=0x");
                        trace_put_hex((uint64_t)((uint32_t)f->a1 & 0xffu));
                        console_puts(" rc=-");
                        trace_put_udec((uint64_t)(-(int64_t)io_rc));
                        console_putchar('\n');
                    }
                }
                return (uint64_t)(long)io_rc;
            }
            return (uint64_t)(-ENOTTY);
        }

        case HBOS_SYS_READLINK: {
            return finish_syscall((long)readlink(
                (const char *)f->a0, (char *)f->a1, (size_t)f->a2));
        }

        // ============================================================
        // 进程管理扩展 (32-38)
        // ============================================================
        case HBOS_SYS_FORK: {
            int pid = task_fork();
            if (pid < 0) return (uint64_t)(-EAGAIN);
            return (uint64_t)pid;
        }

        case HBOS_SYS_EXECVE: {
            const char *path = (const char *)f->a0;
            char *const *argv = (char *const *)f->a1;
            char *const *envp = (char *const *)f->a2;
            if (!path) return (uint64_t)(-EFAULT);
            /* execve 是"fork → exec"那段路的终点，也是 zygote 握手能
             * 成功的前提。带上 pid 和 tick，才能把它和 fork 那一行对上：
             * 如果 fork 之后一直没等到这条 execve，说明子进程在半路。 */
            console_puts("[EXEC] pid=");
            trace_put_udec((uint64_t)(task_current() ? task_current()->id : 0));
            console_puts(" t=");
            trace_put_udec(pit_get_ticks());
            console_puts(" path=");
            if ((uint64_t)(uintptr_t)path < 0x0000800000000000ULL &&
                vmm_get_phys((uint64_t)(uintptr_t)path & ~0xfffULL)) {
                for (int i = 0; i < 96; i++) {
                    char c = *(volatile char *)(uintptr_t)(path + i);
                    if (!c) break;
                    console_putchar((c >= 0x20 && c < 0x7f) ? c : '.');
                }
            }
            console_putchar('\n');
            /* /proc/<pid>/exe 是魔术符号链接:Linux 的 execve 会跟着它走到
             * 真实文件。HBOS 的 VFS 里没有这个节点(见 proc_exe_resolve),
             * 不展开就是 ENOENT —— Chromium 的 zygote / GPU 子进程正是靠
             * re-exec /proc/self/exe 起来的。 */
            char resolved_exe[128];
            const char *exec_target = path;
            if (proc_exe_resolve(path, resolved_exe,
                                 sizeof(resolved_exe)) > 0) {
                exec_target = resolved_exe;
                console_puts("  [EXEC] /proc exe -> ");
                for (int i = 0; resolved_exe[i] && i < 120; i++)
                    console_putchar(resolved_exe[i]);
                console_putchar('\n');
            }
            vfs_node_t *node = vfs_lookup(exec_target);
            if (!node) return (uint64_t)(-ENOENT);
            if (node->type != VFS_NODE_FILE) return (uint64_t)(-EACCES);

            /* Linux execve dispatches a text file beginning with #! through
             * its interpreter.  The KDE image uses this for fastfetch,
             * neofetch and the session scripts. */
            {
                uint8_t header[256];
                int header_size = vfs_read(node, 0, header, sizeof(header) - 1);
                if (header_size >= 2 && header[0] == '#' && header[1] == '!') {
                    header[header_size] = '\0';
                    char *line = (char *)header + 2;
                    while (*line == ' ' || *line == '\t') line++;
                    char *end = line;
                    while (*end && *end != '\n' && *end != '\r' &&
                           *end != ' ' && *end != '\t') end++;
                    char saved = *end;
                    *end = '\0';
                    char interpreter_path[128];
                    size_t interpreter_length = strlen(line);
                    if (!interpreter_length || interpreter_length >= sizeof(interpreter_path))
                        return (uint64_t)(-ENOEXEC);
                    memcpy(interpreter_path, line, interpreter_length + 1);
                    *end = saved;
                    char *optional = end;
                    while (*optional == ' ' || *optional == '\t') optional++;
                    char *optional_end = optional;
                    while (*optional_end && *optional_end != '\n' &&
                           *optional_end != '\r' && *optional_end != ' ' &&
                           *optional_end != '\t') optional_end++;
                    *optional_end = '\0';
                    vfs_node_t *interpreter = vfs_lookup(interpreter_path);
                    if (!interpreter || interpreter->type != VFS_NODE_FILE)
                        return (uint64_t)(-ENOENT);
                    return (uint64_t)(int64_t)elf64_load_vfs_and_exec_script(
                        interpreter, interpreter_path,
                        optional[0] ? optional : NULL, exec_target,
                        argv, envp);
                }
            }
            /* 把绝对路径交给 loader：/proc/<pid>/exe 需要它，Chromium
             * 靠 dirname(readlink(...)) 找 icudtl.dat / *.pak。 */
            /* 必须传**展开后**的路径:传字面量 "/proc/self/exe" 会让新进程的
             * exe_path 记成那个字符串,它自己再 readlink 拿到的还是
             * "/proc/self/exe",dirname 得到 /proc/self,icudtl.dat 与
             * *.pak 全部 ENOENT。 */
            elf_set_exec_path(exec_target);
            /* 严格优先级队列下，epoll_wait/poll 轮询通过 task_yield() 让出 CPU，
             * 若把合成器放到更高严格优先级会饿死低优先级进程。因此所有交互进程保持
             * prio 0 公平轮转，输入流畅度由 hbos_wl_fb 去串口刷屏 + 合批保障。 */
            {
                extern void task_set_priority(task_t *, uint8_t);
                extern task_t *task_current(void);
                task_t *cur = task_current();
                if (cur && cur->prio != 0) task_set_priority(cur, 0);
            }
            int ret = elf64_load_vfs_and_exec(node, argv, envp);
            if (ret < 0) {
                /* 走到这里说明文件找到了、但加载失败（缺段/缺解释器/栈布局
                 * 放不下…）。不打印的话子进程就"静默消失"，父进程只看到
                 * "GPU process launch failed"，根本不知道是加载失败。 */
                console_puts("  [EXEC] load failed ret=");
                trace_put_udec((uint64_t)(int64_t)ret);
                console_puts(" path=");
                for (int i = 0; exec_target[i] && i < 96; i++)
                    console_putchar(exec_target[i]);
                console_puts(" reason=");
                console_puts(elf64_last_error());
                console_putchar('\n');
                return (uint64_t)(-ENOEXEC);
            }
            return 0;
        }

        case HBOS_SYS_WAITPID: {
            pid_t pid = (pid_t)f->a0;
            int *status = (int *)f->a1;
            int options = (int)f->a2;
            /* 先把调用者的地址空间钉住：task_wait / task_yield 会让出 CPU，
             * 期间别的任务可能切过 CR3。回来时如果 CR3 不是发起者的，
             * 后面那几处 `*status = ...` 就会往别人的地址空间里写 —— 命中
             * 未映射的页时表现为内核 GPF（实测 rip 落在 mov %eax,(%rbp)，
             * err=0）。Linux 里 wait4 的 status 一定写回调用者自己。 */
            task_t *caller = task_current();
            uint64_t caller_pml4 =
                caller && caller->mm ? caller->mm->pml4_phys : 0;
            if (status && caller_pml4 &&
                !linux_user_range_writable((uint64_t)(uintptr_t)status,
                                           sizeof(int)))
                return (uint64_t)(-EFAULT);
            int wst = 0;
            uint32_t reaped_pid = 0;
            int ret = task_wait_child((int32_t)pid, options, &wst, &reaped_pid);
            if (ret < 0) return (uint64_t)(-ECHILD);
            if (caller_pml4 && vmm_get_pml4() != caller_pml4)
                vmm_set_pml4(caller_pml4);
            if (reaped_pid == 0) return 0;
            if (status) *status = wst;
            return (uint64_t)reaped_pid;
        }

        case HBOS_SYS_KILL: {
            pid_t pid = (pid_t)f->a0;
            int sig = (int)f->a1;
            if (pid <= 0 && sig > 0) {
                uint32_t pg = pid == 0 ? (uint32_t)task_getpgid(0) : (uint32_t)(-pid);
                if (pid == -1) return (uint64_t)(-ESRCH);
                return task_kill_pgrp(pg, sig) > 0 ? 0 : (uint64_t)(-ESRCH);
            }
            if (pid <= 0) return (uint64_t)(-ESRCH);
            if (task_kill((uint32_t)pid, sig) < 0)
                return (uint64_t)(-ESRCH);
            return 0;
        }

        case HBOS_SYS_GETUID:
            return (uint64_t)getuid();

        case HBOS_SYS_GETGID:
            return (uint64_t)getgid();

        case HBOS_SYS_SETUID:
            return finish_syscall((long)setuid((uid_t)f->a0));

        // ============================================================
        // 信号处理 (39-42)
        // ============================================================
        case HBOS_SYS_SIGNAL: {
            int sig = (int)f->a0;
            void (*handler)(int) = (void (*)(int))f->a1;
            if (sig <= 0 || sig >= _NSIG) {
                errno = EINVAL;
                return (uint64_t)(-EINVAL);
            }
            task_t *cur = task_current();
            if (!cur) return (uint64_t)(-ESRCH);
            void (*old)(int) = cur->sig_handler[sig];
            cur->sig_handler[sig] = handler;
            return (uint64_t)(uintptr_t)old;
        }

        case HBOS_SYS_SIGACTION: {
            int sig = (int)f->a0;
            void (*handler)(int) = (void (*)(int))f->a1;
            if (sig <= 0 || sig >= _NSIG) {
                errno = EINVAL;
                return (uint64_t)(-EINVAL);
            }
            task_t *cur = task_current();
            if (!cur) return (uint64_t)(-ESRCH);
            void (*old)(int) = cur->sig_handler[sig];
            cur->sig_handler[sig] = handler;
            void **oact = (void **)f->a2;
            if (oact) *oact = (void *)old;
            return 0;
        }

        case HBOS_SYS_SIGPROCMASK: {
            int how = (int)f->a0;
            const sigset_t *set = (const sigset_t *)f->a1;
            sigset_t *old_set = (sigset_t *)f->a2;
            size_t set_size = (size_t)f->a3;
            if (set_size && set_size != sizeof(sigset_t))
                return (uint64_t)(-EINVAL);
            if (how != SIG_BLOCK && how != SIG_UNBLOCK &&
                how != SIG_SETMASK)
                return (uint64_t)(-EINVAL);
            task_t *current = task_current();
            if (!current) return (uint64_t)(-ESRCH);
            if (old_set) *old_set = current->sig_blocked;
            if (set) {
                if (how == SIG_BLOCK)
                    current->sig_blocked.sig[0] |= set->sig[0];
                else if (how == SIG_UNBLOCK)
                    current->sig_blocked.sig[0] &= ~set->sig[0];
                else
                    current->sig_blocked = *set;
                /* SIGKILL and SIGSTOP can never be blocked. */
                current->sig_blocked.sig[0] &=
                    ~((1ULL << (SIGKILL - 1)) |
                      (1ULL << (SIGSTOP - 1)));
            }
            return 0;
        }

        case HBOS_SYS_PAUSE: {
            return (uint64_t)(-EINTR);
        }

        // ============================================================
        // 内存管理 (43-47)
        // ============================================================
        case HBOS_SYS_MMAP: {
            task_mm_t *locked_mm __attribute__((cleanup(task_mm_unlock))) =
                task_mm_lock_current();
            void *addr = (void *)f->a0;
            size_t len = (size_t)f->a1;
            int prot = (int)f->a2;
            int flags = (int)f->a3;
            int fd = (int)f->a4;
            off_t off = (off_t)f->a5;
            if (len == 0) {
                /* 申请 0 字节通常意味着调用方 fstat 拿到的 size 是 0 */
                console_puts("[MMAP] fail len=0 fd=");
                trace_put_udec((uint64_t)(unsigned)fd);
                console_puts(" flags=");
                trace_put_hex((uint64_t)(unsigned)flags);
                console_putchar('\n');
                return (uint64_t)(-EINVAL);
            }
            int mapping_kind = flags & 0x03;
            if (mapping_kind != 0x01 && mapping_kind != 0x02) {
                console_puts("[MMAP] fail bad kind fd=");
                trace_put_udec((uint64_t)(unsigned)fd);
                console_puts(" flags=");
                trace_put_hex((uint64_t)(unsigned)flags);
                console_putchar('\n');
                return (uint64_t)(-EINVAL);
            }
            if (off < 0 || ((uint64_t)off & (PAGE_SIZE - 1))) {
                console_puts("[MMAP] fail bad off fd=");
                trace_put_udec((uint64_t)(unsigned)fd);
                console_puts(" off=");
                trace_put_udec((uint64_t)off);
                console_putchar('\n');
                return (uint64_t)(-EINVAL);
            }
            if (len > UINT64_MAX - (PAGE_SIZE - 1))
                return (uint64_t)(-ENOMEM);
            size_t pages = (len + PAGE_SIZE - 1) / PAGE_SIZE;
            uint64_t span = (uint64_t)pages * PAGE_SIZE;
            void *p = addr;
            int fixed_noreplace = flags & 0x100000;
            int fixed = (flags & 0x10) && !fixed_noreplace;
            if ((fixed || fixed_noreplace) &&
                (!p || ((uint64_t)p & (PAGE_SIZE - 1))))
                return (uint64_t)(-EINVAL);
            if (p && !fixed && !fixed_noreplace)
                p = (void *)((uint64_t)p & ~(uint64_t)(PAGE_SIZE - 1));
            if (p && ((uint64_t)p >= 0x0000800000000000ULL ||
                      span > 0x0000800000000000ULL - (uint64_t)p))
                return (uint64_t)(-ENOMEM);
            task_t *va_owner = task_current();
            int anonymous = (flags & 0x20) != 0;
            int reserve_only = (prot == 0);
            int want_huge = (anonymous && mapping_kind == 0x02 &&
                             !fixed && !fixed_noreplace &&
                             !reserve_only && pages >= 17408);
            if (p && !fixed && !fixed_noreplace) {
                if (!linux_va_range_free(va_owner, (uint64_t)p, pages))
                    p = NULL;
            }
            if (!p) {
                uint64_t align = want_huge ? (2ULL * 1024 * 1024) : PAGE_SIZE;
                uint64_t hole = linux_va_find_free_aligned(
                    va_owner, pages, 0x0000200000000000ULL, align);
                if (hole) p = (void *)hole;
            }
            if (!p) return (uint64_t)(-ENOMEM);
            if (fixed_noreplace) {
                if (!linux_va_range_free(va_owner, (uint64_t)p, pages))
                    return (uint64_t)(-EEXIST);
            }
            task_t *cur = task_current();
            if (!cur || !cur->mm) return (uint64_t)(-ESRCH);
            fd_entry_t *mapping_entry = NULL;
            uint64_t mapping_file_size = 0;

            /* PROT_NONE 是"预留地址空间"，不是"立刻占满物理内存"。
             *
             * Chromium 的 PartitionAlloc 启动时先 mmap(NULL, 32 GiB,
             * PROT_NONE) 划出虚拟地址池，再用 mprotect(PROT_READ|WRITE)
             * 按需提交。Linux 对这种预留不消耗任何物理页；我们原来对
             * 每一页都 vmm_alloc_page_at()，32 GiB 必然 ENOMEM，随后
             * Chromium 的 CHECK 失败 → int3。
             *
             * 这里对 prot==0 只登记 VMA、不碰物理页；真正提交发生在
             * mprotect（见 commit_and_protect_user_range）。 */
            if (!anonymous) {
                if (fd < 0 || fd >= POSIX_MAX_FDS || !cur->fd_table ||
                    !cur->fd_table->entries[fd].used) {
                    mmap_log_failure(fd, len, prot, flags, (uint64_t)off, 0,
                                     -EBADF);
                    return (uint64_t)(-EBADF);
                }
                mapping_entry = &cur->fd_table->entries[fd];
                if (mapping_entry->type == FD_MEMFD) {
                    if (linux_compat_memfd_size(fd, &mapping_file_size) < 0) {
                        mmap_log_failure(fd, len, prot, flags, (uint64_t)off,
                                         0, -EBADF);
                        return (uint64_t)(-EBADF);
                    }
                } else if (mapping_entry->type == FD_FILE) {
                    /* 普通文件：节点可能尚未物化（node==NULL）或不是普通文件，
                     * 都按"大小为 0 的文件"处理 —— Linux 允许 mmap 一个空文件，
                     * 访问时才 SIGBUS。Chromium 的共享内存是"先 mmap 再
                     * ftruncate"，这里若返回 ENODEV 会把 ipcz/统一共享内存
                     * 直接打断（实测 GPU 子进程随后在
                     * ipcz::Router::MergeRoute 里写故障崩溃）。 */
                    mapping_file_size = (mapping_entry->node &&
                                         mapping_entry->node->type ==
                                             VFS_NODE_FILE)
                                            ? mapping_entry->node->size : 0;
                } else {
                    mmap_log_failure(fd, len, prot, flags, (uint64_t)off, 0,
                                     -ENODEV);
                    console_puts("  (fd type=");
                    trace_put_udec((uint64_t)mapping_entry->type);
                    console_puts(")\n");
                    return (uint64_t)(-ENODEV);
                }
                int is_drm_or_fb = mapping_entry->node &&
                    (drm_card_is_card_node(mapping_entry->node) ||
                     fbdev_is_node(mapping_entry->node));
                /* 空文件允许映射（off 必须为 0）；设备节点（DRM/fbdev）的 off 编码句柄，由 VM_BACKING_DRM 校验。 */
                if (!is_drm_or_fb) {
                    if (mapping_file_size == 0) {
                        if (off != 0) {
                            mmap_log_failure(fd, len, prot, flags, (uint64_t)off,
                                             0, -EINVAL);
                            return (uint64_t)(-EINVAL);
                        }
                    } else if ((uint64_t)off >= mapping_file_size) {
                        mmap_log_failure(fd, len, prot, flags, (uint64_t)off,
                                         mapping_file_size, -EINVAL);
                        return (uint64_t)(-EINVAL);
                    }
                }
                /* 可写 MAP_SHARED 文件映射：以前直接 EOPNOTSUPP，结果
                 * Chromium 的 base::SharedMemory（/dev/shm 下的文件）建不
                 * 出来，visitedlink::VisitedLinkMaster::Init 失败，进而
                 * history::ContentVisitDelegate::Init 返回 false，最后
                 * HistoryService::Init 主动 TerminateCurrentProcessImmediately(0)
                 * ——单进程模式"浏览器初始化完就静默 exit(0)"就是这么来的。
                 * 这里退化成"共享文件的私有快照"：页表是私有的，但同一进程
                 * 内所有使用者看到的是同一份页面，够单进程跑通。真正的
                 * 跨进程可见性/回写以后再做（VMA 已标 VM_BACKING_VFS_SHARED）。 */
            }
            vm_area_t *vma = (vm_area_t *)kmalloc(sizeof(vm_area_t));
            if (!vma) return (uint64_t)(-ENOMEM);
            memset(vma, 0, sizeof(*vma));
            if (fixed) {
                int unmap_result = vm_unmap_area_range(
                    cur->mm, (uint64_t)p, (uint64_t)p + span);
                if (unmap_result < 0) {
                    kfree(vma);
                    return (uint64_t)unmap_result;
                }
                size_t freed = vmm_release_range((uint64_t)p, pages);
                if (freed) task_mm_rss_sub(cur->mm, freed);
            }

            if (reserve_only) {
                vma->backing_type = anonymous ? VM_BACKING_ANONYMOUS :
                    (mapping_kind == 0x01 ? VM_BACKING_VFS_SHARED
                                          : VM_BACKING_VFS_PRIVATE);
                vma->backing_node =
                    (!anonymous && mapping_entry->type == FD_FILE)
                        ? mapping_entry->node : NULL;
                vma->prot = 0;
                vma->backing_offset = (uint64_t)off;
                vma->start = (uint64_t)p;
                vma->end = (uint64_t)p + pages * PAGE_SIZE;
                vma->next = cur->mm->areas;
                cur->mm->areas = vma;
                return (uint64_t)p;
            }

            if (anonymous && mapping_kind == 0x02 && !fixed &&
                !fixed_noreplace && pages >= 4) {
                vma->backing_type = VM_BACKING_ANONYMOUS;
                vma->prot = (uint32_t)prot;
                vma->start = (uint64_t)p;
                vma->end = (uint64_t)p + pages * PAGE_SIZE;
                vma->next = cur->mm->areas;
                cur->mm->areas = vma;
                return (uint64_t)p;
            }

            if (!anonymous && mapping_entry->type == FD_MEMFD &&
                mapping_kind == 0x01) {
                uint32_t backing_id = 0;
                if (linux_compat_memfd_map(
                        fd, (uint64_t)p, len, (uint64_t)off,
                        (prot & 0x02) != 0, &backing_id) < 0) {
                    int saved = errno;
                    kfree(vma);
                    return (uint64_t)(-(saved > 0 ? saved : EINVAL));
                }
                vma->backing_type = VM_BACKING_MEMFD;
                vma->backing_id = backing_id;
            } else if (!anonymous && mapping_kind == 0x01 &&
                       mapping_entry->type == FD_FILE && mapping_entry->node &&
                       mapping_entry->node->type == VFS_NODE_FILE) {
                /* **可写** MAP_SHARED 普通文件：同一文件的多次映射共享物理页。
                 * Chromium 的 IPC 共享缓冲走 /dev/shm 文件，两端各自 mmap
                 * 同一文件；若各拿一份私有快照，写端的数据读端看不到
                 * （实测 headless 命令页因此是空 HTML）。
                 *
                 * 只读映射（.pak/.dat 等数据包）刻意仍走下面的私有快照：
                 * 它们不需要跨映射一致性，而一个 20MB 的 resources.pak
                 * 就要近 5000 个共享槽位，会把共享页表挤爆、mmap 反而
                 * ENOMEM（实测 DataPack 加载失败）。 */
                uint64_t first_index = (uint64_t)off / PAGE_SIZE;
                size_t mapped = 0;
                for (; mapped < pages; mapped++) {
                    int created = 0;
                    uint64_t phys = linux_compat_shm_page(
                        mapping_entry->node, first_index + mapped,
                        mapping_entry->node->private_data, &created);
                    if (!phys) break;
                    if (vmm_map_page((uint64_t)p + mapped * PAGE_SIZE, phys,
                                     VMM_P | VMM_U |
                                     ((prot & 0x02) ? VMM_W : 0)) != 0)
                        break;
                }
                if (mapped != pages) {
                    if (mapped)
                        linux_compat_shm_unmap(mapping_entry->node, (uint64_t)off,
                                               (uint64_t)mapped * PAGE_SIZE);
                    for (size_t i = 0; i < mapped; i++)
                        vmm_unmap_page((uint64_t)p + i * PAGE_SIZE);
                    kfree(vma);
                    return (uint64_t)(-ENOMEM);
                }
                vma->backing_type = VM_BACKING_VFS_SHARED;
                vma->backing_node = mapping_entry->node;
                vma->backing_offset = (uint64_t)off;
            } else if (!anonymous && mapping_entry->type == FD_FILE &&
                       mapping_entry->node &&
                       (drm_card_is_card_node(mapping_entry->node) ||
                        fbdev_is_node(mapping_entry->node))) {
                /* 设备帧缓冲（DRM dumb / /dev/fb0）：直接把驱动持有的物理页映射进用户态。 */
                int is_fbdev = fbdev_is_node(mapping_entry->node);
                size_t mapped = 0;
                for (; mapped < pages; mapped++) {
                    uint64_t phys = is_fbdev
                        ? fbdev_page_phys(mapping_entry->node,
                                          (uint64_t)off / PAGE_SIZE + mapped)
                        : drm_card_page_phys(mapping_entry->node,
                                             (uint64_t)off + mapped * PAGE_SIZE);
                    if (!phys) break;
                    if (vmm_map_page((uint64_t)p + mapped * PAGE_SIZE, phys,
                                     VMM_P | VMM_U |
                                     ((prot & 0x02) ? VMM_W : 0) |
                                     (is_fbdev ? VMM_WC : 0)) != 0)
                        break;
                }
                if (mapped != pages) {
                    for (size_t i = 0; i < mapped; i++)
                        vmm_unmap_page((uint64_t)p + i * PAGE_SIZE);
                    kfree(vma);
                    return (uint64_t)(-ENOMEM);
                }
                vma->backing_type = VM_BACKING_DRM;
                vma->backing_node = mapping_entry->node;
                vma->backing_offset = (uint64_t)off;
                if (!is_fbdev) drm_card_mmap_retain((uint64_t)off);
            } else {
                /* 只读文件映射**不要**先分配私有页再替换成共享页：
                 * 那个"替换"动作会把私有页释放掉，而同进程的另一个线程
                 * 可能正在另一核上执行这一页的代码 —— 释放后它继续跑，
                 * 就是 SIGSEGV/GPF/Invalid Opcode（-smp 2 下实测反复出现）。
                 * 直接从共享页表映射，全程不产生私有副本，从根上避免这个窗口。 */
                int ro_file_direct = (!anonymous && (prot & 0x02) == 0 &&
                                      mapping_entry->node &&
                                      mapping_entry->node->type == VFS_NODE_FILE &&
                                      mapping_entry->node->size > 0 &&
                                      (((uint64_t)off % PAGE_SIZE) == 0));
                int anon_demand_lazy = (anonymous && mapping_kind == 0x02 &&
                                        !want_huge && pages > 4);
                int map_result = (ro_file_direct || anon_demand_lazy) ? 0
                    : (want_huge && (((uint64_t)p & 0x1FFFFFULL) == 0))
                        ? vm_allocate_owned_pages_huge((uint64_t)p, pages)
                        : vm_allocate_owned_pages((uint64_t)p, pages);
                if (map_result < 0) {
                    kfree(vma);
                    mmap_log_failure(fd, len, prot, flags, (uint64_t)off,
                                     mapping_file_size, (int)map_result);
                    return (uint64_t)map_result;
                }
                if (!anonymous) {
                    int fill_result;
                    int used_shared = 0;
                    if (mapping_entry->type == FD_MEMFD) {
                        fill_result = vm_fill_memfd_snapshot(
                            fd, (uint64_t)p, len, (uint64_t)off,
                            mapping_file_size);
                    } else if (!mapping_entry->node ||
                               mapping_entry->node->type != VFS_NODE_FILE) {
                        /* 空文件 / 节点未物化 / 不是普通文件（如 /dev/null
                         * 这类字符设备）：没有内容可填，页已经是清零的。
                         * 直接跳过，不要让 vm_fill_vfs_snapshot 返回 -ENODEV
                         * 把整次 mmap 判死。 */
                        fill_result = 0;
                    } else if (ro_file_direct) {
                        /* 只读 + 页对齐 → 走共享页缓存，避免每个进程各存一份 */
                        fill_result = vm_fill_vfs_shared(
                            mapping_entry->node, (uint64_t)p, len,
                            (uint64_t)off);
                        if (fill_result == 0) used_shared = 1;
                    } else {
                        fill_result = vm_fill_vfs_snapshot(
                            mapping_entry->node, (uint64_t)p, len,
                            (uint64_t)off);
                    }
                    if (fill_result < 0) {
                        size_t freed = vmm_release_range((uint64_t)p, pages);
                        if (freed) task_mm_rss_sub(cur->mm, freed);
                        kfree(vma);
                        mmap_log_failure(fd, len, prot, flags, (uint64_t)off,
                                         mapping_file_size, (int)fill_result);
                        return (uint64_t)fill_result;
                    }
                    vma->backing_type = (mapping_kind == 0x01 || used_shared) ?
                        VM_BACKING_VFS_SHARED : VM_BACKING_VFS_PRIVATE;
                    vma->backing_node = mapping_entry->type == FD_FILE ?
                        mapping_entry->node : NULL;
                } else {
                    vma->backing_type = VM_BACKING_ANONYMOUS;
                }
            }
            int protect_result = protect_user_range(
                (uint64_t)(uintptr_t)p, pages * PAGE_SIZE, prot);
            if (protect_result < 0) {
                size_t freed = vmm_release_range((uint64_t)(uintptr_t)p, pages);
                if (freed) task_mm_rss_sub(cur->mm, freed);
                vm_area_drop_backing(vma);
                kfree(vma);
                return (uint64_t)protect_result;
            }
            vma->start = (uint64_t)p;
            vma->end   = (uint64_t)p + pages * PAGE_SIZE;
            vma->prot  = (uint32_t)prot;
            vma->backing_offset = (uint64_t)off;
            vma->next  = cur->mm->areas;
            cur->mm->areas = vma;
            return (uint64_t)p;
        }

        case HBOS_SYS_MUNMAP: {
            task_mm_t *locked_mm __attribute__((cleanup(task_mm_unlock))) =
                task_mm_lock_current();
            void *addr = (void *)f->a0;
            size_t len = (size_t)f->a1;
            if (!addr || len == 0 ||
                ((uint64_t)addr & (PAGE_SIZE - 1)) ||
                len > UINT64_MAX - (PAGE_SIZE - 1))
                return (uint64_t)(-EINVAL);
            size_t pages = (len + PAGE_SIZE - 1) / PAGE_SIZE;
            task_t *cur = task_current();
            if (!cur || !cur->mm) return (uint64_t)(-ESRCH);
            uint64_t span = (uint64_t)pages * PAGE_SIZE;
            if ((uint64_t)addr >= 0x0000800000000000ULL ||
                span > 0x0000800000000000ULL - (uint64_t)addr)
                return (uint64_t)(-EINVAL);
            int result = vm_unmap_area_range(
                cur->mm, (uint64_t)addr, (uint64_t)addr + span);
            if (result < 0) return (uint64_t)result;
            size_t freed = vmm_release_range((uint64_t)addr, pages);
            if (freed) task_mm_rss_sub(cur->mm, freed);
            return 0;
        }

        case HBOS_SYS_MREMAP: {
            task_mm_t *locked_mm __attribute__((cleanup(task_mm_unlock))) =
                task_mm_lock_current();
            /* mremap(old_addr, old_size, new_size, flags, new_addr) */
            uint64_t old_addr = (uint64_t)f->a0;
            size_t old_size = (size_t)f->a1;
            size_t new_size = (size_t)f->a2;
            int mr_flags = (int)f->a3;
            uint64_t new_addr = (uint64_t)f->a4;
            task_t *cur = task_current();
            if (!cur || !cur->mm) return (uint64_t)(-ESRCH);
            if ((old_addr & (PAGE_SIZE - 1)) || old_size == 0 ||
                new_size == 0)
                return (uint64_t)(-EINVAL);
            if (mr_flags & ~(0x1 /* MREMAP_MAYMOVE */ | 0x2 /* FIXED */))
                return (uint64_t)(-EINVAL);
            if ((mr_flags & 0x2) && !(mr_flags & 0x1))
                return (uint64_t)(-EINVAL); /* FIXED 需要 MAYMOVE */
            vm_area_t *vma = NULL;
            for (vm_area_t *a = cur->mm->areas; a; a = a->next) {
                if (old_addr >= a->start && old_addr < a->end) {
                    vma = a;
                    break;
                }
            }
            if (!vma || old_addr != vma->start)
                return (uint64_t)(-EFAULT);
            size_t old_pages = (size_t)((vma->end - vma->start) / PAGE_SIZE);
            if (old_size != vma->end - vma->start)
                return (uint64_t)(-EFAULT);
            size_t new_pages = (new_size + PAGE_SIZE - 1) / PAGE_SIZE;
            uint64_t old_flags = vmm_get_page_flags(old_addr);
            if (!old_flags) old_flags = VMM_P | VMM_U | VMM_W;
            uint32_t mv_backing_type = vma->backing_type;
            uint32_t mv_backing_id = vma->backing_id;
            uint32_t mv_prot = vma->prot;
            uint64_t mv_backing_offset = vma->backing_offset;
            vfs_node_t *mv_backing_node = vma->backing_node;

            if (new_pages <= old_pages) {
                /* 收缩：释放尾部页 */
                size_t freed = vmm_release_range(
                    old_addr + new_pages * PAGE_SIZE, old_pages - new_pages);
                if (freed) task_mm_rss_sub(cur->mm, freed);
                vma->end = old_addr + new_pages * PAGE_SIZE;
                return old_addr;
            }

            uint64_t old_end = vma->end;
            uint64_t grow_bytes =
                (new_pages - old_pages) * PAGE_SIZE;
            int can_extend = 1;
            if (!(mr_flags & 0x2)) {
                if (!linux_va_range_free(cur, old_end,
                                         (size_t)(grow_bytes / PAGE_SIZE)))
                    can_extend = 0;
                if (can_extend &&
                    vm_allocate_owned_pages(old_end,
                                            new_pages - old_pages) < 0)
                    can_extend = 0;
                if (can_extend) {
                    vma->end = old_addr + new_pages * PAGE_SIZE;
                    return old_addr;
                }
            }
            if (!(mr_flags & 0x1)) return (uint64_t)(-ENOMEM);

            /* 移动：目标地址 */
            uint64_t dst;
            if (mr_flags & 0x2) {
                if (new_addr & (PAGE_SIZE - 1))
                    return (uint64_t)(-EINVAL);
                dst = new_addr;
                (void)vm_unmap_area_range(cur->mm, dst,
                                          dst + new_pages * PAGE_SIZE);
            } else {
                dst = linux_va_find_free(cur, new_pages,
                                         0x0000200000000000ULL);
                if (!dst) return (uint64_t)(-ENOMEM);
            }
            if (vm_allocate_owned_pages(dst, new_pages) < 0)
                return (uint64_t)(-ENOMEM);
            for (size_t i = 0; i < old_pages; i++) {
                uint64_t sp = vmm_get_phys(old_addr + i * PAGE_SIZE);
                uint64_t dp = vmm_get_phys(dst + i * PAGE_SIZE);
                if (sp && dp)
                    memcpy((void *)(uintptr_t)dp,
                           (void *)(uintptr_t)sp, PAGE_SIZE);
            }
            /* 解除旧映射（会释放 vma 与旧页） */
            (void)vm_unmap_area_range(cur->mm, old_addr, old_end);
            {
                size_t freed = vmm_release_range(old_addr, old_pages);
                if (freed) task_mm_rss_sub(cur->mm, freed);
            }
            /* 新建 vma 记录移动后的区域 */
            vm_area_t *nv = (vm_area_t *)kmalloc(sizeof(*nv));
            if (!nv) return (uint64_t)(-ENOMEM);
            memset(nv, 0, sizeof(*nv));
            nv->start = dst;
            nv->end = dst + new_pages * PAGE_SIZE;
            nv->backing_type = mv_backing_type;
            nv->backing_id = mv_backing_id;
            nv->prot = mv_prot;
            nv->backing_offset = mv_backing_offset;
            nv->backing_node = mv_backing_node;
            nv->next = cur->mm->areas;
            cur->mm->areas = nv;
            return dst;
        }

        case HBOS_SYS_MPROTECT: {
            task_mm_t *locked_mm __attribute__((cleanup(task_mm_unlock))) =
                task_mm_lock_current();
            task_t *cur = task_current();
            return (uint64_t)commit_and_protect_user_range(
                cur ? cur->mm : NULL, (uint64_t)f->a0, (size_t)f->a1,
                (int)f->a2);
        }

        case HBOS_SYS_BRK: {
            return user_brk((uint64_t)f->a0);
        }

        case HBOS_SYS_SETGID:
            return finish_syscall((long)setgid((gid_t)f->a0));

        // ============================================================
        // 文件系统扩展 II (48-49)
        // ============================================================
        case HBOS_SYS_SYMLINK: {
            const char *target = (const char *)f->a0;
            const char *linkpath = (const char *)f->a1;
            return finish_syscall((long)symlink(target, linkpath));
        }

        case HBOS_SYS_CHMOD: {
            const char *path = (const char *)f->a0;
            if (!path) return (uint64_t)(-EFAULT);
            return finish_syscall((long)chmod(path, (mode_t)f->a1));
        }

        // ============================================================
        // 用户/组 ID (50-53)
        // ============================================================
        case HBOS_SYS_CHOWN: {
            const char *path = (const char *)f->a0;
            if (!path) return (uint64_t)(-EFAULT);
            return finish_syscall((long)chown(path, (uid_t)f->a1,
                                              (gid_t)f->a2));
        }

        case HBOS_SYS_GETGROUPS:
            return finish_syscall((long)getgroups((int)f->a0,
                                                  (gid_t *)f->a1));

        case HBOS_SYS_SETGROUPS:
            return finish_syscall((long)setgroups((int)f->a0,
                                                  (const gid_t *)f->a1));

        case HBOS_SYS_GETPGID: {
            pid_t pid = (pid_t)f->a0;
            if (pid == 0) pid = (pid_t)task_get_id();
            return (uint64_t)pid;
        }

        // ============================================================
        // 时间操作扩展 (54-56)
        // ============================================================
        case HBOS_SYS_NANOSLEEP: {
            const struct timespec_req {
                uint64_t tv_sec;
                uint64_t tv_nsec;
            } *req = (const struct timespec_req *)f->a0;
            if (!req) return (uint64_t)(-EFAULT);
            if ((int64_t)req->tv_sec < 0 || req->tv_nsec >= 1000000000ULL)
                return (uint64_t)(-EINVAL);
            if (req->tv_sec == 0 && req->tv_nsec < 1000000ULL) {
                if (req->tv_nsec >= 1000ULL)
                    usleep((useconds_t)(req->tv_nsec / 1000ULL));
                return 0;
            }
            uint64_t ms = req->tv_sec * 1000ULL +
                          (req->tv_nsec + 999999ULL) / 1000000ULL;
            while (ms > 0) {
                uint32_t chunk_ms = ms > 60000ULL ? 60000U : (uint32_t)ms;
                uint64_t ticks = pit_ticks_from_ms(chunk_ms);
                task_sleep_ticks(ticks ? ticks : 1);
                ms -= chunk_ms;
            }
            return 0;
        }

        case HBOS_SYS_CLOCK_GETTIME: {
            int clockid = (int)f->a0;
            linux_x86_timespec_t *tp = (linux_x86_timespec_t *)f->a1;
            if (!tp) return (uint64_t)(-EFAULT);
            int result = linux_clock_now(clockid, tp);
            return result < 0 ? (uint64_t)(int64_t)result : 0;
        }

        case HBOS_SYS_TIMES: {
            void *buf = (void *)f->a0;
            (void)buf;
            uint32_t lo, hi;
            __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
            uint64_t tsc = ((uint64_t)hi << 32) | lo;
            return (uint64_t)(tsc / 10000);
        }

        // ============================================================
        // 网络套接字 (57-63)
        // ============================================================
        case HBOS_SYS_SOCKET: {
            int domain = (int)f->a0;
            int type = (int)f->a1;
            int protocol = (int)f->a2;
            if (domain == 10) {
                static int ipv6_socket_dbg;
                if (ipv6_socket_dbg++ < 8) {
                    console_puts("[LOOPBACK] socket AF_INET6 type=");
                    trace_put_udec((uint64_t)(uint32_t)type);
                    console_puts(" tid=");
                    trace_put_udec(task_get_id());
                    console_puts(" cpu=");
                    trace_put_udec((uint64_t)(uint32_t)smp_cpu_index());
                    console_putchar('\n');
                }
            }
            if (domain == 1)
                return finish_syscall(
                    linux_compat_unix_socket(type, protocol));
            if (domain == 16) /* AF_NETLINK */
                return finish_syscall(
                    linux_compat_netlink_socket(type, protocol));
            if (domain != 2) return (uint64_t)(-EAFNOSUPPORT);
            task_t *cur = task_current();
            if (!cur || !cur->fd_table) return (uint64_t)(-ESRCH);
            /* 0/1/2 是隐式控制台 fd（posix.c fd_get 对 fd<3 返回 NULL），
             * 从 3 开始分配，否则第一个 socket 会抢占 stdout 导致后续
             * write(1) 写进 socket。open()/compat_fd_alloc 都从 3 开始。 */
            int fd = -1;
            for (int i = 3; i < POSIX_MAX_FDS; i++) {
                if (!__atomic_test_and_set(&cur->fd_table->entries[i].used, __ATOMIC_ACQUIRE)) { fd = i; break; }
            }
            if (fd < 0) return (uint64_t)(-EMFILE);
            cur->fd_table->entries[fd].used = true;
            cur->fd_table->entries[fd].node = NULL;
            cur->fd_table->entries[fd].offset = 0;
            /* SOCK_NONBLOCK(0x800)=O_NONBLOCK：非阻塞 connect 用 */
            cur->fd_table->entries[fd].flags = O_RDWR |
                ((type & 0x800) ? O_NONBLOCK : 0);
            if ((type & 15) == 2) {
                int handle=net_udp_open();
                if(handle<0) { __atomic_clear(&cur->fd_table->entries[fd].used,__ATOMIC_RELEASE); return (uint64_t)(int64_t)handle; }
                cur->fd_table->entries[fd].type=FD_UDP;
                cur->fd_table->entries[fd].compat_id=(uint32_t)handle;
            } else if ((type & 15) == 1) cur->fd_table->entries[fd].type = FD_SOCKET;
            else { __atomic_clear(&cur->fd_table->entries[fd].used,__ATOMIC_RELEASE); return (uint64_t)-ESOCKTNOSUPPORT; }
            cur->fd_table->entries[fd].local_port = 0;
            cur->fd_table->entries[fd].sock_opts = 0;
            return (uint64_t)fd;
        }

        case HBOS_SYS_BIND: {
            int sockfd = (int)f->a0;
            const void *addr = (const void *)f->a1;
            size_t addrlen = (size_t)f->a2;
            if (sockfd < 0 || sockfd >= POSIX_MAX_FDS)
                return (uint64_t)(-EBADF);
            if (!addr) return (uint64_t)(-EINVAL);
            task_t *cur = task_current();
            if (!cur || !cur->fd_table ||
                !cur->fd_table->entries[sockfd].used)
                return (uint64_t)(-EBADF);
            if(cur->fd_table->entries[sockfd].type==FD_UDP) {
                uint32_t ip;uint16_t port;int r=linux_udp_address(addr,addrlen,&ip,&port);
                fd_entry_t *e=&cur->fd_table->entries[sockfd];
                return (uint64_t)(int64_t)(r?r:net_udp_bind_address((int)e->compat_id,ip,port));
            }
            if (cur->fd_table->entries[sockfd].type == FD_UNIX)
                return finish_syscall(linux_compat_unix_bind(
                    sockfd, addr, addrlen));
            if (addrlen < 8) return (uint64_t)(-EINVAL);
            const uint8_t *addr_bytes = (const uint8_t *)addr;
            uint16_t port = ((uint16_t)addr_bytes[2] << 8) | addr_bytes[3];
            cur->fd_table->entries[sockfd].local_port = port;
            if (addrlen >= 16 && addr_bytes[0] == 2 &&
                ((addr_bytes[4] == 127 && addr_bytes[5] == 0 &&
                  addr_bytes[6] == 0 && addr_bytes[7] == 1) ||
                 (addr_bytes[4] == 0 && addr_bytes[5] == 0 &&
                  addr_bytes[6] == 0 && addr_bytes[7] == 0))) {
                if (addr_bytes[4] == 0)
                    cur->fd_table->entries[sockfd].sock_opts |= FD_SOCK_BIND_ANY;
                return finish_syscall(linux_compat_loopback_bind(sockfd, port));
            }
            return 0;
        }

        case HBOS_SYS_LISTEN: {
            int sockfd = (int)f->a0;
            int backlog = (int)f->a1;
            if (sockfd < 0 || sockfd >= POSIX_MAX_FDS)
                return (uint64_t)(-EBADF);
            (void)backlog;
            task_t *cur = task_current();
            if (!cur || !cur->fd_table ||
                !cur->fd_table->entries[sockfd].used)
                return (uint64_t)(-EBADF);
            if (cur->fd_table->entries[sockfd].type == FD_UNIX) {
                if (cur->fd_table->entries[sockfd].sock_opts & FD_SOCK_BIND_ANY)
                    net_tcp_listen(cur->fd_table->entries[sockfd].local_port);
                return finish_syscall(
                    linux_compat_unix_listen(sockfd, backlog));
            }
            uint16_t port = cur->fd_table->entries[sockfd].local_port;
            net_tcp_listen(port);
            return 0;
        }

        case HBOS_SYS_ACCEPT: {
            int sockfd = (int)f->a0;
            if (sockfd < 0 || sockfd >= POSIX_MAX_FDS)
                return (uint64_t)(-EBADF);
            task_t *cur = task_current();
            if (!cur || !cur->fd_table ||
                !cur->fd_table->entries[sockfd].used)
                return (uint64_t)(-EBADF);
            if (cur->fd_table->entries[sockfd].type == FD_UNIX) {
                uint64_t ur = finish_syscall(linux_compat_unix_accept(
                    sockfd, (void *)f->a1, (uint32_t *)f->a2));
                if ((int64_t)ur != -EAGAIN ||
                    !(cur->fd_table->entries[sockfd].sock_opts & FD_SOCK_BIND_ANY) ||
                    !net_tcp_listen_ready(cur->fd_table->entries[sockfd].local_port))
                    return ur;
            }
            net_tcp_conn_t *conn = (net_tcp_conn_t *)kmalloc(sizeof(net_tcp_conn_t));
            if (!conn) return (uint64_t)(-ENOMEM);
            uint32_t accept_timeout =
                (cur->fd_table->entries[sockfd].flags & O_NONBLOCK) ? 0 : 3000;
            int ret = net_tcp_accept(cur->fd_table->entries[sockfd].local_port,
                                     conn, accept_timeout);
            if (ret < 0) {
                kfree(conn);
                return (uint64_t)(-EAGAIN);
            }
            int newfd = -1;
            for (int i = 0; i < POSIX_MAX_FDS; i++) {
                if (!__atomic_test_and_set(&cur->fd_table->entries[i].used, __ATOMIC_ACQUIRE)) { newfd = i; break; }
            }
            if (newfd < 0) {
                net_tcp_close(conn);
                kfree(conn);
                return (uint64_t)(-EMFILE);
            }
            cur->fd_table->entries[newfd].used  = true;
            cur->fd_table->entries[newfd].type  = FD_SOCKET;
            cur->fd_table->entries[newfd].node  = (vfs_node_t *)conn;
            cur->fd_table->entries[newfd].flags = 0;
            if (f->a1 && f->a2) {
                linux_ipv4_be_export((void *)f->a1, (uint32_t *)f->a2,
                                     conn->peer, conn->dport);
            }
            return (uint64_t)newfd;
        }

        case HBOS_SYS_CONNECT: {
            int sockfd = (int)f->a0;
            const void *addr = (const void *)f->a1;
            size_t addrlen = (size_t)f->a2;
            if (sockfd < 0 || sockfd >= POSIX_MAX_FDS)
                return (uint64_t)(-EBADF);
            if (!addr) return (uint64_t)(-EINVAL);
            task_t *cur = task_current();
            if (!cur || !cur->fd_table ||
                !cur->fd_table->entries[sockfd].used)
                return (uint64_t)(-EBADF);
            if (cur->fd_table->entries[sockfd].type == FD_UDP) {
                uint32_t ip; uint16_t port;
                int error = linux_udp_address(addr, addrlen, &ip, &port);
                return (uint64_t)(int64_t)(error ? error :
                    net_udp_connect((int)cur->fd_table->entries[sockfd].compat_id,
                                    ip, port));
            }
            if (cur->fd_table->entries[sockfd].type == FD_NETLINK)
                return finish_syscall(linux_compat_netlink_bind(
                    sockfd, addr, addrlen));
            if (cur->fd_table->entries[sockfd].type == FD_UNIX)
                return finish_syscall(linux_compat_unix_connect(
                    sockfd, addr, addrlen));
            if (addrlen < 8) return (uint64_t)(-EINVAL);
            const uint8_t *addr_bytes = (const uint8_t *)addr;
            uint32_t ip;
            memcpy(&ip, addr_bytes + 4, sizeof(ip));
            uint16_t port = ((uint16_t)addr_bytes[2] << 8) | addr_bytes[3];
            if (addrlen >= 16 && addr_bytes[0] == 2 &&
                addr_bytes[4] == 127 && addr_bytes[5] == 0 &&
                addr_bytes[6] == 0 && addr_bytes[7] == 1)
                return finish_syscall(
                    linux_compat_loopback_connect(sockfd, port));
            net_tcp_conn_t *conn = (net_tcp_conn_t *)kmalloc(sizeof(net_tcp_conn_t));
            if (!conn) return (uint64_t)(-ENOMEM);
            /* 诊断：确认 Chromium 到底有没有发起 AF_INET connect、结果如何。
             * 限前 12 次，避免刷屏。 */
            {
                static int conn_dbg;
                if (conn_dbg < 12) {
                    conn_dbg++;
                    console_puts("[CONN] dst=");
                    trace_put_udec(((uint32_t)addr_bytes[4] << 24) |
                                   ((uint32_t)addr_bytes[5] << 16) |
                                   ((uint32_t)addr_bytes[6] << 8) |
                                   (uint32_t)addr_bytes[7]);
                    console_puts(" port=");
                    trace_put_udec((uint64_t)(((uint16_t)addr_bytes[2] << 8) | addr_bytes[3]));
                    console_puts(" nonblock=");
                    console_puts((cur->fd_table->entries[sockfd].flags & O_NONBLOCK) ? "1" : "0");
                    console_puts("\n");
                }
            }
            if (cur->fd_table->entries[sockfd].flags & O_NONBLOCK) {
                /* 非阻塞 connect：发 SYN 立即返回 EINPROGRESS，连接在
                 * 槽里推进；poll POLLOUT / getsockopt(SO_ERROR) / send 会
                 * 调 net_tcp_finish_connect 完成收尾。 */
                int r2 = net_tcp_connect_start(ip, port, conn);
                {
                    static int r2_dbg;
                    if (r2_dbg < 12) {
                        r2_dbg++;
                        console_puts("[CONN] connect_start ret=");
                        trace_put_udec((uint64_t)(int64_t)r2);
                        console_puts("\n");
                    }
                }
                if (r2 < 0) {
                    kfree(conn);
                    return (uint64_t)(-ECONNREFUSED);
                }
                cur->fd_table->entries[sockfd].node = (vfs_node_t *)conn;
                return (uint64_t)(-EINPROGRESS);
            }
            int ret = net_tcp_connect(ip, port, conn);
            if (ret < 0) {
                kfree(conn);
                return (uint64_t)(-ECONNREFUSED);
            }
            cur->fd_table->entries[sockfd].node = (vfs_node_t *)conn;
            return 0;
        }

        case HBOS_SYS_SEND: {
            int sockfd = (int)f->a0;
            const void *buf = (const void *)f->a1;
            size_t len = (size_t)f->a2;
            int flags = (int)f->a3;
            if (sockfd < 0 || sockfd >= POSIX_MAX_FDS)
                return (uint64_t)(-EBADF);
            if (!buf) return (uint64_t)(-EFAULT);
            (void)flags;
            task_t *cur = task_current();
            if (!cur || !cur->fd_table ||
                !cur->fd_table->entries[sockfd].used)
                return (uint64_t)(-EBADF);
            if (cur->fd_table->entries[sockfd].type == FD_NETLINK)
                return (uint64_t)(int64_t)linux_compat_netlink_sendto(
                    sockfd, buf, len, flags, NULL, 0);
            if (cur->fd_table->entries[sockfd].type == FD_UDP)
                return linux_udp_io(sockfd, (void *)buf, len, flags,
                                    NULL, 0, 1);
            if (cur->fd_table->entries[sockfd].type == FD_UNIX)
                return (uint64_t)linux_compat_unix_send(
                    sockfd, buf, len, flags);
            net_tcp_conn_t *conn = (net_tcp_conn_t *)cur->fd_table->entries[sockfd].node;
            if (!conn) return (uint64_t)(-ENOTCONN);
            /* 诊断：Chromium 发出去了多少字节、返回什么。 */
            {
                static int snd_dbg;
                if (snd_dbg < 12) {
                    snd_dbg++;
                    int fc = net_tcp_finish_connect(conn);
                    console_puts("[SEND] len=");
                    { char b[12]; int i2=0; uint64_t v2=len; char t2[12]; int j2=0;
                      if(!v2) b[i2++]='0';
                      else { while(v2){t2[j2++]=(char)('0'+v2%10);v2/=10;} while(j2) b[i2++]=t2[--j2]; }
                      b[i2]=0; console_puts(b); }
                    console_puts(" finish=");
                    console_puts(fc == 0 ? "0" : (fc == 1 ? "1" : "-1"));
                    console_puts("\n");
                }
            }
            /* net_tcp_send() returns a status code (0=success, <0=failure),
             * not a byte count -- POSIX send() must return the number of
             * bytes sent on success. It's all-or-nothing per call (any
             * len over TCP_MSS is rejected outright, no partial sends),
             * so on success the byte count is simply len. Returning the
             * raw status code here made every successful send() look like
             * "0 bytes sent" to callers, which breaks the common
             * `while (total<len) total += send(...)` retry pattern. */
            /* 非阻塞 connect 未完成时：先推进握手，仍进行则 EINPROGRESS */
            if (net_tcp_finish_connect(conn) == 1)
                return (uint64_t)(-EINPROGRESS);
            if (len && !linux_user_range_mapped((uint64_t)buf, len))
                return (uint64_t)(-EFAULT);
            int ret = net_tcp_send(conn, (const uint8_t *)buf, (uint32_t)len);
            if (ret < 0) return (uint64_t)(-ECONNRESET);
            return (uint64_t)len;
        }

        case HBOS_SYS_RECV: {
            int sockfd = (int)f->a0;
            void *buf = (void *)f->a1;
            size_t len = (size_t)f->a2;
            int flags = (int)f->a3;
            if (sockfd < 0 || sockfd >= POSIX_MAX_FDS)
                return (uint64_t)(-EBADF);
            if (!buf) return (uint64_t)(-EFAULT);
            task_t *cur = task_current();
            if (!cur || !cur->fd_table ||
                !cur->fd_table->entries[sockfd].used)
                return (uint64_t)(-EBADF);
            if (cur->fd_table->entries[sockfd].type == FD_NETLINK)
                return (uint64_t)(int64_t)linux_compat_netlink_recvfrom(
                    sockfd, buf, len, flags, NULL, NULL);
            if (cur->fd_table->entries[sockfd].type == FD_UDP)
                return linux_udp_io(sockfd, buf, len, flags, NULL, 0, 0);
            if (cur->fd_table->entries[sockfd].type == FD_UNIX)
                return (uint64_t)linux_compat_unix_recv(
                    sockfd, buf, len, flags);
            net_tcp_conn_t *conn = (net_tcp_conn_t *)cur->fd_table->entries[sockfd].node;
            if (!conn) return (uint64_t)(-ENOTCONN);
            /* 非阻塞 connect 未完成时：先推进握手，仍进行则 EINPROGRESS */
            if (net_tcp_finish_connect(conn) == 1)
                return (uint64_t)(-EINPROGRESS);
            uint32_t recv_len = 0;
            int ret;
            if (flags & 0x02) { /* MSG_PEEK: 不消费字节，防止破坏 Chromium TLS 流 */
                ret = net_tcp_peek(conn, (uint8_t *)buf, (uint32_t)len, &recv_len);
            } else {
                uint32_t rounds = ((flags & 0x40) ||
                    (cur->fd_table->entries[sockfd].flags & O_NONBLOCK)) ? 0 : 10; /* MSG_DONTWAIT / O_NONBLOCK */
                ret = net_tcp_recv(conn, (uint8_t *)buf, (uint32_t)len, &recv_len, rounds);
            }
            if (ret < 0) return (uint64_t)(-ECONNRESET);
            if (recv_len == 0) {
                if (!net_tcp_conn_open(conn)) return 0;
                return (uint64_t)(-EAGAIN);
            }
            return (uint64_t)recv_len;
        }

        // ============================================================
        // 系统管理 (64-67)
        // ============================================================
        case HBOS_SYS_REBOOT: {
            int cmd = (int)f->a0;
            if (cmd != 0x1234567 && cmd != 0x01234567)
                return (uint64_t)(-EINVAL);
            acpi_poweroff();
            while (1) __asm__ volatile("hlt");
            return 0;
        }

        case HBOS_SYS_SYNC: {
            extern int fs_sync(void);
            fs_sync();
            return 0;
        }

        case HBOS_SYS_MOUNT: {
            const char *src = (const char *)f->a0;
            const char *tgt = (const char *)f->a1;
            if (!tgt) return (uint64_t)(-EFAULT);
            if (src && src[0]) {
                extern int fs_mount_disk(void);
                if (fs_mount_disk() < 0) return (uint64_t)(-ENODEV);
            }
            (void)f->a2; (void)f->a3; (void)f->a4;
            return 0;
        }

        case HBOS_SYS_UMOUNT: {
            const char *tgt = (const char *)f->a0;
            if (!tgt) return (uint64_t)(-EFAULT);
            struct stat st;
            if (stat(tgt, &st) < 0) return (uint64_t)(-ENOENT);
            return 0;
        }

        // ============================================================
        // I/O 多路复用 & 目录遍历 (68-69)
        // ============================================================
        case HBOS_SYS_SELECT: {
            int nfds = (int)f->a0;
            uint64_t *readfds = (uint64_t *)f->a1;
            uint64_t *writefds = (uint64_t *)f->a2;
            int count = 0;
            if (nfds > POSIX_MAX_FDS) nfds = POSIX_MAX_FDS;
            task_t *cur = task_current();
            if (!cur) return (uint64_t)(-ESRCH);
            uint64_t rfds = readfds ? *readfds : 0;
            uint64_t wfds = writefds ? *writefds : 0;
            for (int fd = 0; fd < nfds; fd++) {
                if ((rfds & (1ULL << fd)) && cur->fd_table->entries[fd].used) {
                    if (readfds) rfds |= (1ULL << fd);
                    else rfds &= ~(1ULL << fd);
                    count++;
                }
                if ((wfds & (1ULL << fd)) && cur->fd_table->entries[fd].used) {
                    if (writefds) wfds |= (1ULL << fd);
                    else wfds &= ~(1ULL << fd);
                    count++;
                }
            }
            if (readfds) *readfds = rfds;
            if (writefds) *writefds = wfds;
            return (uint64_t)count;
        }

        case HBOS_SYS_GETDENTS: {
            int fd = (int)f->a0;
            struct dirent *dirp = (struct dirent *)f->a1;
            unsigned int count = (unsigned int)f->a2;
            if (fd < 0 || fd >= POSIX_MAX_FDS || !dirp)
                return (uint64_t)(-EINVAL);
            task_t *cur = task_current();
            if (!cur || !cur->fd_table->entries[fd].used)
                return (uint64_t)(-EBADF);
            vfs_node_t *dir = cur->fd_table->entries[fd].node;
            if (!dir || dir->type != VFS_NODE_DIR)
                return (uint64_t)(-ENOTDIR);
            /* 之前这里完全没用到上面解析出来的 dir 节点，而是走
             * fs_get_count()/fs_get_file() 遍历整个文件系统的扁平文件表——
             * 相当于不管打开的是哪个目录，getdents 永远把全盘所有文件都
             * 当作"这个目录的项"返回，d_name 里存的还是完整路径而不是
             * 单个文件名。vfs_node_t 本身没有父子链接（见 vfs.h），真正能
             * 列出"这一个目录下有什么"的只有 vfs.c 给 ls 用的那套按路径
             * 字符串 + 顺序游标的 vfs_opendir/vfs_readdir/vfs_closedir——
             * 所以这里改用同一套，配合新加的 fds[fd].path（fd_alloc 时
             * open() 存下来的解析后路径，见 src/fd.h/src/lib/posix.c）。 */
            const char *path = cur->fd_table->entries[fd].path;
            vfs_fs_lock();
            if (!path[0] || vfs_opendir(path) < 0) {
                vfs_fs_unlock();
                return 0;
            }
            unsigned int bytes_written = 0;
            for (uint32_t i = 0; ; i++) {
                char name[VFS_MAX_NAME];
                uint32_t type;
                if (vfs_readdir(path, name, &type) < 0) break;
                struct dirent dent;
                dent.d_ino = (uint64_t)i;
                dent.d_off = (int64_t)i;
                dent.d_type = type == VFS_NODE_DIR ? DT_DIR :
                              (type == VFS_NODE_SYMLINK ? DT_LNK :
                               (type == VFS_NODE_CHARDEV ? 2 : DT_REG));
                size_t name_len = strlen(name);
                if (name_len > NAME_MAX) name_len = NAME_MAX;
                memcpy(dent.d_name, name, name_len);
                dent.d_name[name_len] = '\0';
                dent.d_reclen = sizeof(struct dirent) - NAME_MAX - 1 + name_len + 1;
                unsigned int reclen = sizeof(dent);
                if (bytes_written + reclen > count) break;
                memcpy((uint8_t *)dirp + bytes_written, &dent, reclen);
                bytes_written += reclen;
            }
            vfs_closedir(path);
            vfs_fs_unlock();
            return (uint64_t)bytes_written;
        }

        case HBOS_SYS_OPENDIR: {
            const char *path = (const char *)f->a0;
            if (!path) return (uint64_t)(-EFAULT);
            int ret = vfs_opendir(path);
            if (ret < 0) return (uint64_t)(-ENOENT);
            return 0;
        }

        case HBOS_SYS_READDIR: {
            const char *path = (const char *)f->a0;
            char *out_name = (char *)f->a1;
            uint32_t *out_type = (uint32_t *)f->a2;
            if (!path || !out_name || !out_type) return (uint64_t)(-EFAULT);
            int ret = vfs_readdir(path, out_name, out_type);
            if (ret < 0) return (uint64_t)(-ENOENT);
            return 0;
        }

        case HBOS_SYS_CLOSEDIR: {
            const char *path = (const char *)f->a0;
            vfs_closedir(path);
            return 0;
        }

        case HBOS_SYS_SHMGET: {
            extern int shmget(int, size_t, int);
            int key = (int)f->a0;
            size_t size = (size_t)f->a1;
            int flags = (int)f->a2;
            int ret = shmget(key, size, flags);
            if (ret < 0) return (uint64_t)(-ENOSPC);
            return (uint64_t)ret;
        }

        case HBOS_SYS_SHMAT: {
            extern void *shmat(int, const void *, int);
            int shmid = (int)f->a0;
            const void *shmaddr = (const void *)f->a1;
            int flags = (int)f->a2;
            void *ret = shmat(shmid, shmaddr, flags);
            if (ret == (void *)-1) return (uint64_t)(-EINVAL);
            return (uint64_t)(uintptr_t)ret;
        }

        case HBOS_SYS_SHMDT: {
            extern int shmdt(const void *);
            const void *shmaddr = (const void *)f->a0;
            int ret = shmdt(shmaddr);
            if (ret < 0) return (uint64_t)(-EINVAL);
            return 0;
        }

        case HBOS_SYS_SHMCTL: {
            extern int shmctl(int, int, void *);
            int shmid = (int)f->a0;
            int cmd = (int)f->a1;
            void *buf = (void *)f->a2;
            int ret = shmctl(shmid, cmd, buf);
            if (ret < 0) return (uint64_t)(-EINVAL);
            return 0;
        }

        // ============================================================
        // GUI 窗体画布 (77-83)
        // ============================================================
        case HBOS_SYS_GUI_INFO:
            return (uint64_t)gui_service_canvas_info((int *)f->a0, (int *)f->a1);

        case HBOS_SYS_GUI_CLEAR:
            gui_service_canvas_clear((uint32_t)f->a0);
            return 0;

        case HBOS_SYS_GUI_RECT:
            gui_service_canvas_rect((int)f->a0, (int)f->a1, (int)f->a2,
                                    (int)f->a3, (uint32_t)f->a4);
            return 0;

        case HBOS_SYS_GUI_TEXT:
            gui_service_canvas_text((int)f->a0, (int)f->a1, (const char *)f->a2,
                                    (uint32_t)f->a3, (int)f->a4);
            return 0;

        case HBOS_SYS_GUI_PRESENT:
            gui_service_canvas_present();
            return 0;

        case HBOS_SYS_GUI_POLLKEY:
            return (uint64_t)(long)gui_service_canvas_pollkey();

        case HBOS_SYS_GUI_POLLMOUSE:
            return (uint64_t)(long)gui_service_canvas_pollmouse((int *)f->a0,
                                                               (int *)f->a1);

        // ============================================================
        // 并发窗口服务 (84-91)
        // ============================================================
        case HBOS_SYS_WIN_OPEN: {
            uint32_t tid = task_current() ? task_current()->id : 0;
            return (uint64_t)(long)gui_service_window_open(
                tid, (const char *)f->a0, (int)f->a1, (int)f->a2);
        }
        case HBOS_SYS_WIN_INFO: {
            uint32_t tid = task_current() ? task_current()->id : 0;
            return (uint64_t)(long)gui_service_window_info(
                tid, (int *)f->a0, (int *)f->a1);
        }
        case HBOS_SYS_WIN_CLEAR: {
            uint32_t tid = task_current() ? task_current()->id : 0;
            gui_service_window_clear(tid, (uint32_t)f->a0);
            return 0;
        }
        case HBOS_SYS_WIN_FILL: {
            uint32_t tid = task_current() ? task_current()->id : 0;
            gui_service_window_fill(tid, (int)f->a0, (int)f->a1,
                                    (int)f->a2, (int)f->a3, (uint32_t)f->a4);
            return 0;
        }
        case HBOS_SYS_WIN_TEXT: {
            uint32_t tid = task_current() ? task_current()->id : 0;
            gui_service_window_text(tid, (int)f->a0, (int)f->a1,
                                    (const char *)f->a2, (uint32_t)f->a3);
            return 0;
        }
        case HBOS_SYS_WIN_PRESENT: {
            uint32_t tid = task_current() ? task_current()->id : 0;
            gui_service_window_present(tid);
            return 0;
        }
        case HBOS_SYS_WIN_POLL: {
            uint32_t tid = task_current() ? task_current()->id : 0;
            return (uint64_t)(long)gui_service_window_poll(tid, (int *)f->a0);
        }
        case HBOS_SYS_WIN_CLOSE: {
            uint32_t tid = task_current() ? task_current()->id : 0;
            gui_service_window_close(tid);
            return 0;
        }

        case HBOS_SYS_DLOPEN: {
            const char *path = (const char *)f->a0;
            if (!path) return (uint64_t)(-EFAULT);
            vfs_node_t *node = vfs_lookup(path);
            if (!node || node->type != VFS_NODE_FILE) return 0;
            void *handle = ldso_load_vfs_path(node, path);
            return (uint64_t)(uintptr_t)handle;
        }

        case HBOS_SYS_DLSYM: {
            void *handle = (void *)f->a0;
            const char *name = (const char *)f->a1;
            const char *version = (const char *)f->a2;
            void *addr = version ?
                ldso_dlsym_version(handle, name, version) :
                ldso_dlsym(handle, name);
            return (uint64_t)(uintptr_t)addr;
        }

        case HBOS_SYS_DLCLOSE: {
            void *handle = (void *)f->a0;
            return (uint64_t)(long)ldso_close(handle);
        }

        case HBOS_SYS_DLINIT_NEXT:
            return (uint64_t)ldso_init_next((void *)f->a0, f->a1);

        case HBOS_SYS_DLFINI_NEXT:
            return (uint64_t)ldso_fini_next((void *)f->a0, f->a1);

        case HBOS_SYS_DLTLS_GET:
            return (uint64_t)ldso_tls_get_addr((uint32_t)f->a0, f->a1);

        case HBOS_SYS_DLIFUNC_NEXT:
            return (uint64_t)ldso_ifunc_next((void *)f->a0, f->a1);

        case HBOS_SYS_DLIFUNC_APPLY:
            return (uint64_t)(long)ldso_ifunc_apply(
                (void *)f->a0, f->a1, (uintptr_t)f->a2);

        case HBOS_SYS_RENAME: {
            const char *oldp = (const char *)f->a0;
            const char *newp = (const char *)f->a1;
            if (oldp && newp && linux_compat_overlay_is_path(oldp) &&
                linux_compat_overlay_is_path(newp)) {
                return finish_syscall(linux_compat_shm_rename(oldp, newp));
            }
            return finish_syscall(posix_rename(
                oldp, newp, (unsigned int)f->a2));
        }

        case HBOS_SYS_HAX_EXISTS: {
            const char *name = (const char *)f->a0;
            if (!name) return 0;
            return hax_app_find(name) ? 1 : 0;
        }

        case HBOS_SYS_WIN2: {
            uint32_t tid = task_current() ? task_current()->id : 0;
            return (uint64_t)(long)gui_service_window_v2(
                tid, (uint32_t)f->a0, (int)f->a1, (void *)f->a2);
        }

        case HBOS_SYS_WIN_BLIT: {
            uint32_t tid = task_current() ? task_current()->id : 0;
            gui_service_window_blit(tid, (int)f->a0, (int)f->a1,
                                    (int)f->a2, (int)f->a3,
                                    (const uint32_t *)f->a4, (int)f->a5);
            return 0;
        }

        case HBOS_SYS_HTTPS_GET: {
            const char *host = (const char *)f->a0;
            const char *path = (const char *)f->a3;
            char *out = (char *)f->a4;
            uint32_t out_cap = (uint32_t)f->a5;
            if (!host || !host[0] || !path || path[0] != '/' || !out ||
                out_cap < 2 || out_cap > SYSCALL_HTTPS_MAX_SIZE)
                return (uint64_t)(-EINVAL);
            uint32_t out_len = 0;
            int status = tls_https_get(
                host, (uint32_t)f->a1, (uint16_t)f->a2, path,
                out, out_cap, &out_len);
            return status < 0 ? (uint64_t)(-EIO) : (uint64_t)out_len;
        }

        case HBOS_SYS_HTTPS_GET_V2: {
            const hbos_https_request_v2_t *request =
                (const hbos_https_request_v2_t *)f->a0;
            if (!request ||
                request->version != HBOS_HTTPS_REQUEST_V2_VERSION ||
                request->ca_pem_length == 0 ||
                request->ca_pem_length > 128U * 1024U ||
                request->output_capacity < 2 ||
                request->output_capacity > SYSCALL_HTTPS_MAX_SIZE)
                return (uint64_t)(-EINVAL);
            uint32_t out_len = 0;
            int status = secure_https_get(request, &out_len);
            return status < 0 ? (uint64_t)(-EIO) : (uint64_t)out_len;
        }

        case HBOS_SYS_POLL: {
            int ret = linux_compat_poll((linux_pollfd_t *)f->a0,
                                        (uint32_t)f->a1, (int)f->a2);
            return finish_syscall(ret);
        }

        /* ppoll(fds, nfds, timespec*, sigset*, sigsetsize)
         *
         * Chromium 的事件循环就停在这里（原来的 "unimplemented nr=271"）。
         * 和 poll 的唯一实质差别是超时用 timespec：纳秒精度，而且分
         * "绝对/相对"由第二个参数决定，用的是相对超时。
         *
         * sigmask 直接忽略：HBOS 的信号模型里没有"等待期间原子地换信号
         * 掩码"这个语义，忽略它只会让信号晚一点送达，不会丢。 */
        case HBOS_SYS_PPOLL: {
            static int ppoll_trace_budget = 6;
            int timeout_ms = -1;
            const uint64_t *ts = (const uint64_t *)(uintptr_t)f->a2;
            if (ts && linux_user_range_mapped((uint64_t)(uintptr_t)ts, 16)) {
                uint64_t seconds = ts[0];
                uint64_t nanos = ts[1];
                if (seconds > 0x7fffffffULL) seconds = 0x7fffffffULL;
                uint64_t millis = seconds * 1000ULL + nanos / 1000000ULL;
                if (millis > 0x7fffffffULL) millis = 0x7fffffffULL;
                timeout_ms = (int)millis;
            }
            int ret = linux_compat_poll((linux_pollfd_t *)f->a0,
                                        (uint32_t)f->a1, timeout_ms);
            /* 诊断：Chromium 连上 Wayland 后不再发请求，怀疑它卡在这里。
             * 打印 nfds / 超时 / 返回值，就能区分"等错了 fd"和"根本没等到"。
             * 只打前 6 条，正常运行时不会刷屏。 */
            if (linux_debug_syscall_dump && ppoll_trace_budget > 0) {
                ppoll_trace_budget--;
                console_puts("[PPOLL] nfds=");
                trace_put_udec(f->a1);
                console_puts(" to=");
                trace_put_udec((uint64_t)(timeout_ms < 0
                                           ? 0xffffffffu
                                           : (uint32_t)timeout_ms));
                console_puts(" ret=");
                trace_put_udec((uint64_t)(uint32_t)ret);
                console_putchar('\n');
            }
            return finish_syscall(ret);
        }

        case HBOS_SYS_PSELECT6: {
            /* [A/B 实验] 暂时恢复成未实现，用于验证它是否是面板消失的原因。
             * 15:03 那一轮（面板与窗口同屏）用的内核里还没有 pselect6。 */
            static int pselect6_enabled = -1;
            if (pselect6_enabled < 0) {
                pselect6_enabled = 1;   /* 1 = 启用 */
            }
            if (!pselect6_enabled) return (uint64_t)(-ENOSYS);
            /* pselect6(nfds, readfds, writefds, exceptfds, timeout, sigmask)
             *
             * bash 的交互式命令行用它在 read(0) 之前等键盘；之前完全没实现，
             * 日志里刷 "unimplemented nr=270"，Konsole 里敲键毫无反应。
             *
             * fd_set 是位图。这里把它转成 pollfd 数组，复用 ppoll 那条
             * linux_compat_poll 路径，返回后再把就绪位写回用户位图。
             * exceptfds 与 sigmask 忽略：HBOS 没有"异常条件"语义，
             * 也没有"等待期间原子替换信号掩码"的能力（忽略只会让信号
             * 晚一点送达，不会丢）。 */
            int nfds = (int)f->a0;
            uint8_t *rfds = (uint8_t *)(uintptr_t)f->a1;
            uint8_t *wfds = (uint8_t *)(uintptr_t)f->a2;
            const uint64_t *ts = (const uint64_t *)(uintptr_t)f->a4;
            int timeout_ms = -1;

            if (ts && linux_user_range_mapped((uint64_t)(uintptr_t)ts, 16)) {
                uint64_t seconds = ts[0];
                uint64_t nanos = ts[1];
                if (seconds > 0x7fffffffULL) seconds = 0x7fffffffULL;
                uint64_t millis = seconds * 1000ULL + nanos / 1000000ULL;
                if (millis > 0x7fffffffULL) millis = 0x7fffffffULL;
                timeout_ms = (int)millis;
            }
            if (nfds < 0) return (uint64_t)(-EINVAL);
            if (nfds > POSIX_MAX_FDS) nfds = POSIX_MAX_FDS;

            linux_pollfd_t *pfds = NULL;
            int16_t *map = NULL;
            if (nfds > 0) {
                pfds = (linux_pollfd_t *)kmalloc((size_t)nfds * sizeof(linux_pollfd_t));
                map = (int16_t *)kmalloc((size_t)nfds * sizeof(int16_t));
                if (!pfds || !map) {
                    if (pfds) kfree(pfds);
                    if (map) kfree(map);
                    return (uint64_t)(-ENOMEM);
                }
            }
            int n = 0;
            for (int fd = 0; fd < nfds; fd++) {
                int16_t ev = 0;
                if (rfds && (rfds[fd >> 3] & (1u << (fd & 7)))) ev |= 0x001; /* POLLIN  */
                if (wfds && (wfds[fd >> 3] & (1u << (fd & 7)))) ev |= 0x004; /* POLLOUT */
                if (!ev) continue;
                pfds[n].fd = fd;
                pfds[n].events = ev;
                pfds[n].revents = 0;
                map[n] = (int16_t)fd;
                n++;
            }

            int ret = linux_compat_poll(pfds, (uint32_t)n, timeout_ms);

            size_t nbytes = (size_t)((nfds + 7) / 8);
            if (rfds && nbytes && linux_user_range_mapped((uint64_t)(uintptr_t)rfds, nbytes)) {
                for (size_t i = 0; i < nbytes; i++) rfds[i] = 0;
                for (int i = 0; i < n; i++) {
                    if (pfds[i].revents & 0x001) {
                        int fd = map[i];
                        rfds[fd >> 3] |= (uint8_t)(1u << (fd & 7));
                    }
                }
            }
            if (wfds && nbytes && linux_user_range_mapped((uint64_t)(uintptr_t)wfds, nbytes)) {
                for (size_t i = 0; i < nbytes; i++) wfds[i] = 0;
                for (int i = 0; i < n; i++) {
                    if (pfds[i].revents & 0x004) {
                        int fd = map[i];
                        wfds[fd >> 3] |= (uint8_t)(1u << (fd & 7));
                    }
                }
            }
            if (pfds) kfree(pfds);
            if (map) kfree(map);
            return finish_syscall(ret);
        }

        case HBOS_SYS_PIPE2: {
            int ret = linux_compat_pipe2((int *)f->a0, (int)f->a1);
            return finish_syscall(ret);
        }

        case HBOS_SYS_EVENTFD2: {
            int ret = linux_compat_eventfd2((uint32_t)f->a0, (int)f->a1);
            return finish_syscall(ret);
        }

        case HBOS_SYS_EPOLL_CREATE1: {
            int ret = linux_compat_epoll_create1((int)f->a0);
            return finish_syscall(ret);
        }

        case HBOS_SYS_EPOLL_CTL: {
            int ret = linux_compat_epoll_ctl(
                (int)f->a0, (int)f->a1, (int)f->a2,
                (const linux_epoll_event_t *)f->a3);
            return finish_syscall(ret);
        }

        case HBOS_SYS_EPOLL_WAIT: {
            int ret = linux_compat_epoll_wait(
                (int)f->a0, (linux_epoll_event_t *)f->a1,
                (int)f->a2, (int)f->a3);
            return finish_syscall(ret);
        }

        case HBOS_SYS_SCHED_YIELD:
            task_yield_if_runnable();
            return 0;

        case HBOS_SYS_GETRANDOM:
            return (uint64_t)linux_compat_getrandom(
                (void *)f->a0, (size_t)f->a1, (unsigned int)f->a2);

        case HBOS_SYS_FUTEX: {
            int operation = (int)f->a1;
            const void *timeout = (const void *)f->a3;
            linux_x86_timespec_t pit_deadline;
            /* WAIT_BITSET uses an absolute deadline (CLOCK_REALTIME if bit 8
             * is set, else CLOCK_MONOTONIC). Convert to PIT-based deadline so
             * linux_compat_futex6 never mixes TSC clock_gettime with PIT ticks. */
            if ((operation & 127) == 9 && timeout) {
                const linux_x86_timespec_t *requested = timeout;
                if (requested->seconds < 0 || requested->nanoseconds < 0 ||
                    requested->nanoseconds >= 1000000000LL) {
                    return (uint64_t)(int64_t)-EINVAL;
                }
                linux_x86_timespec_t now;
                linux_clock_now((operation & 256) ? 0 : 1, &now);
                int64_t dsec = requested->seconds - now.seconds;
                int64_t dnsec = requested->nanoseconds - now.nanoseconds;
                if (dnsec < 0) {
                    dnsec += 1000000000LL;
                    dsec--;
                }
                if (dsec < 0 || (dsec == 0 && dnsec <= 0)) {
                    uint32_t *uaddr = (uint32_t *)f->a0;
                    if (!uaddr || ((uintptr_t)uaddr & 3U))
                        return (uint64_t)(int64_t)-EINVAL;
                    if (__atomic_load_n(uaddr, __ATOMIC_SEQ_CST) != (uint32_t)f->a2)
                        return (uint64_t)(int64_t)-EAGAIN;
                    return (uint64_t)(int64_t)-ETIMEDOUT;
                }
                uint32_t hz = pit_get_frequency_hz();
                if (!hz) hz = 100;
                uint64_t ticks = pit_get_ticks();
                int64_t pit_sec = (int64_t)(ticks / hz);
                int64_t pit_nsec = (int64_t)(((ticks % hz) * 1000000000ULL) / hz);
                pit_deadline.seconds = pit_sec + dsec;
                pit_deadline.nanoseconds = pit_nsec + dnsec;
                if (pit_deadline.nanoseconds >= 1000000000LL) {
                    pit_deadline.nanoseconds -= 1000000000LL;
                    pit_deadline.seconds++;
                }
                timeout = &pit_deadline;
                operation &= ~256;
            }
            errno = 0;
            int ret = linux_compat_futex6((uint32_t *)f->a0, operation,
                                          (uint32_t)f->a2, timeout,
                                          (uint32_t *)f->a4,
                                          (uint32_t)f->a5);
            int futex_err = errno;
            if (ret < 0 && futex_err != EAGAIN &&
                futex_err != ETIMEDOUT && futex_err != EINTR) {
                static int futex_err_logs;
                if (futex_err_logs < 32) {
                    futex_err_logs++;
                    console_puts("[FUTEX-ERR] pid=");
                    trace_put_udec(task_get_id());
                    console_puts(" op=0x");
                    trace_put_hex((uint64_t)(uint32_t)operation);
                    console_puts(" val=");
                    trace_put_udec((uint64_t)(uint32_t)f->a2);
                    console_puts(" bitset=0x");
                    trace_put_hex((uint64_t)(uint32_t)f->a5);
                    console_puts(" addr=0x");
                    trace_put_hex(f->a0);
                    console_puts(" errno=");
                    trace_put_udec((uint64_t)futex_err);
                    console_putchar('\n');
                }
            }
            if (ret < 0 && futex_err == 0)
                return (uint64_t)(int64_t)-EAGAIN;
            if (ret < 0)
                return (uint64_t)(int64_t)-futex_err;
            return (uint64_t)(int64_t)ret;
        }

        case HBOS_SYS_ARCH_PRCTL: {
            const int ARCH_SET_FS = 0x1002;
            const int ARCH_GET_FS = 0x1003;
            int operation = (int)f->a0;
            /* 栈 canary 存在 TCB(fs:0x28)；__stack_chk_fail 说明 canary 对不上。
             * 记录每次 ARCH_SET_FS 的值，确认是否有谁把 fs_base 改到了
             * 别的线程/别的地址（前 8 次即可，正常程序只会设一两次）。 */
            if (operation == ARCH_SET_FS) {
                static int fs_logs;
                if (linux_debug_syscall_dump && fs_logs < 8) {
                    fs_logs++;
                    console_puts("[TLSC] ARCH_SET_FS pid=");
                    trace_put_udec(task_get_id());
                    console_puts(" fs=0x");
                    trace_put_hex(f->a1);
                    console_putchar('\n');
                }
                /* 设置失败必须报出来：失败后 fs_base 仍是 0，动态链接器
                 * 一访问 TLS 就 General Protection Fault（rip 落在
                 * 0x1200_xxxx_xxxx = ELF_INTERP_BASE），而现场只看到
                 * "user General Protection Fault err=0"，看不出根因。 */
                int fs_result = task_set_fs_base(f->a1);
                if (fs_result != 0) {
                    console_puts("[TLSC] ARCH_SET_FS FAILED pid=");
                    trace_put_udec(task_get_id());
                    console_puts(" want=0x");
                    trace_put_hex(f->a1);
                    console_puts(" ret=");
                    trace_put_udec((uint64_t)(int64_t)fs_result);
                    console_putchar('\n');
                    return (uint64_t)(-EINVAL);
                }
                return 0;
            }
            if (operation == ARCH_GET_FS) {
                uint64_t *output = (uint64_t *)f->a1;
                if (!output) return (uint64_t)(-EFAULT);
                *output = task_get_fs_base();
                return 0;
            }
            return (uint64_t)(-EINVAL);
        }

        case HBOS_SYS_CLONE_THREAD: {
            int tid = task_clone_user_thread(
                (const hbos_clone_request_t *)f->a0);
            return tid < 0 ? (uint64_t)(-EINVAL) : (uint64_t)tid;
        }

        case HBOS_SYS_SET_TID_ADDRESS: {
            int tid = task_set_tid_address((uint32_t *)f->a0);
            return tid < 0 ? (uint64_t)(-EFAULT) : (uint64_t)tid;
        }

        case HBOS_SYS_SET_ROBUST_LIST:
            return task_set_robust_list((void *)f->a0, (size_t)f->a1) == 0 ?
                   0 : (uint64_t)(-EINVAL);

        case HBOS_SYS_GET_ROBUST_LIST:
            return task_get_robust_list((int)f->a0, (void **)f->a1,
                                        (size_t *)f->a2) == 0 ?
                   0 : (uint64_t)(-ESRCH);

        case HBOS_SYS_SOCKETPAIR: {
            int domain = (int)f->a0;
            if (domain != 1) return (uint64_t)(-EAFNOSUPPORT);
            int ret = linux_compat_unix_socketpair(
                (int)f->a1, (int)f->a2, (int *)f->a3);
            return finish_syscall(ret);
        }

        case HBOS_SYS_GETSOCKOPT: {
            int fd = (int)f->a0;
            task_t *cur = task_current();
            if (!cur || !cur->fd_table || fd < 0 ||
                fd >= POSIX_MAX_FDS ||
                !cur->fd_table->entries[fd].used)
                return (uint64_t)(-EBADF);
            if (cur->fd_table->entries[fd].type == FD_UNIX)
                return finish_syscall(linux_compat_unix_getsockopt(
                    fd, (int)f->a1, (int)f->a2,
                    (void *)f->a3, (uint32_t *)f->a4));
            if ((int)f->a1 != 1 || !f->a3 || !f->a4)
                return (uint64_t)(-ENOPROTOOPT);
            uint32_t *length = (uint32_t *)f->a4;
            if (*length < sizeof(int)) return (uint64_t)(-EINVAL);
            /* Chromium 会查询这些选项来定尺寸；TCP_NODELAY 在 level 6 */
            switch ((int)f->a2) {
                case 3: /* SO_TYPE */
                    *(int *)f->a3 = cur->fd_table->entries[fd].type == FD_UDP ? 2 : 1;
                    break;
                case 4: { /* SO_ERROR：非阻塞 connect 完成报告 */
                    net_tcp_conn_t *conn = (net_tcp_conn_t *)
                        cur->fd_table->entries[fd].node;
                    int err = 0;
                    if (conn) {
                        int fc = net_tcp_finish_connect(conn);
                        err = (fc == 1) ? EINPROGRESS : 0;
                    }
                    *(int *)f->a3 = err;
                    break;
                }
                case 7: /* SO_SNDBUF */
                    *(int *)f->a3 = 16384;
                    break;
                case 8: /* SO_RCVBUF */
                    *(int *)f->a3 = 8192;
                    break;
                case 2:  /* SO_REUSEADDR */
                case 9:  /* SO_KEEPALIVE */
                case 13: /* SO_OOBINLINE */
                default:
                    *(int *)f->a3 = 0;
                    break;
            }
            *length = sizeof(int);
            return 0;
        }

        case HBOS_SYS_SETSOCKOPT: {
            int fd = (int)f->a0;
            task_t *cur = task_current();
            if (!cur || !cur->fd_table || fd < 0 ||
                fd >= POSIX_MAX_FDS ||
                !cur->fd_table->entries[fd].used)
                return (uint64_t)(-EBADF);
            if (cur->fd_table->entries[fd].type == FD_UNIX)
                return finish_syscall(linux_compat_unix_setsockopt(
                    fd, (int)f->a1, (int)f->a2,
                    (const void *)f->a3, (uint32_t)f->a4));
            /* AF_INET：SO_REUSEADDR/SO_KEEPALIVE/SO_SNDBUF/SO_RCVBUF
             * (level 1) 与 TCP_NODELAY (level 6) 接受为 no-op 成功 */
            if (!f->a3) return (uint64_t)(-EFAULT);
            if ((int)f->a1 == 1 && (uint32_t)f->a4 >= sizeof(int)) {
                int v = *(const int *)f->a3;
                if ((int)f->a2 == 2) {
                    if (v) cur->fd_table->entries[fd].sock_opts |= FD_SOCK_REUSEADDR;
                    else cur->fd_table->entries[fd].sock_opts &= (uint8_t)~FD_SOCK_REUSEADDR;
                } else if ((int)f->a2 == 15) {
                    if (v) cur->fd_table->entries[fd].sock_opts |= FD_SOCK_REUSEPORT;
                    else cur->fd_table->entries[fd].sock_opts &= (uint8_t)~FD_SOCK_REUSEPORT;
                }
            } else if ((int)f->a1 == 6 && (int)f->a2 == 1 &&
                       (uint32_t)f->a4 >= sizeof(int) && *(const int *)f->a3) {
                cur->fd_table->entries[fd].sock_opts |= FD_SOCK_NODELAY;
            }
            return 0;
        }

        case HBOS_SYS_SHUTDOWN: {
            int fd = (int)f->a0;
            task_t *cur = task_current();
            if (!cur || !cur->fd_table || fd < 0 ||
                fd >= POSIX_MAX_FDS ||
                !cur->fd_table->entries[fd].used)
                return (uint64_t)(-EBADF);
            if (cur->fd_table->entries[fd].type == FD_UNIX)
                return finish_syscall(
                    linux_compat_unix_shutdown(fd, (int)f->a1));
            return 0;
        }

        case HBOS_SYS_GETSOCKNAME:
        case HBOS_SYS_GETPEERNAME: {
            int fd = (int)f->a0;
            task_t *cur = task_current();
            if (!cur || !cur->fd_table || fd < 0 ||
                fd >= POSIX_MAX_FDS ||
                !cur->fd_table->entries[fd].used)
                return (uint64_t)(-EBADF);
            if (cur->fd_table->entries[fd].type == FD_UDP) {
                uint32_t ip; uint16_t port;
                int error = net_udp_name((int)cur->fd_table->entries[fd].compat_id,
                    f->nr == HBOS_SYS_GETPEERNAME, &ip, &port);
                if (!error) linux_udp_export((void *)f->a1,
                                             (uint32_t *)f->a2, ip, port);
                return (uint64_t)(int64_t)error;
            }
            if (cur->fd_table->entries[fd].type == FD_NETLINK) {
                if (f->nr == HBOS_SYS_GETPEERNAME)
                    return (uint64_t)(-ENOTCONN);
                return finish_syscall(linux_compat_netlink_name(
                    fd, (void *)f->a1, (uint32_t *)f->a2));
            }
            if (cur->fd_table->entries[fd].type == FD_SOCKET) {
                net_tcp_conn_t *conn =
                    (net_tcp_conn_t *)cur->fd_table->entries[fd].node;
                if (f->nr == HBOS_SYS_GETPEERNAME) {
                    if (!conn) return (uint64_t)(-ENOTCONN);
                    linux_ipv4_be_export((void *)f->a1, (uint32_t *)f->a2,
                                         conn->peer, conn->dport);
                } else {
                    uint16_t port = conn ? conn->sport
                                         : cur->fd_table->entries[fd].local_port;
                    linux_ipv4_be_export((void *)f->a1, (uint32_t *)f->a2,
                                         net_primary_ip(), port);
                }
                return 0;
            }
            if (cur->fd_table->entries[fd].type != FD_UNIX)
                return (uint64_t)(-EOPNOTSUPP);
            if (linux_compat_is_loopback_socket(fd))
                return finish_syscall(linux_compat_loopback_name(
                    fd, f->nr == HBOS_SYS_GETPEERNAME,
                    (void *)f->a1, (uint32_t *)f->a2));
            int result = f->nr == HBOS_SYS_GETSOCKNAME ?
                linux_compat_unix_getsockname(
                    fd, (void *)f->a1, (uint32_t *)f->a2) :
                linux_compat_unix_getpeername(
                    fd, (void *)f->a1, (uint32_t *)f->a2);
            return finish_syscall(result);
        }

        case HBOS_SYS_WEB_FETCH: {
            const hbos_web_fetch_request_t *request =
                (const hbos_web_fetch_request_t *)f->a0;
            if (!request || request->version != HBOS_WEB_FETCH_VERSION ||
                !request->host || !request->path || !request->output ||
                request->path[0] != '/' ||
                request->output_capacity < 2 ||
                request->output_capacity > SYSCALL_HTTPS_MAX_SIZE ||
                strnlen(request->host, 256) >= 256 ||
                strnlen(request->path, 2048) >= 2048)
                return (uint64_t)(-EINVAL);

            uint32_t ip = 0;
            if (net_dns_resolve(request->host, &ip) < 0)
                return (uint64_t)(-EHOSTUNREACH);

            uint32_t out_len = 0;
            int status;
            if (request->flags & HBOS_WEB_FETCH_HTTPS) {
                status = tls_https_get_with_idle_limit(
                    request->host, ip, request->port ? request->port : 443,
                    request->path, request->output,
                    request->output_capacity, &out_len, 80);
            } else {
                status = net_http_request(
                    "GET", request->host, ip,
                    request->port ? request->port : 80,
                    request->path, request->output,
                    request->output_capacity, &out_len);
            }
            return status < 0 ? (uint64_t)(-EIO) : (uint64_t)out_len;
        }

        case HBOS_SYS_DNS_RESOLVE: {
            /* getaddrinfo/gethostbyname 的底层：net_dns_resolve(name, ip4) */
            const char *name = (const char *)f->a0;
            uint32_t *out_ip = (uint32_t *)f->a1;
            if (!name || !out_ip) return (uint64_t)(-EINVAL);
            if (strnlen(name, 256) >= 256) return (uint64_t)(-EINVAL);
            if (net_dns_resolve(name, out_ip) < 0)
                return (uint64_t)(-EHOSTUNREACH);
            return 0;
        }

        case HBOS_SYS_TIMERFD_CREATE:
            return finish_syscall(linux_compat_timerfd_create(
                (int)f->a0, (int)f->a1));

        case HBOS_SYS_TIMERFD_SETTIME:
            return finish_syscall(linux_compat_timerfd_settime(
                (int)f->a0, (int)f->a1, (const void *)f->a2,
                (void *)f->a3));

        case HBOS_SYS_TIMERFD_GETTIME:
            return finish_syscall(linux_compat_timerfd_gettime(
                (int)f->a0, (void *)f->a1));

        case HBOS_SYS_MEMFD_CREATE: {
            int fd = linux_compat_memfd_create(
                (const char *)f->a0, (unsigned int)f->a1);
            if (fd < 0) {
                console_puts("[MEMFD-FAIL] name=");
                console_puts(f->a0 ? (const char *)(uintptr_t)f->a0
                                   : "(null)");
                console_puts(" flags=0x");
                trace_put_hex(f->a1);
                console_puts(" errno=");
                trace_put_udec((uint64_t)(errno > 0 ? errno : EINVAL));
                console_putchar('\n');
                return (uint64_t)(-(errno > 0 ? errno : EINVAL));
            }
            return (uint64_t)fd;
        }

        case HBOS_SYS_SENDMSG:
            return linux_message_io(
                (int)f->a0, (linux_x86_msghdr_t *)f->a1,
                (int)f->a2, 1);

        case HBOS_SYS_RECVMSG:
            return linux_message_io(
                (int)f->a0, (linux_x86_msghdr_t *)f->a1,
                (int)f->a2, 0);

        default:
            return (uint64_t)(-ENOSYS);
    }
}

/* ── 最近 Linux 系统调用环形缓冲（调试用）────────────────────────────
 *
 * 大型程序失败时，"最后做了什么"比"崩在哪"更有用。这里把每条 Linux
 * 调用的 (nr, a0, a1, 返回值) 记进 128 项环，用户态异常时由
 * isr_handler 调 linux_syscall_trace_dump() 打出来。open/openat 额外
 * 打印路径字符串，足以判断是"没找到文件"还是"打开了但后续失败"。
 * 只在诊断时输出，正常路径开销是两条 16 字节写入。 */
/* 环形缓冲必须够深才能覆盖"失败之前的那一段"：Chromium 起 zygote 时，
 * fork 之后父子加起来要跑几百条调用，128 条会被完全冲掉，
 * dump 出来只剩 fork 之后的残片，看不到 socketpair 是怎么建的。 */
#define LINUX_TRACE_DEPTH 512
typedef struct {
    uint16_t number;
    uint16_t flags;      /* bit0: 负返回值 */
    uint32_t pid;        /* 发起这次调用的任务 id：fork 之后父子都在跑，
                          * 不带 pid 就分不清"这条是子进程发的还是父进程
                          * 发的"，zygote 那种"子进程零 syscall"的场景
                          * 全靠这一列才看得出来。 */
    uint64_t a0;
    uint64_t a1;
    int64_t  result;
    char     text[120];   /* open/openat/readlink 的路径：调用当场复制，
                          * 事后用户缓冲可能已被释放，不能在 dump 时再读 */
} linux_trace_entry_t;

static linux_trace_entry_t g_linux_trace[LINUX_TRACE_DEPTH];
static uint32_t g_linux_trace_head;
static uint32_t g_linux_trace_count;

static void linux_trace_push(uint64_t number, uint64_t a0, uint64_t a1,
                             int64_t result) {
    linux_trace_entry_t *slot = &g_linux_trace[g_linux_trace_head];
    slot->number = (uint16_t)number;
    slot->flags = result < 0 ? 1 : 0;
    slot->pid = task_current() ? (uint32_t)task_current()->id : 0;
    slot->a0 = a0;
    slot->a1 = a1;
    slot->result = result;
    /* 只有 open/openat/execve/access 这几类才值得抓路径字符串：抓一次要
     * 逐字节读用户内存并把 120 字节写进环形缓冲。其余调用把首字符置 0
     * 就够 dump 时判断"这条没有路径"了 —— 这是 syscall 热路径，fork 之后
     * 子进程要连做上百次调用，每多一次 memset 都在 TCG 下被放大。 */
    slot->text[0] = '\0';
    if (number == 2 || number == 257 || number == 89 || number == 21) {
        uint64_t pointer = (number == 257 || number == 21) ? a1 : a0;
        if (pointer && pointer < 0x0000800000000000ULL &&
            vmm_get_phys(pointer & ~(uint64_t)(PAGE_SIZE - 1))) {
            for (uint32_t i = 0; i + 1 < sizeof(slot->text); i++) {
                char c = *(volatile char *)(uintptr_t)(pointer + i);
                slot->text[i] = c;
                if (!c) break;
            }
            slot->text[sizeof(slot->text) - 1] = '\0';
        }
    }
    g_linux_trace_head = (g_linux_trace_head + 1) % LINUX_TRACE_DEPTH;
    if (g_linux_trace_count < LINUX_TRACE_DEPTH) g_linux_trace_count++;
}

/* 只在确认映射存在后逐字符读用户串，避免野指针把内核读崩。 */
static void linux_trace_put_string(uint64_t address, uint32_t limit) {
    if (!address) return;
    console_putchar('"');
    for (uint32_t i = 0; i < limit; i++) {
        char c = *(volatile char *)(uintptr_t)(address + i);
        if (!c) break;
        console_putchar((c >= 0x20 && c < 0x7f) ? c : '.');
    }
    console_putchar('"');
}

void linux_syscall_trace_dump(void) {
    if (!g_linux_trace_count) return;
    console_puts("--- last linux syscalls (oldest first) ---\n");
    uint32_t start = (g_linux_trace_head + LINUX_TRACE_DEPTH -
                      g_linux_trace_count) % LINUX_TRACE_DEPTH;
    for (uint32_t i = 0; i < g_linux_trace_count; i++) {
        const linux_trace_entry_t *entry =
            &g_linux_trace[(start + i) % LINUX_TRACE_DEPTH];
        console_puts("  pid=");
        trace_put_udec(entry->pid);
        console_puts(" nr=");
        trace_put_udec(entry->number);
        console_puts(" ret=");
        if (entry->flags & 1) {
            console_putchar('-');
            trace_put_udec((uint64_t)(-entry->result));
        } else {
            trace_put_udec((uint64_t)entry->result);
        }
        console_puts(" a0=");
        trace_put_hex(entry->a0);
        console_puts(" a1=");
        trace_put_hex(entry->a1);
        if (entry->text[0]) {
            console_puts(" path=");
            linux_trace_put_string((uint64_t)(uintptr_t)entry->text, 119);
        }
        console_putchar('\n');
    }
}

/* ── 按 nr 聚合的 syscall 计数 + 累计耗时（`setenv sysprof 1`）──────────
 *
 * 为什么要有它：原来想定位热点只能开 `setenv tracepid <pid>` 逐条打印，
 * 那既拖慢被观测的程序（串口是逐字符模拟的），又得事后自己数。热点排行
 * 要的是"每个 nr 调了多少次、一共花了多久"，聚合在产生数据的地方做，
 * 串口上只留一份汇总表。
 *
 * 计时用 rdtsc 而不是 PIT tick：PIT 是 100 Hz，单条调用几乎总是 0 tick，
 * 累加出来全是 0。rdtsc 的绝对频率随宿主而变，所以这里只把它当**相对**
 * 量用：输出的是"该 nr 占总耗时的百分比"和原始 tick 数，跨机器比较看
 * 百分比，同一台机器前后对比看 tick。
 *
 * 默认关闭。关闭时每次调用只多一条 `if (!g_linux_prof_on)`，热路径不受影响；
 * 打开后每条调用多两次 rdtsc + 两次累加，在 TCG 下这个开销本身也会被计入
 * （所有 nr 一起变慢，占比仍然可信，绝对值不可信——文档里已注明）。 */
#define LINUX_PROF_NR_MAX 512
typedef struct {
    uint64_t count;
    uint64_t ticks;
} linux_prof_slot_t;

static linux_prof_slot_t g_linux_prof[LINUX_PROF_NR_MAX];
/* nr >= LINUX_PROF_NR_MAX 的调用合并成一个桶：真实程序里极少见，
 * 但不合并的话这些调用会从统计里凭空消失，总占比就对不上了。 */
static linux_prof_slot_t g_linux_prof_high;
static uint64_t g_linux_prof_total_ticks;
static uint64_t g_linux_prof_total_count;
static int g_linux_prof_on;

static inline uint64_t linux_prof_tsc(void) {
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

void linux_syscall_prof_set(int on) { g_linux_prof_on = on ? 1 : 0; }
int linux_syscall_prof_enabled(void) { return g_linux_prof_on; }

void linux_syscall_prof_reset(void) {
    for (uint32_t i = 0; i < LINUX_PROF_NR_MAX; i++) {
        g_linux_prof[i].count = 0;
        g_linux_prof[i].ticks = 0;
    }
    g_linux_prof_high.count = 0;
    g_linux_prof_high.ticks = 0;
    g_linux_prof_total_ticks = 0;
    g_linux_prof_total_count = 0;
}

/* 记录一次已完成的调用。t0 是进入分发前读到的 tsc。 */
static void linux_prof_record(uint64_t number, uint64_t t0) {
    uint64_t delta = linux_prof_tsc() - t0;
    linux_prof_slot_t *slot =
        number < LINUX_PROF_NR_MAX ? &g_linux_prof[number] : &g_linux_prof_high;
    slot->count++;
    slot->ticks += delta;
    g_linux_prof_total_count++;
    g_linux_prof_total_ticks += delta;
}

/* 一行：`   nr      count     tsc     pct`。pct 保留两位小数（整数运算），
 * 因为单个 nr 的占比常常只有零点几个百分点，只打整数会把它们全抹成 0。 */
static void linux_prof_put_row(uint64_t number, const linux_prof_slot_t *slot,
                               uint64_t total_ticks) {
    char pad[6];
    int digits = 0;
    for (uint64_t v = number; v; v /= 10) digits++;
    if (number == 0) digits = 1;
    for (int i = 0; i < 6 - digits; i++) pad[i] = ' ';
    for (int i = 0; i < 6 - digits; i++) console_putchar(pad[i]);
    if (number >= LINUX_PROF_NR_MAX) {
        /* 合并桶：打 `>=512` 而不是编一个假的 nr。 */
        console_puts(">=512");
    } else {
        trace_put_udec(number);
    }
    console_puts("  ");
    trace_put_udec(slot->count);
    console_puts("  ");
    trace_put_udec(slot->ticks);
    console_puts("  ");
    if (total_ticks) {
        /* pct*100 用整数算，避免内核里引入浮点（-mno-80387）。 */
        uint64_t hundredths = slot->ticks * 10000ULL / total_ticks;
        trace_put_udec(hundredths / 100);
        console_putchar('.');
        uint64_t frac = hundredths % 100;
        if (frac < 10) console_putchar('0');
        trace_put_udec(frac);
    } else {
        console_puts("0.00");
    }
    console_puts("%\n");
}

/* 打印前 top 条（按累计耗时降序）。用选择排序逐名挑出，不做全表排序：
 * 表是 512 项定长数组，选 top 15 只要扫 15 遍，省掉一份排序代码和栈空间。 */
void linux_syscall_prof_dump(uint32_t top) {
    console_puts("--- syscall profile (by cumulative tsc) ---\n");
    if (!g_linux_prof_on) {
        console_puts("  (profiler off: `setenv sysprof 1` to enable)\n");
        return;
    }
    console_puts("  total calls=");
    trace_put_udec(g_linux_prof_total_count);
    console_puts(" tsc=");
    trace_put_udec(g_linux_prof_total_ticks);
    console_putchar('\n');
    console_puts("   nr      count     tsc     pct\n");
    if (top > 64) top = 64;
    uint64_t total = g_linux_prof_total_ticks;
    /* 已输出的槽位置位，避免同一个 nr 被重复挑中。512 位用 8 个 u64。 */
    uint64_t done[LINUX_PROF_NR_MAX / 64] = {0};
    for (uint32_t picked = 0; picked < top; picked++) {
        int best = -1;
        uint64_t best_ticks = 0;
        for (uint32_t i = 0; i < LINUX_PROF_NR_MAX; i++) {
            if (done[i >> 6] & (1ULL << (i & 63))) continue;
            if (g_linux_prof[i].count == 0) continue;
            if (best < 0 || g_linux_prof[i].ticks > best_ticks) {
                best = (int)i;
                best_ticks = g_linux_prof[i].ticks;
            }
        }
        if (best < 0) break;
        done[best >> 6] |= 1ULL << (best & 63);
        linux_prof_put_row((uint64_t)best, &g_linux_prof[best], total);
    }
    if (g_linux_prof_high.count)
        linux_prof_put_row(LINUX_PROF_NR_MAX, &g_linux_prof_high, total);
}

/* 文件类调用失败时把"哪个 fd / 哪个文件 / 什么 errno"直接打出来。
 * sqlite 之类的库只会把底层失败折成 "disk I/O error"，看不到根因；
 * 这条日志就是用来把 errno 和路径对上的。EAGAIN/EINTR 是正常控制流，跳过。 */
static void linux_trace_fd_error(uint64_t number,
                                 const hbos_syscall_frame_t *frame,
                                 int64_t result) {
    if (!linux_debug_syscall_dump) return;
    static int budget = 80;
    if (result >= 0 || !budget) return;
    switch (number) {
        case 0: case 1: case 5: case 8: case 9:
        case 17: case 18: case 72: case 74: case 75: case 77: case 285:
            break;
        default:
            return;
    }
    if (result == -EAGAIN || result == -EINTR) return;
    budget--;
    int fd = (int)frame->a0;
    console_puts("[FDERR] nr=");
    trace_put_udec(number);
    console_puts(" fd=");
    trace_put_udec((uint64_t)fd);
    /* fcntl 只打 fd 是没用的：失败原因取决于 cmd（F_GETPIPE_SZ 与
     * F_DUPFD 完全不是一回事）。把 cmd 与参数一并打出来。 */
    if (number == 72) {
        console_puts(" cmd=");
        trace_put_udec((uint64_t)frame->a1);
        console_puts(" arg=");
        trace_put_udec((uint64_t)frame->a2);
    }
    console_puts(" ret=-");
    trace_put_udec((uint64_t)(-result));
    task_t *cur = task_current();
    if (cur && cur->fd_table && fd >= 0 && fd < POSIX_MAX_FDS &&
        cur->fd_table->entries[fd].used && cur->fd_table->entries[fd].path[0]) {
        console_puts(" path=");
        linux_trace_put_string(
            (uint64_t)(uintptr_t)cur->fd_table->entries[fd].path, 100);
    }
    console_putchar('\n');
    /* mmap 失败是"某子系统缺能力"的强信号，前三次附上用户态调用链，
     * 一眼看出是谁要这块内存（例如 MAP_SHARED 可写文件映射）。 */
    static int mmap_backtraces;
    if (number == 9 && mmap_backtraces < 3) {
        mmap_backtraces++;
        linux_user_backtrace((hbos_syscall_frame_t *)(uintptr_t)frame,
                             "MMAPFAIL");
    }
}

static void linux_trace_electron_loop(uint64_t number,
                                      const hbos_syscall_frame_t *frame,
                                      uint64_t result) {
    (void)number;
    (void)frame;
    (void)result;
}

uint64_t linux_syscall_dispatch_frame(hbos_syscall_frame_t *linux_frame) {
    if (!linux_frame) return (uint64_t)(-EFAULT);
    extern void smp_tlb_poll(void);
    smp_tlb_poll();
    uint64_t number = linux_frame->nr;
    /* 关闭时这里只是两次加载 + 一次跳转，热路径不受影响。 */
    uint64_t prof_t0 = g_linux_prof_on ? linux_prof_tsc() : 0;
    int xwl_trace = 0;
    {
        task_t *cur = task_current();
        static int xwl_budget = 80;
        if (cur && strcmp(cur->exe_path, "/usr/bin/Xwayland") == 0 && xwl_budget > 0) {
            int is_futex_wait = (number == 202 && ((linux_frame->a1 & 0x7f) == 0 || (linux_frame->a1 & 0x7f) == 9 || linux_frame->a0 == 0x110024b6e0ULL));
            if (number == 56 || number == 435 || number == 61 || is_futex_wait ||
                number == 232 || number == 233 || number == 281 || number == 291 ||
                (number == 1 && linux_frame->a0 >= 30)) {
                xwl_trace = 1;
                xwl_budget--;
                console_puts("[XWL-IN] pid=");
                trace_put_udec(cur->id);
                console_puts(" nr=");
                trace_put_udec(number);
                console_puts(" a0=0x");
                trace_put_hex(linux_frame->a0);
                console_puts(" a1=0x");
                trace_put_hex(linux_frame->a1);
                console_puts(" a2=0x");
                trace_put_hex(linux_frame->a2);
                console_putchar('\n');
            }
        }
    }
    uint64_t result = linux_dispatch_body(linux_frame);
    if (xwl_trace) {
        console_puts("[XWL-OUT] nr=");
        trace_put_udec(number);
        console_puts(" ret=0x");
        trace_put_hex(result);
        console_putchar('\n');
    }
    {
        extern int vfs_fs_held_by_current(uintptr_t *caller_out);
        extern void vfs_fs_release_owner(void *task_ptr);
        uintptr_t lc = 0;
        if (vfs_fs_held_by_current(&lc)) {
            task_t *cur = task_current();
            console_puts("[VFS-LEAK] pid=");
            trace_put_udec(cur ? cur->id : 0);
            console_puts(" nr=");
            trace_put_udec(number);
            console_puts(" caller=0x");
            trace_put_hex((uint64_t)lc);
            console_putchar('\n');
            vfs_fs_release_owner(cur);
        }
    }
    smp_tlb_poll();
    linux_trace_electron_loop(number, linux_frame, result);
    if (g_linux_prof_on) linux_prof_record(number, prof_t0);
    linux_trace_fd_error(number, linux_frame, (int64_t)result);
    linux_errno_trace_record(number, linux_frame->a0, linux_frame->a1,
                             (int64_t)result);
    linux_trace_push(number, linux_frame->a0, linux_frame->a1,
                     (int64_t)result);
    /* 按 pid 实时追踪（`setenv tracepid <pid>`）：fork 出来的子进程在
     * "跑了几步就停住"的时候，环形缓冲要被 dump 才能看，而它停住时
     * 往往没有异常可 dump。这里直接把它每一条调用打到串口上，代价大，
     * 所以默认关闭、且只对指定 pid 生效。 */
    /* tracepid 的"只报错误"模式：全量打每条 syscall 在串口上跑不动
     * （客户端一秒钟几万条），但"哪条返回了负值"才是查"某个功能没生效"
     * 时真正要的信息。预算有限，够看清一次失败序列即可。 */
    /* ENOENT 是启动期最吵的一类（一堆"这个文件不存在就试下一个"的探测），
     * 把预算全吃掉反而看不见真正的失败。这里只过滤 ENOENT，别的照打。 */
    /* 注意优先级：这里原本写成 `A && B && C || D`，于是只要 pid 命中就
     * **绕过全部前置条件**（result<0 / result!=-2 / 预算）无条件打印，还会
     * 在 task_current() 为 NULL 时解引用它。pid 判定单独算出来。 */
    int pid_match = hbos_trace_pid && task_current() &&
        ((uint32_t)hbos_trace_pid == 0xFFFFFFFFu ||
         (uint32_t)task_current()->id == (uint32_t)hbos_trace_pid);
    if ((int64_t)result < 0 && (int64_t)result != -2 && g_syserr_budget > 0 &&
        pid_match) {
        g_syserr_budget--;
        console_puts("[E] nr=");
        trace_put_udec(number);
        console_puts(" a0=0x");
        trace_put_hex(linux_frame->a0);
        console_puts(" a1=0x");
        trace_put_hex(linux_frame->a1);
        console_puts(" a2=0x");
        trace_put_hex(linux_frame->a2);
        console_puts(" ret=0x");
        trace_put_hex(result);
        console_putchar('\n');
    }
    if (hbos_trace_pid && task_current() &&
        ((uint32_t)hbos_trace_pid == 0xFFFFFFFFu ||
         (uint32_t)task_current()->id == (uint32_t)hbos_trace_pid)) {
        console_puts("[T] nr=");
        trace_put_udec(number);
        console_puts(" a0=0x");
        trace_put_hex(linux_frame->a0);
        console_puts(" ret=0x");
        trace_put_hex(result);
        console_putchar('\n');
    }
    return result;
}
