# 03. 进程、线程、生命周期与现代 Linux 调度器（CFS → EEVDF）

## 1. 本章定位与学习目标

在传统教科书里，「进程是资源分配的最小单位，线程是调度的最小单位」——但**在 Linux 内核里，压根就没有「线程结构体」这回事**。理解 Linux 如何用一个统一的 `task_struct` 模型实现进程、线程乃至容器隔离，并看清现代调度器如何决定谁先占用 CPU，是理解系统并发性能的基石。

学完本章，你应该能清晰回答：
1. 内核如何通过 `clone()` 的共享标志位（`CLONE_VM` / `CLONE_THREAD` 等）同时表达进程与线程？PID 与 TGID 谁才是你在 `ps` 里看到的？
2. `fork()` 为什么能做到毫秒级创建大内存进程？写时复制（COW）究竟怎么工作？
3. 进程状态的 `S`、`D`、`Z` 有何区别？为什么 **`D` 状态进程杀不死且会直接拉爆 Load Average**？
4. 现代 Linux 调度器如何从 O(1) 演进到 CFS，又在 Linux 6.6+ 演进为 **EEVDF（Earliest Eligible Virtual Deadline First）**？

---

## 2. 核心心智模型与全景架构图

在内核眼中，无论是单进程还是多线程组里的某条线程，全都是一个 **`task_struct`** 任务。区分它们「是进程还是线程」的唯一依据，是它们之间**是否共享同一套资源描述符指针**：

```text
                       [ 统一任务模型: task_struct ]
  =====================================================================
  普通多进程 (fork):                       多线程 (pthread_create):
  父 task_struct     子 task_struct        主线程 task_struct  工作线程 task_struct
  (PID=100,TGID=100) (PID=101,TGID=101)   (PID=200,TGID=200) (PID=201,TGID=200)
        |                   |                   |                   |
   各自独立的:          写时复制(COW)克隆:   共享同一份: (CLONE_VM | CLONE_FILES | CLONE_THREAD)
   - mm_struct         - mm_struct (独立)   - mm_struct  (共享地址空间!)
   - files_struct      - files_struct (拷贝)- files_struct (共享打开文件!)
   - sighand_struct    - sighand_struct     - sighand_struct (共享信号处理器!)
   - 各自内核栈/寄存器 - 各自内核栈/寄存器  - 各自独立: 内核栈、用户栈、TLS、信号掩码
  =====================================================================

                       [ Linux 6.x 调度器分层架构 ]
  最高优先级                                                      最低优先级
  +----------+    +--------------+    +------------+    +-------+    +------+
  | stop     | -> | deadline (dl)| -> | rt (FIFO/  | -> | fair  | -> | idle |
  | (核热插拔)|    | (周期实时)    |    |  RR 1..99) |    | EEVDF |    |      |
  +----------+    +--------------+    +------------+    +-------+    +------+
                                                           ^
                                      普通用户进程 (nice -20 ~ +19) 都在这里竞争
```

---

## 3. 底层机制深度剖析

### 3.1 `task_struct` 与 PID / TGID / PGID / SID

Linux 为每个调度实体维护一个庞大的 `struct task_struct`（在现代 x86_64 上约数 KB），其中核心字段包括：
- **身份 ID**：`pid`（内核线程唯一 ID，对应用户态 `gettid()`）与 `tgid`（Thread Group ID，即**线程组领头线程的 `pid`**，对应用户态 `getpid()`）。
  - 主线程创建时：`pid == tgid == 200`。
  - 通过 `pthread_create()` 创建线程时：内核赋予新任务 `pid = 201`，但因传入了 `CLONE_THREAD`，其 `tgid` 继承主线程的 `200`！于是同一进程下所有线程调用 `getpid()` 都返回相同的 `200`。
- **进程组（PGID）与会话（SID）**：用于 Shell 作业控制与终端隔离。你在 Shell 敲 `cat a.txt | grep foo | wc -l`，Shell 会把这三个进程放进同一个前后台进程组（PGID），按下 `Ctrl+C` 时终端驱动向**整个前台进程组**发送 `SIGINT`；守护进程（Daemon）或新终端窗口会调用 `setsid()` 脱离原控制终端建立独立会话（SID）。
- **调度信息**：调度类指针 `sched_class`、优先级、CPU 亲和掩码 `cpus_mask`、虚拟运行时间 `vruntime` / 虚拟截止时间 `deadline`。
- **关系指针**：`real_parent` / `parent`、兄弟/子进程链表 `children`、`mm`（内存）、`files`（文件）、`nsproxy`（Namespaces）。

### 3.2 `fork()`、`vfork()`、`clone()` 与 `posix_spawn()`

在内核源码底层，`fork()`、`vfork()`、`pthread_create()` 最终全部汇聚到同一个底层入口（`kernel_clone()`）：
- **`fork()`**：等价于只带 `SIGCHLD` 的 `clone`。借助 **写时复制（Copy-On-Write, COW）**，父子进程创建瞬间**并不拷贝物理内存**，而是仅复制父进程的页表并将所有可写页表项（PTE）权限临时改为**只读**。只要双方只读不写，共享同一份物理页；一旦任意一方试图写入，立刻触发 Page Fault，内核才按 4 KiB 为单位分配新物理页、拷贝内容并恢复写权限。
  - *注意*：虽然不拷物理页，但若父进程占用了几十 GB 内存导致页表本身高达几十 MB，`fork()` 复制页表的开销依然不可忽视！
- **`vfork()`**：历史遗留优化。子进程借用父进程地址空间运行并**挂起父进程**直到子进程调用 `execve()` 或 `_exit()`。在现代 COW + `posix_spawn` 时代应尽量避免直接手写 `vfork()`（稍有不慎篡改栈帧就会导致未定义行为）。
- **`clone()`**：通过按位或传入数十种标志，精确控制子任务共享什么、隔离什么。
  - 创建 POSIX 线程：`CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD | CLONE_SYSVSEM | CLONE_SETTLS ...`
  - 创建容器进程：`CLONE_NEWNS | CLONE_NEWPID | CLONE_NEWNET | CLONE_NEWUTS | CLONE_NEWIPC | CLONE_NEWUSER`（第 09 章详解）。
- **`posix_spawn()`**：当你只是想启动外部程序（类似 Shell 执行命令），在大内存进程（如 64 GB JVM/Redis）中用 `posix_spawn()`（glibc 在 Linux 上会巧妙结合 `clone(CLONE_VM | CLONE_VFORK)`）能避免先完整克隆几十 MB 页表再马上被 `execve()` 扔掉的巨大性能抖动。

### 3.3 进程生命周期状态与「杀不死的 `D` 状态」

在 `ps` / `top` / `/proc/<pid>/stat` 中常见的进程状态：

| 状态码 | 含义 | 是否可被信号唤醒 / `kill -9`？ | 典型场景 |
| :--- | :--- | :--- | :--- |
| `R` (Running/Runnable) | 正在 CPU 上跑，或在运行队列里等 CPU | 可（随时响应调度与信号） | 计算密集型死循环、正常就绪进程 |
| `S` (Interruptible Sleep) | 可中断睡眠，等待事件（Socket 数据、管道、定时器） | **是**（收到信号立即唤醒处理） | `epoll_wait`、`sleep`、等待终端输入 |
| `D` (Uninterruptible Sleep) | **不可中断睡眠**，内核在等待极短或不容打断的底层 I/O / 锁 | **否！连 `SIGKILL (kill -9)` 也必须等它醒来才生效** | 阻塞在坏盘/NFS 挂死、慢速块设备页回写、内核驱动硬件等待 |
| `T` (Stopped / Tracing) | 被作业控制暂停（`SIGSTOP`/`SIGTSTP`）或被调试器追踪（`t`） | `SIGCONT` 恢复 / `SIGKILL` 可杀 | 按下 `Ctrl+Z`、`gdb` 断点停住 |
| `Z` (Zombie) | 僵尸态：已退出释放了内存和 FD，仅剩 `task_struct` 等父进程收尸 | 不需要杀（它已经死了） | 父进程忘了调用 `waitpid()` 回收退出码 |
| `X` (Dead) | 消亡瞬间状态，几乎不可观察到 | — | 父进程回收完成正在彻底销毁 |

> **为什么 Linux 的 Load Average 会因大量 `D` 状态而飙升？**
> 与 BSD/Solaris 只统计 CPU 就绪队列（`R`）不同，Linux 故意把 **`R` 状态 + `D` 状态** 的任务数一起计入 Load Average（1/5/15 分钟指数移动平均）。因为处于 `D` 状态的进程虽然没吃 CPU，但它正在给磁盘或内核资源施压，反映的是系统整体「工作需求负载」。所以看到 **Load Average 很高但 CPU 利用率（`%us` + `%sy`）极低**时，十有八九是磁盘/NFS I/O 卡死堆积了大量 `D` 状态进程！

### 3.4 僵尸进程 vs 孤儿进程与 `subreaper`

- **僵尸进程（Zombie）**：子进程先于父进程退出，内核释放了它的虚拟内存、打开的文件和绝大部分资源，但必须保留 `task_struct` 躯壳以及退出码（`exit_code`）和资源统计（`rusage`），直到父进程调用 `wait()` / `waitpid()` 取走遗言。若父进程一直运行却不收尸，大量僵尸会耗尽系统 `PID` 配额（`/proc/sys/kernel/pid_max`）。
- **孤儿进程（Orphan）**：父进程先于子进程退出，子进程并不会变成僵尸，而是被内核重新托孤（Reparent）给 **PID 1 (`systemd`/`init`)**——或者在容器/用户服务树中，托孤给最近的标记了 **`PR_SET_CHILD_SUBREAPER`** 的祖先进程（如容器 shim 进程或 `systemd --user`），由其代为 `wait` 清理。

### 3.5 调度器演进：从 O(1) 到 CFS 再到现代 EEVDF

Linux 调度器围绕普通任务（`SCHED_NORMAL` / `SCHED_OTHER`）经历了三次里程碑演进：

1. **O(1) 调度器（Linux 2.6 早期）**：按静态/动态优先级分 140 个数组队列（Active/Expired），查位图实现 O(1) 选核，但靠复杂启发式区分「交互式任务」经常误判且代码晦涩。
2. **CFS（Completely Fair Scheduler，Linux 2.6.23 – 6.5）**：
   - 核心理念：用一台虚拟理想多任务 CPU，让每个可运行任务按权重（`nice` 值 `-20` 到 `+19`，每降 1 级约多获得 ~10%–25% 权重）公平分享 CPU。
   - **虚拟运行时间（`vruntime`）**：`delta_vruntime = delta_exec * (NICE_0_LOAD / weight)`。高优先级（负 `nice`）权重高，`vruntime` 涨得慢，就能多跑；低优先级（正 `nice`）`vruntime` 涨得快，很快让出 CPU。
   - 用**红黑树（RB-Tree）**按 `vruntime` 从小到大排序，每次挑最左叶子节点运行。
   - *缺陷*：CFS 无法直接区分「吞吐型长切片任务」和「低延迟短交互任务」（之前靠 `WAKEUP_PREEMPTION` 补丁勉强救火，甚至催生了 `SCHED_BATCH`/各种启发式补丁）。
3. **EEVDF（Earliest Eligible Virtual Deadline First，Linux 6.6+ 默认替代 CFS！）**：
   - 本机运行的 **Linux 6.18 内核默认就是 EEVDF 调度器**！
   - 它保留了 `vruntime` 与红黑树基础，但不再单纯选 `vruntime` 最小的任务，而是引入两个更精确的数学量：
     - **Lag（滞后值）**：任务「理应分到的虚拟时间」减去「实际跑掉的虚拟时间」。只有 **`lag >= 0`（Eligible，有资格）** 的任务才参与本轮调度。
     - **Virtual Deadline（虚拟截止时间）**：`deadline = vruntime + (requested_slice / weight)`。
   - 调度规则：在所有 `Eligible`（`lag >= 0`）的任务中，挑选 **Virtual Deadline 最早** 的那个运行。
   - **优势**：短延迟任务请求较小的 `slice`（或通过 `nice` 调优），其虚拟截止时间更早，无需靠黑魔法启发式就能天然获得低延迟抢占；同时由于 `lag` 守恒，长期算力分配依然完全公平。

### 3.6 上下文切换（Context Switch）的真实代价

一次进程上下文切换远不止保存几十个通用寄存器（`RAX`–`R15`、`RSP`、`RIP`）这么简单：
- **直接代价**：内核保存/恢复寄存器、切换内核栈与 FPU/AVX/SIMD 寄存器状态（体积较大）。如果跨越不同进程（`mm_struct` 不同），还需要切换 `CR3` 页表基址寄存器。
- **间接代价（更大！）**：新进程工作集完全不同，会导致 **CPU L1/L2/L3 Cache 冷启动失效率暴增** 以及 **TLB 快表未命中**（尽管现代 x86_64 的 **PCID** 特性避免了切换 `CR3` 时暴力刷空整个 TLB）。因此线程数绝不是越多越好，通常 CPU 密集型设为核数 `N`（或 `N+1`），避免无意义的 `nonvoluntary_ctxt_switches` 抖动。

---

## 4. 关键系统调用与系统编程实践

### 安全地派生并回收子进程（防止孤儿/僵尸及错误清理）

```c
#include <errno.h>
#include <stdio.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

int main(void) {
    /* 1. 重要工程习惯：fork() 前务必刷新 stdio 用户态缓冲区，避免父子进程各自打印一份重复输出 */
    printf("Parent (pid=%d) about to fork...\n", getpid());
    fflush(stdout);

    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        return 1;
    }

    if (pid == 0) {
        /* 子进程分支：若不执行 exec，退出时尽量用 _exit() 而非 exit()，避免重复刷父进程继承的 stdio/atexit */
        printf("Child running: pid=%d, ppid=%d\n", getpid(), getppid());
        _exit(7);
    }

    /* 父进程分支：用 waitpid 阻塞回收，并处理可能的 EINTR 中断 */
    int status = 0;
    pid_t w;
    do {
        w = waitpid(pid, &status, 0);
    } while (w == -1 && errno == EINTR);

    if (w == -1) {
        perror("waitpid");
        return 1;
    }

    if (WIFEXITED(status)) {
        printf("Child %d exited normally with code=%d\n", w, WEXITSTATUS(status));
    } else if (WIFSIGNALED(status)) {
        printf("Child %d killed by signal=%d\n", w, WTERMSIG(status));
    }
    return 0;
}
```

> **异步回收子进程常见模式**：事件循环或长驻后台服务不能死等 `waitpid(..., 0)`，通常监听 `SIGCHLD` 信号（或使用 `signalfd`/`pidfd_open`），在主循环里用 `while (waitpid(-1, &status, WNOHANG) > 0) {}` 一次性收光所有已退出的子进程（因为标准信号不排队，一次 `SIGCHLD` 可能对应多个同时退出的子进程！）。

---

## 5. 本机可观测窗口与实战命令

```bash
# 1. 查看所有进程与线程 (LWP/TID)，注意 PID 与 SPID(线程ID) 的区别
ps -eLf | head -n 20

# 2. 查看进程树形父子关系与状态（含环境变量或命令行）
ps -ef --forest | head -n 30

# 3. 实时按核查看任务调度、上下文切换统计
vmstat 1 5          # 重点看 procs: r (运行队列) / b (不可中断阻塞 D) 与 system: in (中断) / cs (上下文切换)

# 4. 查看当前调度器参数与单个进程的调度统计（Linux 6.x EEVDF）
cat /proc/self/sched | head -n 30

# 5. 将进程绑定到指定 CPU 核心 0 和 1 上运行（降低跨 NUMA/Cache 抖动）
taskset -c 0,1 sleep 1 &
wait

# 6. 查看进程优先级与实时调度策略（SCHED_OTHER / SCHED_FIFO / SCHED_RR）
chrt -p $$
```

---

## 6. 常见误区与工程排障陷阱

1. **误区一：「我用 `kill -9 <pid>` 一定能杀掉任何顽固进程」**
   - **真相**：如果目标进程处于 **`D`（Uninterruptible Sleep）** 状态（例如卡在已断开的 NFS 挂载点或坏道磁盘读上），内核将拒绝投递任何信号，包括 `SIGKILL`。只有等底层驱动/I/O 超时返回（或者重启/卸载挂载点）它从内核态退回到用户态边界时，`SIGKILL` 才会生效。
2. **误区二：「`fork()` 后不加 `fflush(stdout)`，结果日志重复输出」**
   - **真相**：标准输出连接到终端（TTY）时默认是行缓冲（遇到 `\n` 刷新），但**重定向到文件或管道时变为全缓冲（通常 4 KiB 或 8 KiB）**。在 `fork()` 前未刷新的缓冲区内容存在于用户态内存堆里，会被 COW 原样复制给父子两个进程，导致子进程退出刷缓冲区时把父进程之前 `printf` 的内容又写了一遍！
3. **误区三：「多线程服务器中 `pthread_create` 越多并发越高」**
   - **真相**：一旦并发 runnable 线程数远超物理核心数（例如 8 核机器起 2000 个活跃线程），每个线程都要占 8 MiB 默认虚拟栈空间及各自内核 `task_struct`，调度器忙于来回抢占导致 `cs`（Context Switch）飙升、Cache 命中率暴跌，有效吞吐反而断崖式下降。现代服务端应采用「少量工作线程 + 非阻塞事件循环（`epoll`/`io_uring`）或用户态协程」模型。

---

## 7. 配套动手实验

请编译并运行第 3 个实验，直观观察两个现象：
1. `fork()` 后读取父进程预分配的 32 MiB 内存再写入时，`getrusage()` 记录的 **Minor Page Fault (`ru_minflt`) 瞬间暴涨数千次**（写时复制的铁证）。
2. 子进程退出而父进程故意晚 100ms 才调用 `waitpid()` 时，读取 `/proc/<child_pid>/stat` 亲眼看到 **`Z` 僵尸态**，回收后 `/proc` 条目随即消失。

- 实验源码：[03_fork_cow_zombie.c](../labs/03_fork_cow_zombie.c)

```bash
cd ../labs
make bin/03_fork_cow_zombie
./bin/03_fork_cow_zombie
```

---

## 8. 本章自测题

1. **同一进程下的两个线程调用 `getpid()` 返回值相同，调用 `syscall(SYS_gettid)` 返回值不同，它们在内核的 `task_struct` 里分别对应什么字段？**
   <details>
   <summary>参考解析</summary>
   `getpid()` 读取的是 `task_struct->tgid`（Thread Group ID，所有同组线程共享主线程创建时的 ID）；而 `gettid()` 读取的是 `task_struct->pid`（每个内核调度实体独有的唯一任务号）。也就是说，内核中我们习惯称呼的「线程」，本质上是 `tgid` 相同、共享 `mm_struct`/`files_struct` 的一组独立 `task_struct`。
   </details>

2. **假设一台 4 核机器，当前 CPU 利用率只有 5%，但 `uptime` 显示 Load Average 达到了 32.0，最先应该排查什么？**
   <details>
   <summary>参考解析</summary>
   应立刻用 `ps -eo pid,stat,comm | grep ' D'` 或 `vmstat 1`（看 `procs` 下的 `b` 列）确认是否存在大量处于 **`D`（Uninterruptible Sleep）状态** 的进程。Linux 将处于 `R` 和 `D` 状态的任务都计入 Load Average；低 CPU 配合超高 Load 几乎总是存储 I/O 卡顿、NFS 服务端无响应或内核级锁竞争导致任务长期卡在不可中断睡眠中。
   </details>

3. **简述为什么 Linux 6.6 引入 EEVDF 调度器替代使用长达 16 年的 CFS？**
   <details>
   <summary>参考解析</summary>
   CFS 只追求长期 `vruntime` 的绝对公平，本身没有原生的「任务期望响应时间片 / 截止时间」概念，导致延迟敏感型短任务难以优雅获得低延迟抢占（此前靠诸多启发式补丁和 `sched_wakeup_granularity_ns` 调参）。EEVDF 通过严谨的 `lag`（资格判定：`lag >= 0`）与 `Virtual Deadline`（基于任务时间片需求与权重算出的虚拟截止时间）统一了公平性与低延迟调度，代码更简洁且减少启发式误判。
   </details>

4. **如果父进程处理 `SIGCHLD` 时只调用一次 `waitpid(-1, &status, WNOHANG)` 而不用 `while` 循环，在高并发下会发生什么问题？**
   <details>
   <summary>参考解析</summary>
   标准信号（`SIGCHLD = 17`）在内核中是用位图（bitmask）记录的，**不支持排队**。如果在父进程正在处理上一个 `SIGCHLD` 或阻塞期间，同时有 3 个子进程退出，内核只会合并交付一次 `SIGCHLD`。若处理函数里只调一次 `waitpid`，另外 2 个子进程就会永久遗留为僵尸进程（`Z`）。因此必须用 `while (waitpid(-1, &status, WNOHANG) > 0)` 循环收干。
   </details>

---

## 9. 章节导航

- 上一章：[02. 程序如何变成进程：编译、ELF 格式、动态链接与 `execve` 加载](./02-elf-linking-and-loading.md)
- [返回学习总览](../README.md)
- 下一章：[04. 虚拟内存、页表、缺页异常、Page Cache 与内存分配器](./04-virtual-memory-and-mm.md)
