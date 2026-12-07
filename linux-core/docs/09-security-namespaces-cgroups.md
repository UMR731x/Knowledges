# 09. Linux 权限安全模型与容器底层三驾马车（Namespaces / cgroups v2 / OverlayFS）

## 1. 本章定位与学习目标

很多开发者每天在用 Docker 和 Kubernetes，却容易误以为「容器是个迷你虚拟机」。**真相是：Linux 内核里根本不存在「容器」这个结构体！容器只是一个被戴上了重重脚镣和眼罩的普通 Linux 进程。** 本章把安全机制（UID/Capabilities/LSM/Seccomp）与容器三驾马车（Namespaces 隔离视图 + cgroups v2 资源配额 + OverlayFS 分层镜像）彻底打通。

学完本章，你应该能清晰回答：
1. 传统 DAC 权限与 SUID 的危险性；现代内核如何通过 **Capabilities** 拆分 root 的至高无上特权？
2. **LSM（SELinux / AppArmor）** 与 **Seccomp-BPF** 系统调用过滤分别在内核哪一层拦截越权攻击？
3. 容器是如何由 **8 大 Namespaces**、**cgroups v2（含 PSI 压力指标）** 和 **OverlayFS 联合文件系统** 拼装而成的？
4. 为什么 Rootless Container（非特权容器）能在普通用户下以容器内「`uid=0 (root)`」跑服务而不危及宿主机？

---

## 2. 核心心智模型与全景架构图

```text
  [ 容器的本质 = 受安全策略与三驾马车约束的普通宿主进程 ]

  宿主机视角: PID = 48120 (普通 task_struct), UID = 100000 (经 UserNS 映射)
  容器内视角: PID = 1 (PID NS), 主机名 web-01 (UTS NS), 独立网卡 eth0 (Net NS)
  +------------------------------------------------------------------------+
  |  进程发出的任何系统调用 (例如 open("/etc/shadow") 或 mount())            |
  +-----------------------------------+------------------------------------+
                                      |
  [ 防线 1: Seccomp-BPF ]             v  (eBPF 字节码拦截不允许的 syscall 号)
  +------------------------------------------------------------------------+
  |  [ 防线 2: DAC + Capabilities ]   |  (检查 EUID 或具体细分能力如 CAP_NET_RAW)|
  +-----------------------------------+------------------------------------+
                                      |
  [ 防线 3: LSM (SELinux / AppArmor) ]v  (强制访问控制 MAC: 检查主体/客体标签)
  +------------------------------------------------------------------------+
  |  [ 隔离视图: 8 大 Namespaces ]     |  (决定进程「能看见」哪些挂载/PID/网络) |
  +-----------------------------------+------------------------------------+
                                      |
  [ 资源牢笼: cgroups v2 ]             v  (限定 cpu.max / memory.max / pids.max)
  +------------------------------------------------------------------------+
  |  [ 分层根文件系统: OverlayFS ]    --> lowerdir(只读镜像层) + upperdir(可写层)|
  +------------------------------------------------------------------------+
```

---

## 3. 底层机制深度剖析

### 3.1 经典 DAC、SUID 与 Capabilities 权力拆解

- **经典自主访问控制（DAC）**：基于文件的 `UID/GID` + 9 位权限位 `rwxrwxrwx` + 特殊位：
  - **SUID (`4000`, `rws`)**：执行者临时把有效身份 **EUID（Effective UID）** 提升为文件属主（如 `/usr/bin/passwd` 或 `sudo` 临时获得 `EUID=0`）。**高危隐患**：只要一个设置了 SUID-root 的程序存在任意缓冲溢出或命令注入，攻击者瞬间拿到整机全权 `root`！
  - **SGID (`2000`)**：继承文件属组，或在目录上使新建文件自动继承父目录属组。
  - **Sticky Bit (`1000`, `rwt`)**：典型如 `/tmp`（权限 `1777`），所有人都能在里边创建文件，但**只能删除自己拥有的文件**。
- **Linux Capabilities（能力精细化拆分）**：
  - 为了彻底改变 `root`「要么拥有上帝全权，要么一无所有」的粗暴局面，内核将超级用户特权拆分成了 **40 多项细粒度能力**（定义在 `<linux/capability.h>`）：
    - `CAP_NET_BIND_SERVICE`：允许绑定 `< 1024` 特权端口（如 80/443），**不需要完整 root！**
    - `CAP_NET_RAW`：允许构造原始套接字（`ping` / 抓包 / ARP 欺骗；很多高安全容器会禁掉它防止内网欺骗）。
    - `CAP_SYS_PTRACE`：允许 `strace`/`gdb` 调试其他进程。
    - `CAP_SYS_ADMIN`：历史杂物箱能力（含 `mount`、操作命名空间、加载 BPF 等，权限极大，容器环境务必严控，相当于大半个 root）。
  - 每个进程维护 5 组位图集合：**`Effective`（当前正在生效用于内核检查）**、`Permitted`（可被激活的天花板）、`Inheritable`、`Bounding`（整个进程树绝不可跨越的边界上限）和 `Ambient`（使非 root 普通程序经 `execve` 后也能继承保留特定能力，例如让非 root 二进制直接拥有 `CAP_NET_BIND_SERVICE`）。

### 3.2 LSM 强制访问控制与 Seccomp-BPF

1. **LSM（Linux Security Modules）**：内核在所有敏感系统调用关键节点预埋了 Hook，由具体安全模块执行 **MAC（强制访问控制）**——**哪怕你是 `root` (UID=0)，违反规则一样直接 `EACCES` 拒绝！**
   - **SELinux（RHEL / Fedora 主力）**：基于安全上下文标签（`Type Enforcement`），极其精细严密（如限定 `httpd_t` 进程绝不能读取哪怕权限为 777 的 `user_home_t` 文件）。
   - **AppArmor（Ubuntu / Debian / SUSE 默认）**：基于文件路径做访问规则约束，配置直观易读。
2. **Seccomp-BPF（Secure Computing with BPF）**：
   - 大多数业务容器其实只会用到 Linux 300 多个系统调用中的五六十个，剩下像 `kexec_load`、`reboot`、`init_module`、`keyctl`、`ptrace`、某些冷门内核 Bug 高发 syscall 对容器毫无意义。
   - 进程通过 `prctl(PR_SET_SECCOMP)` 或 `seccomp()` 向内核注入一段不可逆只读的 **cBPF 过滤字节码**。每当该进程调用任意系统调用时，在真正进入内核核心函数前先走一遍字节码审查：合法放行，非法直接杀进程（`SECCOMP_RET_KILL_PROCESS`）或返回假错误码 `EPERM`（`SECCOMP_RET_ERRNO`）。Docker 默认就靠 Seccomp 禁用掉 40+ 高危系统调用（如 `unshare` / `mount` / `bpf` 等）。

### 3.3 容器底座第一支柱：8 大 Namespaces（资源视图隔离）

内核用 `task_struct->nsproxy` 指向一套命名空间指针，使得不同 Namespace 里的进程彼此以为对方不存在。现代 Linux 共有 **8 种 Namespace**：

| Namespace 类型 | `clone` 标志 | 隔离内容 | 工程直觉 |
| :--- | :--- | :--- | :--- |
| **Mount (`mnt`)** | `CLONE_NEWNS` | 文件系统挂载点视图（`/` 根切到镜像目录） | 容器内看不到宿主硬盘路径 |
| **PID (`pid`)** | `CLONE_NEWPID` | 进程号树形空间（容器内有独立的 `PID 1`） | 容器内 `ps` 看不到宿主进程；**但在宿主机依然对应真实大 PID！** |
| **Network (`net`)** | `CLONE_NEWNET` | 网卡、IP、路由表、`iptables`、监听端口、`lo` | 每个容器独立一套协议栈，靠 `veth pair` 跨网桥互通 |
| **IPC (`ipc`)** | `CLONE_NEWIPC` | System V IPC 与 POSIX 消息队列 | 防止跨容器偷看共享内存队列 |
| **UTS (`uts`)** | `CLONE_NEWUTS` | 主机名（`hostname`）与 NIS 域名 | 让容器拥有自己的 hostname |
| **User (`user`)** | `CLONE_NEWUSER` | UID/GID 映射与独立 Capabilities 空间 | **Rootless 容器基石**：容器内 UID 0 映射为宿主机非特权 UID 100000，逃逸出去也是普通无权用户！ |
| **Cgroup (`cgroup`)** | `CLONE_NEWCGROUP` | `/proc/self/cgroup` 所见的层级根路径 | 防止容器通过 procfs 窥探宿主机完整 cgroup 拓扑 |
| **Time (`time`)** | `CLONE_NEWTIME` | `CLOCK_MONOTONIC` 与 `CLOCK_BOOTTIME` 偏移 | 跨机热迁移恢复或容器时间隔离测试（Linux 5.6+） |

- **三大系统调用操纵 Namespace**：
  - `clone(...)`：创建全新子进程并立刻放进新 Namespace。
  - `unshare(...)`：让**当前进程**脱离原 Namespace，立刻搬进新创建的隔离环境（`unshare` 命令行工具就是调它）。
  - `setns(fd, nstype)`：打开目标进程 `/proc/<pid>/ns/net` 拿到 `fd`，把自己**钻进目标已存在的 Namespace 里**（`docker exec` 和 `nsenter` 就是把新 shell 进程 `setns` 钻进容器的 `mnt/pid/net/...` 命名空间里！）。

### 3.4 容器底座第二支柱：cgroups v2（资源配额与压测度量）

Namespaces 管「能看见什么」，**cgroups（Control Groups）管「能用多少资源」**。

#### 为什么现代发行版（Arch/Ubuntu/RHEL 9+/K8s 1.25+）全面淘汰 cgroups v1 拥抱 cgroups v2？
- **v1 的设计痛点**：每种控制器（`cpu`、`memory`、`blkio`）各自挂一棵独立树，同一个进程可能在 cpu 树和 memory 树处于完全不同的分组，导致严重失调——最著名的是 **Buffered I/O 脏页回写无法归因限速**：`memory` 记账在应用 cgroup，回写磁盘动作却由共享内核线程 `flush` 执行落在了 `blkio` 根组，导致 IO 限速对缓冲写几乎失效！
- **v2 的统一树哲学**：只有**一棵唯一的目录树**（通常挂载在 `/sys/fs/cgroup`），所有控制器统一开启并严格遵守「**内部节点不能直接放进程，进程只能挂载在叶子分组**（No Internal Processes）」规则，从而完美打通 `memory` 脏页记账与 `io` 限速联动！

#### 核心资源控制文件（`/sys/fs/cgroup/<group>/`）
- **CPU 限额**：
  - `cpu.max`：格式 `QUOTA PERIOD`（如 `50000 100000` 表示每 100ms 周期最多跑 50ms，即硬上限 **0.5 核**；触发上限称为 **CPU Throttling**，可在 `cpu.stat` 的 `nr_throttled` 看到！）。
  - `cpu.weight`：相对争抢权重（`1–10000`，默认 `100`），仅在系统满载竞争时生效。
- **内存防爆**：
  - `memory.max`：硬上限，一旦越界且回收不出来，**立刻触发容器内 cgroup-scoped OOM Killer** 杀内部进程。
  - `memory.high`：弹性限流阈值（温和节流与强力回收，比直接 OOM 优雅得多）。
  - `memory.swap.max`：控制容器 Swap 上限（`0` 表示完全禁用 Swap）。
- **防 Fork 炸弹与 IO 限制**：
  - `pids.max`：限制组内最大进程/线程数（比如设 `512`，防 `while(1) fork()` 拖垮整台宿主机）。
  - `io.max`：按设备主次号限制读/写吞吐字节与 IOPS 上限（含 Buffered Write 记账！）。
- **现代性能金矿：PSI（Pressure Stall Information）**
  - cgroups v2 在每个组和全局 `/proc/pressure/{cpu,memory,io}` 都提供 **`cpu.pressure`、`memory.pressure`、`io.pressure`**。它用百分比精确告诉你「**过去 10s/60s/300s 内，有多大比例的时间进程因为等不到 CPU/内存/IO 而被迫卡顿（`some` 至少一个任务被卡；`full` 所有任务全卡死）**」——比传统的 Load Average 和 `%util` 敏锐准确十倍！

### 3.5 容器底座第三支柱：OverlayFS 联合文件系统

容器镜像由十几层只读包叠起来，跑 100 个同镜像容器总不能把系统文件拷贝 100 份。**OverlayFS** 用极低开销实现「多只读层 + 单可写层」融合视图：
- **`lowerdir`（只读基础层）**：可以指定冒号分隔的多层，即 Docker 镜像的各层只读文件系统。
- **`upperdir`（容器唯一可写层）**：运行时所有增删改落在这里（容器销毁时只需丢弃该层）。
- **`workdir`**：OverlayFS 内部用于保证原子重命名操作的辅助工作目录（必须和 `upperdir` 在同一底层文件系统）。
- **`merged`**：最终呈现给容器的统一挂载根目录。
- **核心动作**：
  - **读操作**：先找 `upperdir`，没有再去 `lowerdir` 找并直接读取共享页（**多容器零拷贝共享宿主机同一份 Page Cache！**）。
  - **修改只读层已有文件（Copy-Up）**：第一次试图修改镜像里的 `/etc/nginx/nginx.conf` 时，内核驱动会**瞬间把整个文件从 `lowerdir` 完整拷贝一份到 `upperdir`**，再在 `upperdir` 上写入修改！*(陷阱：如果修改一个 5 GB 只读层大文件里的 1 个字节，首次写入会触发完整拷贝 5 GB 导致剧烈卡顿和磁盘翻倍！)*
  - **删除只读层文件（Whiteout）**：因为 `lowerdir` 不可改，删除会在 `upperdir` 创建一个名为同名的 **字符设备 `(0, 0)` 白障文件（Whiteout）**，用来遮蔽掉下层原文件。

### 3.6 串起全景：`runc` 拉起一个容器的 7 个真实步骤
1. 读取 OCI `config.json` 与已挂载好的 `OverlayFS` `merged` 根目录。
2. 调用 `clone()` 带上 `CLONE_NEWNS | CLONE_NEWPID | CLONE_NEWNET | ...` 创建孤立新子进程。
3. 宿主运行时将该子进程 PID 写入 `/sys/fs/cgroup/docker/<id>/cgroup.procs` 套上资源配额。
4. 配置 User NS UID 映射、往新 Net NS 里塞进一根 `veth` 虚拟网线并配好 IP。
5. 子进程在新的 Mount NS 中执行 **`pivot_root()`**（比老 `chroot` 更安全彻底！）把根 `/` 彻底切换为容器的 `merged` 目录并卸载旧宿主机挂载点。
6. 应用降权：**丢弃多余 Capabilities + 加载 AppArmor/SELinux 规则 + 注入 Seccomp-BPF 过滤规则 + 切换到非 root 用户**。
7. 执行 `execve()` 运行容器 `ENTRYPOINT`——自此，容器的 `PID 1` 在宿主机眼里如同一个被关在多维玻璃房里的普通进程开始运转。

---

## 4. 关键系统调用与系统编程实践

### 从零手写一个几十行的「迷你隔离环境」（`unshare` + `chroot` 视角）

在命令行下，Linux 自带的 `unshare` 工具直接暴露了内核 `unshare()` 与 `clone()` 能力（如在常规宿主机上，非 root 也可使用 `-U -r` 靠 User Namespace 映射成容器内假 root！）：

```bash
# 创建一个拥有独立 User/PID/UTS/Mount 命名空间的隔离 Shell（普通用户即可尝试，若受限容器禁用 userns 除外）
unshare --user --map-root-user --pid --fork --uts --mount-proc /bin/sh -c '
  hostname mini-container
  echo "Inside container: hostname=$(hostname), id=$(id), pid=$$"
  ps -ef
'
```

*(提示：如果你在沙箱或禁止非特权 User Namespace 的环境中测试上述命令遇阻，可以在自己的宿主机 Arch Linux 终端直接体验，观察容器内 `id` 为 `uid=0(root)` 且 `ps` 只能看到两三个进程，而宿主机开另一个终端用 `ps -ef` 依然能看到它真实的大 PID！)*

---

## 5. 本机可观测窗口与实战命令

```bash
# 1. 查看当前进程所在的各个 Namespace 唯一 inode 编号（同编者在同一空间！）
ls -l /proc/$$/ns/

# 2. 查看当前进程自身所持有的 Linux Capabilities（掩码解码需配合 capsh 或看十六进制位）
grep '^Cap' /proc/$$/status

# 3. 查看当前进程是否处于 Seccomp 过滤中 (0=禁用, 1=严格, 2=BPF过滤) 与 NoNewPrivs 状态
grep -E 'Seccomp|NoNewPrivs' /proc/$$/status

# 4. 查看当前系统 cgroup 挂载模式（cgroup2 代表纯统一 v2）以及当前进程归属节点
stat -fc %T /sys/fs/cgroup
cat /proc/$$/cgroup

# 5. 查看系统全局压力指标 PSI（最准确的资源吃紧风向标！）
cat /proc/pressure/cpu
cat /proc/pressure/memory
cat /proc/pressure/io
```

---

## 6. 常见误区与工程排障陷阱

1. **误区一：「我把 Java / Go 应用放进了 2核 4GB 限制的 Docker 容器，它们就能自动识别出配额并正确设线程数和堆大小」**
   - **真相**：老版本运行时直接读取 `/proc/cpuinfo`（看到的是**宿主机 64 核**！）和 `/proc/meminfo`（看到的是**宿主机 256 GB**！）。这会导致容器内自动开启 64 个 GC 线程疯狂抢占仅有的 2 核配额，引发严重的 **CPU Throttling** 抖动，或者 JVM 堆膨胀直接被 cgroup OOM 杀掉！因为 **`/proc` 默认并不由 cgroup 虚拟化**（容器运行时必须主动去读 `/sys/fs/cgroup/cpu.max` 和 `memory.max`——现代 Go 1.19+ / Java 11+ 已逐步原生感知 cgroup，或配合 `GOMAXPROCS` 显式限制）。
2. **误区二：「容器里跑着 `UID 0 (root)`，那在宿主机上岂不是也很危险，或者一定拥有完整硬件操作权？」**
   - **真相**：决定权力的是**内核态真实视角 + Capabilities + Seccomp + LSM**。哪怕容器里 `id` 显示 `uid=0`，只要容器启用了 **User Namespace 映射**（宿主机实际上是个普通 UID 100000）、同时 Docker/K8s 默认剥离了 `CAP_SYS_ADMIN` 等危险能力并加了 Seccomp 拦截内核漏洞调用，就算程序代码被黑客拿了 shell 也寸步难行（*前提是千万别手贱加 `--privileged` 全特权参数！*）。
3. **误区三：「容器里随便修改一下镜像自带的大数据文件再继续跑，应该和改宿主机文件一样快」**
   - **真相**：触发了 OverlayFS 的 **Copy-Up** 惩罚！首次打开并只写 1 字节改只读下层里的 2 GiB 数据库文件，会引发内核同步从下层把整整 2 GiB 复制进 `upperdir`，不仅突发 IO 打满、容器瞬间多吃 2 GiB 磁盘，甚至直接堵死业务请求。因此**写频繁的大数据文件必须挂载独立的 Volume（Bind Mount）绕过 OverlayFS！**

---

## 7. 配套动手实验

本章不设独立 C 程序，推荐利用第 08 章的 Python 检查器与系统自带工具，在你的终端对不同隔离层级做实操对比观察：

1. 使用 [08_proc_inspector.py](../labs/08_proc_inspector.py) 查看普通进程状态与文件句柄。
2. 执行 `ls -l /proc/$$/ns/` 记录当前 Shell 的 8 个 Namespace ID，再执行 `unshare` 进入新隔离空间对比变化；查看 `/sys/fs/cgroup/` 下 `cpu.max`、`memory.max` 与 `cpu.pressure` 的实时格式。

---

## 8. 本章自测题

1. **为什么说 `chroot /myroot /bin/sh` 不是安全的容器沙箱，而容器运行时改用 `pivot_root` 并结合 Mount Namespace？**
   <details>
   <summary>参考解析</summary>
   `chroot` 仅仅修改了当前进程的根目录表象，既不隔离 PID/网络/IPC/Mount 命名空间，而且只要进程内拥有 `CAP_SYS_CHROOT` 或保留了指向外部目录的打开文件描述符，通过 `chdir("..")` 配合再次 `chroot` 很容易跳出根目录越狱。而 `pivot_root` 会配合新建的 Mount Namespace 真正将原宿主机根目录挂载到临时目录后彻底 `umount2(..., MNT_DETACH)` 卸载脱离，新视图内完全不存在通往宿主机旧根路径的挂载点。
   </details>

2. **假设容器的 `cpu.max` 设为 `100000 100000`（即 1.0 核），容器内只有一个多线程 Java/Go 服务，某分钟监控显示该容器平均 CPU 使用率只有 `40%`，但接口 P99 延迟却突然飙升。去 `/sys/fs/cgroup/` 下查什么文件最可能抓住凶手？**
   <details>
   <summary>参考解析</summary>
   去查该容器 cgroup 目录下的 **`cpu.stat`** 中的 **`nr_throttled` 和 `throttled_usec`（以及 `cpu.pressure`）**！原因极可能是：程序在每个 100ms 周期里的前 **10ms 内同时并发唤醒了 10 个线程**（瞬间吃满 10线程 × 10ms = 100ms 配额！），于是剩下的 **90ms 整整被内核调度器强制冻结挂起**，拉高了平均延迟，但从分钟级平均利用率看却只有 40%——这是典型微服务中多线程并发突发触发 **CFS Bandwidth CPU Throttling** 的经典隐蔽故障（可适当调大 `cpu.max`、调小应用并发线程池或避免不必要突发线程）。
   </details>

3. **简述为什么 cgroups v1 在高写入吞吐环境下经常出现「容器明明被限制了磁盘 IO 速率，写普通文件却完全限不住」的现象，而 cgroups v2 解决了它？**
   <details>
   <summary>参考解析</summary>
   因为在默认的 Buffered I/O 下，用户进程 `write()` 只是把数据写进内存 Page Cache 变成脏页就立刻返回了，**并没有立刻发生磁盘 I/O**；过几秒由内核统一的后台回写线程（`bdi-flush`/`kworker`）把脏页刷盘。在 cgroups v1 中，`memory` 控制器和 `blkio` 控制器互相独立，后台回写线程属于根 cgroup，完全不知道这批脏页是谁写入的，于是脱离了容器 `blkio` 限速规则。而 cgroups v2 采用统一层级树，在脏页诞生时就在页元数据打上了所属 cgroup 印记（Writeback Accounting），从而使内存配额与后台异步刷盘 IO 配额精准协同限速。
   </details>

---

## 9. 章节导航

- 上一章：[08. 系统启动全链路、`systemd` 架构、设备模型与伪文件系统](./08-boot-systemd-and-devices.md)
- [返回学习总览](../README.md)
- 下一章：[10. Linux 可观测性体系、eBPF 原理与生产性能排障实战](./10-observability-and-debugging.md)
