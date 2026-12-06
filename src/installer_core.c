/**
 * @file    installer_core.c
 * @brief   archinstall 风格安装核心实现（GPT/MBR 分区表、多分区格式化、系统配置写入）
 */
#include "installer_core.h"
#include "block.h"
#include "ext2.h"
#include "fat32.h"
#include "fs.h"
#include "string.h"
#include "vfs.h"
#include "xfs.h"

static void str_set(char *dst, uint32_t cap, const char *src) {
    if (!dst || cap == 0) return;
    uint32_t i = 0;
    if (src) {
        for (; i + 1 < cap && src[i]; i++) dst[i] = src[i];
    }
    dst[i] = '\0';
}

static void append_text(char *dst, uint32_t cap, const char *src) {
    if (!dst || !src || cap == 0) return;
    uint32_t pos = (uint32_t)strlen(dst);
    for (uint32_t i = 0; src[i] && pos + 1 < cap; i++) dst[pos++] = src[i];
    dst[pos] = '\0';
}

static void append_u32_dec(char *dst, uint32_t cap, uint32_t v) {
    char tmp[16];
    int n = 0;
    if (v == 0) { append_text(dst, cap, "0"); return; }
    while (v && n < 15) { tmp[n++] = (char)('0' + (v % 10u)); v /= 10u; }
    char rev[16];
    for (int i = 0; i < n; i++) rev[i] = tmp[n - 1 - i];
    rev[n] = '\0';
    append_text(dst, cap, rev);
}

static int inst_blk_write(void *ctx, uint64_t lba, const void *buf) {
    (void)ctx;
    if (lba > 0xFFFFFFFFULL) return -1;
    return block_write_sector((uint32_t)lba, buf);
}

static int write_vfs_text(const char *path, const char *text) {
    vfs_node_t *f = vfs_lookup(path);
    if (!f) f = vfs_create(path);
    if (!f) return -1;
    (void)vfs_truncate(f, 0);
    return (vfs_write(f, 0, text, (uint32_t)strlen(text)) < 0) ? -1 : 0;
}

static void ensure_dir_tree(const char *path) {
    char buf[128];
    uint32_t len = (uint32_t)strlen(path);
    if (!len || len >= sizeof(buf)) return;
    for (uint32_t i = 1; i <= len; i++) {
        if (path[i] == '/' || path[i] == '\0') {
            memcpy(buf, path, i);
            buf[i] = '\0';
            if (!vfs_lookup_nofollow(buf)) (void)vfs_mkdir(buf);
            if (path[i] == '\0') break;
        }
    }
}

void inst_plan_rebuild_auto(inst_plan_t *plan) {
    if (!plan) return;
    uint64_t secs = plan->disk_sectors ? plan->disk_sectors : 262144ULL;
    partition_plan_entry_t raw[INST_MAX_PARTS];
    uint32_t r_mib = plan->root_mib;
    uint32_t s_mib = plan->with_swap ? (plan->swap_mib ? plan->swap_mib : 16u) : 0u;
    uint32_t h_mib = plan->with_home ? (plan->home_mib ? plan->home_mib : 32u) : 0u;

    int n = partition_make_auto_layout(plan->scheme, secs, plan->root_fs,
                                       r_mib, s_mib, h_mib, plan->with_esp,
                                       raw, INST_MAX_PARTS);
    if (n < 0) n = 0;
    plan->part_count = n;
    for (int i = 0; i < n; i++) {
        plan->parts[i].part = raw[i];
        if (raw[i].type == PART_TYPE_BIOS_BOOT) {
            str_set(plan->parts[i].fs, sizeof(plan->parts[i].fs), "biosboot");
            str_set(plan->parts[i].mountpoint, sizeof(plan->parts[i].mountpoint), "none");
            str_set(plan->parts[i].label, sizeof(plan->parts[i].label), "BIOSBOOT");
        } else if (raw[i].type == PART_TYPE_ESP) {
            str_set(plan->parts[i].fs, sizeof(plan->parts[i].fs), "fat32");
            str_set(plan->parts[i].mountpoint, sizeof(plan->parts[i].mountpoint), "/boot/efi");
            str_set(plan->parts[i].label, sizeof(plan->parts[i].label), "EFI");
        } else if (raw[i].type == PART_TYPE_SWAP) {
            str_set(plan->parts[i].fs, sizeof(plan->parts[i].fs), "swap");
            str_set(plan->parts[i].mountpoint, sizeof(plan->parts[i].mountpoint), "[SWAP]");
            str_set(plan->parts[i].label, sizeof(plan->parts[i].label), "SWAP");
        } else if (strcmp(raw[i].name, "HBOS Home") == 0) {
            const char *hfs = plan->home_fs[0] ? plan->home_fs : plan->root_fs;
            str_set(plan->parts[i].fs, sizeof(plan->parts[i].fs), hfs);
            str_set(plan->parts[i].mountpoint, sizeof(plan->parts[i].mountpoint), "/home");
            str_set(plan->parts[i].label, sizeof(plan->parts[i].label), "HOME");
        } else {
            str_set(plan->parts[i].fs, sizeof(plan->parts[i].fs), plan->root_fs);
            str_set(plan->parts[i].mountpoint, sizeof(plan->parts[i].mountpoint), "/");
            str_set(plan->parts[i].label, sizeof(plan->parts[i].label), "HBOS");
        }
    }
}

void inst_plan_init_default(inst_plan_t *plan, uint64_t disk_sectors) {
    if (!plan) return;
    memset(plan, 0, sizeof(*plan));
    plan->disk_sectors = disk_sectors ? disk_sectors : 262144ULL;
    plan->scheme = PART_SCHEME_GPT;
    plan->with_esp = 0;
    plan->with_home = 0;
    plan->with_swap = 0;
    str_set(plan->root_fs, sizeof(plan->root_fs), "ext4");
    str_set(plan->home_fs, sizeof(plan->home_fs), "ext4");
    str_set(plan->hostname, sizeof(plan->hostname), "hbos-workstation");
    str_set(plan->username, sizeof(plan->username), "hbos");
    str_set(plan->password, sizeof(plan->password), "hbos");
    str_set(plan->timezone, sizeof(plan->timezone), "Asia/Shanghai");
    str_set(plan->profile, sizeof(plan->profile), "hive");
    str_set(plan->hpt_style, sizeof(plan->hpt_style), "apt");
    str_set(plan->gpu_driver, sizeof(plan->gpu_driver), "linux-gpu-drm");
    inst_plan_rebuild_auto(plan);
}

int inst_plan_add_part(inst_plan_t *plan, uint32_t mib, const char *fs,
                       const char *mountpoint, const char *label) {
    if (!plan || plan->part_count >= INST_MAX_PARTS || mib < 4u) return -1;
    uint64_t end_limit = (plan->scheme == PART_SCHEME_GPT && plan->disk_sectors > 64)
                             ? (plan->disk_sectors - 34ULL) : plan->disk_sectors;
    uint64_t start = 2048ULL;
    for (int i = 0; i < plan->part_count; i++) {
        uint64_t pe = plan->parts[i].part.start_lba + plan->parts[i].part.sectors;
        if (pe > start) start = (pe + 2047ULL) & ~2047ULL;
    }
    uint64_t secs = (uint64_t)mib * 2048ULL;
    if (start + secs > end_limit) return -1;

    inst_part_spec_t *sp = &plan->parts[plan->part_count++];
    memset(sp, 0, sizeof(*sp));
    sp->part.start_lba = start;
    sp->part.sectors = secs;
    if (fs && strcmp(fs, "swap") == 0) sp->part.type = PART_TYPE_SWAP;
    else if (fs && strcmp(fs, "fat32") == 0) {
        sp->part.type = (mountpoint && strcmp(mountpoint, "/boot/efi") == 0)
                             ? PART_TYPE_ESP : PART_TYPE_FAT32_LBA;
    } else {
        sp->part.type = PART_TYPE_LINUX;
    }
    sp->part.bootable = (mountpoint && strcmp(mountpoint, "/") == 0) ? 1u : 0u;
    str_set(sp->part.name, sizeof(sp->part.name), label ? label : "PART");
    str_set(sp->fs, sizeof(sp->fs), fs ? fs : "ext4");
    str_set(sp->mountpoint, sizeof(sp->mountpoint), mountpoint ? mountpoint : "/data");
    str_set(sp->label, sizeof(sp->label), label ? label : "PART");
    return 0;
}

int inst_plan_del_part(inst_plan_t *plan, int index) {
    if (!plan || index < 0 || index >= plan->part_count) return -1;
    if (plan->parts[index].part.type == PART_TYPE_BIOS_BOOT) return -1;
    for (int i = index; i + 1 < plan->part_count; i++) {
        plan->parts[i] = plan->parts[i + 1];
    }
    plan->part_count--;
    return 0;
}

static int format_non_root_part(const inst_part_spec_t *sp) {
    uint32_t lba = (uint32_t)sp->part.start_lba;
    uint32_t secs = (uint32_t)sp->part.sectors;
    const char *lbl = sp->label[0] ? sp->label : "HBOS";
    if (strcmp(sp->fs, "ext4") == 0)  return ext4_format(lba, secs, lbl);
    if (strcmp(sp->fs, "xfs") == 0)   return xfs_format(lba, secs, lbl);
    if (strcmp(sp->fs, "ext2") == 0)  return ext2_format(lba, secs, lbl);
    if (strcmp(sp->fs, "fat32") == 0) return fat32_format(lba, secs, lbl);
    if (strcmp(sp->fs, "swap") == 0) {
        /* 写最小 Linux swap v1 签名页 ("SWAPSPACE2")，避免内核误判 */
        uint8_t sec[512];
        memset(sec, 0, sizeof(sec));
        sec[0] = 1;
        if (block_write_sector(lba + 2u, sec) < 0) return -1;
        memset(sec, 0, sizeof(sec));
        memcpy(sec + 502, "SWAPSPACE2", 10);
        return block_write_sector(lba + 7u, sec);
    }
    return 0;
}

static void report(inst_progress_fn cb, void *ud, int pct, const char *msg) {
    if (cb) cb(pct, msg, ud);
}

static int fail_step(char *err_buf, uint32_t err_cap, const char *msg) {
    if (err_buf && err_cap) str_set(err_buf, err_cap, msg);
    return -1;
}

static int inst_format_http_source(const char *url, char *out, uint32_t cap) {
    if (!url || strncmp(url, "http://", 7) != 0) return -1;
    const char *p = url + 7;
    char host[128];
    uint32_t hlen = 0;
    while (*p && *p != ':' && *p != '/' && hlen + 1 < sizeof(host)) host[hlen++] = *p++;
    host[hlen] = '\0';
    if (!hlen) return -1;
    char port[16];
    uint32_t plen = 0;
    if (*p == ':') {
        p++;
        while (*p >= '0' && *p <= '9' && plen + 1 < sizeof(port)) port[plen++] = *p++;
    }
    if (plen == 0) { port[0] = '8'; port[1] = '0'; plen = 2; }
    port[plen] = '\0';
    const char *path = (*p == '/') ? p : "/hpt";
    out[0] = '\0';
    append_text(out, cap, "http|");
    append_text(out, cap, host);
    append_text(out, cap, "|");
    append_text(out, cap, port);
    append_text(out, cap, "|");
    append_text(out, cap, path);
    append_text(out, cap, "\n");
    return 0;
}

static void build_fstab(const inst_plan_t *plan, char *out, uint32_t cap) {
    out[0] = '\0';
    append_text(out, cap, "# HBOS /etc/fstab (generated by hbos-install)\n");
    append_text(out, cap, "# <device>      <mountpoint>  <type>  <options>       <lba>  <sectors>\n");
    int part_no = 1;
    for (int i = 0; i < plan->part_count; i++) {
        const inst_part_spec_t *sp = &plan->parts[i];
        if (strcmp(sp->fs, "biosboot") == 0) { part_no++; continue; }
        append_text(out, cap, "/dev/sda");
        append_u32_dec(out, cap, (uint32_t)part_no);
        append_text(out, cap, "  ");
        append_text(out, cap, sp->mountpoint[0] ? sp->mountpoint : "none");
        append_text(out, cap, "  ");
        append_text(out, cap, strcmp(sp->fs, "fat32") == 0 ? "vfat" : sp->fs);
        append_text(out, cap, strcmp(sp->fs, "swap") == 0 ? "  sw  0  0  # lba=" : "  defaults  0  1  # lba=");
        append_u32_dec(out, cap, (uint32_t)sp->part.start_lba);
        append_text(out, cap, "\n");
        part_no++;
    }
}

int inst_execute(const inst_plan_t *plan, inst_progress_fn cb, void *ud,
                 char *err_buf, uint32_t err_cap) {
    if (!plan || plan->part_count <= 0)
        return fail_step(err_buf, err_cap, "安装方案缺少有效分区");

    report(cb, ud, 5, "初始化块设备 (AHCI/NVMe/ATA)...");
    if (block_init() < 0)
        return fail_step(err_buf, err_cap, "未检测到可写硬盘，无法继续安装");

    uint64_t total = (uint64_t)block_sector_count();
    if (total < 16384ULL)
        return fail_step(err_buf, err_cap, "磁盘容量小于 8 MiB，无法安装");

    int root_idx = -1;
    partition_plan_entry_t raw_parts[INST_MAX_PARTS];
    for (int i = 0; i < plan->part_count; i++) {
        raw_parts[i] = plan->parts[i].part;
        if (strcmp(plan->parts[i].mountpoint, "/") == 0) root_idx = i;
    }
    if (root_idx < 0) {
        for (int i = 0; i < plan->part_count; i++) {
            if (strcmp(plan->parts[i].fs, "ext4") == 0 ||
                strcmp(plan->parts[i].fs, "xfs") == 0 ||
                strcmp(plan->parts[i].fs, "ext2") == 0 ||
                strcmp(plan->parts[i].fs, "fat32") == 0) {
                root_idx = i;
                break;
            }
        }
    }
    if (root_idx < 0)
        return fail_step(err_buf, err_cap, "必须至少包含一个挂载到 '/' 的根分区");

    report(cb, ud, 18,
           plan->scheme == PART_SCHEME_GPT
               ? "写入 GPT 主/备分区表与保护性 MBR..."
               : "写入 MBR / 扩展 EBR 分区表...");
    if (plan->scheme == PART_SCHEME_GPT) {
        if (partition_write_gpt(inst_blk_write, NULL, total, raw_parts, plan->part_count) < 0)
            return fail_step(err_buf, err_cap, "GPT 分区表写入失败");
    } else {
        if (partition_write_mbr(inst_blk_write, NULL, raw_parts, plan->part_count) < 0)
            return fail_step(err_buf, err_cap, "MBR 分区表写入失败");
    }

    report(cb, ud, 32, "格式化附加分区 (/boot/efi / /home / swap)...");
    for (int i = 0; i < plan->part_count; i++) {
        if (i == root_idx) continue;
        if (format_non_root_part(&plan->parts[i]) < 0)
            return fail_step(err_buf, err_cap, "格式化附加分区失败");
    }

    report(cb, ud, 48, "格式化并挂载根分区 '/'...");
    const inst_part_spec_t *rp = &plan->parts[root_idx];
    if (fs_format_and_mount(rp->fs, (uint32_t)rp->part.start_lba,
                            (uint32_t)rp->part.sectors, "HBOS") < 0)
        return fail_step(err_buf, err_cap, fs_last_error());

    report(cb, ud, 64, "写入 GRUB 引导扇区、core.img 与 grub.cfg...");
    if (fs_install_boot_grub() < 0)
        return fail_step(err_buf, err_cap, fs_last_error());

    report(cb, ud, 76, "安装 HBOS 内核载荷 /boot/hbos.bin...");
    uint32_t klen = 0;
    const uint8_t *kimg = fs_boot_module_image(&klen);
    if (kimg && klen > 0) {
        if (fs_install_boot_kernel(kimg, klen) < 0)
            return fail_step(err_buf, err_cap, fs_last_error());
    }

    report(cb, ud, 88, "写入 /etc 系统配置 (fstab/hostname/passwd/hpt/gpu)...");
    ensure_dir_tree("/etc/hpt.d");
    ensure_dir_tree("/etc/hpt");
    ensure_dir_tree("/etc/hkernel");
    ensure_dir_tree("/lib/modules");
    ensure_dir_tree("/home");
    ensure_dir_tree("/tmp");
    ensure_dir_tree("/var/log");

    static char fstab[1024];
    build_fstab(plan, fstab, sizeof(fstab));
    (void)write_vfs_text("/etc/fstab", fstab);

    char tmp[256];
    str_set(tmp, sizeof(tmp), plan->hostname[0] ? plan->hostname : "hbos");
    append_text(tmp, sizeof(tmp), "\n");
    (void)write_vfs_text("/etc/hostname", tmp);

    str_set(tmp, sizeof(tmp), plan->timezone[0] ? plan->timezone : "UTC");
    append_text(tmp, sizeof(tmp), "\n");
    (void)write_vfs_text("/etc/timezone", tmp);

    str_set(tmp, sizeof(tmp), "root:x:0:0:root:/root:/bin/sh\n");
    if (plan->username[0] && strcmp(plan->username, "root") != 0) {
        append_text(tmp, sizeof(tmp), plan->username);
        append_text(tmp, sizeof(tmp), ":x:1000:1000:");
        append_text(tmp, sizeof(tmp), plan->username);
        append_text(tmp, sizeof(tmp), ":/home/");
        append_text(tmp, sizeof(tmp), plan->username);
        append_text(tmp, sizeof(tmp), ":/bin/sh\n");
        char hdir[64];
        str_set(hdir, sizeof(hdir), "/home/");
        append_text(hdir, sizeof(hdir), plan->username);
        ensure_dir_tree(hdir);
    }
    (void)write_vfs_text("/etc/passwd", tmp);

    str_set(tmp, sizeof(tmp), plan->profile[0] ? plan->profile : "hive");
    append_text(tmp, sizeof(tmp), "\n");
    (void)write_vfs_text("/etc/hbos-profile", tmp);

    str_set(tmp, sizeof(tmp),
            "PRETTY_NAME=\"HBOS Workstation\"\n"
            "ID=hbos\n"
            "VERSION_ID=\"0.1\"\n");
    (void)write_vfs_text("/etc/os-release", tmp);

    str_set(tmp, sizeof(tmp),
            "# /etc/hpt.d/config - HPT v2 configuration\nstyle=");
    append_text(tmp, sizeof(tmp), plan->hpt_style[0] ? plan->hpt_style : "apt");
    append_text(tmp, sizeof(tmp),
                "\nsources=debian,aur,hpt\n"
                "hpt_repo=https://pkg.hbos.local/hpt\n"
                "debian_mirror=https://mirrors.tuna.tsinghua.edu.cn/debian\n"
                "aur_mirror=https://mirrors.tuna.tsinghua.edu.cn/archlinux\n"
                "hkernel_updates=true\n");
    (void)write_vfs_text("/etc/hpt.d/config", tmp);

    if (plan->net_url[0]) {
        char src_line[256];
        if (inst_format_http_source(plan->net_url, src_line, sizeof(src_line)) == 0) {
            (void)write_vfs_text("/etc/hpt/sources.list", src_line);
        } else {
            str_set(tmp, sizeof(tmp), "deb ");
            append_text(tmp, sizeof(tmp), plan->net_url);
            append_text(tmp, sizeof(tmp), " stable main\n");
            (void)write_vfs_text("/etc/hpt/sources.list", tmp);
        }
    }

    if (plan->gpu_driver[0] && strcmp(plan->gpu_driver, "none") != 0) {
        str_set(tmp, sizeof(tmp), plan->gpu_driver);
        append_text(tmp, sizeof(tmp), "\n");
        (void)write_vfs_text("/etc/hkernel/autoload", tmp);
    }

    report(cb, ud, 96, "同步超级块、日志与元数据到磁盘...");
    if (fs_sync() < 0)
        return fail_step(err_buf, err_cap, "文件系统同步失败");

    report(cb, ud, 100, "安装完成！请移除安装介质并重启。");
    return 0;
}
