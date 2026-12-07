# 05. VFS、文件系统、缓冲/直接 I/O、零拷贝与 `io_uring`

## 1. 本章定位与学习目标

「一切皆文件（Everything is a file）」是 Unix/Linux 最伟大的抽象：普通文件、目录、管道、Socket、终端、块设备乃至进程信息，全都通过统一的 `open()`/`read()`/`write()`/`close()` 接口被操作。支撑这一优雅设计的是 **VFS（虚拟文件系统）**，而在其下方则是极度考究性能的 Page Cache、`blk-mq` 多队列块设备层、零拷贝路径以及革命性的 **`io_uring`**。

学完本章，你应该能清晰回答：
1. VFS 四大核心内核对象（`super_block`、`inode`、`dentry`、`file`）如何协作？为什么文件名不存储在 `inode` 里？
2. 进程级 FD 表、系统级「打开文件描述（`struct file`）」与 `inode` 的三级关系：`dup()`、`fork()` 与两次独立 `open()` 对文件偏移量的行为有何本质差异？
3. 为什么有时删了一个几十 GB 的大日志（`rm`），`df -h` 却显示磁盘空间依然 100% 满？
4. Buffered I/O、`O_DIRECT`、`fsync`/`fdatasync`、零拷贝（`sendfile`/`splice`）以及 **`io_uring`** 各自解决什么问题？

---

## 2. 核心心智模型与全景架构图

Linux 文件与存储栈从上到下跨越了「命名空间抽象（VFS）→ 内存加速（Page Cache）→ 块设备调度（`blk-mq`）→ 硬件控制器（NVMe/AHCI）」四层：

```text
用户态进程:  fd = open("/data/log.txt", O_RDWR)
               |
===============|========================================================
内核空间:      v
  [ 三级文件描述符映射模型 ]
  进程 task_struct -> files_struct (fd 表: fd=3)
                                       |
  (dup/fork共享同一个struct file!)      v
                                  struct file (Open File Description)
                                  - f_pos (当前读写偏移量!)
                                  - f_flags (O_NONBLOCK, O_APPEND)
                                       |
                                       v
  [ VFS 虚拟文件系统四对象 ]       dentry ("log.txt" -> 目录项缓存 dcache)
                                       |
                                       v
                                  struct inode (元数据: 大小/权限/时间/数据块指针, 无文件名!)
                                       |
                       +---------------+---------------+
                       | (Buffered I/O)                | (O_DIRECT 绕过缓存)
                       v                               |
                  Page Cache (struct address_space)    |
                       | (脏页回写 / 缺页读入)          |
                       v                               v
  [ 具体文件系统: ext4 / xfs / btrfs / overlayfs ]  -->  构建 struct bio
                       |
                       v
  [ 通用块层 Generic Block Layer: blk-mq ] (Software Staging Queues -> Hardware Dispatch Queues)
  (I/O 调度器: none / mq-deadline / kyber / bfq)
                       |
                       v
  [ 设备驱动: NVMe / VirtIO-blk / SCSI ]  --> DMA 传输至物理 SSD/HDD
```

---

## 3. 底层机制深度剖析

### 3.1 VFS 四大核心对象

无论底层挂的是 ext4、XFS、NFS 网络文件系统，还是内存里的 `tmpfs`、`/proc`，都要向 VFS 注册各自的操作函数表（`file_operations`、`inode_operations`）：
1. **`super_block`（超级块）**：代表一个**已挂载的文件系统实例**。记录块大小、总容量、空闲块数、文件系统魔数与状态（如是否需要 `fsck`）。
2. **`inode`（索引节点）**：代表磁盘或内存中的一个**真实文件实体**。它拥有唯一编号（`ino`），存储文件类型、权限、UID/GID、硬链接计数（`i_nlink`）、时间戳（`atime`/`mtime`/`ctime`）、文件大小以及指向实际数据块的树/Extent 索引。**注意：`inode` 里绝对不保存文件名！**
3. **`dentry`（目录项）**：代表路径里的一个组成部分（例如 `/var/log/syslog` 中，`/`、`var`、`log`、`syslog` 各自对应一个 `dentry`），用来**把文件名映射到 `inode`**。目录本身在磁盘上就是一个「记录了文件名 → inode 号列表」的特殊文件。为避免每次解析路径都要扫磁盘，内核在内存中维护了巨大的哈希缓存 **`dcache`**（可用 `slabtop` 看到 `dentry` 缓存占用）。
4. **`file`（打开文件描述，Open File Description）**：每成功调用一次 `open()` 时创建的内核态实例（**非磁盘结构**）。它保存着本次打开的动态状态：**读写偏移量 `f_pos`**、文件状态标志（`O_RDONLY`、`O_APPEND`、`O_NONBLOCK`）和指向 `dentry`/`inode` 的指针。

### 3.2 内核三级文件描述符表与 `fork`/`dup`/`open` 的微妙语义

理解下面这三条规则，就能秒解 90% 的文件读写并发覆盖问题：
- **规则 A（两次独立 `open()` 同一个文件）**：创建两个独立的 `struct file`。进程 A 用 `fd1` 读完 100 字节，**完全不会推进** `fd2` 的 `f_pos`；但两者底层指向同一个 `inode`（如果都写同一文件且没加 `O_APPEND`，就会互相覆盖数据！）。
- **规则 B（`dup()` / `dup2()` / `fcntl(F_DUPFD)`）**：只在当前进程的 `fdtable` 里新增一个整数句柄指向**同一个 `struct file`**。两者**共享同一个 `f_pos` 偏移量和 `O_NONBLOCK` 状态**！典型应用是 Shell 重定向 `./app > out.log 2>&1`。
- **规则 C（`fork()` 之后）**：子进程拷贝父进程的 `fdtable`，因此父子进程同样**共享同一个 `struct file`**！父子进程同时向同一个日志文件写日志（或标准输出），偏移量是内核原子联动推进的。

### 3.3 硬链接、软链接与「删文件不释放空间」悬案

- **硬链接（Hard Link, `ln a b`）**：在目录数据块里新增一条记录，直接指向**同一个 `inode` 号**，并把 `inode->i_nlink` 加 1。硬链接与原文件完全平起平坐（无主次之分），不能跨文件系统挂载点，也不允许对目录建硬链接（避免形成目录环）。
- **软链接（Symbolic Link, `ln -s a b`）**：是一个独立的新 `inode`（文件类型 `l`），里面只保存了**目标路径字符串**，类似快捷方式。可跨文件系统、可指向目录、目标被删后会变成悬空链接（Dangling Symlink）。
- **经典悬案：为什么 `rm -f big.log` 后，`df -h` 显示空间没释放？**
  - 当一个文件被某个长驻进程（比如 Nginx 或 Java 服务）打开着（内核中该 `inode` 的内存引用计数 **`i_count > 0`**），即使你执行 `rm` 把它所有硬链接都删掉（磁盘引用计数 **`i_nlink == 0`**），内核也**只能抹去目录项，绝不能真正释放 `inode` 及其占用的磁盘块**——直到那个进程 `close(fd)` 或被重启退出，使 `i_count` 和 `i_nlink` 同时归零！这就是为什么在线清理满盘日志推荐用 `: > big.log`（截断）或配合 `lsof | grep deleted` 找到占用进程发信号让它 `reopen` 日志。

### 3.4 ext4 内部结构与日志（Journaling）模型

传统 ext2 直接把数据块指针放进 inode（间接块在超大文件时查找极慢），现代 **ext4** 核心改进包括：
- **块组（Block Groups）**：把磁盘划成若干 128 MiB 块组，让同一文件的元数据与数据尽量落在邻近物理区块上降低寻道/局部性开销。
- **Extent Tree（区段树）**：用「起始物理块号 + 连续块长度」替代海量单个块指针数组，一个 Extent 可描述长达 128 MiB 的连续空间，极大加速大文件分配与顺序读写。
- **日志（Journaling, `jbd2`）**：在写入复杂文件系统变化前，先写进环形日志区确保崩溃重启后元数据不损坏，提供三种一致性权衡：
  1. `journal`：元数据和数据**全写日志**（最安全但双倍写入最慢）。
  2. **`ordered`（ext4 默认）**：**只记录元数据日志，但强制保证新数据块先落盘，再提交元数据日志**，防止崩溃后新文件里出现别人以前删掉的残留脏数据。
  3. `writeback`：只管元数据日志顺序，不管数据何时落盘（最快，崩溃后文件尾部可能出现乱码/全零）。

### 3.5 Linux I/O 栈与各类 I/O 模式权衡

1. **Buffered I/O（默认）**：`read/write` 只跟内存 **Page Cache** 交互，享受内核预读（Readahead）与合并写（Write Coalescing）红利；缺点是经过一次「内核页缓存 ↔ 用户缓冲区」CPU 内存拷贝，且自己不可控淘汰策略（数据库如 PostgreSQL/MySQL InnoDB 自己管 Buffer Pool，不喜欢双份缓存）。
2. **`O_DIRECT`（直接 I/O）**：绕过 Page Cache，直接从用户缓冲区 DMA 到块设备。**严格要求**用户缓冲区起始地址、传输长度与文件偏移必须按块大小/扇区（通常 512 B 或 4 KiB）对齐，否则 `read/write` 直接报错 `EINVAL`！注意：**`O_DIRECT` 并不保证写完后磁盘持久化硬件缓存已刷盘，关键事务依然需要 `fsync`！**
3. **`fsync(fd)` vs `fdatasync(fd)` vs `O_SYNC`**：
   - `fsync()`：强制刷回该文件所有脏数据页 + 所有元数据（如 `mtime`、`inode` 大小变化）并向硬盘下发 Flush Cache 指令，**直到真正落盘才返回**。
   - `fdatasync()`：只刷回数据页以及**取回数据所必需的元数据**（如果文件大小没变，就省去一次只更新 `mtime` 的 `inode` 磁盘 I/O，数据库 WAL 日志极常用！）。
4. **块层多队列（`blk-mq`）**：现代 NVMe SSD 支持多达上千个并发硬件队列和上百万 IOPS，老式单请求队列加全局自旋锁完全带不动。`blk-mq` 为每个 CPU 核分配**软件暂存队列（Staging Queue）**，几乎无锁提交，再映射到多个**硬件派发队列（Dispatch Queue）**。对于高速 NVMe 盘，调度器常直接设为 `none`（FIFO 直通）避免调度算法反而成为 CPU 瓶颈；机械硬盘或桌面交互则可用 `mq-deadline` 或 `bfq`。

### 3.6 零拷贝技术与异步 I/O 的终极形态：`io_uring`

#### 传统网络发文件（4 次上下文切换 + 4 次拷贝）
`read(file_fd, buf, n)` + `write(sock_fd, buf, n)` 需要：`磁盘 → PageCache (DMA)` → `PageCache → 用户buf (CPU)` → `用户buf → SocketBuf (CPU)` → `SocketBuf → 网卡 (DMA)`，浪费两次无意义的 CPU 内存拷贝和内核态往返。
- **`sendfile(out_fd, in_fd, offset, count)`**：直接在内核态里完成 `PageCache → SocketBuf`，支持网卡硬件 **Scatter-Gather DMA** 时连内核内部 CPU 拷贝都能省掉（真正零拷贝），Nginx 静态文件加速核心基石。
- **`splice(fd_in, ..., fd_out, ...)`**：在任意两个内核描述符之间通过内核**管道（Pipe）缓冲区**零拷贝搬运数据（一端必须是 pipe），无需源头一定是普通文件。

#### `io_uring`（Linux 5.1+ 引入，持续高速演化）
早期 POSIX AIO 是在用户态用线程池模拟的；Linux 原生 `io_aio`（`io_submit`）设计残缺——**仅支持 `O_DIRECT`、Buffered I/O 会意外退化为阻塞、不支持网络/目录元操作**。

**`io_uring`** 从底层彻底重写了 Linux 异步 I/O 范式：
- 内核与用户进程通过 `mmap()` **共享两块无锁环形缓冲区（Ring Buffer）**：
  - **SQ（Submission Queue，提交队列）**：用户态往里写 SQE（提交请求条目：如读文件、接收 Socket、甚至 `openat`），推进尾指针。
  - **CQ（Completion Queue，完成队列）**：内核异步干完活后把结果 CQE 填进 CQ，推进尾指针，用户态直接从内存收割结果。
- **核心杀手锏**：
  1. **真正统一全支持**：Buffered I/O、Direct I/O、Socket 收发、文件打开关闭、`epoll` 均可异步提交。
  2. **批量摊薄系统调用**：一次性往 SQ 塞 100 个请求，只调一次 `io_uring_enter()`；若启用 **`SQPOLL` 模式**，内核会拉起专用轮询线程自动收 SQE，繁忙时用户态甚至**零系统调用**完成 I/O！
  3. **Registered Buffers / Files**：预先把缓冲区和 FD 注册给内核，省去每次请求查表和 Pin 内存页的开销。

---

## 4. 关键系统调用与系统编程实践

### 无竞争原子位置读写：`pread()` / `pwrite()` 与 `O_CLOEXEC`

在多线程并发读写同一个共享文件描述符时，千万不要用「`lseek()` + `read()`」两步走——中间一旦被其他线程抢占改了共享的 `f_pos`，读出的数据位置就彻底乱了！应当使用原子定位系统调用：

```c
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

/* 安全打开文件：始终带上 O_CLOEXEC 防止 fork+exec 时文件句柄泄漏给子进程 */
int open_safe(const char *path) {
    int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) {
        perror("open");
    }
    return fd;
}

/* 多线程安全的定点读写：完全不读取也不修改 struct file 中的 f_pos 偏移量！ */
ssize_t read_at_offset(int fd, void *buf, size_t count, off_t offset) {
    ssize_t total = 0;
    char *p = (char *)buf;
    while ((size_t)total < count) {
        ssize_t n = pread(fd, p + total, count - (size_t)total, offset + total);
        if (n == 0) break; /* EOF */
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        total += n;
    }
    return total;
}
```

> **提示**：对于日志追加场景，打开文件时加上 **`O_APPEND`**，Linux 内核会保证每次 `write()` 时「把 `f_pos` 移到当前文件末尾并写入数据」作为一个不可分割的原子操作执行，多进程并发追加日志绝不会互相覆盖！

---

## 5. 本机可观测窗口与实战命令

```bash
# 1. 查看当前挂载的所有文件系统（含伪文件系统、挂载选项如 relatime, rw）
findmnt -t ext4,xfs,btrfs,tmpfs,overlay

# 2. 查看块设备拓扑（磁盘、分区、类型、挂载点、物理/逻辑扇区大小）
lsblk -o NAME,SIZE,TYPE,FSTYPE,MOUNTPOINTS,ROTA,SCHED

# 3. 查看当前系统可用的块 I/O 调度器（方括号中为当前生效调度器）
for q in /sys/block/*/queue/scheduler; do echo "$q: $(cat "$q")"; done

# 4. 查看当前打开文件的 inode 与 fd 状态（对比两个终端或当前 shell 打开的文件）
ls -l /proc/$$/fd
cat /proc/$$/fdinfo/0      # 可以直接看到 pos (当前偏移量!), flags (八进制打开模式) 和 mnt_id

# 5. 查看系统整体已打开文件句柄与 dentry/inode 缓存数量
cat /proc/sys/fs/file-nr   # 已分配fd数 / 未使用(历史兼容0) / 系统级最大上限
head -n 10 /proc/slabinfo  # 可见 dentry / ext4_inode_cache 等对象池

# 6. 查看文件的物理 inode 号与硬链接计数
stat /etc/hosts
```

---

## 6. 常见误区与工程排障陷阱

1. **误区一：「调用 `write()` 返回成功，数据就已经安全存到磁盘上了」**
   - **真相**：在没有指定 `O_SYNC`/`O_DSYNC` 的情况下，`write()` 返回仅仅代表「用户态数据已经拷贝进内核的 Page Cache 内存」。如果下一秒机器突然掉电，过去几秒到 30 秒的写入极可能瞬间蒸发。对事务一致性要求高的软件（数据库、消息队列、重要配置文件安全替换）必须严格执行：**写临时文件 → `fsync(tmp_fd)` → `close(tmp_fd)` → 原子 `rename(tmp, target)` → `fsync(dir_fd)`（刷目录项保证断电后新文件名存在！）**。
2. **误区二：「`O_DIRECT` 比 Buffered I/O 一定更快」**
   - **真相**：小块随机读或热点集中场景下，Buffered I/O 利用 RAM 里的 Page Cache 命中所获得的微秒级响应远远碾压物理 SSD 延迟！只有在应用自己构建了完善的内存缓存（如数据库 Buffer Pool）、或者读写一次性超大冷数据不想把宝贵 Page Cache 冲刷污染干净时，使用 `O_DIRECT` 才真正受益。
3. **误区三：「在多线程程序里用 `open()` 后再去调 `fcntl(fd, F_SETFD, FD_CLOEXEC)` 就够安全了」**
   - **真相**：如果线程 A 刚执行完 `open()` 还没来得及调用 `fcntl()`，就在这一瞬间线程 B 调用了 `fork()` + `execve()`，该 `fd` 就已经漏进子进程里了（TOCTOU 竞态）。现代 Linux 必须从源头在 `open(..., O_CLOEXEC)`、`socket(..., SOCK_CLOEXEC)`、`epoll_create1(EPOLL_CLOEXEC)` 中原子设置该标志。

---

## 7. 配套动手实验

请编译并运行第 5 个实验，亲手验证：
1. 两次独立 `open()` 与 `dup()` 共享 `struct file` 偏移量的截然不同行为。
2. `pread()` 如何在读取数据的同时完全保持 `f_pos` 纹丝不动。
3. 硬链接共享 `st_ino` 且 `st_nlink == 2`、软链接拥有独立 `st_ino`，以及 **`unlink()` 删除原文件名后通过已打开的 `fd` 依然能完整读出数据**的底层实证！

- 实验源码：[05_fd_dup_io_modes.c](../labs/05_fd_dup_io_modes.c)

```bash
cd ../labs
make bin/05_fd_dup_io_modes
./bin/05_fd_dup_io_modes
```

---

## 8. 本章自测题

1. **为什么说在同一个文件系统内移动一个 50 GB 的大文件（`mv /data/a.iso /data/archive/a.iso`）能在几毫秒内瞬间完成，而跨挂载点移动却要花几分钟？**
   <details>
   <summary>参考解析</summary>
   在同一个文件系统内执行 `mv`，底层只需调用一次 `rename()` 系统调用：在旧目录文件中删掉旧名字条目，并在新目录文件中添加一条指向**同一个 `inode` 号**的 `dentry` 映射，磁盘上 50 GB 的数据块完全一动不动。而如果跨挂载点（`EXDEV` 错误），`mv` 命令不得不退化为「在目标文件系统创建新 `inode` → 完整读写拷贝 50 GB 数据 → 删除源文件」。
   </details>

2. **假设你用 `open()` 打开了一个文件得到 `fd1`，然后调用 `fd2 = dup(fd1)`，接着用 `fcntl(fd1, F_SETFL, O_NONBLOCK)` 修改状态，再 `close(fd1)`。请问：`fd2` 会受 `O_NONBLOCK` 影响吗？文件本身关闭了吗？**
   <details>
   <summary>参考解析</summary>
   `fd2` **会变为非阻塞**！因为 `F_SETFL` 修改的是 `struct file`（系统级打开文件描述）上的 `f_flags` 和偏移量，`dup()` 得到的 `fd1` 和 `fd2` 指向同一个 `struct file`（而如果是修改句柄自身属性的 `F_SETFD` 如 `FD_CLOEXEC`，则只影响单个句柄互不干扰）。调用 `close(fd1)` 仅使 `struct file` 的引用计数减 1，因为 `fd2` 仍在使用它，底层资源并未释放，通过 `fd2` 依然可以正常读写。
   </details>

3. **简述为什么 `io_uring` 能在极高 IOPS 场景下显著超越传统的 `epoll` + 线程池模式，尤其针对本地磁盘异步 I/O？**
   <details>
   <summary>参考解析</summary>
   首先，普通文件（Regular File）在 `epoll` 中**永远是立即就绪的**——因为 Linux 默认的磁盘缓冲读并不支持用 `epoll` 等待异步完成（用线程池阻塞 `pread` 则带来了线程调度上下文切换）；而过去的 `io_aio` 只支持对齐的 `O_DIRECT` 且有很多同步阻塞退化陷阱。`io_uring` 通过用户/内核共享的 SQ/CQ 环形缓冲区实现了真正全类型的内核级异步化，支持批量提交/收割（甚至 `SQPOLL` 零系统调用）、预注册文件句柄与内存页，从而将单位 I/O 的 CPU 与系统调用切换开销压到最低。
   </details>

---

## 9. 章节导航

- 上一章：[04. 虚拟内存、页表、缺页异常、Page Cache 与内存分配器](./04-virtual-memory-and-mm.md)
- [返回学习总览](../README.md)
- 下一章：[06. 信号、进程间通信（IPC）、线程同步与 `futex` 机制](./06-ipc-signals-and-concurrency.md)
