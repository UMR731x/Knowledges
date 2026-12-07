#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/* Initialized global -> .data */
int global_init_var = 0x12345678;

/* Uninitialized global -> .bss */
int global_bss_var;

/* Read-only global -> .rodata */
const char global_rodata_str[] = "ELF_RODATA_CONSTANT";

static void sample_text_function(void) {
    /* Dummy function to expose a .text address */
}

int main(int argc, char *argv[]) {
    (void)argc;
    int stack_local_var = 42;
    const char *literal_ptr = "STRING_LITERAL_IN_RODATA";

    void *heap_ptr = malloc(64);
    if (!heap_ptr) {
        perror("malloc");
        return 1;
    }

    void *mmap_ptr = mmap(NULL, 4096 * 4, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mmap_ptr == MAP_FAILED) {
        perror("mmap");
        free(heap_ptr);
        return 1;
    }

    printf("=== Lab 02: ELF Sections vs /proc/self/maps VMAs ===\n\n");
    printf("[Symbols & Runtime Addresses]\n");
    printf("  .text   (sample_text_function) : %p\n", (void *)(uintptr_t)sample_text_function);
    printf("  .text   (main)                 : %p\n", (void *)(uintptr_t)main);
    printf("  .rodata (global_rodata_str)    : %p\n", (const void *)global_rodata_str);
    printf("  .rodata (literal_ptr)          : %p\n", (const void *)literal_ptr);
    printf("  .data   (global_init_var)      : %p\n", (void *)&global_init_var);
    printf("  .bss    (global_bss_var)       : %p\n", (void *)&global_bss_var);
    printf("  [heap]  (malloc 64B)           : %p\n", heap_ptr);
    printf("  mmap    (anon 16KiB)           : %p\n", mmap_ptr);
    printf("  [stack] (stack_local_var)      : %p\n", (void *)&stack_local_var);
    printf("  [stack] (argv[0] string)       : %p (%s)\n\n", (void *)argv[0], argv[0]);

    printf("[/proc/self/maps Snapshot]\n");
    FILE *fp = fopen("/proc/self/maps", "r");
    if (!fp) {
        perror("fopen /proc/self/maps");
        munmap(mmap_ptr, 4096 * 4);
        free(heap_ptr);
        return 1;
    }

    char line[512];
    int count = 0;
    while (fgets(line, sizeof(line), fp)) {
        count++;
        /* Annotate interesting VMA lines */
        const char *tag = "";
        if (strstr(line, "[heap]")) tag = " <-- Heap (brk)";
        else if (strstr(line, "[stack]")) tag = " <-- User Stack";
        else if (strstr(line, "[vdso]")) tag = " <-- Kernel vDSO";
        else if (strstr(line, "[vvar]")) tag = " <-- Kernel vvar";
        else if (strstr(line, "02_elf_memory_layout")) tag = " <-- ELF PT_LOAD";
        else if (strstr(line, "ld-linux")) tag = " <-- Dynamic Linker (PT_INTERP)";

        /* Strip trailing newline to append tag cleanly */
        size_t len = strlen(line);
        if (len > 0 && line[len - 1] == '\n') line[len - 1] = '\0';
        printf("  %s%s\n", line, tag);
    }
    fclose(fp);
    printf("\nTotal VMA entries observed: %d\n", count);

    munmap(mmap_ptr, 4096 * 4);
    free(heap_ptr);
    return 0;
}
