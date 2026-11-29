#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile uint32_t clear_tid_word;

int main(void) {
    if (syscall(SYS_set_tid_address, (long)&clear_tid_word) < 0) {
        puts("HBOS_CLEARTID_KILL: set_tid_address failed");
        return 1;
    }

    pid_t child = fork();
    if (child < 0) {
        puts("HBOS_CLEARTID_KILL: fork failed");
        return 2;
    }
    if (child == 0) {
        for (;;) syscall(SYS_sched_yield);
    }

    if (kill(child, SIGKILL) < 0) {
        puts("HBOS_CLEARTID_KILL: kill failed");
        return 3;
    }
    int status = 0;
    if (waitpid(child, &status, 0) != child) {
        puts("HBOS_CLEARTID_KILL: waitpid failed");
        return 4;
    }
    puts("HBOS_CLEARTID_KILL: PASS");
    return 0;
}
