# 04. 虚拟内存、页表、缺页异常、Page Cache 与内存分配器

## 1. 本章定位与学习目标

内存管理往往是理解 Linux 最难啃、却回报率最高的一块拼图：为什么进程能申请几十 GB 虚拟内存而不立即耗尽物理 RAM？为什么 `free -h` 里明明 `free` 只剩几百 MB 却依然健康？为什么程序里 `free(ptr)` 了几百 MB 内存，用 `top` 看 `RSS` 却不降反滞？OOM Killer 到底按什么顺序挑倒霉进程下手？

学完本章，你应该能系统掌握：
1. x86_64 虚拟地址空间布局与 4 级（48-bit）/ 5 级（57-bit）硬件页表映射、`TLB` 与 `HugePages`；
2. 内核描述进程地址空间的核心结构：`mm_struct` 与 **Maple Tree**（Linux 6.1+ 替代红黑树管理 VMA）；
3. 缺页异常（Page Fault）完整路径：请求调页、Minor/Major Fault、COW 与 `SIGSEGV`；
4. 用户态分配器 `ptmalloc2`（`brk` vs `mmap`、tcache/arena）与内核 Buddy System / **SLUB** 分配器；
5. **Page Cache**、脏页回写、内存回收（`kswapd` / **MGLRU**）、Overcommit 与 OOM Killer 机制。

---

## 2. 核心心智模型与全景架构图

Linux 内存管理是**硬件 MMU 与软件内核共同上演的一场魔术**：每个进程都以为自己独享从 `0x0000...` 到 `0x7fff...` 的平坦 128 TiB 地址空间，实际上物理页帧只按需在真正触碰的那一微秒才由缺页异常按 4 KiB 懒分配。

```text
  x86_64 进程虚拟地址空间 (4-Level Paging, 48-bit)
+-------------------------------------------------------------------+ 0xFFFFFFFFFFFFFFFF
| 内核空间 (128 TiB, 所有进程共享高半区内核页表映射)                 |
| - Direct Mapping (物理内存线性直接映射区)                          |
| - vmalloc / vmemmap (页帧 struct page 元数据数组)                  |
| - 内核镜像代码段 (.text) & 模块                                    |
+-------------------------------------------------------------------+ 0xFFFF800000000000
|                     Non-Canonical Hole (非法地址黑洞)               |
+-------------------------------------------------------------------+ 0x00007FFFFFFFFFFF
| 用户栈 [stack] (向下生长)  <-- RLIMIT_STACK                        |
|        |                                                          |
|        v                                                          |
| 共享映射区 (mmap 区域: .so 动态库 / 匿名大块分配 / [vdso] / 文件映射)|
|        ^                                                          |
|        |                                                          |
| 用户堆 [heap] (brk / sbrk 向上生长)                                |
| .bss / .data / .rodata / .text (ELF 加载映射)                      |
+-------------------------------------------------------------------+ 0x0000000000000000

           [ 从 malloc() 到物理页帧的三层协作栈 ]
用户进程: malloc(size)  -->  glibc ptmalloc2 (Arena / tcache / bins)
                                  | (向内核批发虚拟地址空间)
                                  v
内核 VMA 层: brk() / mmap()  -->  mm_struct -> Maple Tree (vm_area_struct)
                                  | (真正读写触发硬件 #PF 缺页异常!)
                                  v
物理页分配层: Page Fault Handler  -->  Buddy System (分配 4KB*2^n 页帧)
                                  -->  SLUB (为内核自身对象切片, 如 inode/dentry)
                                  -->  Page Cache (缓存磁盘文件内容)
```

---

## 3. 底层机制深度剖析

### 3.1 虚拟地址、多级页表与 TLB

在 64 位 x86_64 上（默认 48 位有效虚拟地址，对应 256 TiB；支持 LA57 的服务器可达 57 位），虚拟地址并不把 48 位全部拿来做单层大数组索引（那样单进程页表就要几百 TB），而是切分成 **4 级（或 5 级）稀疏页表**：
- **`PGD`** (Page Global Directory, 9 bit) → **`P4D`** (5 级时启用) → **`PUD`** (9 bit) → **`PMD`** (9 bit) → **`PTE`** (9 bit) + **Page Offset** (12 bit = **4 KiB** 页内偏移)。
- 每次访存，CPU **MMU（内存管理单元）** 从 `CR3` 寄存器取出当前进程的 `PGD` 物理基址，由硬件直接走完 4 级页表。
- **TLB（Translation Lookaside Buffer）**：为了避免每次读内存都先读 4 次内存查页表，CPU 内置了超高速的页表缓存 TLB。进程切换时，现代 x86_64 利用 **PCID（Process-Context Identifier）** 给 TLB 条目打上地址空间标签，大幅减少刷 TLB 的损耗。
- **大页（HugePages: 2 MiB / 1 GiB）**：数据库（PostgreSQL / Oracle / JVM）动辄占用上百 GB 内存，使用 4 KiB 页会导致 TLB 频繁抖动（TLB Shootdown / Miss）。大页直接在 `PMD` 或 `PUD` 层结束映射，一个表项覆盖 2 MiB 或 1 GiB。Linux 提供两种形态：
  - **Explicit HugeTLB**：需管理员预留 `/proc/sys/vm/nr_hugepages`，物理连续锁定不换出。
  - **THP（Transparent HugePages）**：内核 `khugepaged` 自动把连续 512 个 4 KiB 匿名页合并为 2 MiB 大页。*注意：Redis/MongoDB/部分数据库常建议关闭 THP（设为 `madvise` 或 `never`），因为大页触发 COW 或内存碎片整理时的阻塞毛刺会显著增大尾延迟。*

### 3.2 内核的进程内存视图：`mm_struct` 与 Maple Tree

内核中每个进程拥有一个 `struct mm_struct`，其核心包括：
- `pgd`：指向进程顶级页表。
- **`mm_mt`（Maple Tree，Linux 6.1+ 里程碑重构）**：记录进程的所有虚拟内存区域 **`struct vm_area_struct`（VMA）**（比如代码段是一个 VMA，堆是一个 VMA，每个 `.so` 是若干 VMA）。在 Linux 6.1 之前使用的是「红黑树 + 双向链表」，存在锁粒度粗（一把大锁 `mmap_lock` 阻塞多线程 `mmap` 和缺页）的问题；**Maple Tree** 是一种 RCU 安全的 B 树变体，使 Linux 实现了 **Per-VMA 细粒度锁（`vma_lock`）**，高并发多线程程序缺页扩展性提升巨大。

### 3.3 缺页异常（Page Fault）：Linux 按需分配的引擎

`malloc()` 或 `mmap()` 返回成功时，内核**仅仅是在 Maple Tree 里插了一个 `vm_area_struct` 节点（记了一笔账：这段地址合法），物理内存与 PTE 页表项一个字节都没分配！**

直到你的代码第一次读写这个地址，CPU 发现页表项 `Present=0` 或权限不足，触发 **`#PF`（Page Fault）异常**，进入内核 `do_page_fault()` 分支判断：

1. **合法性检查**：去 `mm_mt` 查找该地址是否落在某个 VMA 内，权限（R/W/X）是否匹配。
   - **找不到 VMA 或越权写只读段**：内核当场判定段错误，向进程投递 **`SIGSEGV`**（常见报错 `Segmentation fault (core dumped)`）。
2. **Minor Page Fault（次缺页，无需磁盘 I/O）**：
   - **匿名页首次访问（Demand Zeroing）**：从 Buddy System 分配一个清零物理页帧，填入 PTE。
   - **写时复制（COW Fault）**：发生在 `fork()` 之后写入共享页，拷贝一份新物理页并设为可写。
   - **页已在 Page Cache**：访问映射文件时恰好物理页已在内存中，直接建立 PTE 映射即可。
3. **Major Page Fault（主缺页，必须阻塞等待磁盘 I/O）**：
   - 文件映射页不在内存（如首次读取可执行文件冷代码页或大文件），或者匿名页之前被换出到了 **Swap 分区**，必须挂起当前任务去磁盘读入物理页帧，耗时可达毫秒级（比 Minor Fault 慢上千倍！）。

### 3.4 用户态分配器（`ptmalloc2`）vs 内核分配器（Buddy / SLUB）

为什么 `malloc(16)` 不直接系统调用找内核要内存？一方面系统调用太慢，另一方面内核只管以 4 KiB 页为单位批发，自己零售 16 字节太浪费。

#### 用户态 glibc `ptmalloc2`
- **两套系统调用批发口**：
  - 小块（默认 `< 128 KiB`，可动态调优）：向内核调用 **`brk()` / `sbrk()`** 抬高堆顶指针 `[heap]`。
  - 大块（`>= 128 KiB`）：直接调用 **`mmap(MAP_ANONYMOUS | MAP_PRIVATE)`** 在共享映射区单独圈地。
- **内部回收机制**：线程各自有无锁快速缓存 **`tcache`**（Per-thread cache，64 个链表），释放的内存优先留在本线程 `tcache` 和全局 `Arena`（多核并发分成多个 Arena 减少锁竞争）的 `fastbin` / `unsorted bin` / `small bin` / `large bin` 中等待下次 `malloc` 复用。
- **经典悬案：为什么 `free()` 之后 `RSS` 往往不下降？**
  - 通过 `brk()` 扩出去的堆区是**连续线性栈顶**，只有**堆最顶端的连续空闲块超过阈值（如 128 KiB）**时，`ptmalloc2` 才会调用 `brk` 缩回给内核；只要堆顶还有一个 16 字节的小对象没释放（常见内存碎片），下面空闲了几百 MB 也还不了给操作系统！相比之下，**通过 `mmap()` 分配的大块在 `free()` 时会立刻调用 `munmap()` 还给内核**（或利用 `madvise(..., MADV_DONTNEED)` 主动归还物理页）。
  - *注*：Rust/C++ 高并发服务常改用 **`jemalloc`** 或 **`tcmalloc`**（`mimalloc`）来降低多核锁竞争和碎片率。

#### 内核态物理页管理
- **伙伴系统（Buddy System）**：管理所有物理页帧（`struct page` / 现代内核正逐步向 **`struct folio`** 演进）。将空闲页按 `2^0` 到 `2^10`（4 KiB 到 4 MiB）分成 11 阶链表，分配后可分裂，释放相邻伙伴块可合并抵抗外部碎片。查看命令：`cat /proc/buddyinfo`。
- **SLUB 分配器**：内核频繁创建销毁固定尺寸小结构体（`task_struct`、`inode`、`dentry`、`sk_buff`），SLUB 从伙伴系统批发整页，切成等宽对象池（Slab Cache），大幅减少内部碎片与初始化开销。查看命令：`cat /proc/slabinfo` 或 `slabtop`。

### 3.5 Page Cache、内存回收（MGLRU）、Swap 与 OOM Killer

- **Page Cache（页缓存）**：Linux 会把**绝大部分空闲物理内存**顺手拿来缓存从磁盘读取过的文件内容或待写入的修改（即**脏页 Dirty Pages**）。这就是为什么你第二次执行 `grep` 搜同一个大文件快如闪电——完全没走磁盘。当应用进程真正需要内存时，干净的 Page Cache 可以瞬间无痛丢弃并腾出物理页。
- **脏页回写（Writeback）**：`write()` 默认只把数据写进 Page Cache 就直接返回（速度飞快！）。后台内核刷盘线程（`flush-*`）会在满足以下条件时异步刷盘：
  - 脏页存活超时（`vm.dirty_expire_centisecs`，默认 30 秒）。
  - 脏页比例达到后台阈值（`vm.dirty_background_ratio`，默认约 10%）：后台异步刷盘，**不阻塞业务 `write()`**。
  - 脏页达到硬上限（`vm.dirty_ratio`，默认约 20%）：**业务进程自己触发同步写阻塞！**（系统卡顿常见元凶）。
- **内存回收（Reclaim）与 MGLRU**：
  - 当可用空闲页低于低水位（`low` watermark）时，唤醒 **`kswapd`** 内核线程在后台异步扫描并回收干净页或将冷匿名页写入 Swap；若跌破极低水位（`min`），申请者将被迫进入 **Direct Reclaim（直接内存回收）** 同步卡死等待。
  - 从 **Linux 6.1+** 起合入了更智能的 **MGLRU（Multi-Generational LRU）** 算法，取代经典 Active/Inactive 双链表，用多代位图大幅降低冷热页面误判和扫描 CPU 占用。
- **Overcommit 与 OOM Killer**：
  - 默认 `vm.overcommit_memory = 0`（启发式允许适度超售虚拟内存，因为多数应用申请了根本不用满）。设为 `1` 表示永远允许（Redis BGSAVE 常用）；设为 `2` 表示严格限制承诺上限。
  - 当物理内存 + Swap 彻底见底且无法再回收出页时，触发 **OOM Killer**。内核根据进程占用内存比例与 `/proc/<pid>/oom_score_adj`（`-1000` 免死金牌到 `+1000` 首选祭天，可以通过它保护核心数据库或 `sshd`）算出 **`oom_score`**，向得分最高者发送不可抗拒的 `SIGKILL` 并打印惨烈现场到 `dmesg`。

---

## 4. 关键系统调用与系统编程实践

### 内存指标四大核心维度：`VSS` / `RSS` / `PSS` / `USS`
排查进程到底占了多少内存，绝对不要只看 `top` 里虚无缥缈的 `VIRT`：
- **VSS (`VmSize` / `VIRT`)**：进程申请的所有虚拟地址空间总和（含未分配物理页的 `mmap` 保留区、共享库虚拟大小），**几乎不代表真实内存消耗**。
- **RSS (`VmRSS` / `RES`)**：当前实际驻留在物理 RAM 中的页大小（**包含与其他进程共享的 `.so` 共享库和共享内存**）。注意：如果把系统里 100 个进程的 RSS 全部相加，会远超物理内存，因为 `libc.so` 被重复计算了 100 遍！
- **PSS（Proportional Set Size）**：独占物理页 + **按共享进程数均摊的共享页**（如一个 2 MiB 共享库被 2 个进程映射，各算 1 MiB）。**所有进程 PSS 之和才真正约等于用户态实际消耗的物理总内存！**
- **USS（Unique Set Size）**：进程彻底独占的物理页（等于 `/proc/<pid>/smaps_rollup` 里的 `Private_Clean + Private_Dirty`），即**如果此时把该进程杀掉，系统立刻能白嫖回多少物理 RAM**。

### 判断页面是否真驻留内存：`mincore()` 与 `madvise()`

```c
#define _GNU_SOURCE
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>

/* 检查一段 mmap 区域有多少个 4 KiB 页面当前真正在物理内存 (RAM) 中 */
size_t count_resident_pages(void *addr, size_t len) {
    size_t pagesize = (size_t)sysconf(_SC_PAGESIZE);
    size_t npages = (len + pagesize - 1) / pagesize;
    unsigned char vec[4096]; /* 演示假定 npages <= 4096 */
    if (mincore(addr, len, vec) != 0) {
        perror("mincore");
        return 0;
    }
    size_t res = 0;
    for (size_t i = 0; i < npages; i++) {
        if (vec[i] & 1) res++;
    }
    return res;
}
```
使用 `madvise(addr, len, MADV_DONTNEED)` 可以主动通知内核：「这段匿名私有页的数据我不要了，立刻收回物理页帧」。对于高并发内存池（如 Go runtime 的 `sysUnused` 或 `jemalloc`），这是把空闲内存快速归还操作系统却又保留虚拟地址段的神器。

---

## 5. 本机可观测窗口与实战命令

```bash
# 1. 正确看内存：重点看 available（真正可用于启动新应用的容量 = free + 可回收 cache/slab），别盯着 free 慌！
free -h

# 2. 查看全系统精细内存账本（Page Cache, AnonPages, Slab, Dirty, PageTables）
head -n 35 /proc/meminfo

# 3. 观察当前进程详细内存映射及某次统计的 RSS / PSS / Private 独占份额
cat /proc/self/smaps_rollup

# 4. 实时观测缺页次数、Swap 换入换出 (si/so)、空闲与缓存变化
vmstat 1 5

# 5. 查看当前系统的内存水位阈值与 NUMA 区域统计
grep -E 'Node|min|low|high|nr_free_pages' /proc/zoneinfo | head -n 20

# 6. 查看当前进程缺页与页交换统计
ps -o pid,min_flt,maj_flt,vsz,rss,comm -p $$
```

---

## 6. 常见误区与工程排障陷阱

1. **误区一：「`free -h` 里 `free` 列只剩 200 MB，服务器内存快耗尽了！」**
   - **真相**：Linux 的哲学是「闲置的物理内存就是浪费」。它会自觉把剩下几 GB 内存全填满 `buff/cache` 来加速磁盘访问。**唯一需要关心的是 `available` 列**！只有当 `available` 跌至总内存的 5% 以下，且 `vmstat` 出现持续 `si/so`（Swap 频繁换入换出）或 `pgmajfault` 飙升时，才意味着物理内存真的吃紧。
2. **误区二：「把所有进程的 `RSS` 加起来比机器物理内存还要大，是不是内存泄漏或统计 Bug？」**
   - **真相**：完全正常。如果 50 个 Worker 进程共享一个 100 MB 的只读共享库或共享内存，这 100 MB 会被算进这 50 个进程各自的 `RSS` 里（虚增 5 GB）。统计集群真实物理内存占用应当读取 `/proc/<pid>/smaps_rollup` 里的 **`Pss`** 字段求和。
3. **误区三：「容器/业务进程里没有 Swap，为什么也会突然被 OOM 杀死？」**
   - **真相**：除了进程本身的 `RSS` 增长，还可能是：**① `tmpfs`（如 `/dev/shm` 或 `/run` 写入了大量临时文件，其数据算作 `Shmem` 并直接算在 cgroup 内存配额内且无法作为普通干净 Page Cache 释放）**；**② 大量内核元数据如 `dentry`/`inode` Slab 膨胀**（遍历几百万个小文件会导致 cgroup 内存统计包含 Kernel Slab 从而触发 OOM）。

---

## 7. 配套动手实验

请编译并运行第 4 个实验，直接通过 `mincore()` 系统调用亲眼验证 **Linux 虚拟内存的按需调页、`MADV_DONTNEED` 物理页回收、Minor Fault 计数器增量以及 `MAP_SHARED` 文件共享映射持久化**：

- 实验源码：[04_mmap_pagefault.c](../labs/04_mmap_pagefault.c)

```bash
cd ../labs
make bin/04_mmap_pagefault
./bin/04_mmap_pagefault
```

---

## 8. 本章自测题

1. **为什么 `malloc(1024 * 1024 * 1024)`（申请 1 GiB）在一台只有 512 MiB 物理内存且无 Swap 的 Linux 机器上（默认配置）竟然可能返回非 NULL 指针？什么时候会真正出事？**
   <details>
   <summary>参考解析</summary>
   Linux 默认开启了延迟物理分配（Demand Paging）与启发式内存超售（`vm.overcommit_memory = 0`）。`mmap()` 只是在进程的 Maple Tree 中添加了一个 1 GiB 的 VMA 记账节点，没有消耗任何物理页帧（除了极少量记录结构）。只有当程序真的循环逐页写入这 1 GiB 空间时，才会不停触发缺页异常申请物理页帧；直到物理内存耗尽无法回收时，内核才会唤醒 **OOM Killer** 将进程（或系统里高分的某进程）杀掉。
   </details>

2. **Minor Page Fault 和 Major Page Fault 的核心分界线是什么？哪些操作会产生大量 Minor Fault 却不需要读写磁盘？**
   <details>
   <summary>参考解析</summary>
   分界线在于**内核解决本次缺页是否需要发起块设备（磁盘/SSD）I/O 等待**。如果需要从磁盘读取文件内容或从 Swap 换入页面，导致任务睡眠等待 I/O，就是 **Major Fault**；如果仅需从 Buddy System 领一个清零页、执行 `fork()` 后的写时复制（COW），或者映射的页恰好已躺在 Page Cache 里，纯内存操作即可瞬间修复 PTE，就是 **Minor Fault**。像刚 `malloc` 大块内存初始化清零、大量 `fork` 后写共享数据都会产生海量 Minor Fault。
   </details>

3. **在 64 位服务器上调试内存泄漏时，用 `top` 观察到某个服务在高峰期后 `RES` 一直高居不下，但代码里确实已经 `free()` 了业务对象，可能是什么原因？（至少列举两点）**
   <details>
   <summary>参考解析</summary>
   ① **`ptmalloc2` 堆顶碎片阻断收缩**：如果存在少量长生命周期小对象落在了高地址堆顶，即使下方释放了大量通过 `brk()` 分配的小块内存，堆指针也无法向低地址回缩还给内核，只能留在 glibc 的空闲 bins/tcache 里（虽然这不算真泄漏，下次 `malloc` 会复用，但 `RSS` 居高不下）。② **内核 Page Cache 算在 `mmap` 文件映射里**，或者使用了自定义内存池/`jemalloc` 尚未触发 `madvise(MADV_DONTNEED)` 归还物理页（`jemalloc` 默认按 `dirty_decay_ms` 异步衰减归还）。
   </details>

---

## 9. 章节导航

- 上一章：[03. 进程、线程、生命周期与现代 Linux 调度器（CFS → EEVDF）](./03-process-thread-and-scheduling.md)
- [返回学习总览](../README.md)
- 下一章：[05. VFS、文件系统、缓冲/直接 I/O、零拷贝与 `io_uring`](./05-vfs-filesystems-and-io.md)
