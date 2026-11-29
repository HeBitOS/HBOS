#define _GNU_SOURCE
#include <pthread.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <stdlib.h>
#include <unistd.h>
#include <stdint.h>
#include <stdio.h>
#include <sched.h>

static int failures, ready, go;
static pthread_barrier_t barrier;
static void *worker(void *arg) {
    uintptr_t id = (uintptr_t)arg;
    __atomic_add_fetch(&ready, 1, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&go, __ATOMIC_ACQUIRE)) sched_yield();
    for (unsigned round = 0; round < 256; round++) {
        volatile uint64_t *p = mmap(0, 16384, PROT_READ | PROT_WRITE,
                                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) __atomic_add_fetch(&failures, 1, 0);
        uint64_t tag = (id << 32) | round;
        if (p != MAP_FAILED)
            for (unsigned j=0; j<2048; j++) p[j] = tag ^ j;
        pthread_barrier_wait(&barrier);
        if (p != MAP_FAILED) {
        if (mprotect((void *)p, 16384, PROT_READ) != 0)
            __atomic_add_fetch(&failures, 1, 0);
        for (unsigned j=0; j<2048; j++)
            if (p[j] != (tag ^ j)) { __atomic_add_fetch(&failures, 1, 0); break; }
        if (munmap((void *)p, 16384) != 0)
            __atomic_add_fetch(&failures, 1, 0);
        }
        pthread_barrier_wait(&barrier);
    }
    return 0;
}
static uint64_t *cow_page;
static int cow_stop;
static void *cow_writer(void *arg) {
    unsigned id = (uintptr_t)arg;
    while (!__atomic_load_n(&cow_stop, __ATOMIC_ACQUIRE)) {
        __atomic_add_fetch(&cow_page[id * 512], 1, __ATOMIC_RELAXED);
        sched_yield();
    }
    return 0;
}
static int test_cow(void) {
    pthread_t writers[4];
    cow_page = mmap(0, 16384, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (cow_page == MAP_FAILED) return 1;
    for (uintptr_t i=0; i<4; i++)
        if (pthread_create(&writers[i], 0, cow_writer, (void *)i)) _exit(10);
    int failed = 0;
    for (int round=0; round<16; round++) {
        pid_t child = fork();
        if (!child) {
            uint64_t snapshot[4];
            for (int i=0; i<4; i++) snapshot[i] = cow_page[i*512];
            for (int i=0; i<100; i++) sched_yield();
            for (int i=0; i<4; i++)
                if (snapshot[i] != cow_page[i*512]) _exit(11);
            _exit(0);
        }
        int status = 0;
        if (child < 0 || waitpid(child, &status, 0) != child ||
            !WIFEXITED(status) || WEXITSTATUS(status)) { failed = 1; break; }
    }
    __atomic_store_n(&cow_stop, 1, __ATOMIC_RELEASE);
    for (int i=0; i<4; i++) pthread_join(writers[i], 0);
    munmap(cow_page, 16384);
    return failed;
}
static int stream_fd[4][2];
static void *stream_worker(void *arg) {
    uintptr_t n = (uintptr_t)arg;
    unsigned pair = n / 2, reader = n & 1;
    unsigned char buffer[257];
    size_t done = 0, total = 256 * 1024;
    while (done < total) {
        size_t count = total - done;
        if (count > sizeof(buffer)) count = sizeof(buffer);
        if (!reader)
            for (size_t j=0; j<count; j++) buffer[j] = (done+j)*131+pair;
        ssize_t result = reader ? read(stream_fd[pair][1], buffer, count) :
                                  write(stream_fd[pair][0], buffer, count);
        if (result <= 0) { __atomic_add_fetch(&failures, 1, 0); break; }
        if (reader)
            for (ssize_t j=0; j<result; j++)
                if (buffer[j] != (unsigned char)((done+j)*131+pair)) {
                    __atomic_add_fetch(&failures, 1, 0); break;
                }
        done += result;
    }
    return 0;
}
static int test_stream(void) {
    pthread_t threads[8];
    for (int i=0; i<4; i++)
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, stream_fd[i])) return 1;
    for (uintptr_t i=0; i<8; i++)
        if (pthread_create(&threads[i], 0, stream_worker, (void *)i)) _exit(12);
    for (int i=0; i<8; i++) pthread_join(threads[i], 0);
    for (int i=0; i<4; i++) { close(stream_fd[i][0]); close(stream_fd[i][1]); }
    return failures != 0;
}
static int test_copyout_exec(void) {
    unsigned char *page = mmap(0, 4096, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    int fds[2], status;
    if (page == MAP_FAILED || pipe(fds)) return 1;
    *page = 42;
    unsigned char byte = 99;
    if (write(fds[1], &byte, 1) != 1) return 2;
    pid_t child = fork();
    if (!child) _exit(read(fds[0], page, 1) == 1 && *page == 99 ? 0 : 1);
    if (child < 0 || waitpid(child, &status, 0) != child || status || *page != 42)
        return 3;
    close(fds[0]); close(fds[1]); munmap(page, 4096);
    child = fork();
    if (!child) {
        char command[96];
        snprintf(command, sizeof(command), "test $$ = %d || exit 8; exit 7", (int)getpid());
        execl("/usr/bin/bash", "bash", "--noprofile", "--norc", "-c", command, (char *)0);
        _exit(9);
    }
    if (child < 0 || waitpid(child, &status, 0) != child ||
        !WIFEXITED(status) || WEXITSTATUS(status) != 7) return 4;
    return 0;
}

int main(void) {
    pthread_t threads[4];
    if (pthread_barrier_init(&barrier, 0, 4)) return 1;
    for (uintptr_t i=0; i<4; i++)
        if (pthread_create(&threads[i], 0, worker, (void *)(i+1))) return 2;
    while (__atomic_load_n(&ready, __ATOMIC_ACQUIRE) < 4) sched_yield();
    __atomic_store_n(&go, 1, __ATOMIC_RELEASE);
    for (int i=0; i<4; i++) if (pthread_join(threads[i], 0)) return 3;
    if (failures) { printf("HBOS_SMP_VM: FAIL %d\n",failures); return 4; }
    puts("HBOS_SMP_VM: PASS (4 threads, 1024 concurrent mappings)");
    if (test_cow()) { puts("HBOS_SMP_COW: FAIL"); return 5; }
    puts("HBOS_SMP_COW: PASS (4 writers, 16 fork snapshots)");
    if (test_stream()) { puts("HBOS_SMP_UNIX: FAIL"); return 6; }
    puts("HBOS_SMP_UNIX: PASS (4 streams, 8 threads, 1 MiB)");
    int r = test_copyout_exec();
    if (r) { printf("HBOS_COPYOUT_EXEC: FAIL %d\n", r); return 7; }
    puts("HBOS_COPYOUT_EXEC: PASS (private kernel write, PID, exit status)");
    return 0;
}
