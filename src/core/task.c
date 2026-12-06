/**
 * @file    task.c
 * @brief   协作式多任务调度器 — 轮转调度 (Round-Robin)
 *
 * 实现一个简单的协作式多任务系统:
 *   - 最多 MAX_TASKS 个任务
 *   - 每个任务 32KB 栈 (TASK_STACK_SIZE)
 *   - 轮转调度: 按循环链表顺序选择下一个 READY 任务
 *   - 协作式: 任务通过 task_yield() 主动让出 CPU
 *
 * 任务状态:
 *   TASK_READY      可运行，等待调度
 *   TASK_RUNNING    当前正在运行
 *   TASK_BLOCKED    阻塞中（预留，当前未使用）
 *   TASK_TERMINATED 已终止
 *
 * 上下文切换:
 *   task_switch(prev_rsp, next_rsp) 在 task_switch.asm 中实现
 *   保存/恢复 callee-saved 寄存器: RBP, RBX, R12-R15
 *
 * 新任务创建:
 *   在任务栈上预置一个假的上下文帧，使首次调度时
 *   task_switch 的 pop/ret 序列跳转到 task_entry_trampoline，
 *   然后调用 entry(arg)。
 */

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#include "task.h"
#include "pmm.h"
#include "vmm.h"
#include "cpu.h"
#include "heap.h"
#include "preempt.h"
#include "../smp.h"
#include "../linux_compat.h"
#include "../vfs.h"
#include "../fcntl.h"
#include "../errno.h"
#include "../user/ldso.h"

static void task_sig_deliver(task_t *task);
#include "../signal.h"
#include "../string.h"
#include "../graphics/graphics.h"

// ============================================================
// 外部汇编原语
// ============================================================

/** 上下文切换: 保存当前 RSP，加载下一个 RSP */
extern void task_switch(uint64_t *prev_rsp, uint64_t *next_rsp, void *prev_fpu, void *next_fpu, uint32_t *prev_on_cpu);

/** 新任务入口蹦床: pop arg → pop entry → call entry(arg) → task_exit() */
extern void task_entry_trampoline(void);

/** Ring3 入口蹦床: 构建 iretq 帧并切换到 ring3 */
extern void task_enter_ring3(void);
extern void task_resume_linux_syscall(void);

typedef struct {
    uint64_t user_entry;
    uint64_t user_stack;
    uint64_t user_argc;
    uint64_t user_argv;
} ring3_launch_ctx_t;

// ============================================================
// 内部状态
// ============================================================

static task_t task_pool[MAX_TASKS];          /**< 任务池（静态分配） */
static int task_count = 0;                   /**< 当前任务数 */
static uint32_t next_id = 0;                 /**< 下一个任务 ID */

/* ── 每核一份调度状态（SMP）────────────────────────────────────
 * 单核时代这里是一个全局 current_task + 一个全局 ready_q。AP 一旦开始
 * 真正调度，两个核会同时写同一份 current_task，A 核的 yield 会把 B 核
 * 正在跑的任务当成"前一个任务"存 rsp——栈直接串线。所以拆成每核一份：
 * current_task / ready_q 这两个名字保留，用左值宏转到调用者所在核，
 * 127 处引用全都不用改。 */
static task_t *cpu_current[MAX_CPUS];
static sched_queue_t cpu_ready[MAX_CPUS];
static task_t *cpu_idle[MAX_CPUS];
static task_t *remote_wake_head[MAX_CPUS];
static int cpu_ready_inited;
static volatile int aps_released;


static int my_cpu(void);
int sched_trace_on;   /* 调试开关：1 时把调度决策打到串口 */
static void smp_trace_mark(const char *what, task_t *t);

/* 临时调试：只打印名字以 smp 开头的任务，避免开机日志被淹没 */
static void smp_trace_mark(const char *what, task_t *t) {
    char a[2] = { (char)('0' + (my_cpu() % 10)), 0 };
    char b[2] = { (char)('0' + (int)(t->state % 10)), 0 };
    char c[2] = { (char)('0' + (t->snode.queued ? 1 : 0)), 0 };
    smp_panic_puts("[MK] ");
    smp_panic_puts(what);
    smp_panic_puts(" name=");
    smp_panic_puts(t->name);
    smp_panic_puts(" cpu=");
    smp_panic_puts(a);
    smp_panic_puts(" st=");
    smp_panic_puts(b);
    smp_panic_puts(" q=");
    smp_panic_puts(c);
    smp_panic_puts(" rsp=");
    smp_panic_hex(t->rsp);
    smp_panic_puts("\n");
}

static void smp_trace_switch(const char *where, task_t *next) {
    if (!sched_trace_on || !next) return;
    if (next->name[0] == 'i' && next->name[1] == 'd') return;  /* 跳过 idle */
    char c[2] = { (char)('0' + (my_cpu() % 10)), 0 };
    smp_panic_puts("[TR] ");
    smp_panic_puts(where);
    smp_panic_puts(" cpu=");
    smp_panic_puts(c);
    smp_panic_puts(" name=");
    smp_panic_puts(next->name);
    smp_panic_puts(" rsp=");
    smp_panic_hex(next->rsp);
    smp_panic_puts("\n");
}

static int my_cpu(void) {
    int i = smp_cpu_index();
    if (i < 0 || i >= MAX_CPUS) i = 0;
    return i;
}

static task_t **cur_slot(void) { return &cpu_current[my_cpu()]; }
static sched_queue_t *ready_slot(void) { return &cpu_ready[my_cpu()]; }

#define current_task (*cur_slot())
#define ready_q (*ready_slot())

#define TASK_OF_NODE(n) ((task_t *)((char *)(n) - offsetof(task_t, snode)))

/* 就绪：入队到该任务所属核心（不是"当前核心"——被窃取/迁移过之后两者
 * 可能不同）。已在队里就不重复入队。 */
/**
 * @brief 把节点放进"目标核"的就绪队列，必要时先拿对方队列的锁
 *
 * 就绪队列是**每核私有**的链表，pick_from_cpu()/偷取路径都只在持有该核
 * 调度锁时才动它。而 sched_mark_ready() 常常只持有**本核**调度锁（跨核
 * 唤醒时目标队列是别人的），于是两个核可能同时 push 同一条链表，
 * prev/next 被写乱 → 之后 pick 出来的 TASK_OF_NODE 是野指针 → 两个核
 * 跑同一个任务、共用同一份栈。
 *
 * 实测形态（SMP=4）：AP 的 idle 任务在打印 `[IDLE-WAKE] cpu=` 途中
 * `call *0x108(%r9)` 跳到非规范地址（#GP），寄存器里躺着 .rodata 的
 * 字符串指针 —— 典型的"栈/寄存器被另一个核踩了"。
 *
 * 这里用有限次自旋的 trylock：抢不到就等一会，绝不无限阻塞，避免
 * "两个核各持自己的锁、互等对方"的 ABBA 死锁。
 */
static int schedq_push_ready(task_t *t) {
    int me = my_cpu();
    if (t->cpu >= MAX_CPUS) t->cpu = 0;
    if (t->cpu == (uint8_t)me)
        return schedq_push(&cpu_ready[me], &t->snode, t->prio);
    int target = t->cpu;
    uint32_t expected = 0;
    if (!__atomic_compare_exchange_n(&t->wake_pending, &expected, 1, 0,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return 0;

    /* Cross-CPU wakeups use an MPSC stack. Only the destination CPU mutates
     * its runqueue, under its scheduler lock; never corrupt it after a failed
     * trylock. wake_pending coalesces duplicate wakeups for the same task. */
    task_t *head = __atomic_load_n(&remote_wake_head[target], __ATOMIC_ACQUIRE);
    do {
        t->wake_next = head;
    } while (!__atomic_compare_exchange_n(&remote_wake_head[target], &head, t, 0,
                                           __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    extern void smp_send_reschedule(int cpu);
    smp_send_reschedule(target);
    return 0;
}

/* Called with this CPU's scheduler lock held. */
static void sched_drain_remote_wakes(int cpu) {
    if (cpu < 0 || cpu >= MAX_CPUS) return;
    task_t *list = __atomic_exchange_n(&remote_wake_head[cpu], NULL,
                                        __ATOMIC_ACQ_REL);
    while (list) {
        task_t *t = list;
        list = t->wake_next;
        t->wake_next = NULL;

        int target = t->cpu < MAX_CPUS ? t->cpu : 0;
        if (target == cpu && t == cpu_current[cpu]) {
            if (t->state == TASK_READY) t->state = TASK_RUNNING;
        } else if (target == cpu && t->state == TASK_READY && !t->snode.queued) {
            (void)schedq_push(&cpu_ready[cpu], &t->snode, t->prio);
        }

        __atomic_store_n(&t->wake_pending, 0, __ATOMIC_RELEASE);
        /* Affinity may have changed while this wake was in flight. Re-route
         * after clearing the old pending bit so the new target gets a node. */
        if (target != cpu && t->state == TASK_READY && !t->snode.queued)
            (void)schedq_push_ready(t);
    }
}

static void sched_mark_ready(task_t *t) {
    if (!t) return;
    if (sched_trace_on) smp_trace_mark("ready", t);
    t->state = TASK_READY;
    if (t->snode.queued) return;
    if (t->cpu >= MAX_CPUS) t->cpu = 0;
    /* 不要把"本核正在运行的那个任务"放进就绪队列。
     *
     * pick_from_cpu() 会跳过 cpu_current[cpu]（防止两个核同时跑同一个任务、
     * 共用同一份 rsp 把栈串线）。如果队列里唯一那个就是本核正在跑的，
     * 取出来必然被跳过 → 队列非空却返回 NULL → 调度器判定"无任务可跑"，
     * 整个核空转（实测 -smp 2 下 [PICK-FAIL] qcount=1 curid=1 就是这个）。 */
    if (t == cpu_current[t->cpu]) return;
    int pushed = (schedq_push_ready(t) == 0);
    if (0 && pushed) {
        /* 跨核唤醒必须叫醒目标核。
         *
         * 把任务排进别的核队列后就结束的话，如果那个核正 hlt（没事可做），
         * 它要等到下一个定时器节拍才会重新调度；而在 SMP 下实测会出现
         * 双方都停在"队列空 + hlt"的状态互相等 —— 表现为 KWin 只提交 1 帧、
         * 桌面全黑（-smp 1 完全正常）。
         * 这里发一个 reschedule IPI，让目标核立刻重新选任务。 */
        if (t->cpu != (uint8_t)my_cpu()) {
            extern void smp_send_reschedule(int cpu);
            smp_send_reschedule((int)t->cpu);
        }
    }
}

/* 运行态：从它所在核心的就绪队列摘掉。 */
static void sched_mark_running(task_t *t) {
    if (!t) return;
    if (sched_trace_on) smp_trace_mark("running", t);
    if (t->snode.queued) {
        if (t->cpu >= MAX_CPUS) t->cpu = 0;
        (void)schedq_remove(&cpu_ready[t->cpu], &t->snode);
    }
    __atomic_store_n(&t->on_cpu, 1, __ATOMIC_RELAXED);
    t->state = TASK_RUNNING;
}

/* 结束：必须摘队，否则槽位复用后会留下幽灵节点。 */
static void sched_mark_dead(task_t *t) {
    if (!t) return;
    if (t->snode.queued) {
        if (t->cpu >= MAX_CPUS) t->cpu = 0;
        (void)schedq_remove(&cpu_ready[t->cpu], &t->snode);
    }
    t->state = TASK_TERMINATED;
}

/** 仅保留主任务 0 的引导栈；其余任务内核栈按需由 PMM 动态分配并安全回收。 */
#define TASK_STACK_PAGES ((TASK_STACK_SIZE + 4095U) / 4096U)
static char boot_task_stack[TASK_STACK_SIZE]
    __attribute__((aligned(16)));

/** 全局 XSAVE 特性掩码（0=仅 FXSAVE；非 0=AVX/AVX-512 XSAVE64/XRSTOR64）。 */
uint32_t g_cpu_xsave_mask = 0;

/** 每任务 XSAVE/FXSAVE 区域（2688B 覆盖 x87+SSE+AVX+AVX-512，64 字节对齐）。 */
#define TASK_FPU_AREA_SIZE 2688
static uint8_t task_fpu_state[MAX_TASKS][TASK_FPU_AREA_SIZE]
    __attribute__((aligned(64)));
static task_mm_t task_memory_spaces[MAX_TASKS];

static inline size_t task_fd_table_pages(void) {
    return (sizeof(fd_table_t) + 4095U) / 4096U;
}
static uint64_t retired_address_spaces[MAX_TASKS];
static size_t retired_address_space_count;
static spinlock_t retired_mm_lock;
static spinlock_t task_alloc_lock;
static spinlock_t resource_alloc_lock;

/**
 * 将一块 FXSAVE 区域初始化为 CPU 复位后的默认状态（FCW=0x037F,
 * MXCSR=0x1F80，其余全零）。新任务从未运行过，没有"当前"FPU 状态可保存，
 * 所以第一次 FXRSTOR 到它时需要一个合法的初始镜像——尤其 MXCSR 不能是 0
 * （那样会解除所有 SIMD 异常屏蔽，导致本可静默产生 NaN/Inf 的运算改为
 * 触发 #XM）。纯内存写入，不执行任何真实 FPU 指令，因此不会影响调用者
 * （可能是任意其他任务）此刻的真实 FPU 寄存器状态。
 */
static void task_fpu_init(void *area) {
    memset(area, 0, TASK_FPU_AREA_SIZE);
    *(uint16_t *)((uint8_t *)area + 0)  = 0x037F; /* FCW */
    *(uint32_t *)((uint8_t *)area + 24) = 0x1F80; /* MXCSR */
}

static void task_fpu_capture(void *area) {
    /* clone()/fork() inherit the calling thread's live floating-point
     * environment.  The task's cached FXSAVE/XSAVE image may predate its current
     * timeslice, so snapshot hardware here instead of copying stale state. */
    memset(area, 0, TASK_FPU_AREA_SIZE);
    if (g_cpu_xsave_mask) {
        uint32_t lo = g_cpu_xsave_mask;
        uint32_t hi = 0;
        __asm__ volatile("xsave64 (%0)" :: "r"(area), "a"(lo), "d"(hi) : "memory");
    } else {
        __asm__ volatile("fxsave (%0)" :: "r"(area) : "memory");
    }
}

static uint64_t task_irq_save(void) {
    uint64_t rflags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(rflags) :: "memory");
    return rflags;
}

static void task_irq_restore(uint64_t rflags) {
    if (rflags & 0x200)
        __asm__ volatile("sti" ::: "memory");
    else
        __asm__ volatile("cli" ::: "memory");
}

static void task_switch_tls(task_t *previous, task_t *next) {
    uint64_t previous_base = rdmsr(MSR_FS_BASE);
    if (previous) previous->fs_base = previous_base;

    /*
     * WRMSR 是序列化指令，比读贵得多。同一进程的线程通常共享同一个
     * FS base（glibc 每线程 TLS 才各自不同），此时无需重写；只有真正
     * 变化时才写。省掉的是上下文切换路径上一次序列化开销。
     */
    uint64_t next_base = next ? next->fs_base : 0;
    if (next_base != previous_base)
        wrmsr(MSR_FS_BASE, next_base);
}

static int task_user_address(uint64_t address) {
    return address != 0 && address < 0x0000800000000000ULL;
}

/*
 * Robust-list pointers are controlled by ring 3.  Validate every page before
 * dereferencing them so a malformed list is ignored instead of faulting the
 * kernel during thread teardown.  The currently active address space is the
 * exiting task's address space (task_kill only invokes this for a shared mm).
 */
static int task_user_mapped_range(const void *pointer, size_t length) {
    uintptr_t start = (uintptr_t)pointer;
    if (!length || !task_user_address(start) ||
        start > UINTPTR_MAX - (length - 1))
        return 0;
    uintptr_t end = start + length - 1;
    if (!task_user_address(end)) return 0;
    for (uintptr_t page = start & ~(uintptr_t)(PAGE_SIZE - 1);;
         page += PAGE_SIZE) {
        if (!vmm_get_phys(page)) return 0;
        if (page >= (end & ~(uintptr_t)(PAGE_SIZE - 1))) break;
        if (page > UINTPTR_MAX - PAGE_SIZE) return 0;
    }
    return 1;
}

static fd_table_t *task_fd_table_alloc(void) {
    uint64_t phys = pmm_alloc_blocks(task_fd_table_pages());
    if (!phys) return NULL;
    fd_table_t *tbl = (fd_table_t *)(uintptr_t)phys;
    memset(tbl, 0, sizeof(*tbl));
    tbl->refs = 1;
    /* Linux processes always start with real stdin/stdout/stderr
     * descriptors.  HBOS used to leave 0/1/2 empty and emulate console
     * I/O only in read()/write(); that breaks shell redirections and
     * fcntl/dup2 in KWin's session child (all three descriptors became
     * EBADF).  Install the devfs console node in every fresh table; fork
     * and exec paths still replace/inherit the table as usual. */
    vfs_node_t *console = vfs_lookup("/dev/console");
    if (console) {
        for (int fd = 0; fd <= 2; fd++) {
            fd_entry_t *entry = &tbl->entries[fd];
            entry->used = true;
            entry->node = console;
            entry->flags = O_RDWR;
            entry->type = FD_FILE;
            entry->origin = FD_ORIGIN_COMPAT;
            entry->path[0] = '/';
            entry->path[1] = 'd';
            entry->path[2] = 'e';
            entry->path[3] = 'v';
            entry->path[4] = '/';
            entry->path[5] = 'c';
            entry->path[6] = 'o';
            entry->path[7] = 'n';
            entry->path[8] = 's';
            entry->path[9] = 'o';
            entry->path[10] = 'l';
            entry->path[11] = 'e';
            entry->path[12] = '\0';
        }
    }
    return tbl;
}

static task_mm_t *task_mm_alloc(uint64_t pml4_phys,
                                uint64_t heap_start,
                                uint64_t heap_limit,
                                bool owns_pml4) {
    uint64_t irq = task_irq_save();
    spinlock_acquire(&resource_alloc_lock);
    for (int i = 0; i < MAX_TASKS; i++) {
        if (task_memory_spaces[i].refs) continue;
        memset(&task_memory_spaces[i], 0, sizeof(task_memory_spaces[i]));
        task_memory_spaces[i].refs = 1;
        task_memory_spaces[i].owns_pml4 = owns_pml4;
        task_memory_spaces[i].pml4_phys = pml4_phys;
        task_memory_spaces[i].user_heap_start = heap_start;
        task_memory_spaces[i].user_brk = heap_start;
        task_memory_spaces[i].user_heap_limit = heap_limit;
        spinlock_release(&resource_alloc_lock);
        task_irq_restore(irq);
        return &task_memory_spaces[i];
    }
    spinlock_release(&resource_alloc_lock);
    task_irq_restore(irq);
    return NULL;
}

task_mm_t *task_mm_lock_current(void) {
    task_t *self = current_task;
    task_mm_t *mm = self ? self->mm : NULL;
    if (!mm) return NULL;
    uint32_t owner = self->id + 1;
    for (;;) {
        uint64_t irq = task_irq_save();
        uint32_t expected = 0;
        if (__atomic_load_n(&mm->mutation_owner, __ATOMIC_ACQUIRE) == owner ||
            __atomic_compare_exchange_n(&mm->mutation_owner, &expected, owner,
                                         0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            mm->mutation_depth++;
            task_irq_restore(irq);
            return mm;
        }
        task_irq_restore(irq);
        extern void smp_tlb_poll(void);
        extern void task_yield_if_runnable(void);
        smp_tlb_poll();
        for (int spin = 0; spin < 64 && __atomic_load_n(&mm->mutation_owner, __ATOMIC_RELAXED); spin++)
            __asm__ volatile("pause");
        task_yield_if_runnable();
        if (__atomic_load_n(&mm->mutation_owner, __ATOMIC_RELAXED))
            task_yield();
    }
}

void task_mm_unlock(task_mm_t **held) {
    task_mm_t *mm = *held;
    if (!mm) return;
    uint64_t irq = task_irq_save();
    if (--mm->mutation_depth == 0)
        __atomic_store_n(&mm->mutation_owner, 0, __ATOMIC_RELEASE);
    task_irq_restore(irq);
}

static int pml4_in_use_by_any_cpu(uint64_t pml4) {
    if (pml4 == vmm_get_pml4()) return 1;
    int ncpu = smp_cpu_count();
    for (int c = 0; c < ncpu && c < MAX_CPUS; c++) {
        task_t *cur = cpu_current[c];
        if (!cur) continue;
        if (cur->mm && cur->mm->pml4_phys == pml4) return 1;
        if (cur->state == TASK_TERMINATED) return 1;
    }
    return 0;
}

static int task_ensure_stack(task_t *tcb) {
    if (!tcb) return -1;
    if (tcb->stack_base) return 0;
    uint64_t phys = pmm_alloc_blocks(TASK_STACK_PAGES);
    if (!phys) return -1;
    tcb->stack_base = phys;
    return 0;
}

static void task_reap_stacks(void) {
    if (task_count <= 1) return;
    for (;;) {
        uint64_t to_free[16];
        size_t n = 0;
        uint64_t irq = task_irq_save();
        spinlock_acquire(&task_alloc_lock);
        uint64_t cur_stack = current_task ? current_task->stack_base : 0;
        for (int i = 1; i < task_count && n < 16; i++) {
            task_t *t = &task_pool[i];
            if (t->state == TASK_TERMINATED &&
                (!t->parent_id || t->thread_group_id != t->id) &&
                !__atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE) &&
                !__atomic_load_n(&t->wake_pending, __ATOMIC_ACQUIRE) &&
                t->stack_base != 0 &&
                t->stack_base != (uint64_t)boot_task_stack &&
                t->stack_base != cur_stack) {
                to_free[n++] = t->stack_base;
                t->stack_base = 0;
            }
        }
        spinlock_release(&task_alloc_lock);
        task_irq_restore(irq);
        if (n == 0) break;
        for (size_t k = 0; k < n; k++)
            pmm_free_blocks(to_free[k], TASK_STACK_PAGES);
    }
}

static void task_reap_address_spaces(void) {
    task_reap_stacks();
    if (__atomic_load_n(&retired_address_space_count, __ATOMIC_RELAXED) == 0)
        return;
    uint64_t to_free[MAX_TASKS];
    size_t free_count = 0;
    uint64_t irq = task_irq_save();
    spinlock_acquire(&retired_mm_lock);
    size_t write = 0;
    for (size_t i = 0; i < retired_address_space_count; i++) {
        uint64_t pml4 = retired_address_spaces[i];
        if (pml4_in_use_by_any_cpu(pml4)) {
            retired_address_spaces[write++] = pml4;
            continue;
        }
        to_free[free_count++] = pml4;
    }
    retired_address_space_count = write;
    spinlock_release(&retired_mm_lock);
    task_irq_restore(irq);

    if (free_count == 0) return;
    /* Release retired_mm_lock BEFORE smp_tlb_shootdown() so other CPUs never
     * deadlock spinning on retired_mm_lock with IRQs off while we wait for
     * their TLB shootdown IPI ack. */
    extern void smp_tlb_shootdown(void);
    smp_tlb_shootdown();
    for (size_t i = 0; i < free_count; i++)
        vmm_destroy_address_space(to_free[i]);
}

static void task_retire_address_space(uint64_t pml4) {
    if (!pml4) return;
    uint64_t irq = task_irq_save();
    spinlock_acquire(&retired_mm_lock);
    if (retired_address_space_count < MAX_TASKS)
        retired_address_spaces[retired_address_space_count++] = pml4;
    spinlock_release(&retired_mm_lock);
    task_irq_restore(irq);
}

static void task_release_mm(task_t *task) {
    if (!task || !task->mm || !task->mm->refs) return;
    task_mm_t *mm = task->mm;
    task->mm = NULL;
    uint32_t refs = __atomic_load_n(&mm->refs, __ATOMIC_ACQUIRE);
    for (;;) {
        uint32_t after = refs == 1 ? UINT32_MAX : refs - 1;
        if (__atomic_compare_exchange_n(&mm->refs, &refs, after, 0,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            break;
    }
    if (refs == 1) {
        uint64_t pml4 = mm->pml4_phys;
        bool owns_pml4 = mm->owns_pml4;
        ldso_release_address_space(mm);
        vm_area_t *area = mm->areas;
        while (area) {
            vm_area_t *next = area->next;
            if (area->backing_type == 1)
                linux_compat_memfd_unmap(area->backing_id);
            kfree(area);
            area = next;
        }
        uint64_t irq = task_irq_save();
        spinlock_acquire(&resource_alloc_lock);
        memset(mm, 0, sizeof(*mm));
        spinlock_release(&resource_alloc_lock);
        task_irq_restore(irq);
        if (owns_pml4) {
            /* 页表即将退役/释放：先让别的核刷掉 TLB 里指向它的条目，
             * 否则它们可能继续用已释放的映射（-smp 2 下退出路径卡死）。 */
            extern void smp_tlb_shootdown(void);
            smp_tlb_shootdown();
            task_retire_address_space(pml4);
        }
    }
}

static int task_copy_vm_areas(task_mm_t *destination,
                              const task_mm_t *source) {
    if (!destination || !source) return -1;
    vm_area_t **tail = &destination->areas;
    for (const vm_area_t *area = source->areas; area; area = area->next) {
        vm_area_t *copy = (vm_area_t *)kmalloc(sizeof(*copy));
        if (!copy) return -1;
        *copy = *area;
        copy->next = NULL;
        if (copy->backing_type == 1 &&
            linux_compat_memfd_retain_map(copy->backing_id) < 0) {
            kfree(copy);
            return -1;
        }
        *tail = copy;
        tail = &copy->next;
    }
    return 0;
}

static void task_release_fd_table(task_t *task) {
    if (!task || !task->fd_table || !task->fd_table->refs) return;
    uint32_t refs = __atomic_load_n(&task->fd_table->refs, __ATOMIC_ACQUIRE);
    for (;;) {
        uint32_t after = refs == 1 ? UINT32_MAX : refs - 1;
        if (__atomic_compare_exchange_n(&task->fd_table->refs, &refs, after, 0,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            break;
    }
    if (refs != 1) {
        task->fd_table = NULL;
        return;
    }
    /* 最后一份引用：先把每条 pipe fd 的引用还回去。以前这里直接清 refs，
     * pipe_t 就永远漏了（fork 出来的子进程退出后父进程的管道再也等不到
     * EOF，或者反过来子进程早已释放、父进程还在读）。 */
    fd_table_t *tbl = task->fd_table;
    for (int fd = 0; fd < POSIX_MAX_FDS; fd++) {
        if (tbl->entries[fd].used)
            linux_compat_release_entry(&tbl->entries[fd]);
    }
    linux_compat_release_task(task);
    tbl->refs = 0;
    task->fd_table = NULL;
    pmm_free_blocks((uint64_t)(uintptr_t)tbl, task_fd_table_pages());
}

// ============================================================
// 调度器 — 轮转选择下一个 READY 任务
// ============================================================

/**
 * 从一个核心的就绪队列里取出下一个可运行任务。
 *
 * 取出的节点可能是陈旧条目（任务已退出/已在跑），跳过即可——状态迁移
 * 时都做了摘队，正常情况下不会出现。依赖未完成的任务重新挂回队尾。
 *
 * @return 可运行任务，队列空 / 全是陈旧条目时返回 NULL
 */
static task_t *pick_from_cpu(int cpu, int stealing) {
    if (cpu < 0 || cpu >= MAX_CPUS) return NULL;
    sched_queue_t *q = &cpu_ready[cpu];
    for (uint32_t guard = 0; guard < (uint32_t)task_count + 2u; guard++) {
        sched_node_t *n = schedq_pick(q);
        if (!n) return NULL;
        task_t *t = TASK_OF_NODE(n);
        /* 队列里可能残留"该核正在跑的那个任务"的节点（每 tick 会重新
         * mark_ready 一次）。它状态是 READY 但人在跑，绝不能被本核选中，
         * 更不能被别的核偷走——否则两个核同时跑同一个任务，共用同一份
         * rsp，栈立刻串线（实测就是这样炸的）。 */
        if (t == cpu_current[cpu]) continue;
        if (cpu_idle[cpu] && t == cpu_idle[cpu]) continue;
        if (t->state != TASK_READY) continue;
        int busy_elsewhere = __atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE) ? 1 : 0;
        if (!busy_elsewhere) {
            for (int oc = 0; oc < MAX_CPUS; oc++) {
                if (oc == cpu) continue;
                if (!cpu_idle[oc]) continue;              /* 该核还没建 idle = 未启用 */
                if (cpu_current[oc] == t) { busy_elsewhere = 1; break; }
            }
        }
        if (busy_elsewhere) {
            /* Keep transiently on_cpu tasks in the runqueue so stealing/picking
             * never drops a READY task into an orphan wait until queue drain. */
            (void)schedq_push(q, &t->snode, t->prio);
            continue;
        }
        /* 偷取只对"允许铺开"的任务生效。钉在某个核上的任务（主任务/
         * shell/GUI、各核空闲任务）被别的核偷走会直接要命：实测把 main
         * 偷到 AP 上之后，BSP 这边的任务跑完就再也找不到可运行任务，
         * 直接报"All tasks terminated"。 */
        if (stealing && (t->no_steal || !t->affinity_any)) {
            (void)schedq_push(q, &t->snode, t->prio);
            continue;
        }
        /* 依赖未完成：重新挂回队尾，等前置结束（每轮最多重挂一次，
         * 由 guard 上界保证不会死循环）。 */
        if (t->dep_id != 0) {
            const task_t *dep = task_get_by_id(t->dep_id);
            if (dep && dep->state != TASK_TERMINATED) {
                (void)schedq_push(q, &t->snode, t->prio);
                continue;
            }
            t->dep_id = 0;   /* 前置已结束，解除依赖 */
        }
        uint32_t available = 0;
        if (!__atomic_compare_exchange_n(&t->on_cpu, &available, 1, 0,
                                         __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
            continue;
        t->cpu = (uint8_t)my_cpu();
        return t;
    }
    return NULL;
}

/**
 * 调度决策：先看本核队列，空了再去别的核"偷"。
 *
 * 单核时行为和以前完全一致（只是多一层判断）。多核时这是负载均衡的
 * 兜底：本核空闲而别的核积压，就把最高优先级的那个搬过来——不然
 * 一个核忙死、另一个核 hlt 空转，正是笔记里说的"卡顿/中断"。
 */
static task_t *sched_next(void) {
    if (!current_task || task_count <= 1) {
        static int early_dbg;
        if (early_dbg < 3) {
            early_dbg++;
            console_puts("[NEXT-NULL] cur=");
            console_putchar(current_task ? (char)('0' + (current_task->id % 10)) : 'x');
            console_puts(" count=");
            console_putchar((char)('0' + (task_count % 10)));
            console_puts("\n");
        }
        return NULL;
    }

    int me = my_cpu();
    sched_drain_remote_wakes(me);
    task_t *t = pick_from_cpu(me, 0);
    {
        extern int linux_debug_syscall_dump;
        static int pick_dbg;
        if (linux_debug_syscall_dump && !t && pick_dbg < 3) {
            pick_dbg++;
            console_puts("[PICK-FAIL] me=");
            console_putchar((char)('0' + (me % 10)));
            console_puts(" qcount=");
            console_putchar((char)('0' + (schedq_count(&cpu_ready[me]) % 10)));
            console_puts(" curid=");
            console_putchar(cpu_current[me] ? (char)('0' + (cpu_current[me]->id % 10)) : 'x');
            console_puts("\n");
        }
    }
    if (t) { t->cpu = (uint8_t)me; return t; }

    int ncpu = smp_cpu_count();
    if (ncpu <= 1) return NULL;

    /* 偷：按负载从高到低找，只要目标核队列里还有别人（不偷它唯一
     * 的那个任务，否则两边来回抖）。 */
    for (int c = 0; c < MAX_CPUS; c++) {
        if (c == me || c >= ncpu) continue;
        size_t cnt = schedq_count(&cpu_ready[c]);
        if (cnt < 2) {
            /* 对方核只剩 1 个可运行任务时默认不偷（避免两边来回抖）。
             * 但如果那个核本身是空闲的（没有 current，或在跑自己的 idle，
             * 或当前任务已终止），它根本不会去跑这个任务 —— 继续坚持
             * "不偷"就会让整机停摆：这正是 -smp 2 下进程退出后静默卡死的
             * 形态（任务被挂到休眠的核上，另一个核因为 cnt<2 也不偷）。
             * 这种情况下允许偷走最后一个。 */
            task_t *vc = cpu_current[c];
            int victim_idle = (!vc) ||
                              (cpu_idle[c] && vc == cpu_idle[c]) ||
                              (vc->state == TASK_TERMINATED);
            if (!victim_idle) continue;
        }
        /* 跨核偷任务要短暂锁住对方队列；用 trylock：对方正忙/卡住就跳过，
         * 绝不在这里阻塞（否则又会退化成"一核卡住、全机停摆"）。 */
        {
            extern int smp_sched_trylock_other(int cpu);
            extern void smp_sched_unlock_other(int cpu);
            if (!smp_sched_trylock_other(c)) continue;
            t = pick_from_cpu(c, 1);
            smp_sched_unlock_other(c);
        }
        if (t) {
            t->cpu = (uint8_t)me;
            return t;
        }
    }
    return NULL;
}

static int pick_cpu_for(const task_t *t);
static void sched_rebalance(task_t *t);

void task_set_priority(task_t *t, uint8_t prio) {
    if (!t) return;
    if (prio >= SCHED_LEVELS) prio = SCHED_LEVELS - 1;
    uint8_t cpu = t->cpu < MAX_CPUS ? t->cpu : 0;
    uint64_t f = smp_sched_lock_cpu(cpu);
    t->prio = prio;
    /* 已在就绪队列里：换到新等级（摘了再挂，保持 FIFO 语义）。 */
    if (t->snode.queued) {
        uint8_t qcpu = t->cpu < MAX_CPUS ? t->cpu : 0;
        (void)schedq_remove(&cpu_ready[qcpu], &t->snode);
        (void)schedq_push(&cpu_ready[qcpu], &t->snode, prio);
    }
    smp_sched_unlock_cpu(cpu, f);
}

uint8_t task_get_priority(const task_t *t) {
    return t ? t->prio : 0;
}

void task_set_dependency(task_t *t, uint32_t dep_id) {
    if (t) t->dep_id = dep_id;
}

void task_set_parallel_width(task_t *t, uint8_t width) {
    if (!t) return;
    t->parallel_width = width ? width : 1;
    /* 声明"有活可以并行"就等于允许调度器把它铺到别的核——单线程任务
     * 保持钉在原核，避免无谓迁移把 cache 全打飞。 */
    if (t->parallel_width > 1) {
        t->affinity_any = 1;
        sched_rebalance(t);
    }
}

/* 亲和性/并行宽度变了之后，把还在排队里的任务搬到合适核心上。
 * 只搬就绪态的任务：正在跑的要等它下次入队时自然落到新核。 */
static void sched_rebalance(task_t *t) {
    if (!t || !cpu_ready_inited) return;
    uint8_t old_cpu = t->cpu < MAX_CPUS ? t->cpu : 0;
    uint64_t f = smp_sched_lock_cpu(old_cpu);
    if (__atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE) ||
        t == cpu_current[old_cpu] || !t->snode.queued) {
        smp_sched_unlock_cpu(old_cpu, f);
        return;
    }
    (void)schedq_remove(&cpu_ready[old_cpu], &t->snode);
    smp_sched_unlock_cpu(old_cpu, f);

    uint8_t new_cpu = (uint8_t)pick_cpu_for(t);
    f = smp_sched_lock_cpu(new_cpu);
    if (!__atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE)) {
        t->cpu = new_cpu;
        t->last_cpu = new_cpu;
    }
    if (t->state == TASK_READY) sched_mark_ready(t);
    smp_sched_unlock_cpu(new_cpu, f);
}

void task_set_affinity_any(task_t *t, int any) {
    if (!t) return;
    t->affinity_any = any ? 1 : 0;
    sched_rebalance(t);
}

int task_get_cpu(const task_t *t) {
    if (!t) return 0;
    return t->last_cpu < MAX_CPUS ? t->last_cpu : 0;
}

int task_ready_count_on_cpu(int cpu) {
    if (cpu < 0 || cpu >= MAX_CPUS || !cpu_ready_inited) return 0;
    return (int)schedq_count(&cpu_ready[cpu]);
}

const task_t *task_current_on_cpu(int cpu) {
    if (cpu < 0 || cpu >= MAX_CPUS) return NULL;
    return cpu_current[cpu];
}

/** 给一个可铺开的新任务挑核：选就绪任务最少的那颗。
 *  只有一个在线核（或还没进 SMP）时永远返回 0。 */
static int pick_cpu_for(const task_t *t) {
    int ncpu = smp_cpu_count();
    if (!t->affinity_any || ncpu <= 1) return my_cpu();
    static uint32_t pick_rr = 0;
    int start = (int)(__atomic_fetch_add(&pick_rr, 1, __ATOMIC_RELAXED) % (uint32_t)ncpu);
    int best = my_cpu(), best_load = 0x7FFFFFFF;
    for (int k = 0; k < ncpu; k++) {
        int c = (start + k) % ncpu;
        if (c >= MAX_CPUS) continue;
        int busy = (cpu_current[c] && cpu_current[c] != cpu_idle[c] &&
                    cpu_current[c]->state == TASK_RUNNING) ? 1 : 0;
        int load = (int)schedq_count(&cpu_ready[c]) + busy;
        if (load < best_load) { best_load = load; best = c; }
    }
    return best;
}

// ============================================================
// 公共 API
// ============================================================

/**
 * 初始化任务系统
 * 创建主任务 (task 0) 作为初始执行上下文
 */
void task_init(void) {
    /* 每核一条就绪队列。老化窗口 8：每 8 次取任务把最低优先级升一级，
     * 对应笔记里"同级先来后到 + 不许饿死"。 */
    for (int i = 0; i < MAX_CPUS; i++) schedq_init(&cpu_ready[i], 8);
    cpu_ready_inited = 1;

    task_t *main_task = &task_pool[0];
    main_task->id = next_id++;
    strncpy(main_task->name, "main", TASK_NAME_MAX);
    main_task->name[TASK_NAME_MAX - 1] = '\0';
    main_task->on_cpu = 1;
    main_task->state = TASK_RUNNING;
    main_task->rsp = 0;  // 首次 task_yield 时保存
    main_task->entry = NULL;
    main_task->arg = NULL;
    main_task->exit_status = 0;
    main_task->kernel_errno = 0;
    main_task->parent_id = 0;
    main_task->pgid = main_task->sid = main_task->id;
    main_task->child_id = 0;
    main_task->next = main_task;  // 循环链表（单元素）
    main_task->stack_base = (uint64_t)boot_task_stack;
    main_task->stack_size = TASK_STACK_SIZE;
    main_task->fpu_state = task_fpu_state[0];
    task_fpu_init(main_task->fpu_state);
    main_task->mm = task_mm_alloc(vmm_get_pml4(), 0, 0, false);
    main_task->fs_base = rdmsr(MSR_FS_BASE);
    main_task->thread_group_id = main_task->id;
    main_task->parent_death_signal = 0;
    main_task->dumpable = true;
    main_task->no_new_privs = false;
    main_task->clear_child_tid = NULL;
    main_task->robust_list_head = NULL;
    main_task->robust_list_length = 0;
    memset(main_task->dynamic_tls, 0, sizeof(main_task->dynamic_tls));
    main_task->fd_table = task_fd_table_alloc();
    memset(main_task->sig_handler, 0, sizeof(main_task->sig_handler));
    memset(main_task->sig_action_flags, 0,
           sizeof(main_task->sig_action_flags));
    memset(main_task->sig_action_restorer, 0,
           sizeof(main_task->sig_action_restorer));
    memset(main_task->sig_action_mask, 0,
           sizeof(main_task->sig_action_mask));
    memset(&main_task->sig_pending, 0, sizeof(main_task->sig_pending));
    memset(&main_task->sig_blocked, 0, sizeof(main_task->sig_blocked));
    main_task->sig_exit_code = 0;
    main_task->sig_last_sender_pid = 0;
    main_task->sig_frame_active = false;
    main_task->sig_siginfo_depth = 0;
    main_task->sig_altstack_sp = 0;
    main_task->sig_altstack_size = 0;
    main_task->sig_altstack_flags = 2; /* SS_DISABLE */
    main_task->sig_suppress_delivery = false;
    main_task->host_symtab = 0;
    main_task->host_strtab = 0;
    main_task->host_symtab_count = 0;

    current_task = main_task;
    task_count = 1;
    main_task->on_cpu = 1;
    main_task->state = TASK_RUNNING;
    main_task->prio = 0;
    main_task->dep_id = 0;
    main_task->parallel_width = 1;
    /* 主任务（shell/GUI 那条线）钉在 BSP：桌面绘制、PS/2、帧缓冲都只
     * 有一个实例，让它乱跑到 AP 上是自找麻烦。 */
    main_task->affinity_any = 0;
    main_task->cpu = 0;
    main_task->last_cpu = 0;
    main_task->snode.queued = 0;

    /* 每个 AP 一个空闲任务：AP 需要一个真实的任务上下文才能参与调度
     * （task_switch 要有地方存/取 rsp），否则 current_task 为空时
     * task_schedule() 会直接返回，AP 永远接不了活。 */
    /* 注意：**不能**把 main_task 登记为 CPU0 的 idle。
     * main_task 是"阻塞等待"状态的真实任务，不是可运行的空闲任务；
     * 退出路径若把它当作 idle 切过去，等于恢复一个阻塞任务的栈，
     * 双核下会直接卡死（实测 `switch cpu=0 idle=0 cur=4` 之后静止）。 */

    int ncpu = smp_cpu_count();
    for (int c = 1; c < ncpu && c < MAX_CPUS; c++) {
        int id = task_create_idle(c);
        if (id < 0) continue;
        task_t *idle = task_lookup((uint32_t)id);
        if (!idle) continue;
        cpu_idle[c] = idle;
    }

    task_smp_release_aps();
}

void task_smp_release_aps(void) {
    aps_released = 1;
    __sync_synchronize();
    smp_ap_release();
}

/** AP 上跑的空闲任务：没活就 hlt，靠本核 LAPIC 定时器叫醒后重新选任务。 */
static void task_idle_entry(void *arg) {
    (void)arg;
    for (;;) {
        /* idle 进入前必须把本核的抢占计数清零。
         *
         * 实测 -smp 2 下 AP 会带着 preempt 深度 1 进到 idle：它自己那个核的
         * 队列里压着 7 个就绪任务，但 task_schedule() 第一句就被
         * "抢占被关"挡住直接返回 —— 于是这个核永远空转，KDE 也就画不出来。
         * 计数泄漏点还没定位到，但 idle 里不存在需要保护的临界区，
         * 在这里强制归零是安全的，并且能把系统从"永久卡死"里救回来。 */
        extern void task_preempt_reset_current(void);
        task_preempt_reset_current();
        task_schedule();
        /* 绝不能持着调度锁去 hlt：另一个核会在这把锁上永久自旋。
         * 若 task_schedule 的某条路径把锁留在了手里（跨上下文切换时
         * 加/解锁不配平），这里强制放开。 */
        {
            extern int smp_sched_owned_by_me(void);
            extern void smp_sched_unlock(void);
            if (smp_sched_owned_by_me()) smp_sched_unlock();
        }
        __asm__ volatile("sti; hlt");
    }
}

/** 建一个绑定到指定核心的空闲任务（最低优先级，绝不被偷走）。 */
int task_create_idle(int cpu) {
    if (cpu <= 0 || cpu >= MAX_CPUS) return -1;
    static const char *names[MAX_CPUS] = {
        "idle0", "idle1", "idle2", "idle3", "idle4", "idle5", "idle6", "idle7",
        "idle8", "idle9", "idle10", "idle11", "idle12", "idle13", "idle14", "idle15"
    };
    /* task_create() initially publishes on the creator's queue. Keep the BSP
     * from scheduling that transient placement before it is moved to the AP. */
    smp_sched_lock();
    int id = task_create(names[cpu], task_idle_entry, NULL);
    if (id < 0) {
        smp_sched_unlock();
        return -1;
    }
    task_t *t = task_lookup((uint32_t)id);
    if (!t) {
        smp_sched_unlock();
        return -1;
    }
    /* task_create 把它按"创建者所在核"塞进了 cpu_ready[0]，这里要搬到
     * 目标核的队列：只改 t->cpu 而不搬节点，会让同一个任务同时出现在
     * BSP 的队列里，两个核跑同一份 rsp —— 栈直接串线。 */
    if (t->snode.queued) (void)schedq_remove(&cpu_ready[t->cpu], &t->snode);
    t->prio = SCHED_LEVELS - 1;      /* 最低优先级 */
    t->cpu = (uint8_t)cpu;
    t->last_cpu = (uint8_t)cpu;
    t->affinity_any = 0;
    t->no_steal = 1;     /* 空闲任务只在自家核上跑 */
    t->state = TASK_READY;
    smp_sched_unlock();
    return id;
}

void task_ap_enter(int cpu) {
    if (cpu <= 0 || cpu >= MAX_CPUS || !cpu_idle[cpu]) {
        for (;;) __asm__ volatile("cli; hlt");
    }
    task_t *idle = cpu_idle[cpu];

    cpu_current[cpu] = idle;
    idle->on_cpu = 1;
    idle->state = TASK_RUNNING;
    if (idle->snode.queued) (void)schedq_remove(&cpu_ready[cpu], &idle->snode);

    /* 从空闲任务的初始帧切进去：之后本核每次调度都从它出发。
     * 这里必须先自己拿一次调度锁——task_entry_trampoline 的第一条指令
     * 是 smp_sched_unlock，它假定"新任务是在持锁状态下被切进来的"。 */
    static uint64_t ap_dummy_rsp[MAX_CPUS];
    static uint8_t ap_dummy_fpu[MAX_CPUS][TASK_FPU_AREA_SIZE] __attribute__((aligned(64)));
    smp_sched_lock();
    task_switch(&ap_dummy_rsp[cpu], &idle->rsp,
                ap_dummy_fpu[cpu], idle->fpu_state, NULL);
    for (;;) __asm__ volatile("cli; hlt");
}

/**
 * 创建新任务
 *
 * 在任务栈上构建初始上下文帧:
 *   栈布局（从高地址到低地址）:
 *     [entry]            ← RSP+64 (由蹦床 pop 到 rax)
 *     [arg]              ← RSP+56 (由蹦床 pop 到 rdi)
 *     [trampoline addr]  ← RSP+48 (ret 的目标地址)
 *     [RBP=0]            ← RSP+40
 *     [RBX=0]            ← RSP+32
 *     [R12=0]            ← RSP+24
 *     [R13=0]            ← RSP+16
 *     [R14=0]            ← RSP+8
 *     [R15=0]            ← RSP+0  (最终 RSP)
 *
 * @param name   任务名称（最多 31 字符）
 * @param entry  任务入口函数
 * @param arg    传递给入口函数的参数
 * @return 任务 ID，-1 表示失败
 */
int task_create(const char *name, void (*entry)(void *), void *arg) {
    if (!entry) return -1;

    uint64_t alloc_irq = task_irq_save();
    spinlock_acquire(&task_alloc_lock);
    int idx = -1;
    int reuse = 0;
    for (int i = 1; i < task_count; i++) {
        if (task_pool[i].state == TASK_TERMINATED &&
            (!task_pool[i].parent_id || task_pool[i].thread_group_id != task_pool[i].id) &&
            !__atomic_load_n(&task_pool[i].on_cpu, __ATOMIC_ACQUIRE) &&
            !__atomic_load_n(&task_pool[i].wake_pending, __ATOMIC_ACQUIRE)) {
            idx = i;
            reuse = 1;
            break;
        }
    }
    if (idx < 0) {
        if (task_count >= MAX_TASKS) {
            spinlock_release(&task_alloc_lock);
            task_irq_restore(alloc_irq);
            return -1;
        }
        idx = task_count++;
    }
    task_t *tcb = &task_pool[idx];

    tcb->on_cpu = 0;
    tcb->wake_next = NULL;
    __atomic_store_n(&tcb->wake_pending, 0, __ATOMIC_RELEASE);
    tcb->resume_pml4 = 0;
    tcb->resume_preempt_depth = 0;
    tcb->pending_exec_path[0] = '\0';
    tcb->id = next_id++;
    tcb->state = TASK_BLOCKED;
    if (!reuse) {
        tcb->next = task_pool[0].next;
        task_pool[0].next = tcb;
    }
    spinlock_release(&task_alloc_lock);
    task_irq_restore(alloc_irq);
    strncpy(tcb->name, name ? name : "task", TASK_NAME_MAX);
    tcb->name[TASK_NAME_MAX - 1] = '\0';
    /* 调度字段必须在入队之前定好：旧代码先 sched_mark_ready() 再填字段，
     * 复用槽位时会把上一次的 prio/cpu 带进队列。snode 整块清零（合并自
     * ④ 的 WIP）防止复用槽位残留 prev/next 野指针。 */
    memset(&tcb->snode, 0, sizeof(tcb->snode));
    tcb->prio = 0;
    tcb->dep_id = 0;
    tcb->parallel_width = 1;
    tcb->affinity_any = 0;
    tcb->no_steal = 0;
    tcb->cpu = (uint8_t)my_cpu();
    tcb->last_cpu = tcb->cpu;
    tcb->snode.queued = 0;
    tcb->entry = entry;
    tcb->arg = arg;
    tcb->exit_status = 0;
    tcb->kernel_errno = 0;
    tcb->parent_id = current_task ? current_task->id : 0;
    tcb->pgid = current_task ? current_task->pgid : tcb->id;
    tcb->sid = current_task ? current_task->sid : tcb->id;
    tcb->stopped = false;
    tcb->child_id = 0;
    tcb->child_peak_rss_pages = 0;
    if (task_ensure_stack(tcb) < 0) {
        sched_mark_dead(tcb);
        return -1;
    }
    tcb->stack_size = TASK_STACK_SIZE;
    tcb->fpu_state = task_fpu_state[idx];
    task_fpu_init(tcb->fpu_state);
    uint64_t task_pml4 = vmm_create_address_space();
    if (!task_pml4) return -1;
    tcb->mm = task_mm_alloc(task_pml4, 0, 0, true);
    if (!tcb->mm) {
        vmm_destroy_address_space(task_pml4);
        return -1;
    }
    tcb->fs_base = 0;
    tcb->thread_group_id = tcb->id;
    tcb->parent_death_signal = 0;
    tcb->dumpable = true;
    tcb->no_new_privs = current_task ? current_task->no_new_privs : false;
    tcb->uid   = current_task ? current_task->uid   : 0;
    tcb->euid  = current_task ? current_task->euid  : 0;
    tcb->gid   = current_task ? current_task->gid   : 0;
    tcb->egid  = current_task ? current_task->egid  : 0;
    tcb->group_count = current_task ? current_task->group_count : 0;
    if (tcb->group_count > TASK_NGROUPS_MAX) tcb->group_count = 0;
    for (uint32_t gi = 0; gi < tcb->group_count; gi++)
        tcb->groups[gi] = current_task->groups[gi];
    tcb->clear_child_tid = NULL;
    tcb->robust_list_head = NULL;
    tcb->robust_list_length = 0;
    memset(tcb->dynamic_tls, 0, sizeof(tcb->dynamic_tls));
    tcb->fd_table = task_fd_table_alloc();
    if (!tcb->fd_table) {
        task_release_mm(tcb);
        return -1;
    }
    memset(tcb->sig_handler, 0, sizeof(tcb->sig_handler));
    memset(tcb->sig_action_flags, 0, sizeof(tcb->sig_action_flags));
    memset(tcb->sig_action_restorer, 0, sizeof(tcb->sig_action_restorer));
    memset(tcb->sig_action_mask, 0, sizeof(tcb->sig_action_mask));
    memset(&tcb->sig_pending, 0, sizeof(tcb->sig_pending));
    memset(&tcb->sig_blocked, 0, sizeof(tcb->sig_blocked));
    tcb->sig_exit_code = 0;
    tcb->sig_last_sender_pid = 0;
    tcb->sig_frame_active = false;
    tcb->sig_siginfo_depth = 0;
    tcb->sig_altstack_sp = 0;
    tcb->sig_altstack_size = 0;
    tcb->sig_altstack_flags = 2; /* SS_DISABLE */
    tcb->sig_suppress_delivery = false;
    tcb->host_symtab = 0;
    tcb->host_strtab = 0;
    tcb->host_symtab_count = 0;

    // ---- 构建初始栈帧 ----
    // 从栈顶向下填充（栈向低地址增长）
    uint64_t *sp = (uint64_t *)(tcb->stack_base + tcb->stack_size);

    *--sp = (uint64_t)entry;                   // 最高地址槽位
    *--sp = (uint64_t)arg;
    *--sp = (uint64_t)task_entry_trampoline;   // ret 跳转目标
    *--sp = 0x2;           // RFLAGS (IF enabled by trampoline)
    *--sp = 0;  // RBP
    *--sp = 0;  // RBX
    *--sp = 0;  // R12
    *--sp = 0;  // R13
    *--sp = 0;  // R14
    *--sp = 0;  // R15 (最低地址 = 最终 RSP)

    tcb->rsp = (uint64_t)sp;

    /* 帧搭好了才入队：否则并发调度可能拿到一个 rsp 还没填的任务。 */
    {
        uint64_t sf = smp_sched_lock_cpu(tcb->cpu);
        sched_mark_ready(tcb);
        smp_sched_unlock_cpu(tcb->cpu, sf);
    }
    return tcb->id;
}

/**
 * 创建 ring3 用户任务
 *
 * 与 task_create 类似，但入口函数为 task_enter_ring3，
 * 参数为 ring3_launch_ctx_t { user_entry, user_stack }。
 * 首次调度时，task_entry_trampoline 调用 task_enter_ring3(ctx)，
 * 后者构建 iretq 帧切换到 ring3 执行用户代码。
 *
 * @param name        任务名称
 * @param user_entry  用户代码入口地址
 * @param user_stack  用户栈顶地址
 * @return 任务 ID，-1 表示失败
 */
int task_create_ring3_full(const char *name, uint64_t user_entry,
                           uint64_t user_stack, uint64_t user_argc,
                           uint64_t user_argv, uint64_t pml4_phys) {    if (!user_entry || !user_stack) {
        if (pml4_phys) vmm_destroy_address_space(pml4_phys);
        return -1;
    }

    uint64_t alloc_irq = task_irq_save();
    spinlock_acquire(&task_alloc_lock);
    int idx = -1;
    int reuse = 0;
    for (int i = 1; i < task_count; i++) {
        if (task_pool[i].state == TASK_TERMINATED &&
            (!task_pool[i].parent_id || task_pool[i].thread_group_id != task_pool[i].id) &&
            !__atomic_load_n(&task_pool[i].on_cpu, __ATOMIC_ACQUIRE) &&
            !__atomic_load_n(&task_pool[i].wake_pending, __ATOMIC_ACQUIRE)) {
            idx = i;
            reuse = 1;
            break;
        }
    }
    if (idx < 0) {
        if (task_count >= MAX_TASKS) {
            spinlock_release(&task_alloc_lock);
            task_irq_restore(alloc_irq);
            if (pml4_phys) vmm_destroy_address_space(pml4_phys);
            return -1;
        }
        idx = task_count++;
    }
    task_t *tcb = &task_pool[idx];

    tcb->on_cpu = 0;
    tcb->wake_next = NULL;
    __atomic_store_n(&tcb->wake_pending, 0, __ATOMIC_RELEASE);
    tcb->resume_pml4 = 0;
    tcb->resume_preempt_depth = 0;
    tcb->pending_exec_path[0] = '\0';
    tcb->id = next_id++;
    tcb->state = TASK_BLOCKED;
    if (!reuse) {
        tcb->next = task_pool[0].next;
        task_pool[0].next = tcb;
    }
    spinlock_release(&task_alloc_lock);
    task_irq_restore(alloc_irq);

    strncpy(tcb->name, name ? name : "user", TASK_NAME_MAX);
    tcb->name[TASK_NAME_MAX - 1] = '\0';
    memset(&tcb->snode, 0, sizeof(tcb->snode));
    tcb->prio = 0;
    tcb->dep_id = 0;
    tcb->parallel_width = 1;
    tcb->affinity_any = 0;
    tcb->no_steal = 0;
    tcb->cpu = (uint8_t)my_cpu();
    tcb->last_cpu = tcb->cpu;
    tcb->entry = NULL;
    tcb->arg = NULL;
    tcb->exit_status = 0;
    tcb->kernel_errno = 0;
    tcb->parent_id = current_task ? current_task->id : 0;
    tcb->pgid = current_task ? current_task->pgid : tcb->id;
    tcb->sid = current_task ? current_task->sid : tcb->id;
    tcb->stopped = false;
    tcb->child_id = 0;
    tcb->child_peak_rss_pages = 0;
    if (task_ensure_stack(tcb) < 0) {
        if (pml4_phys) vmm_destroy_address_space(pml4_phys);
        sched_mark_dead(tcb);
        return -1;
    }
    tcb->stack_size = TASK_STACK_SIZE;
    tcb->fpu_state = task_fpu_state[idx];
    task_fpu_init(tcb->fpu_state);
    uint64_t task_pml4 = pml4_phys ? pml4_phys :
                         vmm_create_address_space();
    if (!task_pml4) return -1;
    tcb->mm = task_mm_alloc(
        task_pml4,
        TASK_USER_HEAP_START,
        TASK_USER_HEAP_START + TASK_USER_HEAP_SIZE,
        true);
    if (!tcb->mm) {
        vmm_destroy_address_space(task_pml4);
        return -1;
    }
    tcb->fs_base = 0;
    tcb->thread_group_id = tcb->id;
    tcb->parent_death_signal = 0;
    tcb->dumpable = true;
    tcb->no_new_privs = current_task ? current_task->no_new_privs : false;
    tcb->uid   = current_task ? current_task->uid   : 0;
    tcb->euid  = current_task ? current_task->euid  : 0;
    tcb->gid   = current_task ? current_task->gid   : 0;
    tcb->egid  = current_task ? current_task->egid  : 0;
    tcb->group_count = current_task ? current_task->group_count : 0;
    if (tcb->group_count > TASK_NGROUPS_MAX) tcb->group_count = 0;
    for (uint32_t gi = 0; gi < tcb->group_count; gi++)
        tcb->groups[gi] = current_task->groups[gi];
    tcb->clear_child_tid = NULL;
    tcb->robust_list_head = NULL;
    tcb->robust_list_length = 0;
    memset(tcb->dynamic_tls, 0, sizeof(tcb->dynamic_tls));
    tcb->fd_table = task_fd_table_alloc();
    if (!tcb->fd_table) {
        task_release_mm(tcb);
        return -1;
    }
    memset(tcb->sig_handler, 0, sizeof(tcb->sig_handler));
    memset(tcb->sig_action_flags, 0, sizeof(tcb->sig_action_flags));
    memset(tcb->sig_action_restorer, 0, sizeof(tcb->sig_action_restorer));
    memset(tcb->sig_action_mask, 0, sizeof(tcb->sig_action_mask));
    memset(&tcb->sig_pending, 0, sizeof(tcb->sig_pending));
    memset(&tcb->sig_blocked, 0, sizeof(tcb->sig_blocked));
    tcb->sig_exit_code = 0;
    tcb->sig_last_sender_pid = 0;
    tcb->sig_frame_active = false;
    tcb->sig_siginfo_depth = 0;
    tcb->sig_altstack_sp = 0;
    tcb->sig_altstack_size = 0;
    tcb->sig_altstack_flags = 2; /* SS_DISABLE */
    tcb->sig_suppress_delivery = false;
    tcb->host_symtab = 0;
    tcb->host_strtab = 0;
    tcb->host_symtab_count = 0;

    // Allocate ring3_launch_ctx_t on the task's kernel stack
    uint64_t *sp = (uint64_t *)(tcb->stack_base + tcb->stack_size);

    // Place ctx struct on stack (aligned)
    sp -= 4; // ring3_launch_ctx_t
    ring3_launch_ctx_t *ctx = (ring3_launch_ctx_t *)sp;
    ctx->user_entry = user_entry;
    ctx->user_stack = user_stack;
    ctx->user_argc = user_argc;
    ctx->user_argv = user_argv;

    // Build the trampoline frame
    *--sp = (uint64_t)task_enter_ring3;          // entry → rax
    *--sp = (uint64_t)ctx;                       // arg → rdi
    *--sp = (uint64_t)task_entry_trampoline;     // ret target
    *--sp = 0x2;           // RFLAGS (IF enabled by trampoline)
    *--sp = 0;  // RBP
    *--sp = 0;  // RBX
    *--sp = 0;  // R12
    *--sp = 0;  // R13
    *--sp = 0;  // R14
    *--sp = 0;  // R15

    tcb->rsp = (uint64_t)sp;

    return tcb->id;
}

void task_start(int id) {
    task_t *t = task_lookup((uint32_t)id);
    if (!t) return;
    uint64_t flags = smp_sched_lock_cpu(t->cpu);
    if (t->state == TASK_BLOCKED) sched_mark_ready(t);
    smp_sched_unlock_cpu(t->cpu, flags);
}

int task_create_ring3_as(const char *name, uint64_t user_entry,
                         uint64_t user_stack, uint64_t pml4_phys) {
    int id = task_create_ring3_full(name, user_entry, user_stack, 0, 0, pml4_phys);
    if (id >= 0) task_start(id);
    return id;
}

int task_create_ring3(const char *name, uint64_t user_entry, uint64_t user_stack) {
    return task_create_ring3_as(name, user_entry, user_stack, 0);
}

/**
 * 让出 CPU — 协作式调度入口
 * 当前任务状态变为 READY，切换到下一个 READY 任务
 */
/* ── 切换前上下文校验 ────────────────────────────────────────────────
 * task_switch 从 next->rsp 弹 6 个 callee-saved + popfq + ret，所以
 * [rsp+0x38] 必须是内核镜像内的返回地址。多线程化后出现过 rsp 指向
 * 堆、槽里是 {0,3,8,...} 的坏帧，一 iret 就 #UD(RIP=0x3) 整机 panic。
 * 这里在切换前校验，坏任务打印现场并丢弃，调度器继续选下一个。 */
static bool sched_context_valid(task_t *next) {
    /* id=0 (main) 跑在引导栈上，stack_base 字段不描述它的真实栈。 */
    if (next->id == 0) return true;
    if (!next->rsp || next->rsp < next->stack_base ||
        next->rsp + 0x40 > next->stack_base + next->stack_size)
        return false;
    uint64_t ret_slot = *(volatile uint64_t *)(next->rsp + 0x38);
    return ret_slot >= 0x1000000ULL && ret_slot < 0x5470000ULL;
}

static void sched_print_hex(uint64_t v) {
    for (int i = 15; i >= 0; i--) {
        int d = (v >> (i * 4)) & 0xF;
        console_putchar(d < 10 ? '0' + d : 'A' + d - 10);
    }
}

/**
 * @brief 自愈：把"已就绪但不在任何队列里"的任务重新入队
 *
 * 实测 -smp 2 下会出现 state=READY 且 snode.queued=0 的任务 —— 它既不在
 * 队列里、也不在实际运行，于是永远选不到，整机停摆（调度快照里
 * q[0]=q[1]=0 但仍有 READY 任务）。
 * 维护不变量比追查每一处破坏点更可靠，所以队列空时统一扫一遍补回去。
 *
 * @return 补回队列的任务数
 */
static int sched_requeue_orphans(void) {
    int me = my_cpu();
    int fixed = 0;
    for (int i = 0; i < task_count; i++) {
        task_t *t = &task_pool[i];
        if (t->cpu != (uint8_t)me) continue;
        if (t == cpu_current[me]) continue;
        if (cpu_idle[me] && t == cpu_idle[me]) continue;
        if (__atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE)) continue;
        if (t->state != TASK_READY || t->snode.queued) continue;
        (void)schedq_push(&cpu_ready[me], &t->snode, t->prio);
        fixed++;
    }
    return fixed;
}

/* 每核抢占关断深度（定义前移到诊断函数之前使用）。 */
static preempt_state_t g_preempt[MAX_CPUS];

static void task_switch_kernel_context(task_t *prev, task_t *next) {
    int cpu = my_cpu();
    prev->resume_pml4 = vmm_get_pml4();
    prev->resume_preempt_depth = preempt_state_depth(&g_preempt[cpu]);
    uint64_t pml4 = next->resume_pml4;
    if (!pml4 && next->mm) pml4 = next->mm->pml4_phys;
    if (pml4) vmm_set_pml4(pml4);
    g_preempt[cpu].depth = next->resume_preempt_depth;
}

extern volatile uint64_t g_ap_timer_ticks;
void task_dump_smp_diag(void) {
    console_puts("\n[SMP-DIAG] cur0=");
    sched_print_hex(cpu_current[0] ? cpu_current[0]->id : 0);
    console_puts(" cur1=");
    sched_print_hex(cpu_current[1] ? cpu_current[1]->id : 0);
    console_puts(" q0=");
    sched_print_hex(schedq_count(&cpu_ready[0]));
    console_puts(" q1=");
    sched_print_hex(schedq_count(&cpu_ready[1]));
    console_puts(" pre0=");
    sched_print_hex((uint64_t)preempt_state_depth(&g_preempt[0]));
    console_puts(" pre1=");
    sched_print_hex((uint64_t)preempt_state_depth(&g_preempt[1]));
    console_puts(" apt=");
    sched_print_hex(g_ap_timer_ticks);
    console_puts(" total=");
    sched_print_hex((uint64_t)task_count);
    console_puts("\n");
    for (int i = 0; i < task_count; i++) {
        task_t *t = &task_pool[i];
        if (t->state == TASK_TERMINATED) continue;
        console_puts("  id="); sched_print_hex(t->id);
        console_puts(" st="); sched_print_hex(t->state);
        console_puts(" cpu="); sched_print_hex(t->cpu);
        console_puts(" q="); sched_print_hex(t->snode.queued);
        console_puts(" p="); sched_print_hex(t->prio);
        console_puts(" par="); sched_print_hex(t->parent_id);
        console_puts(" nr="); sched_print_hex(t->last_syscall_nr);
        if (t->last_syscall_nr == 0) {
            console_puts(" a0="); sched_print_hex(t->last_syscall_a0);
            if (t->fd_table && t->last_syscall_a0 < POSIX_MAX_FDS) {
                fd_entry_t *fe = &t->fd_table->entries[t->last_syscall_a0];
                console_puts(" ft="); sched_print_hex((uint64_t)fe->type);
                if (fe->type == FD_PIPE && fe->pipe) {
                    console_puts(" wr="); sched_print_hex((uint64_t)fe->pipe->write_refs);
                    for (int k = 0; k < task_count; k++) {
                        task_t *tk = &task_pool[k];
                        if (tk->state == TASK_TERMINATED || !tk->fd_table) continue;
                        if (tk->thread_group_id != tk->id) continue;
                        for (int jf = 0; jf < POSIX_MAX_FDS; jf++) {
                            fd_entry_t *je = &tk->fd_table->entries[jf];
                            if (je->used && je->type == FD_PIPE && je->pipe == fe->pipe &&
                                (je->flags & O_ACCMODE) != O_RDONLY) {
                                console_puts(" w="); sched_print_hex(tk->id);
                                console_puts(":"); sched_print_hex((uint64_t)jf);
                            }
                        }
                    }
                }
            }
        }
        console_puts(" "); console_puts(t->name);
        console_puts("\n");
    }
}

static task_t *sched_pick_valid(void) {
    for (;;) {
        task_t *next = sched_next();
        if (!next) {
            /* 队列空：先补回"就绪但漏排队"的任务，再试一次。 */
            if (sched_requeue_orphans()) continue;
            return NULL;
        }
        if (sched_context_valid(next)) return next;
        console_puts("\n[SCHED] BAD CTX id=");
        sched_print_hex(next->id);
        console_puts(" name=");
        console_puts(next->name);
        console_puts(" rsp=0x");
        sched_print_hex(next->rsp);
        console_puts(" stack=0x");
        sched_print_hex(next->stack_base);
        console_puts("+0x");
        sched_print_hex(next->stack_size);
        console_puts(" frame:");
        for (int i = 0; i < 8; i++) {
            console_puts(" ");
            sched_print_hex(*(volatile uint64_t *)(next->rsp + i * 8));
        }
        console_putchar('\n');
        next->state = TASK_TERMINATED;
        __atomic_store_n(&next->on_cpu, 0, __ATOMIC_RELEASE);
    }
}

/* 由 task_resume_linux_syscall（汇编）在恢复子进程用户态现场之前调用。
 * 只要看到这一行，就说明 fork/clone 出来的子进程确实被调度起来过一次；
 * 反过来说，日志里没有它而父进程又在等管道 —— 那就是子进程根本没进调度。 */
static void task_debug_put_dec(int value);
static void task_debug_put_hex(uint64_t value);

/* 在当前 CR3 下按虚拟地址读用户内存（逐页查表 + 物理页直读）。
 * 只给诊断用：读失败返回 0，不抛异常、不改页表。 */
static int task_debug_peek_user(uint64_t address, void *dst, size_t length);

void task_debug_report_resume(uint64_t target_rip, uint64_t target_rsp) {
    task_t *self = current_task;
    console_puts("[RESUME] pid=");
    task_debug_put_dec(self ? (int)self->id : -1);
    console_puts(" tid=");
    task_debug_put_dec(self ? (int)self->thread_group_id : -1);
    /* 这条是判断"子进程到底进没进用户态"的关键：把内核即将 iret 过去的
     * rip/rsp 打出来，和父进程 fork 那一刻的现场一比就清楚了。 */
    console_puts(" rip=");
    task_debug_put_hex(target_rip);
    console_puts(" rsp=");
    task_debug_put_hex(target_rsp);
    uint64_t fs_base = rdmsr(MSR_FS_BASE);
    console_puts(" fs=");
    task_debug_put_hex(fs_base);
    /* 即将执行的那条指令的原始字节。子进程"跑起来了但一条 syscall 都不发"
     * 时，光看 rip 只能猜；把目标地址处 8 个字节读出来对照反汇编，就能
     * 判断究竟是停在 syscall 的下一条（正常），还是 rip 已经被改坏了。 */
    uint64_t code = 0;
    if (task_debug_peek_user(target_rip, &code, sizeof(code))) {
        console_puts(" code=");
        task_debug_put_hex(code);
    } else {
        console_puts(" code=UNMAPPED");
    }
    /* 子进程的 TLS 里 fs:0x10 是 TCB 自指针，glibc 的 _Fork 返回点第一件事
     * 就是 `mov %fs:0x10,%rax`。读不出来说明 fs_base 或该页在子进程地址
     * 空间里不存在 —— 那 iret 之后立刻就是 #PF。 */
    uint64_t tcb = 0;
    if (task_debug_peek_user(fs_base + 0x10, &tcb, sizeof(tcb))) {
        console_puts(" tcb=");
        task_debug_put_hex(tcb);
    } else {
        console_puts(" tcb=UNMAPPED");
    }
    /* 用户栈顶的那个 8 字节。_Fork 返回前会 `leave; ret`，ret 弹出的目标
     * 就是 __clone 的调用者；打出它能确认用户栈在 clone 之后内容完好。 */
    uint64_t top = 0;
    if (task_debug_peek_user(target_rsp, &top, sizeof(top))) {
        console_puts(" top=");
        task_debug_put_hex(top);
    } else {
        console_puts(" top=UNMAPPED");
    }
    if (tcb) {
        uint64_t pages[2] = { (tcb + 0x2d8) & ~0xfffULL,
                              (tcb + 0x2e0) & ~0xfffULL };
        for (int i = 0; i < 2; i++) {
            console_puts(i ? " e2e0=" : " e2d8=");
            task_debug_put_hex(vmm_get_phys(pages[i]));
            console_puts("/");
            task_debug_put_hex(vmm_get_page_flags(pages[i]));
        }
        console_puts(" cr3=");
        task_debug_put_hex(vmm_get_pml4());
    }
    console_putchar('\n');
}

void task_yield(void) {
    extern void smp_tlb_poll(void);
    smp_tlb_poll();
    uint64_t irq_flags = task_irq_save();
    smp_sched_lock();
    task_t *prev = current_task;
    task_t *next = sched_pick_valid();

    if (!next || next == prev) {
        smp_sched_unlock();
        task_irq_restore(irq_flags);
        /* 没有其他可运行任务：让出 CPU 等待中断（PIT 定时器、键盘、
         * 鼠标等）。否则单任务场景（GUI 桌面 / shell）会在主循环里
         * 忙等空转，QEMU 与真机上 CPU 持续 100%。PIT 在启动早期已
         * 以 100Hz 初始化，HLT 必然被周期性唤醒，不会睡死。 */
        __asm__ volatile("sti; hlt");
        return;
    }

    if (prev->state == TASK_RUNNING)
        sched_mark_ready(prev);
    int me = my_cpu();
    if (prev != next && prev != cpu_idle[me] &&
        prev->state != TASK_TERMINATED &&
        prev->state != TASK_BLOCKED && !prev->snode.queued) {
        prev->cpu = (uint8_t)me;
        prev->last_cpu = (uint8_t)me;
        (void)schedq_push(&cpu_ready[me], &prev->snode, prev->prio);
    }
    sched_mark_running(next);
    smp_trace_switch(__func__, next);
    current_task = next;

    task_switch_kernel_context(prev, next);
    tss_set_stack_cpu(my_cpu(), next->stack_base + next->stack_size);
    task_switch_tls(prev, next);

    task_sig_deliver(next);

    task_switch(&prev->rsp, &next->rsp, prev->fpu_state, next->fpu_state, &prev->on_cpu);
    smp_sched_unlock();
    task_irq_restore(irq_flags);
    task_reap_address_spaces();
}

void task_yield_if_runnable(void) {
    extern void smp_tlb_poll(void);
    smp_tlb_poll();
    uint64_t irq_flags = task_irq_save();
    smp_sched_lock();
    task_t *prev = current_task;
    task_t *next = sched_pick_valid();
    if (!next || next == prev) {
        smp_sched_unlock();
        task_irq_restore(irq_flags);
        return;
    }
    if (prev->state == TASK_RUNNING)
        sched_mark_ready(prev);
    int me = my_cpu();
    if (prev != next && prev != cpu_idle[me] &&
        prev->state != TASK_TERMINATED &&
        prev->state != TASK_BLOCKED && !prev->snode.queued) {
        prev->cpu = (uint8_t)me;
        prev->last_cpu = (uint8_t)me;
        (void)schedq_push(&cpu_ready[me], &prev->snode, prev->prio);
    }
    sched_mark_running(next);
    smp_trace_switch(__func__, next);
    current_task = next;
    task_switch_kernel_context(prev, next);
    tss_set_stack_cpu(my_cpu(), next->stack_base + next->stack_size);
    task_switch_tls(prev, next);
    task_sig_deliver(next);
    task_switch(&prev->rsp, &next->rsp, prev->fpu_state, next->fpu_state, &prev->on_cpu);
    smp_sched_unlock();
    task_irq_restore(irq_flags);
    task_reap_address_spaces();
}

static volatile uint32_t g_sleeping_count;

/* Called on `cpu` with `cpu`'s scheduler lock already held.
 * CPU 0 receives PIT IRQ0 at 100Hz guaranteed, so CPU 0 wakes expired
 * sleepers on all CPUs (using lock-free remote wake for non-local CPUs);
 * APs only wake their own local sleepers. */
static void task_wake_sleepers_local(int cpu) {
    if (__atomic_load_n(&g_sleeping_count, __ATOMIC_RELAXED) == 0) return;
    uint64_t now = pit_get_ticks();
    for (int i = 0; i < MAX_TASKS; i++) {
        task_t *t = &task_pool[i];
        if ((!t->id && i != 0) || t->state != TASK_BLOCKED) continue;
        int tcpu = (int)(t->cpu < MAX_CPUS ? t->cpu : 0);
        if (cpu != 0 && tcpu != cpu) continue;
        if (__atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE)) continue;
        uint64_t until = __atomic_load_n(&t->sleep_until_tick, __ATOMIC_ACQUIRE);
        if (until != 0 && (int64_t)(now - until) >= 0) {
            if (__atomic_compare_exchange_n(&t->sleep_until_tick, &until, 0,
                                            0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                __atomic_fetch_sub(&g_sleeping_count, 1, __ATOMIC_RELAXED);
                if (tcpu == cpu) {
                    sched_mark_ready(t);
                } else {
                    t->state = TASK_READY;
                    (void)schedq_push_ready(t);
                }
            }
        }
    }
}

void task_wake_by_id(uint32_t tid) {
    if (!tid || __atomic_load_n(&g_sleeping_count, __ATOMIC_RELAXED) == 0) return;
    task_t *t = task_lookup(tid);
    if (!t) return;
    for (int tries = 0; tries < 4; tries++) {
        int target_cpu = (int)(t->cpu < MAX_CPUS ? t->cpu : 0);
        uint64_t sf = smp_sched_lock_cpu(target_cpu);
        if (t->id != tid || t->state != TASK_BLOCKED) {
            smp_sched_unlock_cpu(target_cpu, sf);
            return;
        }
        int cur_cpu = (int)(t->cpu < MAX_CPUS ? t->cpu : 0);
        if (cur_cpu != target_cpu) {
            smp_sched_unlock_cpu(target_cpu, sf);
            continue;
        }
        if (__atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE)) {
            smp_sched_unlock_cpu(target_cpu, sf);
            return;
        }
        uint64_t until = __atomic_load_n(&t->sleep_until_tick, __ATOMIC_ACQUIRE);
        int woke = 0;
        if (until != 0 &&
            __atomic_compare_exchange_n(&t->sleep_until_tick, &until, 0,
                                        0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            __atomic_fetch_sub(&g_sleeping_count, 1, __ATOMIC_RELAXED);
            t->state = TASK_READY;
            if (!t->snode.queued && t != cpu_current[target_cpu])
                (void)schedq_push(&cpu_ready[target_cpu], &t->snode, t->prio);
            woke = 1;
        }
        smp_sched_unlock_cpu(target_cpu, sf);
        if (woke && target_cpu != my_cpu()) {
            extern void smp_send_reschedule(int cpu);
            smp_send_reschedule(target_cpu);
        }
        return;
    }
}

void task_sleep_ticks(uint64_t ticks) {
    extern void smp_tlb_poll(void);
    smp_tlb_poll();
    task_t *cur = current_task;
    if (!cur || ticks == 0) {
        task_yield();
        return;
    }
    uint64_t until = pit_get_ticks() + ticks;
    if (until == 0) until = 1;
    for (;;) {
        if ((int64_t)(pit_get_ticks() - until) >= 0 || task_has_pending_signal()) {
            return;
        }
        uint64_t irq_flags = task_irq_save();
        smp_sched_lock();
        int me = my_cpu();
        task_t *next = sched_pick_valid();
        if ((!next || next == cur) && cpu_idle[me] && cpu_idle[me] != cur &&
            cpu_idle[me]->state != TASK_TERMINATED) {
            uint32_t avail = 0;
            if (__atomic_compare_exchange_n(&cpu_idle[me]->on_cpu, &avail, 1, 0,
                                            __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
                cpu_idle[me]->state = TASK_READY;
                next = cpu_idle[me];
            }
        }
        if (!next || next == cur) {
            smp_sched_unlock();
            task_irq_restore(irq_flags);
            __asm__ volatile("sti; hlt");
            continue;
        }
        cur->state = TASK_BLOCKED;
        sched_mark_running(next);
        smp_trace_switch(__func__, next);
        current_task = next;
        /* Publish sleep_until_tick AFTER current_task = next so no remote waker
         * can see cur == cpu_current[cpu] and drop the wakeup. */
        __atomic_fetch_add(&g_sleeping_count, 1, __ATOMIC_RELAXED);
        __atomic_store_n(&cur->sleep_until_tick, until, __ATOMIC_RELEASE);

        task_switch_kernel_context(cur, next);
        tss_set_stack_cpu(me, next->stack_base + next->stack_size);
        task_switch_tls(cur, next);

        task_sig_deliver(next);

        task_switch(&cur->rsp, &next->rsp, cur->fpu_state, next->fpu_state, &cur->on_cpu);
        smp_sched_unlock();
        task_irq_restore(irq_flags);
        task_reap_address_spaces();
        return;
    }
}

static void task_migrate_to_cpu(task_t *cur, uint8_t target_cpu) {
    uint64_t until = pit_get_ticks() + 1;
    if (until == 0) until = 1;
    uint64_t irq_flags = task_irq_save();
    smp_sched_lock();
    int me = my_cpu();
    cur->cpu = target_cpu;
    cur->last_cpu = target_cpu;
    task_t *next = sched_pick_valid();
    if ((!next || next == cur) && me == 0) {
        for (int i = 0; i < task_count; i++) {
            task_t *w = &task_pool[i];
            if (w == cur || w->state != TASK_BLOCKED || w->cpu != 0) continue;
            if (__atomic_load_n(&w->sleep_until_tick, __ATOMIC_ACQUIRE) == 0) continue;
            uint64_t prev_until = __atomic_exchange_n(&w->sleep_until_tick, 0, __ATOMIC_ACQ_REL);
            if (prev_until != 0) {
                __atomic_fetch_sub(&g_sleeping_count, 1, __ATOMIC_RELAXED);
                sched_mark_ready(w);
                next = sched_pick_valid();
                if (next && next != cur) break;
            }
        }
    }
    if ((!next || next == cur) && cpu_idle[me] && cpu_idle[me] != cur &&
        cpu_idle[me]->state != TASK_TERMINATED) {
        uint32_t avail = 0;
        if (__atomic_compare_exchange_n(&cpu_idle[me]->on_cpu, &avail, 1, 0,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            cpu_idle[me]->state = TASK_READY;
            next = cpu_idle[me];
        }
    }
    if (!next || next == cur) {
        cur->cpu = (uint8_t)me;
        cur->last_cpu = (uint8_t)me;
        smp_sched_unlock();
        task_irq_restore(irq_flags);
        return;
    }
    cur->state = TASK_BLOCKED;
    sched_mark_running(next);
    smp_trace_switch(__func__, next);
    current_task = next;
    __atomic_fetch_add(&g_sleeping_count, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&cur->sleep_until_tick, until, __ATOMIC_RELEASE);

    task_switch_kernel_context(cur, next);
    tss_set_stack_cpu(me, next->stack_base + next->stack_size);
    task_switch_tls(cur, next);

    task_sig_deliver(next);

    task_switch(&cur->rsp, &next->rsp, cur->fpu_state, next->fpu_state, &cur->on_cpu);
    smp_sched_unlock();
    task_irq_restore(irq_flags);
    task_reap_address_spaces();
}

typedef struct hbos_robust_list {
    struct hbos_robust_list *next;
} hbos_robust_list_t;

typedef struct {
    hbos_robust_list_t list;
    long futex_offset;
    hbos_robust_list_t *list_op_pending;
} hbos_robust_list_head_t;

int task_set_robust_list(void *head, size_t length) {
    if (!current_task || !head ||
        length != sizeof(hbos_robust_list_head_t) ||
        !task_user_mapped_range(head, length))
        return -1;
    current_task->robust_list_head = head;
    current_task->robust_list_length = length;
    return 0;
}

int task_get_robust_list(int tid, void **head, size_t *length) {
    if (!current_task || !head || !length ||
        !task_user_mapped_range(head, sizeof(*head)) ||
        !task_user_mapped_range(length, sizeof(*length)))
        return -1;
    const task_t *target = tid == 0 ? current_task :
        task_get_by_id((uint32_t)tid);
    if (!target) return -1;
    *head = target->robust_list_head;
    *length = target->robust_list_length;
    return 0;
}

static void task_robust_mark_owner_died(task_t *task,
                                        hbos_robust_list_t *node,
                                        long futex_offset) {
    const uint32_t futex_waiters = 0x80000000U;
    const uint32_t futex_owner_died = 0x40000000U;
    const uint32_t futex_tid_mask = 0x3fffffffU;
    uintptr_t raw = (uintptr_t)node;
    uintptr_t futex_address;
    if (futex_offset < 0) {
        uintptr_t magnitude = (uintptr_t)(-(futex_offset + 1)) + 1;
        if (raw < magnitude) return;
        futex_address = raw - magnitude;
    } else {
        uintptr_t offset = (uintptr_t)futex_offset;
        if (raw > UINTPTR_MAX - offset) return;
        futex_address = raw + offset;
    }
    uint32_t *futex = (uint32_t *)futex_address;
    if (((uintptr_t)futex & 3U) ||
        !task_user_mapped_range(futex, sizeof(*futex)))
        return;

    uint32_t old = __atomic_load_n(futex, __ATOMIC_ACQUIRE);
    while ((old & futex_tid_mask) == task->id) {
        uint32_t replacement =
            (old & futex_waiters) | futex_owner_died;
        if (__atomic_compare_exchange_n(futex, &old, replacement, 0,
                                        __ATOMIC_RELEASE,
                                        __ATOMIC_ACQUIRE)) {
            if (old & futex_waiters)
                (void)linux_compat_futex(futex, 1, 1, NULL);
            return;
        }
    }
}

static void task_robust_cleanup(task_t *task) {
    hbos_robust_list_head_t *head = task ?
        (hbos_robust_list_head_t *)task->robust_list_head : NULL;
    if (!head || task->robust_list_length != sizeof(*head) ||
        !task_user_mapped_range(head, sizeof(*head)))
        return;

    hbos_robust_list_t *node = head->list.next;
    hbos_robust_list_t *sentinel = &head->list;
    hbos_robust_list_t *pending = head->list_op_pending;
    long futex_offset = head->futex_offset;
    for (unsigned int visited = 0;
         node && node != sentinel && visited < 2048;
         visited++) {
        if (!task_user_mapped_range(node, sizeof(*node))) break;
        hbos_robust_list_t *next = node->next;
        if (node != pending)
            task_robust_mark_owner_died(task, node, futex_offset);
        node = next;
    }
    if (pending && task_user_mapped_range(pending, sizeof(*pending)))
        task_robust_mark_owner_died(task, pending, futex_offset);
    task->robust_list_head = NULL;
    task->robust_list_length = 0;
}

static void task_clear_child_tid(task_t *task) {
    if (!task) return;
    uint32_t *tid = __atomic_exchange_n(&task->clear_child_tid, NULL,
                                         __ATOMIC_ACQ_REL);
    if (!tid || !current_task || !current_task->mm ||
        task->mm != current_task->mm)
        return;

    /* A remote kill can target a task in a different CR3. Its user pointer
     * is not valid in the caller's address space; only clear it when both
     * tasks share the same mm (the CLONE_VM/thread case). */
    task_mm_t *locked_mm = task_mm_lock_current();
    if (!locked_mm) return;
    uint64_t address = (uint64_t)(uintptr_t)tid;
    if (task_user_mapped_range(tid, sizeof(*tid)) &&
        vmm_make_page_private(address) >= 0 &&
        (vmm_get_page_flags(address) & (VMM_P | VMM_U | VMM_W)) ==
            (VMM_P | VMM_U | VMM_W)) {
        __atomic_store_n(tid, 0, __ATOMIC_RELEASE);
        (void)linux_compat_futex(tid, 1, UINT32_MAX, NULL);
    }
    task_mm_unlock(&locked_mm);
}

/**
 * 终止当前任务
 * 标记为 TERMINATED，然后切换到下一个 READY 任务。
 * 如果没有其他任务，系统停机。
 */
void task_exit(void) {
    if (!current_task) return;
    extern void vfs_fs_release_owner(void *task_ptr);
    vfs_fs_release_owner(current_task);
    task_robust_cleanup(current_task);
    task_clear_child_tid(current_task);
    ldso_release_thread_tls(current_task);
    task_release_fd_table(current_task);
    if (current_task->thread_group_id == current_task->id) {
        uint64_t self_peak = current_task->mm ? current_task->mm->peak_rss_pages : 0;
        if (current_task->child_peak_rss_pages > self_peak)
            self_peak = current_task->child_peak_rss_pages;
        if (self_peak > 0) {
            task_t *parent = current_task->parent_id
                ? task_lookup(current_task->parent_id)
                : &task_pool[0];
            if (parent && parent != current_task && parent->state != TASK_TERMINATED) {
                uint64_t prev = __atomic_load_n(&parent->child_peak_rss_pages, __ATOMIC_RELAXED);
                while (self_peak > prev &&
                       !__atomic_compare_exchange_n(&parent->child_peak_rss_pages, &prev,
                                                    self_peak, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                }
            }
        }
    }
    task_release_mm(current_task);
    if (current_task->parent_id && current_task->thread_group_id == current_task->id) {
        (void)task_kill(current_task->parent_id, 17 /* SIGCHLD */);
    }
    task_irq_save();
    smp_sched_lock();
    sched_mark_dead(current_task);
    {
        uint32_t my_id = current_task->id;
        uint32_t my_parent = current_task->parent_id;
        int me = my_cpu();
        for (int i = 0; i < task_count; i++) {
            task_t *w = &task_pool[i];
            if (w == current_task || w->state != TASK_BLOCKED) continue;
            int is_parent = (w->id == my_parent) || (my_parent == 0 && i == 0);
            if (!is_parent && w->parent_id != my_id) continue;
            uint64_t until = __atomic_load_n(&w->sleep_until_tick, __ATOMIC_ACQUIRE);
            if (until != 0) {
                if (__atomic_compare_exchange_n(&w->sleep_until_tick, &until, 0, 0,
                                                __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                    __atomic_fetch_sub(&g_sleeping_count, 1, __ATOMIC_RELAXED);
                }
            }
            uint8_t wcpu = w->cpu < MAX_CPUS ? w->cpu : 0;
            if (wcpu == me) {
                sched_mark_ready(w);
            } else {
                smp_sched_unlock();
                uint64_t wf = smp_sched_lock_cpu(wcpu);
                if (w->state == TASK_BLOCKED)
                    sched_mark_ready(w);
                smp_sched_unlock_cpu(wcpu, wf);
                smp_sched_lock();
            }
        }
    }

    while (1) {
        task_t *next = sched_pick_valid();
        if (!next) {
            /* 本核没活可干了：退回自己的空闲任务，而不是把整个核停机。
             * 停机等于永久少一个 CPU，而且日志里的"All tasks terminated"
             * 会误导成系统整体挂了（实际只是这个核没排到）。 */
            int me = my_cpu();
            if (cpu_idle[me] && cpu_idle[me] == current_task) {
                /* 本核正在跑自己的 idle：说明确实没有别的任务可跑。
                 * 这**不是**系统挂了，继续 hlt 等中断即可（AP 靠本核
                 * LAPIC 定时器醒来重新选任务）。
                 *
                 * **必须先把调度锁放掉再 hlt**：外层 task_exit() 在进
                 * 循环前拿了 smp_sched_lock()，若持锁 hlt，另一个核会在
                 * smp_sched_lock() 上永久自旋 —— 表现就是 -smp 2 下
                 * fork 之后整个系统卡死、serial 不再增长。 */
                smp_sched_unlock();
                __asm__ volatile("sti; hlt");
                smp_sched_lock();
                continue;
            }
            if (cpu_idle[me] && cpu_idle[me]->state != TASK_TERMINATED) {
                next = cpu_idle[me];
                next->state = TASK_READY;
            }
        }
        if (!next) {
            /* 本核确实没有可运行任务，也没有自己的 idle 任务。
             * 正确做法是**原地 idle**：放掉调度锁、开中断、hlt，
             * 等下一个中断让别的任务变成就绪，再回来选。
             * 直接停机等于永久少一个 CPU（BSP 停了整机就死了）。 */
            /* 诊断：连续多次找不到可运行任务时，把任务表与各核队列打一次，
             * 看清"到底谁在等、谁本该跑"。只在饿死时触发一次，不影响时序。 */
            {
                static int idle_rounds;
                if (++idle_rounds == 400) {
                    console_puts("\n[SCHED-DUMP] my_cpu=");
                    sched_print_hex((uint64_t)my_cpu());
                    console_puts(" tasks=");
                    console_putchar((char)('0' + (task_count % 10)));
                    console_puts("\n");
                    for (int i = 0; i < task_count; i++) {
                        task_t *t = &task_pool[i];
                        console_puts("  id="); sched_print_hex(t->id);
                        console_puts(" st="); sched_print_hex((uint64_t)t->state);
                        console_puts(" cpu="); sched_print_hex((uint64_t)t->cpu);
                        console_puts(" par="); sched_print_hex((uint64_t)t->parent_id);
                        console_puts(" q="); sched_print_hex((uint64_t)t->snode.queued);
                        console_puts(" name="); console_puts(t->name);
                        console_puts("\n");
                    }
                    for (int c = 0; c < smp_cpu_count() && c < MAX_CPUS; c++) {
                        console_puts("  q["); sched_print_hex((uint64_t)c);
                        console_puts("]="); sched_print_hex((uint64_t)schedq_count(&cpu_ready[c]));
                        console_puts("\n");
                    }
                }
            }
            smp_sched_unlock();
            __asm__ volatile("sti; hlt");
            smp_sched_lock();
            continue;
        }
        sched_mark_running(next);
            smp_trace_switch(__func__, next);
    smp_trace_switch(__func__, next);
        task_t *prev = current_task;
        current_task = next;
        task_switch_kernel_context(prev, next);
        tss_set_stack_cpu(my_cpu(), next->stack_base + next->stack_size);
        task_switch_tls(prev, next);
        task_switch(&prev->rsp, &next->rsp, prev->fpu_state, next->fpu_state, &prev->on_cpu);
    }
    smp_sched_unlock();
}

void task_set_exit_status(int status) {
    if (current_task) current_task->exit_status = status;
}

const task_t *task_get_by_id(uint32_t id) {
    for (int i = 0; i < task_count; i++) {
        if (task_pool[i].id == id) return &task_pool[i];
    }
    return NULL;
}

task_t *task_lookup(uint32_t id) {
    for (int i = 0; i < task_count; i++) {
        if (task_pool[i].id == id) return &task_pool[i];
    }
    return NULL;
}

uint64_t task_get_affinity(int pid) {
    int ncpu = smp_cpu_count();
    if (ncpu <= 0) ncpu = 1;
    uint64_t online = (ncpu >= 64) ? ~0ULL : ((1ULL << ncpu) - 1ULL);
    const task_t *t = (pid == 0) ? current_task : task_get_by_id((uint32_t)pid);
    if (!t) return 0;
    if (t->affinity_any) return online;
    int cpu = (int)t->cpu;
    if (cpu < 0 || cpu >= ncpu) cpu = 0;
    return 1ULL << cpu;
}

int task_set_affinity(int pid, uint64_t mask) {
    int ncpu = smp_cpu_count();
    if (ncpu <= 0) ncpu = 1;
    uint64_t online = (ncpu >= 64) ? ~0ULL : ((1ULL << ncpu) - 1ULL);
    mask &= online;
    if (!mask) return -EINVAL;

    task_t *t = (pid == 0) ? current_task : task_lookup((uint32_t)pid);
    if (!t || t->state == TASK_TERMINATED) return -ESRCH;

    int count = (mask & (mask - 1ULL)) ? 2 : 1;
    uint8_t cur_cpu = t->cpu < (uint8_t)ncpu ? t->cpu : 0;
    uint8_t target_cpu = (count == 1)
        ? (uint8_t)__builtin_ctzll(mask)
        : ((mask & (1ULL << cur_cpu)) ? cur_cpu : (uint8_t)__builtin_ctzll(mask));
    uint8_t any = (count > 1 && mask == online) ? 1 : 0;

    if (t != current_task) {
        uint8_t old_cpu = t->cpu < MAX_CPUS ? t->cpu : 0;
        uint64_t f = smp_sched_lock_cpu(old_cpu);
        int was_queued = t->snode.queued;
        if (was_queued) (void)schedq_remove(&cpu_ready[old_cpu], &t->snode);
        smp_sched_unlock_cpu(old_cpu, f);

        f = smp_sched_lock_cpu(target_cpu);
        t->affinity_any = any;
        t->cpu = target_cpu;
        t->last_cpu = target_cpu;
        if (was_queued && t->state == TASK_READY) sched_mark_ready(t);
        smp_sched_unlock_cpu(target_cpu, f);
        return 0;
    }

    t->affinity_any = any;
    if ((uint8_t)my_cpu() != target_cpu) {
        task_migrate_to_cpu(t, target_cpu);
    }
    return 0;
}

void task_set_exe_path(uint32_t id, const char *path) {
    task_t *task = task_lookup(id);
    if (!task || !path) return;
    size_t n = 0;
    while (path[n] && n + 1 < sizeof(task->exe_path)) {
        task->exe_path[n] = path[n];
        n++;
    }
    task->exe_path[n] = '\0';
}

void task_set_host_symtab(uint32_t id, void *symtab, char *strtab, uint64_t count) {
    for (int i = 0; i < task_count; i++) {
        if (task_pool[i].id == id) {
            task_pool[i].host_symtab = symtab;
            task_pool[i].host_strtab = strtab;
            task_pool[i].host_symtab_count = count;
            return;
        }
    }
}

int task_wait(uint32_t id, int *status) {
    for (;;) {
        task_t *target = NULL;
        for (int i = 0; i < task_count; i++) {
            if (task_pool[i].id == id) {
                target = &task_pool[i];
                break;
            }
        }
        if (!target || target == current_task) return -1;

        if (target->state == TASK_TERMINATED) {
            if (status) *status = target->exit_status;
            target->parent_id = 0;
            return 0;
        }
        /* exec can transfer this PID to a different task slot. */
        task_sleep_ticks(1);
    }
}

int task_wait_child(int32_t pid, int options, int *out_wstatus,
                    uint32_t *out_pid) {
    if (!current_task) return -1;
    uint32_t my_id = current_task->id;
    uint32_t my_tgid = current_task->thread_group_id;

    for (;;) {
        int found = 0;
        for (int i = 0; i < task_count; i++) {
            task_t *t = &task_pool[i];
            if (t == current_task || t->id == 0) continue;
            if (pid > 0) {
                if (t->id != (uint32_t)pid) continue;
            } else {
                if (t->parent_id != my_id &&
                    (!my_tgid || t->parent_id != my_tgid))
                    continue;
                if (t->thread_group_id != t->id) continue;
                if (pid == 0 && t->pgid != current_task->pgid) continue;
                if (pid < -1 && t->pgid != (uint32_t)(-pid)) continue;
            }
            found = 1;
            if (t->state == TASK_TERMINATED) {
                if (out_pid) *out_pid = t->id;
                if (out_wstatus) *out_wstatus = ((t->exit_status & 0xff) << 8);
                t->parent_id = 0;
                return 0;
            }
            if ((options & 2 /* WUNTRACED */) && t->stopped && !t->stop_reported) {
                t->stop_reported = true;
                if (out_pid) *out_pid = t->id;
                if (out_wstatus) *out_wstatus = 0x7f | (t->stop_sig << 8);
                return 0;
            }
        }
        if (!found) return -1;
        if (options & 1 /* WNOHANG */) {
            if (out_pid) *out_pid = 0;
            return 0;
        }
        task_sleep_ticks(1);
    }
}

/** 获取当前任务 ID */
uint32_t task_get_id(void) {
    return current_task ? current_task->id : 0;
}

uint32_t task_get_process_id(void) {
    return current_task ? current_task->thread_group_id : 0;
}

int task_set_tid_address(uint32_t *address) {
    if (!current_task) return -1;
    if (address && !task_user_address((uint64_t)(uintptr_t)address))
        return -1;
    current_task->clear_child_tid = address;
    return (int)current_task->id;
}

uint64_t task_get_fs_base(void) {
    if (!current_task) return 0;
    current_task->fs_base = rdmsr(MSR_FS_BASE);
    return current_task->fs_base;
}

int task_set_fs_base(uint64_t base) {
    /* Reject non-canonical user addresses. */
    if (base >= 0x0000800000000000ULL) return -1;
    if (!current_task) return -1;
    current_task->fs_base = base;
    wrmsr(MSR_FS_BASE, base);
    return 0;
}

/** 获取当前任务 TCB 指针 */
task_t *task_current(void) {
    return current_task;
}

/**
 * 向指定任务发送信号
 * SIGKILL(9) 和 SIGTERM(15) 直接终止任务，
 * 其他信号记录到 pending 掩码中，由任务下次 yield 时处理。
 * @param id  目标任务 ID
 * @param sig 信号编号
 * @return 0 成功，-1 失败
 */
int task_kill(uint32_t id, int sig) {
    if (sig < 0 || sig >= _NSIG) return -1;

    task_t *target = NULL;
    for (int i = 0; i < task_count; i++) {
        if (task_pool[i].id == id) {
            target = &task_pool[i];
            break;
        }
    }
    if (!target || target->state == TASK_TERMINATED) return -1;
    if (sig == 0) return 0;

    /* 默认动作是"终止进程"的那些信号，在 SIG_DFL/NULL 下必须**当场杀掉**，
     * 不能只挂成 pending。原来只有 SIGTERM 走这里，SIGABRT/SIGSEGV 之类
     * 全部落到下面"挂 pending"的通用分支 —— 结果是 glibc 的 abort() 变成
     * 空操作：__stack_chk_fail → __libc_message → abort → raise(SIGABRT)
     * 什么都没发生，函数照常"返回"，于是执行流落进编译器排在 noreturn
     * 调用后面的 `int3; ud2`，对外表现就是莫名其妙的 SIGILL。
     * Chromium 上已经撞到三次（0xa90c46a / 0x9cfa0dd / 0x9bf1914），
     * 全是 `call __stack_chk_fail@plt` 后面那条 int3。 */
    int fatal_default = (target->sig_handler[sig] == SIG_DFL ||
                         target->sig_handler[sig] == NULL) &&
                        (sig == SIGTERM || sig == SIGABRT || sig == SIGSEGV ||
                         sig == SIGILL || sig == SIGFPE || sig == SIGBUS ||
                         sig == SIGTRAP || sig == SIGSYS || sig == SIGXCPU ||
                         sig == SIGXFSZ);
    if (sig == SIGKILL || fatal_default) {
        target->sig_exit_code = sig;
        if (target == current_task) {
            task_exit();
            return 0;
        }
        if (current_task && target->mm == current_task->mm)
            task_robust_cleanup(target);
        task_clear_child_tid(target);
        if (current_task && target->mm == current_task->mm)
            ldso_release_thread_tls(target);
        task_release_fd_table(target);
        task_release_mm(target);
        {
            extern void vfs_fs_release_owner(void *task_ptr);
            vfs_fs_release_owner(target);
            uint8_t tcpu = target->cpu < MAX_CPUS ? target->cpu : 0;
            uint64_t sf = smp_sched_lock_cpu(tcpu);
            sched_mark_dead(target);
            smp_sched_unlock_cpu(tcpu, sf);
        }
        return 0;
    }

    if (sig == SIGCONT) {
        if (target->stopped) {
            target->stopped = false;
            target->stop_reported = false;
            if (target != current_task && target->state == TASK_BLOCKED) {
                uint8_t tcpu = target->cpu < MAX_CPUS ? target->cpu : 0;
                uint64_t sf = smp_sched_lock_cpu(tcpu);
                if (target->state == TASK_BLOCKED)
                    sched_mark_ready(target);
                smp_sched_unlock_cpu(tcpu, sf);
            }
        }
        return 0;
    }
    if (sig == SIGSTOP ||
        ((sig == SIGTSTP || sig == SIGTTIN || sig == SIGTTOU) &&
         (target->sig_handler[sig] == SIG_DFL || target->sig_handler[sig] == NULL))) {
        target->stopped = true;
        target->stop_sig = sig;
        target->stop_reported = false;
        if (target == current_task) {
            while (target->stopped) task_yield();
        } else if (target->state != TASK_TERMINATED) {
            uint8_t tcpu = target->cpu < MAX_CPUS ? target->cpu : 0;
            uint64_t sf = smp_sched_lock_cpu(tcpu);
            if (target->snode.queued) {
                uint8_t qcpu = target->cpu < MAX_CPUS ? target->cpu : 0;
                (void)schedq_remove(&cpu_ready[qcpu], &target->snode);
            }
            if (target->state != TASK_TERMINATED)
                target->state = TASK_BLOCKED;
            smp_sched_unlock_cpu(tcpu, sf);
        }
        return 0;
    }

    if (target->sig_handler[sig] == SIG_IGN) return 0;

    if (current_task)
        target->sig_last_sender_pid = current_task->id;
    unsigned int signal_index = (unsigned int)(sig - 1);
    target->sig_pending.sig[signal_index / 64] |=
        (1ULL << (signal_index % 64));
    return 0;
}

/**
 * 简化版 fork: 克隆当前任务
 * 创建新任务，复制 fd 表和信号处理器，相同的入口函数。
 * 父任务返回子任务 ID，子任务在首次调度时返回 0。
 * @return 父进程返回子进程 ID，子进程返回 0，失败返回 -1
 */
static int task_fork_common(const hbos_linux_clone_context_t *linux_context) {
    if (!current_task) return -1;

    uint64_t alloc_irq = task_irq_save();
    spinlock_acquire(&task_alloc_lock);
    int idx = -1;
    int reuse = 0;
    for (int i = 1; i < task_count; i++) {
        if (task_pool[i].state == TASK_TERMINATED &&
            (!task_pool[i].parent_id || task_pool[i].thread_group_id != task_pool[i].id) &&
            !__atomic_load_n(&task_pool[i].on_cpu, __ATOMIC_ACQUIRE) &&
            !__atomic_load_n(&task_pool[i].wake_pending, __ATOMIC_ACQUIRE)) {
            idx = i;
            reuse = 1;
            break;
        }
    }
    if (idx < 0) {
        if (task_count >= MAX_TASKS) {
            spinlock_release(&task_alloc_lock);
            task_irq_restore(alloc_irq);
            return -1;
        }
        idx = task_count++;
    }

    task_t *child = &task_pool[idx];
    task_t *saved_next = child->next;
    uint64_t reused_stack = reuse ? child->stack_base : 0;
    memset(child, 0, sizeof(*child));
    child->state = TASK_BLOCKED;
    child->id = next_id++;
    if (!reuse) {
        child->next = task_pool[0].next;
        task_pool[0].next = child;
    } else {
        child->next = saved_next;
    }
    spinlock_release(&task_alloc_lock);
    task_irq_restore(alloc_irq);

    strncpy(child->name, current_task->name, TASK_NAME_MAX);
    child->name[TASK_NAME_MAX - 1] = '\0';
    child->entry = linux_context ? NULL : current_task->entry;
    child->arg = linux_context ? NULL : current_task->arg;
    child->exit_status = 0;
    child->kernel_errno = 0;
    child->parent_id = current_task->id;
    child->pgid = current_task->pgid;
    child->sid = current_task->sid;
    child->stopped = false;
    child->child_id = 0;
    child->child_peak_rss_pages = 0;
    child->stack_base = reused_stack;
    if (task_ensure_stack(child) < 0) {
        sched_mark_dead(child);
        return -1;
    }
    child->stack_size = TASK_STACK_SIZE;
    child->fpu_state = task_fpu_state[idx];
    task_fpu_capture(child->fpu_state);
    task_mm_t *parent_mm __attribute__((cleanup(task_mm_unlock))) =
        task_mm_lock_current();
    uint64_t child_pml4 = current_task->mm &&
                          current_task->mm->pml4_phys ?
        vmm_clone_address_space(current_task->mm->pml4_phys) : 0;
    child->mm = task_mm_alloc(
        child_pml4,
        current_task->mm ? current_task->mm->user_heap_start : 0,
        current_task->mm ? current_task->mm->user_heap_limit : 0,
        true);
    if (!child->mm || !child->mm->pml4_phys) {
        if (child->mm)
            task_release_mm(child);
        else if (child_pml4)
            vmm_destroy_address_space(child_pml4);
        sched_mark_dead(child);
        return -1;
    }
    if (current_task->mm) {
        child->mm->user_brk = current_task->mm->user_brk;
        child->mm->rss_pages = current_task->mm->rss_pages;
        child->mm->peak_rss_pages = current_task->mm->rss_pages;
    }
    if (current_task->mm &&
        task_copy_vm_areas(child->mm, current_task->mm) < 0) {
        task_release_mm(child);
        sched_mark_dead(child);
        return -1;
    }
    child->fs_base = task_get_fs_base();
    child->thread_group_id = child->id;
    child->parent_death_signal = current_task->parent_death_signal;
    child->dumpable = current_task->dumpable;
    child->no_new_privs = current_task->no_new_privs;
    child->uid  = current_task->uid;
    child->euid = current_task->euid;
    child->gid  = current_task->gid;
    child->egid = current_task->egid;
    child->group_count = current_task->group_count;
    if (child->group_count > TASK_NGROUPS_MAX) child->group_count = 0;
    for (uint32_t gi = 0; gi < child->group_count; gi++)
        child->groups[gi] = current_task->groups[gi];
    /* clear_child_tid 必须**继承**父进程值，不能清零。
     *
     * glibc 的 fork 是 clone(SIGCHLD|CLONE_CHILD_SETTID|CLONE_CHILD_CLEARTID)，
     * __clone 把 CLONE_CHILD_CLEARTID 的目标算成 fs:0x10 + tid_offset 直接
     * 传给内核（r10），和父进程 set_tid_address 登记的地址是同一个。Linux
     * 里 fork 出的子进程继承这个字段：子进程退出时内核往那儿写 0 并唤醒
     * futex，pthread_join / 进程回收才走得通。这里清零的话，子进程退出
     * 时没有任何人唤醒等待者，父进程就永远卡在 wait 上。
     *
     * robust_list 则**不**继承（Linux 语义）：fork 子进程的 robust list 是
     * 空的，要由 libc 在子进程里重新 set_robust_list。 */
    child->clear_child_tid = current_task->clear_child_tid;
    child->robust_list_head = NULL;
    child->robust_list_length = 0;
    /* CLONE_CHILD_SETTID："把子进程的 tid 写进这个用户地址"。
     *
     * Linux 保证 fork 返回到用户态**之前**那个槽里就已经是子进程的 pid，
     * 因为 glibc 的 __clone 返回后立刻 `mov %eax, (%rbx)` 之外也会读它
     * 判"我在父还是子"。内核这边只有分配完 task id 才知道 pid，所以
     * linux_clone_args 把目标地址塞进 context 让这里代写。
     *
     * 注意：这里调用时 vmm 已经切到子进程或父进程都可能，两个地址空间
     * 里这块内存在 fork 那一刻内容相同、映射也相同（深拷贝），所以直接
     * 写当前 CR3 也是对的；两边都会看到 tid。 */
    if (linux_context && linux_context->child_tid_written) {
        __atomic_store_n((uint32_t *)(uintptr_t)linux_context->child_tid_slot,
                         (uint32_t)child->id, __ATOMIC_RELEASE);
    }
    memcpy(child->dynamic_tls, current_task->dynamic_tls,
           sizeof(child->dynamic_tls));

    child->fd_table = task_fd_table_alloc();
    if (!child->fd_table) {
        task_release_mm(child);
        sched_mark_dead(child);
        return -1;
    }
    memcpy(child->fd_table->entries, current_task->fd_table->entries, sizeof(child->fd_table->entries));
    /* fd 表是**逐进程复制**的（不是共享指针），所以每一条 pipe fd 都要单独
     * 记一次引用。漏了这一步，子进程 exec/close 掉自己那份 fd 时就会把父
     * 进程还在用的 pipe_t 提前释放 —— zygote fork 之后父进程立刻在读管道，
     * 拿到的就是已释放内存（读到 EOF / 野数据），表现正是
     * "Cannot communicate with zygote"。 */
    for (int fd = 0; fd < POSIX_MAX_FDS; fd++) {
        if (child->fd_table->entries[fd].used)
            linux_compat_retain_entry(&child->fd_table->entries[fd]);
    }
    linux_compat_retain_task(child);
    memcpy(child->sig_handler, current_task->sig_handler, sizeof(child->sig_handler));
    memcpy(child->sig_action_flags, current_task->sig_action_flags,
           sizeof(child->sig_action_flags));
    memcpy(child->sig_action_restorer, current_task->sig_action_restorer,
           sizeof(child->sig_action_restorer));
    memcpy(child->sig_action_mask, current_task->sig_action_mask,
           sizeof(child->sig_action_mask));
    memset(&child->sig_pending, 0, sizeof(child->sig_pending));
    child->sig_blocked = current_task->sig_blocked;
    child->sig_exit_code = 0;
    child->sig_last_sender_pid = current_task->sig_last_sender_pid;
    child->sig_frame_active = false;
    child->sig_siginfo_depth = 0;
    child->sig_altstack_sp = current_task->sig_altstack_sp;
    child->sig_altstack_size = current_task->sig_altstack_size;
    child->sig_altstack_flags = current_task->sig_altstack_flags;
    child->sig_suppress_delivery = false;
    /* fork()'d child restarts from the same entry point in a cloned copy
     * of the parent's address space (see vmm_clone_address_space above) --
     * same executable, so the parent's own .symtab/.strtab (if any) is
     * still valid and at the same addresses for the child too. */
    child->host_symtab = current_task->host_symtab;
    child->host_strtab = current_task->host_strtab;
    child->host_symtab_count = current_task->host_symtab_count;
    /* /proc/<pid>/exe 也要继承：fork 出来的子进程和父进程跑的是同一个
     * 可执行文件（Linux 语义），而 Chromium 的 zygote host 在 fork 之后就
     * 靠 readlink("/proc/self/exe") 找自己的路径去把 zygote 重新 exec 起来。
     * 原来这里 memset 清零后一直没补，子进程看到的 exe 是空串。 */
    {
        size_t exe_len = 0;
        while (exe_len < sizeof(child->exe_path) - 1 &&
               current_task->exe_path[exe_len]) {
            child->exe_path[exe_len] = current_task->exe_path[exe_len];
            exe_len++;
        }
        child->exe_path[exe_len] = '\0';
        /* 只在"父进程自己就没有 exe_path"时报一行。Chromium 的 GPU/zygote
         * 子进程靠 execve("/proc/self/exe") 复刻自己，父进程 exe_path 一空，
         * 子进程就复刻不了、以 127 退出。正常情况下这行不打印。 */
        if (current_task->exe_path[0] != '/') {
            console_puts("\n[FORK] parent exe_path empty! parent=0x");
            sched_print_hex(current_task->id);
            console_puts(" child=0x");
            sched_print_hex(child->id);
            console_puts(" name=");
            console_puts(current_task->name);
            console_putchar('\n');
        }
    }

    uint64_t *sp = (uint64_t *)(child->stack_base + child->stack_size);
    void *launch_context;
    uint64_t launch_entry;
    if (linux_context) {
        sp -= sizeof(*linux_context) / sizeof(*sp);
        hbos_linux_clone_context_t *context =
            (hbos_linux_clone_context_t *)sp;
        *context = *linux_context;
        launch_context = context;
        launch_entry = (uint64_t)(uintptr_t)task_resume_linux_syscall;
    } else {
        launch_context = current_task->arg;
        launch_entry = (uint64_t)(uintptr_t)current_task->entry;
    }
    *--sp = launch_entry;
    *--sp = (uint64_t)launch_context;
    *--sp = (uint64_t)task_entry_trampoline;
    /* 这 7 个槽位的顺序必须与 task_switch 的恢复序列**镜像**：
     *   task_switch 在保存时依次 pushfq / rbp / rbx / r12 / r13 / r14 / r15，
     *   rsp 因此递减；恢复时按 pop r15 / r14 / r13 / r12 / rbx / rbp / popfq
     *   弹回。所以新任务栈上低地址→高地址必须是
     *   R15, R14, R13, R12, RBX, RBP, RFLAGS。
     * 这里用 *--sp 从高往低写，写入顺序就是 RFLAGS, RBP, RBX, R12, R13,
     * R14, R15 —— 与上面完全一致。写反了 r12/r13/r14 和 rbx/rbp 就会串台
     * （实测 fork 子进程 r13 拿到 r12 的值）。 */
    *--sp = 0x2;           // RFLAGS (IF enabled by trampoline)
    *--sp = 0;  // RBP
    *--sp = 0;  // RBX
    *--sp = 0;  // R12
    *--sp = 0;  // R13
    *--sp = 0;  // R14
    *--sp = 0;  // R15
    child->rsp = (uint64_t)sp;
    child->parallel_width = 1;
    child->affinity_any = 1;
    child->no_steal = 0;
    child->cpu = (uint8_t)pick_cpu_for(child);
    child->last_cpu = child->cpu;

    current_task->child_id = child->id;
    {
        uint64_t sf = smp_sched_lock_cpu(child->cpu);
        sched_mark_ready(child);
        smp_sched_unlock_cpu(child->cpu, sf);
    }
    return child->id;
}

int task_fork(void) {
    return task_fork_common(NULL);
}

int task_fork_linux(const hbos_linux_clone_context_t *context) {
    if (!context || !context->rip || !context->rsp) return -1;
    return task_fork_common(context);
}

static int task_clone_thread_common(
    const hbos_clone_request_t *request,
    const hbos_linux_clone_context_t *linux_context) {
    /*
     * This is intentionally the pthread-shaped subset of Linux clone().
     * It shares the address space and fd table directly, so context switches
     * do not copy state or involve a manager process.
     */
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
        CLONE_CHILD_SETTID = 0x01000000
    };
    const uint64_t required = CLONE_VM | CLONE_FILES |
                              CLONE_SIGHAND | CLONE_THREAD;
    const uint64_t supported = required | CLONE_FS | CLONE_SYSVSEM |
                               CLONE_SETTLS | CLONE_PARENT_SETTID |
                               CLONE_CHILD_CLEARTID | CLONE_CHILD_SETTID;

    if (!current_task || !request ||
        request->version != HBOS_CLONE_REQUEST_VERSION ||
        request->size != sizeof(*request))
        return -1;
    if ((request->flags & required) != required ||
        (request->flags & ~(supported | 0xffULL)) != 0)
        return -1;
    if (!task_user_address(request->entry) ||
        !task_user_address(request->stack) ||
        request->argument >= 0x0000800000000000ULL)
        return -1;
    if ((request->flags & CLONE_SETTLS) &&
        !task_user_address(request->tls))
        return -1;
    if ((request->flags & CLONE_PARENT_SETTID) &&
        !task_user_address(request->parent_tid))
        return -1;
    if ((request->flags & CLONE_CHILD_SETTID) &&
        !task_user_address(request->child_tid))
        return -1;
    if ((request->flags & CLONE_CHILD_CLEARTID) &&
        !task_user_address(request->clear_child_tid ?
            request->clear_child_tid : request->child_tid))
        return -1;
    if (!current_task->fd_table || !current_task->mm ||
        !current_task->mm->pml4_phys)
        return -1;

    uint64_t alloc_irq = task_irq_save();
    spinlock_acquire(&task_alloc_lock);
    int idx = -1;
    int reuse = 0;
    for (int i = 1; i < task_count; i++) {
        if (task_pool[i].state == TASK_TERMINATED &&
            (!task_pool[i].parent_id || task_pool[i].thread_group_id != task_pool[i].id) &&
            !__atomic_load_n(&task_pool[i].on_cpu, __ATOMIC_ACQUIRE) &&
            !__atomic_load_n(&task_pool[i].wake_pending, __ATOMIC_ACQUIRE)) {
            idx = i;
            reuse = 1;
            break;
        }
    }
    if (idx < 0) {
        if (task_count >= MAX_TASKS) {
            spinlock_release(&task_alloc_lock);
            task_irq_restore(alloc_irq);
            return -1;
        }
        idx = task_count++;
    }

    task_t *thread = &task_pool[idx];
    task_t *saved_next = thread->next;
    uint64_t reused_stack = reuse ? thread->stack_base : 0;
    memset(thread, 0, sizeof(*thread));
    thread->state = TASK_BLOCKED;
    thread->id = next_id++;
    if (!reuse) {
        thread->next = task_pool[0].next;
        task_pool[0].next = thread;
    } else {
        thread->next = saved_next;
    }
    spinlock_release(&task_alloc_lock);
    task_irq_restore(alloc_irq);

    strncpy(thread->name, current_task->name, TASK_NAME_MAX);
    thread->name[TASK_NAME_MAX - 1] = '\0';
    /* 线程与创建者属于同一个进程，/proc/<tid>/exe 必须指向同一个可执行文件。
     * 这里原来只 memset 后复制 name，exe_path 一直是空串 —— 后果是
     * Chromium 从"某个线程"里 fork 出 GPU/zygote 子进程时（日志里
     * parent name=ThreadPoolSingleThread...），子进程继承到空 exe_path，
     * 随后 execve("/proc/self/exe") 无法展开、以 127 退出，父进程报
     * "GPU process launch failed"。task_fork_common 早就复制了它，这里漏了。 */
    {
        size_t exe_len = 0;
        while (exe_len < sizeof(thread->exe_path) - 1 &&
               current_task->exe_path[exe_len]) {
            thread->exe_path[exe_len] = current_task->exe_path[exe_len];
            exe_len++;
        }
        thread->exe_path[exe_len] = '\0';
    }
    thread->parent_id = current_task->id;
    thread->pgid = current_task->pgid;
    thread->sid = current_task->sid;
    thread->stopped = false;
    thread->stack_base = reused_stack;
    if (task_ensure_stack(thread) < 0) {
        sched_mark_dead(thread);
        return -1;
    }
    thread->stack_size = TASK_STACK_SIZE;
    thread->fpu_state = task_fpu_state[idx];
    task_fpu_capture(thread->fpu_state);

    thread->mm = current_task->mm;
    __atomic_add_fetch(&thread->mm->refs, 1, __ATOMIC_ACQ_REL);
    thread->fs_base = (request->flags & CLONE_SETTLS) ?
                      request->tls : task_get_fs_base();
    thread->thread_group_id = current_task->thread_group_id;
    thread->parent_death_signal = current_task->parent_death_signal;
    thread->dumpable = current_task->dumpable;
    thread->no_new_privs = current_task->no_new_privs;
    thread->uid  = current_task->uid;
    thread->euid = current_task->euid;
    thread->gid  = current_task->gid;
    thread->egid = current_task->egid;
    thread->group_count = current_task->group_count;
    if (thread->group_count > TASK_NGROUPS_MAX) thread->group_count = 0;
    for (uint32_t gi = 0; gi < thread->group_count; gi++)
        thread->groups[gi] = current_task->groups[gi];
    thread->clear_child_tid =
        (request->flags & CLONE_CHILD_CLEARTID) ?
        (uint32_t *)(uintptr_t)(request->clear_child_tid ?
            request->clear_child_tid : request->child_tid) : NULL;
    thread->robust_list_head = NULL;
    thread->robust_list_length = 0;

    thread->fd_table = current_task->fd_table;
    __atomic_add_fetch(&thread->fd_table->refs, 1, __ATOMIC_ACQ_REL);
    memcpy(thread->sig_handler, current_task->sig_handler,
           sizeof(thread->sig_handler));
    memcpy(thread->sig_action_flags, current_task->sig_action_flags,
           sizeof(thread->sig_action_flags));
    memcpy(thread->sig_action_restorer, current_task->sig_action_restorer,
           sizeof(thread->sig_action_restorer));
    memcpy(thread->sig_action_mask, current_task->sig_action_mask,
           sizeof(thread->sig_action_mask));
    memset(&thread->sig_pending, 0, sizeof(thread->sig_pending));
    thread->sig_blocked = current_task->sig_blocked;
    thread->sig_exit_code = 0;
    thread->sig_frame_active = false;
    thread->sig_suppress_delivery = false;
    thread->host_symtab = current_task->host_symtab;
    thread->host_strtab = current_task->host_strtab;
    thread->host_symtab_count = current_task->host_symtab_count;

    uint64_t *sp = (uint64_t *)(thread->stack_base + thread->stack_size);
    void *launch_context = NULL;
    void (*launch_entry)(void) = NULL;
    if (linux_context) {
        sp -= sizeof(*linux_context) / sizeof(*sp);
        hbos_linux_clone_context_t *ctx =
            (hbos_linux_clone_context_t *)sp;
        *ctx = *linux_context;
        launch_context = ctx;
        launch_entry = task_resume_linux_syscall;
    } else {
        sp -= sizeof(ring3_launch_ctx_t) / sizeof(*sp);
        ring3_launch_ctx_t *ctx = (ring3_launch_ctx_t *)sp;
        ctx->user_entry = request->entry;
        ctx->user_stack = request->stack;
        ctx->user_argc = request->argument;
        ctx->user_argv = 0;
        launch_context = ctx;
        launch_entry = task_enter_ring3;
    }
    *--sp = (uint64_t)launch_entry;
    *--sp = (uint64_t)launch_context;
    *--sp = (uint64_t)task_entry_trampoline;
    *--sp = 0x2;
    *--sp = 0;
    *--sp = 0;
    *--sp = 0;
    *--sp = 0;
    *--sp = 0;
    *--sp = 0;
    thread->rsp = (uint64_t)sp;

    if (request->flags & CLONE_PARENT_SETTID)
        __atomic_store_n((uint32_t *)(uintptr_t)request->parent_tid,
                         thread->id, __ATOMIC_RELEASE);
    if (request->flags & CLONE_CHILD_SETTID)
        __atomic_store_n((uint32_t *)(uintptr_t)request->child_tid,
                         thread->id, __ATOMIC_RELEASE);

    thread->parallel_width = 1;
    thread->affinity_any = 1;
    thread->no_steal = 0;
    thread->cpu = (uint8_t)pick_cpu_for(thread);
    thread->last_cpu = thread->cpu;
    current_task->child_id = thread->id;
    {
        uint64_t sf = smp_sched_lock_cpu(thread->cpu);
        sched_mark_ready(thread);
        smp_sched_unlock_cpu(thread->cpu, sf);
    }
    return (int)thread->id;
}

int task_clone_user_thread(const hbos_clone_request_t *request) {
    return task_clone_thread_common(request, NULL);
}

static void task_debug_put_dec(int value) {
    char buf[16];
    int n = 0;
    if (value < 0) { console_putchar('-'); value = -value; }
    do { buf[n++] = (char)('0' + value % 10); value /= 10; } while (value);
    while (n--) console_putchar(buf[n]);
}

static void task_debug_put_hex(uint64_t value) {
    static const char digits[] = "0123456789abcdef";
    for (int shift = 60; shift >= 0; shift -= 4)
        console_putchar(digits[(value >> shift) & 0xf]);
}

/* 在当前 CR3 下按虚拟地址读用户内存。
 *
 * 只在诊断路径上用，所以不做 COW/换入，纯粹"页表里有就拷"。HBOS 的内核
 * 高半区对物理内存是恒等映射（vmm_get_phys 的实现直接拿 PTE 里的物理地址
 * 当指针解引用就是证据），所以拿到物理地址后再加上页内偏移就能直接读。 */
static int task_debug_peek_user(uint64_t address, void *dst, size_t length) {
    uint8_t *out = (uint8_t *)dst;
    while (length) {
        uint64_t page = address & ~0xfffULL;
        uint64_t offset = address - page;
        uint64_t chunk = 0x1000ULL - offset;
        if (chunk > length) chunk = length;
        uint64_t phys = vmm_get_phys(page);
        if (!phys) return 0;
        const uint8_t *in = (const uint8_t *)(uintptr_t)(phys + offset);
        for (uint64_t i = 0; i < chunk; i++) out[i] = in[i];
        out += chunk;
        address += chunk;
        length -= chunk;
    }
    return 1;
}

/* 排错开关，见 src/syscall.c 的 linux_debug_set_flag()。 */
int task_debug_trace_clone = 0;

int task_clone_linux_thread(const hbos_clone_request_t *request,
                            const hbos_linux_clone_context_t *context) {
    if (!context || context->rip != request->entry ||
        context->rsp != request->stack) {
        if (task_debug_trace_clone)
            console_puts("[CLONE-THREAD] context mismatch\n");
        return -1;
    }
    int tid = task_clone_thread_common(request, context);
    if (task_debug_trace_clone) {
        /* 子线程"零 syscall 就崩"时，最需要知道的就是它到底有没有被
         * 建出来、入口和栈顶是什么。这三行足够判断是不是 clone 参数
         * 本身的问题。 */
        console_puts("[CLONE-THREAD] tid=");
        task_debug_put_dec(tid);
        console_puts(" entry=0x");
        task_debug_put_hex(request->entry);
        console_puts(" stack=0x");
        task_debug_put_hex(request->stack);
        console_puts(" tls=0x");
        task_debug_put_hex(request->tls);
        console_puts(" flags=0x");
        task_debug_put_hex(request->flags);
        console_putchar('\n');
    }
    return tid;
}


/** 获取活跃任务数（不含 TERMINATED） */
int task_get_count(void) {
    int c = 0;
    for (int i = 0; i < task_count; i++) {
        if (task_pool[i].state != TASK_TERMINATED) c++;
    }
    return c;
}

const task_t *task_get_active(uint32_t index) {
    uint32_t visible = 0;
    for (int i = 0; i < task_count; i++) {
        if (task_pool[i].state == TASK_TERMINATED) continue;
        if (visible == index) return &task_pool[i];
        visible++;
    }
    return NULL;
}

/** 列出所有活跃任务到控制台 */
void task_list_all(void) {
    console_puts("\n\x1b[33mTask List\x1b[0m\n");
    console_puts("  \x1b[36mID  Name                 State      Prio Cpu\x1b[0m\n");
    for (int i = 0; i < task_count; i++) {
        task_t *t = &task_pool[i];
        if (t->state == TASK_TERMINATED) continue;

        // 打印 ID
        char buf[16];
        int bi = 0, id = t->id;
        do { buf[bi++] = '0' + (id % 10); id /= 10; } while (id);
        console_puts("  ");
        for (int j = bi - 1; j >= 0; j--) console_putchar(buf[j]);
        console_puts("  ");

        // 打印名称
        console_puts(t->name);
        int pad = 20 - (int)strlen(t->name);
        for (int p = 0; p < pad; p++) console_putchar(' ');

        // 打印状态
        const char *state_str;
        switch (t->state) {
            case TASK_READY:      state_str = "READY"; break;
            case TASK_RUNNING:    state_str = "RUNNING"; break;
            case TASK_BLOCKED:    state_str = "BLOCKED"; break;
            case TASK_TERMINATED: state_str = "TERMINATED"; break;
            default:              state_str = "UNKNOWN"; break;
        }
        console_puts(state_str);
        int spad = 11 - (int)strlen(state_str);
        for (int p = 0; p < spad; p++) console_putchar(' ');
        console_putchar((char)('0' + (t->prio % 10)));
        console_puts("    ");
        console_putchar((char)('0' + (task_get_cpu(t) % 10)));
        console_putchar('\n');
    }
    console_puts("\n");
}

/*
 * 每核抢占关断深度
 * ══════════════════
 * 旧实现是**一个全局** int：任一核 task_preempt_disable() 之后，所有核的
 * task_schedule() 都会提前返回 —— vfs_fs_lock 持锁期间整机调度被冻结
 * （安全，但把别的核一起拖住）。改为每核一份：
 *   · 调度器只认本核计数（下面 task_schedule 的第一句）；
 *   · 实例本身按 64 字节对齐（见 core/preempt.h），避免伪共享；
 *   · 任务在"关抢占"期间不会迁移（迁移只发生在 task_schedule 里，
 *     而它被本核计数挡住），所以 disable/enable 永远落在同一个核上。
 * 计数器语义（含饱和/下溢保护）在 core/preempt.h，宿主单测覆盖。
 */

/** @brief 把本核的抢占关断深度强制清零（仅供 idle 路径自救） */
void task_preempt_reset_current(void) {
    int c = my_cpu();
    preempt_state_enable(&g_preempt[c]);
    preempt_state_enable(&g_preempt[c]);
    preempt_state_enable(&g_preempt[c]);
    preempt_state_enable(&g_preempt[c]);
}

void task_preempt_disable(void) {
    preempt_state_disable(&g_preempt[my_cpu()]);
}

void task_preempt_enable(void) {
    preempt_state_enable(&g_preempt[my_cpu()]);
}

void task_schedule(void) {
    if (!preempt_state_allows_schedule(&g_preempt[my_cpu()])) {
        extern int linux_debug_syscall_dump;
        static int blk_dbg[MAX_CPUS];
        int c0 = my_cpu();
        if (linux_debug_syscall_dump && c0 >= 0 && c0 < MAX_CPUS && blk_dbg[c0] < 4) {
            blk_dbg[c0]++;
            console_puts("[SCHED-BLOCK] cpu=");
            console_putchar((char)('0' + (c0 % 10)));
            console_puts(" q=");
            console_putchar((char)('0' + (schedq_count(&cpu_ready[c0]) % 10)));
            console_puts("\n");
        }
        return;
    }
    if (!current_task || current_task->state == TASK_TERMINATED) return;
    uint64_t irq_flags = task_irq_save();
    smp_sched_lock();
    task_wake_sleepers_local(my_cpu());
    task_t *cur = current_task;
    if (cur->state == TASK_RUNNING)
        sched_mark_ready(cur);
    /* 合并：sched_pick_valid（④）在轮转选择之上加了切换前上下文校验，
     * 坏帧任务直接丢弃，调度器继续选下一个。 */
    task_t *next = sched_pick_valid();
    if (!next || next == cur) {
        /* 这一轮没换成别的任务：把状态改回 RUNNING。
         * sched_mark_ready 会把 state 置成 READY，但任务其实一步都没离开
         * CPU。若就这么返回，它下次 yield 时"只有 RUNNING 才入队"的判断
         * 会把它漏掉——一旦被切走就再也回不到就绪队列，最终表现为
         * "All tasks terminated" 或者一个核凭空消失。 */
        if (cur->state == TASK_READY) cur->state = TASK_RUNNING;
        smp_sched_unlock();
        task_irq_restore(irq_flags);
        return;
    }
    /* 不变量：被换下去的任务必须躺在就绪队列里。schedq_pick 会把"本核
     * 正在跑的那个"从队头弹掉，如果这一轮恰好弹到它、又选了别的任务，
     * 它就会既不在队列里也不在跑——再也回不来。这里补一次入队。 */
    int me = my_cpu();
    if (cur != next && cur != cpu_idle[me] &&
        cur->state != TASK_TERMINATED &&
        cur->state != TASK_BLOCKED && !cur->snode.queued) {
        cur->cpu = (uint8_t)me;
        cur->last_cpu = (uint8_t)me;
        (void)schedq_push(&cpu_ready[me], &cur->snode, cur->prio);
    }
    sched_mark_running(next);
    smp_trace_switch(__func__, next);
    task_t *prev = current_task;
    current_task = next;
    task_switch_kernel_context(prev, next);
    tss_set_stack_cpu(my_cpu(), next->stack_base + next->stack_size);
    task_switch_tls(prev, next);
    task_sig_deliver(next);
    task_switch(&prev->rsp, &next->rsp, prev->fpu_state, next->fpu_state, &prev->on_cpu);
    smp_sched_unlock();
    task_irq_restore(irq_flags);
    task_reap_address_spaces();
}

static volatile uint32_t pit_frequency_hz;

uint32_t pit_get_frequency_hz(void) {
    return pit_frequency_hz;
}

uint64_t pit_ticks_from_ms(uint32_t ms) {
    uint32_t frequency = pit_frequency_hz;
    if (!frequency || !ms) return 0;
    return ((uint64_t)ms * frequency + 999U) / 1000U;
}

void pit_init(uint32_t freq_hz) {
    if (!freq_hz) freq_hz = PIT_DEFAULT_FREQUENCY_HZ;
    uint32_t divisor = 1193182 / freq_hz;
    if (divisor < 1) divisor = 1;
    if (divisor > 65535) divisor = 65535;
    pit_frequency_hz = 1193182U / divisor;
    __asm__ volatile("outb %0, %1" :: "a"((uint8_t)0x36), "Nd"(0x43));
    __asm__ volatile("outb %0, %1" :: "a"((uint8_t)(divisor & 0xFF)), "Nd"(0x40));
    __asm__ volatile("outb %0, %1" :: "a"((uint8_t)((divisor >> 8) & 0xFF)), "Nd"(0x40));
}

int task_has_pending_signal(void) {
    task_t *t = current_task;
    if (!t) return 0;
    for (int w = 0; w < _NSIG_WORDS; w++) {
        if (t->sig_pending.sig[w] & ~t->sig_blocked.sig[w]) return 1;
    }
    return 0;
}

int task_cpu_uses_pml4(int cpu, uint64_t pml4_phys) {
    if (cpu < 0 || cpu >= MAX_CPUS) return 0;
    if (!pml4_phys) return 1;
    task_t *cur = __atomic_load_n(&cpu_current[cpu], __ATOMIC_ACQUIRE);
    if (!cur || !cur->mm) return 0;
    return cur->mm->pml4_phys == pml4_phys;
}

void task_sig_deliver(task_t *task) {
    if (!task) return;

    /*
     * 快速路径: 该任务当前没有任何 pending 信号时立即返回。
     * 本函数在每次上下文切换（task_yield/task_schedule/task_exit）都会
     * 被调用，而绝大多数切换时 sig_pending 是空的；原实现无条件循环
     * 63 次逐位检查，把这个常见情况变成了固定开销。_NSIG_WORDS == 1
     * 时这里就是一次 u64 比较，O(1) 短路。
     */
    bool any_pending = false;
    for (int w = 0; w < _NSIG_WORDS; w++) {
        if (task->sig_pending.sig[w]) { any_pending = true; break; }
    }
    if (!any_pending) return;

    for (int sig = 1; sig < _NSIG; sig++) {
        int word = (sig - 1) / 64;
        int bit = (sig - 1) % 64;
        if (!(task->sig_pending.sig[word] & (1ULL << bit))) continue;
        if (task->sig_blocked.sig[word] & (1ULL << bit)) {
            /* 被阻塞的信号：若进程注册了关注该信号的 signalfd，消费进
             * 队列（Linux 语义：signalfd 接收被阻塞的信号）。 */
            extern int linux_compat_signalfd_consume(task_t *task, int sig);
            if (linux_compat_signalfd_consume(task, sig))
                task->sig_pending.sig[word] &= ~(1ULL << bit);
            continue;
        }

        if (sig == SIGKILL || sig == SIGSTOP || sig == SIGCONT) {
            task->sig_pending.sig[word] &= ~(1ULL << bit);
            if (sig == SIGKILL) {
                task->sig_exit_code = 9;
                sched_mark_dead(task);
            }
            return;
        }

        void (*handler)(int) = task->sig_handler[sig];
        if (handler == SIG_DFL || handler == NULL) {
            task->sig_pending.sig[word] &= ~(1ULL << bit);
            if (sig == SIGINT || sig == SIGTERM || sig == SIGQUIT ||
                sig == SIGILL || sig == SIGSEGV || sig == SIGFPE ||
                sig == SIGBUS || sig == SIGABRT || sig == SIGPIPE) {
                task->sig_exit_code = sig;
                sched_mark_dead(task);
            }
            return;
        } else if (handler == SIG_IGN) {
            task->sig_pending.sig[word] &= ~(1ULL << bit);
            return;
        } else {
            /* A user handler must never be called at CPL0.  Leave it pending;
             * linux_signal_prepare_return() builds the ring3 return frame at
             * the next native syscall boundary. */
            return;
        }
    }
}

/* ---- 进程组 / 会话 / 作业控制 ---- */
int task_kill_pgrp(uint32_t pgid, int sig) {
    int n = 0;
    if (!pgid) return 0;
    for (int i = 0; i < task_count; i++) {
        task_t *t = &task_pool[i];
        if (t->state == TASK_TERMINATED || t->pgid != pgid) continue;
        if (t->thread_group_id && t->thread_group_id != t->id) continue;
        if (task_kill(t->id, sig) == 0) n++;
    }
    return n;
}

int task_getpgid(uint32_t pid) {
    if (pid == 0) return current_task ? (int)current_task->pgid : 0;
    const task_t *t = task_get_by_id(pid);
    return (t && t->state != TASK_TERMINATED) ? (int)t->pgid : -3;
}

int task_getsid(uint32_t pid) {
    if (pid == 0) return current_task ? (int)current_task->sid : 0;
    const task_t *t = task_get_by_id(pid);
    return (t && t->state != TASK_TERMINATED) ? (int)t->sid : -3;
}

/* execve 的"原地替换"语义移植。
 *
 * HBOS 的 exec 是"加载新镜像 → 建一个新任务 → 让当前任务退出"，所以
 * 语义上必须手工把 exec 应当保留的东西从老任务搬到新任务身上。少了这一步，
 * 新进程就是一张白纸：
 *   - fd 表是空的 —— fork 时继承的管道/socketpair 全丢。zygote 靠它跟浏览器
 *     进程通信，丢 fd 的直接后果就是父进程报 "Cannot communicate with zygote"；
 *   - parent_id 指向那个马上要退出的老任务，waitpid/进程树立刻断掉；
 *   - 进程组/会话全乱。
 *
 * 保留的东西（Linux 语义）：
 *   - 非 FD_CLOEXEC 的 fd；
 *   - 进程组、会话、父进程、umask 对齐到老任务；
 *   - 信号掩码保留、处理器已由 spawn 路径清零成 SIG_DFL；
 *   - clear_child_tid / robust_list 清空（exec 后由 libc 重新注册）。 */
int task_exec_inherit(int new_id) {
    task_t *old = current_task;
    task_t *fresh = task_lookup((uint32_t)new_id);
    if (!old || !fresh || fresh == old) return new_id;

    /* 父进程与进程组：新任务继承老任务的"位置"，而不是认老任务当爹。 */
    fresh->parent_id = old->parent_id;
    old->parent_id = 0;
    fresh->pgid = old->pgid;
    fresh->sid = old->sid;

    /* A new executable gets a new TLS layout; the interpreter sets FS itself. */
    fresh->fs_base = 0;

    /* fd 表：exec 保留所有非 FD_CLOEXEC 的条目。
     *
     * fd 表本身是引用计数的（fork 时 refs++），所以这里让新任务**共享**
     * 老任务这张表即可 —— 老任务随后 task_exit() 只会把 refs 减一，表本身
     * 还活着，新进程照样能用那些管道。比起整表搬移，这条路不需要关心
     * pipe_t 的 retain/release 记账，也不会漏引用。
     *
     * 先把 cloexec 的条目关掉（这是 exec 的语义），再转移所有权。
     *
     * 注意 fd_entry.flags 里存的是 open(2) 的 O_* 标志，不是 fcntl(F_SETFD)
     * 的那个 1 位 FD_CLOEXEC 值；HBOS 把两者都折进同一个 flags 字段，
     * 所以这里按 O_CLOEXEC(0x80000) 判断。 */
    if (old->fd_table && fresh->fd_table) {
        for (int fd = 0; fd < POSIX_MAX_FDS; fd++) {
            fd_entry_t *entry = &old->fd_table->entries[fd];
            if (!entry->used) continue;
            if (!(entry->flags & O_CLOEXEC)) continue;
            linux_compat_release_entry(entry);
            entry->used = 0;
        }
        task_release_fd_table(fresh);   /* 还掉刚分配的空表 */
        __atomic_add_fetch(&old->fd_table->refs, 1, __ATOMIC_ACQ_REL);
        fresh->fd_table = old->fd_table;
    }

    /* exec 之后没有"子线程退出要清 tid"这回事，libc 会重新 set_tid_address。
     * 老任务也不能再往父进程的 tid 槽里写 0 —— 那个 futex 属于父进程自己的
     * 线程管理，被 exec 出来的子进程碰一下就乱套。 */
    fresh->clear_child_tid = NULL;
    fresh->robust_list_head = NULL;
    fresh->robust_list_length = 0;
    old->clear_child_tid = NULL;

    /* 信号状态。
     *
     * Linux 的 execve 规则：
     *   - 被屏蔽（blocked）的信号集合**保留** —— 这是 POSIX 明确要求的，
     *     于是"先屏蔽再 exec"是安全的原子序列（chromium 的 zygote 就靠它）；
     *   - 已设置自定义处理函数的信号复位成 SIG_DFL；
     *   - **SIG_IGN 保留** —— 这条经常被忽略，但 Chromium 的 crashpad 和
     *     不少 daemon 都靠 "signal(SIGPIPE, SIG_IGN)" 传给子进程；
     *   - 挂起的信号保留（同一进程号，信号不能凭 exec 逃掉）。
     *
     * spawn 出来的新任务信号状态是一张白纸，这里按上述规则补齐。 */
    for (int sig = 1; sig < _NSIG; sig++) {
        if (old->sig_handler[sig] == SIG_IGN) {
            fresh->sig_handler[sig] = SIG_IGN;
            fresh->sig_action_flags[sig] = old->sig_action_flags[sig];
        }
    }
    fresh->sig_blocked = old->sig_blocked;
    fresh->sig_pending = old->sig_pending;

    /* exec preserves the public PID. The retiring kernel continuation gets
     * the temporary loader ID, so waitpid cannot reap it as a successful
     * child before the actual executable has exited. */
    uint64_t irq = task_irq_save();
    spinlock_acquire(&task_alloc_lock);
    uint32_t public_id = old->id;
    fresh->id = public_id;
    fresh->thread_group_id = old->thread_group_id;
    old->id = (uint32_t)new_id;
    old->thread_group_id = old->id;
    spinlock_release(&task_alloc_lock);
    task_irq_restore(irq);

    /* /proc/self/exe、符号表、可执行路径：新镜像自己已经设好，不覆盖。 */
    return (int)public_id;
}

int task_setpgid(uint32_t pid, uint32_t pgid) {
    task_t *t = pid ? task_lookup(pid) : current_task;
    if (!t || t->state == TASK_TERMINATED) return -3;      /* ESRCH */
    if (t != current_task && t->parent_id != current_task->id) return -3;
    if (t->sid != current_task->sid) return -1;            /* EPERM */
    if (t->sid == t->id) return -1;                        /* 会话首进程 */
    if (pgid == 0) pgid = t->id;
    if (pgid != t->id) {                                   /* 只能加入同会话已有组 */
        int ok = 0;
        for (int i = 0; i < task_count; i++)
            if (task_pool[i].state != TASK_TERMINATED && task_pool[i].pgid == pgid &&
                task_pool[i].sid == t->sid) { ok = 1; break; }
        if (!ok) return -1;
    }
    t->pgid = pgid;
    return 0;
}

int task_setsid(void) {
    if (!current_task) return -1;
    for (int i = 0; i < task_count; i++)                   /* 已是组长 → EPERM */
        if (task_pool[i].state != TASK_TERMINATED && task_pool[i].id != current_task->id &&
            task_pool[i].pgid == current_task->id) return -1;
    current_task->sid = current_task->pgid = current_task->id;
    return (int)current_task->id;
}
