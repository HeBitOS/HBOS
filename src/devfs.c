/**
 * @file    devfs.c
 * @brief   /dev + /proc 伪文件系统实现
 *
 * 通过合成 VFS 节点和自定义操作接口，提供:
 *   /dev/null, /dev/zero, /dev/console
 *   /proc/uptime, /proc/meminfo, /proc/cpuinfo, /proc/<pid>/...
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "devfs.h"
#include "graphics/drm/drm.h"
#include "ac97.h"
#include "tty.h"
#include "core/task.h"
#include "core/pmm.h"
#include "core/vmm.h"
#include "sys/stat.h"
#include "smp.h"
#include "net.h"
#include "pci.h"
#include "smbios.h"
#include "module.h"
#include "fs.h"
#include "version.h"
#include "core/heap.h"
#include "string.h"
#include "unistd.h"
#include "errno.h"
#include "shell/shell.h"
#include "graphics/fbdev.h"
#include "graphics/graphics.h"
#include "graphics/drm/evdev.h"
#include "crypto/chacha20_poly1305.h"

#define DEVFS_MAX_NODES 1024

static vfs_node_t devfs_nodes[DEVFS_MAX_NODES];
static int devfs_node_count;

/** 用于 proc 动态内容的格式化缓冲区大小 */
#define PROC_BUF_SIZE 8192

/** 全局系统启动 TSC 计数器 */
static uint64_t boot_tsc;

/** 读取64位CPU的时间戳计数器
 * return: 返回时间戳，uint64_t格式
 * 可用于测量两个代码点之间经过了多少 CPU 时间戳计数
 */
static inline uint64_t rdtsc(void) {
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}


static void set_name(vfs_node_t *n, const char *s) {
    int i = 0;
    while (s[i] && i < VFS_MAX_NAME - 1) { n->name[i] = s[i]; i++; }
    n->name[i] = '\0';
}

static void set_short_name(char *out, const char *s) {
    uint32_t i = 0;
    while (s[i] && i < VFS_MAX_NAME - 1) {
        out[i] = s[i];
        i++;
    }
    out[i] = 0;
}

static void u32_to_name(uint32_t value, char *out) {
    char tmp[16];
    int n = 0;
    do {
        tmp[n++] = (char)('0' + (value % 10));
        value /= 10;
    } while (value && n < (int)sizeof(tmp));
    int pos = 0;
    while (n > 0 && pos < VFS_MAX_NAME - 1)
        out[pos++] = tmp[--n];
    out[pos] = 0;
}

static const char *basename_after(const char *path, const char *prefix) {
    uint32_t i = 0;
    while (prefix[i]) {
        if (path[i] != prefix[i]) return NULL;
        i++;
    }
    const char *name = path + i;
    if (!name[0] || strchr(name, '/')) return NULL;
    return name;
}

/** 更新 proc 动态文件内容到私有缓冲区 */
static void proc_append(char *buf, int *position, const char *text) {
    while (*text && *position < PROC_BUF_SIZE - 1)
        buf[(*position)++] = *text++;
}

static void proc_append_u64(char *buf, int *position, uint64_t value) {
    char temporary[32];
    int length = 0;
    do {
        temporary[length++] = (char)('0' + value % 10);
        value /= 10;
    } while (value && length < (int)sizeof(temporary));
    while (length && *position < PROC_BUF_SIZE - 1)
        buf[(*position)++] = temporary[--length];
}

static void proc_append_hex(char *buf, int *position, uint64_t value) {
    static const char digits[] = "0123456789abcdef";
    for (int shift = 60; shift >= 0 && *position < PROC_BUF_SIZE - 1;
         shift -= 4)
        buf[(*position)++] = digits[(value >> shift) & 15U];
}

static const task_t *proc_task_from_path(const char *path,
                                         const char **leaf) {
    if (!path || strncmp(path, "/proc/", 6) != 0) return NULL;
    const char *cursor = path + 6;
    uint32_t pid = 0;
    while (*cursor >= '0' && *cursor <= '9') {
        pid = pid * 10U + (uint32_t)(*cursor - '0');
        cursor++;
    }
    if (!pid || *cursor != '/') return NULL;
    if (leaf) *leaf = cursor + 1;
    const task_t *task = task_get_by_id(pid);
    if (!task || task->state == TASK_TERMINATED) return NULL;

    /* /proc/<pid>/task/<tid>[/<leaf>]
     *
     * Chromium 的 thread_helpers 靠 open("/proc/self/task") + 遍历来数线程，
     * 缺了这个目录它会直接 FATAL。语义上这是"线程组视图"：<pid> 是 tgid，
     * <tid> 是组内某个线程的 id。HBOS 里每个线程本来就是独立的 task_t，
     * 用 thread_group_id 判断归属即可。 */
    if (strncmp(cursor + 1, "task/", 5) == 0) {
        const char *thread_cursor = cursor + 6;
        uint32_t tid = 0;
        while (*thread_cursor >= '0' && *thread_cursor <= '9') {
            tid = tid * 10U + (uint32_t)(*thread_cursor - '0');
            thread_cursor++;
        }
        if (!tid) return NULL;
        if (*thread_cursor != '\0' && *thread_cursor != '/') return NULL;
        const task_t *thread = task_get_by_id(tid);
        if (!thread || thread->state == TASK_TERMINATED) return NULL;
        /* 只有同属一个线程组的 tid 才能通过这个路径访问。 */
        if (thread->thread_group_id != task->thread_group_id) return NULL;
        if (leaf) *leaf = (*thread_cursor == '/') ? thread_cursor + 1 : "";
        return thread;
    }
    return task;
}

/* 统计同线程组里的活任务数（= 该进程的线程数）。
 * /proc/<pid>/status 的 Threads 和 /proc/<pid>/stat 的第 20 个字段都用它。 */
static uint32_t proc_thread_count(const task_t *task) {
    uint32_t threads = 0;
    for (uint32_t index = 0;; index++) {
        const task_t *candidate = task_get_active(index);
        if (!candidate) break;
        if (candidate->thread_group_id == task->thread_group_id &&
            candidate->state != TASK_TERMINATED)
            threads++;
    }
    return threads;
}

static void proc_append_status(char *buf, int *position,
                               const task_t *task) {
    const char *state = task->state == TASK_BLOCKED ? "S (sleeping)" :
        (task->state == TASK_TERMINATED ? "Z (zombie)" : "R (running)");
    uint64_t virtual_kb = task->stack_size / 1024;
    if (task->mm) {
        for (const vm_area_t *area = task->mm->areas; area; area = area->next)
            virtual_kb += (area->end - area->start) / 1024;
        if (task->mm->user_brk > task->mm->user_heap_start)
            virtual_kb += (task->mm->user_brk - task->mm->user_heap_start) /
                          1024;
    }
    uint32_t threads = proc_thread_count(task);
    proc_append(buf, position, "Name:\t");
    proc_append(buf, position, task->name);
    proc_append(buf, position, "\nState:\t");
    proc_append(buf, position, state);
    proc_append(buf, position, "\nTgid:\t");
    proc_append_u64(buf, position, task->thread_group_id);
    proc_append(buf, position, "\nPid:\t");
    proc_append_u64(buf, position, task->id);
    proc_append(buf, position, "\nPPid:\t");
    proc_append_u64(buf, position, task->parent_id);
    proc_append(buf, position, "\nUid:\t");
    proc_append_u64(buf, position, task->uid);
    proc_append(buf, position, "\t");
    proc_append_u64(buf, position, task->euid);
    proc_append(buf, position, "\t0\t0\nGid:\t");
    proc_append_u64(buf, position, task->gid);
    proc_append(buf, position, "\t");
    proc_append_u64(buf, position, task->egid);
    proc_append(buf, position, "\t0\t0\n");
    proc_append(buf, position, "FDSize:\t128\nThreads:\t");
    proc_append_u64(buf, position, threads);
    proc_append(buf, position, "\nVmSize:\t");
    proc_append_u64(buf, position, virtual_kb);
    proc_append(buf, position, " kB\nVmRSS:\t");
    proc_append_u64(buf, position, virtual_kb);
    proc_append(buf, position,
                " kB\nSigQ:\t0/64\nSigPnd:\t0000000000000000\n"
                "SigBlk:\t0000000000000000\nSeccomp:\t0\n");
}

static void proc_append_map_line(char *buf, int *position, uint64_t start,
                                 uint64_t end, uint64_t page_flags,
                                 uint64_t offset, const char *label) {
    proc_append_hex(buf, position, start);
    proc_append(buf, position, "-");
    proc_append_hex(buf, position, end);
    proc_append(buf, position, (page_flags & VMM_U) ? " r" : " -");
    proc_append(buf, position, (page_flags & VMM_W) ? "w" : "-");
    proc_append(buf, position, (page_flags & VMM_NX) ? "-" : "x");
    proc_append(buf, position, "p ");
    proc_append_hex(buf, position, offset);
    proc_append(buf, position, " 00:00 0");
    if (label && label[0]) {
        proc_append(buf, position, " ");
        proc_append(buf, position, label);
    }
    proc_append(buf, position, "\n");
}

static void proc_append_maps(char *buf, int *position, const task_t *task) {
    if (task->mm) {
        for (const vm_area_t *area = task->mm->areas; area; area = area->next) {
            const char *label = area->backing_type == VM_BACKING_MEMFD ?
                "/memfd:hbos" : (area->backing_type == VM_BACKING_ANONYMOUS ?
                                  "" : "[file]");
            proc_append_map_line(buf, position, area->start, area->end,
                                 vmm_get_page_flags(area->start),
                                 area->backing_offset, label);
        }
        uint64_t heap_end = task->mm->user_brk;
        if (heap_end > task->mm->user_heap_start)
            proc_append_map_line(buf, position, task->mm->user_heap_start,
                                 heap_end, VMM_U | VMM_W | VMM_NX, 0,
                                 "[heap]");
    }
}

static void devfs_cpuid(uint32_t leaf, uint32_t subleaf,
                        uint32_t *eax, uint32_t *ebx,
                        uint32_t *ecx, uint32_t *edx) {
    __asm__ volatile("cpuid"
                     : "=a"(*eax), "=b"(*ebx), "=c"(*ecx), "=d"(*edx)
                     : "a"(leaf), "c"(subleaf));
}

static uint64_t devfs_cpu_hz(void) {
    extern uint64_t linux_get_tsc_hz(void);
    uint64_t hz = linux_get_tsc_hz();
    return hz ? hz : 2000000000ULL;
}

static void proc_append_cpuinfo(char *buf, int *pos) {
    uint32_t max_basic = 0, ebx = 0, ecx = 0, edx = 0;
    devfs_cpuid(0, 0, &max_basic, &ebx, &ecx, &edx);

    char vendor[13];
    memcpy(vendor + 0, &ebx, 4);
    memcpy(vendor + 4, &edx, 4);
    memcpy(vendor + 8, &ecx, 4);
    vendor[12] = '\0';

    uint32_t eax1 = 0, ebx1 = 0, ecx1 = 0, edx1 = 0;
    if (max_basic >= 1U)
        devfs_cpuid(1, 0, &eax1, &ebx1, &ecx1, &edx1);
    uint32_t base_fam = (eax1 >> 8) & 0xFU;
    uint32_t ext_fam = (eax1 >> 20) & 0xFFU;
    uint32_t base_mod = (eax1 >> 4) & 0xFU;
    uint32_t ext_mod = (eax1 >> 16) & 0xFU;
    uint32_t family = (base_fam == 0xFU) ? (base_fam + ext_fam) : base_fam;
    uint32_t model = (base_fam == 6U || base_fam == 0xFU)
                   ? ((ext_mod << 4) | base_mod) : base_mod;
    uint32_t stepping = eax1 & 0xFU;

    uint32_t max_ext = 0;
    devfs_cpuid(0x80000000U, 0, &max_ext, &ebx, &ecx, &edx);
    char brand[49];
    memset(brand, 0, sizeof(brand));
    if (max_ext >= 0x80000004U) {
        for (uint32_t l = 0; l < 3; l++) {
            uint32_t r[4];
            devfs_cpuid(0x80000002U + l, 0, &r[0], &r[1], &r[2], &r[3]);
            memcpy(brand + l * 16U, r, 16);
        }
    }
    const char *model_name = brand;
    while (*model_name == ' ') model_name++;
    if (!model_name[0]) model_name = "HBOS x86_64 Processor";

    uint32_t l2_kb = 4096U;
    if (max_ext >= 0x80000006U) {
        uint32_t a6, b6, c6, d6;
        devfs_cpuid(0x80000006U, 0, &a6, &b6, &c6, &d6);
        if ((c6 >> 16) > 0) l2_kb = c6 >> 16;
    }

    uint32_t edx_ext = 0;
    if (max_ext >= 0x80000001U) {
        uint32_t ae, be, ce;
        devfs_cpuid(0x80000001U, 0, &ae, &be, &ce, &edx_ext);
    }
    uint32_t ebx7 = 0, ecx7 = 0;
    if (max_basic >= 7U) {
        uint32_t a7, d7;
        devfs_cpuid(7, 0, &a7, &ebx7, &ecx7, &d7);
    }

    char flags[320];
    int fp = 0;
    memset(flags, 0, sizeof(flags));
    static const struct { uint32_t bit; const char *name; } edx1_bits[] = {
        {0, "fpu"}, {4, "tsc"}, {5, "msr"}, {6, "pae"}, {8, "cx8"},
        {9, "apic"}, {11, "sep"}, {15, "cmov"}, {16, "pat"}, {19, "clflush"},
        {23, "mmx"}, {24, "fxsr"}, {25, "sse"}, {26, "sse2"}
    };
    static const struct { uint32_t bit; const char *name; } ecx1_bits[] = {
        {0, "pni"}, {1, "pclmulqdq"}, {9, "ssse3"}, {12, "fma"}, {19, "sse4_1"},
        {20, "sse4_2"}, {21, "x2apic"}, {23, "popcnt"}, {25, "aes"},
        {26, "xsave"}, {28, "avx"}, {29, "f16c"}, {30, "rdrand"}
    };
    for (size_t i = 0; i < sizeof(edx1_bits) / sizeof(edx1_bits[0]); i++) {
        if (edx1 & (1U << edx1_bits[i].bit)) {
            if (fp && fp + 1 < (int)sizeof(flags)) flags[fp++] = ' ';
            for (const char *s = edx1_bits[i].name; *s && fp + 1 < (int)sizeof(flags); s++)
                flags[fp++] = *s;
        }
    }
    for (size_t i = 0; i < sizeof(ecx1_bits) / sizeof(ecx1_bits[0]); i++) {
        if (ecx1 & (1U << ecx1_bits[i].bit)) {
            if (fp && fp + 1 < (int)sizeof(flags)) flags[fp++] = ' ';
            for (const char *s = ecx1_bits[i].name; *s && fp + 1 < (int)sizeof(flags); s++)
                flags[fp++] = *s;
        }
    }
    if (edx_ext & (1U << 29)) {
        static const char lm_extra[] = " syscall nx lm";
        for (const char *s = lm_extra; *s && fp + 1 < (int)sizeof(flags); s++)
            flags[fp++] = *s;
    }
    if (ebx7 & (1U << 5)) {
        static const char avx2_s[] = " avx2";
        for (const char *s = avx2_s; *s && fp + 1 < (int)sizeof(flags); s++)
            flags[fp++] = *s;
    }
    if (ebx7 & (1U << 16)) {
        static const char avx512_s[] = " avx512f";
        for (const char *s = avx512_s; *s && fp + 1 < (int)sizeof(flags); s++)
            flags[fp++] = *s;
    }
    if (ecx7 & (1U << 11)) {
        static const char vnni_s[] = " avx512_vnni";
        for (const char *s = vnni_s; *s && fp + 1 < (int)sizeof(flags); s++)
            flags[fp++] = *s;
    }

    uint64_t hz = devfs_cpu_hz();
    uint64_t mhz_int = hz / 1000000ULL;
    uint64_t mhz_frac = (hz % 1000000ULL) / 1000ULL;
    uint64_t bogo = mhz_int * 2ULL;

    int ncpu = smp_cpu_count();
    if (ncpu < 1) ncpu = 1;
    if (ncpu > MAX_CPUS) ncpu = MAX_CPUS;

    for (int cpu = 0; cpu < ncpu && *pos + 400 < PROC_BUF_SIZE; cpu++) {
        if (cpu > 0) proc_append(buf, pos, "\n");
        proc_append(buf, pos, "processor\t: ");
        proc_append_u64(buf, pos, (uint64_t)cpu);
        proc_append(buf, pos, "\nvendor_id\t: ");
        proc_append(buf, pos, vendor[0] ? vendor : "GenuineIntel");
        proc_append(buf, pos, "\ncpu family\t: ");
        proc_append_u64(buf, pos, family);
        proc_append(buf, pos, "\nmodel\t\t: ");
        proc_append_u64(buf, pos, model);
        proc_append(buf, pos, "\nmodel name\t: ");
        proc_append(buf, pos, model_name);
        proc_append(buf, pos, "\nstepping\t: ");
        proc_append_u64(buf, pos, stepping);
        proc_append(buf, pos, "\ncpu MHz\t\t: ");
        proc_append_u64(buf, pos, mhz_int);
        proc_append(buf, pos, ".");
        if (mhz_frac < 100) proc_append(buf, pos, "0");
        if (mhz_frac < 10) proc_append(buf, pos, "0");
        proc_append_u64(buf, pos, mhz_frac);
        proc_append(buf, pos, "\ncache size\t: ");
        proc_append_u64(buf, pos, l2_kb);
        proc_append(buf, pos, " KB\nphysical id\t: 0\nsiblings\t: ");
        proc_append_u64(buf, pos, (uint64_t)ncpu);
        proc_append(buf, pos, "\ncore id\t\t: ");
        proc_append_u64(buf, pos, (uint64_t)cpu);
        proc_append(buf, pos, "\ncpu cores\t: ");
        proc_append_u64(buf, pos, (uint64_t)ncpu);
        proc_append(buf, pos, "\nflags\t\t: ");
        proc_append(buf, pos, flags);
        proc_append(buf, pos, "\nbogomips\t: ");
        proc_append_u64(buf, pos, bogo);
        proc_append(buf, pos, ".00\n");
    }
}

static void proc_update(vfs_node_t *node) {
    char *buf = (char *)node->private_data;
    if (!buf) return;
    memset(buf, 0, PROC_BUF_SIZE);

    if (strcmp(node->name, "/proc/uptime") == 0) {
        uint64_t ticks = pit_get_ticks();
        uint32_t frequency = pit_get_frequency_hz();
        uint64_t sec = frequency ? ticks / frequency : 0;
        uint64_t centisec = frequency ?
            ((ticks % frequency) * 100ULL / frequency) : 0;
        int pos = 0;
        proc_append_u64(buf, &pos, sec);
        proc_append(buf, &pos, ".");
        if (centisec < 10) proc_append(buf, &pos, "0");
        proc_append_u64(buf, &pos, centisec);
        proc_append(buf, &pos, " 0.00\n");
        node->size = (uint32_t)pos;

    } else if (strcmp(node->name, "/proc/meminfo") == 0) {
        int pos = 0;
        uint64_t total_kb = pmm_get_total_mem() / 1024ULL;
        uint64_t free_kb = pmm_get_free_mem() / 1024ULL;
        proc_append(buf, &pos, "MemTotal:       ");
        proc_append_u64(buf, &pos, total_kb);
        proc_append(buf, &pos, " kB\nMemFree:        ");
        proc_append_u64(buf, &pos, free_kb);
        proc_append(buf, &pos, " kB\nMemAvailable:   ");
        proc_append_u64(buf, &pos, free_kb);
        proc_append(buf, &pos,
                    " kB\nBuffers:        0 kB\nCached:         0 kB\n"
                    "Shmem:          0 kB\nSReclaimable:   0 kB\n"
                    "SwapTotal:      0 kB\nSwapFree:       0 kB\n");
        node->size = (uint32_t)pos;

    } else if (strcmp(node->name, "/proc/cpuinfo") == 0) {
        int pos = 0;
        proc_append_cpuinfo(buf, &pos);
        node->size = (uint32_t)pos;

    } else if (strcmp(node->name, "/proc/version") == 0) {
        int pos = 0;
        proc_append(buf, &pos, "HBOS version ");
        proc_append(buf, &pos, HBOS_VERSION_REL);
        proc_append(buf, &pos, " (gcc x86_64) #1 SMP ");
        proc_append(buf, &pos, HBOS_VERSION);
        proc_append(buf, &pos, "\n");
        node->size = (uint32_t)pos;

    } else if (strcmp(node->name, "/proc/loadavg") == 0) {
        int pos = 0;
        uint32_t total = 0, running = 0;
        for (uint32_t i = 0;; i++) {
            const task_t *t = task_get_active(i);
            if (!t) break;
            total++;
            if (t->state == TASK_RUNNING || t->state == TASK_READY) running++;
        }
        proc_append(buf, &pos, "0.08 0.05 0.02 ");
        proc_append_u64(buf, &pos, running ? running : 1);
        proc_append(buf, &pos, "/");
        proc_append_u64(buf, &pos, total ? total : 1);
        proc_append(buf, &pos, " ");
        proc_append_u64(buf, &pos, task_get_process_id());
        proc_append(buf, &pos, "\n");
        node->size = (uint32_t)pos;

    } else if (strcmp(node->name, "/proc/stat") == 0) {
        int pos = 0;
        uint64_t ticks = pit_get_ticks();
        int ncpu = smp_cpu_count();
        if (ncpu < 1) ncpu = 1;
        proc_append(buf, &pos, "cpu  ");
        proc_append_u64(buf, &pos, ticks / 4);
        proc_append(buf, &pos, " 0 ");
        proc_append_u64(buf, &pos, ticks / 8);
        proc_append(buf, &pos, " ");
        proc_append_u64(buf, &pos, ticks);
        proc_append(buf, &pos, " 0 0 0 0 0 0\n");
        for (int cpu = 0; cpu < ncpu; cpu++) {
            proc_append(buf, &pos, "cpu");
            proc_append_u64(buf, &pos, (uint64_t)cpu);
            proc_append(buf, &pos, " ");
            proc_append_u64(buf, &pos, ticks / 4);
            proc_append(buf, &pos, " 0 1 100 0 0 0 0 0 0\n");
        }
        proc_append(buf, &pos, "intr 0\nctxt ");
        proc_append_u64(buf, &pos, ticks);
        proc_append(buf, &pos, "\nbtime 1796380000\nprocesses 64\nprocs_running 1\n");
        node->size = (uint32_t)pos;

    } else if (strcmp(node->name, "/proc/mounts") == 0) {
        int pos = 0;
        const char *be = fs_backend_name();
        if (!be || !be[0]) be = "ramfs";
        proc_append(buf, &pos, fs_is_disk() ? "/dev/sda1 / " : "ramfs / ");
        proc_append(buf, &pos, be);
        proc_append(buf, &pos,
                    " rw,relatime 0 0\n"
                    "proc /proc proc rw 0 0\n"
                    "sysfs /sys sysfs rw 0 0\n"
                    "devfs /dev devfs rw 0 0\n"
                    "tmpfs /dev/shm tmpfs rw 0 0\n"
                    "tmpfs /tmp tmpfs rw 0 0\n");
        node->size = (uint32_t)pos;

    } else if (strcmp(node->name, "/proc/filesystems") == 0) {
        int pos = 0;
        proc_append(buf, &pos,
                    "\text4\n\text2\n\txfs\n\tfat32\n\texfat\n\thbfs\n"
                    "nodev\tramfs\nnodev\ttmpfs\nnodev\tproc\nnodev\tsysfs\n");
        node->size = (uint32_t)pos;

    } else if (strcmp(node->name, "/proc/modules") == 0) {
        size_t len = hkernel_format_proc_modules(buf, PROC_BUF_SIZE);
        node->size = (uint32_t)len;

    } else if (strcmp(node->name,
                      "/proc/sys/fs/inotify/max_user_watches") == 0) {
        int pos = 0;
        const char *h = "8192\n";
        while (*h) buf[pos++] = *h++;
        node->size = (uint32_t)pos;
    } else {
        const char *leaf = NULL;
        const task_t *task = proc_task_from_path(node->name, &leaf);
        if (!task || !leaf) {
            node->size = 0;
            return;
        }
        int pos = 0;
        if (strcmp(leaf, "cmdline") == 0) {
            proc_append(buf, &pos, task->name);
            if (pos < PROC_BUF_SIZE) buf[pos++] = '\0';
        } else if (strcmp(leaf, "status") == 0) {
            proc_append_status(buf, &pos, task);
        } else if (strcmp(leaf, "maps") == 0) {
            proc_append_maps(buf, &pos, task);
        } else if (strcmp(leaf, "comm") == 0) {
            proc_append(buf, &pos, task->name);
            proc_append(buf, &pos, "\n");
        } else if (strcmp(leaf, "stat") == 0) {
            /* /proc/<pid>/stat 的 52 个字段。这里按位给出真实值，不认识的
             * 一律 0 —— 解析器都按位置取，字段数必须够。 */
            proc_append_u64(buf, &pos, task->id);
            proc_append(buf, &pos, " (");
            proc_append(buf, &pos, task->name);
            proc_append(buf, &pos, ") ");
            proc_append(buf, &pos,
                        task->state == TASK_RUNNING ? "R" :
                        task->state == TASK_BLOCKED ? "S" :
                        task->state == TASK_READY ? "R" : "Z");
            proc_append(buf, &pos, " ");
            proc_append_u64(buf, &pos, task->parent_id);      /* ppid */
            proc_append(buf, &pos, " ");
            proc_append_u64(buf, &pos, task->pgid);           /* pgrp */
            proc_append(buf, &pos, " ");
            proc_append_u64(buf, &pos, task->sid);            /* session */
            proc_append(buf, &pos, " 0 0 0 0 0 0 0 0 0 0 0 0 0 0 20 0 ");
            proc_append_u64(buf, &pos, proc_thread_count(task));
            proc_append(buf, &pos, " 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n");
        }
        node->size = (uint32_t)pos;
    }
}

static int devfs_null_read(vfs_node_t *node, uint32_t offset, void *b, uint32_t count) {
    (void)node; (void)offset; (void)b; (void)count;
    return 0;
}

static int devfs_pcm_write(vfs_node_t *node, uint32_t offset,
                            const void *data, uint32_t count) {
    (void)node;
    (void)offset;
    int written = ac97_stream_write(data, count);
    return written < 0 ? -EIO : written;
}

static const vfs_ops_t devfs_pcm_ops = { .write = devfs_pcm_write };

static int devfs_null_write(vfs_node_t *node, uint32_t offset, const void *b, uint32_t count) {
    (void)node; (void)offset; (void)b;
    return (int)count;
}

static int devfs_zero_read(vfs_node_t *node, uint32_t offset, void *b, uint32_t count) {
    (void)node; (void)offset;
    memset(b, 0, count);
    return (int)count;
}

static int devfs_console_read(vfs_node_t *node, uint32_t offset, void *b, uint32_t count) {
    (void)node; (void)offset;
    extern void console_putchar(char c);
    extern void console_puts(const char *s);
    char *buf = (char *)b;
    int i = 0;
    while (i < (int)count) {
        int key = kb_get_key();
        if (key < 0 || key > 0xff) continue;
        if (key == '\r') key = '\n';
        if (key == '\b' || key == 0x7F) {
            if (i > 0) {
                i--;
                console_puts("\b \b");
            }
            continue;
        }
        buf[i++] = (char)key;
        console_putchar((char)key);
        if (key == '\n') break;
    }
    return i;
}

static int devfs_console_write(vfs_node_t *node, uint32_t offset, const void *b, uint32_t count) {
    (void)node; (void)offset;
    console_write((const char *)b, (uint64_t)count);
    return (int)count;
}

static int devfs_console_ioctl(vfs_node_t *node, uint32_t cmd, void *arg) {
    (void)node;
    if (cmd == 0x5413U /* TIOCGWINSZ */) {
        if (!arg) return -14;
        extern void console_get_size(uint64_t *cols, uint64_t *rows);
        uint64_t cols = 80, rows = 25;
        console_get_size(&cols, &rows);
        uint16_t *ws = (uint16_t *)arg;
        ws[0] = (uint16_t)(rows ? rows : 25);
        ws[1] = (uint16_t)(cols ? cols : 80);
        ws[2] = 0;
        ws[3] = 0;
        return 0;
    }
    extern int tty_ioctl(int n, uint32_t cmd, void *arg);
    return tty_ioctl(0, cmd, arg);
}

static int devfs_proc_read(vfs_node_t *node, uint32_t offset, void *b, uint32_t count) {
    if (!node || !b) return -1;
    proc_update(node);
    char *buf = (char *)node->private_data;
    if (!buf) return -1;
    uint32_t sz = node->size;
    if (offset >= sz) return 0;
    uint32_t avail = sz - offset;
    if (count > avail) count = avail;
    memcpy(b, buf + offset, count);
    return (int)count;
}

static int devfs_proc_write(vfs_node_t *node, uint32_t offset, const void *b, uint32_t count) {
    (void)node; (void)offset; (void)b; (void)count;
    return -1;
}

static const vfs_ops_t devfs_null_ops = {
    .read = devfs_null_read,
    .write = devfs_null_write,
};

static const vfs_ops_t devfs_zero_ops = {
    .read = devfs_zero_read,
    .write = devfs_null_write,
};

static const vfs_ops_t devfs_console_ops = {
    .read = devfs_console_read,
    .write = devfs_console_write,
    .ioctl = devfs_console_ioctl,
};

int devfs_is_console_node(const vfs_node_t *node) {
    return node && node->ops == &devfs_console_ops;
}

static const vfs_ops_t devfs_proc_ops = {
    .read = devfs_proc_read,
    .write = devfs_proc_write,
};

static int sysfs_format_cpu_list(char out[32]) {
    int count = smp_cpu_count();
    if (count < 1) count = 1;
    int position = 0;
    out[position++] = '0';
    if (count > 1) {
        out[position++] = '-';
        char digits[16];
        int length = 0;
        uint32_t last = (uint32_t)(count - 1);
        do {
            digits[length++] = (char)('0' + last % 10);
            last /= 10;
        } while (last);
        while (length) out[position++] = digits[--length];
    }
    out[position++] = '\n';
    out[position] = '\0';
    return position;
}

static int sysfs_format_mac(char out[32], const uint8_t mac[6]) {
    static const char hex[] = "0123456789abcdef";
    int position = 0;
    for (int i = 0; i < 6; i++) {
        if (i) out[position++] = ':';
        out[position++] = hex[mac[i] >> 4];
        out[position++] = hex[mac[i] & 15];
    }
    out[position++] = '\n';
    out[position] = '\0';
    return position;
}

typedef struct {
    const char *leaf;
    size_t offset;
} dmi_attr_map_t;

#define DEVFS_MAX_PCI_CACHE 64
static pci_device_t g_pci_devs[DEVFS_MAX_PCI_CACHE];
static int g_pci_count = 0;
static int g_pci_scanned = 0;

static void devfs_pci_enum_cb(const pci_device_t *dev, void *ctx) {
    (void)ctx;
    if (dev && g_pci_count < DEVFS_MAX_PCI_CACHE)
        g_pci_devs[g_pci_count++] = *dev;
}

static void devfs_ensure_pci_scanned(void) {
    if (g_pci_scanned) return;
    g_pci_scanned = 1;
    pci_enumerate_all(devfs_pci_enum_cb, NULL);
}

static void devfs_put_hex2(char *out, uint8_t v) {
    static const char hex[] = "0123456789abcdef";
    out[0] = hex[(v >> 4) & 0xFU];
    out[1] = hex[v & 0xFU];
}

static int devfs_parse_hex_byte(const char *s, uint8_t *out) {
    uint8_t v = 0;
    for (int i = 0; i < 2; i++) {
        char c = s[i];
        uint8_t d;
        if (c >= '0' && c <= '9') d = (uint8_t)(c - '0');
        else if (c >= 'a' && c <= 'f') d = (uint8_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') d = (uint8_t)(c - 'A' + 10);
        else return -1;
        v = (uint8_t)((v << 4) | d);
    }
    *out = v;
    return 0;
}

static void devfs_format_pci_bdf(const pci_device_t *d, char out[16]) {
    memcpy(out, "0000:", 5);
    devfs_put_hex2(out + 5, d->bus);
    out[7] = ':';
    devfs_put_hex2(out + 8, d->slot);
    out[10] = '.';
    out[11] = (char)('0' + (d->func & 7U));
    out[12] = '\0';
}

static int devfs_parse_pci_bdf(const char *s, uint8_t *bus, uint8_t *slot,
                               uint8_t *func, const char **rest) {
    if (!s || strncmp(s, "0000:", 5) != 0) return -1;
    if (devfs_parse_hex_byte(s + 5, bus) != 0) return -1;
    if (s[7] != ':') return -1;
    if (devfs_parse_hex_byte(s + 8, slot) != 0) return -1;
    if (s[10] != '.' || s[11] < '0' || s[11] > '7') return -1;
    *func = (uint8_t)(s[11] - '0');
    if (rest) *rest = s + 12;
    return 0;
}

static const pci_device_t *devfs_find_pci_bdf(uint8_t bus, uint8_t slot,
                                              uint8_t func) {
    devfs_ensure_pci_scanned();
    for (int i = 0; i < g_pci_count; i++) {
        if (g_pci_devs[i].bus == bus &&
            g_pci_devs[i].slot == slot &&
            g_pci_devs[i].func == func)
            return &g_pci_devs[i];
    }
    return NULL;
}

static const pci_device_t *devfs_find_pci_gpu(void) {
    devfs_ensure_pci_scanned();
    for (int i = 0; i < g_pci_count; i++) {
        if (g_pci_devs[i].class_code == 0x03)
            return &g_pci_devs[i];
    }
    return NULL;
}

static int devfs_str_line(char *out, const char *s) {
    int n = 0;
    if (s) {
        while (s[n] && n < 120) {
            out[n] = s[n];
            n++;
        }
    }
    out[n++] = '\n';
    out[n] = '\0';
    return n;
}

static int devfs_u64_line(char *out, uint64_t val) {
    char tmp[24];
    int len = 0;
    do {
        tmp[len++] = (char)('0' + (val % 10ULL));
        val /= 10ULL;
    } while (val && len < (int)sizeof(tmp));
    int n = 0;
    while (len > 0) out[n++] = tmp[--len];
    out[n++] = '\n';
    out[n] = '\0';
    return n;
}

static int devfs_hex_line(char *out, uint32_t val, int digits) {
    static const char hex[] = "0123456789abcdef";
    out[0] = '0';
    out[1] = 'x';
    for (int i = 0; i < digits; i++)
        out[2 + i] = hex[(val >> ((digits - 1 - i) * 4)) & 0xFU];
    out[2 + digits] = '\n';
    out[3 + digits] = '\0';
    return 3 + digits;
}

static int devfs_parse_u32_prefix(const char *s, uint32_t *val,
                                  const char **rest) {
    if (!s || *s < '0' || *s > '9') return -1;
    uint32_t v = 0;
    while (*s >= '0' && *s <= '9') {
        v = v * 10U + (uint32_t)(*s - '0');
        s++;
    }
    *val = v;
    if (rest) *rest = s;
    return 0;
}

static int devfs_format_pci_attr(const pci_device_t *d, const char *attr,
                                 char *out, uint32_t *out_sz) {
    if (!d || !attr) return -1;
    if (strcmp(attr, "vendor") == 0) {
        *out_sz = (uint32_t)devfs_hex_line(out, d->vendor_id, 4);
        return 0;
    }
    if (strcmp(attr, "device") == 0) {
        *out_sz = (uint32_t)devfs_hex_line(out, d->device_id, 4);
        return 0;
    }
    if (strcmp(attr, "class") == 0) {
        uint32_t cls = ((uint32_t)d->class_code << 16) |
                       ((uint32_t)d->subclass << 8) | (uint32_t)d->prog_if;
        *out_sz = (uint32_t)devfs_hex_line(out, cls, 6);
        return 0;
    }
    if (strcmp(attr, "revision") == 0) {
        uint8_t rev = pci_read8(d->bus, d->slot, d->func, 0x08);
        *out_sz = (uint32_t)devfs_hex_line(out, rev, 2);
        return 0;
    }
    if (strcmp(attr, "subsystem_vendor") == 0) {
        uint16_t sv = pci_read16(d->bus, d->slot, d->func, 0x2c);
        *out_sz = (uint32_t)devfs_hex_line(out, sv, 4);
        return 0;
    }
    if (strcmp(attr, "subsystem_device") == 0) {
        uint16_t sd = pci_read16(d->bus, d->slot, d->func, 0x2e);
        *out_sz = (uint32_t)devfs_hex_line(out, sd, 4);
        return 0;
    }
    if (strcmp(attr, "uevent") == 0) {
        char bdf[16];
        devfs_format_pci_bdf(d, bdf);
        uint16_t sv = pci_read16(d->bus, d->slot, d->func, 0x2c);
        uint16_t sd = pci_read16(d->bus, d->slot, d->func, 0x2e);
        static const char hex[] = "0123456789ABCDEF";
        int pos = 0;
        const char *k1 = "PCI_CLASS=";
        while (*k1) out[pos++] = *k1++;
        uint32_t cls = ((uint32_t)d->class_code << 16) |
                       ((uint32_t)d->subclass << 8) | (uint32_t)d->prog_if;
        for (int i = 5; i >= 0; i--) out[pos++] = hex[(cls >> (i * 4)) & 0xFU];
        out[pos++] = '\n';
        const char *k2 = "PCI_ID=";
        while (*k2) out[pos++] = *k2++;
        for (int i = 3; i >= 0; i--) out[pos++] = hex[(d->vendor_id >> (i * 4)) & 0xFU];
        out[pos++] = ':';
        for (int i = 3; i >= 0; i--) out[pos++] = hex[(d->device_id >> (i * 4)) & 0xFU];
        out[pos++] = '\n';
        const char *k3 = "PCI_SUBSYS_ID=";
        while (*k3) out[pos++] = *k3++;
        for (int i = 3; i >= 0; i--) out[pos++] = hex[(sv >> (i * 4)) & 0xFU];
        out[pos++] = ':';
        for (int i = 3; i >= 0; i--) out[pos++] = hex[(sd >> (i * 4)) & 0xFU];
        out[pos++] = '\n';
        const char *k4 = "PCI_SLOT_NAME=";
        while (*k4) out[pos++] = *k4++;
        for (int i = 0; bdf[i]; i++) out[pos++] = bdf[i];
        out[pos++] = '\n';
        out[pos] = '\0';
        *out_sz = (uint32_t)pos;
        return 0;
    }
    if (strcmp(attr, "config") == 0) {
        for (int i = 0; i < 32; i++) {
            uint16_t w = pci_read16(d->bus, d->slot, d->func, (uint8_t)(i * 2));
            out[i * 2] = (char)(w & 0xffU);
            out[i * 2 + 1] = (char)((w >> 8) & 0xffU);
        }
        *out_sz = 64;
        return 0;
    }
    return -1;
}

static int devfs_sysfs_read(vfs_node_t *node, uint32_t offset,
                            void *buffer, uint32_t count) {
    if (!node || (!buffer && count)) return -1;
    char dynamic[192];
    const char *text = (const char *)node->private_data;
    uint32_t size = node->size;
    if (strcmp(node->name, "/sys/devices/system/cpu/online") == 0 ||
        strcmp(node->name, "/sys/devices/system/cpu/present") == 0 ||
        strcmp(node->name, "/sys/devices/system/cpu/possible") == 0) {
        size = (uint32_t)sysfs_format_cpu_list(dynamic);
        text = dynamic;
    } else if (strncmp(node->name, "/sys/devices/system/cpu/cpu", 27) == 0) {
        uint32_t cpu_id = 0;
        const char *sub = NULL;
        int ncpus = smp_cpu_count();
        if (ncpus < 1) ncpus = 1;
        if (devfs_parse_u32_prefix(node->name + 27, &cpu_id, &sub) == 0 &&
            cpu_id < (uint32_t)ncpus && sub && sub[0] == '/') {
            sub++;
            if (strcmp(sub, "online") == 0) {
                text = "1\n";
                size = 2;
            } else if (strcmp(sub, "topology/core_id") == 0 ||
                       strcmp(sub, "topology/thread_siblings_list") == 0) {
                size = (uint32_t)devfs_u64_line(dynamic, cpu_id);
                text = dynamic;
            } else if (strcmp(sub, "topology/physical_package_id") == 0) {
                text = "0\n";
                size = 2;
            } else if (strcmp(sub, "topology/core_siblings_list") == 0) {
                size = (uint32_t)sysfs_format_cpu_list(dynamic);
                text = dynamic;
            } else if (strcmp(sub, "cpufreq/cpuinfo_max_freq") == 0 ||
                       strcmp(sub, "cpufreq/scaling_max_freq") == 0 ||
                       strcmp(sub, "cpufreq/scaling_cur_freq") == 0 ||
                       strcmp(sub, "cpufreq/scaling_min_freq") == 0) {
                size = (uint32_t)devfs_u64_line(dynamic,
                                                devfs_cpu_hz() / 1000ULL);
                text = dynamic;
            }
        }
    } else if (strncmp(node->name, "/sys/devices/virtual/dmi/id/", 28) == 0 ||
               strncmp(node->name, "/sys/class/dmi/id/", 18) == 0) {
        const char *leaf = (node->name[5] == 'd')
                         ? (node->name + 28)
                         : (node->name + 18);
        static const dmi_attr_map_t dmi_map[] = {
            {"sys_vendor", offsetof(smbios_info_t, sys_vendor)},
            {"product_name", offsetof(smbios_info_t, product_name)},
            {"product_version", offsetof(smbios_info_t, product_version)},
            {"product_family", offsetof(smbios_info_t, product_family)},
            {"board_vendor", offsetof(smbios_info_t, board_vendor)},
            {"board_name", offsetof(smbios_info_t, board_name)},
            {"bios_vendor", offsetof(smbios_info_t, bios_vendor)},
            {"bios_version", offsetof(smbios_info_t, bios_version)},
            {"bios_date", offsetof(smbios_info_t, bios_date)},
            {"chassis_type", offsetof(smbios_info_t, chassis_type)},
        };
        const smbios_info_t *info = smbios_get();
        const char *base = (const char *)info;
        for (uint32_t i = 0; i < sizeof(dmi_map) / sizeof(dmi_map[0]); i++) {
            if (strcmp(leaf, dmi_map[i].leaf) == 0) {
                size = (uint32_t)devfs_str_line(dynamic,
                                                base + dmi_map[i].offset);
                text = dynamic;
                break;
            }
        }
    } else if (strncmp(node->name, "/sys/bus/pci/devices/", 21) == 0) {
        uint8_t bus = 0, slot = 0, func = 0;
        const char *rest = NULL;
        if (devfs_parse_pci_bdf(node->name + 21, &bus, &slot, &func, &rest) == 0 &&
            rest && rest[0] == '/') {
            const pci_device_t *dev = devfs_find_pci_bdf(bus, slot, func);
            if (devfs_format_pci_attr(dev, rest + 1, dynamic, &size) == 0)
                text = dynamic;
        }
    } else if (strncmp(node->name, "/sys/class/drm/card0/device/", 28) == 0) {
        const pci_device_t *gpu = devfs_find_pci_gpu();
        if (devfs_format_pci_attr(gpu, node->name + 28, dynamic, &size) == 0)
            text = dynamic;
    } else if (strcmp(node->name, "/sys/class/drm/card0-Virtual-1/status") == 0) {
        text = "connected\n";
        size = 10;
    } else if (strcmp(node->name, "/sys/class/drm/card0-Virtual-1/enabled") == 0) {
        text = "enabled\n";
        size = 8;
    } else if (strcmp(node->name, "/sys/class/drm/card0-Virtual-1/modes") == 0) {
        fb_info_t fb;
        uint32_t w = 1280, h = 800;
        if (fb_get_info(&fb) == 0 && fb.width > 0 && fb.height > 0) {
            w = fb.width;
            h = fb.height;
        }
        int n = devfs_u64_line(dynamic, w);
        n--;
        dynamic[n++] = 'x';
        int n2 = devfs_u64_line(dynamic + n, h);
        size = (uint32_t)(n + n2);
        text = dynamic;
    } else if (strcmp(node->name, "/sys/class/net/eth0/address") == 0) {
        const net_device_t *device = net_primary();
        uint8_t zero[6] = {0};
        size = (uint32_t)sysfs_format_mac(
            dynamic, device && device->mac_valid ? device->mac : zero);
        text = dynamic;
    } else if (strcmp(node->name, "/sys/class/net/eth0/operstate") == 0 ||
               strcmp(node->name, "/sys/class/net/eth0/carrier") == 0) {
        const net_device_t *device = net_primary();
        int online = device && device->present && device->link_ready;
        text = strstr(node->name, "operstate") ?
            (online ? "up\n" : "down\n") : (online ? "1\n" : "0\n");
        size = (uint32_t)strlen(text);
    }
    if (!text || offset >= size) return 0;
    uint32_t available = size - offset;
    if (count > available) count = available;
    if (count) memcpy(buffer, text + offset, count);
    return (int)count;
}

static const vfs_ops_t devfs_sysfs_ops = {
    .read = devfs_sysfs_read,
    .write = devfs_proc_write,
};

static int devfs_random_read(vfs_node_t *node, uint32_t offset, void *b, uint32_t count) {
    (void)node; (void)offset;
    static uint8_t seed[32];
    static int seeded;
    if (!seeded) {
        uint64_t t = rdtsc();
        memcpy(seed, &t, sizeof(t));
        memcpy(seed + 8, &t, sizeof(t));
        seeded = 1;
    }
    uint8_t key[32], nonce[12];
    memcpy(key, seed, 32);
    uint64_t c = rdtsc();
    memcpy(nonce, &c, sizeof(c));
    chacha20_xor(key, 0, nonce, (uint8_t *)b, (uint8_t *)b, count);
    uint64_t t2 = rdtsc();
    for (uint32_t i = 0; i < 16; i++)
        seed[i] ^= (uint8_t)(t2 >> (i * 4));
    return (int)count;
}

static const vfs_ops_t devfs_random_ops = {
    .read = devfs_random_read,
    .write = devfs_null_write,
};

static vfs_node_t *devfs_alloc_node(void) {
    if (devfs_node_count >= DEVFS_MAX_NODES) return NULL;
    vfs_node_t *n = &devfs_nodes[devfs_node_count++];
    memset(n, 0, sizeof(*n));
    n->capacity = PROC_BUF_SIZE;
    n->uid = 0;
    n->gid = 0;
    n->mode = S_IFCHR | 0666;
    return n;
}

static void devfs_register_sysfs_dir(const char *path) {
    vfs_node_t *node = devfs_alloc_node();
    if (!node) return;
    set_name(node, path);
    node->type = VFS_NODE_DIR;
    node->mode = S_IFDIR | 0555;
}

/** 给内核其它模块（如 DRM）分配一个待填的节点。
 *  devfs_alloc_node 会自增节点计数，调用方填好 name/type/ops 即完成注册。 */
vfs_node_t *devfs_new_node(void) { return devfs_alloc_node(); }

static void devfs_register_sysfs_file(const char *path, const char *content) {
    vfs_node_t *node = devfs_alloc_node();
    if (!node) return;
    set_name(node, path);
    node->type = VFS_NODE_FILE;
    node->mode = S_IFREG | 0444;
    node->ops = &devfs_sysfs_ops;
    node->private_data = (void *)content;
    node->size = content ? (uint32_t)strlen(content) : 0;
}

static void devfs_register_sysfs_link(const char *path, const char *target) {
    vfs_node_t *node = devfs_alloc_node();
    if (!node || !target) return;
    set_name(node, path);
    node->type = VFS_NODE_SYMLINK;
    node->mode = S_IFLNK | 0777;
    node->ops = &devfs_sysfs_ops;
    node->private_data = (void *)target;
    node->size = (uint32_t)strlen(target);
    vfs_note_symlink();
}

/** 注册静态节点 */
void devfs_init(void) {
    boot_tsc = rdtsc();
    devfs_node_count = 0;

    // /dev/null
    vfs_node_t *n = devfs_alloc_node();
    set_name(n, "/dev/null");
    n->type = VFS_NODE_CHARDEV;
    n->mode = S_IFCHR | 0666;
    n->ops = &devfs_null_ops;

    // /dev/zero
    n = devfs_alloc_node();
    set_name(n, "/dev/zero");
    n->type = VFS_NODE_CHARDEV;
    n->mode = S_IFCHR | 0666;
    n->ops = &devfs_zero_ops;

    // /dev/tty、/dev/ptmx、/dev/pts
    tty_init();
    n = devfs_alloc_node();
    set_name(n, "/dev/tty");
    n->mode = S_IFCHR | 0666;
    tty_register_vfs(0, n);
    n = devfs_alloc_node();
    set_name(n, "/dev/tty0");
    n->mode = S_IFCHR | 0666;
    tty_register_vfs(0, n);
    n = devfs_alloc_node();
    set_name(n, "/dev/ptmx");
    n->type = VFS_NODE_CHARDEV;
    n->mode = S_IFCHR | 0666;
    devfs_register_sysfs_dir("/dev/pts");

    // /dev/console
    n = devfs_alloc_node();
    set_name(n, "/dev/console");
    n->type = VFS_NODE_CHARDEV;
    n->mode = S_IFCHR | 0666;
    n->ops = &devfs_console_ops;

    // /proc/uptime
    n = devfs_alloc_node();
    set_name(n, "/proc/uptime");
    n->type = VFS_NODE_FILE;
    n->mode = S_IFREG | 0444;
    n->ops = &devfs_proc_ops;
    n->private_data = kmalloc(PROC_BUF_SIZE);
    memset(n->private_data, 0, PROC_BUF_SIZE);

    // /proc/meminfo
    n = devfs_alloc_node();
    set_name(n, "/proc/meminfo");
    n->type = VFS_NODE_FILE;
    n->mode = S_IFREG | 0444;
    n->ops = &devfs_proc_ops;
    n->private_data = kmalloc(PROC_BUF_SIZE);
    memset(n->private_data, 0, PROC_BUF_SIZE);

    static const char *extra_proc_files[] = {
        "/proc/version", "/proc/loadavg", "/proc/stat",
        "/proc/mounts", "/proc/filesystems", "/proc/modules"
    };
    for (uint32_t i = 0; i < sizeof(extra_proc_files) / sizeof(extra_proc_files[0]); i++) {
        n = devfs_alloc_node();
        if (!n) break;
        set_name(n, extra_proc_files[i]);
        n->type = VFS_NODE_FILE;
        n->mode = S_IFREG | 0444;
        n->ops = &devfs_proc_ops;
        n->private_data = kmalloc(PROC_BUF_SIZE);
        if (n->private_data) memset(n->private_data, 0, PROC_BUF_SIZE);
    }

    // /proc/cpuinfo
    n = devfs_alloc_node();
    set_name(n, "/proc/cpuinfo");
    n->type = VFS_NODE_FILE;
    n->mode = S_IFREG | 0444;
    n->ops = &devfs_proc_ops;
    n->private_data = kmalloc(PROC_BUF_SIZE);
    memset(n->private_data, 0, PROC_BUF_SIZE);

    // /proc/sys/fs/inotify/max_user_watches — Chromium 的 inotify 文件
    // 监视器启动时要读它决定 watch 上限；没有这个文件会报 ERROR 但
    // 继续跑，顺手补上减少噪音。
    n = devfs_alloc_node();
    set_name(n, "/proc/sys/fs/inotify/max_user_watches");
    n->type = VFS_NODE_FILE;
    n->mode = S_IFREG | 0444;
    n->ops = &devfs_proc_ops;
    n->private_data = kmalloc(PROC_BUF_SIZE);
    memset(n->private_data, 0, PROC_BUF_SIZE);

    // /dev/random
    n = devfs_alloc_node();
    set_name(n, "/dev/random");
    n->type = VFS_NODE_CHARDEV;
    n->mode = S_IFCHR | 0666;
    n->ops = &devfs_random_ops;

    // /dev/urandom
    n = devfs_alloc_node();
    set_name(n, "/dev/urandom");
    n->type = VFS_NODE_CHARDEV;
    n->mode = S_IFCHR | 0666;
    n->ops = &devfs_random_ops;

    // /dev/dri/card0 & /dev/dri/renderD128
    if (drm_card_init() == 0) {
        n = devfs_alloc_node();
        set_name(n, "/dev/dri");
        n->type = VFS_NODE_DIR;
        n->mode = S_IFDIR | 0755;

        n = devfs_alloc_node();
        set_name(n, "/dev/dri/card0");
        n->type = VFS_NODE_CHARDEV;
        n->mode = S_IFCHR | 0666;
        n->rdev = (226ULL << 8) | 0ULL;
        drm_card_register_node(n);

        n = devfs_alloc_node();
        set_name(n, "/dev/dri/renderD128");
        n->type = VFS_NODE_CHARDEV;
        n->mode = S_IFCHR | 0666;
        n->rdev = (226ULL << 8) | 128ULL;
        drm_card_register_node(n);
    }

    static const char *sysfs_dirs[] = {
        "/sys/devices", "/sys/devices/system",
        "/sys/devices/system/cpu", "/sys/devices/system/cpu/cpu0",
        "/sys/devices/system/cpu/cpu0/topology",
        "/sys/devices/system/cpu/cpu0/cpufreq",
        "/sys/devices/virtual", "/sys/devices/virtual/dmi",
        "/sys/devices/virtual/dmi/id",
        "/sys/dev", "/sys/dev/char",
        "/sys/dev/char/226:0", "/sys/dev/char/226:128",
        "/sys/class", "/sys/class/net", "/sys/class/net/lo",
        "/sys/class/net/eth0",
        "/sys/class/dmi", "/sys/class/dmi/id",
        "/sys/class/drm", "/sys/class/drm/card0", "/sys/class/drm/renderD128",
        "/sys/class/drm/card0/device", "/sys/class/drm/card0-Virtual-1",
        "/sys/bus", "/sys/bus/pci", "/sys/bus/pci/devices"
    };
    for (uint32_t i = 0; i < sizeof(sysfs_dirs) / sizeof(sysfs_dirs[0]); i++)
        devfs_register_sysfs_dir(sysfs_dirs[i]);

    static char g_gpu_pci_path[64];
    const pci_device_t *gpu = devfs_find_pci_gpu();
    if (gpu) {
        char bdf[16];
        devfs_format_pci_bdf(gpu, bdf);
        const char *pfx = "/sys/bus/pci/devices/";
        int p = 0;
        while (pfx[p]) { g_gpu_pci_path[p] = pfx[p]; p++; }
        for (int j = 0; bdf[j] && p < (int)sizeof(g_gpu_pci_path) - 1; j++)
            g_gpu_pci_path[p++] = bdf[j];
        g_gpu_pci_path[p] = '\0';
        devfs_register_sysfs_link("/sys/dev/char/226:0/device", g_gpu_pci_path);
        devfs_register_sysfs_link("/sys/dev/char/226:128/device", g_gpu_pci_path);
        devfs_register_sysfs_link("/sys/class/drm/renderD128/device", g_gpu_pci_path);
    }

    static const struct {
        const char *path;
        const char *content;
    } sysfs_files[] = {
        {"/sys/devices/system/cpu/online", NULL},
        {"/sys/devices/system/cpu/present", NULL},
        {"/sys/devices/system/cpu/possible", NULL},
        {"/sys/devices/system/cpu/kernel_max", "15\n"},
        {"/sys/devices/system/cpu/cpu0/online", "1\n"},
        {"/sys/devices/system/cpu/cpu0/topology/core_id", "0\n"},
        {"/sys/devices/system/cpu/cpu0/topology/physical_package_id", "0\n"},
        {"/sys/devices/system/cpu/cpu0/topology/core_siblings_list", "0\n"},
        {"/sys/devices/system/cpu/cpu0/topology/thread_siblings_list", "0\n"},
        {"/sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_max_freq", NULL},
        {"/sys/devices/system/cpu/cpu0/cpufreq/scaling_max_freq", NULL},
        {"/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq", NULL},
        {"/sys/devices/system/cpu/cpu0/cpufreq/scaling_min_freq", NULL},
        {"/sys/devices/virtual/dmi/id/sys_vendor", NULL},
        {"/sys/devices/virtual/dmi/id/product_name", NULL},
        {"/sys/devices/virtual/dmi/id/product_version", NULL},
        {"/sys/devices/virtual/dmi/id/product_family", NULL},
        {"/sys/devices/virtual/dmi/id/board_vendor", NULL},
        {"/sys/devices/virtual/dmi/id/board_name", NULL},
        {"/sys/devices/virtual/dmi/id/bios_vendor", NULL},
        {"/sys/devices/virtual/dmi/id/bios_version", NULL},
        {"/sys/devices/virtual/dmi/id/bios_date", NULL},
        {"/sys/devices/virtual/dmi/id/chassis_type", NULL},
        {"/sys/class/dmi/id/sys_vendor", NULL},
        {"/sys/class/dmi/id/product_name", NULL},
        {"/sys/class/dmi/id/product_version", NULL},
        {"/sys/class/dmi/id/product_family", NULL},
        {"/sys/class/dmi/id/board_vendor", NULL},
        {"/sys/class/dmi/id/board_name", NULL},
        {"/sys/class/dmi/id/bios_vendor", NULL},
        {"/sys/class/dmi/id/bios_version", NULL},
        {"/sys/class/dmi/id/bios_date", NULL},
        {"/sys/class/dmi/id/chassis_type", NULL},
        {"/sys/class/drm/card0/device/vendor", NULL},
        {"/sys/class/drm/card0/device/device", NULL},
        {"/sys/class/drm/card0/device/class", NULL},
        {"/sys/class/drm/card0/device/revision", NULL},
        {"/sys/class/drm/card0/device/subsystem_vendor", NULL},
        {"/sys/class/drm/card0/device/subsystem_device", NULL},
        {"/sys/class/drm/card0/device/uevent", NULL},
        {"/sys/class/drm/card0-Virtual-1/status", NULL},
        {"/sys/class/drm/card0-Virtual-1/enabled", NULL},
        {"/sys/class/drm/card0-Virtual-1/modes", NULL},
        {"/sys/class/net/lo/address", "00:00:00:00:00:00\n"},
        {"/sys/class/net/lo/operstate", "unknown\n"},
        {"/sys/class/net/lo/carrier", "1\n"},
        {"/sys/class/net/lo/mtu", "65536\n"},
        {"/sys/class/net/lo/ifindex", "1\n"},
        {"/sys/class/net/lo/type", "772\n"},
        {"/sys/class/net/eth0/address", NULL},
        {"/sys/class/net/eth0/operstate", NULL},
        {"/sys/class/net/eth0/carrier", NULL},
        {"/sys/class/net/eth0/mtu", "1500\n"},
        {"/sys/class/net/eth0/ifindex", "2\n"},
        {"/sys/class/net/eth0/type", "1\n"}
    };
    for (uint32_t i = 0; i < sizeof(sysfs_files) / sizeof(sysfs_files[0]); i++)
        devfs_register_sysfs_file(sysfs_files[i].path,
                                  sysfs_files[i].content);
    vfs_node_t *pcm = devfs_alloc_node();
    if (pcm) {
        set_name(pcm, "/dev/hbos-pcm");
        pcm->type = VFS_NODE_CHARDEV;
        pcm->mode = S_IFCHR | 0666;
        pcm->ops = &devfs_pcm_ops;
    }
    fbdev_init();

    devfs_register_sysfs_dir("/dev/input");
    vfs_node_t *ev0 = devfs_alloc_node();
    set_name(ev0, "/dev/input/event0");
    ev0->type = VFS_NODE_CHARDEV;
    ev0->mode = S_IFCHR | 0666;
    vfs_node_t *ev1 = devfs_alloc_node();
    set_name(ev1, "/dev/input/event1");
    ev1->type = VFS_NODE_CHARDEV;
    ev1->mode = S_IFCHR | 0666;
    evdev_register_nodes(ev0, ev1);
}

static vfs_node_t *devfs_register_dyn_sysfs(const char *path, int is_dir) {
    vfs_node_t *node = devfs_alloc_node();
    if (!node) return NULL;
    set_name(node, path);
    if (is_dir) {
        node->type = VFS_NODE_DIR;
        node->mode = S_IFDIR | 0555;
    } else {
        node->type = VFS_NODE_FILE;
        node->mode = S_IFREG | 0444;
        node->ops = &devfs_sysfs_ops;
        node->size = 0;
        node->private_data = NULL;
    }
    return node;
}

/** 按路径查找伪文件系统节点 */
vfs_node_t *devfs_lookup(const char *path) {
    if (!path) return NULL;
    char canonical[64];
    if (strncmp(path, "/proc/self", 10) == 0 &&
        (path[10] == '\0' || path[10] == '/')) {
        char pid[16];
        u32_to_name(task_get_process_id(), pid);
        int position = 0;
        const char *prefix = "/proc/";
        while (*prefix && position < (int)sizeof(canonical) - 1)
            canonical[position++] = *prefix++;
        for (int i = 0; pid[i] && position < (int)sizeof(canonical) - 1; i++)
            canonical[position++] = pid[i];
        for (int i = 10; path[i] && position < (int)sizeof(canonical) - 1; i++)
            canonical[position++] = path[i];
        canonical[position] = '\0';
        return devfs_lookup(canonical);
    }
    for (int i = 0; i < devfs_node_count; i++) {
        if (strcmp(devfs_nodes[i].name, path) == 0)
            return &devfs_nodes[i];
    }

    // 动态 /proc/<pid>/* 节点
    if (path[0] == '/' && path[1] == 'p' && path[2] == 'r' &&
        path[3] == 'o' && path[4] == 'c' && path[5] == '/') {
        const char *rest = path + 6;
        if (!rest[0]) return NULL;

        int pid = 0;
        while (*rest >= '0' && *rest <= '9') {
            pid = pid * 10 + (*rest - '0');
            rest++;
        }
        if (pid == 0) return NULL;

        const task_t *t = task_get_by_id((uint32_t)pid);
        if (!t || t->state == TASK_TERMINATED) return NULL;

        if (*rest == '\0') {
            vfs_node_t *n = devfs_alloc_node();
            if (!n) return NULL;
            set_name(n, path);
            n->type = VFS_NODE_DIR;
            n->mode = S_IFDIR | 0555;
            return n;
        }

        const char *leaf = rest[0] == '/' ? rest + 1 : NULL;
        if (leaf && strcmp(leaf, "fd") == 0) {
            vfs_node_t *n = devfs_alloc_node();
            if (!n) return NULL;
            set_name(n, path);
            n->type = VFS_NODE_DIR;
            n->mode = S_IFDIR | 0555;
            return n;
        }
        /* /proc/<pid>/task 与 /proc/<pid>/task/<tid>
         *
         * Chromium 的 thread_helpers.cc 一启动就 open("/proc/self/task") 数
         * 线程，路径不存在直接 FATAL。这里既要把 task 本身当目录，也要把
         * 每个 tid 当目录（tid 下面才有 status/stat/comm）。 */
        if (leaf && (strcmp(leaf, "task") == 0 ||
                     (strncmp(leaf, "task/", 5) == 0 && leaf[5]))) {
            const task_t *owner = task_get_by_id((uint32_t)pid);
            if (!owner || owner->state == TASK_TERMINATED) return NULL;
            int is_thread_dir = 0;
            if (strncmp(leaf, "task/", 5) == 0) {
                uint32_t tid = 0;
                const char *tc = leaf + 5;
                while (*tc >= '0' && *tc <= '9') {
                    tid = tid * 10U + (uint32_t)(*tc - '0');
                    tc++;
                }
                /* 只有 "<pid>/task/<tid>" 这一层是目录；再深就是文件了。 */
                if (*tc == '\0' && tid) {
                    const task_t *thread = task_get_by_id(tid);
                    if (!thread || thread->state == TASK_TERMINATED)
                        return NULL;
                    if (thread->thread_group_id != owner->thread_group_id)
                        return NULL;
                    is_thread_dir = 1;
                } else if (*tc != '/') {
                    return NULL;
                }
            }
            if (is_thread_dir || strcmp(leaf, "task") == 0) {
                vfs_node_t *n = devfs_alloc_node();
                if (!n) return NULL;
                set_name(n, path);
                n->type = VFS_NODE_DIR;
                n->mode = S_IFDIR | 0555;
                return n;
            }
        }
        if (leaf && (strcmp(leaf, "cmdline") == 0 ||
                     strcmp(leaf, "status") == 0 ||
                     strcmp(leaf, "maps") == 0 ||
                     strcmp(leaf, "comm") == 0 ||
                     strcmp(leaf, "stat") == 0 ||
                     (strncmp(leaf, "task/", 5) == 0 &&
                      strchr(leaf + 5, '/') != NULL))) {
            vfs_node_t *n = devfs_alloc_node();
            if (!n) return NULL;
            set_name(n, path);
            n->type = VFS_NODE_FILE;
            n->mode = S_IFREG | 0444;
            n->ops = &devfs_proc_ops;
            n->private_data = kmalloc(PROC_BUF_SIZE);
            if (!n->private_data) { devfs_node_count--; return NULL; }
            memset(n->private_data, 0, PROC_BUF_SIZE);

            proc_update(n);
            return n;
        }
    }

    if (strncmp(path, "/sys/devices/system/cpu/cpu", 27) == 0) {
        uint32_t cpu_id = 0;
        const char *rest = NULL;
        int ncpus = smp_cpu_count();
        if (ncpus < 1) ncpus = 1;
        if (devfs_parse_u32_prefix(path + 27, &cpu_id, &rest) == 0 &&
            cpu_id < (uint32_t)ncpus && rest) {
            if (rest[0] == '\0' ||
                strcmp(rest, "/topology") == 0 ||
                strcmp(rest, "/cpufreq") == 0)
                return devfs_register_dyn_sysfs(path, 1);
            if (strcmp(rest, "/online") == 0 ||
                strcmp(rest, "/topology/core_id") == 0 ||
                strcmp(rest, "/topology/physical_package_id") == 0 ||
                strcmp(rest, "/topology/core_siblings_list") == 0 ||
                strcmp(rest, "/topology/thread_siblings_list") == 0 ||
                strcmp(rest, "/cpufreq/cpuinfo_max_freq") == 0 ||
                strcmp(rest, "/cpufreq/scaling_max_freq") == 0 ||
                strcmp(rest, "/cpufreq/scaling_cur_freq") == 0 ||
                strcmp(rest, "/cpufreq/scaling_min_freq") == 0)
                return devfs_register_dyn_sysfs(path, 0);
        }
    }

    if (strncmp(path, "/sys/bus/pci/devices/", 21) == 0) {
        uint8_t bus = 0, slot = 0, func = 0;
        const char *rest = NULL;
        const pci_device_t *dev = NULL;
        if (devfs_parse_pci_bdf(path + 21, &bus, &slot, &func, &rest) == 0 &&
            (dev = devfs_find_pci_bdf(bus, slot, func)) != NULL && rest) {
            if (rest[0] == '\0')
                return devfs_register_dyn_sysfs(path, 1);
            if (strcmp(rest, "/subsystem") == 0) {
                vfs_node_t *lnk = devfs_alloc_node();
                if (!lnk) return NULL;
                set_name(lnk, path);
                lnk->type = VFS_NODE_SYMLINK;
                lnk->mode = S_IFLNK | 0777;
                lnk->ops = &devfs_sysfs_ops;
                lnk->private_data = (void *)"/sys/bus/pci";
                lnk->size = 12;
                vfs_note_symlink();
                return lnk;
            }
            if (strcmp(rest, "/config") == 0) {
                vfs_node_t *cfg = devfs_register_dyn_sysfs(path, 0);
                if (cfg) cfg->size = 64;
                return cfg;
            }
            if (dev->class_code == 0x03 &&
                (strcmp(rest, "/drm") == 0 ||
                 strcmp(rest, "/drm/card0") == 0 ||
                 strcmp(rest, "/drm/renderD128") == 0))
                return devfs_register_dyn_sysfs(path, 1);
            if (strcmp(rest, "/vendor") == 0 ||
                strcmp(rest, "/device") == 0 ||
                strcmp(rest, "/class") == 0 ||
                strcmp(rest, "/revision") == 0 ||
                strcmp(rest, "/subsystem_vendor") == 0 ||
                strcmp(rest, "/subsystem_device") == 0 ||
                strcmp(rest, "/uevent") == 0)
                return devfs_register_dyn_sysfs(path, 0);
        }
    }

    return NULL;
}

static int devfs_emit_entry(uint32_t index, const char *const *entries,
                            uint32_t count, uint32_t directory_mask,
                            char *name, uint32_t *type) {
    if (index >= count) return -1;
    set_short_name(name, entries[index]);
    *type = (directory_mask & (1U << index)) ?
        VFS_NODE_DIR : VFS_NODE_FILE;
    return 0;
}

int devfs_readdir(const char *path, uint32_t index, char *name, uint32_t *type) {
    if (!path || !name || !type) return -1;
    if (strncmp(path, "/proc/self", 10) == 0 &&
        (path[10] == '\0' || path[10] == '/')) {
        char canonical[64];
        char pid[16];
        u32_to_name(task_get_process_id(), pid);
        int position = 0;
        const char *prefix = "/proc/";
        while (*prefix) canonical[position++] = *prefix++;
        for (int i = 0; pid[i]; i++) canonical[position++] = pid[i];
        for (int i = 10; path[i]; i++) canonical[position++] = path[i];
        canonical[position] = '\0';
        return devfs_readdir(canonical, index, name, type);
    }

    if (strcmp(path, "/dev") == 0) {
        uint32_t seen = 0;
        for (int i = 0; i < devfs_node_count; i++) {
            const char *short_name = basename_after(devfs_nodes[i].name, "/dev/");
            if (!short_name) continue;
            if (seen++ == index) {
                set_short_name(name, short_name);
                *type = devfs_nodes[i].type;
                return 0;
            }
        }
        return -1;
    }

    if (strcmp(path, "/dev/dri") == 0) {
        static const char *entries[] = {"card0", "renderD128"};
        if (index >= 2) return -1;
        set_short_name(name, entries[index]);
        *type = VFS_NODE_CHARDEV;
        return 0;
    }

    if (strcmp(path, "/dev/input") == 0) {
        static const char *entries[] = {"event0", "event1"};
        if (index >= 2) return -1;
        set_short_name(name, entries[index]);
        *type = VFS_NODE_CHARDEV;
        return 0;
    }

    if (strcmp(path, "/proc") == 0) {
        static const char *static_proc[] = {
            "self", "uptime", "meminfo", "cpuinfo",
            "version", "loadavg", "stat",
            "mounts", "filesystems", "modules"
        };
        uint32_t static_count = sizeof(static_proc) / sizeof(static_proc[0]);
        if (index < static_count) {
            set_short_name(name, static_proc[index]);
            *type = index == 0 ? VFS_NODE_DIR : VFS_NODE_FILE;
            return 0;
        }

        uint32_t task_index = index - static_count;
        const task_t *task = task_get_active(task_index);
        if (!task) return -1;
        u32_to_name(task->id, name);
        *type = VFS_NODE_DIR;
        return 0;
    }

    if (path[0] == '/' && path[1] == 'p' && path[2] == 'r' &&
        path[3] == 'o' && path[4] == 'c' && path[5] == '/') {
        const char *rest = path + 6;
        int pid = 0;
        while (*rest >= '0' && *rest <= '9') {
            pid = pid * 10 + (*rest - '0');
            rest++;
        }
        if (pid == 0) return -1;

        const task_t *task = task_get_by_id((uint32_t)pid);
        if (!task || task->state == TASK_TERMINATED) return -1;

        if (strcmp(rest, "/fd") == 0) {
            if (!task->fd_table) return -1;
            uint32_t seen = 0;
            for (int fd = 0; fd < POSIX_MAX_FDS; fd++) {
                if (fd > STDERR_FILENO &&
                    !task->fd_table->entries[fd].used) continue;
                if (seen++ == index) {
                    u32_to_name((uint32_t)fd, name);
                    *type = VFS_NODE_FILE;
                    return 0;
                }
            }
            return -1;
        }
        /* /proc/<pid>/task：线程组视图，逐个列出 tid。 */
        if (strcmp(rest, "/task") == 0) {
            uint32_t seen = 0;
            for (uint32_t i = 0;; i++) {
                const task_t *thread = task_get_active(i);
                if (!thread) return -1;
                if (thread->state == TASK_TERMINATED) continue;
                if (thread->thread_group_id != task->thread_group_id) continue;
                if (seen++ == index) {
                    u32_to_name(thread->id, name);
                    *type = VFS_NODE_DIR;
                    return 0;
                }
            }
        }
        /* /proc/<pid>/task/<tid>：单个线程的视图文件。 */
        if (strncmp(rest, "/task/", 6) == 0 && rest[6]) {
            const char *tid_cursor = rest + 6;
            while (*tid_cursor >= '0' && *tid_cursor <= '9') tid_cursor++;
            if (*tid_cursor != '\0') return -1;
            if (!proc_task_from_path(path, NULL)) return -1;
            static const char *thread_entries[] = {
                "status", "stat", "comm", "maps"
            };
            if (index >= sizeof(thread_entries) / sizeof(thread_entries[0]))
                return -1;
            set_short_name(name, thread_entries[index]);
            *type = VFS_NODE_FILE;
            return 0;
        }
        if (*rest != 0) return -1;

        static const char *entries[] = {
            "cmdline", "status", "maps", "exe", "fd", "task"
        };
        if (index >= sizeof(entries) / sizeof(entries[0])) return -1;
        set_short_name(name, entries[index]);
        *type = (index == 4 || index == 5) ? VFS_NODE_DIR : VFS_NODE_FILE;
        return 0;
    }

    if (strcmp(path, "/sys") == 0) {
        static const char *entries[] = {"devices", "class", "bus", "dev"};
        return devfs_emit_entry(index, entries, 4, 0xf, name, type);
    }
    if (strcmp(path, "/sys/dev") == 0) {
        static const char *entries[] = {"char"};
        return devfs_emit_entry(index, entries, 1, 0x1, name, type);
    }
    if (strcmp(path, "/sys/dev/char") == 0) {
        static const char *entries[] = {"226:0", "226:128"};
        return devfs_emit_entry(index, entries, 2, 0x3, name, type);
    }
    if (strcmp(path, "/sys/dev/char/226:0") == 0 ||
        strcmp(path, "/sys/dev/char/226:128") == 0 ||
        strcmp(path, "/sys/class/drm/renderD128") == 0) {
        if (index > 0) return -1;
        set_short_name(name, "device");
        *type = VFS_NODE_SYMLINK;
        return 0;
    }
    if (strcmp(path, "/sys/bus") == 0) {
        static const char *entries[] = {"pci"};
        return devfs_emit_entry(index, entries, 1, 0x1, name, type);
    }
    if (strcmp(path, "/sys/bus/pci") == 0) {
        static const char *entries[] = {"devices"};
        return devfs_emit_entry(index, entries, 1, 0x1, name, type);
    }
    if (strcmp(path, "/sys/bus/pci/devices") == 0) {
        devfs_ensure_pci_scanned();
        if (index >= (uint32_t)g_pci_count) return -1;
        char bdf[16];
        devfs_format_pci_bdf(&g_pci_devs[index], bdf);
        set_short_name(name, bdf);
        *type = VFS_NODE_DIR;
        return 0;
    }
    static const char *const pci_attrs[] = {
        "vendor", "device", "class", "revision",
        "subsystem_vendor", "subsystem_device", "uevent", "config"
    };
    if (strncmp(path, "/sys/bus/pci/devices/", 21) == 0) {
        uint8_t bus = 0, slot = 0, func = 0;
        const char *rest = NULL;
        const pci_device_t *dev = NULL;
        if (devfs_parse_pci_bdf(path + 21, &bus, &slot, &func, &rest) == 0 &&
            (dev = devfs_find_pci_bdf(bus, slot, func)) != NULL && rest) {
            if (rest[0] == '\0') {
                if (index < 8) return devfs_emit_entry(index, pci_attrs, 8, 0, name, type);
                if (index == 8) { set_short_name(name, "subsystem"); *type = VFS_NODE_SYMLINK; return 0; }
                if (index == 9 && dev->class_code == 0x03) {
                    set_short_name(name, "drm"); *type = VFS_NODE_DIR; return 0;
                }
                return -1;
            }
            if (dev->class_code == 0x03 && strcmp(rest, "/drm") == 0) {
                static const char *entries[] = {"card0", "renderD128"};
                return devfs_emit_entry(index, entries, 2, 0x3, name, type);
            }
        }
        return -1;
    }
    if (strcmp(path, "/sys/devices") == 0) {
        static const char *entries[] = {"system", "virtual"};
        return devfs_emit_entry(index, entries, 2, 0x3, name, type);
    }
    if (strcmp(path, "/sys/devices/virtual") == 0) {
        static const char *entries[] = {"dmi"};
        return devfs_emit_entry(index, entries, 1, 0x1, name, type);
    }
    if (strcmp(path, "/sys/devices/virtual/dmi") == 0 ||
        strcmp(path, "/sys/class/dmi") == 0) {
        static const char *entries[] = {"id"};
        return devfs_emit_entry(index, entries, 1, 0x1, name, type);
    }
    if (strcmp(path, "/sys/devices/virtual/dmi/id") == 0 ||
        strcmp(path, "/sys/class/dmi/id") == 0) {
        static const char *entries[] = {
            "sys_vendor", "product_name", "product_version",
            "product_family", "board_vendor", "board_name",
            "bios_vendor", "bios_version", "bios_date", "chassis_type"
        };
        return devfs_emit_entry(index, entries, 10, 0, name, type);
    }
    if (strcmp(path, "/sys/devices/system") == 0) {
        static const char *entries[] = {"cpu"};
        return devfs_emit_entry(index, entries, 1, 0x1, name, type);
    }
    if (strcmp(path, "/sys/devices/system/cpu") == 0) {
        int ncpus = smp_cpu_count();
        if (ncpus < 1) ncpus = 1;
        if (index < (uint32_t)ncpus) {
            char num[16];
            u32_to_name(index, num);
            char cpu_name[24];
            cpu_name[0] = 'c';
            cpu_name[1] = 'p';
            cpu_name[2] = 'u';
            int pos = 3;
            for (int i = 0; num[i] && pos < 22; i++)
                cpu_name[pos++] = num[i];
            cpu_name[pos] = '\0';
            set_short_name(name, cpu_name);
            *type = VFS_NODE_DIR;
            return 0;
        }
        static const char *entries[] = {
            "online", "present", "possible", "kernel_max"
        };
        return devfs_emit_entry(index - (uint32_t)ncpus, entries, 4, 0,
                                name, type);
    }
    if (strncmp(path, "/sys/devices/system/cpu/cpu", 27) == 0) {
        uint32_t cpu_id = 0;
        const char *rest = NULL;
        int ncpus = smp_cpu_count();
        if (ncpus < 1) ncpus = 1;
        if (devfs_parse_u32_prefix(path + 27, &cpu_id, &rest) == 0 &&
            cpu_id < (uint32_t)ncpus && rest) {
            if (rest[0] == '\0') {
                static const char *entries[] = {
                    "online", "topology", "cpufreq"
                };
                return devfs_emit_entry(index, entries, 3, 0x6, name, type);
            }
            if (strcmp(rest, "/topology") == 0) {
                static const char *entries[] = {
                    "core_id", "physical_package_id",
                    "core_siblings_list", "thread_siblings_list"
                };
                return devfs_emit_entry(index, entries, 4, 0, name, type);
            }
            if (strcmp(rest, "/cpufreq") == 0) {
                static const char *entries[] = {
                    "cpuinfo_max_freq", "scaling_max_freq",
                    "scaling_cur_freq", "scaling_min_freq"
                };
                return devfs_emit_entry(index, entries, 4, 0, name, type);
            }
        }
        return -1;
    }
    if (strcmp(path, "/sys/class") == 0) {
        static const char *entries[] = {"net", "dmi", "drm"};
        return devfs_emit_entry(index, entries, 3, 0x7, name, type);
    }
    if (strcmp(path, "/sys/class/drm") == 0) {
        static const char *entries[] = {"card0", "renderD128", "card0-Virtual-1"};
        return devfs_emit_entry(index, entries, 3, 0x7, name, type);
    }
    if (strcmp(path, "/sys/class/drm/card0") == 0) {
        static const char *entries[] = {"device"};
        return devfs_emit_entry(index, entries, 1, 0x1, name, type);
    }
    if (strcmp(path, "/sys/class/drm/card0/device") == 0) {
        return devfs_emit_entry(index, pci_attrs, 7, 0, name, type);
    }
    if (strcmp(path, "/sys/class/drm/card0-Virtual-1") == 0) {
        static const char *entries[] = {"status", "enabled", "modes"};
        return devfs_emit_entry(index, entries, 3, 0, name, type);
    }
    if (strcmp(path, "/sys/class/net") == 0) {
        static const char *entries[] = {"lo", "eth0"};
        return devfs_emit_entry(index, entries, 2, 0x3, name, type);
    }
    if (strcmp(path, "/sys/class/net/lo") == 0 ||
        strcmp(path, "/sys/class/net/eth0") == 0) {
        static const char *entries[] = {
            "address", "operstate", "carrier", "mtu", "ifindex", "type"
        };
        return devfs_emit_entry(index, entries, 6, 0, name, type);
    }

    return -1;
}
