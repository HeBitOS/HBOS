#include "mouse.h"
#include "linux_input.h"
#include "../graphics/graphics.h"
#include "../usb_hid.h"
#include "../core/cpu.h"
#include "../core/io.h"
#include "../core/wait.h"
#include "../smp.h"

#include <stdbool.h>
#include <stdint.h>

#define PS2_DATA   0x60
#define PS2_STATUS 0x64
#define PS2_CMD    0x64

#define MOUSE_LEFT   0x01
#define MOUSE_RIGHT  0x02
#define MOUSE_MIDDLE 0x04

/* 1 = 严格 IntelliMouse 探测（含失败回退 + 运行时错位自检） */
#define MOUSE_ENABLE_WHEEL_PROBE 1
#define PS2_IO_TIMEOUT_MS 100U
#define PS2_RESET_TIMEOUT_MS 500U
#define PS2_MAX_STALL_SPINS 500000U

static int mouse_ready;
static int ps2_ready;
static int usb_ready;
static int mouse_backend;
static int mouse_packet_size = 3;
/**
 * @brief PS/2 初始化成功后，还没收到任何数据包的累计轮询次数
 *
 * 宽限期按"轮询次数"计算；超时后仅尝试补充初始化 USB 鼠标（不关闭 PS/2），
 * 让双后端都能独立工作，避免开机 1.2 秒未动鼠标就把 PS/2 误切走。
 */
static uint32_t ps2_silent_polls;
/** @brief PS/2 宽限期：约 1~2 秒（GUI 主循环通常每帧轮询一次） */
#define MOUSE_PS2_PROBE_POLLS 120U

/** @brief PS/2 原始队列里是否还有待解析字节 */
static int ps2_mouse_has_data(void);
static uint8_t packet[4];
static uint8_t packet_i;
/* 128 字节只有 ~32 个包：GUI 在 1080p 下画一整帧要上百毫秒（TCG），
 * 期间 IRQ 持续塞字节，队列一满就丢字节——丢字节 = 包流错位 = 乱码包。
 * 扩到 256 少丢一些，剩下的靠下面的自愈逻辑兜底。 */
#define MOUSE_RAW_Q 1024
static volatile uint8_t mouse_raw_queue[MOUSE_RAW_Q];
static volatile uint16_t mouse_raw_head = 0;
static volatile uint16_t mouse_raw_tail = 0;
static spinlock_t ps2_mouse_lock;

enum {
    MOUSE_BACKEND_NONE = 0,
    MOUSE_BACKEND_PS2,
    MOUSE_BACKEND_USB,
};

static int wait_write(void) {
    hw_deadline_t deadline = hw_deadline_start();
    for (;;) {
        if (!(io_in8(PS2_STATUS) & 0x02)) return 0;
        if (hw_deadline_expired_ms(&deadline, PS2_IO_TIMEOUT_MS,
                                   PS2_MAX_STALL_SPINS)) return -1;
        cpu_relax();
    }
}

static int wait_read(void) {
    hw_deadline_t deadline = hw_deadline_start();
    for (;;) {
        if (io_in8(PS2_STATUS) & 0x01) return 0;
        if (hw_deadline_expired_ms(&deadline, PS2_IO_TIMEOUT_MS,
                                   PS2_MAX_STALL_SPINS)) return -1;
        cpu_relax();
    }
}

static void flush_output(void) {
    for (uint32_t i = 0; i < 32 && (io_in8(PS2_STATUS) & 0x01); i++)
        (void)io_in8(PS2_DATA);
}

static int write_cmd(uint8_t cmd) {
    if (wait_write() < 0) return -1;
    io_out8(PS2_CMD, cmd);
    return 0;
}

static int write_data(uint8_t data) {
    if (wait_write() < 0) return -1;
    io_out8(PS2_DATA, data);
    return 0;
}

static int write_mouse(uint8_t data) {
    if (write_cmd(0xD4) < 0) return -1;
    return write_data(data);
}

static int read_data(uint8_t *out) {
    if (!out || wait_read() < 0) return -1;
    *out = io_in8(PS2_DATA);
    return 0;
}

static int read_ack(void) {
    uint8_t ack = 0;
    if (read_data(&ack) < 0) return -1;
    return ack == 0xFA ? 0 : -1;
}

static void restore_interrupt_state(bool was_enabled) {
    if (was_enabled) int_enable();
}

static int wait_for_byte(uint8_t expected, uint32_t timeout_ms) {
    hw_deadline_t deadline = hw_deadline_start();
    for (;;) {
        if (io_in8(PS2_STATUS) & 0x01) {
            if (io_in8(PS2_DATA) == expected) return 0;
        }
        if (hw_deadline_expired_ms(&deadline, timeout_ms,
                                   PS2_MAX_STALL_SPINS)) return -1;
        cpu_relax();
    }
}

static int ps2_mouse_init(void) {
    mouse_packet_size = 3;
    packet_i = 0;
    mouse_raw_head = 0;
    mouse_raw_tail = 0;

    /* Disable interrupts — keyboard ISR would steal our command
     * responses from port 0x60, causing timeouts. */
    bool interrupts_were_enabled = int_get_state();
    int_disable();

    /* Drain any stale bytes in the output buffer first. Otherwise the very
     * next read_data() (for the 0x20 config response) can return a leftover
     * keyboard/aux byte and we write back a corrupt controller config, leaving
     * the mouse silent. This mattered once we boot straight into the GUI with
     * no prior get_key() draining the buffer. */
    flush_output();

    /*
     * CRITICAL: clear bit 5 (aux clock) BEFORE 0xA8.
     * VirtualBox checks bit 5 when processing 0xA8 and ignores
     * the command if the clock is disabled.
     * Also set bit 1 (enable IRQ12) so mouse data stays on its
     * own interrupt line — never routed to IRQ1 / keyboard ISR.
     */
    if (write_cmd(0x20) < 0) goto fail;
    {
        uint8_t cfg = 0;
        if (read_data(&cfg) < 0) goto fail;
        uint8_t new_cfg = (cfg & (uint8_t)~0x30) | 0x03 | 0x40;
        if (new_cfg != cfg) {
            if (write_cmd(0x60) < 0) goto fail;
            if (write_data(new_cfg) < 0) goto fail;
        }
    }

    /* Now enable auxiliary port — clock is guaranteed on */
    if (write_cmd(0xA8) < 0) goto fail;
    flush_output();

    /* IntelliMouse（滚轮）探测：标准魔法序列——连续把采样率设成
     * 200/100/80，再发 Get Device ID (0xF2)。支持滚轮的鼠标看到这个序列
     * 会把设备 ID 从 0x00 改成 0x03，之后每个数据包多带一个第 4 字节
     * （滚轮增量，见下面解析循环里 packet[3] 那段——已经写好了，只是
     * mouse_packet_size 一直停在 3，从没触发过）。任何一步失败就放弃，
     * 退回原来的 3 字节协议，不影响现有的移动/按键。 */
    /* 滚轮探测暂时关闭：那串 200/100/80 魔法序列一旦发出去，设备就进入
     * 4 字节包模式；只要 ID 读取失败/时序抖动（TCG 下常见），就会出现
     * "设备 4 字节 / 解析 3 字节"（X 锁死）或反向错位（Y 读到 flags 字节
     * 0x08，取反后恒为负 → 指针被顶在屏幕上边缘）。
     * 关掉它 → 设备固定在 3 字节默认模式，与解析一致，X/Y 都正常。
     * 需要滚轮时把这里改成 1，并确保 ID 读取成功率为 100%。 */
#if MOUSE_ENABLE_WHEEL_PROBE
    /* 严格的 IntelliMouse 探测（顺序照 Linux psmouse）：
     *   0xF5 关上报 → 0xF3 200/100/80 → 0xF2 取 ID → 只认 0x03/0x04
     * 任何一步失败/ID 不认，就用 0xF6(set defaults) 把设备拉回 3 字节。
     * 切模式后必须清空队列与解析状态，否则残留字节会和新包长混在一起
     * —— 这正是"X 锁死 / 指针贴顶边"的来源。 */
    mouse_packet_size = 3;
    (void)write_mouse(0xF5);
    (void)read_ack();
    flush_output();
    {
        uint8_t rates[3] = {200, 100, 80};
        int ok = 1;
        int wheel = 0;
        for (int i = 0; i < 3 && ok; i++) {
            if (write_mouse(0xF3) < 0 || read_ack() < 0) ok = 0;
            else if (write_mouse(rates[i]) < 0 || read_ack() < 0) ok = 0;
        }
        if (ok && write_mouse(0xF2) == 0 && read_ack() == 0) {
            uint8_t id = 0xFF;
            if (read_data(&id) == 0 && (id == 0x03 || id == 0x04)) wheel = 1;
        }
        if (!wheel) {
            (void)write_mouse(0xF6);
            (void)read_ack();
        }
        mouse_packet_size = wheel ? 4 : 3;
    }
    flush_output();
    packet_i = 0;
    mouse_raw_head = 0;
    mouse_raw_tail = 0;
#else
    mouse_packet_size = 3;
#endif

    /* Enable data reporting */
    for (int attempt = 0; attempt < 4; attempt++) {
        flush_output();
        if (write_mouse(0xF4) == 0 && read_ack() == 0) {
            packet_i = 0;
            mouse_raw_head = 0;
            mouse_raw_tail = 0;
            /* Unmask the cascade (IRQ2 on the master) and IRQ12 (mouse) on the
             * slave PIC so mouse bytes are captured by the IRQ handler into the
             * raw queue. Only IRQ1 (keyboard) was unmasked before, so the mouse
             * ran on polling alone — fine for slow motion but the GUI loop can't
             * poll the 1-byte i8042 buffer fast enough for a real mouse's byte
             * stream, dropping bytes and desyncing packets (cursor freezes after
             * the first move). */
            io_out8(0x21, (uint8_t)(io_in8(0x21) & ~0x04)); /* IRQ2 */
            io_out8(0xA1, (uint8_t)(io_in8(0xA1) & ~0x10)); /* IRQ12 */
            restore_interrupt_state(interrupts_were_enabled);
            return 0;
        }
        /* 0xF4 failed — reset mouse and retry */
        flush_output();
        if (write_mouse(0xFF) < 0) continue;
        /* ACK 后等待设备自检通过；忽略途中其它响应字节。 */
        (void)wait_for_byte(0xAA, PS2_RESET_TIMEOUT_MS);
        /* Drain device ID byte */
        if (wait_read() == 0) (void)io_in8(PS2_DATA);
    }

fail:
    restore_interrupt_state(interrupts_were_enabled);
    return -1;
}

static volatile uint32_t mouse_init_busy;

int mouse_init(void) {
    while (__atomic_exchange_n(&mouse_init_busy, 1, __ATOMIC_ACQUIRE) != 0)
        cpu_relax();

    if (!mouse_ready) {
        ps2_ready = 0;
        usb_ready = 0;
        ps2_silent_polls = 0;
    }

    if (!ps2_ready && ps2_mouse_init() == 0)
        ps2_ready = 1;
    if (!usb_ready && usb_mouse_init() == 0)
        usb_ready = 1;

    if (ps2_ready && usb_ready)
        mouse_backend = MOUSE_BACKEND_PS2; /* compatible enum; backend_name reports ps2+usb */
    else if (ps2_ready)
        mouse_backend = MOUSE_BACKEND_PS2;
    else if (usb_ready)
        mouse_backend = MOUSE_BACKEND_USB;
    else
        mouse_backend = MOUSE_BACKEND_NONE;

    int ready = (ps2_ready || usb_ready) ? 1 : 0;
    __atomic_store_n(&mouse_ready, ready, __ATOMIC_RELEASE);
    __atomic_store_n(&mouse_init_busy, 0, __ATOMIC_RELEASE);
    return ready ? 0 : -1;
}

void mouse_shutdown(void) {
    if (!mouse_ready) return;
    if (ps2_ready) {
        (void)write_mouse(0xF5);
        (void)read_ack();
        flush_output();
    }
    __atomic_store_n(&mouse_ready, 0, __ATOMIC_RELEASE);
    ps2_ready = 0;
    usb_ready = 0;
    mouse_backend = MOUSE_BACKEND_NONE;
    packet_i = 0;
}

extern void kb_clear_modifiers(void);



void ps2_mouse_enqueue_byte(uint8_t b) {
    uint64_t flags;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
    spinlock_acquire(&ps2_mouse_lock);
    uint16_t next = (uint16_t)((mouse_raw_head + 1) & (MOUSE_RAW_Q - 1));
    if (next != mouse_raw_tail) {
        mouse_raw_queue[mouse_raw_head] = b;
        mouse_raw_head = next;
    }
    spinlock_release(&ps2_mouse_lock);
    if (flags & 0x200) __asm__ volatile("sti" ::: "memory");
}

static int ps2_mouse_dequeue_byte(void) {
    uint64_t flags;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
    spinlock_acquire(&ps2_mouse_lock);
    int res = -1;
    if (mouse_raw_tail != mouse_raw_head) {
        res = mouse_raw_queue[mouse_raw_tail];
        mouse_raw_tail = (uint16_t)((mouse_raw_tail + 1) & (MOUSE_RAW_Q - 1));
    }
    spinlock_release(&ps2_mouse_lock);
    if (flags & 0x200) __asm__ volatile("sti" ::: "memory");
    return res;
}

/** @brief PS/2 原始队列里是否还有待解析字节（宽限期判定用） */
static int ps2_mouse_has_data(void) {
    return mouse_raw_tail != mouse_raw_head;
}

/* 每个鼠标包对应一个事件。PS/2 与 USB 各自独立拥有 64 槽带锁事件环：
 * 1) PIT IRQ0 的 mouse_drain_irq() 只调用 *_pump* 往环里入队并同步注入 evdev，
 *    不再偷吃并丢弃原生 GUI 待读取的 mouse_poll() 事件；
 * 2) 队列满时淘汰最旧事件（前进 tail），确保最新的移动与按键绝不丢失。 */
#define MOUSE_EVENT_Q 64

typedef struct {
    mouse_event_t buf[MOUSE_EVENT_Q];
    uint8_t head;
    uint8_t tail;
    spinlock_t lock;
    int last_buttons;
} mouse_queue_t;

static mouse_queue_t ps2_queue;
static mouse_queue_t usb_queue;

static void mouse_queue_push(mouse_queue_t *q, int dx, int dy, int dz,
                             int buttons) {
    uint64_t flags;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
    spinlock_acquire(&q->lock);
    uint8_t next = (uint8_t)((q->head + 1) & (MOUSE_EVENT_Q - 1));
    if (next == q->tail)
        q->tail = (uint8_t)((q->tail + 1) & (MOUSE_EVENT_Q - 1));
    q->buf[q->head].dx = dx;
    q->buf[q->head].dy = dy;
    q->buf[q->head].dz = dz;
    q->buf[q->head].buttons = (uint8_t)(buttons & 0x07);
    q->head = next;
    spinlock_release(&q->lock);
    if (flags & 0x200) __asm__ volatile("sti" ::: "memory");
}

static int mouse_queue_pop(mouse_queue_t *q, mouse_event_t *ev) {
    uint64_t flags;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) :: "memory");
    spinlock_acquire(&q->lock);
    int got = 0;
    int edge_changed = 0;
    if (q->tail != q->head) {
        *ev = q->buf[q->tail];
        q->tail = (uint8_t)((q->tail + 1) & (MOUSE_EVENT_Q - 1));
        if ((int)ev->buttons != q->last_buttons) {
            q->last_buttons = (int)ev->buttons;
            edge_changed = 1;
        }
        got = 1;
    }
    spinlock_release(&q->lock);
    if (flags & 0x200) __asm__ volatile("sti" ::: "memory");
    if (edge_changed) kb_clear_modifiers();
    return got;
}

/* ── 包流自愈 ─────────────────────────────────────────────────
 * 正常对齐时，每个包的首字节一定是 flags（bit3 恒为 1），被同步检查
 * 跳过的字节应该非常少。一旦"包长和设备实际包长不一致"（滚轮探测
 * 半途失败：设备进了 wheel 模式发 4 字节，我们却按 3 字节收，或相反），
 * 流会每包漂移 1 字节：X 的位置读到的变成近似常数，真正的 X 位移跑到
 * Y 的位置上——表现就是"只能沿 Y 移动，X 锁死"。
 * 跳过数超过完整包数就把包长翻过来重试，几帧内自动恢复。 */
static uint32_t sync_skips, sync_oks;

static void ps2_resync_check(void) {
    uint32_t total = sync_skips + sync_oks;
    if (total < 96) return;
    if (sync_skips > sync_oks) {
        mouse_packet_size = (mouse_packet_size == 3) ? 4 : 3;
        packet_i = 0;
    }
    sync_skips = 0;
    sync_oks = 0;
}

static volatile uint32_t ps2_pump_busy;
static volatile uint32_t usb_pump_busy;

static void ps2_mouse_pump_raw(void) {
    if (!ps2_ready) return;
    if (__atomic_exchange_n(&ps2_pump_busy, 1, __ATOMIC_ACQUIRE) != 0) return;

    while (1) {
        int queued = ps2_mouse_dequeue_byte();
        int have_byte = 0;
        uint8_t b = 0;
        if (queued >= 0) {
            b = (uint8_t)queued;
            have_byte = 1;
        } else {
            /* Fallback if no queued bytes (e.g. IRQ12 unavailable): poll the
             * physical port. With IRQ12 unmasked the ISR fills the queue and
             * this rarely runs. */
            bool interrupts_were_enabled = int_get_state();
            int_disable();
            if (io_in8(PS2_STATUS) & 0x01) {
                uint8_t status = io_in8(PS2_STATUS);
                if (status & 0x20) {
                    b = io_in8(PS2_DATA);
                    have_byte = 1;
                }
            }
            restore_interrupt_state(interrupts_were_enabled);
        }
        if (!have_byte) break;

        if (packet_i == 0 && !(b & 0x08)) {
            sync_skips++;
            ps2_resync_check();
            continue;
        }
        packet[packet_i++] = b;
        if (packet_i < mouse_packet_size) continue;

        packet_i = 0;
        sync_oks++;
        ps2_resync_check();
        int x = (int)packet[1];
        int y = (int)packet[2];
        if (packet[0] & 0x10) x -= 256;
        if (packet[0] & 0x20) y -= 256;
        if (packet[0] & 0xC0) {
            /* X/Y 溢出位：整包丢弃，避免锁死单轴。 */
            continue;
        }
        int z = 0;
        if (mouse_packet_size == 4) {
            z = (int)(packet[3] & 0x0F);
            if (z & 0x08) z -= 16;
        }
        /* 运行时错位自检：设备是 3 字节却按 4 字节解析时退回 3 字节。 */
        {
            static int last_z, z_stuck;
            if (mouse_packet_size == 4 && z != 0 && z == last_z) {
                if (++z_stuck >= 24) {
                    mouse_packet_size = 3;
                    packet_i = 0;
                    z_stuck = 0;
                }
            } else {
                z_stuck = 0;
            }
            last_z = z;
        }
        /* 原子注入 evdev（/dev/input/event1）供 KDE/Wayland 使用，并同时
         * 压入 ps2_queue 供原生 HBOS GUI 读取——两条消费路径互不抢占。 */
        {
            extern int evdev_inject_mouse_frame(uint32_t dev, int32_t dx,
                                                int32_t dy, int32_t wheel,
                                                uint32_t buttons);
            (void)evdev_inject_mouse_frame(1, x, -y, -z,
                                           (uint32_t)(packet[0] & 0x07));
        }
        mouse_queue_push(&ps2_queue, x, -y, -z, (int)(packet[0] & 0x07));
    }

    __atomic_store_n(&ps2_pump_busy, 0, __ATOMIC_RELEASE);
}

static int ps2_mouse_poll(mouse_event_t *ev) {
    ps2_mouse_pump_raw();
    return mouse_queue_pop(&ps2_queue, ev);
}

void mouse_inject_external(int dx, int dy, int dz, uint32_t buttons) {
    mouse_queue_push(&usb_queue, dx, dy, dz,
                     (int)(buttons & (MOUSE_LEFT | MOUSE_RIGHT | MOUSE_MIDDLE)));
}

static void usb_mouse_pump(void) {
    static uint32_t last_usb_buttons[HID_MAX_DEVICES];
    static int usb_abs_seeded[HID_MAX_DEVICES];
    static int32_t usb_abs_last_x[HID_MAX_DEVICES];
    static int32_t usb_abs_last_y[HID_MAX_DEVICES];
    if (!usb_ready) return;
    if (__atomic_exchange_n(&usb_pump_busy, 1, __ATOMIC_ACQUIRE) != 0) return;

    hid_mouse_report_t report;
    if (usb_mouse_get_report(&report) == 0) {
        int di = (report.dev_index >= 0 && report.dev_index < HID_MAX_DEVICES)
                     ? report.dev_index : 0;
        int dx = report.dx;
        int dy = report.dy;
        if (report.is_abs) {
            uint32_t fb_w = 1280U, fb_h = 800U;
            fb_info_t fb;
            if (fb_get_info(&fb) == 0 && fb.width > 0 && fb.height > 0) {
                fb_w = (uint32_t)fb.width;
                fb_h = (uint32_t)fb.height;
            }
            if (linux_input_abs_to_rel_delta(
                    report.dx, report.dy,
                    report.abs_min_x, report.abs_max_x,
                    report.abs_min_y, report.abs_max_y,
                    fb_w, fb_h, &usb_abs_seeded[di],
                    &usb_abs_last_x[di], &usb_abs_last_y[di],
                    &dx, &dy) < 0) {
                dx = 0;
                dy = 0;
            }
        }
        if (!(dx == 0 && dy == 0 && report.dz == 0 &&
              report.buttons == last_usb_buttons[di])) {
            last_usb_buttons[di] = report.buttons;
            if (report.is_abs) {
                extern int evdev_inject_abs_frame(uint32_t dev, int32_t abs_x,
                                                  int32_t abs_y, int32_t max_x,
                                                  int32_t max_y, int32_t wheel,
                                                  uint32_t buttons);
                int32_t rx = report.abs_max_x > report.abs_min_x
                    ? (report.abs_max_x - report.abs_min_x) : 32767;
                int32_t ry = report.abs_max_y > report.abs_min_y
                    ? (report.abs_max_y - report.abs_min_y) : 32767;
                (void)evdev_inject_abs_frame(1, report.dx - report.abs_min_x,
                                             report.dy - report.abs_min_y, rx, ry,
                                             report.dz,
                                             (uint32_t)(report.buttons & 0x07));
            } else {
                extern int evdev_inject_mouse_frame(uint32_t dev, int32_t dx,
                                                    int32_t dy, int32_t wheel,
                                                    uint32_t buttons);
                (void)evdev_inject_mouse_frame(1, dx, dy, report.dz,
                                               (uint32_t)(report.buttons & 0x07));
            }
            mouse_queue_push(&usb_queue, dx, dy, report.dz,
                             (int)(report.buttons &
                                   (MOUSE_LEFT | MOUSE_RIGHT | MOUSE_MIDDLE)));
        }
    }

    __atomic_store_n(&usb_pump_busy, 0, __ATOMIC_RELEASE);
}

/**
 * @brief USB 后端取一次鼠标事件
 */
static int usb_mouse_poll(mouse_event_t *ev) {
    usb_mouse_pump();
    return mouse_queue_pop(&usb_queue, ev);
}

/**
 * @brief 定时器侧排空鼠标原始字节并解析，同步注入 evdev 与本地事件环
 *
 * 不在 IRQ0（IF=0）上下文内调用 mouse_init()，也不再调用 mouse_poll(&ev)
 * 把原生 GUI 的事件偷走丢弃。
 */
static volatile uint32_t mouse_drain_busy;

void mouse_drain_irq(void) {
    if (!__atomic_load_n(&mouse_ready, __ATOMIC_ACQUIRE))
        return;
    if (__atomic_exchange_n(&mouse_drain_busy, 1, __ATOMIC_ACQUIRE) != 0)
        return;
    if (ps2_ready) ps2_mouse_pump_raw();
    if (usb_ready) usb_mouse_pump();
    __atomic_store_n(&mouse_drain_busy, 0, __ATOMIC_RELEASE);
}

int mouse_poll(mouse_event_t *ev) {
    if (!__atomic_load_n(&mouse_ready, __ATOMIC_ACQUIRE) || !ev) return 0;
    if (ps2_ready) {
        if (ps2_mouse_poll(ev)) {
            ps2_silent_polls = 0;
            return 1;
        }
        if (ps2_mouse_has_data()) {
            ps2_silent_polls = 0;
        } else if (!usb_ready) {
            if (ps2_silent_polls < MOUSE_PS2_PROBE_POLLS) {
                ps2_silent_polls++;
            } else {
                ps2_silent_polls = 0;
                if (usb_mouse_init() == 0)
                    usb_ready = 1; /* 仅补充启用 USB，绝不关闭 PS/2 */
            }
        }
    }
    if (usb_ready && usb_mouse_poll(ev))
        return 1;
    return 0;
}

int mouse_is_ready(void) {
    return mouse_ready;
}

const char *mouse_backend_name(void) {
    if (ps2_ready && usb_ready) return "ps2+usb";
    if (ps2_ready) return "ps2";
    if (usb_ready) return "usb-hid";
    return "none";
}
