# 08. 系统启动全链路、`systemd` 架构、设备模型与伪文件系统

## 1. 本章定位与学习目标

理解一台服务器「按下电源键后，第一行 Linux 代码怎么跑起来、为什么需要 `initramfs`、为什么现代 Linux 都围绕 `systemd` 运转、内核又怎样把物理硬盘和虚拟接口变成 `/dev/sda` 和 `/sys` 里的文件目录」——这是打通「内核原理」与「真实系统管理」的最后一公里。

学完本章，你应该能清晰回答：
1. 从 BIOS/UEFI 到 Bootloader、内核解压、`initramfs` 再到 `switch_root` 启动 `/sbin/init` 的完整交接棒流程；
2. **`systemd`** 到底解决了传统 SysVinit 的什么痛点？它如何通过 cgroups 精准跟踪服务进程、通过 Socket 激活解耦依赖？
3. Linux 统一设备模型（`kobject`/`sysfs`）、字符设备 vs 块设备 vs 网络设备、`devtmpfs` + `udev` 规则如何自动化创建设备节点；
4. `/proc`、`/sys`、`/dev`、`/run` 等核心伪文件系统各自暴露了什么内核真相。

---

## 2. 核心心智模型与全景架构图

```text
  [ 从通电到用户登录的启动接力链路 ]
  +------------------+     +-------------------------+     +----------------------+
  | 1. 固件上电自检   | --> | 2. Bootloader           | --> | 3. Linux Kernel 启动 |
  | UEFI (读 ESP分区) |     | GRUB2 / systemd-boot    |     | 解压 vmlinuz,        |
  | (或 BIOS MBR)    |     | 加载内核与 initramfs    |     | start_kernel()       |
  +------------------+     +-------------------------+     | - PID 0 (swapper)    |
                                                           | - PID 1 (kernel_init)|
                                                           | - PID 2 (kthreadd)   |
                                                           +-----------+----------+
                                                                       |
  +------------------+     +-------------------------+                 |
  | 5. PID 1 用户态   | <-- | 4. 临时根内存文件系统    | <---------------+
  | execve(/sbin/init|     | initramfs (cpio 解包)   |
  | -> systemd)      |     | 加载 NVMe/RAID/LUKS 驱动|
  | 并行拉起 Unit树   |     | 挂载真正根分区 ->       |
  | 挂载 cgroups v2  |     | switch_root 切换根目录!  |
  +------------------+     +-------------------------+
```

---

## 3. 底层机制深度剖析

### 3.1 启动全链路拆解：为什么需要 `initramfs`？

1. **固件阶段（BIOS vs UEFI）**：
   - 传统 BIOS 从磁盘前 512 字节 MBR 读出引导代码，受限于实模式与 2TB 分区上限。
   - 现代 **UEFI** 拥有原生 FAT32 文件系统驱动，直接从 **EFI 系统分区（ESP, `/boot/efi`）** 读取 `.efi` 可执行引导程序（如 `grubx64.efi` 或 `systemd-bootx64.efi`），并可配合 **Secure Boot** 验证签名防篡改。
2. **引导加载器（Bootloader）**：
   - 将压缩内核镜像（`vmlinuz-linux`）与初始内存磁盘映像（`initramfs-linux.img`）同时装进物理内存，把内核启动参数（`root=/dev/nvme0n1p2 rw quiet`，即 `/proc/cmdline`）传给内核入口。
3. **内核初始化三剑客（PID 0 / 1 / 2）**：
   - 内核解压自举后执行 `start_kernel()`：初始化中断表、页表、调度器、SLUB 分配器、挂载 VFS 根骨架。
   - **PID 0（`idle` / `swapper`）**：最原始的内核任务，演化为每个 CPU 核自己的空闲进程，在无事可做时执行 `HLT`/`MWAIT` 省电。
   - **PID 1（`kernel_init`）**：负责探测硬件、初始化子系统，最终通过 `execve()` **变身为永不退出的用户态祖先进程 `/sbin/init`**（若 PID 1 意外崩溃退出，内核立刻 Panic！）。
   - **PID 2（`kthreadd`）**：**所有纯粹内核态线程的父进程**（在 `ps` 里看到的带方括号进程如 `[kworker/0:1]`、`[ksoftirqd/0]`、`[kswapd0]`、`[jbd2/sda1-8]` 全部是 PID 2 的子孙，没有自己的用户态 `mm_struct`）。
4. **为什么非要多一步 `initramfs`（Initial RAM Filesystem）？**
   - 这是一个经典的「先有鸡还是先有蛋」悖论：真正的根目录 `/` 躺在 NVMe SSD、LVM 逻辑卷、RAID 阵列或 LUKS 加密分区里，或者在远程 NFS 上——**Linux 内核为了保持镜像精简通用，这些复杂的存储驱动模块（`.ko`）和解密/组卷工具全放在真正的硬盘 `/` 上**！
   - 于是 Bootloader 顺带加载了一个包含精简用户态工具与关键存储驱动的压缩归档 **`initramfs`** 到内存中当作「临时微型根文件系统」。内核启动后先从 `initramfs` 跑脚本加载驱动、输入磁盘解密口令、组装好真正的磁盘根分区挂载到 `/newroot`，随后执行 **`switch_root`** 清空释放临时内存根，正式执行真根分区里的 `/sbin/init`（`systemd`）。

### 3.2 `systemd` 核心架构与统治现代 Linux 的原因

过去几十年 SysVinit 用串行 Shell 脚本（`/etc/rc.d/`）逐个启动服务，存在三大顽疾：**① 串行极慢；② 服务通过写 PID 文件和 `double-fork` 自我后台化，一旦孙子进程偷偷派生或崩溃，init 根本抓不住它到底死了没有；③ 环境变量污染混乱。**

`systemd` 从工程设计上彻底重构了 Linux 服务管理：
1. **cgroups 原生进程托管**：`systemd` 挂载并接管整个 **cgroups v2 层级树**，为每一个服务创建一个专属的 `.service` cgroup 组！无论这个服务内部派生了多少个子进程、如何 `double-fork` 或逃逸，全部进程依然死死打着该服务 cgroup 的烙印。执行 `systemctl stop nginx` 时能**100% 干净彻底地杀光所有衍生残留进程**。
2. **依赖图并行启动 + Socket Activation（套接字激活）**：
   - 假设服务 B 依赖服务 A 提供的本地监听接口。过去必须等 A 完全初始化好才敢起 B；`systemd` 可以**预先由 PID 1 替 A 把监听端口或 Unix Socket 创建并 `listen()` 起来**，同时直接把 A 和 B 并行拉起！B 往 Socket 发的请求先安静地排在内核队列里，等 A 真正启动好后从 `systemd` 接过那个监听 FD 无缝消费即可！
3. **丰富而正交的 Unit 单元类型**：
   - `.service`：守护进程服务（常用 `Type=simple` / `exec` / `notify` 配合 `sd_notify` 就绪通知 / `forking`）。
   - `.socket`：配合实现 Socket 按需懒启动（如 SSH 或打印机服务，平时甚至不常驻内存）。
   - `.target`：逻辑同步里程碑（类似过去的运行级别：`multi-user.target` 多用户命令行，`graphical.target` 图形界面）。
   - `.timer`：替代老旧 `cron` 的定时器（支持单调时间、随机打散抖动 `RandomizedDelaySec`、失火补跑 `Persistent=true`、天然继承服务 cgroup 限制与日志收归 `journald`）。
   - `.slice` & `.scope`：用于组织资源配额层级（如 `system.slice`、`user.slice`、`machine.slice`）。
4. **`journald` 结构化二进制日志**：统一收集内核 `dmesg`、早期启动输出、所有服务的 `stdout`/`stderr` 以及 syslog，附带 `_PID`、`_SYSTEMD_UNIT`、`_UID` 等可信内核元数据，不可被普通日志注入伪造，支持按时间窗口、服务名、优先级精准检索与容量轮转自动清理。

### 3.3 Linux 统一设备模型、三类设备与 `udev`

在早期的 Linux 中，驱动和总线杂乱无章。Linux 2.6 引入了基于面向对象思想的统一设备模型：
- **`kobject` & `kset`**：内核对象的最小引用计数基类，每一个 `kobject` 直接映射为 **`/sys`（`sysfs`）下的一个目录**，它的属性直接暴露为该目录下的纯文本文件（可读可写）。
- **Bus / Device / Driver 三角绑定**：总线（PCIe、USB、I2C、Platform）一边挂着硬件发现的 Device，一边挂着加载进来的 Driver；一旦硬件 ID 匹配成功（`probe()`），就完成绑定驱动运行。
- **Linux 三大基本设备分类**：
  1. **字符设备（Character Device, `ls -l /dev` 权限首位 `c`）**：按字节流顺序访问，通常不支持随机寻址（如 `/dev/tty`、`/dev/null`、`/dev/urandom`、串口）。
  2. **块设备（Block Device, 权限首位 `b`）**：按固定大小数据块（512B/4KiB）随机访问，**经过内核 Page Cache 与 `blk-mq` 块层缓存调度**（如 `/dev/nvme0n1`、`/dev/sda`）。
  3. **网络设备（Network Interface）**：**不出现在 `/dev` 目录中！** 因为网络基于报文收发（`sk_buff`）而非文件流读写语义，它们存在于独立命名空间接口列表，通过 Socket API 与 Netlink（`ip link`）管理。
- **主次设备号（Major / Minor）与 `devtmpfs` + `udev`**：
  - 内核靠 `(Major, Minor)` 这对整数真正识别设备驱动（例如 `/dev/null` 永远是 `1, 3`）。
  - 驱动加载时内核自动在 **`devtmpfs`**（`/dev`）创建基础设备文件，随后向用户态发送 **uevent** 通知 **`systemd-udevd`** 守护进程。`udev` 根据 `/usr/lib/udev/rules.d/` 与 `/etc/udev/rules.d/` 规则，修改设备权限属主（比如让普通用户组能操作 USB 调试器），并生成基于 UUID/硬件序列号的持久化符号链接（`/dev/disk/by-uuid/...` 防止多块盘插拔顺序变动导致 `/dev/sda`/`/dev/sdb` 盘符漂移！）。

### 3.4 伪文件系统全景巡礼

| 挂载点 | 文件系统类型 | 本质与核心职责 |
| :--- | :--- | :--- |
| **`/proc`** | `procfs` | 内核进程信息与系统全局运行时视图（全在内存中动态生成！`0` 字节文件实测有内容）。数字目录 `/proc/<pid>` 对应进程；`/proc/sys/` 可通过 `sysctl` 在线修改内核参数 |
| **`/sys`** | `sysfs` | 严格反映内核设备模型 `kobject` 树状结构（硬件总线、块设备队列调度器、电源管理、内核模块参数、CPU 拓扑 `/sys/devices/system/cpu`） |
| **`/dev`** | `devtmpfs` | 设备节点入口，包含物理硬件（`sda`、`nvme0n1`）与虚拟设备（`null`、`zero`、`urandom`、`shm`、`pts` 伪终端） |
| **`/run`** | `tmpfs` | 仅存在于内存的高速临时运行时状态目录（PID 文件、systemd/Docker/dbus 通信 Socket），重启自动清空 |
| **`/sys/kernel/tracing`** | `tracefs` | 现代 `ftrace`、kprobe、uprobe 与内核动态追踪事件的控制接口（曾经挂在 `debugfs` 下） |

---

## 4. 关键系统调用与系统编程实践

### 编写一个生产级可靠的 `systemd` 服务单元 (`/etc/systemd/system/my-app.service`)

一个合格的系统工程师写出的 `.service` 文件绝不只包含 `ExecStart`，而应考虑启动顺序、崩溃自愈、优雅退出与最小权限加固：

```ini
[Unit]
Description=My High-Performance Backend Service
Documentation=https://example.org/docs
After=network-online.target
Wants=network-online.target

[Service]
Type=simple
User=appuser
Group=appuser
WorkingDirectory=/opt/my-app
ExecStart=/opt/my-app/bin/server --port 8080
ExecReload=/bin/kill -HUP $MAINPID

# 崩溃自愈与防死循环震荡保护
Restart=on-failure
RestartSec=3s
TimeoutStopSec=15s

# 通过 systemd 直接实施资源与安全加固 (底层即 cgroups v2 + namespaces/seccomp)
LimitNOFILE=1048576
MemoryHigh=1G
MemoryMax=1500M
NoNewPrivileges=yes
ProtectSystem=strict
ProtectHome=yes
PrivateTmp=yes

[Install]
WantedBy=multi-user.target
```

> **提示**：注意 `After=network-online.target` 与 `Wants=network-online.target` 的区别——`network.target` 只表示网络控制面初始化完成（可能还没拿到 DHCP IP），真正需要 IP 就绪才绑特定地址的服务应当使用 `network-online.target`（或配合内核 `net.ipv4.ip_nonlocal_bind = 1`）。

### `systemd` 服务 `Type=` 核心语义与选择指南

| `Type=` | `systemd` 何时认定服务「已启动就绪」？ | 适用场景与工程建议 |
| :--- | :--- | :--- |
| **`simple`** (默认) | 只要 `ExecStart` 主进程刚被 `execve()` 派生出来，立刻认为服务就绪 | 绝大多数前台阻塞型服务（Go/Rust/Python Web Server）；**注意不会等待端口监听完毕** |
| **`exec`** | 等内核确实成功完成新二进制 `execve()` 替换且无权限/文件错误后认定就绪 | 比 `simple` 更严谨：如果二进制路径写错或缺动态库，能第一时间报错失败 |
| **`notify`** | 业务初始化好（如绑定监听端口完毕）后，主动通过 `NOTIFY_SOCKET` 发送 `sd_notify(0, "READY=1")` | **生产关键服务最推荐**：依赖它的下游服务可以精准等到端口真就绪才启动 |
| **`forking`** | 主进程 `fork()` 守护子进程后自身退出时，才认为服务就绪（常需配 `PIDFile=`） | 传统老牌软件（如未改配置的 Nginx/PostgreSQL daemon 模式），新项目尽量不用 |
| **`oneshot`** | 直到命令退出才算就绪（常配 `RemainAfterExit=yes`） | 开机初始化脚本、数据库迁移、挂载配置 |

### 常见 `udev` 规则结构示例 (`/etc/udev/rules.d/99-custom-usb.rules`)

```udev
# 匹配指定厂商/设备 ID 的 USB 串口设备，授予 plugdev 组读写权限并生成固定软链接 /dev/ttyMyBoard
SUBSYSTEM=="tty", ATTRS{idVendor}=="1a86", ATTRS{idProduct}=="7523", MODE="0660", GROUP="plugdev", SYMLINK+="ttyMyBoard"
```

注意区分 **`==`**（条件匹配）与 **`=` / `+=`**（赋值操作）。修改规则后无需重启，直接执行 `sudo udevadm control --reload-rules && sudo udevadm trigger` 即可生效。

---

## 5. 本机可观测窗口与实战命令

```bash
# 1. 查看内核启动参数与启动早期内核环形缓冲区日志
cat /proc/cmdline
dmesg -T | head -n 30   # 注: 部分受限容器环境可能禁止普通用户读 dmesg，需 sudo 或 journalctl -k

# 2. 查看全系统的进程树：直观区分 PID 1 (用户态一切之源) 和 PID 2 [kthreadd] (内核线程之母)
ps -ef --forest | head -n 35

# 3. systemd 常用必杀技命令（若当前环境已启 systemd）
systemctl status                          # 整个系统以 cgroup 树形式呈现的全貌
systemd-analyze                           # 精确统计内核启动耗时 vs initramfs vs 用户态耗时
systemd-analyze blame | head -n 15        # 抓出拖慢开机速度的罪魁祸首服务
journalctl -u sshd -S "1 hour ago" -p err # 按服务、时间、错误等级精准排查日志

# 4. 探索 /dev 主次设备号与 /sys 设备拓扑
ls -l /dev/null /dev/zero /dev/urandom /dev/pts/ 2>/dev/null | head -n 15
ls -la /sys/class/net/                    # 查看所有网络接口在 sysfs 中的映射

# 5. 查看当前加载的内核模块及其相互依赖
lsmod | head -n 20
```

---

## 6. 常见误区与工程排障陷阱

1. **误区一：「直接在 `/etc/fstab` 里写 `/dev/sdb1 /data ext4 defaults 0 0` 就万无一失」**
   - **真相**：内核探测 SCSI/NVMe 设备是异步并行的！下次重启换个插槽或升级内核时，原本的第二块盘可能抢先被识别成 `/dev/sda`，导致系统把错的盘挂载错位置甚至启动卡死在救援模式。生产环境 `/etc/fstab` **必须使用磁盘分区的持久化 `UUID=` 或 `PARTUUID=`**（通过 `blkid` 查看）。
2. **误区二：「`kill -9` 了服务里的主进程，或者重启服务，怎么还有残留僵尸/孤儿进程在后台跑？」**
   - **真相**：如果用老式手动脚本启动服务，进程通过 `setsid` 或二次 `fork` 脱离了父进程链条，手动 `kill` 主 PID 根本管不到游离出去的子孙。而将服务纳入 `systemd`（或基于 cgroup v2 的托管下），`systemctl stop` 会遍历该服务所属 cgroup 下的全部 `cgroup.procs`，一网打尽无遗漏。
3. **误区三：「`/proc` 目录占了好几 GB 磁盘空间，得清理一下！」**
   - **真相**：新手经典错觉！`/proc/kcore` 看起来往往显示等于物理内存甚至虚拟地址总容量（上百 TB），实际上 `/proc` 和 `/sys` 全都是**零磁盘占用**的内核内存动态投影视图，用 `du` 或扫描工具扫 `/proc` 不仅白费力气，读取某些调试节点还可能阻塞。备份和查磁盘体积务必加上 `--one-file-system`（`du -xh`）跳过伪文件系统挂载点。

---

## 7. 配套动手实验

请运行我们专为深入洞察 `/proc/<pid>` 伪文件系统编写的 Python 检查器，直接观察任意进程（或它自身）如何从 `/proc/<pid>/status`、`/proc/<pid>/stat`、`/proc/<pid>/smaps_rollup`、`/proc/<pid>/maps` 和 `/proc/<pid>/fd/` 中拼装出完整内核状态画卷：

- 实验源码：[08_proc_inspector.py](../labs/08_proc_inspector.py)

```bash
cd ../labs
python3 08_proc_inspector.py        # 检查自己
python3 08_proc_inspector.py $$     # 检查当前正在运行这个命令的 Shell 进程！
```

---

## 8. 本章自测题

1. **既然内核镜像 `vmlinuz` 本身就包含基础设备支持，为什么几乎所有现代 Linux 发行版重启时都还要先加载一个几十 MB 的 `initramfs`？**
   <details>
   <summary>参考解析</summary>
   通用发行版（Arch/Ubuntu/RHEL）的根目录 `/` 可能位于多种需要特定内核模块驱动或用户态初始化程序才能挂载的存储上——例如 LUKS 全盘加密（需要弹出交互输入密码）、LVM/RAID 软阵列（需要用户态 `lvm`/`mdadm` 组卷）、Btrfs 子卷或特定 NVMe/HBA 阵列卡驱动（为了保持 `vmlinuz` 体积精简而编译成 `.ko` 模块存放在真根 `/lib/modules` 下）。没有 `initramfs` 提供早期迷你用户态环境和关键模块，内核根本打不开真正的 `/` 分区，也就拿不到里面的驱动，陷入死循环。
   </details>

2. **`systemd` 中的 `Socket Activation`（套接字激活）是如何让两个存在依赖关系的服务（如日志采集器与业务应用）同时并行启动且不丢包的？**
   <details>
   <summary>参考解析</summary>
   `systemd` 作为 PID 1 先行读取 `.socket` 单元，提前在用户态替服务端进程创建好监听的 TCP 端口或 Unix Domain Socket（调用 `socket()` + `bind()` + `listen()`）并放入事件监听。这样依赖它的客户端服务立刻就能正常发起 `connect()` 并发送初期请求，请求数据安全缓存在内核的 Accept 队列/接收缓冲区里不会报错；当第一个数据包到来（或配置立即启动）时，`systemd` 启动服务端进程并将那张早已创建好的监听 `fd` 原封不动遗传继承过去（配合 `LISTEN_FDS` 环境变量通知），服务端零缝隙接管连接继续处理。
   </details>

3. **为什么 `ls -l /proc/<pid>/exe` 看起来像普通软链接，指向的二进制如果在运行中被 `rm` 或升级覆盖了，有时甚至看到后面跟着 `(deleted)`，但这个老进程却依然能稳定运行？**
   <details>
   <summary>参考解析</summary>
   这与第 05 章的 VFS 引用计数机制相通：进程启动映射可执行文件后，内核中该 ELF 文件对应的 `inode` 与 Page Cache 依然被进程 VMA 映射引用着（`i_count > 0`）。升级覆盖软件包时，包管理器（如 `pacman`/`apt`）会用新版本写入临时文件后 `rename()` 原子替换路径——原路径 `dentry` 指向了新 `inode`，而旧进程依然牢牢抓着旧 `inode` 的内存映射页不松手，于是内核 `/proc/<pid>/exe` 如实反馈原路径已失效 `(deleted)`，旧进程仍完整跑在旧代码页上直到你主动重启服务才会切换成新版！
   </details>

---

## 9. 章节导航

- 上一章：[07. Linux 网络协议栈深度解析与高并发 Socket/`epoll` 编程](./07-network-stack-and-epoll.md)
- [返回学习总览](../README.md)
- 下一章：[09. Linux 权限安全模型与容器底层三驾马车（Namespaces / cgroups v2 / OverlayFS）](./09-security-namespaces-cgroups.md)
