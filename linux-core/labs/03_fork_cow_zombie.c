#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

static char read_proc_state(pid_t pid) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/stat", pid);
    FILE *fp = fopen(path, "r");
    if (!fp) return '\0';

    char buf[1024];
    size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
    fclose(fp);
    if (n == 0) return '\0';
    buf[n] = '\0';

    /* Safe parsing: comm is wrapped in (...) and may contain spaces; find last ')' */
    char *rparen = strrchr(buf, ')');
    if (!rparen || rparen[1] != ' ' || rparen[2] == '\0') {
        return '\0';
    }
    return rparen[2];
}

int main(void) {
    printf("=== Lab 03: fork() Copy-On-Write & Zombie State ===\n\n");

    const size_t pagesize = (size_t)sysconf(_SC_PAGESIZE);
    const size_t region_size = 32 * 1024 * 1024; /* 32 MiB */

    char *mem = mmap(NULL, region_size, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) {
        perror("mmap");
        return 1;
    }

    /* Touch every page in the parent so physical frames are allocated & mapped */
    for (size_t off = 0; off < region_size; off += pagesize) {
        mem[off] = 1;
    }
    printf("[Parent] Allocated & touched %zu MiB (%zu pages).\n",
           region_size / (1024 * 1024), region_size / pagesize);

    /*
     * CRITICAL: Flush stdio buffers before fork()!
     * Otherwise buffered bytes in user space are COW-copied to child and printed twice.
     */
    fflush(stdout);

    /* Part 1: Observe Copy-On-Write Minor Page Faults in Child 1 */
    pid_t child1 = fork();
    if (child1 < 0) {
        perror("fork child1");
        munmap(mem, region_size);
        return 1;
    }
    if (child1 == 0) {
        struct rusage ru_before, ru_after;
        getrusage(RUSAGE_SELF, &ru_before);

        /* Reading first shouldn't trigger COW faults */
        volatile long sum = 0;
        for (size_t off = 0; off < region_size; off += pagesize) {
            sum += mem[off];
        }
        (void)sum;
        struct rusage ru_mid;
        getrusage(RUSAGE_SELF, &ru_mid);

        /* Writing 1 byte per page triggers COW allocation on every shared page */
        for (size_t off = 0; off < region_size; off += pagesize) {
            mem[off] = 2;
        }
        getrusage(RUSAGE_SELF, &ru_after);

        long read_faults = ru_mid.ru_minflt - ru_before.ru_minflt;
        long cow_faults = ru_after.ru_minflt - ru_mid.ru_minflt;
        printf("[Child 1] Read-only minor faults: %ld\n", read_faults);
        printf("[Child 1] Write (COW) minor faults: %ld (expected ~%zu)\n",
               cow_faults, region_size / pagesize);
        fflush(stdout);
        assert(cow_faults > 1000);
        _exit(0);
    }

    int status = 0;
    if (waitpid(child1, &status, 0) != child1 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "Child 1 failed!\n");
        munmap(mem, region_size);
        return 1;
    }

    /* Check parent's memory was unaffected by child's writes */
    assert(mem[0] == 1);
    assert(mem[region_size - pagesize] == 1);
    printf("[Parent] Confirmed parent pages remain intact (mem[0]=%d).\n\n", mem[0]);
    fflush(stdout);

    /* Part 2: Observe Zombie ('Z') state before waitpid() */
    pid_t child2 = fork();
    if (child2 < 0) {
        perror("fork child2");
        munmap(mem, region_size);
        return 1;
    }
    if (child2 == 0) {
        _exit(42);
    }

    /* Give child2 time to exit and enter Zombie state before reaping */
    usleep(100000);
    char state = read_proc_state(child2);
    printf("[Parent] Observed child2 (pid=%d) /proc/%d/stat state before waitpid: '%c'\n",
           child2, child2, state ? state : '?');
    assert(state == 'Z');

    pid_t reaped = waitpid(child2, &status, 0);
    assert(reaped == child2);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 42);
    printf("[Parent] Reaped child2 (pid=%d), exit code=%d.\n", reaped, WEXITSTATUS(status));

    char after_state = read_proc_state(child2);
    printf("[Parent] /proc/%d/stat after waitpid: %s\n",
           child2, after_state == '\0' ? "GONE (cleaned up)" : "STILL EXISTS");
    assert(after_state == '\0');

    munmap(mem, region_size);
    printf("\nLab 03 assertions PASSED.\n");
    return 0;
}
