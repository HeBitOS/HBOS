#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdarg.h>

#include "../fcntl.h"
#include "../version.h"
#include "../core/task.h"
#include "../graphics/graphics.h"
#include "../unistd.h"
#include "../user/app.h"
#include "../user/hax_app.h"
#include "../vfs.h"
#include "../fs.h"
#include "../boot_profile.h"
#include "../usb_hid.h"
#include "shell.h"

static int strcmp(const char *s1, const char *s2) {
    while (*s1 && *s1 == *s2) { s1++; s2++; }
    return *(unsigned char *)s1 - *(unsigned char *)s2;
}
static void strcpy(char *dest, const char *src) {
    while (*src) *dest++ = *src++;
    *dest = 0;
}
static void copy_line(char *dest, const char *src, int max_len) {
    int i = 0;
    if (max_len <= 0) return;
    while (src[i] && i < max_len - 1) {
        dest[i] = src[i];
        i++;
    }
    dest[i] = 0;
}

#define MAX_COMMANDS 128
static const command_t *cmd_registry[MAX_COMMANDS];
static uint32_t cmd_count = 0;

static const char *group_names[CMD_GROUP_COUNT] = {
    [CMD_GROUP_SYSTEM]   = "System",
    [CMD_GROUP_FILE]     = "File",
    [CMD_GROUP_GRAPHICS] = "Graphics",
    [CMD_GROUP_DEBUG]    = "Debug",
    [CMD_GROUP_USER]     = "User",
};

void cmd_register(const command_t *cmd) {
    if (cmd_count >= MAX_COMMANDS) return;
    cmd_registry[cmd_count++] = cmd;
}
void cmd_register_multiple(const command_t *cmds[]) {
    for (int i = 0; cmds[i] != NULL; i++) cmd_register(cmds[i]);
}
const command_t **cmd_get_list(void) { return cmd_registry; }
uint32_t cmd_get_count(void) { return cmd_count; }
const char *cmd_get_group_name(int g) {
    if (g >= 0 && g < CMD_GROUP_COUNT) return group_names[g];
    return "Unknown";
}

#define MAX_ARGS 64
static int parse_line(char *line, char **argv, int max_args) {
    int argc = 0;
    char *src = line;
    char *dst = line;
    while (*src && argc < max_args) {
        while (*src == ' ' || *src == '\t') src++;
        if (!*src) break;
        argv[argc++] = dst;
        char quote = 0;
        while (*src) {
            char c = *src;
            if (!quote && (c == ' ' || c == '\t')) break;
            if (c == '"' || c == '\'') {
                if (!quote) { quote = c; src++; continue; }
                if (c == quote) { quote = 0; src++; continue; }
            }
            *dst++ = *src++;
        }
        if (*src) { *dst++ = '\0'; src++; }
        else *dst = '\0';
    }
    *dst = '\0';
    return argc;
}

int get_key(void);
void task_yield(void);
// ============================================================
// Keyboard driver — PS/2 scancode set 1
// ============================================================
#define KEY_UP      0x100
#define KEY_DOWN    0x101
#define KEY_LEFT    0x102
#define KEY_RIGHT   0x103
#define KEY_PGUP    0x104
#define KEY_PGDWN   0x105
#define KEY_HOME    0x106
#define KEY_END     0x107
#define KEY_INSERT  0x108
#define KEY_DELETE  0x109
#define KEY_F1      0x10A
#define KEY_F2      0x10B
#define KEY_F3      0x10C
#define KEY_F4      0x10D
#define KEY_F5      0x10E
#define KEY_F6      0x10F
#define KEY_SHIFT_UP    0x110
#define KEY_SHIFT_DOWN  0x111
#define KEY_SHIFT_LEFT  0x112
#define KEY_SHIFT_RIGHT 0x113
#define KEY_F9          0x114
#define KEY_F7          0x115
#define KEY_F8          0x116
static int shift_pressed = 0, caps_lock = 0, num_lock = 1;

static inline uint8_t inb(uint16_t port) {
    uint8_t ret; __asm__ volatile ("inb %1, %0" : "=a"(ret) : "Nd"(port)); return ret;
}
static inline void outb(uint16_t port, uint8_t val) {
    __asm__ volatile ("outb %0, %1" : : "a"(val), "Nd"(port));
}

int serial_get_key(void) {
    static int serial_checked = 0;
    static bool serial_present = false;

    if (!serial_checked) {
        // Test Scratch Register (offset 7)
        outb(0x3F8 + 7, 0xAE);
        if (inb(0x3F8 + 7) == 0xAE) {
            outb(0x3F8 + 7, 0x55);
            if (inb(0x3F8 + 7) == 0x55) {
                serial_present = true;
            }
        }
        serial_checked = 1;
    }

    if (!serial_present) return 0;
    if (inb(0x3F8 + 5) == 0xFF) return 0;

    if (!(inb(0x3F8 + 5) & 1)) return 0;
    uint8_t c = inb(0x3F8);
    if (c == '\r') return '\n';
    if (c == 0x7F) return '\b';
    return c;
}

/* ── ISR-driven keyboard scancode ring buffer ─────────────── */
static volatile uint8_t kb_raw_queue[64];
static volatile uint8_t kb_raw_head;
static volatile uint8_t kb_raw_tail;
static int kb_initialized;
void int_enable(void);
void int_disable(void);

void kb_irq_enqueue_scancode(uint8_t sc) {
    /* 同时把按键注入 evdev（/dev/input/event0）。
     *
     * 之前 `evdev_inject_key()` 在整个内核里**零调用**，所以 event0 的
     * 事件队列永远是空的：Wayland 服务端 hbos_wl_fb 读不到任何按键，
     * KDE 里键盘完全没反应（实测 `HBOS_WL_FB_KEY` 计数为 0）。
     * 控制台/开机菜单走的是下面这个原始扫描码环形缓冲，所以它们一直是好的。
     *
     * 映射：set1 扫描码去掉 break 位就是 Linux evdev 键码
     * （0x1E -> KEY_A=30）；0xE0 前缀表示扩展键，这里做粗映射。 */
    {
        static uint8_t extended;
        extern int evdev_inject_key(uint32_t dev, uint16_t code, int32_t value);
        if (sc == 0xE0) {
            extended = 1;
        } else if (sc != 0xE1) {
            uint16_t code = (uint16_t)(sc & 0x7F);
            if (extended) code = (uint16_t)(code + 0x60);
            (void)evdev_inject_key(0, code, (sc & 0x80) ? 0 : 1);
            extended = 0;
        }
    }

    uint8_t next = (uint8_t)((kb_raw_head + 1) & 63);
    if (next == kb_raw_tail) return;
    kb_raw_queue[kb_raw_head] = sc;
    kb_raw_head = next;
}

static int kb_raw_dequeue(void) {
    if (kb_raw_tail == kb_raw_head) return -1;
    uint8_t sc = kb_raw_queue[kb_raw_tail];
    kb_raw_tail = (uint8_t)((kb_raw_tail + 1) & 63);
    return sc;
}

static bool kb_wait_input_clear(void);
static bool kb_wait_output_full(void);
static bool kb_read_ack(void);

static bool is_uefi_boot(void) {
    extern void *g_mbi;
    if (!g_mbi) return false;
    uint32_t total = *(uint32_t *)g_mbi;
    uintptr_t addr = (uintptr_t)g_mbi + 8;
    while (addr < (uintptr_t)g_mbi + total) {
        struct {
            uint32_t type;
            uint32_t size;
        } *tag = (void *)addr;
        if (tag->type == 0 && tag->size == 8) break;
        if (tag->type == 11 || tag->type == 12) return true;
        addr = (addr + tag->size + 7) & ~7ULL;
    }
    return false;
}

static void kb_controller_init(void) {
    /* Unmask IRQ1 on PIC */
    outb(0x21, (uint8_t)(inb(0x21) & ~0x02));

    int_disable();
    for (int i = 0; i < 10 && (inb(0x64) & 1); i++) (void)inb(0x60);
    
    if (kb_wait_input_clear()) {
        outb(0x64, 0x20); // Read config byte command
        if (kb_wait_output_full()) {
            uint8_t cfg = inb(0x60);
            uint8_t new_cfg = (cfg & (uint8_t)~0x10) | 0x01 | 0x40;
            if (new_cfg != cfg) {
                if (kb_wait_input_clear()) {
                    outb(0x64, 0x60); // Write config byte command
                    if (kb_wait_input_clear()) {
                        outb(0x60, new_cfg);
                    }
                }
            }
        }
    }

    /* Only run late re-initialization (enable keyboard port and scanning device) for UEFI boot mode.
     * BIOS bootloaders (like GRUB/Limine-BIOS) already configured the keyboard,
     * and sending late AE/F4 commands breaks VirtualBox, VMware, and some physical hardware.
     */
    if (!is_uefi_boot()) {
        int_enable();
        return;
    }

    /* Enable keyboard port */
    if (kb_wait_input_clear()) {
        outb(0x64, 0xAE);
    }

    /* Enable scanning on keyboard device */
    if (kb_wait_input_clear()) {
        outb(0x60, 0xF4);
        (void)kb_read_ack();
    }

    int_enable();
}

static void kb_init(void) {
    if (kb_initialized) return;
    kb_controller_init();
    (void)usb_kbd_init();
    int_enable();
    kb_initialized = 1;
}

static bool kb_wait_input_clear(void) {
    int timeout = 100000;
    while ((inb(0x64) & 2) && --timeout);
    return timeout > 0;
}

static bool kb_wait_output_full(void) {
    int timeout = 100000;
    while (!(inb(0x64) & 1) && --timeout);
    return timeout > 0;
}

static bool kb_read_ack(void) {
    if (!kb_wait_output_full()) return false;
    uint8_t ack = inb(0x60);
    return ack == 0xFA;
}

static void kb_set_leds(void) {
    uint8_t leds = 0;
    if (caps_lock) leds |= 4;
    if (num_lock)  leds |= 2;

    int_disable();
    if (kb_wait_input_clear()) {
        outb(0x60, 0xED);  // Set LEDs command
        (void)kb_read_ack();
    }
    if (kb_wait_input_clear()) {
        outb(0x60, leds);  // LED data byte
        (void)kb_read_ack();
    }
    int_enable();
}

static const char scancode_map[128] = {0,0,'1','2','3','4','5','6','7','8','9','0','-','=','\b',0,'q','w','e','r','t','y','u','i','o','p','[',']','\n',0,'a','s','d','f','g','h','j','k','l',';','\'','`',0,'\\','z','x','c','v','b','n','m',',','.','/',0,'*',0,' '};
static const char shift_map[128] = {0,0,'!','@','#','$','%','^','&','*','(',')','_','+','\b',0,'Q','W','E','R','T','Y','U','I','O','P','{','}','\n',0,'A','S','D','F','G','H','J','K','L',':','"','~',0,'|','Z','X','C','V','B','N','M','<','>','?',0,'*',0,' '};
static int ctrl_pressed = 0; /**< Ctrl键状态 */
static int alt_pressed = 0;  /**< Alt键状态（左/右） */
static int super_pressed = 0;/**< Super/Win 键状态 */
static int ext_scancode = 0;

void kb_clear_modifiers(void) {
    ctrl_pressed = 0;
    alt_pressed = 0;
    super_pressed = 0;
    shift_pressed = 0;
    ext_scancode = 0;
}

int kb_alt_pressed(void) {
    return alt_pressed;
}

int kb_super_pressed(void) {
    return super_pressed;
}

int kb_ctrl_pressed(void) {
    return ctrl_pressed;
}

int kb_input_ready(void) {
    if (inb(0x3F8 + 5) != 0xFF && (inb(0x3F8 + 5) & 1)) return 1;
    if (kb_raw_tail != kb_raw_head) return 1;
    if ((inb(0x64) & 0x21) == 0x01) return 1;
    return 0;
}

int kb_poll_key(void) {
    if (!kb_initialized) kb_init();

    int serial_key = serial_get_key();
    if (serial_key) return serial_key;
    int usb_key = usb_kbd_getc();
    if (usb_key) return usb_key;

    /* Check ISR ring buffer first */
    int queued = kb_raw_dequeue();
    uint8_t sc = 0;
    if (queued >= 0) {
        sc = (uint8_t)queued;
    } else {
        /* Direct port read — disable IRQs so ISR can't steal byte */
        int_disable();
        if (inb(0x64) & 1) {
            uint8_t st = inb(0x64);
            if (!(st & 0x20)) {
                sc = inb(0x60);
            } else {
                uint8_t mouse_byte = inb(0x60);
                extern void ps2_mouse_enqueue_byte(uint8_t b);
                ps2_mouse_enqueue_byte(mouse_byte);
            }
        }
        int_enable();
        if (sc == 0) return 0;
    }
    if (sc == 0xFA || sc == 0xFE) return 0;
    if (sc == 0xE0) {
        ext_scancode = 1;
        return 0;
    }
    if (ext_scancode) {
        ext_scancode = 0;
        if (sc == 0xDB || sc == 0xDC) { super_pressed = 0; return 0; }
        if (sc == 0xB8) { alt_pressed = 0; return 0; }
        if (sc & 0x80) return 0;
        if (sc == 0x38) { alt_pressed = 1; return 0; }  /* 右 Alt（E0 38） */
        if (sc == 0x5B || sc == 0x5C) { super_pressed = 1; return KB_KEY_SUPER; } /* Win / Super */
        if (sc == 0x47) return KEY_HOME;
        if (sc == 0x48) return shift_pressed ? KEY_SHIFT_UP    : KEY_UP;
        if (sc == 0x4F) return KEY_END;
        if (sc == 0x50) return shift_pressed ? KEY_SHIFT_DOWN  : KEY_DOWN;
        if (sc == 0x4B) return shift_pressed ? KEY_SHIFT_LEFT  : KEY_LEFT;
        if (sc == 0x4D) return shift_pressed ? KEY_SHIFT_RIGHT : KEY_RIGHT;
        if (sc == 0x49) return KEY_PGUP;
        if (sc == 0x51) return KEY_PGDWN;
        if (sc == 0x52) return KEY_INSERT;
        if (sc == 0x53) return KEY_DELETE;
        return 0;
    }
    if (sc == 0x2A || sc == 0x36) { shift_pressed = 1; return 0; }
    if (sc == 0xAA || sc == 0xB6) { shift_pressed = 0; return 0; }
    if (sc == 0x1D) { ctrl_pressed = 1; return 0; }
    if (sc == 0x9D) { ctrl_pressed = 0; return 0; }
    if (sc == 0x38) { alt_pressed = 1; return 0; }     /* 左 Alt */
    if (sc == 0xB8) { alt_pressed = 0; return 0; }     /* Alt 释放 */
    if (sc == 0x3A) { caps_lock = !caps_lock; kb_set_leds(); return 0; }
    if (sc == 0x45) { num_lock = !num_lock; kb_set_leds(); return 0; }
    if (sc & 0x80) return 0;

    if (sc >= 0x47 && sc <= 0x53) {
        if (num_lock) {
            static const char numpad_map[13] = {
                '7','8','9','-','4','5','6','+','1','2','3','0','.'
            };
            return numpad_map[sc - 0x47];
        }
        switch (sc) {
            case 0x47: return KEY_HOME;
            case 0x48: return KEY_UP;
            case 0x49: return KEY_PGUP;
            case 0x4A: return '-';
            case 0x4B: return KEY_LEFT;
            case 0x4C: return 0;
            case 0x4D: return KEY_RIGHT;
            case 0x4E: return '+';
            case 0x4F: return KEY_END;
            case 0x50: return KEY_DOWN;
            case 0x51: return KEY_PGDWN;
            case 0x52: return KEY_INSERT;
            case 0x53: return KEY_DELETE;
        }
    }
    if (sc == 0x01) {
        ctrl_pressed = 0;
        alt_pressed = 0;
        shift_pressed = 0;
        ext_scancode = 0;
        return 27;
    }
    if (sc == 0x0F) return '\t';
    if (sc == 0x3B) return KEY_F1;
    if (sc == 0x3C) return KEY_F2;
    if (sc == 0x3D) return KEY_F3;
    if (sc == 0x3E) return KEY_F4;
    if (sc == 0x3F) return KEY_F5;
    if (sc == 0x40) return KEY_F6;
    if (sc == 0x41) return KEY_F7;
    if (sc == 0x42) return KEY_F8;
    if (sc == 0x43) return KEY_F9;
    if (sc < 128) {
        char c = scancode_map[sc];
        if (c == 0) return 0;
        if (ctrl_pressed && c >= 'a' && c <= 'z') {
            return (char)(c - 'a' + 1);
        }
        if (c >= 'a' && c <= 'z') {
            if (shift_pressed ^ caps_lock) c = c - 'a' + 'A';
        } else if (shift_pressed) {
            c = shift_map[sc];
        }
        return c;
    }
    return 0;
}

int get_key(void) {
    while (1) {
        console_cursor_blink();
        int key = kb_poll_key();
        if (key) return key;
        task_yield();
    }
}

// ============================================================
// History
// ============================================================
#define HIST_SIZE 64
#define CMD_BUF_SIZE 256
static char history[HIST_SIZE][CMD_BUF_SIZE];
static int hist_count = 0, hist_idx = 0;

static void save_history(const char *cmd) {
    if (cmd[0] == '\0') return;
    if (hist_count < HIST_SIZE) { strcpy(history[hist_count], cmd); hist_count++; }
    else { for (int i = 1; i < HIST_SIZE; i++) strcpy(history[i-1], history[i]); strcpy(history[HIST_SIZE-1], cmd); }
    hist_idx = hist_count;
}

const char **cmd_get_history(void) { return (const char **)history; }
int cmd_get_history_count(void) { return hist_count; }
void cmd_clear_history(void) { hist_count = 0; hist_idx = 0; }

#define MAX_EXTERNAL_COMMANDS 32
static command_t ext_cmds[MAX_EXTERNAL_COMMANDS];
static uint32_t ext_cmd_count = 0;

/* External API for applications */
void cmd_register_external(const char *name, const char *desc,
                           void (*handler)(int argc, char **argv)) {
    if (!name || !handler || ext_cmd_count >= MAX_EXTERNAL_COMMANDS) return;

    command_t *cmd = &ext_cmds[ext_cmd_count++];
    cmd->name = name;
    cmd->group = CMD_GROUP_USER;
    cmd->description = desc ? desc : "External command";
    cmd->usage = name;
    cmd->handler = handler;
    cmd_register(cmd);
}

int kb_get_key(void) { return get_key(); }
bool kb_is_numlock(void) { return num_lock; }

typedef struct {
    int std_fd;
    int active;
    int saved_used;
    vfs_node_t *saved_node;
    uint32_t saved_offset;
    int saved_flags;
} shell_fd_save_t;

static int shell_bind_stdio(int std_fd, int file_fd, shell_fd_save_t *save) {
    task_t *task = task_current();
    if (!task || !save || std_fd < 0 || std_fd >= POSIX_MAX_FDS ||
        file_fd < 0 || file_fd >= POSIX_MAX_FDS || !task->fd_table->entries[file_fd].used) {
        return -1;
    }

    save->std_fd = std_fd;
    save->active = 1;
    save->saved_used = task->fd_table->entries[std_fd].used;
    save->saved_node = task->fd_table->entries[std_fd].node;
    save->saved_offset = task->fd_table->entries[std_fd].offset;
    save->saved_flags = task->fd_table->entries[std_fd].flags;
    task->fd_table->entries[std_fd] = task->fd_table->entries[file_fd];
    task->fd_table->entries[file_fd].used = false;
    return 0;
}

static void shell_restore_stdio(shell_fd_save_t *save) {
    if (!save || !save->active) return;
    close(save->std_fd);
    task_t *task = task_current();
    if (task) {
        task->fd_table->entries[save->std_fd].used = save->saved_used;
        task->fd_table->entries[save->std_fd].node = save->saved_node;
        task->fd_table->entries[save->std_fd].offset = save->saved_offset;
        task->fd_table->entries[save->std_fd].flags = save->saved_flags;
    }
    save->active = 0;
}

static void shell_print_app_exit(int ret) {
    console_puts("app exit ");
    char tmp[16];
    int n = 0;
    uint32_t v = (uint32_t)ret;
    do {
        tmp[n++] = (char)('0' + (v % 10));
        v /= 10;
    } while (v);
    while (n--) console_putchar(tmp[n]);
    console_putchar('\n');
}

static int shell_execute_argv(int argc, char **argv);

static int forward_to_run(const char *target, const char *opt_arg,
                          int argc, char **argv, int first_arg) {
    char *run_argv[MAX_ARGS + 2];
    int rargc = 0;
    run_argv[rargc++] = "run";
    run_argv[rargc++] = (char *)target;
    if (opt_arg) run_argv[rargc++] = (char *)opt_arg;
    for (int i = first_arg; i < argc && rargc < MAX_ARGS + 1; i++)
        run_argv[rargc++] = argv[i];
    run_argv[rargc] = NULL;
    return shell_execute_argv(rargc, run_argv);
}

static const char *resolve_shell_bin(const char *cmd, char *buf, size_t cap) {
    if (!cmd || !cmd[0]) return NULL;
    if (cmd[0] == '/' || (cmd[0] == '.' && cmd[1] == '/')) {
        vfs_node_t *n = vfs_lookup(cmd);
        return (n && n->type == VFS_NODE_FILE) ? cmd : NULL;
    }
    static const char *const dirs[] = { "/bin/", "/usr/bin/", "/usr/local/bin/" };
    size_t clen = 0;
    while (cmd[clen]) clen++;
    for (size_t d = 0; d < sizeof(dirs) / sizeof(dirs[0]); d++) {
        size_t dlen = 0;
        while (dirs[d][dlen]) dlen++;
        if (dlen + clen + 1 > cap) continue;
        for (size_t i = 0; i < dlen; i++) buf[i] = dirs[d][i];
        for (size_t i = 0; i <= clen; i++) buf[dlen + i] = cmd[i];
        vfs_node_t *n = vfs_lookup(buf);
        if (n && n->type == VFS_NODE_FILE) return buf;
    }
    return NULL;
}

static int shell_execute_argv(int argc, char **argv) {
    shell_fd_save_t in_save = {0};
    shell_fd_save_t out_save = {0};
    if (argc == 0) return 0;

    for (int i = 0; i < argc; i++) {
        int std_fd = -1;
        int flags = 0;
        if (strcmp(argv[i], "<") == 0) {
            std_fd = STDIN_FILENO;
            flags = O_RDONLY;
        } else if (strcmp(argv[i], ">") == 0) {
            std_fd = STDOUT_FILENO;
            flags = O_CREAT | O_WRONLY | O_TRUNC;
        } else if (strcmp(argv[i], ">>") == 0) {
            std_fd = STDOUT_FILENO;
            flags = O_CREAT | O_WRONLY | O_APPEND;
        } else {
            continue;
        }

        if (i + 1 >= argc) {
            console_puts("redirect: missing file\n");
            return 0;
        }
        int fd = open(argv[i + 1], flags, 0);
        if (fd < 0) {
            console_puts("redirect: open failed\n");
            return 0;
        }
        shell_fd_save_t *save = std_fd == STDIN_FILENO ? &in_save : &out_save;
        if (shell_bind_stdio(std_fd, fd, save) < 0) {
            close(fd);
            console_puts("redirect: bind failed\n");
            return 0;
        }
        argc = i;
        break;
    }

    if (argc == 0) {
        shell_restore_stdio(&out_save);
        shell_restore_stdio(&in_save);
        return 0;
    }

    for (uint32_t i = 0; i < cmd_count; i++) {
        if (strcmp(cmd_registry[i]->name, argv[0]) == 0) {
            cmd_registry[i]->handler(argc, argv);
            shell_restore_stdio(&out_save);
            shell_restore_stdio(&in_save);
            return 0;
        }
    }

    if (hbos_app_find(argv[0])) {
        int ret = hbos_app_run(argv[0], argc, argv);
        if (ret != 0) shell_print_app_exit(ret);
        shell_restore_stdio(&out_save);
        shell_restore_stdio(&in_save);
        return 0;
    }

    if (strcmp(argv[0], "hpt") == 0 || strcmp(argv[0], "apt") == 0 ||
        strcmp(argv[0], "apt-get") == 0 || strcmp(argv[0], "pacman") == 0) {
        const char *style_opt = NULL;
        if (strcmp(argv[0], "apt") == 0 || strcmp(argv[0], "apt-get") == 0)
            style_opt = "--style=apt";
        else if (strcmp(argv[0], "pacman") == 0)
            style_opt = "--style=pacman";
        if (hax_app_find("hpt")) {
            forward_to_run("hpt", style_opt, argc, argv, 1);
            shell_restore_stdio(&out_save);
            shell_restore_stdio(&in_save);
            return 0;
        }
    }

    if (hax_app_find(argv[0])) {
        forward_to_run(argv[0], NULL, argc, argv, 1);
        shell_restore_stdio(&out_save);
        shell_restore_stdio(&in_save);
        return 0;
    }

    if (strcmp(argv[0], "bash") == 0 || strcmp(argv[0], "zsh") == 0) {
        const char *cands[2] = {
            strcmp(argv[0], "bash") == 0 ? "/usr/bin/bash" : "/usr/bin/zsh",
            strcmp(argv[0], "bash") == 0 ? "/bin/bash"     : "/bin/zsh",
        };
        const char *found = NULL;
        for (int i = 0; i < 2; i++) {
            if (vfs_lookup(cands[i])) { found = cands[i]; break; }
        }
        if (found) {
            forward_to_run(found, NULL, argc, argv, 1);
        } else {
            console_puts(argv[0]);
            console_puts(": not found in /usr/bin or /bin (attach Linux rootfs image)\n");
        }
        shell_restore_stdio(&out_save);
        shell_restore_stdio(&in_save);
        return 0;
    }

    {
        char bin_buf[256];
        const char *bin = resolve_shell_bin(argv[0], bin_buf, sizeof(bin_buf));
        if (bin) {
            forward_to_run(bin, NULL, argc, argv, 1);
            shell_restore_stdio(&out_save);
            shell_restore_stdio(&in_save);
            return 0;
        }
    }

    shell_restore_stdio(&out_save);
    shell_restore_stdio(&in_save);
    return -1;
}

/* ── Alias support ─────────────────────────────────────────────── */
#define MAX_ALIASES 32
typedef struct { char name[32]; char value[128]; } alias_t;
static alias_t aliases[MAX_ALIASES];
static int alias_count;

const char *alias_lookup(const char *name) {
    for (int i = 0; i < alias_count; i++)
        if (strcmp(aliases[i].name, name) == 0) return aliases[i].value;
    return NULL;
}

void cmd_alias(int argc, char **argv) {
    if (argc == 1) {
        for (int i = 0; i < alias_count; i++) {
            console_puts(aliases[i].name);
            console_putchar('=');
            console_puts(aliases[i].value);
            console_putchar('\n');
        }
        return;
    }
    if (argc < 3) { console_puts("Usage: alias name=command\n"); return; }
    /* Parse name=value */
    char *eq = argv[1];
    while (*eq && *eq != '=') eq++;
    if (*eq != '=') { console_puts("Usage: alias name=command\n"); return; }
    *eq = '\0';
    const char *name = argv[1];
    const char *value = eq + 1;
    /* Find existing or new slot */
    int slot = alias_count;
    for (int i = 0; i < alias_count; i++)
        if (strcmp(aliases[i].name, name) == 0) { slot = i; break; }
    if (slot >= MAX_ALIASES) { console_puts("alias: too many aliases\n"); return; }
    uint32_t nl = 0; while (name[nl] && nl < 31) { aliases[slot].name[nl] = name[nl]; nl++; }
    aliases[slot].name[nl] = '\0';
    uint32_t vl = 0; while (value[vl] && vl < 127) { aliases[slot].value[vl] = value[vl]; vl++; }
    aliases[slot].value[vl] = '\0';
    if (slot == alias_count) alias_count++;
}

void cmd_unalias(int argc, char **argv) {
    if (argc < 2) { console_puts("Usage: unalias <name>\n"); return; }
    for (int i = 0; i < alias_count; i++) {
        if (strcmp(aliases[i].name, argv[1]) == 0) {
            aliases[i] = aliases[--alias_count];
            return;
        }
    }
}

/* ── Environment variables ──────────────────────────────────── */
#define MAX_ENV 32
#define ENV_VAL_LEN 128
typedef struct { char name[32]; char value[ENV_VAL_LEN]; } env_var_t;
static env_var_t env_vars[MAX_ENV];
static int env_count;

static const char *env_get(const char *name) {
    for (int i = 0; i < env_count; i++)
        if (strcmp(env_vars[i].name, name) == 0) return env_vars[i].value;
    return NULL;
}

static void env_set(const char *name, const char *value) {
    int slot = env_count;
    for (int i = 0; i < env_count; i++)
        if (strcmp(env_vars[i].name, name) == 0) { slot = i; break; }
    if (slot >= MAX_ENV) return;
    uint32_t nl = 0; while (name[nl] && nl < 31) { env_vars[slot].name[nl] = name[nl]; nl++; }
    env_vars[slot].name[nl] = '\0';
    uint32_t vl = 0; while (value[vl] && vl < ENV_VAL_LEN - 1) { env_vars[slot].value[vl] = value[vl]; vl++; }
    env_vars[slot].value[vl] = '\0';
    if (slot == env_count) env_count++;
}

void cmd_execute(const char *line) {
    /* Handle !n history expansion */
    if (line[0] == '!' && line[1] >= '0' && line[1] <= '9') {
        int n = 0; const char *p = line + 1;
        while (*p >= '0' && *p <= '9') { n = n * 10 + (*p - '0'); p++; }
        if (n > 0 && n <= hist_count) {
            console_puts(history[n - 1]);
            console_putchar('\n');
            line = history[n - 1];
        } else {
            console_puts("!: event not found\n");
            return;
        }
    }
    /* Expand $VAR references */
    char expanded[CMD_BUF_SIZE];
    uint32_t ep = 0;
    const char *s = line;
    while (*s && ep < CMD_BUF_SIZE - 1) {
        if (*s == '$' && ((s[1] >= 'A' && s[1] <= 'Z') || (s[1] >= 'a' && s[1] <= 'z') || s[1] == '_')) {
            s++;
            char varname[32]; int vi = 0;
            while (((*s >= 'A' && *s <= 'Z') || (*s >= 'a' && *s <= 'z') || (*s >= '0' && *s <= '9') || *s == '_') && vi < 31)
                varname[vi++] = *s++;
            varname[vi] = '\0';
            const char *val = env_get(varname);
            if (val) { while (*val && ep < CMD_BUF_SIZE - 1) expanded[ep++] = *val++; }
        } else {
            expanded[ep++] = *s++;
        }
    }
    expanded[ep] = '\0';

    char buf[CMD_BUF_SIZE]; strcpy(buf, expanded);
    char *argv[MAX_ARGS]; int argc = parse_line(buf, argv, MAX_ARGS);
    if (argc == 0) return;
    save_history(line);

    /* Check alias expansion */
    const char *alias_val = alias_lookup(argv[0]);
    if (alias_val) {
        char expanded[CMD_BUF_SIZE];
        uint32_t p = 0;
        const char *v = alias_val;
        while (*v && p < CMD_BUF_SIZE - 1) expanded[p++] = *v++;
        for (int i = 1; i < argc && p < CMD_BUF_SIZE - 2; i++) {
            expanded[p++] = ' ';
            const char *a = argv[i];
            while (*a && p < CMD_BUF_SIZE - 1) expanded[p++] = *a++;
        }
        expanded[p] = '\0';
        strcpy(buf, expanded);
        argc = parse_line(buf, argv, MAX_ARGS);
        if (argc == 0) return;
    }

    int bg = 0;
    if (argc > 0 && strcmp(argv[argc - 1], "&") == 0) {
        bg = 1;
        argc--;
        argv[argc] = NULL;
    }

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "|") != 0) continue;
        if (i == 0 || i + 1 >= argc) {
            console_puts("pipe: usage <cmd> | <cmd>\n");
            return;
        }

        int pipefd[2];
        if (pipe(pipefd) < 0) {
            console_puts("pipe: failed to create pipe\n");
            return;
        }

        argv[i] = NULL;
        char *left_cmd[MAX_ARGS];
        int left_argc = 0;
        for (int j = 0; j < i && left_argc < MAX_ARGS - 1; j++)
            left_cmd[left_argc++] = argv[j];
        left_cmd[left_argc] = NULL;

        char *right_cmd[MAX_ARGS];
        int right_argc = 0;
        for (int j = i + 1; j < argc && right_argc < MAX_ARGS - 1; j++)
            right_cmd[right_argc++] = argv[j];
        right_cmd[right_argc] = NULL;

        task_t *task = task_current();
        shell_fd_save_t out_save = {0};
        shell_bind_stdio(STDOUT_FILENO, pipefd[1], &out_save);
        (void)task;

        shell_execute_argv(left_argc, left_cmd);

        shell_restore_stdio(&out_save);
        close(pipefd[1]);

        shell_fd_save_t in_save = {0};
        shell_bind_stdio(STDIN_FILENO, pipefd[0], &in_save);

        shell_execute_argv(right_argc, right_cmd);

        shell_restore_stdio(&in_save);
        close(pipefd[0]);
        return;
    }

    if (!bg) {
        if (shell_execute_argv(argc, argv) == 0) return;
    } else {
        extern int hbos_app_spawn(const char *, int, char **);
        if (!hbos_app_find(argv[0])) {
            console_puts("\x1b[0m\x1b[31mUnknown command.\x1b[0m\n");
            console_puts("\x1b[33mType 'help' for commands\x1b[0m\n");
            return;
        }
        int tid = hbos_app_spawn(argv[0], argc, argv);
        if (tid >= 0) {
            console_puts("[bg] task ");
            char tmp[16];
            int n = 0, v = tid;
            do { tmp[n++] = '0' + (v % 10); v /= 10; } while (v);
            while (n--) console_putchar(tmp[n]);
            console_putchar('\n');
        }
        return;
    }

    (void)argv;
    console_puts("\x1b[0m\x1b[31mUnknown command.\x1b[0m\n");
    console_puts("\x1b[33mType 'help' for commands\x1b[0m\n");
}

/* ── source command — execute commands from a file ─────────── */
static void cmd_source(int argc, char **argv) {
    if (argc < 2) {
        console_puts("usage: source <scriptfile>\n");
        return;
    }
    int fd = open(argv[1], O_RDONLY);
    if (fd < 0) {
        console_puts("source: cannot open ");
        console_puts(argv[1]);
        console_putchar('\n');
        return;
    }
    char buf[256];
    int bi = 0;
    ssize_t n;
    char ch;
    while ((n = read(fd, &ch, 1)) > 0) {
        if (ch == '\n' || ch == '\r') {
            if (bi > 0) {
                buf[bi] = '\0';
                cmd_execute(buf);
            }
            bi = 0;
        } else if (bi < 255) {
            buf[bi++] = ch;
        }
    }
    if (bi > 0) {
        buf[bi] = '\0';
        cmd_execute(buf);
    }
    close(fd);
}

void shell_init(void) {
    static const command_t source_cmd = {
        "source", CMD_GROUP_SYSTEM, "Execute commands from a file", "source <file>", cmd_source
    };
    cmd_register(&source_cmd);
}

static const char *shell_cwd(char buf[256]) {
    if (!getcwd(buf, 256)) {
        buf[0] = '/';
        buf[1] = 0;
    }
    return buf;
}

void shell_print_prompt(void) {
    char cwd[256];
    console_puts("\x1b[32mhbos\x1b[0m:");
    console_puts(shell_cwd(cwd));
    console_puts("# ");
}

// Scrollback APIs
void console_scroll_up(int lines);
void console_scroll_down(int lines);
bool console_is_scrolled(void);
void console_scroll_reset(void);

/* Line editing helpers */
static void cursor_left_one(void) {
    console_write("\033[D", 3);
}

static void cursor_left_n(int n) {
    for (int i = 0; i < n; i++) cursor_left_one();
}

static void line_redraw_tail(char *line, int len, int pos, int start, int erase_extra) {
    for (int i = start; i < len; i++) console_putchar(line[i]);
    for (int i = 0; i < erase_extra; i++) console_putchar(' ');
    cursor_left_n((len - pos) + erase_extra);
}

static void line_replace(char *line, int *len, int *pos, const char *next) {
    while (*pos > 0) { cursor_left_one(); (*pos)--; }
    for (int i = 0; i < *len; i++) console_putchar(' ');
    cursor_left_n(*len);

    int n = 0;
    while (next[n] && n < CMD_BUF_SIZE - 1) {
        line[n] = next[n];
        console_putchar(next[n]);
        n++;
    }
    line[n] = 0;
    *len = n;
    *pos = n;
}

static void ensure_live_input(void) {
    if (console_is_scrolled()) console_scroll_reset();
}

static void line_insert(char *line, int *len, int *pos, char c) {
    if (*len >= CMD_BUF_SIZE - 1) return;
    int p = *pos;
    for (int i = *len; i > p; i--) line[i] = line[i-1];
    line[p] = c; (*len)++; (*pos)++;
    line[*len] = 0;
    line_redraw_tail(line, *len, *pos, p, 0);
}

static void line_delete(char *line, int *len, int *pos) {
    if (*pos <= 0 || *len <= 0) return;
    int p = *pos - 1;
    for (int i = p; i < *len - 1; i++) line[i] = line[i+1];
    (*len)--;
    (*pos) = p;
    line[*len] = 0;

    cursor_left_one();
    line_redraw_tail(line, *len, *pos, p, 1);
}

static int sh_strlen(const char *s) { int n = 0; while (s[n]) n++; return n; }
static int sh_strncmp(const char *a, const char *b, int n) {
    for (int i = 0; i < n; i++) {
        if (a[i] != b[i]) return a[i] - b[i];
        if (!a[i]) return 0;
    }
    return 0;
}

static void sh_copy_n(char *dest, const char *src, int n) {
    int i = 0;
    for (; i < n && src[i]; i++) dest[i] = src[i];
    dest[i] = 0;
}

static void tab_add_path_match(char matches[32][CMD_BUF_SIZE], int *mc,
                               const char *typed_dir, const char *name) {
    int pos = 0;
    if (*mc >= 32) return;
    if (typed_dir && typed_dir[0] && strcmp(typed_dir, ".") != 0) {
        while (typed_dir[pos] && pos < CMD_BUF_SIZE - 1) {
            matches[*mc][pos] = typed_dir[pos];
            pos++;
        }
        if (pos > 0 && matches[*mc][pos - 1] != '/' && pos < CMD_BUF_SIZE - 1)
            matches[*mc][pos++] = '/';
    }
    for (int i = 0; name[i] && pos < CMD_BUF_SIZE - 1; i++)
        matches[*mc][pos++] = name[i];
    matches[*mc][pos] = 0;
    (*mc)++;
}

static void tab_complete(char *line, int *len, int *pos) {
    /* Find the start of the current token */
    int tok_start = 0;
    for (int i = 0; i < *pos; i++)
        if (line[i] == ' ') tok_start = i + 1;

    int prefix_len = *pos - tok_start;
    const char *prefix = line + tok_start;
    int is_cmd = (tok_start == 0);

    char matches[32][CMD_BUF_SIZE];
    int mc = 0;

    if (is_cmd) {
        uint32_t cnt = cmd_get_count();
        const command_t **list = cmd_get_list();
        for (uint32_t i = 0; i < cnt && mc < 32; i++) {
            if (sh_strncmp(list[i]->name, prefix, prefix_len) == 0)
                strcpy(matches[mc++], list[i]->name);
        }
    } else {
        char cwd[256], typed[CMD_BUF_SIZE], typed_dir[CMD_BUF_SIZE];
        char leaf[VFS_MAX_NAME], dir[256], name[VFS_MAX_NAME];
        uint32_t type;
        int slash = -1;

        shell_cwd(cwd);
        sh_copy_n(typed, prefix, prefix_len);
        for (int i = 0; typed[i]; i++)
            if (typed[i] == '/') slash = i;

        if (slash >= 0) {
            sh_copy_n(typed_dir, typed, slash + 1);
            strcpy(leaf, typed + slash + 1);
        } else {
            strcpy(typed_dir, ".");
            strcpy(leaf, typed);
        }

        if (vfs_resolve_path(cwd, typed_dir, dir, sizeof(dir)) == 0) {
            for (uint32_t i = 0; mc < 32 &&
                 vfs_readdir_at(dir, i, name, &type) == 0; i++) {
                (void)type;
                if (sh_strncmp(name, leaf, sh_strlen(leaf)) == 0)
                    tab_add_path_match(matches, &mc,
                                       (slash >= 0) ? typed_dir : "", name);
            }
        }
    }

    if (mc == 0) return;

    if (mc == 1) {
        /* Single match: replace token with completion */
        int new_len = tok_start + sh_strlen(matches[0]);
        if (new_len + 1 >= CMD_BUF_SIZE) return;
        /* Erase from tok_start to pos */
        int erase = *pos - tok_start;
        for (int i = 0; i < erase; i++) { console_putchar('\b'); console_putchar(' '); console_putchar('\b'); }
        /* Insert completion */
        for (int i = 0; i < sh_strlen(matches[0]); i++) {
            line[tok_start + i] = matches[0][i];
            console_putchar(matches[0][i]);
        }
        if (is_cmd && new_len < CMD_BUF_SIZE - 2) {
            line[new_len] = ' ';
            console_putchar(' ');
            new_len++;
        }
        /* Redraw remainder of old line (erasing it) */
        int old_tail = *len - *pos;
        for (int i = 0; i < old_tail; i++) console_putchar(' ');
        for (int i = 0; i < old_tail; i++) console_putchar('\b');
        line[new_len] = 0;
        *len = new_len;
        *pos = new_len;
    } else {
        /* Multiple matches: print on next line, redraw prompt + input */
        console_putchar('\n');
        for (int i = 0; i < mc; i++) {
            console_puts(matches[i]);
            console_puts("  ");
        }
        console_putchar('\n');
        shell_print_prompt();
        for (int i = 0; i < *len; i++) console_putchar(line[i]);
        /* Reposition cursor */
        if (*pos < *len) cursor_left_n(*len - *pos);
    }
}

static volatile int shell_exit_flag;

void cmd_export(int argc, char **argv) {
    if (argc == 1) {
        for (int i = 0; i < env_count; i++) {
            console_puts(env_vars[i].name);
            console_putchar('=');
            console_puts(env_vars[i].value);
            console_putchar('\n');
        }
        return;
    }
    char *eq = argv[1];
    while (*eq && *eq != '=') eq++;
    if (*eq != '=') { console_puts("Usage: export NAME=VALUE\n"); return; }
    *eq = '\0';
    env_set(argv[1], eq + 1);
}

void cmd_env(int argc, char **argv) {
    (void)argc; (void)argv;
    for (int i = 0; i < env_count; i++) {
        console_puts(env_vars[i].name);
        console_putchar('=');
        console_puts(env_vars[i].value);
        console_putchar('\n');
    }
}

void cmd_unset(int argc, char **argv) {
    if (argc < 2) { console_puts("Usage: unset <name>\n"); return; }
    for (int i = 0; i < env_count; i++) {
        if (strcmp(env_vars[i].name, argv[1]) == 0) {
            env_vars[i] = env_vars[--env_count];
            return;
        }
    }
}

void cmd_exit(int argc, char **argv) {
    (void)argc; (void)argv;
    shell_exit_flag = 1;
}

// ============================================================
// 启动模式偏好（第一次启动时选的 GUI/Shell，记住后不再询问）
// ============================================================
// 存成磁盘上的一个小文件；只有挂载了持久化后端（HBFS/ext2/FAT32，见
// fs_mount_disk）时才能跨重启保留 —— 纯 ramfs 场景下（没有可用磁盘）
// 这个偏好每次开机都会丢失，退化为"每次都问"，属于预期行为。
#define STARTUP_PREF_FILE "/config/startup.cfg"

/* ── 安装器写入的桌面会话偏好 ─────────────────────────────────────
 *
 * `/etc/hbos-profile` 是安装器（src/installer_core.c）写下的"用户想要哪个
 * 桌面"。以前它是一份**死配置**：写了没人读，于是 kde/gnome 选项对启动行为
 * 毫无影响。现在由 src/boot_profile.c 解析，选择逻辑与降级规则都在那边，
 * 这里只负责"读文件 + 执行它给出的命令"。
 *
 * 读不到（live ISO 没有这个文件）时返回空串，解析结果就是 NONE —— 原有
 * 的启动选择/记忆逻辑原样执行，live 介质行为一个字节都不变。 */
static void boot_profile_load(char *buf, uint32_t cap) {
    if (!buf || cap == 0) return;
    buf[0] = '\0';
    vfs_node_t *node = vfs_lookup("/etc/hbos-profile");
    if (!node || node->type == VFS_NODE_DIR) return;
    int n = vfs_read(node, 0, buf, cap - 1);
    if (n <= 0) { buf[0] = '\0'; return; }
    buf[n] = '\0';
}

/** 按 /etc/hbos-profile 启动对应会话。
 *
 * @return 1 = 已经决定了这次启动（KDE/HIVE 已启动，或用户明确要求留在
 *         shell）；0 = profile 没给结论（文件不存在/取值未知），调用方继续
 *         走原有的"启动选择 + 记忆"逻辑。
 *
 * KDE 分支保留原来 `hbos-kde-auto` 那条路径上的 't' 逃逸：开机时按 t 仍然
 * 能掉进命令行，不至于因为 profile 写了 kde 就再也进不去 shell。 */
static int boot_profile_apply(void) {
    char raw[64];
    boot_profile_env_t env;
    boot_profile_plan_t plan;

    boot_profile_load(raw, sizeof(raw));
    env.gui_build = HBOS_ENABLE_GUI ? 1 : 0;
    env.kde_available = (vfs_lookup("/etc/hbos-autostart") &&
                         vfs_lookup("/etc/hbos-kde-auto")) ? 1 : 0;

    if (boot_profile_resolve(raw, &env, &plan) < 0) return 0;
    if (plan.session == BOOT_SESSION_NONE) {
        /* 未知取值也给一句提示，但不改变原有启动选择。 */
        if (plan.note[0]) {
            console_puts(plan.note);
            console_puts("\r\n");
        }
        return 0;
    }

    console_puts("[BOOT] profile=");
    console_puts(plan.requested);
    console_puts(" -> session=");
    console_puts(boot_profile_session_name(plan.session));
    if (plan.fallback) console_puts(" (fallback)");
    console_puts("\r\n");
    if (plan.note[0]) {
        console_puts(plan.note);
        console_puts("\r\n");
    }

    if (plan.session == BOOT_SESSION_KDE) {
        int early_k = kb_poll_key();
        if (early_k == 't' || early_k == 'T') {
            console_puts("[BOOT] Shell requested ('t')\r\n");
            return 1;
        }
    }

    const char *cmd = boot_profile_session_command(plan.session);
    if (cmd) cmd_execute(cmd);
    return 1;
}

int shell_get_startup_pref(void) {
    file_t *f = fs_find_file(STARTUP_PREF_FILE);
    if (!f || f->size == 0) return 0;   /* 还没设置过（第一次启动） */
    char buf[4] = {0};
    fs_read_file_data(f, 0, buf, sizeof(buf) - 1);
    if (buf[0] == 'g' || buf[0] == 't') return buf[0];
    return 0;
}

int shell_set_startup_pref(int mode) {
    if (mode != 'g' && mode != 't') return -1;
    if (!fs_find_file("/config") && vfs_mkdir("/config") != 0) return -1;
    file_t *f = fs_create_file(STARTUP_PREF_FILE);
    if (!f) return -1;
    char buf[2];
    buf[0] = (char)mode;
    buf[1] = '\n';
    if (fs_write_file_data(f, 0, buf, sizeof(buf)) < 0) return -1;
    (void)fs_sync();
    return 0;
}

void shell_run(void) {
    char cmd_line[CMD_BUF_SIZE];
    char history_draft[CMD_BUF_SIZE];
    int cmd_len = 0, cmd_pos = 0;
    bool browsing_history = false;

    /* 走带 kb_initialized 门禁的 kb_init()，不要直接调 kb_controller_init()：
     * 后面读第一个键（G/T 选择）会走 get_key() -> kb_init()，如果这里绕过
     * 门禁直接调，kb_initialized 没被置位，controller_init 会在 get_key()
     * 里再跑一遍——PS/2 控制器无响应/不存在的真机上，每次忙等待都要
     * 烧光整个 100000 次自旋预算，重复一遍等于启动菜单出现前平白多等一倍
     * 时间（用户反馈"开机后要很久才能跳出选择界面"，日志确认这里是重复
     * 初始化，不是单次探测本身慢）。 */
    kb_init();

    console_puts(
        "\x1b[38;2;86;220;255m ██╗  ██╗██████╗  ██████╗ ███████╗ \r\n"
        "\x1b[38;2;90;190;255m ██║  ██║██╔══██╗██╔═══██╗██╔════╝\r\n"
        "\x1b[38;2;96;160;255m ███████║██████╔╝██║   ██║███████╗\r\n"
        "\x1b[38;2;104;136;255m ██╔══██║██╔══██╗██║   ██║╚════██║\r\n"
        "\x1b[38;2;112;116;255m ██║  ██║██████╔╝╚██████╔╝███████║\r\n"
        "\x1b[38;2;112;116;255m╚═╝  ╚═╝╚═════╝  ╚═════╝ ╚══════╝\r\n"
        "\x1b[0m"
        "\x1b[1m\x1b[38;2;255;138;76m  HBOS\x1b[0m"
        "\x1b[38;2;150;155;170m  " HBOS_VERSION_TAG "  ·  64-bit x86_64\x1b[0m\r\n"
        "\x1b[38;2;110;115;130m  输入 \x1b[0mhelp\x1b[38;2;110;115;130m 查看命令\x1b[0m\r\n\r\n"
    );

    // Boot selector: choose the graphical desktop or the text shell. Only
    // asked once, ever — the choice is remembered on disk (see
    // shell_get_startup_pref/shell_set_startup_pref above) and reused on
    // every later boot without prompting. `startup hive`/`startup shell`
    // (src/tools/system.c) or the HIVE Settings app can change it afterwards.
    // Picking GUI also means a key is pressed before the GUI's mouse_init
    // runs, which keeps the PS/2 controller state clean.
    if (vfs_lookup("/etc/hbos-tui-chat")) {
        console_puts("[BOOT] HBOS AI TUI Chat\r\n");
        cmd_execute("run /usr/bin/hbos-tui-chat");
    } else if (!boot_profile_apply()) {
#if HBOS_ENABLE_GUI
    if (vfs_lookup("/etc/hbos-autostart")) {
        int early_k = kb_poll_key();
        if (early_k != 't' && early_k != 'T' && vfs_lookup("/etc/hbos-kde-auto")) {
            console_puts("[BOOT] KDE autostart\r\n");
            cmd_execute("kde");
        } else if (early_k == 't' || early_k == 'T') {
            console_puts("[BOOT] Shell requested ('t')\r\n");
        } else {
        /* 开机询问：进命令行还是直接进 KDE。
         * 进命令行之后随时可以输入 `kde` 再进桌面（见 src/tools/gui.c 的 cmd_kde）。 */
        console_puts(
            "\r\n  \x1b[1m\x1b[36m请选择启动方式 / Select boot mode\x1b[0m\r\n"
            "    \x1b[32m[Enter / T]\x1b[0m 命令行 Shell"
            "        \x1b[33m[K]\x1b[0m KDE Plasma 6 桌面\r\n"
            "    \x1b[90m（进入 Shell 后输入 kde 可随时进入桌面）\x1b[0m\r\n  > "
        );
        while (1) {
            int c = get_key();
            if (c == 'k' || c == 'K') {
                console_puts("KDE\r\n");
                cmd_execute("kde");
                break;
            }
            if (c == 't' || c == 'T' || c == '\n' || c == '\r') {
                console_puts("Shell\r\n\r\n");
                break;
            }
        }
        }
    } else {
    int startup_pref = shell_get_startup_pref();
    if (startup_pref == 'g') {
        console_puts("\r\n\x1b[90m已记住启动选择：HIVE 桌面（用 startup 命令可修改）\x1b[0m\r\n");
        cmd_execute("hive");
    } else if (startup_pref == 't') {
        console_puts("\r\n\x1b[90m已记住启动选择：命令行 Shell（用 startup 命令可修改）\x1b[0m\r\n\r\n");
    } else {
        console_puts(
            "\r\n  \x1b[1m\x1b[36m请选择启动模式 / Select boot mode\x1b[0m\r\n"
            "    \x1b[32m[H / G / Enter]\x1b[0m HIVE 桌面       "
            "\x1b[33m[T]\x1b[0m 命令行 Shell\r\n  > "
        );
        while (1) {
            int c = get_key();
            if (c == 't' || c == 'T') {
                console_puts("Shell\r\n\r\n");
                shell_set_startup_pref('t');
                break;
            }
            if (c == 'h' || c == 'H' || c == 'g' || c == 'G' ||
                c == '\n' || c == '\r') {
                console_puts("HIVE\r\n");
                shell_set_startup_pref('g');
                cmd_execute("hive");
                break;
            }
        }
    }
    }
#else
    console_puts(
        "\r\n\x1b[90m当前是 HBOS no-GUI 构建：桌面与内置 GUI 应用未链接，"
        "直接进入命令行 Shell。\x1b[0m\r\n\r\n"
    );
#endif
    }

    while (1) {
        if (shell_exit_flag) {
            console_puts("\x1b[33mShell exited.\x1b[0m\n");
            return;
        }
        shell_print_prompt();
        cmd_len = 0; cmd_pos = 0; hist_idx = hist_count;
        history_draft[0] = 0;
        browsing_history = false;

        while (1) {
            int c = get_key();

            if (c == '\n') {
                ensure_live_input();
                cmd_line[cmd_len] = '\0';
                console_putchar('\n');
                if (cmd_len > 0) cmd_execute(cmd_line);
                break;

            } else if (c == '\b' || c == 0x7F) {
                ensure_live_input();
                line_delete(cmd_line, &cmd_len, &cmd_pos);

            } else if (c == KEY_LEFT) {
                ensure_live_input();
                if (cmd_pos > 0) { cmd_pos--; cursor_left_one(); }

            } else if (c == KEY_RIGHT) {
                ensure_live_input();
                if (cmd_pos < cmd_len) { console_putchar(cmd_line[cmd_pos]); cmd_pos++; }

            } else if (c == KEY_UP) {
                ensure_live_input();
                if (hist_idx > 0) {
                    if (!browsing_history) {
                        cmd_line[cmd_len] = 0;
                        copy_line(history_draft, cmd_line, CMD_BUF_SIZE);
                        browsing_history = true;
                    }
                    hist_idx--;
                    line_replace(cmd_line, &cmd_len, &cmd_pos, history[hist_idx]);
                }

            } else if (c == KEY_DOWN) {
                ensure_live_input();
                if (hist_idx < hist_count - 1) {
                    hist_idx++;
                    line_replace(cmd_line, &cmd_len, &cmd_pos, history[hist_idx]);
                } else if (hist_idx < hist_count) {
                    hist_idx++;
                    line_replace(cmd_line, &cmd_len, &cmd_pos, history_draft);
                    browsing_history = false;
                }

            } else if (c == KEY_PGUP) {
                console_scroll_up(10);

            } else if (c == KEY_PGDWN) {
                console_scroll_down(10);

            } else if (c == KEY_HOME) {
                ensure_live_input();
                while (cmd_pos > 0) { cmd_pos--; cursor_left_one(); }

            } else if (c == KEY_END) {
                ensure_live_input();
                while (cmd_pos < cmd_len) { console_putchar(cmd_line[cmd_pos]); cmd_pos++; }

            } else if (c == '\t') {
                ensure_live_input();
                tab_complete(cmd_line, &cmd_len, &cmd_pos);

            } else if (c == KEY_INSERT) {
                // Insert key — no action for now

            } else if (c == KEY_DELETE) {
                ensure_live_input();
                if (cmd_pos < cmd_len) {
                    for (int i = cmd_pos; i < cmd_len - 1; i++) cmd_line[i] = cmd_line[i+1];
                    cmd_len--;
                    line_redraw_tail(cmd_line, cmd_len, cmd_pos, cmd_pos, 1);
                }

            } else if (c >= ' ' && c <= '~') {
                ensure_live_input();
                browsing_history = false;
                hist_idx = hist_count;
                if (cmd_pos == cmd_len) {
                    if (cmd_len < CMD_BUF_SIZE - 1) {
                        cmd_line[cmd_len++] = c;
                        cmd_line[cmd_len] = 0;
                        cmd_pos = cmd_len;
                        console_putchar(c);
                    }
                } else {
                    line_insert(cmd_line, &cmd_len, &cmd_pos, c);
                }
            }

            console_cursor_blink();
            task_yield();
        }
    }
}
