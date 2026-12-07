#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int main(void) {
    printf("=== Lab 05: VFS 3-Tier FD Model, dup(), pread() & Links ===\n\n");

    char dir_tmpl[] = "/tmp/linux_core_lab05_XXXXXX";
    char *tmpdir = mkdtemp(dir_tmpl);
    if (!tmpdir) {
        perror("mkdtemp");
        return 1;
    }

    char orig_path[PATH_MAX];
    char hard_path[PATH_MAX];
    char sym_path[PATH_MAX];
    snprintf(orig_path, sizeof(orig_path), "%s/original.txt", tmpdir);
    snprintf(hard_path, sizeof(hard_path), "%s/hardlink.txt", tmpdir);
    snprintf(sym_path, sizeof(sym_path), "%s/symlink.txt", tmpdir);

    /* 1. Two independent open() calls -> independent struct file offsets */
    int fd1 = open(orig_path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    int fd2 = open(orig_path, O_RDONLY | O_CLOEXEC);
    assert(fd1 >= 0 && fd2 >= 0);

    const char part1[] = "hello world\n"; /* 12 bytes */
    ssize_t w1 = write(fd1, part1, sizeof(part1) - 1);
    assert(w1 == 12);

    off_t off1 = lseek(fd1, 0, SEEK_CUR);
    off_t off2 = lseek(fd2, 0, SEEK_CUR);
    printf("[1] Independent open(): fd1 offset=%lld, fd2 offset=%lld\n",
           (long long)off1, (long long)off2);
    assert(off1 == 12 && off2 == 0);

    /* 2. dup() shares the exact same struct file description & offset */
    int fd3 = dup(fd1);
    assert(fd3 >= 0);
    off_t off3_before = lseek(fd3, 0, SEEK_CUR);
    assert(off3_before == 12);

    const char part2[] = "linux\n"; /* 6 bytes */
    ssize_t w3 = write(fd3, part2, sizeof(part2) - 1);
    assert(w3 == 6);

    off1 = lseek(fd1, 0, SEEK_CUR);
    off_t off3_after = lseek(fd3, 0, SEEK_CUR);
    printf("[2] Shared dup(fd1)->fd3: after write via fd3, fd1 offset=%lld, fd3 offset=%lld\n",
           (long long)off1, (long long)off3_after);
    assert(off1 == 18 && off3_after == 18);

    /* 3. pread() reads without moving struct file->f_pos */
    char buf[32] = {0};
    ssize_t pr = pread(fd1, buf, 12, 0);
    assert(pr == 12);
    assert(memcmp(buf, part1, 12) == 0);
    off_t off1_after_pread = lseek(fd1, 0, SEEK_CUR);
    printf("[3] pread(fd1, 12, 0) read \"%.*s\" while fd1 offset stayed at %lld\n",
           11, buf, (long long)off1_after_pread);
    assert(off1_after_pread == 18);

    /* 4. Hard link vs Symbolic link inode inspection */
    assert(link(orig_path, hard_path) == 0);
    assert(symlink(orig_path, sym_path) == 0);

    struct stat st_orig, st_hard, st_sym_lstat;
    assert(stat(orig_path, &st_orig) == 0);
    assert(stat(hard_path, &st_hard) == 0);
    assert(lstat(sym_path, &st_sym_lstat) == 0);

    printf("[4] Inodes: orig=%llu (nlink=%lu), hard=%llu (nlink=%lu), symlink(lstat)=%llu\n",
           (unsigned long long)st_orig.st_ino, (unsigned long)st_orig.st_nlink,
           (unsigned long long)st_hard.st_ino, (unsigned long)st_hard.st_nlink,
           (unsigned long long)st_sym_lstat.st_ino);
    assert(st_orig.st_ino == st_hard.st_ino);
    assert(st_orig.st_nlink == 2 && st_hard.st_nlink == 2);
    assert(S_ISLNK(st_sym_lstat.st_mode));
    assert(st_sym_lstat.st_ino != st_orig.st_ino);

    /* 5. Unlink all directory entries while fd1 remains open -> inode stays alive! */
    assert(unlink(orig_path) == 0);
    assert(unlink(hard_path) == 0);

    memset(buf, 0, sizeof(buf));
    ssize_t pr_unlinked = pread(fd1, buf, 18, 0);
    assert(pr_unlinked == 18);
    assert(memcmp(buf, "hello world\nlinux\n", 18) == 0);
    printf("[5] After unlinking all names, pread(fd1) still reads 18 bytes intact!\n");

    /* Full cleanup */
    close(fd1);
    close(fd2);
    close(fd3);
    assert(unlink(sym_path) == 0);
    assert(rmdir(tmpdir) == 0);

    printf("\nLab 05 assertions PASSED.\n");
    return 0;
}
