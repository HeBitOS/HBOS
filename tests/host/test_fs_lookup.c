#include <stdio.h>
#include <assert.h>
extern long clock(void);
#define CLOCKS_PER_SEC 1000000L
#include "../../src/fs.c"
void vfs_fs_lock(void) {}
void vfs_fs_unlock(void) {}
int main(void) {
    fs_high_water = 70000;
    fs.file_count = 69999;
    for (unsigned i = 0; i < fs_high_water; i++) {
        if (i == 9) continue;
        file_t *fi = fs_file_ensure(i);
        assert(fi != NULL);
        fi->used = 1;
        snprintf(fi->name, MAX_FILENAME, "usr/lib/library-%u.so", i);
    }
    assert(fs_find_file("/usr/lib/library-69999.so") == fs_file_at(69999));
    assert(!fs_find_file("usr/lib/library-9.so"));
    assert(!fs_find_file("missing.so"));
    file_t *f9 = fs_file_ensure(9);
    f9->used = 1;
    strcpy(f9->name, "created"); fs.file_count++;
    assert(fs_find_file("created") == f9);
    f9->used = 0; fs.file_count--;
    assert(!fs_find_file("created"));
    f9->used = 1; strcpy(f9->name, "reused"); fs.file_count++;
    assert(fs_find_file("reused") == f9);
    strcpy(f9->name, "renamed"); fs_name_index_valid = 0;
    assert(!fs_find_file("reused")); assert(fs_find_file("renamed") == f9);
    clock_t start = clock();
    for (int n = 0; n < 1000000; n++) {
        assert(fs_find_file("usr/lib/library-69999.so"));
        assert(!fs_find_file("missing.so"));
    }
    printf("FS lookup PASS: sparse table, create/delete/reuse, rename; 2M lookups %.3fs\n", (double)(clock()-start)/CLOCKS_PER_SEC);
}
