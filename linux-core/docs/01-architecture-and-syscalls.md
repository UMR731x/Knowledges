# 01. Linux 全景架构、硬件抽象、中断/异常与系统调用机制

## 1. 本章定位与学习目标

作为整个 Linux 核心体系的第一章，本章解决一个最根本的问题：**一段普通的 C/Python/Go 代码在用户态跑着跑着，凭什么能读写磁盘、收发网络包、向屏幕打印字符，同时又不会搞崩整个系统？**

学完本章，你应该能清晰回答：
1. CPU 特权级（Ring 3 / Ring 0）是如何通过硬件强制隔离用户态与内核态的？
2. 中断（Interrupt）、异常（Exception）与陷阱（Trap）有何本质区别？为什么网卡中断不能一直霸占 CPU？
3. 现代 x86_64 Linux 上一条 `syscall` 指令究竟发生了什么？`glibc` 封装层与 `errno` 扮演了什么角色？
4. 为什么 `gettimeofday()` / `clock_gettime()` 明明像个系统调用，却几乎不产生内核切换开销（**vDSO** 机制）？

---

## 2. 核心心智模型与全景架构图

从硬件与软件的职责边界看，Linux 内核本质上是一个**事件驱动（Event-Driven）的特权级资源多路复用器**——它平时不主动占用 CPU（除非运行内核线程），只因两类事件而被唤醒：**来自外部硬件的中断**与**来自用户进程的陷阱/系统调用**。

```text
用户空间 (User Space, Ring 3 / CPL = 3)
  +-------------------------------------------------------------------+
  |  应用程序代码: printf("hi");  read(fd, buf, n);  clock_gettime()   |
  +----------------------------------+-------------------------------+
                                     |
             +-----------------------+-----------------------+
             | 标准库封装 (glibc)                             |
             | 1) 参数搬运到寄存器 (rdi, rsi, rdx, r10, r8, r9)|
             | 2) rax = 系统调用号                            |
             | 3) 若为负值错误码，取反写入线程局部 errno       |
             +----------+----------------------------+-------+
                        |                            |
     [路径 A: 真陷入内核]                             | [路径 B: vDSO 快速路径]
     执行 x86_64 指令: syscall                       | 直接读取内核映射进来的只读共享页
     (CPU 保存 RIP->RCX, RFLAGS->R11, 切 Ring 0)      | (时钟参数 + RDTSC 指令) -> 零切换返回
========================|============================|=============================
内核空间 (Kernel Space, Ring 0 / CPL = 0)            v
  +---------------------v--------------------------------------------+
  |  entry_SYSCALL_64 (内核入口汇编)                                  |
  |  - swapgs 切换 per-CPU 内核 GS 基址                               |
  |  - 切换到当前任务的内核栈 (thread_info / task_struct->stack)       |
  |  - 保存用户态寄存器帧 (struct pt_regs)                             |
  |  - 查表调用 sys_call_table[rax] 分发至对应内核处理函数 fn(regs)       |
  +---------------------+--------------------------------------------+
                        |
  +---------------------v--------------------------------------------+
  |  内核各核心子系统 (调度 / MM / VFS / 网络协议栈 / 驱动)             |
  |  + 异步事件打断: 硬件中断 (Hard IRQ) -> 下半部 (SoftIRQ / Workqueue)|
  +------------------------------------------------------------------+
                        |
                        v
            sysretq 指令恢复 RIP/RFLAGS 并降权回 Ring 3
```

---

## 3. 底层机制深度剖析

### 3.1 CPU 特权级与硬件隔离基础

在 x86_64 架构下，CPU 的当前特权级（CPL, Current Privilege Level）由代码段寄存器 `CS` 的低 2 位决定：
- **Ring 0（内核态）**：可执行全部特权指令（修改页表基址寄存器 `CR3`、读写 MSR、操作 I/O 端口、屏蔽中断 `cli`/`sti`），并可访问整个虚拟地址空间（受 SMAP/SMEP 保护约束）。
- **Ring 3（用户态）**：无法修改页表，无法直接访问硬件设备寄存器，试图访问内核空间虚拟地址会立即触发硬件 **Page Fault** 进而被内核杀死（`SIGSEGV`）。

> **为什么是宏内核（Monolithic Kernel）？**
> Linux 将进程调度、内存管理、VFS、网络协议栈和多数驱动都运行在同一个 Ring 0 地址空间中，子系统间直接函数调用，避免微内核频繁跨地址空间 IPC 带来的上下文切换损耗；同时通过**可加载内核模块（LKM, `.ko`）**保证扩展性。

### 3.2 CPU 控制流转移的三驾马车：中断、异常与系统调用

| 类别 | 触发源 | 与当前指令的关系 | 常见示例 | 内核处理方式 |
| :--- | :--- | :--- | :--- | :--- |
| **硬件中断 (Interrupt)** | 外部设备（异步） | 异步，与当前正在执行的指令无关 | 时钟中断、网卡收包、NVMe 完成、键盘 | 中断上半部 + 下半部 |
| **异常 (Exception)** | CPU 执行指令时内部检测（同步） | 同步，分为 Fault（可修复重执行）与 Abort（不可恢复） | 缺页异常 `#PF`（Fault）、除零 `#DE`、非法指令 `#UD` | 修复页表或发送 `SIGSEGV`/`SIGFPE` |
| **陷阱 / 系统调用 (Trap)** | 主动执行陷入指令（同步） | 同步，主动请求内核服务或调试断点 | `syscall`、调试断点 `int 3` (`#BP`) | 执行系统调用并返回下一条指令 |

### 3.3 中断处理的两段式哲学：上半部与下半部

当网卡收到数据包发出中断信号，CPU 必须立即响应，但如果把整个 TCP/IP 协议栈解析、路由查找甚至 `epoll` 唤醒都在**关闭本地硬中断**的情况下一口气跑完，会导致时钟中断丢失、鼠标卡顿、音频爆音。

因此 Linux 将中断处理严格拆分为两部分：
1. **上半部（Top Half / Hard IRQ）**：
   - 运行在中断上下文（`in_irq()`），**严禁休眠（不可调用 `mutex_lock`、`kmalloc(..., GFP_KERNEL)` 等）**。
   - 只做最紧急的原子操作：读取硬件状态、应答中断控制器（APIC）、把 DMA 缓冲区指针入队，并**标记软中断待处理**，然后迅速退出恢复现场。
2. **下半部（Bottom Half）**：延后在开中断环境下执行重活，主要有三种载体：
   - **SoftIRQ（软中断）**：编译期静态注册（仅 10 种，如 `NET_RX_SOFTIRQ`、`NET_TX_SOFTIRQ`、`TIMER_SOFTIRQ`、`BLOCK_SOFTIRQ`）。可在多个 CPU 上**并发执行**，绝不能休眠；若负载过高会移交给每 CPU 内核线程 **`ksoftirqd/N`** 在调度器控制下运行，防止用户态饿死。
   - **Tasklet**：基于 `HI_SOFTIRQ`/`TASKLET_SOFTIRQ` 封装，同一类型的 Tasklet 不会在多核上并发。在现代 Linux 内核中已逐步被 **Workqueue** 或 **Threaded IRQ** 替代。
   - **Workqueue（工作队列）**：将任务提交给内核线程池 **`kworker`**，**运行在进程上下文，允许休眠和阻塞**，适合需要申请大内存或等待 I/O 锁的驱动收尾工作。

### 3.4 现代 x86_64 `syscall` / `sysret` 机制详解

早期 32 位 Linux 使用软中断 `int 0x80` 进入内核，需要查询内存中的中断描述符表（IDT）并进行复杂的权限检查与段选择子加载，开销很大。

现代 64 位 x86_64 使用专门的快速指令 **`syscall`** 和 **`sysretq`**，内核在启动时会预先配置好几个关键的模型特定寄存器（MSR）：
- `MSR_LSTAR`：存放内核系统调用总入口 `entry_SYSCALL_64` 的虚拟地址。
- `MSR_STAR`：存放内核态与用户态的 `CS`/`SS` 段选择子基址。
- `MSR_FMASK`：指定进入内核时需要自动屏蔽的 `RFLAGS` 标志位（如屏蔽中断标志 `IF`、方向标志 `DF`）。

**x86_64 Linux 系统调用寄存器约定（ABI）**：
- 输入系统调用号：`rax`
- 最多 6 个参数依次放入：**`rdi`、`rsi`、`rdx`、`r10`、`r8`、`r9`**
  *(注意第 4 个参数在普通 C 函数调用约定中是 `rcx`，但 `syscall` 指令自身要用 `rcx` 保存用户态返回地址 `RIP`，所以内核 ABI 改用 `r10`！)*
- 内核破坏的寄存器：`rcx`（存返回 `RIP`）、`r11`（存旧 `RFLAGS`）
- 返回值：`rax`（在 Linux 内核约定中，**`[-4095, -1]` 表示 `-errno` 错误码**，其余非负值或合法地址为成功结果）。

### 3.5 `glibc` 封装层与 `errno` 的真相

你在 C 里写 `read(fd, buf, count)` 时，实际上调用的是 `glibc` 中的包装函数，而不是直接跳进内核。`glibc` 做了三件事：
1. 适配调用约定：把函数参数寄存器（特别是第 4 参 `rcx`）挪到系统调用 ABI 寄存器（`r10`），把系统调用号（如 `__NR_read = 0`）装入 `rax`。
2. 执行 `syscall` 指令陷入内核。
3. 翻译返回值：内核返回 `rax`。若 `(unsigned long)rax >= (unsigned long)-4095`，`glibc` 将 `-rax` 写入**线程局部存储（TLS）中的 `errno`**（`__errno_location()` 返回当前线程专属指针），然后向上层 C 代码返回 `-1`。

**关键推论**：
- `errno` **不是全局单一变量**，在多线程下它是每个线程私有的 TLS 变量，彼此不会覆盖。
- 只有当系统调用明确返回错误（例如 `-1`）时 `errno` 才有意义；成功的调用不会把 `errno` 清零！

### 3.6 vDSO：零内核切换的「伪系统调用」

有些系统调用极其高频但逻辑极简，只读内核公开的全局只读状态（比如获取时间 `clock_gettime()`、`gettimeofday()`、`getcpu()`）。如果在高并发日志库或数据库里每秒调几百万次 `clock_gettime()` 都切一次 Ring 0（再加上 Spectre/Meltdown 修复后的 KPTI 页表切换与谱系清理），性能会严重受损。

为此 Linux 引入了 **vDSO（Virtual Dynamic Shared Object）**：
- 内核在每个进程启动时，将一小段包含特定函数实现和只读时钟数据页的共享内存直接映射到用户态地址空间（在 `/proc/self/maps` 中显示为 `[vdso]` 与 `[vvar]`）。
- 当你调用 `clock_gettime(CLOCK_MONOTONIC, &ts)` 时，`glibc` 通过 ELF 辅助向量（`AT_SYSINFO_EHDR`）找到 `[vdso]` 中的代码直接执行：**结合 `[vvar]` 中内核定时更新的基准时间与 CPU `rdtsc` 指令，完全在 Ring 3 内完成高精度时间计算**，连一次 `syscall` 都不触发。

---

## 4. 关键系统调用与系统编程实践

并不是所有系统调用都有 `glibc` 的同名封装函数（例如历史上长期缺失的 `gettid()`、`futex()`）。遇到这类情况，或者想绕过 `glibc` 缓存行为（如某些旧版本 `glibc` 曾经缓存 `getpid()`），可以使用 `<sys/syscall.h>` 中的通用跳板：

```c
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

int main(void) {
    /* 1. 通过 glibc 包装调用 */
    pid_t pid_libc = getpid();

    /* 2. 直接通过系统调用号绕过包装触发 SYS_getpid / SYS_gettid */
    long pid_raw = syscall(SYS_getpid);
    long tid_raw = syscall(SYS_gettid);

    /* 3. 直接用 syscall(SYS_write) 写标准输出 */
    const char msg[] = "Hello via raw SYS_write\n";
    long n = syscall(SYS_write, STDOUT_FILENO, msg, sizeof(msg) - 1);
    if (n < 0) {
        /* 注意：syscall() 本身是 glibc 函数，失败时同样设置 errno 并返回 -1 */
        fprintf(stderr, "SYS_write failed: %s\n", strerror(errno));
        return 1;
    }

    printf("pid_libc=%d, pid_raw=%ld, tid_raw=%ld\n",
           pid_libc, pid_raw, tid_raw);
    return 0;
}
```

### POSIX 标准与 Linux 特有扩展的边界
- **POSIX 标准 API**：`open`、`read`、`write`、`fork`、`pthread_create`、`poll`——保证在 Linux、macOS、BSD 上可移植。
- **Linux 特有 API**：`epoll`、`io_uring`、`clone`、`futex`、`signalfd`、`eventfd`、`unshare`——围绕 Linux 独特性能与抽象设计，跨平台项目通常需用条件编译封装适配（macOS 对应 `kqueue`，Windows 对应 IOCP）。

---

## 5. 本机可观测窗口与实战命令

### 5.1 查看本机中断与软中断分布
```bash
# 观察硬件中断号、每核触发次数及设备名
head -n 25 /proc/interrupts

# 观察各种 SoftIRQ 在每个 CPU 核心上的累计次数（重点看 NET_RX / TIMER / SCHED）
cat /proc/softirqs
```

### 5.2 在 `/proc` 中直接看到系统调用与 vDSO
```bash
# 查看当前进程映射的 [vdso] 和 [vvar] 虚拟内存区域
grep -E 'vdso|vvar' /proc/self/maps

# 查看当前正在阻塞于哪个内核系统调用（格式: 系统调用号 参数0..5 SP IP）
cat /proc/self/syscall

# 查看当前系统已注册内核符号或系统调用入口（需 root 权限查看真实地址，普通用户可见符号名）
grep -w 'entry_SYSCALL_64' /proc/kallsyms 2>/dev/null || echo "Need root for kallsyms"
```

### 5.3 若已安装 `strace`（可选 `sudo pacman -S strace`）
```bash
# 统计命令执行期间调用了哪些系统调用、耗时占比和错误次数
strace -c ls /tmp

# 观察一条命令背后真正触发的系统调用流，注意看不到 vDSO 调用
strace -e trace=clock_gettime,write,getpid ./bin/01_syscall_inspect
```

---

## 6. 常见误区与工程排障陷阱

1. **误区一：「系统调用开销只是几纳秒的函数调用」**
   - **真相**：一次普通 C 函数调用仅约 `1–2 ns`，而一次真实 `syscall` 需要保存寄存器、切换栈、进入内核态校验、受 CPU 硬件漏洞缓解（Spectre/Meltdown/Retbleed）影响，往往需要 **`100–500 ns` 甚至上微秒**。高频小包 `read()`/`write()`（例如每次只读 1 字节）会把大量 CPU 浪费在内核态切换上，工程上必须通过**缓冲批量读写（`readv`/`writev`）、`mmap` 或 `io_uring`** 摊薄切换次数。
2. **误区二：「忘记检查 `errno` 时机，导致报错信息张冠李戴」**
   - **真相**：只有在系统调用明确返回 `-1`（或约定失败值）后立即读取 `errno` 才有效。如果在检查前先调用了 `printf()` 或 `free()`，即使这些库函数内部失败又恢复，也可能会污染 `errno`。正确习惯：**先用局部 `int saved_errno = errno;` 保存，再做日志或清理**。
3. **误区三：「`strace` 显示程序没调 `gettimeofday`，说明代码没取时间」**
   - **真相**：现代 x86_64 上时间类查询走的是 **vDSO**，压根不执行 `syscall` 指令，基于 `ptrace` 拦截系统调用的 `strace` 自然完全抓不到它。遇到性能问题怀疑时钟调用过频时，应该使用 `perf` 或 `uprobe` 检查。

---

## 7. 配套动手实验

请编译并运行第 1 个实验，亲眼验证本机的 `syscall()` 原始调用、`errno` 处理以及 **vDSO 与真实系统调用耗时数量级差异**：

- 实验源码：[01_syscall_inspect.c](../labs/01_syscall_inspect.c)

```bash
cd ../labs
make bin/01_syscall_inspect
./bin/01_syscall_inspect
```

观察输出中：
- `clock_gettime(CLOCK_MONOTONIC)`（vDSO）每 20 万次循环耗时 vs `syscall(SYS_getpid)` 每 20 万次循环耗时通常存在数倍到十倍以上的差距。
- `/proc/self/status` 中 `voluntary_ctxt_switches` 与 `nonvoluntary_ctxt_switches` 的计数。

---

## 8. 本章自测题

1. **为什么 x86_64 `syscall` 系统调用的第 4 个参数放在 `r10`，而不是标准 C 函数调用约定的 `rcx`？**
   <details>
   <summary>参考解析</summary>
   因为 x86_64 硬件设计 `syscall` 指令时，硬件会自动把下一条待执行指令的地址 `RIP` 保存在 `rcx` 中（以便内核后续用 `sysretq` 返回），同时把 `RFLAGS` 保存在 `r11` 中。这直接覆盖了 `rcx`，因此内核 ABI 规定用户态在执行 `syscall` 前必须把第 4 个参数放入 `r10`，`glibc` 的包装函数负责完成这个寄存器搬运工作。
   </details>

2. **网卡收到数据包的硬中断（Top Half）与软中断（Bottom Half）分别运行在什么上下文？为什么不能在硬中断中直接调用可能睡眠的函数？**
   <details>
   <summary>参考解析</summary>
   硬中断运行在**中断上下文（关闭本地中断或至少屏蔽同源中断）**，没有关联可被调度器挂起的进程载体（`current` 借用的是当时被随机打断的倒霉进程）。如果中断上下文调用了会睡眠的函数（如等待互斥锁），调度器将其切走后就再也没有一个独立的 PID/任务能被唤醒回来恢复中断现场，且长时间关中断会导致系统响应假死甚至触发内核 `BUG: scheduling while atomic` 崩溃。
   </details>

3. **为什么你在多线程 C 程序中直接写 `if (read(...) == -1) perror(...)`，两个线程同时出错不会覆盖彼此的 `errno`？**
   <details>
   <summary>参考解析</summary>
   在现代 POSIX/glibc 中，`errno` 并不是一个全局静态变量，而是一个宏：`#define errno (*__errno_location())`。`__errno_location()` 返回当前线程**线程局部存储（TLS，在 x86_64 上通过 `fs` 段寄存器索引）**中的一个独立 `int` 地址，因此每个线程都拥有自己专属的 `errno` 实例。
   </details>

4. **为什么在内核态发生异常，内核会向用户进程发 `SIGSEGV`，却用 `dmesg` 打印 Oops/Panic 而不是给内核自己发信号？**
   <details>
   <summary>参考解析</summary>
   信号（Signal）是内核向用户进程投递的软件异步通知机制，只有用户进程才存在信号处理表与信号掩码；当错误发生在内核态代码本身（如空指针解引用或驱动越界访问），内核本身已受损，如果此时发生在非关键进程上下文可能会产生 Kernel Oops 并杀死当前任务，若发生在中断上下文或核心路径则直接触发 Kernel Panic 停机以防数据进一步损坏。
   </details>

---

## 9. 章节导航

- [返回学习总览](../README.md)
- 下一章：[02. 程序如何变成进程：编译、ELF 格式、动态链接与 `execve` 加载](./02-elf-linking-and-loading.md)
