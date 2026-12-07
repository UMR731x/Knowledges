# Linux 核心动手实验手册

本目录包含 **7 个零外部依赖的 C 系统编程实验** 和 **1 个纯 Python `/proc` 观测实验**，全部在 Arch Linux (`x86_64`, Linux 6.18) 下通过 `-O2 -Wall -Wextra -Werror` 严格编译并自包含断言验证。

---

## 一、快速构建与一键验收

```bash
cd linux-core/labs

# 编译全部 7 个实验程序到 bin/ 目录
make

# 依次编译并运行全部 8 个实验（全部通过则返回 0）
make test

# 清理构建产物
make clean
```

---

## 二、实验清单与观测重点

| 编号 | 源文件 | 对应章节 | 实验核心验证目标 |
| :--- | :--- | :--- | :--- |
| Lab 01 | [01_syscall_inspect.c](./01_syscall_inspect.c) | [第 01 章](../docs/01-architecture-and-syscalls.md) | 对比 `glibc` 封装与 `syscall(SYS_getpid)`/`SYS_gettid`/`SYS_write`、`errno` 错误语义，实测 **vDSO (`clock_gettime`) vs 真实系统调用** 耗时数量级差异 |
| Lab 02 | [02_elf_memory_layout.c](./02_elf_memory_layout.c) | [第 02 章](../docs/02-elf-linking-and-loading.md) | 打印 `.text` / `.rodata` / `.data` / `.bss` / 堆 / `mmap` / 栈地址并与实时 `/proc/self/maps` VMA 逐行对照 |
| Lab 03 | [03_fork_cow_zombie.c](./03_fork_cow_zombie.c) | [第 03 章](../docs/03-process-thread-and-scheduling.md) | 实测 `fork()` 后写 32 MiB 共享内存引发数千次 **COW Minor Page Fault**；抓拍子进程退出未收尸前的 `/proc/<pid>/stat` **`Z` 僵尸态** |
| Lab 04 | [04_mmap_pagefault.c](./04_mmap_pagefault.c) | [第 04 章](../docs/04-virtual-memory-and-mm.md) | 用 `mincore()` 验证**按需调页**与 **`madvise(MADV_DONTNEED)` 物理页归还**，验证 `MAP_SHARED` 文件共享映射持久化 |
| Lab 05 | [05_fd_dup_io_modes.c](./05_fd_dup_io_modes.c) | [第 05 章](../docs/05-vfs-filesystems-and-io.md) | 验证独立 `open()` vs `dup()` 的 `struct file` 偏移共享差异、`pread()` 无偏移读取、硬链接/软链接 `inode` 号及 **`unlink` 后仍可读已打开文件** |
| Lab 06 | [06_signal_pipe_futex.c](./06_signal_pipe_futex.c) | [第 06 章](../docs/06-ipc-signals-and-concurrency.md) | 用 **`signalfd`** 安全同步收割 `SIGUSR1`；4 线程并发压测对比 **非原子写丢失更新 vs `pthread_mutex_t` (`futex`) vs C11 `_Atomic`** |
| Lab 07 | [07_epoll_reactor.c](./07_epoll_reactor.c) | [第 07 章](../docs/07-network-stack-and-epoll.md) | 全离线多连接 **`epoll` Edge-Triggered (`EPOLLET`) + `O_NONBLOCK`** Echo Reactor，验证 64B 小块排干至 `EAGAIN` 及大载荷回显字节级一致 |
| Lab 08 | [08_proc_inspector.py](./08_proc_inspector.py) | [第 08 章](../docs/08-boot-systemd-and-devices.md) / [第 10 章](../docs/10-observability-and-debugging.md) | 解析指定进程 `/proc/<pid>` 的身份、上下文切换、RSS/PSS 内存、`maps` 区域和打开 FD 列表 |

---

## 三、推荐延伸探究实验

跑通 `make test` 后，强烈建议结合前几章学过的命令做二次探查：

1. **静态 ELF vs 运行时内存（配合 Lab 02）**：
   ```bash
   readelf -h bin/02_elf_memory_layout
   readelf -lW bin/02_elf_memory_layout
   readelf -SW bin/02_elf_memory_layout | grep -E 'Name|\.text|\.rodata|\.data|\.bss|\.got'
   # 连续运行两次，观察 ASLR 下代码段、堆、栈基址随机变化：
   ./bin/02_elf_memory_layout | head -n 12
   ./bin/02_elf_memory_layout | head -n 12
   ```
2. **用 Python 检查任意实时进程（配合 Lab 08）**：
   ```bash
   python3 08_proc_inspector.py $$
   ```
3. **如果本机后续安装了 `strace`**：
   ```bash
   strace -e trace=getpid,gettid,write,openat,clock_gettime ./bin/01_syscall_inspect
   # 注意观察 clock_gettime 并不会出现在系统调用追踪里（走了 vDSO）！
   ```
