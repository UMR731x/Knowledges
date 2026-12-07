#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>

static size_t count_resident(void *addr, size_t len, size_t pagesize) {
    size_t npages = (len + pagesize - 1) / pagesize;
    unsigned char *vec = calloc(npages, 1);
    assert(vec != NULL);

    if (mincore(addr, len, vec) != 0) {
        perror("mincore");
        free(vec);
        exit(1);
    }

    size_t resident = 0;
    for (size_t i = 0; i < npages; i++) {
        if (vec[i] & 1U) {
            resident++;
        }
    }
    free(vec);
    return resident;
}

int main(void) {
    printf("=== Lab 04: Virtual Memory, Demand Paging, mincore & MAP_SHARED ===\n\n");

    const size_t pagesize = (size_t)sysconf(_SC_PAGESIZE);
    const size_t region_size = 16 * 1024 * 1024; /* 16 MiB */
    const size_t total_pages = region_size / pagesize;
    const size_t half_size = region_size / 2;
    const size_t half_pages = total_pages / 2;

    /* Part 1: Demand Paging + mincore + MADV_DONTNEED */
    char *mem = mmap(NULL, region_size, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) {
        perror("mmap anon");
        return 1;
    }

    size_t res0 = count_resident(mem, region_size, pagesize);
    printf("[Part 1] Mapped %zu MiB (%zu pages) anonymously. Resident right after mmap(): %zu pages\n",
           region_size / (1024 * 1024), total_pages, res0);
    assert(res0 == 0);

    struct rusage ru_before, ru_after;
    getrusage(RUSAGE_SELF, &ru_before);
    for (size_t off = 0; off < half_size; off += pagesize) {
        mem[off] = (char)0xA5;
    }
    getrusage(RUSAGE_SELF, &ru_after);

    size_t res1 = count_resident(mem, region_size, pagesize);
    long faults = ru_after.ru_minflt - ru_before.ru_minflt;
    printf("[Part 1] Touched first half (%zu MiB). Resident: %zu pages, minor faults delta: %ld\n",
           half_size / (1024 * 1024), res1, faults);
    assert(res1 == half_pages);
    assert(faults > 0);

    if (madvise(mem, region_size, MADV_DONTNEED) != 0) {
        perror("madvise MADV_DONTNEED");
        munmap(mem, region_size);
        return 1;
    }

    size_t res2 = count_resident(mem, region_size, pagesize);
    printf("[Part 1] After madvise(MADV_DONTNEED). Resident: %zu pages\n", res2);
    assert(res2 == 0);

    /* Re-reading anonymous private pages after MADV_DONTNEED must yield zeroes */
    assert(mem[0] == 0);
    assert(mem[half_size - pagesize] == 0);
    printf("[Part 1] Verified re-read after MADV_DONTNEED yields zeroed pages.\n\n");

    munmap(mem, region_size);

    /* Part 2: File-backed MAP_SHARED persistence */
    char tmpl[] = "/tmp/linux_core_lab04_XXXXXX";
    int fd = mkstemp(tmpl);
    if (fd < 0) {
        perror("mkstemp");
        return 1;
    }

    if (ftruncate(fd, (off_t)pagesize) != 0) {
        perror("ftruncate");
        close(fd);
        unlink(tmpl);
        return 1;
    }

    char *fmap = mmap(NULL, pagesize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (fmap == MAP_FAILED) {
        perror("mmap file");
        close(fd);
        unlink(tmpl);
        return 1;
    }

    const char payload[] = "Written directly via MAP_SHARED page mapping!";
    memcpy(fmap, payload, sizeof(payload));
    if (msync(fmap, pagesize, MS_SYNC) != 0) {
        perror("msync");
        munmap(fmap, pagesize);
        close(fd);
        unlink(tmpl);
        return 1;
    }
    munmap(fmap, pagesize);

    char verify_buf[128] = {0};
    ssize_t n = pread(fd, verify_buf, sizeof(payload), 0);
    assert(n == (ssize_t)sizeof(payload));
    assert(strcmp(verify_buf, payload) == 0);
    printf("[Part 2] MAP_SHARED write verified via pread(): \"%s\"\n", verify_buf);

    close(fd);
    unlink(tmpl);
    printf("\nLab 04 assertions PASSED.\n");
    return 0;
}
