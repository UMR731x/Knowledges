# 10. Linux 可观测性体系、eBPF 原理与生产性能排障实战

## 1. 本章定位与学习目标

前面九章我们把 Linux 从硬件中断、ELF、进程调度、虚拟内存、VFS I/O、IPC 到网络、systemd、容器底座的内部图纸全部摊开。最后一章解决一个终极实战问题：**当生产服务器半夜报警、卡顿、OOM 或丢包时，你该用什么方法论和工具链在 60 秒内精准定位到上面哪一个内核环节出了毛病？**

学完本章，你应该能系统掌握：
1. 系统排障通用方法论：**USE 方法**、**RED 方法** 与「60 秒黄金初始排查清单」；
2. 四大观测基石的原理与适用边界：**`/proc` & `/sys` 计数器**、**`ptrace` (`strace`/`gdb`)**、**PMU 采样 (`perf` 与火焰图)**、以及颠覆性的现代内核观测技术 **eBPF**；
3. **四大生产高频故障全链路排障剧本**（CPU/Load 飙高、内存异常/OOM、磁盘 I/O 卡顿、网络丢包与状态堆积）；
4. Arch Linux + WSL2 本地排障工具安装与实战速查表。

---

## 2. 核心心智模型与全景架构图

```text
  [ Linux 可观测性四大数据源与开销对比 ]

  1. 计数器视图 (/proc, /sys, netlink/ss)   --> 零/极低开销，看「宏观状态与总量」(首选起点!)
  2. 采样剖析   (perf + PMU + FlameGraph)    --> 低开销(1%~3%)，看「CPU 热点代码栈与函数占比」
  3. 动态追踪   (eBPF: kprobe/tracepoint/BTF)--> 低开销、内核态聚合直方图，看「微秒级延迟分布与任意内核事件」
  4. 断点拦截   (ptrace: strace / gdb)       --> 极高开销(放大数十倍延迟!)，严禁直接对高QPS线上主进程裸跑!

  [ eBPF 安全执行引擎架构 (Linux 现代超级观测底座) ]
  用户态 (bpftrace / BCC / libbpf + CO-RE)
     |  1. 编译成 eBPF 通用字节码 + BTF 类型信息
     v  bpf(BPF_PROG_LOAD)
  +-------------------------------------------------------------------+
  | 内核 Verifier (验证器): 静态 DAG 检查！                            |
  | - 绝对禁止死循环 / 越界指针读写 / 未初始化内存 / 超过指令上限         |
  | - 保证任何合法通过的 eBPF 程序在内核态绝对安全、不崩溃、不死机!       |
  +---------------------------------+---------------------------------+
                                    |  2. JIT 编译成原生 x86_64/ARM64 机器码
                                    v
  挂载到内核 Hook: [kprobe] [uprobe] [tracepoint] [raw_tp] [XDP] [LSM]
                                    |  3. 产生直方图 / 延迟统计 / 环形事件流
                                    v
             BPF Maps / BPF RingBuffer  ---> 用户态高效异步消费展示!
```

---

## 3. 底层机制深度剖析

### 3.1 科学排障方法论：告别无头苍蝇式猜谜

遇到问题立刻乱改内核参数是工程师的大忌。推荐结合 Brendan Gregg 提出的两套标准框架：

1. **USE 方法（针对硬件与内核资源瓶颈）**：对系统里的每一个物理/虚拟资源（**CPU、内存、磁盘、网卡、文件句柄、端口**），依次检查三项指标：
   - **Utilization（利用率）**：资源忙的时间比例（如 CPU 100%、网卡跑满千兆）。
   - **Saturation（饱和度）**：由于满载而开始排队的任务数（如 CPU 运行队列 `r` 长度、磁盘请求队列长度、TCP Accept Queue 溢出）。
   - **Errors（错误数）**：硬件错误、网卡丢包 `drop`、ECC 内存纠错、磁盘坏块错误。
2. **RED 方法（针对业务请求微服务接口）**：**Rate（请求速率）**、**Errors（错误率）**、**Duration（耗时分布 P50/P95/P99）**。一旦接口 Duration 飙升，立刻切换 USE 方法看是哪个底层资源进入了 Saturation。

### 3.2 四大核心观测机制深度原理

#### 1. `ptrace` 机制与为什么不能在线上随便跑 `strace`
`strace` 底层依赖 `ptrace` 系统调用附着到目标进程。每当目标进程**进入系统调用前**和**退出系统调用后**，内核都会强制向目标发送 `SIGTRAP` 把它**暂停挂起**，上下文切换唤醒 `strace` 进程读取寄存器并打印，然后再 `PTRACE_SYSCALL` 放行目标。
- **严重代价**：每次系统调用从 1 次切换暴增到额外 2 次进程间上下调度，高并发下可能让目标程序吞吐直接**暴跌 10 倍–100 倍**！只在复现环境、低流量进程或短时间（1-2秒）快速抓异常报错时谨慎使用（`strace -f -T -e trace=file,network -p PID`）。

#### 2. `perf` 硬件采样与火焰图（FlameGraph）读法
`perf record -F 99 -a -g -- sleep 30` 利用 CPU 硬件 PMU（性能监控单元）每隔约 10ms（99 Hz，故意避开 100 Hz 防与系统定时器锁步谐振）打断各个 CPU，记录当时的用户态和内核态调用栈快照，开销极低（< 2%）。
- **如何一眼看懂 CPU 火焰图？**
  - **Y 轴**：函数调用栈深度（从底下的 `main` / `_start` 一直向上生长到栈顶正在执行的函数）。
  - **X 轴**：**不是时间顺序！而是按字母顺序合并采样样本后的宽度比例**。
  - **排障铁律**：盯着**顶层宽平的「平顶山（Plateau）」**！顶部平得越宽的函数，说明在采样期间它本人（Self Time）直接占用 CPU 执行的时间越长——那就是最肥的性能热点！

#### 3. eBPF：不用写内核模块也能在内核里安全运行自定义探针
过去想在内核里统计 `ext4` 每次刷盘耗时分布，要么自己写极度危险的 `.ko` 内核模块（一空指针就整机 Kernel Panic），要么只能全量打印巨大日志到用户态慢死。**eBPF** 彻底改变了游戏规则：
- **安全保证（Verifier + JIT）**：用户把受限 C 代码编译成 eBPF 字节码传给内核，内核 **Verifier** 像形式化证明器一样检查每条路径，拒绝无界循环和越界访存；通过后 **JIT** 编译成原生机器码，性能接近原生内核函数！
- **内核内部聚合并用 Map/RingBuf 回传**：如果每秒发生 100 万次磁盘读写，eBPF 直接在内核 **BPF Map** 里累加好纳秒级延迟直方图（Histogram），用户态每 1 秒只读几十个数字出来画图，告别海量文本拷贝。
- **CO-RE（Compile Once – Run Everywhere）+ BTF**：过去 eBPF 严重依赖当前机器必须安装对应的内核头文件才能编译；现代内核开启 `CONFIG_DEBUG_INFO_BTF=y` 后，内核自带完整结构体偏移元数据（`/sys/kernel/btf/vmlinux`），一份编译好的 eBPF 二进制可直接跨不同 Linux 5.x/6.x 发行版运行！

---

## 4. 60 秒黄金初始排查清单与四大排障剧本

登录到一台刚告警的 Linux 服务器，按以下顺序敲完只需不到 60 秒即可锁定大方向：
1. `uptime` → 看 1/5/15 分钟 Load Average 趋势。
2. `dmesg -T | tail -n 30`（或 `journalctl -k -n 30`）→ 检查是否刚发生过 **OOM Killer**、硬件报错、NFS 断连或文件系统只读保护。
3. `vmstat 1 5` → 全局透视 `r`（CPU排队）、`b`（D状态）、`si/so`（Swap换入换出）、`us/sy/id/wa/st`（CPU时间去向）、`cs`（上下文切换）。
4. `mpstat -P ALL 1` → 看是否单核跑满（如单线程瓶颈或单网卡软中断绑定在 CPU 0 打满 `%soft`）而其它核闲着。
5. `pidstat 1` → 精准抓出此刻最吃 CPU、最吃内存、或者 I/O 读写最多的具体 PID。
6. `iostat -xz 1` → 看磁盘队列深度（`aqu-sz`）、单次 IO 延迟（`r_await` / `w_await`）和饱和度 `%util`。
7. `free -h` & `cat /proc/pressure/{cpu,memory,io}` → 看真实 `available` 内存及 PSI 阻塞比率。
8. `ss -s` & `ip -s link` → 看各状态 Socket 总数与网卡丢包/错包计数。

### 剧本 1：CPU 飙高或 Load Average 异常暴涨
- **现象 A：`%us`（用户态）极高**
  - 排查：`top -H -p <pid>` 找出跑满的具体线程 TID → 用 `perf top -p <pid>`（或 `jstack` / `pprof`）抓出热点函数（常见如死循环、正则回溯、低效 JSON/锁自旋）。
- **现象 B：`%sy`（内核态）异常高（> 30%）或 `cs` 巨高**
  - 排查：大量频繁小系统调用（如死循环发 1 字节包）、或者大量多线程争夺同一把锁疯狂调用 `futex(WAIT/WAKE)`、或者海量页面缺页与软中断风暴（看 `%si` 配合 `/proc/softirqs`）。
- **现象 C：Load Average 极高，但 `%us + %sy` 很低，`%wa` 高或 `vmstat` 里 `b` 列大于 0**
  - 根因：大量进程卡在 **`D` 状态（不可中断睡眠）**！用 `ps -eo pid,stat,wchan:25,comm | grep ' D'` 直接查看 `wchan`（当前进程正堵在哪个内核函数上，比如 `nfs_wait` 或 `blk_mq_get_tag`），立马定位磁盘/存储故障。

### 剧本 2：内存吃紧、神秘膨胀或发生 OOM Killer
- **步骤 1**：先看 `dmesg -T | grep -i -E 'oom|killed process'`，确认谁被杀了、当时谁分数（`oom_score`）最高以及是因为物理耗尽还是触碰了 cgroup `memory.max`。
- **步骤 2**：看 `free -h` 里的 `available` 与 `/proc/meminfo`：
  - 若 `AnonPages` 持续单调上涨 → 用户进程真实堆内存泄漏（用 `ps -eo pid,rss,vsz,comm --sort=-rss | head` 抓 Top 进程，看 `/proc/<pid>/smaps_rollup` 区分真实独占内存）。
  - 若 `Slab`（特别是 `SUnreclaim`）巨大 → 检查 `/proc/slabinfo` 或 `slabtop`，常见原因如海量小文件引发 `dentry`/`inode_cache` 暴涨（可用 `echo 2 > /proc/sys/vm/drop_caches` 临时紧急验证释放干净目录项缓存，**切记不是常态方案**），或内核驱动泄漏。
  - 若 `Shmem` 巨大 → 检查 `/dev/shm` 或 `/run` 里的 `tmpfs` 内存文件是不是写爆了却忘了删！

### 剧本 3：磁盘 I/O 卡顿（系统假死、写请求突然超时数秒）
- **关键指标（`iostat -xz 1`）**：
  - 不要迷信 `%util == 100%`：对于并发能力极强的现代 NVMe SSD，同时处理 1 个请求和 64 个请求都是忙状态 `%util 100%`，但前者还远没饱和！**真正代表磁盘撑不住了的指标是 `r_await` / `w_await`（平均响应延迟从 0.2ms 涨到几十上百毫秒）配合 `aqu-sz`（平均队列深度持续飙升）**。
- **隐蔽元凶：Page Cache 脏页集中爆发刷盘**
  - 查看 `grep -E 'Dirty|Writeback' /proc/meminfo`。如果业务平时缓存在内存中积累了数 GB `Dirty`，一旦触发 `dirty_ratio` 同步回写阈值，全部业务 `write()` 突然阻塞数秒（用 `iotop` 或 `pidstat -d 1` 抓出吞吐大户，适当调低 `vm.dirty_background_bytes` 让内核尽早平滑异步消化脏页）。

### 剧本 4：网络诡异超时、连不上或吞吐上不去
- **步骤 1（看状态分布）**：`ss -tan | awk 'NR>1 {++s[$1]} END {for (k in s) print k, s[k]}'`。大量 `CLOSE_WAIT` → 查业务代码未关闭连接泄漏！大量 `SYN-RECV` → 检查是否 SYN Flood 或被防火墙拦截回包。
- **步骤 2（看全连接溢出）**：`ss -lnt` 对比监听端口 `Recv-Q` 与 `Send-Q`，并查 `nstat -az TcpExtListenOverflows TcpExtListenDrops`。若持续增长，调大 `somaxconn` 与应用 `backlog`，排查应用 `accept()` 阻塞点。
- **步骤 3（看重传与网卡丢包）**：
  - `ss -tin dst <ip>` 看该连接 `retrans`（重传次数）和 `rtt`（往返延迟），若重传率飙升说明链路拥塞或对端掉包。
  - `ip -s link` 看 RX/TX `dropped` 和 `errors`；查 `/proc/net/softnet_stat` 第 2 列（Ring Buffer 溢出，需调大 `ethtool -G` 环形队列尺寸）与第 3 列 `time_squeeze`（软中断处理预算不够，可适当调大 `net.core.netdev_budget` 并确认多队列网卡开启 RSS/RPS 均匀打散到所有 CPU 核）。

### 生产排障工具选型速查矩阵

| 场景维度 | 宏观计数器（极低开销，首选） | 深入追踪 / 剖析（定位代码级与微秒延迟） | 典型诊断目标 |
| :--- | :--- | :--- | :--- |
| **CPU 与调度** | `uptime`、`vmstat 1`、`mpstat -P ALL 1`、`pidstat -u 1`、`/proc/pressure/cpu` | `perf top`、`perf record -F 99 -g` + FlameGraph、`runqlat` (eBPF) | `%us`/`%sy`/`%si` 热点函数、调度排队延迟、CPU Throttling |
| **内存与缓存** | `free -h`、`/proc/meminfo`、`vmstat 1` (`si`/`so`)、`slabtop`、`/proc/pressure/memory` | `/proc/<pid>/smaps_rollup`、`dmesg` OOM 日志、`valgrind`/`ASAN` | RSS 泄漏 vs Page Cache、`Direct Reclaim`、Slab 膨胀、OOM 现场 |
| **存储与 I/O** | `iostat -xz 1`、`pidstat -d 1`、`/proc/pressure/io`、`df -h` & `df -i` | `iotop`、`biosnoop`/`biolatency` (eBPF)、`lsof +L1` | NVMe 真实读写延迟 (`await`)、脏页集中回写、未释放已删大文件 |
| **网络与协议栈** | `ss -tunap`、`ss -lnt`、`ss -tin`、`ip -s link`、`nstat -az`、`/proc/net/softnet_stat` | `tcpdump -nn -i any`、`tcplife`/`tcpretrans` (eBPF) | 全连接溢出、`CLOSE_WAIT` 句柄泄漏、TCP 重传、软中断单核打满 |

> **排障黄金原则：永远先用 `/proc` 与低开销宏观指标（第 2 列）缩小嫌疑范围到具体子系统与 PID，再针对性地拿出高侵入工具（`gdb`/`strace`/`tcpdump`）做精准手术。**

---

## 5. 本机可观测窗口与实战命令速查

### 本机 Arch Linux 立即可用命令
```bash
# 查看各进程上下文切换、缺页与内存占用排行榜
ps -eo pid,ppid,stat,%cpu,%mem,rss,min_flt,maj_flt,comm --sort=-%cpu | head -n 15

# 一行流观察 CPU、阻塞队列、上下文切换与 IO wait 态势
vmstat 1 5

# 一行流看系统核心内存账本 (AnonPages / Page Cache / Slab / Dirty)
grep -E 'MemTotal|MemAvailable|Buffers|Cached|Dirty|Writeback|AnonPages|Slab|SReclaimable|SUnreclaim' /proc/meminfo

# 查看全局资源压力 PSI 与网络软中断预算统计
head -n 5 /proc/pressure/*
ss -s
```

### 推荐补装工具链与 `bpftrace` 单行神技（需在宿主 WSL2 安装）
```bash
# Arch Linux 一键安装完整生产观测工具包
sudo pacman -S --needed strace lsof sysstat bpftrace tcpdump man-db man-pages
```

安装后即可体验 `bpftrace` 无侵入式全内核追踪的威力（无需改一行代码）：
```bash
# 1. 统计全局所有进程触发最多的系统调用排行 (比 strace 开销低两个数量级!)
sudo bpftrace -e 'tracepoint:raw_syscalls:sys_enter { @[comm] = count(); }'

# 2. 实时输出正在执行新程序的进程 (相当于全局零入侵捕获 execve)
sudo bpftrace -e 'tracepoint:syscalls:sys_enter_execve { printf("%s -> %s\n", comm, str(args->filename)); }'

# 3. 绘制块设备每次真实磁盘 I/O 请求耗时的微秒级直方图
sudo bpftrace -e 'tracepoint:block:block_rq_issue { @start[args->dev, args->sector] = nsecs; } tracepoint:block:block_rq_complete /@start[args->dev, args->sector]/ { @usecs = hist((nsecs - @start[args->dev, args->sector]) / 1000); delete(@start[args->dev, args->sector]); }'
```

*(WSL2 环境注记：在 WSL2 轻量级虚拟机下，`perf` 默认无法访问物理 CPU 硬件 PMU 计数器，需要分析 CPU 热点时请使用软件定时器事件 `perf record -e cpu-clock -F 99 -g -- ./app` 替代默认硬件 `cycles` 事件；内核 BTF 与 `bpftrace` 取决于具体 WSL2 内核编译选项 `CONFIG_DEBUG_INFO_BTF` 是否开启。)*

---

## 6. 常见误区与工程排障陷阱

1. **误区一：「直接在生产高 QPS 网关上挂 `strace -f -p <pid>` 查为什么请求变慢」**
   - **真相**：在几万 QPS 的服务上挂 `strace`，本身就是引发 P0 级雪崩的推手！因为 `ptrace` 每次系统调用强制停顿目标进程两次，极可能瞬间把微服务打到健康检查超时而被负载均衡踢出集群。线上追系统调用延迟分布请用基于 eBPF 的追踪工具（如 `bpftrace` / `perf trace`）。
2. **误区二：「看到 `iostat` 的 `%util` 达到 95%，就断定硬盘快坏了或彻底达到吞吐极限」**
   - **真相**：传统机械硬盘时代只有单队列，`%util 100%` 确实意味饱和。但现代 NVMe SSD 内部拥有高度并行的多通道闪存颗粒与数十上百深度的硬件队列：哪怕当前仅发起 1 个 4KB 随机读占用了 100% 的时间（`%util ≈ 100%`），硬盘内部其实还有大量并发槽位空着！判断现代 NVMe 是否真的成为瓶颈，要看 **IOPS/带宽是否触及硬件手册标称上限**，以及更核心的 **`r_await` / `w_await` 是否开始随着队列加深 (`aqu-sz`) 而非线性飙升**。
3. **误区三：「只看全局平均指标（比如 1 分钟平均 CPU 30%），忽略微突发（Microburst）」**
   - **真相**：1 分钟采样一次的 `sar` 或平均 CPU 监控会彻底抹平尖峰！如果在那 60 秒里有 3 秒钟出现了极端的 TCP 重传、CPU Throttling 或 `Direct Reclaim` 内存卡顿，用户的 P999 延迟早已超时爆炸，但你的监控大盘依然绿得像什么都没发生。这就是为什么现代排障必须借助 **高频率 `1s` 采样**、**PSI（精确到毫秒的阻塞累积占比）** 与 **eBPF 直方图**。

---

## 7. 配套动手实验

你可以直接运行我们用纯 Python 编写的无依赖进程深度透视器，也可以拿它观察系统里正在跑着的任意进程 PID，把前面十章学到的全部 `/proc` 内核窗口串联起来：

- 实验源码：[08_proc_inspector.py](../labs/08_proc_inspector.py)

```bash
cd ../labs
python3 08_proc_inspector.py
python3 08_proc_inspector.py 1 2>/dev/null || python3 08_proc_inspector.py $$
```

更推荐你回头用 `make test` 把 `labs/` 目录下的全部 8 个实验连贯跑一遍，并尝试用第 02 章的 `readelf`、第 05 章的 `ls -l /proc/$$/fd`、第 07 章的 `ss` 亲自检验每一次运行背后内核的真实反应。

---

## 8. 本章自测题

1. **为什么说如果允许普通用户随意加载任意 eBPF 字节码却没有 Verifier（验证器）把关，系统安全性将倒退回满屏蓝屏的年代？Verifier 具体防住了哪些致命威胁？**
   <details>
   <summary>参考解析</summary>
   因为 eBPF 代码被 JIT 翻译成原生机器码后直接在 **Ring 0 内核空间** 执行，共享内核的全部数据访问权限！没有 Verifier 就等于允许直接在内核写裸指针和死循环。eBPF Verifier 通过构造指令控制流有向无环图（DAG）执行静态符号执行与边界推导：① 严格禁止回边死循环（仅允许有限循环次数可推导的有界循环 `bpf_loop`），确保探针必然在极短时间内结束；② 检查所有指针解引用（必须先做 NULL 判空和 BPF Map/Packet 边界范围检查，不允许读写任意内核地址）；③ 禁止读取未初始化的栈内存防止信息泄露；④ 限制最大指令复杂度，从而在数学与静态分析层面保证绝对安全。
   </details>

2. **线上某台多核微服务机器发生告警：总 CPU 使用率仅 15%，但 `mpstat -P ALL 1` 发现 `CPU 0` 的 `%soft`（软中断）高达 98%，同时出现大量网络超时丢包。最可能的原因和解决方向是什么？**
   <details>
   <summary>参考解析</summary>
   这是典型的 **单核软中断瓶颈（网卡接收队列硬中断全部绑在了 CPU 0）**！因为同一个网卡队列对应的 `NET_RX_SOFTIRQ` 只在触发硬中断的同一个 CPU 核上运行，CPU 0 忙着解析所有网络协议包直接打满 100%，而其他核却闲得发慌。排查方向：① 查看 `/proc/interrupts` 确认网卡中断是否都落在 CPU 0；② 开启硬件 **RSS（多队列网卡）**，通过 `irqbalance` 或手工修改 `/proc/irq/<irq>/smp_affinity` 将不同网卡 RX 队列分散绑定到所有物理核心；③ 若是单队列老网卡或虚拟网卡，在内核开启 **RPS（Receive Packet Steering）** 把 `NET_RX_SOFTIRQ` 软件分发到其他核分摊。
   </details>

3. **假如你刚接手一台跑得很慢的生产主机，`vmstat 1` 输出如下：`r=2, b=14, swpd=2048000, si=1200, so=850, us=4, sy=6, id=20, wa=70`。请用不到 100 字给出你的第一眼诊断结论与优先处理路线。**
   <details>
   <summary>参考解析</summary>
   结论：**系统正经历严重的物理内存不足引发的 Swap 颠簸（Thrashing）与磁盘 I/O 阻塞雪崩**。证据：`b=14` 说明有大量任务卡在不可中断 `D` 状态等磁盘；`wa=70%` 证明 CPU 绝大多数时间被迫空等 I/O；而根本元凶正是 `si/so`（每秒上千页换入换出 Swap）造成巨额随机磁盘读盘拖垮整个存储子系统！优先行动：立即查出耗尽物理内存的大户（`ps --sort=-rss`）判断是否发生内存泄漏或超出物理内存配置，紧急止血（释放缓存/限流/扩容或降配工作进程数）消除 Swap 换页风暴。
   </details>

---

## 9. 章节导航

- 上一章：[09. Linux 权限安全模型与容器底层三驾马车（Namespaces / cgroups v2 / OverlayFS）](./09-security-namespaces-cgroups.md)
- [返回学习总览](../README.md)
- 前往实操：[实验手册与全部源代码](../labs/README.md)
