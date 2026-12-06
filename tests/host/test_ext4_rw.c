#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "hbos_shim.h"

#include "../../src/ext2.h"

extern void hbostest_open(const char *path, long base_lba);
extern void hbostest_close(void);

static int failures = 0;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); failures++; } } while (0)

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: %s <img.ext4>\n", argv[0]); return 2; }
    const char *path = argv[1];
    hbostest_open(path, 0);

    /* 32 MiB = 65536 sectors */
    CHECK(ext4_format(0, 65536u, "HBOS_EXT4") == 0, "ext4_format failed");

    ext2_fs_t fs;
    CHECK(ext4_mount(0, &fs) == 0, "ext4_mount failed: %s", ext2_last_error());
    CHECK(fs.read_only == 0, "ext4_mount must be R/W");
    CHECK(fs.has_metadata_csum == 1, "metadata_csum expected");
    CHECK(fs.inode_size == 256, "inode_size=256 expected");
    CHECK(fs.desc_size == 64, "desc_size=64 expected");

    int d1 = ext2_mkdir(&fs, EXT2_ROOT_INO, "boot");
    CHECK(d1 > 0, "mkdir boot (%d)", d1);
    int d2 = ext2_mkdir(&fs, (uint32_t)d1, "grub");
    CHECK(d2 > 0, "mkdir grub (%d)", d2);

    int f1 = ext2_create_file(&fs, (uint32_t)d2, "grub.cfg", EXT2_FT_REG_FILE);
    CHECK(f1 > 0, "create grub.cfg (%d)", f1);
    const char *cfg = "set timeout=1\nmenuentry \"HBOS\" {\n  multiboot2 /boot/hbos.bin\n}\n";
    CHECK(ext2_write_file(&fs, (uint32_t)f1, 0, (const uint8_t *)cfg, (uint32_t)strlen(cfg)) == (int)strlen(cfg),
          "write grub.cfg");

    /* Write large file (90 KiB) & sparse non-contiguous writes to test extent split */
    int f2 = ext2_create_file(&fs, EXT2_ROOT_INO, "big.bin", EXT2_FT_REG_FILE);
    CHECK(f2 > 0, "create big.bin");
    static uint8_t pat[90000];
    for (size_t i = 0; i < sizeof(pat); i++) pat[i] = (uint8_t)((i * 131u + 7u) & 0xFFu);
    CHECK(ext2_write_file(&fs, (uint32_t)f2, 0, pat, sizeof(pat)) == (int)sizeof(pat), "write big.bin");
    /* Fragmented sparse writes to trigger depth 0 -> depth 1 extent tree promotion */
    int f3 = ext2_create_file(&fs, EXT2_ROOT_INO, "frag.bin", EXT2_FT_REG_FILE);
    CHECK(f3 > 0, "create frag.bin");
    for (uint32_t k = 0; k < 10; k++) {
        uint8_t b[32];
        memset(b, (int)('A' + k), sizeof(b));
        CHECK(ext2_write_file(&fs, (uint32_t)f3, k * 8192u, b, sizeof(b)) == (int)sizeof(b),
              "write frag %u", k);
    }

    CHECK(ext2_truncate(&fs, (uint32_t)f2, 4096u) == 0, "truncate big.bin");
    int f4 = ext2_create_file(&fs, EXT2_ROOT_INO, "tmp.txt", EXT2_FT_REG_FILE);
    CHECK(f4 > 0, "create tmp.txt");
    CHECK(ext2_unlink(&fs, EXT2_ROOT_INO, "tmp.txt") == 0, "unlink tmp.txt");

    ext2_inode_t in_cfg;
    CHECK(ext2_read_inode(&fs, (uint32_t)f1, &in_cfg) == 0, "read inode grub.cfg");
    char got_cfg[128] = {0};
    int r = ext2_read_file(&fs, &in_cfg, 0, (uint8_t *)got_cfg, sizeof(got_cfg));
    CHECK(r == (int)strlen(cfg) && memcmp(got_cfg, cfg, strlen(cfg)) == 0, "read back grub.cfg");

    CHECK(ext2_sync(&fs) == 0, "ext2_sync failed");
    printf("test_ext4_rw: %s (%d failures)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
