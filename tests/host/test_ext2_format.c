#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hbos_shim.h"
#include "ext2.h"

void hbostest_open(const char *path, long base_lba);

int main(int argc, char **argv) {
    const char *img = (argc > 1) ? argv[1] : "build/tmp/test_ext2_format.img";
    FILE *fp = fopen(img, "wb");
    assert(fp != NULL);
    static uint8_t zero[4096];
    for (int i = 0; i < 16 * 256; i++)
        assert(fwrite(zero, 1, sizeof(zero), fp) == sizeof(zero));
    fclose(fp);

    hbostest_open(img, 0);
    assert(ext2_format(0, 16U * 2048U, "HBOS") == 0);

    ext2_fs_t fs;
    memset(&fs, 0, sizeof(fs));
    assert(ext2_mount(0, &fs) == 0);
    int dir_ino = ext2_mkdir(&fs, EXT2_ROOT_INO, "boot");
    assert(dir_ino > 0);
    int f_ino = ext2_create_file(&fs, (uint32_t)dir_ino, "hello.txt",
                                 EXT2_FT_REG_FILE);
    assert(f_ino > 0);
    const char msg[] = "HBOS ext2 format OK\n";
    assert(ext2_write_file(&fs, (uint32_t)f_ino, 0, (const uint8_t *)msg,
                           (uint32_t)(sizeof(msg) - 1)) ==
           (int)(sizeof(msg) - 1));
    assert(ext2_sync(&fs) == 0);
    printf("ext2_format formatted + mounted + wrote OK\n");
    return 0;
}
