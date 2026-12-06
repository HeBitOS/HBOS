#include "smp.h"
#include "acpi.h"
#include "string.h"
#include "core/cpu.h"
#include "core/io.h"
#include "core/task.h"

extern void console_puts(const char *s);

static per_cpu_t cpu_data[MAX_CPUS];
static int cpu_count;
static uint64_t lapic_base_phys;
static volatile uint32_t *lapic_base;
static int g_x2apic_mode = 0;
static uint32_t g_lapic_ticks_10ms = 625000U;
static int g_com1_present = -1;
static uint64_t tlb_requested[MAX_CPUS];
static uint64_t tlb_completed[MAX_CPUS];
static volatile uint32_t g_tlb_shootdown_active;
/* 每核一把调度锁（不是一把全局锁）。
 *
 * 之前用单把全局 sched_lock：任何一个核在持锁状态下卡住（实测 AP 会停在
 * task_idle_entry 的 sti;hlt），另一个核就永久自旋、整机停摆。
 * 每个核只管自己的就绪队列，本来就不需要跨核串行化；跨核只有"偷任务"
 * 需要短暂的互斥，那里用 trylock（抢不到就跳过），不会阻塞。 */
static spinlock_t sched_lock_per[MAX_CPUS];

/* AP 的 LAPIC 定时器中断计数（诊断用：确认 AP 抢占节拍是否在走）。
 * gdt_idt.c 的 IRQ_SMP_TIMER 分支递增它，内核 diag 打印读取它。 */
volatile uint64_t g_ap_timer_ticks;

/* 每核最近的调度锁操作轨迹：记录 (0=lock / 1=unlock, 调用者返回地址)。
 * 死锁时把持有者的轨迹打出来，就能直接看到是哪次加锁之后没有配对释放。 */
#define LOCK_TRACE_N 16
typedef struct { uint8_t op; uint64_t ra; } lock_trace_t;
static lock_trace_t g_lock_trace[MAX_CPUS][LOCK_TRACE_N];
static uint8_t g_lock_trace_pos[MAX_CPUS];

static void lock_trace_push(int c, uint8_t op, uint64_t ra) {
    if (c < 0 || c >= MAX_CPUS) return;
    uint8_t p = g_lock_trace_pos[c];
    g_lock_trace[c][p].op = op;
    g_lock_trace[c][p].ra = ra;
    g_lock_trace_pos[c] = (uint8_t)((p + 1) & (LOCK_TRACE_N - 1));
}



#define TRAMPOLINE_ADDR 0x8000
#define TRAMPOLINE_STACK_SIZE 4096

static uint32_t lapic_get_id(void);

void spinlock_init(spinlock_t *lock) {
    lock->lock = 0;
}

/* 自旋超限时打印持有者：把"看不见的死锁"变成一条确定的日志。
 * 阈值取 8000 万次 pause，正常竞争远达不到；真死锁时约几秒内触发。 */
static void spinlock_dump_udec(uint64_t v) {
    char b[24]; int i = 0;
    if (!v) b[i++] = '0';
    else { char t[24]; int j = 0;
           while (v) { t[j++] = (char)('0' + (int)(v % 10)); v /= 10; }
           while (j) b[i++] = t[--j]; }
    b[i] = 0;
    console_puts(b);
}

/* 每个核当前正在等待的锁地址（0 = 没在等）。
 * 死锁时把它和 holder 一起打出来，就能直接看到 ABBA 的另一半。 */
static volatile uintptr_t g_wait_lock[MAX_CPUS];
/* 每核在中断里记录"最后已知 RIP"：死锁时能看出那个核卡在哪段代码。 */
volatile uint64_t g_last_rip[MAX_CPUS];

void spinlock_acquire(spinlock_t *lock) {
    uint32_t spins = 0;
    int me_idx = smp_cpu_index();
    if (me_idx < 0 || me_idx >= MAX_CPUS) me_idx = 0;
    while (__sync_lock_test_and_set(&lock->lock, 1)) {
        /* A shootdown caller may own this lock with IRQs disabled. */
        smp_tlb_poll();
        g_wait_lock[me_idx] = (uintptr_t)lock;
        if (++spins == 80000000u) {
            console_puts("\n[SPIN-STUCK] lock=");
            spinlock_dump_udec((uint64_t)(uintptr_t)lock);
            console_puts(" holder_cpu=");
            spinlock_dump_udec(lock->holder > 0 ? (uint64_t)(lock->holder - 1) : 0xFFFFFFFFu);
            console_puts("\n");
        }
        __asm__ volatile("pause");
    }
    g_wait_lock[me_idx] = 0;
    lock->holder = (int32_t)lapic_get_id() + 1;
    __asm__ volatile("" ::: "memory");
}

void spinlock_release(spinlock_t *lock) {
    __asm__ volatile("" ::: "memory");
    lock->holder = 0;
    lock->lock = 0;
}
static uint32_t lapic_read(uint32_t offset) {
    if (g_x2apic_mode) {
        return (uint32_t)rdmsr(0x800U + (offset >> 4));
    }
    return *(volatile uint32_t *)((uint8_t *)lapic_base + offset);
}

static void lapic_write(uint32_t offset, uint32_t value) {
    if (g_x2apic_mode) {
        wrmsr(0x800U + (offset >> 4), (uint64_t)value);
        return;
    }
    *(volatile uint32_t *)((uint8_t *)lapic_base + offset) = value;
}

static uint32_t lapic_get_id(void) {
    if (g_x2apic_mode) {
        return lapic_read(LAPIC_ID);
    }
    return lapic_read(LAPIC_ID) >> 24;
}

static void lapic_write_icr(uint32_t apic_id, uint32_t icr_lo) {
    if (g_x2apic_mode) {
        __asm__ volatile("mfence" ::: "memory");
        wrmsr(0x830U, ((uint64_t)apic_id << 32) | (uint64_t)icr_lo);
        return;
    }
    while (lapic_read(LAPIC_ICR_LO) & LAPIC_ICR_PENDING) {
        __asm__ volatile("pause");
    }
    lapic_write(LAPIC_ICR_HI, apic_id << 24);
    lapic_write(LAPIC_ICR_LO, icr_lo);
    while (lapic_read(LAPIC_ICR_LO) & LAPIC_ICR_PENDING) {
        __asm__ volatile("pause");
    }
}

void smp_send_ipi(uint32_t apic_id, uint32_t vector) {
    uint64_t flags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    lapic_write_icr(apic_id, vector | LAPIC_DELIVERY_FIXED);
    if (flags & (1ULL << 9)) __asm__ volatile("sti" ::: "memory");
}

/**
 * @brief 通知所有其他在线 CPU 刷新 TLB
 *
 * 背景：HBOS 之前完全没有 TLB shootdown，`smp_send_ipi()` 定义了却从未被调用。
 * 一旦某个核释放了页表（如进程退出时销毁地址空间），其他核可能仍缓存着
 * 这些映射，继续访问就会命中已释放的物理页 —— 在 -smp 2 下表现为
 * 进程退出路径随机卡死。
 *
 * 这里向除自己以外的每个在线核发一个 IPI，接收侧在中断里重载 CR3
 * （整表刷新，简单可靠；页表释放是低频路径，不需要按页优化）。
 */
/** @brief 叫醒指定核重新调度（跨核唤醒用） */
void smp_send_reschedule(int cpu) {
    if (cpu < 0 || cpu >= MAX_CPUS || !lapic_base) return;
    if (!cpu_data[cpu].online) return;
    if (cpu_data[cpu].apic_id == smp_get_apic_id()) return;   /* 自己不用发 */
    smp_send_ipi(cpu_data[cpu].apic_id, IRQ_RESCHEDULE);
}

void smp_tlb_poll(void) {
    if (!lapic_base || cpu_count <= 1) return;
    if (!__atomic_load_n(&g_tlb_shootdown_active, __ATOMIC_ACQUIRE)) return;
    uint64_t flags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    int self = smp_cpu_index();
    uint64_t requested = __atomic_load_n(&tlb_requested[self], __ATOMIC_ACQUIRE);
    if (__atomic_load_n(&tlb_completed[self], __ATOMIC_RELAXED) != requested) {
        uint64_t cr3;
        __asm__ volatile("mov %%cr3, %0; mov %0, %%cr3" : "=r"(cr3) :: "memory");
        __atomic_store_n(&tlb_completed[self], requested, __ATOMIC_RELEASE);
    }
    if (flags & (1ULL << 9)) __asm__ volatile("sti" ::: "memory");
}

void smp_tlb_shootdown_mm(uint64_t pml4_phys) {
    if (cpu_count <= 1 || !lapic_base) return;
    extern int task_cpu_uses_pml4(int cpu, uint64_t pml4_phys);
    uint64_t flags, tickets[MAX_CPUS] = {0};
    /* Pin this call to its CPU; simultaneous callers service one another
     * while waiting, so neither IRQ masking nor lock ownership deadlocks. */
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    int self = smp_cpu_index();
    int sent = 0;
    __atomic_fetch_add(&g_tlb_shootdown_active, 1, __ATOMIC_ACQ_REL);
    for (int i = 0; i < cpu_count; i++) {
        if (!cpu_data[i].online || i == self) continue;
        if (pml4_phys && !task_cpu_uses_pml4(i, pml4_phys)) continue;
        tickets[i] = __atomic_add_fetch(&tlb_requested[i], 1, __ATOMIC_RELEASE);
        smp_send_ipi(cpu_data[i].apic_id, IRQ_TLB_SHOOTDOWN);
        sent = 1;
    }
    if (sent) {
        uint32_t spins = 0;
        for (int i = 0; i < cpu_count; i++)
            while (tickets[i] && __atomic_load_n(&tlb_completed[i], __ATOMIC_ACQUIRE) < tickets[i]) {
                smp_tlb_poll();
                if (++spins == 80000000u) {
                    smp_panic_puts("\n[TLB-STUCK] self=");
                    smp_panic_hex((uint64_t)self);
                    smp_panic_puts(" wait_cpu=");
                    smp_panic_hex((uint64_t)i);
                    smp_panic_puts(" req=");
                    smp_panic_hex(tickets[i]);
                    smp_panic_puts(" done=");
                    smp_panic_hex(__atomic_load_n(&tlb_completed[i], __ATOMIC_RELAXED));
                    smp_panic_puts("\n");
                }
                __asm__ volatile("pause");
            }
    }
    __atomic_fetch_sub(&g_tlb_shootdown_active, 1, __ATOMIC_RELEASE);
    smp_tlb_poll();
    if (flags & (1ULL << 9)) __asm__ volatile("sti" ::: "memory");
}

void smp_tlb_shootdown(void) {
    smp_tlb_shootdown_mm(0);
}

uint32_t smp_get_apic_id(void) {
    return lapic_get_id();
}

per_cpu_t *smp_get_percpu(void) {
    uint32_t id = lapic_get_id();
    for (int i = 0; i < cpu_count; i++) {
        if (cpu_data[i].apic_id == id) return &cpu_data[i];
    }
    return &cpu_data[0];
}

per_cpu_t *smp_get_percpu_by_id(uint32_t apic_id) {
    for (int i = 0; i < cpu_count; i++) {
        if (cpu_data[i].apic_id == apic_id) return &cpu_data[i];
    }
    return NULL;
}

int smp_cpu_count(void) {
    return cpu_count;
}

int smp_cpu_index(void) {
    int c = smp_cpu_index_exact();
    return c < 0 ? 0 : c;
}

/**
 * @brief 严格版核号查询：查不到返回 -1
 *
 * smp_cpu_index() 的 0 兜底对"取本核当前任务"这类用途是安全的，但对
 * **可重入锁的持有者标记**是灾难：任何一个没登记进 cpu_data[] 的核都会
 * 被当成 BSP，于是拿 BSP 的标记去和持有者比较，误判成"同核重入"、跳过
 * 加锁直接输出。控制台锁就是踩了这个坑（串口里出现半行粘连）。
 * 需要区分"确实是 BSP"和"不知道是哪颗核"的调用方必须用这个版本。
 */
int smp_cpu_index_exact(void) {
    if (!lapic_base || cpu_count <= 0) return 0;   /* 早期/单核：只可能是 BSP */
    uint32_t id = lapic_get_id();
    for (int i = 0; i < cpu_count && i < MAX_CPUS; i++) {
        if (cpu_data[i].apic_id == id) return i;
    }
    return -1;
}

void smp_lapic_eoi(void) {
    if (lapic_base) lapic_write(LAPIC_EOI, 0);
}

void smp_ap_timer_start(void) {
    if (!lapic_base && !g_x2apic_mode) return;
    /* 分频 16 + BSP 用 PIT 校准出的 10ms 计数值，兼顾 QEMU 与真机。 */
    lapic_write(LAPIC_TIMER_DIV, 0x3);
    lapic_write(LAPIC_LVT_TIMER, IRQ_SMP_TIMER | LAPIC_TIMER_PERIODIC);
    lapic_write(LAPIC_TIMER_INIT, g_lapic_ticks_10ms);
}

/* 调度锁必须"关中断 + 加锁"一起做：
 *
 * 只加锁不关中断时，AP 拿到锁之后自己的 LAPIC 定时器中断会打进来，
 * 而中断处理里又会调 task_schedule() → 再次 smp_sched_lock() →
 * **同一个核自死锁**，锁永远不释放，另一个核只能一直自旋。
 * 实测表现就是 -smp 2 下 `[SPIN-STUCK] lock=... holder_cpu=1 me_cpu=0`
 * 刷屏、整机停摆。
 *
 * 用 per-CPU 深度计数支持嵌套，退出时只在最外层恢复中断状态。 */
static uint8_t sched_lock_if[MAX_CPUS];
static uint8_t sched_lock_depth[MAX_CPUS];

void smp_sched_lock(void) {
    int c = smp_cpu_index();
    if (c < 0 || c >= MAX_CPUS) c = 0;
    uint64_t flags;
    __asm__ volatile("pushfq; pop %0" : "=r"(flags));
    __asm__ volatile("cli" ::: "memory");
    if (sched_lock_depth[c]++ == 0) {
        sched_lock_if[c] = (flags & 0x200) ? 1 : 0;   /* IF 位 */
        spinlock_acquire(&sched_lock_per[c]);
    }
}

/**
 * @brief 本核当前是否持有调度锁
 *
 * 用于"进入 hlt 之前"的防御性检查：持锁 hlt 会让另一个核永久自旋，
 * 整机停摆（实测 -smp 2 下 AP 就停在 task_idle_entry 的 sti;hlt 上，
 * 手里还攥着 sched_lock）。
 */
int smp_sched_owned_by_me(void) {
    int c = smp_cpu_index();
    if (c < 0 || c >= MAX_CPUS) c = 0;
    return sched_lock_per[c].holder == (int32_t)lapic_get_id() + 1;
}

/** @brief 尝试锁住另一个核的调度锁（抢不到立即失败，绝不阻塞） */
int smp_sched_trylock_other(int cpu) {
    if (cpu < 0 || cpu >= MAX_CPUS) return 0;
    if (__sync_lock_test_and_set(&sched_lock_per[cpu].lock, 1)) return 0;
    __asm__ volatile("" ::: "memory");
    return 1;
}

/** @brief 释放另一个核的调度锁 */
void smp_sched_unlock_other(int cpu) {
    if (cpu < 0 || cpu >= MAX_CPUS) return;
    __asm__ volatile("" ::: "memory");
    sched_lock_per[cpu].lock = 0;
}

void smp_sched_unlock(void) {
    int c = smp_cpu_index();
    if (c < 0 || c >= MAX_CPUS) c = 0;
    lock_trace_push(c, 1, (uint64_t)(uintptr_t)__builtin_return_address(0));
    if (sched_lock_depth[c] > 0 && --sched_lock_depth[c] == 0) {
        spinlock_release(&sched_lock_per[c]);
        if (sched_lock_if[c])
            __asm__ volatile("sti" ::: "memory");
    }
}

/** @brief 锁住指定核的调度锁（不可在已持本核调度锁时对其他核调用） */
uint64_t smp_sched_lock_cpu(int cpu) {
    if (cpu < 0 || cpu >= MAX_CPUS) cpu = 0;
    if (cpu == smp_cpu_index()) {
        smp_sched_lock();
        return 0;
    }
    uint64_t flags;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
    spinlock_acquire(&sched_lock_per[cpu]);
    return flags;
}

void smp_sched_unlock_cpu(int cpu, uint64_t flags) {
    if (cpu < 0 || cpu >= MAX_CPUS) cpu = 0;
    if (cpu == smp_cpu_index()) {
        smp_sched_unlock();
        return;
    }
    spinlock_release(&sched_lock_per[cpu]);
    if (flags & 0x200)
        __asm__ volatile("sti" ::: "memory");
}

static volatile int aps_ready;

static void ap_idle(void) {
    while (1) {
        __asm__ volatile("cli; hlt");
    }
}

/* AP 早期调试通道：这时候 AP 上还没有锁、没有调度器、没有 console，
 * 只能直写 COM1。超时保护避免串口没初始化时死等。 */
static void ap_serial(const char *s) {
    if (g_com1_present < 0) {
        g_com1_present = (io_in8(0x3F8 + 5) != 0xFF) ? 1 : 0;
    }
    if (!g_com1_present) return;
    while (*s) {
        int guard = 100000;
        while (!(io_in8(0x3F8 + 5) & 0x20) && --guard) { }
        if (guard > 0) io_out8(0x3F8, (uint8_t)*s);
        else break;
        s++;
    }
}

static void smp_pit_wait_us(uint32_t us) {
    while (us > 0) {
        uint32_t chunk = us > 10000U ? 10000U : us;
        uint32_t ticks = (uint32_t)(((uint64_t)chunk * 1193182ULL + 500000ULL) / 1000000ULL);
        if (ticks < 1U) ticks = 1U;
        if (ticks > 0xFFFFU) ticks = 0xFFFFU;
        uint8_t gate = (uint8_t)((io_in8(0x61) & ~0x02U) | 0x01U);
        io_out8(0x61, gate);
        io_out8(0x43, 0xB0);
        io_out8(0x42, (uint8_t)(ticks & 0xFFU));
        io_out8(0x42, (uint8_t)((ticks >> 8) & 0xFFU));
        uint32_t guard = 20000000U;
        while (!(io_in8(0x61) & 0x20) && --guard) {
            __asm__ volatile("pause");
        }
        us -= chunk;
    }
}

static void ap_serial_uint(uint32_t v) {
    char buf[12];
    int i = 0;
    if (v == 0) { ap_serial("0"); return; }
    while (v && i < 11) { buf[i++] = (char)('0' + (v % 10)); v /= 10; }
    while (i-- > 0) {
        char c[2] = { buf[i], 0 };
        ap_serial(c);
    }
}

/* 每个核心专属的 ring0 栈——AP 之前从没有过自己的栈，TSS 也是全核心
 * 共用一份（见 gdt_idt.c 里 GDT_TSS_LOW(cpu) 的注释），这里配一份独立
 * 的，配合 gdt_idt_load_ap() 把它们真正接到各自的 TSS 描述符上。 */
#define AP_STACK_SIZE 16384
static uint8_t ap_kernel_stack[MAX_CPUS][AP_STACK_SIZE] __attribute__((aligned(16)));

_Static_assert(MAX_CPUS == GDT_MAX_CPUS,
               "smp.h MAX_CPUS must match cpu.h GDT_MAX_CPUS (TSS descriptor count)");

static void ap_entry(void) {
    if (g_x2apic_mode) {
        uint64_t base = rdmsr(0x1B);
        if (!(base & (1ULL << 11))) {
            base |= (1ULL << 11);
            wrmsr(0x1B, base);
        }
        if (!(base & (1ULL << 10))) {
            wrmsr(0x1B, base | (1ULL << 10));
        }
    }
    lapic_write(LAPIC_SPURIOUS, lapic_read(LAPIC_SPURIOUS) | LAPIC_ENABLE | 0xFF);
    lapic_write(LAPIC_TPR, 0);

    uint32_t my_id = lapic_get_id();
    int my_idx = -1;
    for (int i = 0; i < MAX_CPUS; i++) {
        if (cpu_data[i].apic_id == my_id) { my_idx = i; break; }
    }

    if (my_idx >= 0) {
        /* 跳板（smp_trampoline.asm）搭的是一份没有 TSS、也没配 IDT 的临时
         * GDT，只够把这个核心带进长模式——真出中断/异常在这上面直接三重
         * 故障。补上共享的正式 GDT/IDT，并把这个核心自己的 TSS 指向独立
         * 的栈，不再和 BSP 共用同一个 rsp0。 */
        uint64_t stack_top = (uint64_t)(uintptr_t)&ap_kernel_stack[my_idx][AP_STACK_SIZE];
        cpu_data[my_idx].stack = stack_top;
        gdt_idt_load_ap(my_idx, stack_top);
        fpu_enable();
        pat_init();
        ap_serial("[AP] online cpu=");
        ap_serial_uint((uint32_t)my_idx);
        ap_serial("\n");
        __sync_synchronize();
        cpu_data[my_idx].online = 1;
    }

    /* BSP 的 task_init() 在这之后才跑，调度器（每核就绪队列 + 各核空闲
     * 任务）还没建好，先在这里等。不能用 sti;hlt 等——8259 的 IRQ0 只
     * 送到 BSP，AP 一旦 hlt 就没有任何东西能叫醒它。pause 自旋的等待
     * 窗口只有开机阶段的几十毫秒。 */
    while (!aps_ready) __asm__ volatile("pause");

    smp_ap_timer_start();          /* 本核自己的时间片节拍 */
    task_ap_enter(my_idx);         /* 进入本核空闲任务，永不返回 */
    ap_idle();
}

void smp_ap_release(void) {
    __sync_synchronize();
    aps_ready = 1;
}

/* 崩溃路径专用：只写 COM1，不碰 console/帧缓冲（那些有多核共享状态，
 * 在故障现场调用会把真实错误信息吃掉）。任意核都能调，不取锁——
 * 宁可两行字交错，也不能在崩溃时死等一把锁。 */
void smp_panic_puts(const char *s) {
    while (*s) {
        int guard = 200000;
        while (!(io_in8(0x3F8 + 5) & 0x20) && --guard) { }
        if (guard > 0) io_out8(0x3F8, (uint8_t)*s);
        s++;
    }
}

void smp_panic_hex(uint64_t v) {
    char buf[19];
    buf[0] = '0'; buf[1] = 'x';
    for (int i = 0; i < 16; i++) {
        int d = (int)((v >> ((15 - i) * 4)) & 0xF);
        buf[2 + i] = (char)(d < 10 ? '0' + d : 'A' + d - 10);
    }
    buf[18] = 0;
    smp_panic_puts(buf);
}

extern void ap_trampoline_start(void);
extern void ap_trampoline_end(void);

static int start_ap(uint32_t apic_id, uint32_t cpu_idx) {
    uint8_t *tramp = (uint8_t *)(uintptr_t)TRAMPOLINE_ADDR;
    uint8_t *src = (uint8_t *)(uintptr_t)&ap_trampoline_start;
    uint8_t *end = (uint8_t *)(uintptr_t)&ap_trampoline_end;
    size_t size = (size_t)(end - src);
    /* 参数块从 TRAMPOLINE_ADDR+0xFE0 开始，代码绝对不能盖到那里去。
     * （之前只挡 4096，代码一长就会把参数块写掉。） */
    if (size > 0xFE0) return -1;

    for (size_t i = 0; i < size; i++) tramp[i] = src[i];

    /* 参数块布局（与 smp_trampoline.asm 严格对应，彼此不得重叠）：
     *   +0xFE0 u32 cpu_idx
     *   +0xFE8 u64 cr3
     *   +0xFF0 u64 栈顶
     *   +0xFF8 u64 入口
     * 旧布局里栈顶(+0xFEC)和入口(+0xFF0)重叠 4 字节，写入口会把栈顶
     * 高 32 位冲成入口地址的低 32 位，AP 一 call 就跳到野栈上三重故障
     * ——这正是之前"STARTUP IPI 之后整机复位"的根因。 */
    *(volatile uint32_t *)(uintptr_t)(TRAMPOLINE_ADDR + 0xFE0) = cpu_idx;
    *(volatile uint64_t *)(uintptr_t)(TRAMPOLINE_ADDR + 0xFE8) = read_cr3();
    *(volatile uint64_t *)(uintptr_t)(TRAMPOLINE_ADDR + 0xFF0) =
        (uint64_t)(uintptr_t)&ap_kernel_stack[cpu_idx][AP_STACK_SIZE];
    *(volatile uint64_t *)(uintptr_t)(TRAMPOLINE_ADDR + 0xFF8) = (uint64_t)(uintptr_t)ap_entry;

    lapic_write_icr(apic_id, LAPIC_DELIVERY_INIT | LAPIC_LEVEL_ASSERT | LAPIC_EDGE);
    smp_pit_wait_us(10000);
    lapic_write_icr(apic_id, LAPIC_DELIVERY_INIT | LAPIC_LEVEL_DEASSERT | LAPIC_EDGE);
    smp_pit_wait_us(200);

    uint8_t vector = (uint8_t)(TRAMPOLINE_ADDR >> 12);
    for (int i = 0; i < 2; i++) {
        lapic_write_icr(apic_id, LAPIC_DELIVERY_STARTUP | vector);
        for (int w = 0; w < 200; w++) {
            if (cpu_data[cpu_idx].online) return 0;
            smp_pit_wait_us(100);
        }
    }

    return -1;
}

void smp_init(void) {
    cpu_count = 0;
    memset(cpu_data, 0, sizeof(cpu_data));
    for (int i = 0; i < MAX_CPUS; i++) spinlock_init(&sched_lock_per[i]);

    const acpi_madt_info_t *madt = acpi_get_madt();

    if (madt && madt->lapic_addr) {
        lapic_base_phys = madt->lapic_addr;
    } else {
        lapic_base_phys = 0xFEE00000;
    }
    lapic_base = (volatile uint32_t *)(uintptr_t)lapic_base_phys;

    uint64_t apic_base_msr = rdmsr(0x1B);
    g_x2apic_mode = ((apic_base_msr & (1ULL << 10)) != 0) ? 1 : 0;

    cpu_data[0].apic_id = lapic_get_id();
    cpu_data[0].enabled = 1;
    cpu_data[0].online = 1;
    cpu_count = 1;

    lapic_write(LAPIC_SPURIOUS, lapic_read(LAPIC_SPURIOUS) | LAPIC_ENABLE | 0xFF);
    lapic_write(LAPIC_TPR, 0);
    lapic_write(LAPIC_LVT_LINT0, 0x0700U); /* Virtual Wire Mode ExtINT for 8259 PIC under UEFI */

    /* 用 PIT Ch2 实测校准 LAPIC 定时器 10ms 周期计数，避免真机频率失配 */
    lapic_write(LAPIC_TIMER_DIV, 0x3);
    lapic_write(LAPIC_LVT_TIMER, LAPIC_TIMER_MASK);
    lapic_write(LAPIC_TIMER_INIT, 0xFFFFFFFFU);
    smp_pit_wait_us(10000);
    uint32_t cur = lapic_read(LAPIC_TIMER_CUR);
    uint32_t elapsed = (cur <= 0xFFFFFFFFU) ? (0xFFFFFFFFU - cur) : 0U;
    lapic_write(LAPIC_TIMER_INIT, 0);
    if (elapsed < 5000U || elapsed > 20000000U) {
        elapsed = 625000U;
    }
    g_lapic_ticks_10ms = elapsed;

    if (!madt || madt->cpu_count <= 1) {
        return;
    }

    /* 紧凑索引拉起 AP：跳过 BSP 自身与 MADT 未启用的项，保证 cpu_data[0..cpu_count-1] 无空洞。 */
    int next_idx = 1;
    for (int m = 0; m < madt->cpu_count && next_idx < MAX_CPUS; m++) {
        uint32_t flags = madt->cpus[m].flags;
        uint32_t apic_id = madt->cpus[m].apic_id;
        if (!((flags & 1U) || (flags & 2U))) continue;
        if (apic_id == cpu_data[0].apic_id) continue;
        cpu_data[next_idx].apic_id = apic_id;
        cpu_data[next_idx].enabled = 1;
        if (start_ap(apic_id, (uint32_t)next_idx) != 0) {
            cpu_data[next_idx].enabled = 0;
            cpu_data[next_idx].apic_id = 0;
            ap_serial("[AP] bring-up failed cpu=");
            ap_serial_uint((uint32_t)next_idx);
            ap_serial("\n");
            continue;
        }
        next_idx++;
        cpu_count = next_idx;
    }
    ap_serial("[SMP] online cpus=");
    ap_serial_uint((uint32_t)cpu_count);
    ap_serial("\n");
}
