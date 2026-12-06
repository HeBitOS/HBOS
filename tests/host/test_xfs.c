#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "hbos_shim.h"

#include "../../src/xfs.h"

extern void hbostest_open(const char *path, long base_lba);

static int failures = 0;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); failures++; } } while (0)

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    hbostest_open(argv[1], 0);

    /* 32 MiB = 65536 sectors */
    CHECK(xfs_format(0, 65536U, "HBOS_XFS") == 0, "xfs_format failed");

    xfs_fs_t fs;
    CHECK(xfs_mount(0, &fs) == 0, "xfs_mount failed: %s", xfs_last_error());
    CHECK(fs.read_only == 0, "expected R/W XFS v5 mount");

    int d_boot = xfs_mkdir(&fs, fs.rootino, "boot");
    CHECK(d_boot > 0, "mkdir boot (%d)", d_boot);
    int d_grub = xfs_mkdir(&fs, (uint64_t)d_boot, "grub");
    CHECK(d_grub > 0, "mkdir grub (%d)", d_grub);

    int64_t f_cfg = xfs_create_file(&fs, (uint64_t)d_grub, "grub.cfg", XFS_FT_REG_FILE);
    CHECK(f_cfg > 0, "create grub.cfg");
    const char *cfg = "set timeout=1\nmenuentry \"HBOS-XFS\" {\n  multiboot2 /boot/hbos.bin\n}\n";
    CHECK(xfs_write_file(&fs, (uint64_t)f_cfg, 0, (const uint8_t *)cfg, (uint32_t)strlen(cfg)) == (int)strlen(cfg),
          "write grub.cfg");

    /* Write 90 KiB payload & read back */
    int64_t f_big = xfs_create_file(&fs, fs.rootino, "payload.bin", XFS_FT_REG_FILE);
    CHECK(f_big > 0, "create payload.bin");
    static uint8_t pat[90000];
    for (size_t i = 0; i < sizeof(pat); i++) pat[i] = (uint8_t)((i * 73U + 19U) & 0xFFU);
    CHECK(xfs_write_file(&fs, (uint64_t)f_big, 0, pat, sizeof(pat)) == (int)sizeof(pat), "write payload");

    xfs_inode_t ibig;
    CHECK(xfs_read_inode(&fs, (uint64_t)f_big, &ibig) == 0, "read inode payload");
    static uint8_t got[90000];
    CHECK(xfs_read_file(&fs, &ibig, 0, got, sizeof(got)) == (int)sizeof(got), "read payload");
    CHECK(memcmp(pat, got, sizeof(pat)) == 0, "payload mismatch");

    /* Create 25 entries in /etc to test sfdir -> XDB3 block promotion */
    int d_etc = xfs_mkdir(&fs, fs.rootino, "etc");
    CHECK(d_etc > 0, "mkdir etc");
    for (int i = 0; i < 25; i++) {
        char nm[32];
        snprintf(nm, sizeof(nm), "file_%02d.conf", i);
        int64_t f = xfs_create_file(&fs, (uint64_t)d_etc, nm, XFS_FT_REG_FILE);
        CHECK(f > 0, "create %s (%lld)", nm, (long long)f);
        CHECK(xfs_write_file(&fs, (uint64_t)f, 0, (const uint8_t *)nm, (uint32_t)strlen(nm)) == (int)strlen(nm),
              "write %s", nm);
    }

    uint64_t chk_ino = 0;
    CHECK(xfs_path_to_inode(&fs, "/etc/file_24.conf", &chk_ino) == 0 && chk_ino > 0, "lookup /etc/file_24.conf");
    CHECK(xfs_unlink(&fs, (uint64_t)d_etc, "file_03.conf") == 0, "unlink file_03.conf");
    CHECK(xfs_truncate(&fs, (uint64_t)f_big, 4096U) == 0, "truncate payload");
    CHECK(xfs_sync(&fs) == 0, "xfs_sync failed");

    printf("test_xfs: %s (%d failures)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
