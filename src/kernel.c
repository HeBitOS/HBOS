/**
 * @file    kernel.c
 * @brief   HBOS 内核主入口 — 系统初始化与启动流程
 *
 * 启动顺序（由 boot.asm 在设置好 long mode + 页表后调用 kmain）：
 *   Phase 1: 串口初始化 → 图形初始化 → 启动横幅 + CJK 测试
 *   Phase 2: GDT + IDT + PIC → ACPI 初始化 → TSS ring0 栈设置
 *   Phase 3: 物理内存管理器 (PMM, bitmap-based)
 *   Phase 4: 虚拟内存管理器 (VMM, 4-level paging)
 *   Phase 5: 内核堆 → VFS + 任务系统 + POSIX 自测
 *   Phase 6: Shell 命令注册 → 进入交互式 Shell 主循环
 */

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#include "graphics/graphics.h"
#include "shell/shell.h"
#include "core/task.h"
#include "core/cpu.h"
#include "core/io.h"
#include "core/pmm.h"
#include "core/vmm.h"
#include "core/heap.h"
#include "tools/tool.h"
#include "selftest.h"
#include "vfs.h"
#include "acpi.h"
#include "smp.h"
#include "version.h"
#include "net.h"

// ============================================================
// 串口调试输出 (COM1, I/O 端口 0x3F8)
// 用于在内核早期阶段（图形初始化之前）输出调试信息
// ============================================================

/** COM1 串口基地址 */
#define SERIAL_PORT 0x3F8

/**
 * 初始化 COM1 串口为 115200 波特率
 * 配置: 8N1, DLAB 设置除数锁存器, FIFO 启用
 */
static void serial_init(void) {
    io_out8(SERIAL_PORT + 1, 0x00);   // 禁用中断
    io_out8(SERIAL_PORT + 3, 0x80);   // 启用 DLAB（除数锁存器访问）
    io_out8(SERIAL_PORT + 0, 0x01);   // 除数低字节 = 1 → 115200 baud
    io_out8(SERIAL_PORT + 1, 0x00);   // 除数高字节 = 0
    io_out8(SERIAL_PORT + 3, 0x03);   // 8N1, 禁用 DLAB
    io_out8(SERIAL_PORT + 2, 0xC7);   // 启用 FIFO, 14 字节触发
    io_out8(SERIAL_PORT + 4, 0x0B);   // DTR+RTS+OUT2
}

/** 向串口发送一个字符（忙等待直到发送缓冲区为空） */
static void serial_putc(char c) {
    uint32_t spins = 100000U;
    while (spins && !(io_in8(SERIAL_PORT + 5) & 0x20)) {
        spins--;
        cpu_relax();
    }
    if (io_in8(SERIAL_PORT + 5) & 0x20)
        io_out8(SERIAL_PORT, (uint8_t)c);
}

/** 向串口发送一个以 NUL 结尾的字符串（\n 自动转为 \r\n） */
static void serial_print(const char *s) {
    while (*s) { if (*s == '\n') serial_putc('\r'); serial_putc(*s++); }
}

// Forward declarations
void gdt_idt_init(void);

// ============================================================
// 内核入口 — 由 boot.asm 在 64 位 long mode 下调用
// @param mbi  Multiboot2 信息结构指针（GRUB 传入）
// ============================================================
void *g_mbi = NULL;

void kmain(void *mbi) {
    g_mbi = mbi;
    // ---- Phase 1: 早期输出与图形 ----
    serial_init();
    serial_print("\n===== " HBOS_VERSION_NAME " Starting =====\n");

    // 初始化图形终端（优先 framebuffer，失败则回退到 VGA 文本模式）
    graphics_init(mbi);
    console_clear();

    // ---- Phase 2: CPU 异常/中断基础设施 ----
    // GDT（全局描述符表）: ring0/ring3 代码段和数据段 + TSS
    // IDT（中断描述符表）: 32 个 CPU 异常 + 16 个 IRQ + int 0x80 系统调用
    // PIC 重映射: IRQ0-15 → INT 32-47
    gdt_idt_init();
    fpu_enable();   // 打开 SSE/SSE2（tcc.hax 自身需要真正的硬件浮点，见 cpu.h）
    pit_init(PIT_DEFAULT_FREQUENCY_HZ);
    acpi_init(mbi);  // ACPI 解析（用于关机支持的 S5 睡眠状态 + MADT CPU 检测）
    smp_init();     // SMP 多核初始化（启动 AP）

    // 设置 TSS ring0 栈指针（中断发生时 CPU 自动切换到内核栈）
    uint64_t rsp;
    __asm__ volatile("mov %%rsp, %0" : "=r"(rsp));
    tss_set_stack(rsp);

    // ---- Phase 3: 物理内存管理器 ----
    // 从 Multiboot2 内存映射构建位图，跟踪每个 4KB 页的分配状态
    pmm_init(mbi);

    /* 把共享文件页缓存的回收器挂到 PMM 上：内存耗尽时先回收页缓存再失败。
     * 这是 HBOS 目前唯一的"回收"来源（还没有 swap / 常规页回收）。 */
    extern uint64_t linux_compat_shm_reclaim(uint64_t want);
    pmm_set_reclaim_hook(linux_compat_shm_reclaim);

    // ---- Phase 4: 虚拟内存管理器 ----
    // 接管 boot.asm 创建的 4-level 页表（恒等映射 0-4GB）
    uint64_t cr3 = 0;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    vmm_init(cr3);

    /* 把 4 GiB 以上的 RAM 也用起来。
     *
     * boot.asm 只建了 0-4 GiB 的 2 MiB 恒等映射，所以 PMM 原来把可管理
     * 物理内存钳在 4 GiB；而 QEMU 的 PCI 洞又占掉 3-4 GiB，实际只剩
     * 约 2.8 GiB 可用——给再多 -m 都没用（实测 malloc 在 2816 MiB 处
     * 崩，Chromium 多进程报 partition_alloc OOM）。
     *
     * 这里先补恒等映射，再让 PMM 放开高位页。顺序不能反：PMM 交出的页
     * 必须已经能被内核访问。 */
    {
        uint64_t phys_top = pmm_query_max_phys();
        if (phys_top > PMM_LOW_LIMIT) {
            if (vmm_identity_map_2m(PMM_LOW_LIMIT, phys_top,
                                    VMM_P | VMM_W) == 0)
                pmm_enable_high_memory(phys_top);
        }
    }

    // framebuffer 目前沿用 boot.asm 建立的纯 WB 恒等映射（graphics_init 在
    // vmm_init 之前就跑了，见上面 Phase 1）。真实硬件上这会导致画面更新
    // 依赖 CPU 缓存的不定期回写，出现数秒延迟；QEMU 等虚拟化环境通常不
    // 暴露这个问题。这里把它改成 write-combining：先重新编程 PAT，再对
    // framebuffer 覆盖的物理范围单独设置 WC（必要时拆分 boot.asm 的 2MB
    // 大页，不影响同一 2MB 区域内其余无关内存的属性）。
    pat_init();
    fb_info_t fbi;
    if (fb_get_info(&fbi) == 0 && fbi.addr) {
        uint64_t fb_phys = (uint64_t)(uintptr_t)fbi.addr;
        uint64_t fb_size = (uint64_t)fbi.pitch * fbi.height;
        vmm_set_range_wc(fb_phys, fb_size);
    }

    // ---- Phase 5: 内核堆 ----
    // 简单的 bump 分配器，128KB 静态池，用于 kmalloc/kfree
    heap_init();

    // ---- Phase 5.5: 文件系统 + 任务 + 自测 ----
    // VFS: 基于 ramfs 的内存文件系统（可选 HBFS 磁盘后端）
    // 任务: 协作式轮转调度器，最多 16 个任务
    // 自测: POSIX open/read/write/close/stat/unlink 冒烟测试
    vfs_init();
    task_init();
    int_enable();
    net_init();
    {
        extern int linux_net_stack_load(void);
        if (linux_net_stack_load() < 0)
            serial_print("[MODULE] linux-net-stack load failed\n");
    }
    /* 静态配置 IPv4（QEMU user-net 的固定约定）：
     *   guest 10.0.2.15 / 24，网关 10.0.2.2，DNS 10.0.2.3
     * 之前开机从不调用 net_configure()/net_dhcp()，所以 guest 永远没有 IP，
     * DNS 解析和 TCP 连接全部失败（Chromium 表现为
     * DNS_PROBE_FINISHED_NO_INTERNET / ERR_CONNECTION_REFUSED）。
     * 用静态地址而不是 DHCP：无需握手、不依赖 slirp 的 DHCP 服务，确定性更高。
     * 若网卡不存在或链路未就绪，net_configure 会返回 -1，这里忽略即可。 */
    {
        extern int net_configure(uint32_t ip, uint32_t netmask,
                                 uint32_t gateway, uint32_t dns);
        /* 网络字节序（与 net.c 内部一致：10.0.2.15 存成 0A 00 02 0F） */
        const uint32_t ip   = 0x0F02000Au;
        const uint32_t mask = 0x00FFFFFFu;
        const uint32_t gw   = 0x0202000Au;
        const uint32_t dns  = 0x0302000Au;
        int ncfg = net_configure(ip, mask, gw, dns);
        if (ncfg == 0) {
            serial_print("[KERN] net: ip 10.0.2.15/24 gw 10.0.2.2 dns 10.0.2.3\n");
            extern int net_ping(uint32_t ip, uint32_t timeout_ms);
            /* 网络自检：ping 之前/之后把 e1000 的接收状态打出来。
             * rx 一直是 0 时，必须区分"硬件没写描述符"和"写了但没取"。 */
            {
                extern uint32_t net_e1000_reg(uint32_t off);
                extern uint32_t net_e1000_rx0_status(void);
                serial_print("[NET-DIAG] RCTL=0x");
                { uint32_t v = net_e1000_reg(0x0100); char b[16]; int i=0;
                  const char *hx="0123456789abcdef";
                  for (int sh=28; sh>=0; sh-=4) b[i++]=hx[(v>>sh)&0xF];
                  b[i]=0; serial_print(b); }
                serial_print(" RDH=0x");
                { uint32_t v = net_e1000_reg(0x2810); char b[16]; int i=0;
                  const char *hx="0123456789abcdef";
                  for (int sh=28; sh>=0; sh-=4) b[i++]=hx[(v>>sh)&0xF];
                  b[i]=0; serial_print(b); }
                serial_print(" RDT=0x");
                { uint32_t v = net_e1000_reg(0x2818); char b[16]; int i=0;
                  const char *hx="0123456789abcdef";
                  for (int sh=28; sh>=0; sh-=4) b[i++]=hx[(v>>sh)&0xF];
                  b[i]=0; serial_print(b); }
                serial_print("\n");
            }
            /* 重试多次：硬件确认能收到帧（rx0_status 的 DD=1），
             * 但第一次 ping 常在 ARP 应答到达前就超时了（单核、软件栈）。 */
            int pong = -1;
            for (int attempt2 = 0; attempt2 < 2; attempt2++) {
                pong = net_ping(gw, 500);
                if (pong == 0) {
                    serial_print("[KERN] net: ping OK on attempt ");
                    { char b[4]; b[0]=(char)('1'+attempt2); b[1]=0; serial_print(b); }
                    serial_print("\n");
                    break;
                }
            }
            extern uint32_t net_e1000_rx0_status(void);
            serial_print("[NET-DIAG] after ping rx0_status=0x");
            { uint32_t v = net_e1000_rx0_status(); char b[16]; int i=0;
              const char *hx="0123456789abcdef";
              for (int sh=28; sh>=0; sh-=4) b[i++]=hx[(v>>sh)&0xF];
              b[i]=0; serial_print(b); }
            serial_print("\n");
            serial_print(pong == 0 ? "[KERN] net: ping 10.0.2.2 OK\n"
                                   : "[KERN] net: ping 10.0.2.2 FAIL\n");
            /* 收发计数：区分"没发出去" / "发了没回" / "回了没收到" */
            {
                const net_device_t *dev = net_primary();
                if (dev) {
                    uint64_t v[3];
                    v[0] = dev->tx_packets; v[1] = dev->rx_packets; v[2] = dev->tx_errors;
                    const char *nm[3] = { " tx=", " rx=", " txerr=" };
                    for (int k2 = 0; k2 < 3; k2++) {
                        char nb[24]; int ii = 0; uint64_t vv = v[k2];
                        if (!vv) nb[ii++] = '0';
                        else { char t[24]; int jj = 0;
                               while (vv) { t[jj++] = (char)('0' + (int)(vv % 10)); vv /= 10; }
                               while (jj) nb[ii++] = t[--jj]; }
                        nb[ii] = 0;
                        serial_print(nm[k2]); serial_print(nb);
                    }
                    serial_print("\n");
                }
            }
        } else {
            serial_print("[KERN] net: configure FAILED (no NIC or link down)\n");
        }
    }
    selftest_run();

    // 内置 HPT 软件仓库（/packages）：镜像自带的 HAX 应用，供 hpt 装卸
    extern void hpt_repo_seed_init(void);
    serial_print("[KERN] seed: hpt repo\n");
    hpt_repo_seed_init();
    serial_print("[KERN] seed: hpt repo done\n");
    extern void tcc_runtime_seed_init(void);
    serial_print("[KERN] seed: tcc headers\n");
    tcc_runtime_seed_init();
    serial_print("[KERN] seed: tcc headers done\n");

    /* Present only in HBOS_COMPAT_SMOKE images.  A normal build does not
     * bundle linux_interp, so this is an allocation-free no-op there. */
    extern int hax_seed_embedded_file(const char *, const char *);
    (void)hax_seed_embedded_file("linux_interp", "/linux_interp");
    (void)hax_seed_embedded_file(
        "linux_musl_loader", "/lib/ld-musl-x86_64.so.1");
    (void)hax_seed_embedded_file("linux_musl_loader", "/lib/libc.so");
    (void)hax_seed_embedded_file("linux_musl", "/linux_musl");
    (void)hax_seed_embedded_file(
        "linux_glibc_loader", "/lib64/ld-linux-x86-64.so.2");
    (void)hax_seed_embedded_file(
        "linux_glibc_loader", "/lib/ld-linux-x86-64.so.2");
    (void)hax_seed_embedded_file(
        "linux_glibc_libc", "/lib/x86_64-linux-gnu/libc.so.6");
    (void)hax_seed_embedded_file("linux_glibc_libc", "/lib/libc.so.6");
    (void)hax_seed_embedded_file("linux_glibc_libc", "/usr/lib/libc.so.6");
    (void)hax_seed_embedded_file("linux_glibc_libc", "/lib64/libc.so.6");
    /* glibc 运行时的其余 soname（libm/libpthread/libdl/librt/libresolv/
     * libutil/libgcc_s）。Debian 的 glib 与 Chromium 都直接 DT_NEEDED
     * 这些库；缺一个就是 "error while loading shared libraries"。 */
    {
        static const struct {
            const char *blob;
            const char *soname;
        } glibc_extras[] = {
            { "linux_glibc_libm", "libm.so.6" },
            { "linux_glibc_libpthread", "libpthread.so.0" },
            { "linux_glibc_libdl", "libdl.so.2" },
            { "linux_glibc_librt", "librt.so.1" },
            { "linux_glibc_libresolv", "libresolv.so.2" },
            { "linux_glibc_libutil", "libutil.so.1" },
            { "linux_glibc_libgcc_s", "libgcc_s.so.1" },
        };
        for (size_t i = 0; i < sizeof(glibc_extras) / sizeof(glibc_extras[0]);
             i++) {
            char path[96];
            size_t j = 0;
            const char *prefix = "/lib64/";
            while (prefix[j]) { path[j] = prefix[j]; j++; }
            const char *name = glibc_extras[i].soname;
            size_t k = 0;
            while (name[k] && j + k + 1 < sizeof(path)) {
                path[j + k] = name[k];
                k++;
            }
            path[j + k] = '\0';
            (void)hax_seed_embedded_file(glibc_extras[i].blob, path);
        }
    }
    (void)hax_seed_embedded_file("linux_glibc", "/linux_glibc");
    (void)hax_seed_embedded_file("linux_file_mmap", "/linux_file_mmap");
    (void)hax_seed_embedded_file(
        "linux_dlopen_lib", "/lib/liblinux_dlopen.so");
    (void)hax_seed_embedded_file(
        "linux_dlopen_dep_leaf", "/lib/liblinux_dep_leaf.so");
    (void)hax_seed_embedded_file(
        "linux_dlopen_dep_root", "/lib/liblinux_dep_root.so");


    // 内置 web vendor 包（/system/vue.global.prod.js）：浏览器 js.hax 管线
    // 的 Vue 运行时兜底，见 tools/genwebblob.py + web_vendor_seed.c
    extern void web_vendor_seed_init(void);
    serial_print("[KERN] seed: web vendor\n");
    web_vendor_seed_init();
    serial_print("[KERN] seed: web vendor done\n");

    /* 示例主题包写进 /themes/：让主题功能开箱可验，并给用户一份可照抄的
     * 模板（见 src/tools/theme_seed.c）。 */
    extern void theme_seed_init(void);
    serial_print("[KERN] seed: themes\n");
    theme_seed_init();
    serial_print("[KERN] seed: themes done\n");

    /* 发行版身份文件（/etc/os-release 等）。原本镜像里一个都没有，
     * fastfetch 之类的程序只能显示 unknown。详见 docs/DISTRO-IDENTITY.md */
    extern void distro_seed_init(void);
    serial_print("[KERN] seed: distro identity\n");
    distro_seed_init();
    serial_print("[KERN] seed: distro identity done\n");

    // ---- Phase 6: Shell ----
    // 注册所有内置命令（help, ls, cat, echo 等）
    // 然后进入交互式 read-eval-print 循环
    shell_init();
    tool_init_all();

    serial_print("[KERN] Shell ready\n");

    shell_run();  // 永不返回
}
