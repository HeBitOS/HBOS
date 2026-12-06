/**
 * @file    task.h
 * @brief   任务控制块、上下文切换与调度入口
 *
 * @layer   core
 * @owner   src/core/
 * @stable  internal
 *
 * 依赖    见文件正文 #include；本文件刻意不引入更高层的头
 * 被依赖  见 docs/agents/ 对应子系统地图
 *
 * 索引头文件
 *   类型  vm_area_t                   结构体 / 类型别名
 *         task_mm_t                   结构体 / 类型别名
 *         hbos_clone_request_t        结构体 / 类型别名
 *         hbos_linux_clone_context_t  结构体 / 类型别名
 *         task_dynamic_tls_t          结构体 / 类型别名
 *         task_state_t                结构体 / 类型别名
 *         task_t                      结构体 / 类型别名
 *   宏    VM_BACKING_ANONYMOUS        常量 / 特性宏
 *         VM_BACKING_MEMFD            常量 / 特性宏
 *         VM_BACKING_VFS_PRIVATE      常量 / 特性宏
 *         VM_BACKING_VFS_SHARED       常量 / 特性宏
 *         HBOS_CLONE_REQUEST_VERSION  HBOSCLONEREQUEST版本
 *         TASK_NAME_MAX               任务NAME
 *         TASK_STACK_SIZE             任务栈
 *         MAX_TASKS                   常量 / 特性宏
 *         PIT_DEFAULT_FREQUENCY_HZ    常量 / 特性宏
 *         TASK_USER_HEAP_START        任务USER堆启动
 *         TASK_USER_HEAP_SIZE         任务USER堆
 *         TASK_DYNAMIC_TLS_MAX        任务DYNAMICTLS
 *         TASK_NGROUPS_MAX            任务NGROUPS
 *   函数  task_init                （待补）
 *         task_create_ring3        （待补）
 *         task_start               发布已初始化的新用户任务
 *         task_exec_inherit        execve 语义：把当前任务"应当由 e…
 *         task_yield               （待补）
 *         task_exit                execve 语义：把当前任务"应当由 e…
 *         task_set_exit_status     （待补）
 *         task_wait                （待补）
 *         task_wait_child          支持 pid<=0 与 WNOHANG 的子进程等待
 *         task_kill                （待补）
 *         task_kill_pgrp           （待补）
 *         task_setpgid             （待补）
 *         task_setsid              （待补）
 *         task_getpgid             （待补）
 *         task_getsid              （待补）
 *         task_fork                （待补）
 *         task_fork_linux          （待补）
 *         task_clone_user_thread   （待补）
 *         task_set_robust_list     （待补）
 *         task_get_robust_list     （待补）
 *         task_set_tid_address     （待补）
 *         task_get_id              （待补）
 *         task_get_process_id      （待补）
 *         task_get_fs_base         （待补）
 *         task_set_fs_base         （待补）
 *         task_current             （待补）
 *         task_get_by_id           （待补）
 *         task_lookup              同上，但返回可写指针（设置优先级/亲和性等…
 *         task_set_host_symtab     （待补）
 *         task_set_exe_path        记录可执行文件路径，供 /proc/<pi…
 *         task_get_count           （待补）
 *         task_set_priority        设置任务优先级（0 最高）
 *         task_get_priority        （待补）
 *         task_set_dependency      依赖：dep_id 任务未结束时本任务不参…
 *         task_set_parallel_width  并行宽度提示：>1 表示该任务有可并行的子…
 *         task_set_affinity_any    亲和性：any=1 时允许调度器把它铺到任…
 *         task_get_cpu             该任务当前/最近所在核心编号（0..smp…
 *         task_ready_count_on_cpu  每核就绪任务数（负载均衡与任务管理器展示用）
 *         task_current_on_cpu      某核上正在跑的任务（空闲核返回空闲任务
 *         task_ap_enter            AP 上的调度循环入口：task_init…
 *         task_create_idle         建一个绑定到指定核心的空闲任务（cpu>=…
 *         task_smp_release_aps     通知 AP 可以进入调度（task_ini…
 *         task_get_active          （待补）
 *         task_list_all            （待补）
 *         task_schedule            （待补）
 *         task_preempt_enable      （待补）
 *         task_preempt_disable     （待补）
 *         pit_init                 （待补）
 *         pit_get_ticks            （待补）
 *         pit_get_frequency_hz     （待补）
 *         pit_ticks_from_ms        （待补）
 */
#ifndef HBOS_TASK_H
#define HBOS_TASK_H

#include <stdint.h>
#include "sched_core.h"
#include <stdbool.h>
#include <stddef.h>
#include "../fd.h"
#include "../signal.h"

#define VM_BACKING_ANONYMOUS   0U
#define VM_BACKING_MEMFD       1U
#define VM_BACKING_VFS_PRIVATE 2U
#define VM_BACKING_VFS_SHARED  3U
/* DRM dumb buffer：物理页属于设备（驱动自己持有），munmap 时
 * **不能** pmm_free_page，否则屏幕内容被回收 = 花屏/野指针。 */
#define VM_BACKING_DRM         4U

typedef struct vm_area {
    uint64_t start;
    uint64_t end;
    uint32_t backing_type;
    uint32_t backing_id;
    uint32_t prot;
    uint64_t backing_offset;
    vfs_node_t *backing_node;
    struct vm_area *next;
} vm_area_t;

typedef struct {
    uint32_t refs;
    bool owns_pml4;
    uint32_t mutation_owner;
    uint32_t mutation_depth;
    vm_area_t *areas;
    uint64_t pml4_phys;
    uint64_t user_heap_start;
    uint64_t user_brk;
    uint64_t user_heap_limit;
    uint64_t rss_pages;
    uint64_t peak_rss_pages;
} task_mm_t;

static inline void task_mm_rss_add(task_mm_t *mm, uint64_t pages) {
    if (!mm || !pages) return;
    uint64_t cur = __atomic_add_fetch(&mm->rss_pages, pages, __ATOMIC_RELAXED);
    uint64_t peak = __atomic_load_n(&mm->peak_rss_pages, __ATOMIC_RELAXED);
    while (cur > peak &&
           !__atomic_compare_exchange_n(&mm->peak_rss_pages, &peak, cur, 0,
                                           __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
}

static inline void task_mm_rss_sub(task_mm_t *mm, uint64_t pages) {
    if (!mm || !pages) return;
    uint64_t old = __atomic_load_n(&mm->rss_pages, __ATOMIC_RELAXED);
    for (;;) {
        uint64_t next = (old > pages) ? (old - pages) : 0;
        if (__atomic_compare_exchange_n(&mm->rss_pages, &old, next, 0,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            break;
    }
}

/*
 * Versioned userspace request for the lightweight clone fast path.  Fixed
 * width fields keep the ABI stable and let the kernel reject newer layouts
 * instead of silently interpreting them incorrectly.
 */
#define HBOS_CLONE_REQUEST_VERSION 1U

typedef struct {
    uint32_t version;
    uint32_t size;
    uint64_t flags;
    uint64_t entry;
    uint64_t stack;
    uint64_t argument;
    uint64_t tls;
    uint64_t parent_tid;
    uint64_t child_tid;
    uint64_t clear_child_tid;
} hbos_clone_request_t;

/* Kernel-internal snapshot used by the native Linux clone3 resume path. */
typedef struct {
    uint64_t rip;
    uint64_t rsp;

    uint64_t rflags;
    uint64_t rdi;
    uint64_t rsi;
    uint64_t rdx;
    uint64_t r10;
    uint64_t r8;
    uint64_t r9;
    uint64_t rbx;
    uint64_t rbp;
    uint64_t r12;
    uint64_t r13;
    uint64_t r14;
    uint64_t r15;
    /* 下面两个字段**不是**寄存器现场，只在 fork 路径上临时携带
     * CLONE_CHILD_SETTID 的目标地址：子任务 id 要等 task_fork_common
     * 分配完才知道，那时再去写这个槽位。它们排在最末尾，所以前面 15 个
     * 寄存器的偏移（0..112）保持不变，task_resume_linux_syscall 不受影响。 */
    uint64_t child_tid_slot;
    uint64_t child_tid_written;
} hbos_linux_clone_context_t;

// ============================================================
// Cooperative Multitasking / Threading Framework
// ============================================================

#define TASK_NAME_MAX 32
/* 8KB 内核栈在 Chromium/Electron 这类深层调用链（vfs->socket->epoll 一路向下）
 * 上必然溢出：溢出向下写，正好砸穿相邻任务的栈（栈区连续分配），
 * 表现为"切换帧内容变成 {0,3,8,...}"、iret 到 RIP=0x3 的 #UD 整机
 * panic。512 任务 x 32KB = 16MB，供桌面浏览器及其多进程服务留足槽位。 */
#define TASK_STACK_SIZE (32 * 1024)
#define MAX_TASKS 512
#define PIT_DEFAULT_FREQUENCY_HZ 1000U
#define TASK_USER_HEAP_START 0x0000002000000000ULL
/* 用户态 brk 堆上限。原来 64 MiB：Chromium 这类程序的主 arena 会超出，
 * 之后 glibc 回退到 mmap 或直接写越界。这里只是**上限**，页仍然按需
 * 提交，不会因为调大而多占内存。堆区从 0x2000000000 起，mmap 窗口从
 * 0x100000000000 起，512 MiB 不会和 mmap 抢地址。 */
#define TASK_USER_HEAP_SIZE  (1024ULL * 1024 * 1024)
#define TASK_DYNAMIC_TLS_MAX 64
#define TASK_NGROUPS_MAX 8

typedef struct {
    uint32_t module_id;
    uint32_t page_count;
    uint64_t address;
} task_dynamic_tls_t;

typedef enum {
    TASK_READY = 0,
    TASK_RUNNING,
    TASK_BLOCKED,
    TASK_TERMINATED
} task_state_t;

// Task Control Block
typedef struct task {
    uint32_t id;
    char name[TASK_NAME_MAX];
    char exe_path[128];   /**< /proc/<pid>/exe 的真实路径（空=未知） */
    char pending_exec_path[128]; /**< 当前任务正在 exec 的目标路径 */
    task_state_t state;
    uint8_t prio;              /**< 就绪优先级：数值越小越高；同值先来后到 */
    sched_node_t snode;        /**< 就绪队列节点（每任务一个，空间 O(N)） */
    struct task *wake_next;     /**< 无锁跨核唤醒栈链表节点 */
    volatile uint32_t wake_pending; /**< 已挂入目标核唤醒栈 */
    volatile uint64_t sleep_until_tick; /**< 定时睡眠唤醒节拍（0=未睡眠） */
    uint32_t dep_id;           /**< 前置任务 id（0=无）；未完成时本任务不参与调度 */
    uint8_t  parallel_width;   /**< 期望并行宽度（1=单线程；>1 表示有并行工作可铺开） */
    uint8_t  cpu;              /**< 当前所在核心（0..MAX_CPUS-1） */
    uint8_t  affinity_any;     /**< 1=可被调度器铺到任意核心；0=只在 cpu 上跑 */
    uint8_t  last_cpu;         /**< 最近一次实际执行的核心（任务管理器展示用） */
    uint8_t  no_steal;         /**< 1=禁止被其它核偷走（每核空闲任务专用） */

    // Saved stack pointer (RSP) — when task yields
    uint64_t rsp;

    /* exec may temporarily use a new page table while disk I/O yields.
     * Preserve that kernel continuation, including its preemption depth. */
    uint64_t resume_pml4;
    uint64_t last_syscall_nr;
    uint64_t last_syscall_a0;
    int resume_preempt_depth;
    uint32_t on_cpu; /**< Reserved until the previous stack is fully saved. */

    // FXSAVE/FXRSTOR area (512 bytes, 16-byte aligned) — x87/MMX/SSE state,
    // saved/restored on every task_switch(). Points into task_fpu_state[]
    // (task.c), sized/initialized at task creation.
    void *fpu_state;

    // Task's dedicated stack
    uint64_t stack_base;
    uint64_t stack_size;

    // Entry point
    void (*entry)(void *arg);
    void *arg;
    int exit_status;
    int kernel_errno;
    uint32_t parent_id;
    uint32_t child_id;
    uint64_t child_peak_rss_pages;

    // Link for round-robin list
    struct task *next;

    fd_table_t *fd_table;

    /* Multi-user identity.  Threads in the same process share the same
     * credentials; fork() children inherit them; the kernel initially runs
     * as root (uid/gid 0). */
    uid_t uid;
    uid_t euid;
    gid_t gid;
    gid_t egid;
    gid_t groups[TASK_NGROUPS_MAX];
    uint32_t group_count;

    task_mm_t *mm;
    uint64_t fs_base;
    uint32_t thread_group_id;
    uint8_t parent_death_signal;
    bool dumpable;
    bool no_new_privs;
    uint32_t pgid;          /**< 进程组 ID（作业控制） */
    uint32_t sid;           /**< 会话 ID */
    volatile bool stopped;  /**< SIGSTOP/SIGTSTP 停止中 */
    int stop_sig;           /**< 导致停止的信号 */
    bool stop_reported;     /**< WUNTRACED 已上报 */
    bool child_subreaper;   /**< prctl(PR_SET_CHILD_SUBREAPER) 状态（仅记录） */
    uint32_t *clear_child_tid;
    void *robust_list_head;
    size_t robust_list_length;
    task_dynamic_tls_t dynamic_tls[TASK_DYNAMIC_TLS_MAX];

    void (*sig_handler[_NSIG])(int);
    uint64_t sig_action_flags[_NSIG];
    uint64_t sig_action_restorer[_NSIG];
    uint64_t sig_action_mask[_NSIG];
    sigset_t sig_pending;
    sigset_t sig_blocked;
    int sig_exit_code;
    /* Most recent kill(2)/raise(2) sender, reported as siginfo.si_pid for
     * SI_USER deliveries.  Not per-signal; adequate for the current
     * single-slot pending model. */
    uint32_t sig_last_sender_pid;

    /* One active Linux x86-64 signal frame (legacy single-argument path).
     * Nested delivery remains pending until rt_sigreturn restores the
     * interrupted syscall or synchronous exception frame. */
    bool sig_frame_active;
    /* SA_SIGINFO frames keep their interrupted context in the user-space
     * ucontext, so nesting is allowed up to this depth.  The legacy path
     * refuses delivery while an SA_SIGINFO frame is active and vice versa,
     * keeping the two restore conventions from interleaving. */
    int sig_siginfo_depth;
    /* sigaltstack(2) state.  flags is 0 (enabled) or SS_DISABLE; SS_ONSTACK
     * is never stored here, it is derived from the delivery rsp. */
    uint64_t sig_altstack_sp;
    uint64_t sig_altstack_size;
    uint64_t sig_altstack_flags;
    bool sig_suppress_delivery;
    uint64_t sig_saved_rax;
    uint64_t sig_saved_args[6];
    uint64_t sig_saved_callee[6];
    uint64_t sig_saved_rcx;
    uint64_t sig_saved_r11;
    uint64_t sig_saved_rip;
    uint64_t sig_saved_rflags;
    uint64_t sig_saved_rsp;
    sigset_t sig_saved_blocked;

    // This task's own executable's .symtab/.strtab (copied out of the ELF
    // buffer at elf64_load_and_spawn() time, since that buffer gets freed
    // right after loading — see src/elf.c). Lets a dlopen()'d shared
    // library's unresolved external symbols (printf, malloc, ...) resolve
    // back into this program's own statically-linked libc instead of only
    // ever finding symbols in other loaded shared libraries — see
    // src/user/ldso.c's host-symbol-table fallback. NULL/0 if the
    // executable had no .symtab (TCC only emits one when asked — see
    // third_party/tinycc/tcc.c's `s->do_debug` patch).
    void     *host_symtab;
    char     *host_strtab;
    uint64_t  host_symtab_count;
} task_t;

// ============================================================
// API
// ============================================================

// Initialize the task scheduler
task_mm_t *task_mm_lock_current(void);
void task_mm_unlock(task_mm_t **mm);

void task_init(void);

// Create a new task with given name, entry function, and argument
// Returns task ID, or -1 on failure
int task_create(const char *name, void (*entry)(void *), void *arg);

// Create a ring3 user task. The task will enter ring3 via iretq.
// user_entry: virtual address of user code entry point
// user_stack: initial user stack pointer (top of stack)
// Returns task ID, or -1 on failure
int task_create_ring3(const char *name, uint64_t user_entry, uint64_t user_stack);
int task_create_ring3_as(const char *name, uint64_t user_entry,
                         uint64_t user_stack, uint64_t pml4_phys);
int task_create_ring3_full(const char *name, uint64_t user_entry,
                           uint64_t user_stack, uint64_t user_argc,
                           uint64_t user_argv, uint64_t pml4_phys);
/* full returns an unstarted task so exec can install inherited state first. */
void task_start(int id);
/* A nonzero pml4_phys is transferred to task_create_ring3_full, including
 * failure paths; callers must not destroy it after the call. */

/* execve 语义：把当前任务"应当由 exec 继承"的状态（父进程/进程组/会话/非
 * CLOEXEC 的 fd 表）交给刚加载好的新任务 new_id，随后调用者应当 task_exit()。
 * HBOS 的 exec 是"建新任务 + 老任务退出"，没有这一步新进程会丢掉全部 fd。 */
int task_exec_inherit(int new_id);

// Cooperative yield — switch to next ready task
void task_yield(void);
void task_yield_if_runnable(void);
void task_sleep_ticks(uint64_t ticks);
void task_wake_by_id(uint32_t tid);
int task_set_affinity(int pid, uint64_t mask);
uint64_t task_get_affinity(int pid);
int task_handle_demand_fault(uint64_t fault_addr, uint64_t err_code);

// Terminate the current task
void task_exit(void);
void task_set_exit_status(int status);
int task_wait(uint32_t id, int *status);
int task_wait_child(int32_t pid, int options, int *out_wstatus,
                    uint32_t *out_pid);
int task_kill(uint32_t id, int sig);
int task_has_pending_signal(void);
int task_cpu_uses_pml4(int cpu, uint64_t pml4_phys);
int task_kill_pgrp(uint32_t pgid, int sig);          /* 向进程组发信号；返回送达数 */
int task_setpgid(uint32_t pid, uint32_t pgid);       /* 0/-errno */
int task_setsid(void);                               /* 新 sid 或 -errno */
int task_getpgid(uint32_t pid);                      /* pgid 或 -ESRCH */
int task_getsid(uint32_t pid);

// Fork current task (clone with same context)
int task_fork(void);
int task_fork_linux(const hbos_linux_clone_context_t *context);
int task_clone_user_thread(const hbos_clone_request_t *request);
int task_clone_linux_thread(const hbos_clone_request_t *request,
                            const hbos_linux_clone_context_t *context);
int task_set_robust_list(void *head, size_t length);
int task_get_robust_list(int tid, void **head, size_t *length);
int task_set_tid_address(uint32_t *address);

// Get current task ID
uint32_t task_get_id(void);
uint32_t task_get_process_id(void);
uint64_t task_get_fs_base(void);
int task_set_fs_base(uint64_t base);

// Get current task object
task_t *task_current(void);
const task_t *task_get_by_id(uint32_t id);
/** 同上，但返回可写指针（设置优先级/亲和性等调度属性时用）。 */
task_t *task_lookup(uint32_t id);

// Attach a copy of this program's own .symtab/.strtab (see src/elf.c's
// elf64_load_and_spawn) so a later dlopen()'d shared library can resolve
// symbols back into it — see src/user/ldso.c.
void task_set_host_symtab(uint32_t id, void *symtab, char *strtab, uint64_t count);
/** 记录可执行文件路径，供 /proc/<pid>/exe 使用（Chromium 靠它定位资源目录）。 */
void task_set_exe_path(uint32_t id, const char *path);

// Get number of active (non-terminated) tasks
int task_get_count(void);

/** 设置任务优先级（0 最高）。同优先级仍按轮转公平调度。 */
void task_set_priority(task_t *t, uint8_t prio);
uint8_t task_get_priority(const task_t *t);

/** 依赖：dep_id 任务未结束时本任务不参与调度（0 表示清除依赖）。 */
void task_set_dependency(task_t *t, uint32_t dep_id);
/** 并行宽度提示：>1 表示该任务有可并行的子工作（调度器可优先铺开）。 */
void task_set_parallel_width(task_t *t, uint8_t width);

/** 亲和性：any=1 时允许调度器把它铺到任意在线核心；any=0 时固定在本核。 */
void task_set_affinity_any(task_t *t, int any);
/** 该任务当前/最近所在核心编号（0..smp_cpu_count()-1）。 */
int task_get_cpu(const task_t *t);
/** 每核就绪任务数（负载均衡与任务管理器展示用）。 */
int task_ready_count_on_cpu(int cpu);
/** 某核上正在跑的任务（空闲核返回空闲任务；离线核返回 NULL）。 */
const task_t *task_current_on_cpu(int cpu);

/** AP 上的调度循环入口：task_init 之后由 smp.c 的 ap_entry 调用，永不返回。 */
void task_ap_enter(int cpu);
/** 建一个绑定到指定核心的空闲任务（cpu>=1）。 */
int task_create_idle(int cpu);
/** 通知 AP 可以进入调度（task_init 建好各核空闲任务后调用）。 */
void task_smp_release_aps(void);

// Get active task by visible index, or NULL when out of range
const task_t *task_get_active(uint32_t index);

// List all tasks (for debug)
void task_list_all(void);

// Preemptive scheduling
void task_schedule(void);
void task_preempt_enable(void);
void task_preempt_disable(void);
void pit_init(uint32_t freq_hz);
uint64_t pit_get_ticks(void);
uint32_t pit_get_frequency_hz(void);
uint64_t pit_ticks_from_ms(uint32_t ms);

#endif /* HBOS_TASK_H */
