# Linux 系统核心全景知识库与动手实验

> **面向读者**：日常已熟练使用 Linux 命令行或进行应用开发，希望系统打通 **操作系统原理 × Linux 内核机制 × 系统编程 × 网络与容器底座 × 性能排障** 全链路的工程师。
>
> **目标**：不再把操作系统当成黑盒，而是建立起「代码在用户态写下，经由编译器、ELF 装载器、系统调用进入内核，由调度器、页表、VFS、协议栈协同硬件完成，最终可通过 `/proc`、`perf`、`eBPF` 观测」的完整心智模型。

---

## 一、Linux 全栈全景架构图

```text
+-----------------------------------------------------------------------------------+
|                            用户空间 (User Space, Ring 3)                           |
|  +--------------+   +--------------+   +-------------------+   +---------------+  |
|  | 业务进程 /    |   | systemd 服务 |   | 容器运行时         |   | 诊断与观测工具  |  |
|  | 多线程程序    |   | (PID 1 管理) |   | (runc/containerd) |   | ss/ip/perf/ebpf|  |
|  +------+-------+   +------+-------+   +---------+---------+   +-------+-------+  |
|         |                  |                     |                     |          |
|         +------------------+----------+----------+---------------------+          |
|                                       |                                           |
|                         +-------------v--------------+                            |
|                         |   C 标准库 (glibc / musl)  |  malloc/pthread/stdio      |
|                         +-------------+--------------+                            |
+---------------------------------------|-------------------------------------------+
                                        |
         syscall / sysret 指令 (MSR)     |     vDSO (无切换快速读取 clock_gettime)
         -------------------------------v-------------------------------------------
+-----------------------------------------------------------------------------------+
|                            内核空间 (Kernel Space, Ring 0)                         |
|                                                                                   |
|  +-----------------------------------------------------------------------------+  |
|  |                       System Call Interface (SCI) / VFS                     |  |
|  +-------+--------------+---------------+----------------+-------------+-------+  |
|          |              |               |                |             |          |
|  +-------v------+ +-----v------+ +------v-------+ +------v------+ +----v-------+  |
|  | 进程与调度    | | 虚拟内存管理| | 文件系统与块层 | | IPC 与同步  | | 网络协议栈  |  |
|  | task_struct  | | mm_struct  | | inode/dentry | | pipe/signal | | sk_buff    |  |
|  | EEVDF / RT   | | Maple Tree | | Page Cache   | | shm/futex   | | NAPI/TCP   |  |
|  | fork / clone | | Buddy/SLUB | | blk-mq/uring | | eventfd     | | epoll/XDP  |  |
|  +-------+------+ +-----+------+ +------+-------+ +------+------+ +----+-------+  |
|          |              |               |                |             |          |
|  +-------v--------------v---------------v----------------v-------------v-------+  |
|  | 横切底座：Namespaces (隔离) · cgroups v2 (配额/PSI) · LSM/Seccomp · eBPF/Trace|  |
|  +--------------------------------------+--------------------------------------+  |
|                                         |                                         |
|  +--------------------------------------v--------------------------------------+  |
|  |       设备模型 (kobject/sysfs) & 设备驱动 (NVMe / NIC / VirtIO / TTY)        |  |
|  +--------------------------------------+--------------------------------------+  |
+-----------------------------------------|-----------------------------------------+
                                          |  DMA / MMIO / 中断 (IRQ) / 页表硬件遍历
+-----------------------------------------v-----------------------------------------+
|                    硬件层 (x86_64 / ARM64 CPU · MMU/TLB · DRAM · NVMe · NIC)       |
+-----------------------------------------------------------------------------------+
```

---

## 二、四阶段学习路线图（可勾选追踪进度）

建议按顺序推进，每学完一章就动手运行对应实验并完成章节末尾的自测题：

### 阶段一：执行环境、程序装载与内核三大核心抽象（进程 / 内存）
- [ ] **第 01 章**：[Linux 全景架构、硬件抽象、中断/异常与系统调用机制](./docs/01-architecture-and-syscalls.md)（配合 [Lab 01](./labs/01_syscall_inspect.c)）
- [ ] **第 02 章**：[程序如何变成进程：编译、ELF 格式、动态链接与 `execve` 加载](./docs/02-elf-linking-and-loading.md)（配合 [Lab 02](./labs/02_elf_memory_layout.c)）
- [ ] **第 03 章**：[进程、线程、生命周期与现代 Linux 调度器（CFS → EEVDF）](./docs/03-process-thread-and-scheduling.md)（配合 [Lab 03](./labs/03_fork_cow_zombie.c)）
- [ ] **第 04 章**：[虚拟内存、页表、缺页异常、Page Cache 与内存分配器](./docs/04-virtual-memory-and-mm.md)（配合 [Lab 04](./labs/04_mmap_pagefault.c)）

### 阶段二：存储 I/O、并发原语与进程间通信
- [ ] **第 05 章**：[VFS、文件系统、缓冲/直接 I/O、零拷贝与 `io_uring`](./docs/05-vfs-filesystems-and-io.md)（配合 [Lab 05](./labs/05_fd_dup_io_modes.c)）
- [ ] **第 06 章**：[信号、进程间通信（IPC）、线程同步与 `futex` 机制](./docs/06-ipc-signals-and-concurrency.md)（配合 [Lab 06](./labs/06_signal_pipe_futex.c)）

### 阶段三：网络协议栈、系统启动与运行时控制面
- [ ] **第 07 章**：[Linux 网络协议栈深度解析与高并发 Socket/`epoll` 编程](./docs/07-network-stack-and-epoll.md)（配合 [Lab 07](./labs/07_epoll_reactor.c)）
- [ ] **第 08 章**：[系统启动全链路、`systemd` 架构、设备模型与伪文件系统](./docs/08-boot-systemd-and-devices.md)（配合 [Lab 08](./labs/08_proc_inspector.py)）

### 阶段四：云原生底层与生产级可观测性排障
- [ ] **第 09 章**：[Linux 权限安全模型与容器底层三驾马车（Namespaces / cgroups v2 / OverlayFS）](./docs/09-security-namespaces-cgroups.md)
- [ ] **第 10 章**：[Linux 可观测性体系、eBPF 原理与生产性能排障实战](./docs/10-observability-and-debugging.md)（配合 [Lab 08](./labs/08_proc_inspector.py)）

---

## 三、模块与实验总览表

| 模块 | 文档路径 | 核心主题 | 配套实验 |
| :--- | :--- | :--- | :--- |
| 01 | [01-architecture-and-syscalls.md](./docs/01-architecture-and-syscalls.md) | Ring 0/3、中断下半部、`syscall`、`errno`、vDSO | [01_syscall_inspect.c](./labs/01_syscall_inspect.c) |
| 02 | [02-elf-linking-and-loading.md](./docs/02-elf-linking-and-loading.md) | ELF Section/Segment、GOT/PLT、RELRO、`execve` 栈帧 | [02_elf_memory_layout.c](./labs/02_elf_memory_layout.c) |
| 03 | [03-process-thread-and-scheduling.md](./docs/03-process-thread-and-scheduling.md) | `task_struct`、`clone`、COW、僵尸与 `D` 状态、EEVDF | [03_fork_cow_zombie.c](./labs/03_fork_cow_zombie.c) |
| 04 | [04-virtual-memory-and-mm.md](./docs/04-virtual-memory-and-mm.md) | 四/五级页表、Maple Tree、缺页、`ptmalloc2`、SLUB/MGLRU | [04_mmap_pagefault.c](./labs/04_mmap_pagefault.c) |
| 05 | [05-vfs-filesystems-and-io.md](./docs/05-vfs-filesystems-and-io.md) | VFS 四对象、三级 FD 表、ext4、`O_DIRECT`、零拷贝、`io_uring` | [05_fd_dup_io_modes.c](./labs/05_fd_dup_io_modes.c) |
| 06 | [06-ipc-signals-and-concurrency.md](./docs/06-ipc-signals-and-concurrency.md) | 信号掩码、`signalfd`、管道/共享内存/UDS、`futex`、C11 原子序 | [06_signal_pipe_futex.c](./labs/06_signal_pipe_futex.c) |
| 07 | [07-network-stack-and-epoll.md](./docs/07-network-stack-and-epoll.md) | `sk_buff`、NAPI、SYN/Accept 队列、`TIME_WAIT`、`epoll` LT/ET | [07_epoll_reactor.c](./labs/07_epoll_reactor.c) |
| 08 | [08-boot-systemd-and-devices.md](./docs/08-boot-systemd-and-devices.md) | UEFI、`initramfs`、`systemd` Unit/cgroup、设备模型、`/proc`/`/sys` | [08_proc_inspector.py](./labs/08_proc_inspector.py) |
| 09 | [09-security-namespaces-cgroups.md](./docs/09-security-namespaces-cgroups.md) | Capabilities、LSM、Seccomp、8 种 Namespace、cgroups v2、OverlayFS | `unshare` / `/sys/fs/cgroup` 实操 |
| 10 | [10-observability-and-debugging.md](./docs/10-observability-and-debugging.md) | USE/RED、`ptrace`/`perf`/火焰图、eBPF Verifier/CO-RE、排障剧本 | [08_proc_inspector.py](./labs/08_proc_inspector.py) |

更多实验运行方法见 [实验手册](./labs/README.md)。

---

## 四、本机实验环境说明（Arch Linux + WSL2）

本套文档与实验已在你的 **Arch Linux (`6.18.33.2-microsoft-standard-WSL2`, `x86_64`)** 环境中实测验证：

1. **已预装且可直接使用的核心工具**：
   - 编译与工具链：`gcc`、`g++`、`make`、`python3`、`gdb`、`readelf`、`objdump`、`nm`、`ldd`
   - 进程、内存、磁盘、网络与隔离观测：`ps`、`top`、`free`、`vmstat`、`lsblk`、`df`、`mount`、`findmnt`、`ss`、`ip`、`tcpdump`、`unshare`、`nsenter`、`chroot`、`taskset`、`chrt`
2. **可选补装工具（强烈推荐学习第 01/05/10 章前安装）**：
   ```bash
   sudo pacman -S --needed strace lsof sysstat bpftrace man-db man-pages
   ```
   - `strace`：追踪任意进程的系统调用（第 01/02/05 章利器）
   - `lsof`：查看进程打开的文件与 Socket 映射
   - `sysstat`：提供 `iostat`、`pidstat`、`mpstat`、`sar`
   - `bpftrace`：使用单行 eBPF 脚本观测内核函数耗时与事件
   - `man-db` + `man-pages`：本地离线查阅权威 POSIX/Linux 系统调用手册（`man 2 open`、`man 7 epoll`）
3. **WSL2 环境注意事项**：
   - **硬件 PMU 采样受限**：WSL2 运行在 Hyper-V 轻量级虚拟化下，默认不透传物理 CPU PMU 性能计数器，因此 `perf record` 硬件事件（如 `cycles`、`cache-misses`）可能无法工作或需改用软件事件（`-e cpu-clock` / `-e task-clock`）。
   - **systemd 与 cgroups**：确保 `/etc/wsl.conf` 中开启了 `[boot]\nsystemd=true` 才能体验完整的 `systemctl` 与 cgroups v2 服务隔离树；若当前处于受限沙箱容器内，部分 `unshare -m/-n` 或写 `/sys/fs/cgroup` 操作需要宿主 WSL2 普通终端或 `sudo` 权限。
   - **块设备与物理网卡**：WSL2 使用虚拟化磁盘（`/dev/sdX`）与虚拟交换机网卡（`eth0`），测试队列深度与 NAPI 行为时表现会平滑于裸金属物理硬件。

---

## 五、经典进阶书单与权威一手资料

学完本知识库后，若想针对某个方向继续深造，推荐以下公认的经典一手文献：

1. **系统编程圣经**：Michael Kerrisk — *The Linux Programming Interface (TLPI)*
   - 最全面、最严谨的 Linux/POSIX 系统编程参考书，配套 [man7.org](https://man7.org/linux/man-pages/) 在线手册极佳。
2. **操作系统概念基石**：Remzi & Andrea Arpaci-Dusseau — *Operating Systems: Three Easy Pieces (OSTEP)*
   - 免费开源，讲透虚拟化（CPU + 内存）、并发与持久化三大支柱。
3. **内核设计与实现入门**：Robert Love — *Linux Kernel Development (3rd ed.)*
   - 篇幅适中，清晰梳理进程管理、调度、中断、同步原语、内存管理与块 I/O（注意调度部分现已演进为 EEVDF，内存中 VMA 树已演进为 Maple Tree，阅读时可结合本库第 03/04 章校准）。
4. **内核深入参考**：Daniel P. Bovet & Marco Cesati — *Understanding the Linux Kernel*；Wolfgang Mauerer — *Professional Linux Kernel Architecture*。
5. **性能工程与观测**：Brendan Gregg — *Systems Performance: Enterprise and the Cloud (2nd ed.)* & *BPF Performance Tools*。
6. **网络协议栈源码级剖析**：Christian Benvenuti — *Understanding Linux Network Internals*（补充 Linux 4.x–6.x 的 XDP/eBPF/BBR/TCP 队列演进阅读）。
7. **权威内核一手文档**：[Linux Kernel Documentation (`kernel.org/doc/html/latest/`)](https://www.kernel.org/doc/html/latest/) 与 [LWN.net](https://lwn.net/) 内核周报。
