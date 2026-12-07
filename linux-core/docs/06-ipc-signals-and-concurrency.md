# 06. 信号、进程间通信（IPC）、线程同步与 `futex` 机制

## 1. 本章定位与学习目标

现代系统往往由多进程协作和多线程并发共同构成。一旦进入并发世界，两个最致命的问题随之而来：**异步通知怎么安全送达（信号与事件）**，以及**共享状态怎么做到既正确又高性能（IPC 与锁/无锁原语）**。很多隐蔽至极的线上死锁——比如在信号处理函数里调了 `printf` 导致进程卡死、或者多线程程序里 `fork()` 导致子进程莫名僵死——根源都藏在这一章的底层细节里。

学完本章，你应该能清晰掌握：
1. 信号（Signal）在内核中的位图排队规则、交付时机、`SA_RESTART` 与 **异步信号安全（Async-Signal-Safe）** 铁律；
2. 现代安全接管信号的三大工业模式：**`signalfd`**、Self-pipe 与多线程专用信号线程；
3. Linux IPC 全景对比：匿名/命名管道（`PIPE_BUF` 原子性）、POSIX 共享内存、`eventfd`、`memfd_create` 与 **Unix Domain Socket（含跨进程传 FD 的 `SCM_RIGHTS`）**；
4. POSIX 线程同步原语（Mutex / Condition Variable / RWLock）底层如何依托 **`futex`**（Fast Userspace Mutex）实现无竞争零系统调用；
5. C11 内存序直观模型与**多线程下调用 `fork()` 的致命死锁陷阱**。

---

## 2. 核心心智模型与全景架构图

```text
  [ 信号投递时机：只在「内核态 -> 用户态」边界发生！ ]
  用户进程正在运行 ---> (发生系统调用 / 时钟中断 / 硬件中断) ---> 进入内核态
                                                                     |
  内核在退出准备返回 Ring 3 前检查:                                   v
  if (pending & ~blocked != 0) --> 修改用户栈压入信号上下文帧, 跳转至 handler()!
  (若该信号被阻塞 blocked，则挂在 pending 位图上直到解除阻塞才投递)

  [ futex (Fast Userspace Mutex) 双层加速设计 ]
   用户线程试图 lock(&mutex):
     |
     +--> [快速路径 (99% 无竞争情况)] 原子 CAS 指令修改用户态 32位整型 (0 -> 1)
     |     成功! 零系统调用、直接继续运行!
     |
     +--> [慢速路径 (发生竞争! 锁已被持有)]
           执行 syscall(SYS_futex, &lock_word, FUTEX_WAIT, 1, ...)
           内核计算 &lock_word 虚拟地址哈希 -> 挂入内核哈希桶等待队列睡眠!
           持有者解锁时 CAS (1 -> 0) 发现有等待者 -> syscall(SYS_futex, ..., FUTEX_WAKE, 1)
```

---

## 3. 底层机制深度剖析

### 3.1 信号（Signal）的内核机制与工程红线

信号是进程层面的软件异步中断通知：
- **标准信号（`1` – `31`，如 `SIGINT`, `SIGTERM`, `SIGSEGV`, `SIGCHLD`）**：内核用 64 位掩码（`sigset_t`）记录 `pending`（待处理）与 `blocked`（屏蔽阻塞）。**因为是单个 bit 位，相同标准信号在阻塞期间连续到达 10 次，最终只会被交付 1 次（不排队、会丢失次数！）**。
- **实时信号（`34` – `64`，`SIGRTMIN` ~ `SIGRTMAX`）**：挂在链表队列里，支持排队与携带附加整数/指针（`sigqueue()`），不丢次数。
- **`SIGKILL (9)` 与 `SIGSTOP (19)`**：**不能被捕获、不能被忽略、不能被阻塞**的终极控制手段（除第 03 章讲到的处于 `D` 状态或僵尸态之外）。

#### 为什么老旧的 `signal()` 已被淘汰，必须用 `sigaction()`？
早期 Unix 的 `signal()` 在不同系统上语义不一致（有的触发一次就自动重置为默认动作导致竞态），而且默认不屏蔽同类信号。现代 Linux 务必用 `sigaction()`：
- 可指定精确的 `sa_mask`（执行该处理函数期间自动屏蔽额外信号）。
- **`SA_RESTART` 标志**：当进程阻塞在 `read()` / `accept()` 等慢系统调用时被信号打断，设置 `SA_RESTART` 会尽量由内核自动重启调用；但对于像 `epoll_wait()`、`select()`、带超时的套接字操作等，依然会直接返回 `-1` 并置 **`errno = EINTR`**！因此工程级阻塞循环必须始终处理 `EINTR` 重试。

#### 致命红线：Async-Signal-Safe（异步信号安全）
设想主线程刚调用 `malloc()`，正拿着 glibc `ptmalloc2` 的内部锁修改链表，**恰好此时来了一个信号**，打断主线程切去执行你的 `signal_handler()`——如果你在 `signal_handler()` 里调用了 **`printf()`、`malloc()`、`free()` 或 `exit()`**，它又去抢同一把 `malloc` 锁或 `stdout` 锁，**瞬间永久自锁死（Self-Deadlock）**！

**POSIX 明确规定**：在信号处理函数内部，只能调用约 100 多个**异步信号安全函数**（如 `write()`、`_exit()`、`read()`、`kill()`），**严禁使用 `printf`、`malloc`、绝大多数非重入库函数**！
- **最佳实践**：
  1. 经典简单写法：handler 里仅设置 `volatile sig_atomic_t stop_flag = 1;`。
  2. **现代事件驱动架构最优解 (`signalfd`)**：先用 `sigprocmask(SIG_BLOCK, ...)` 把信号全屏蔽，再用 `signalfd()` 变成一个普通文件描述符扔进 `epoll`！信号到达时直接作为 `EPOLLIN` 事件在主循环里同步 `read()` 出来，你想怎么 `printf`、`malloc`、打日志全都没有风险。
  3. **多线程程序最优解**：主线程在 `pthread_create` **之前**阻塞所有关注信号（子线程会继承信号屏蔽字），然后专门启动一个普通工作线程循环调用 `sigwait(&set, &sig)` 同步收信号处理。

### 3.2 Linux IPC 通信全景对比矩阵

| IPC 机制 | 通信模式 | 核心特性与底层亮点 | 典型应用场景 |
| :--- | :--- | :--- | :--- |
| **匿名管道 `pipe` / `pipe2`** | 单向字节流（半双工） | 基于内核环形缓冲区；单次写入 `<= PIPE_BUF`（Linux 为 **4096 字节**）内核保证**多写入者原子交错不混杂** | Shell 管道、`fork` 父子协作、Self-pipe 唤醒 |
| **命名管道 FIFO (`mkfifo`)** | 单向字节流 | 挂载在文件系统路径上，供无亲缘关系进程通过路径打开通信 | 简单本地单机命令管道触发 |
| **POSIX 共享内存 (`shm_open`+`mmap`)** | 零拷贝共享内存 | 基于 `/dev/shm`（`tmpfs`）映射到多个进程页表，**速度极快（仅内存访问速度）**，但需自行配合信号量/原子锁/eventfd 同步 | 音视频帧共享、高频量化交易数据盘、本地数据库内存通信 |
| **POSIX 消息队列 (`mq_open`)** | 带优先级的离散消息 | 内核维护消息边界与优先级队列，支持异步通知 | 控制命令队列（使用不如 UDS 广泛） |
| **Unix Domain Socket (`AF_UNIX`)** | 双向流 (`SOCK_STREAM`) 或报文 (`SOCK_DGRAM`) | 走内核内存拷贝不走网卡协议栈；**杀手锏：支持通过 `sendmsg()` + `SCM_RIGHTS` 在无血缘进程间直接传递打开的 File Descriptor！** 以及 `SO_PEERCRED` 安全获取对端真实 PID/UID/GID | Docker/containerd/systemd/Postgres/Wayland 本地极速通信与 FD 托管热重启 |
| **`eventfd`** | 极轻量 64 位内核计数器 | 仅 8 字节内核计数器，比管道省大量内存和 FD；配合 `epoll` 用作线程/进程唤醒通知 | QEMU、异步通知框架事件循环唤醒 |
| **`memfd_create`** | 匿名内存文件句柄 | 不在磁盘或 `/tmp` 留文件名路径就能创建可 `mmap`/密封（`F_SEAL_*`）的内存文件，常配合 UDS 传给其他进程安全共享只读大块数据 | Wayland 图形缓冲区共享、无缝传递内存数据 |

### 3.3 POSIX 线程、同步原语与条件变量陷阱

- **线程模型与栈**：每个 `pthread` 默认在进程虚拟地址空间里申请独立用户栈（在 Arch/glibc x86_64 上默认通常 `8 MiB`，可用 `ulimit -s` 或 `pthread_attr_setstacksize` 调整），通过 `CLONE_THREAD` 与其他线程共享整个堆、全局变量、打开文件表与信号处理表。
- **Mutex（`pthread_mutex_t`）**：保护临界区互斥。注意互斥锁默认是非递归的，同一线程连续两次加锁直接自死锁。
- **读写锁（`pthread_rwlock_t`）**：读共享、写独占。适用于「读远多于写且临界区耗时稍长」的场景；注意极端高频读场景下读写锁内部维护读者计数本身可能引发 CPU Cache Line 伪共享（False Sharing）反而比细粒度互斥锁或 RCU 更慢。
- **条件变量（`pthread_cond_t`）的两大铁律**：
  1. 必须配合一个 `pthread_mutex_t` 使用。`pthread_cond_wait(&cond, &mtx)` 会在内核中**原子地完成「解锁 `mtx` 并挂起线程」**，并在被唤醒返回前**重新抢回 `mtx`**。
  2. **永远使用 `while (!condition)` 判断等待，绝不要用 `if (!condition)`！** 因为 POSIX 允许 **Spurious Wakeup（虚假唤醒）**，而且在唤醒与抢回锁的时间差内，条件状态可能已经被另一个线程抢先消耗掉了。

### 3.4 `futex`（Fast Userspace Mutex）：现代 Linux 锁性能的心脏

在早期操作系统里，每次加锁/解锁都要通过系统调用进内核排队，哪怕 99% 的情况根本没人在抢锁！Linux 2.6 引入了 **`futex`**（由用户态与内核态共同协作完成）：
- **无竞争路径（纯用户态，零系统调用）**：Mutex 本质上包裹了一个对齐的 32 位原子整数（如 `0 = 未锁`, `1 = 已锁无等待者`, `2 = 已锁且有等待者`）。加锁时 CPU 直接执行 `LOCK CMPXCHG` 原子指令试图把 `0` 改为 `1`，成功就立刻进入临界区，内核毫不知情。
- **竞争路径（陷入内核睡眠）**：若原值已经是 `1` 或 `2`，用户态把状态置 `2`，随后发起系统调用 `futex(uaddr, FUTEX_WAIT, 2, ...)`。内核根据用户虚拟地址 `uaddr`（或关联的内核物理页/inode，支持跨进程共享 `PTHREAD_PROCESS_SHARED`）做哈希，将其挂在对应的内核等待队列中真正进入 `S` 睡眠（彻底不耗费 CPU，不同于盲等自旋锁 Spinlock）。
- **唤醒路径**：持锁者解锁时原子减去计数，若发现原本是 `2`（说明有人睡在内核里），才调用 `futex(uaddr, FUTEX_WAKE, 1)` 唤醒一个等待者；如果原本是 `1`，说明根本没人等，解锁也做到**零系统调用**！

> 不仅是 C 的 `pthread_mutex`/`pthread_cond`，**Go 的 `sync.Mutex` / runtime 停车、`std::mutex` (C++)、Rust 的 `parking_lot` / `std::sync::Mutex`、JVM 的轻量级监视器锁**，在 Linux 底层几乎清一色构筑在 `futex` 之上。

### 3.5 C11 原子操作、内存序与多线程 `fork()` 灾难

- **为什么不能用普通 `int` 甚至 `volatile` 做线程间同步？**
  - `volatile` 在 C/C++ 中**仅阻止编译器缓存到寄存器，根本不提供跨核原子性，也不阻止 CPU 乱序执行（Store-Load Reordering）**！多线程共享计数与无锁标志位必须使用 `<stdatomic.h>`（如 `atomic_fetch_add`）或 GCC `__atomic` 内建原语。
  - **内存序直观理解**：
    - `memory_order_relaxed`：只保证该变量自身的原子性（如统计计数器累加），不约束前后其他内存读写的顺序。
    - `memory_order_acquire` / `memory_order_release`：**生产者-消费者同步黄金搭档**！写者把载荷写入普通内存后，用 `release` 存储标志位（保证之前的写操作绝不会重排到它后面）；读者用 `acquire` 读到该标志位为真时，保证能看见之前写入的完整载荷！
    - `memory_order_seq_cst`：默认最严格全局顺序一致，开销略大（x86 上普通 store 后往往需带 `MFENCE` 或 `XCHG`）。

- **多线程进程调用 `fork()` 的经典灾难**：
  - 在多线程进程中某个线程调用了 `fork()`，POSIX 规定：**新生成的子进程中只有调用 `fork()` 的那一个线程存活下来，其他所有线程都在子进程里瞬间蒸发消失**！
  - 但是，原地址空间中那些**由已经消失的线程持有的 `pthread_mutex_t`（包括 glibc 内部的 `malloc` 锁、日志库锁）却被完整写时复制保留了下来，且状态永远处于「已锁定」**！子进程一旦调用 `malloc()` 或抢那些锁，就会当场永久死锁。
  - **严格法则**：在多线程程序里 `fork()` 之后，子进程到达 `execve()` 之前，**只允许调用异步信号安全函数**（不要 `malloc`，不要打印日志，不要加锁），立刻 `execve()`！或者用 `pthread_atfork()` 预先安排加解锁回调，但最稳妥的依然是尽早用 `posix_spawn()` 替代裸 `fork()`。

---

## 4. 关键系统调用与系统编程实践

### 使用 `signalfd` 将异步信号化身为普通可读事件（彻底告别 handler 陷阱）

```c
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/signalfd.h>
#include <unistd.h>

int setup_signalfd(void) {
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);

    /* 1. 必须先在信号掩码中阻塞它们，防止内核按传统异步方式直接中断执行流 */
    if (sigprocmask(SIG_BLOCK, &mask, NULL) == -1) {
        perror("sigprocmask");
        return -1;
    }

    /* 2. 创建 signalfd，之后可直接像普通 socket 一样交给 epoll_wait 监听！ */
    int sfd = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    if (sfd == -1) {
        perror("signalfd");
        return -1;
    }
    return sfd;
}
```

### 多线程条件变量标准等待模板

```c
pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t  cond = PTHREAD_COND_INITIALIZER;
int ready = 0;

void consumer_wait(void) {
    pthread_mutex_lock(&lock);
    while (!ready) { /* 务必用 while 抵御虚假唤醒与状态重入竞争！ */
        pthread_cond_wait(&cond, &lock);
    }
    /* 在持有 lock 的安全状态下消费数据 */
    ready = 0;
    pthread_mutex_unlock(&lock);
}
```

---

## 5. 本机可观测窗口与实战命令

```bash
# 1. 查看当前进程对各个信号的捕获、阻塞、忽略掩码（十六进制位图）
grep -E 'Sig(Pnd|Blk|Ign|Cgt)|ShdPnd' /proc/self/status

# 2. 解读 /proc/<pid>/status 中的信号掩码（按位对应的信号编号可用 kill -l 查看）
kill -l

# 3. 查看本机 POSIX 共享内存对象 (/dev/shm) 与 System V IPC 资源 (ipcs)
ls -lh /dev/shm
ipcs -a

# 4. 查看当前活跃的 Unix Domain Socket 监听与连接状态
ss -xp | head -n 25

# 5. 查看当前系统的信号队列上限与管道默认上限
ulimit -i          # 待处理信号队列上限
cat /proc/sys/fs/pipe-max-size
```

---

## 6. 常见误区与工程排障陷阱

1. **误区一：「我在信号处理函数里打一行 `fprintf(stderr, "caught sig\n")` 方便调试，能有什么问题？」**
   - **真相**：线上偶发死锁的常客！`fprintf` 内部需要获取 `FILE *` 锁，并可能触发缓冲区内存分配（`malloc` 锁）。如果主程序恰巧在 `printf` 或 `malloc` 内部持锁时被信号中断，程序就会彻底卡死不动（用 `gdb` 挂载后看到堆栈里同时出现 `printf` -> `__GI___lll_lock_wait` 和信号帧就是铁证）。
2. **误区二：「管道并发写数据肯定安全，我在多个进程里同时向同一个管道 `write` 8 KB 日志」**
   - **真相**：POSIX 与 Linux 仅保证**单次写入长度不超过 `PIPE_BUF`（Linux 为 4096 字节）** 时内核保证原子不混杂。写入 8 KiB 超出了 4096 字节上限，如果遇到缓冲区剩余不足或调度打断，两个进程写的 8 KiB 数据会被拆碎并交叉穿插在一起变成乱码！
3. **误区三：「线程锁抢不过来时，在 `pthread_mutex_lock` 处写个 `while (!try_lock())` 自旋一定比阻塞快」**
   - **真相**：在单核或核数吃紧的环境下，用户态盲目死循环自旋锁不会主动让出时间片，甚至可能出现「持锁的线程被调度出去等着跑，而抢锁的线程在疯狂空转烧光整个时间片」的极端优先级反转卡死。除非明确持有锁仅几条指令且禁止抢占（内核态可用），用户态应直接信任基于 `futex` 的睡眠锁或先测试再决定。

---

## 7. 配套动手实验

请编译并运行第 6 个实验，直接通过代码体验并验证：
1. 用 **`signalfd`** 将阻塞的 `SIGUSR1` 信号同步转换为结构化 `signalfd_siginfo` 读取出来，完全消除异步信号安全隐患。
2. 4 个线程并发对同一个计数器各自累加 20 万次（理论总计 80 万）：对比**无同步直接累加（暴露典型 Read-Modify-Write 竞态丢更新）**、**`pthread_mutex_t`（底层 `futex` 保护）** 与 **C11 `_Atomic` 原子累加** 的精确性与性能差异！

- 实验源码：[06_signal_pipe_futex.c](../labs/06_signal_pipe_futex.c)

```bash
cd ../labs
make bin/06_signal_pipe_futex
./bin/06_signal_pipe_futex
```

---

## 8. 本章自测题

1. **如果进程 A 用 `sigprocmask` 屏蔽了 `SIGINT` 和 `SIGRTMIN`（第 34 号实时信号），期间连续向它发送了 5 次 `SIGINT` 和 5 次 `SIGRTMIN`，随后进程 A 解除屏蔽。分别会执行几次信号处理函数？**
   <details>
   <summary>参考解析</summary>
   `SIGINT`（编号 2，属于标准信号 1–31）在内核中仅以 `pending` 位图里的单个二进制位记录，后 4 次到来时该位已经置 1，全部被合并丢弃，解除屏蔽后**只执行 1 次** `SIGINT` 处理器。而 `SIGRTMIN`（编号 34，属于实时信号 34–64）在内核中挂载在 `sigqueue` 链表中排队（受 `RLIMIT_SIGPENDING` 限制），解除屏蔽后会**按顺序完整执行 5 次**。
   </details>

2. **为什么 Unix Domain Socket 的 `SCM_RIGHTS` 机制能把一个进程打开的 TCP 连接交给另一个毫无血缘关系的进程？背后传递的到底是什么？**
   <details>
   <summary>参考解析</summary>
   在发送端通过 `sendmsg()` 传入一个辅助控制数据数组携带整数 `fd` 时，**传递的绝不是一个孤立的数字**（同一个数字在接收端进程可能是完全不同的文件）。Linux 内核会在穿过 Socket 缓冲区时，查找发送端进程的 `fdtable` 取出对应的内核 **`struct file *` 指针**，增加它的引用计数，并在接收端进程调用 `recvmsg()` 时，**在接收端进程的 `fdtable` 里新分配一个空闲整数 FD 指向那个完全相同的内核 `struct file` 实例**。这正是 Nginx、Envoy 热重启无缝移交监听 Socket 与活跃客户端连接的底层核心。
   </details>

3. **为什么在使用 `futex` 实现的互斥锁上，无竞争时的加锁与解锁都不需要系统调用，而竞争发生时却必须陷入内核？**
   <details>
   <summary>参考解析</summary>
   因为两个线程共享同一块虚拟/物理内存中的锁状态字，当没有冲突时，CPU 硬件的缓存一致性协议（MESI）和原子指令（`lock cmpxchg`）本身就能在用户态毫秒级（甚至纳秒级）安全裁决归属权，根本用不着惊动内核。而一旦抢锁失败，用户态程序自己无法「优雅地主动挂起线程并让调度器把自己移出就绪队列（且确保不会错过解锁者的唤醒通知）」，必须借助内核将自己登记进基于该地址哈希的 waitqueue 休眠，等待持锁者解锁时通过 `FUTEX_WAKE` 唤醒。
   </details>

---

## 9. 章节导航

- 上一章：[05. VFS、文件系统、缓冲/直接 I/O、零拷贝与 `io_uring`](./05-vfs-filesystems-and-io.md)
- [返回学习总览](../README.md)
- 下一章：[07. Linux 网络协议栈深度解析与高并发 Socket/`epoll` 编程](./07-network-stack-and-epoll.md)
