#include "../block.h"
#include "../partition.h"
#include "../fs.h"
#include "../graphics/graphics.h"
#include "../vfs.h"
#include "tool.h"

static void print_uint(uint32_t v) {
    char buf[16];
    int n = 0;
    do {
        buf[n++] = (char)('0' + (v % 10));
        v /= 10;
    } while (v);
    while (n--) console_putchar(buf[n]);
}

static int streq(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static int parse_u32(const char *s, uint32_t *out) {
    uint32_t v = 0;
    if (!s || !*s || !out) return -1;
    while (*s) {
        if (*s < '0' || *s > '9') return -1;
        uint32_t n = v * 10 + (uint32_t)(*s - '0');
        if (n < v) return -1;
        v = n;
        s++;
    }
    *out = v;
    return 0;
}

static void print_hex8(uint8_t v) {
    static const char hex[] = "0123456789ABCDEF";
    console_puts("0x");
    console_putchar(hex[(v >> 4) & 0xF]);
    console_putchar(hex[v & 0xF]);
}

static void print_mib(uint32_t bytes) {
    print_uint(bytes / (1024 * 1024));
    console_puts(" MiB");
}

static void print_sectors_mib(uint32_t sectors) {
    print_uint(sectors);
    console_puts(" sectors, ");
    print_mib(sectors * BLOCK_SECTOR_SIZE);
}

static void usage_bar(uint32_t used, uint32_t cap, uint32_t width) {
    uint32_t filled = cap ? (used * width) / cap : 0;
    if (filled > width) filled = width;

    console_puts("\x1b[32m[");
    for (uint32_t i = 0; i < width; i++) {
        if (i < filled) console_putchar('#');
        else console_putchar('.');
    }
    console_puts("]\x1b[0m ");
    print_uint(cap ? (used * 100) / cap : 0);
    console_puts("%");
}

static int disk_read_cb(void *ctx, uint64_t lba, void *buf) {
    (void)ctx;
    if (lba > 0xFFFFFFFFull) return -1;
    return block_read_sector((uint32_t)lba, (uint8_t *)buf);
}

static void print_partitions(uint32_t disk_sectors) {
    static partition_entry_t parts[PART_MAX_ENTRIES];
    int n = partition_parse(disk_read_cb, NULL, parts, PART_MAX_ENTRIES);

    console_puts("partitions:\n");
    if (n < 0) {
        console_puts("  \x1b[31munavailable\x1b[0m\n");
        return;
    }
    if (n == 0) {
        console_puts("  \x1b[90mnone (whole-disk filesystem)\x1b[0m\n");
        return;
    }
    console_puts("  table: ");
    console_puts(partition_scheme_name(parts[0].scheme));
    console_putchar('\n');

    for (int i = 0; i < n; i++) {
        const partition_entry_t *p = &parts[i];
        console_puts("  p");
        print_uint((uint32_t)(i + 1));
        console_puts(": ");
        if (p->bootable) console_puts("\x1b[32m*\x1b[0m ");
        else console_puts("  ");
        print_hex8(p->type);
        console_puts(" ");
        console_puts(partition_type_name(p->type));
        if (p->name[0]) {
            console_puts(" \x1b[36m");
            console_puts(p->name);
            console_puts("\x1b[0m");
        }
        console_puts(" start=");
        print_uint((uint32_t)p->start_lba);
        console_puts(" size=");
        print_sectors_mib((uint32_t)p->sectors);
        console_puts(" ");
        usage_bar((uint32_t)p->sectors, disk_sectors, 18);
        if (p->start_lba == fs_disk_start_lba()) console_puts(" \x1b[36mmounted\x1b[0m");
        console_putchar('\n');
    }
}

static void print_file_usage(void) {
    console_puts("files:\n");
    /* 统一枚举：平铺表 + tmpfs。只用 fs_get_* 会漏掉 /tmp /run /dev/shm。 */
    uint32_t count = vfs_count();
    if (count == 0) {
        console_puts("  \x1b[90mempty\x1b[0m\n");
        return;
    }
    for (uint32_t i = 0; i < count; i++) {
        vfs_node_t *node = vfs_get(i);
        if (!node || !node->name[0]) continue;
        console_puts("  ");
        if (node->name[0] != '/') console_putchar('/');
        console_puts(node->name);
        console_puts(" ");
        usage_bar(node->size, RAMFS_MAX_FILE_SIZE, 18);
        console_puts(" ");
        print_uint(node->size);
        console_puts(" B\n");
    }
}

static void print_next_step(void) {
    console_puts("next:    ");
    if (block_sector_count() == 0) {
        console_puts("\x1b[33mattach a writable disk, then run diskmgr\x1b[0m\n");
    } else if (fs_is_disk()) {
        console_puts("\x1b[32mpersistent storage ready\x1b[0m; try writefile a hello\n");
    } else {
        console_puts("\x1b[36mrun install auto\x1b[0m to prepare persistent FAT32 storage\n");
    }
}

static void cmd_diskmgr(int argc, char **argv) {
    (void)argc;
    (void)argv;

    (void)block_init();
    (void)fs_retry_mount();
    console_puts("\n\x1b[33mHBOS Disk Manager\x1b[0m\n");
    console_puts("backend: \x1b[36m");
    console_puts(block_backend_name());
    console_puts("\x1b[0m\n");

    uint32_t sectors = block_sector_count();
    console_puts("disk:    ");
    if (sectors == 0) {
        console_puts("\x1b[31mnot found\x1b[0m\n");
    } else {
        print_sectors_mib(sectors);
        console_putchar('\n');
    }

    console_puts("fs:      \x1b[36m");
    console_puts(fs_backend_name());
    console_puts("\x1b[0m\n");
    console_puts("part:    start LBA ");
    print_uint(fs_disk_start_lba());
    console_puts(", ");
    print_uint(fs_disk_total_sectors());
    console_puts(" sectors\n");

    uint32_t used = fs_used_bytes();
    uint32_t cap = fs_capacity_bytes();
    console_puts("usage:   ");
    usage_bar(used, cap, 32);
    console_puts("  ");
    print_mib(used);
    console_puts(" / ");
    print_mib(cap);
    console_putchar('\n');

    console_puts("files:   ");
    print_uint(fs_get_count());
    console_puts(" / ");
    print_uint(MAX_FILES);
    console_puts("\n\n");

    if (sectors != 0) print_partitions(sectors);
    print_file_usage();
    print_next_step();
    console_putchar('\n');
}

/* beta5: new installs default to FAT32 (real Linux/Windows hosts can mount
 * the resulting disk image directly, unlike the old custom HBFS format).
 * "install hbfs*" variants are kept for anyone who still wants the legacy
 * format; existing HBFS disks keep mounting/reading exactly as before
 * (src/fs.c's HBFS code isn't touched), this only changes what a *new*
 * install targets by default. */
static void cmd_install(int argc, char **argv) {
    if (argc == 1) {
        console_puts("\n\x1b[33mHBOS Installer\x1b[0m\n");
        console_puts("No disk changes were made.\n");
        console_puts("Recommended path:\n");
        console_puts("  1. diskmgr        inspect disk and partition status\n");
        console_puts("  2. install auto   prepare persistent FAT32 storage\n");
        console_puts("  3. diskmgr        confirm storage is ready\n\n");
        console_puts("Advanced:\n");
        console_puts("  install format                       erase the current FAT32 filesystem\n");
        console_puts("  install partition <n>                 format partition n as FAT32 (custom install)\n");
        console_puts("  install part <start> <sectors>        create FAT32 at an exact LBA range\n");
        console_puts("  install hbfs-auto                     prepare storage using the legacy HBFS format\n");
        console_puts("  install hbfs-part <start> <sectors>   create legacy HBFS at an exact LBA range\n\n");
        cmd_diskmgr(0, 0);
        return;
    }

    if (argc > 1 && (streq(argv[1], "tui") || streq(argv[1], "wizard"))) {
        cmd_execute("hbos-install");
        return;
    }

    if (argc > 1 && streq(argv[1], "status")) {
        cmd_diskmgr(0, 0);
        return;
    }

    if (argc > 1 && streq(argv[1], "format")) {
        console_puts("\x1b[33minstall:\x1b[0m formatting current FAT32 partition\n");
        if (fs_format_disk_fat32() < 0) console_puts("\x1b[31minstall: format failed\x1b[0m\n");
        else console_puts("\x1b[32minstall: formatted\x1b[0m\n");
        return;
    }

    if (argc > 1 && streq(argv[1], "partition")) {
        uint32_t idx = 0;
        if (argc < 3 || parse_u32(argv[2], &idx) < 0 || idx == 0) {
            console_puts("usage: install partition <n>   （n 为 diskmgr 里的分区号）\n");
            return;
        }
        console_puts("\x1b[33minstall:\x1b[0m formatting p");
        print_uint(idx);
        console_puts(" as FAT32\n");
        if (fs_install_disk_fat32_partition((int)idx) < 0) {
            console_puts("\x1b[31minstall: failed\x1b[0m: ");
            console_puts(fs_last_error());
            console_putchar('\n');
            return;
        }
        console_puts("\x1b[32minstall: FAT32 partition ready\x1b[0m\n");
        return;
    }

    if (argc > 1 && streq(argv[1], "part")) {
        uint32_t start = 0, sectors = 0;
        if (argc < 4 || parse_u32(argv[2], &start) < 0 || parse_u32(argv[3], &sectors) < 0) {
            console_puts("usage: install part <start_lba> <sectors>\n");
            return;
        }
        console_puts("\x1b[33minstall:\x1b[0m creating FAT32 partition at LBA ");
        print_uint(start);
        console_puts(" size ");
        print_uint(sectors);
        console_puts(" sectors\n");
        if (fs_install_disk_fat32_at(start, sectors) < 0) {
            console_puts("\x1b[31minstall: failed, range overlaps or disk is too small\x1b[0m\n");
            return;
        }
        console_puts("\x1b[32minstall: FAT32 partition ready\x1b[0m\n");
        return;
    }

    if (argc > 1 && streq(argv[1], "hbfs-part")) {
        uint32_t start = 0, sectors = 0;
        if (argc < 4 || parse_u32(argv[2], &start) < 0 || parse_u32(argv[3], &sectors) < 0) {
            console_puts("usage: install hbfs-part <start_lba> <sectors>\n");
            return;
        }
        console_puts("\x1b[33minstall:\x1b[0m creating HBFS partition at LBA ");
        print_uint(start);
        console_puts(" size ");
        print_uint(sectors);
        console_puts(" sectors\n");
        if (fs_install_disk_at(start, sectors) < 0) {
            console_puts("\x1b[31minstall: failed, range overlaps or disk is too small\x1b[0m\n");
            return;
        }
        console_puts("\x1b[32minstall: HBFS partition ready\x1b[0m\n");
        return;
    }

    if (argc > 1 && streq(argv[1], "hbfs-auto")) {
        console_puts("\x1b[33minstall:\x1b[0m creating/formatting HBFS partition\n");
        if (fs_install_disk() < 0) {
            console_puts("\x1b[31minstall: failed, no writable space for HBFS\x1b[0m\n");
            return;
        }
        console_puts("\x1b[32minstall: HBFS partition ready\x1b[0m\n");
        cmd_diskmgr(0, 0);
        return;
    }

    if (!streq(argv[1], "auto")) {
        console_puts("usage: install [auto|status|format|part <start_lba> <sectors>|hbfs-auto|hbfs-part <start_lba> <sectors>]\n");
        return;
    }

    console_puts("\x1b[33minstall:\x1b[0m creating/formatting FAT32 partition\n");
    if (fs_install_disk_fat32() < 0) {
        console_puts("\x1b[31minstall: failed: \x1b[0m");
        console_puts(fs_last_error());
        console_putchar('\n');
        return;
    }
    console_puts("\x1b[32minstall: FAT32 partition ready\x1b[0m\n");

    /* 只准备存储是不够的：磁盘还需要引导器才能脱离 DVD 独立启动。
     * 旧实现到这里就结束，MBR 前 446 字节始终为空，BIOS 读完直接报
     * "无可引导设备"——这正是"install auto 后弹出 ISO 就起不来"的根因。
     * 用户要求 BIOS 走 GRUB（UEFI 走 Limine），这里装 GRUB。 */
    console_puts("\x1b[33minstall:\x1b[0m installing GRUB boot loader (BIOS)\n");
    if (fs_install_boot_grub() < 0) {
        console_puts("\x1b[31minstall: boot loader failed: \x1b[0m");
        console_puts(fs_last_error());
        console_putchar('\n');
        console_puts("  storage is ready, but the disk is NOT bootable.\n");
        cmd_diskmgr(0, 0);
        return;
    }

    /* 内核镜像：引导器经 multiboot2 module2 把完整 ELF 交给我们（内核自身
     * 在内存里只有 LOAD 段、没有 ELF 头，不能直接当文件写）。拿不到时明确
     * 告知，磁盘仍会引导到 GRUB，但会停在菜单（找不到 /boot/hbos.bin）。 */
    uint32_t klen = 0;
    const uint8_t *kimg = fs_boot_module_image(&klen);
    if (kimg && klen) {
        console_puts("\x1b[33minstall:\x1b[0m writing kernel image to /boot/hbos.bin (");
        print_uint(klen);
        console_puts(" bytes)\n");
        if (fs_install_boot_kernel(kimg, klen) < 0) {
            console_puts("\x1b[31minstall: kernel image failed: \x1b[0m");
            console_puts(fs_last_error());
            console_putchar('\n');
        } else {
            console_puts("\x1b[32minstall: bootable disk ready\x1b[0m");
            console_puts(" — remove the DVD and boot from the hard disk\n");
        }
    } else {
        console_puts("\x1b[33minstall: warning:\x1b[0m no kernel module supplied by the boot loader\n");
        console_puts("  GRUB is installed, but /boot/hbos.bin is missing, so the disk\n");
        console_puts("  will stop at the GRUB menu. Boot the ISO with the kernel passed\n");
        console_puts("  as module2 (see Makefile) and re-run install auto.\n");
    }
    cmd_diskmgr(0, 0);
}

/* mount <n>：挂载分区表里的第 n 个分区（1 起）。
 * 只在还没挂盘时可用 —— 换后端要重建 VFS，当前没有安全路径。 */
static void cmd_mount(int argc, char **argv) {
    if (argc < 2) {
        /* 不带参数时直接把分区表打出来，省得再敲一次 diskmgr */
        print_partitions(block_sector_count());
        console_puts("\nusage: mount <n>   挂载第 n 个分区\n\n");
        return;
    }
    uint32_t idx = 0;
    if (parse_u32(argv[1], &idx) < 0 || idx == 0) {
        console_puts("\x1b[31mmount: 分区号必须是正整数\x1b[0m\n");
        return;
    }
    if (fs_mount_partition((int)idx) == 0) {
        console_puts("\x1b[32mmounted\x1b[0m: p");
        print_uint(idx);
        console_puts(" (");
        console_puts(fs_backend_name());
        console_puts(")\n");
    } else {
        console_puts("\x1b[31mmount failed\x1b[0m: ");
        console_puts(fs_last_error());
        console_putchar('\n');
    }
}

void tool_disk_init(void) {
    static const command_t cmds[] = {
        {"diskmgr", CMD_GROUP_FILE, "Show disk usage map", "diskmgr", cmd_diskmgr},
        {"disk", CMD_GROUP_FILE, "Show disk usage map", "disk", cmd_diskmgr},
        {"mount", CMD_GROUP_FILE, "Mount partition N", "mount <n>", cmd_mount},
        {"install", CMD_GROUP_SYSTEM, "Show installer or prepare FAT32 storage", "install [auto|status|format|part <start_lba> <sectors>|hbfs-auto|hbfs-part <start_lba> <sectors>]", cmd_install},
        {"setup", CMD_GROUP_SYSTEM, "Show installer or prepare FAT32 storage", "setup [auto|status|format|part <start_lba> <sectors>|hbfs-auto|hbfs-part <start_lba> <sectors>]", cmd_install},
    };
    for (size_t i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++)
        cmd_register(&cmds[i]);
}
