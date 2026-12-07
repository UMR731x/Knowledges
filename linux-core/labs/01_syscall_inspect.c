#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static uint64_t now_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        perror("clock_gettime");
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

int main(void) {
    printf("=== Lab 01: Syscall, errno, and vDSO Inspection ===\n\n");

    /* 1. glibc wrapper vs raw syscall() */
    pid_t pid_glibc = getpid();
    long pid_raw = syscall(SYS_getpid);
    long tid_raw = syscall(SYS_gettid);
    printf("[1] PID via glibc getpid()      : %d\n", pid_glibc);
    printf("[1] PID via syscall(SYS_getpid) : %ld\n", pid_raw);
    printf("[1] TID via syscall(SYS_gettid) : %ld\n", tid_raw);

    /* 2. Direct SYS_write without stdio buffering */
    const char raw_msg[] = "[2] Direct output via syscall(SYS_write, STDOUT_FILENO, ...)\n";
    long written = syscall(SYS_write, STDOUT_FILENO, raw_msg, sizeof(raw_msg) - 1);
    if (written != (long)(sizeof(raw_msg) - 1)) {
        perror("SYS_write");
        return 1;
    }

    /* 3. errno thread-local error translation */
    const char *missing = "/tmp/linux_core_definitely_nonexistent_path_xyz";
    int bad_fd = open(missing, O_RDONLY);
    if (bad_fd < 0) {
        int saved_errno = errno;
        printf("[3] open(\"%s\") failed cleanly: errno=%d (%s)\n",
               missing, saved_errno, strerror(saved_errno));
    } else {
        close(bad_fd);
    }

    /* 4. Benchmark: vDSO fast path (clock_gettime) vs real syscall (SYS_getpid) */
    const int iters = 200000;
    volatile long sink = 0;

    uint64_t t0 = now_ns();
    for (int i = 0; i < iters; i++) {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        sink += ts.tv_nsec;
    }
    uint64_t t1 = now_ns();

    uint64_t t2 = now_ns();
    for (int i = 0; i < iters; i++) {
        sink += syscall(SYS_getpid);
    }
    uint64_t t3 = now_ns();

    double vdso_ns_per_call = (double)(t1 - t0) / (double)iters;
    double sys_ns_per_call = (double)(t3 - t2) / (double)iters;
    printf("\n[4] Overhead comparison (%d iterations, sink=%ld):\n", iters, (long)sink);
    printf("    clock_gettime (vDSO user-space) : %.2f ns/call (total %.3f ms)\n",
           vdso_ns_per_call, (double)(t1 - t0) / 1e6);
    printf("    syscall(SYS_getpid) (Ring0 trip): %.2f ns/call (total %.3f ms)\n",
           sys_ns_per_call, (double)(t3 - t2) / 1e6);

    /* 5. Observe key lines from /proc/self/status */
    printf("\n[5] Key identity & switch counters from /proc/self/status:\n");
    FILE *fp = fopen("/proc/self/status", "r");
    if (!fp) {
        perror("fopen /proc/self/status");
        return 1;
    }
    char line[256];
    while (fgets(line, sizeof(line), fp)) {
        if (strncmp(line, "Name:", 5) == 0 ||
            strncmp(line, "State:", 6) == 0 ||
            strncmp(line, "Tgid:", 5) == 0 ||
            strncmp(line, "Pid:", 4) == 0 ||
            strncmp(line, "Threads:", 8) == 0 ||
            strncmp(line, "voluntary_ctxt_switches:", 24) == 0 ||
            strncmp(line, "nonvoluntary_ctxt_switches:", 27) == 0) {
            printf("    %s", line);
        }
    }
    fclose(fp);

    return 0;
}
