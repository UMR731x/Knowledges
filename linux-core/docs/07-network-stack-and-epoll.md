# 07. Linux 网络协议栈深度解析与高并发 Socket/`epoll` 编程

## 1. 本章定位与学习目标

无论是微服务、网关、数据库还是分布式存储，所有跨机性能与诡异超时问题最终几乎都收敛到同一条路径：**数据包是如何从网卡导线一步步走进你的用户态字节数组里，以及 `epoll` 凭什么支撑单机百万并发连接？**

学完本章，你应该能清晰掌握：
1. 网卡收发包的内核完整链路：DMA Ring Buffer → 硬中断 → `NET_RX_SOFTIRQ` / **NAPI** → **`sk_buff`** → Netfilter 钩子 → TCP/IP 协议栈 → Socket 接收队列；
2. 生产级 TCP 关键内核机制：**SYN Queue（半连接）与 Accept Queue（全连接）**、`TIME_WAIT` vs `CLOSE_WAIT` 根因、`SO_REUSEADDR` vs `SO_REUSEPORT`、Nagle + Delayed ACK 40ms 延迟陷阱；
3. 非阻塞 Socket 编程核心语义（`EAGAIN`/`EWOULDBLOCK`、`EINPROGRESS`）；
4. `select` / `poll` / **`epoll`** 底层数据结构与时间复杂度差异，**LT vs ET 触发模式**铁律、`EPOLLEXCLUSIVE` 与 Reactor 架构。

---

## 2. 核心心智模型与全景架构图

```text
  [ 收包全景链路 (RX Path): 网卡到用户态缓冲区 ]
  物理网卡 (NIC) --DMA--> Ring Buffer (rx_ring) --硬中断--> 驱动禁用该队列硬中断
                                                              | (防中断风暴!)
                                                              v
                                                      触发 NET_RX_SOFTIRQ
                                                              |
  (ksoftirqd/N 限额 budget=64) <--- NAPI poll 批量摘取包 <--- +
        |
        +---> [ XDP (极速钩子: 甚至在 sk_buff 分配前即可丢弃/转发) ]
        |
        v  分配/封装 struct sk_buff (协议头剥离只移动 data 指针，零拷贝!)
  L2 数据链路层 (Ethernet / Bridge / tc ingress)
        |
        v
  L3 网络层 (IPv4/IPv6): Netfilter PREROUTING -> 路由表裁决 ->
        +-- (目的非本机) --> FORWARD -> POSTROUTING -> 发送队列
        +-- (目的是本机) --> Netfilter INPUT -> L4 传输层 (TCP/UDP)
                                                  |
                                                  v
                                        查 Socket 哈希表匹配 fd
                                                  |
                                                  v
                                       挂入 sk->sk_receive_queue
                                                  |
                                                  v
                                  唤醒等待队列 (ep_poll_callback -> epoll 就绪链表!)
                                                  |
  ================================================|========================
  用户态 (Ring 3):  epoll_wait() 返回 ---> non-blocking read(fd, buf, n) 拷走数据

  [ TCP 服务端双队列握手全景 ]
  Client --SYN--> [ 1. SYN Queue (半连接队列) ] --SYN+ACK--> Client
                     (受 tcp_max_syn_backlog 约束)
  Client --ACK--> 内核完成握手，摘出移入 --> [ 2. Accept Queue (全连接队列) ]
                                               (上限 = min(listen backlog, somaxconn))
                                                        |
                                            用户态调用 accept() 取走产生新 conn_fd!
```

---

## 3. 底层机制深度剖析

### 3.1 高速收包基石：Ring Buffer、NAPI 与 `sk_buff`

- **为什么高吞吐网卡不会把 CPU 打死？（NAPI 机制）**
  - 当千兆/万兆网卡每秒涌入数百万数据包时，如果每个包触发一次硬中断，CPU 光切换中断现场就会 100% 瘫痪。
  - 现代 Linux 采用 **NAPI（New API，中断 + 轮询混合模式）**：网卡通过 DMA 把包写进内核环形内存 **Ring Buffer** 后发一次硬中断，驱动程序在上半部**立刻屏蔽该网卡队列的硬中断**，并把网卡设备挂上软中断 `NET_RX_SOFTIRQ` 轮询列表。随后软中断每轮按固定配额（默认 `net.core.netdev_budget` 约 300 个包，单次驱动 `poll` budget 64）一次性批量抽干多个数据包；只有彻底抽空后才重新开启硬中断。如果包实在多到一轮处理不完，就交由 `ksoftirqd/N` 线程在调度器控制下继续消化。
- **核心数据结构：`struct sk_buff`（简称 `skb`）**
  - 内核网络协议栈中横跨 L2→L3→L4 的万能数据包描述符。它有四个关键指针划分线性数据区：`head`、`data`、`tail`、`end`。
  - **协议栈零拷贝穿脱外衣的秘密**：收包向上递交脱掉 MAC 头、IP 头、TCP 头时，内核**根本不搬运后面几 KB 的业务载荷**，只是把 `skb->data` 指针往后挪 14 字节、20 字节、20 字节（`skb_pull`）！发包向下封装时，也只是事先在头部预留 headroom，把 `skb->data` 往前拨（`skb_push`）填入包头即可。

### 3.2 Netfilter 5 大钩子与发包路径（TX）

无论传统 `iptables` 还是现代 **`nftables`**，底层都挂载在内核 **Netfilter** 框架的 5 个标准挂载点（Hook）：
1. `NF_INET_PRE_ROUTING`：刚进 L3（做 DNAT 目的地址转换、包过滤）。
2. `NF_INET_LOCAL_IN`：路由判定发往本机（本机防火墙入站规则）。
3. `NF_INET_FORWARD`：路由判定转发给别人（容器网桥/路由器转发规则）。
4. `NF_INET_LOCAL_OUT`：本机进程发出的包刚生成。
5. `NF_INET_POST_ROUTING`：离开本机发往网卡前（做 SNAT/MASQUERADE 源地址伪装）。

在发包路径（TX Path）上，数据包经过路由与 Netfilter 后，进入流量控制层 **`tc` / `qdisc`（排队规则，如 `fq_codel`、`pfifo_fast`）** 整形限速，再通过 `NET_TX_SOFTIRQ` 放到网卡 TX Ring Buffer，由网卡 DMA 发出并触发发送完成中断回收 `skb`。

### 3.3 生产级 TCP 状态机与高频故障点剖析

#### 1. 三次握手与两个关键队列
- **SYN Queue（半连接队列）**：服务端收到 `SYN` 回复 `SYN+ACK` 后，尚未收到最终 `ACK`，在轻量哈希表保存半连接状态。若遭遇恶意 **SYN Flood** 塞满半连接队列，开启 `net.ipv4.tcp_syncookies = 1` 后，内核会巧妙将连接五元组和时间戳加密编码进 `ISN` 初始序列号中直接发回，**不在本地占内存建队列**，等收到合法 `ACK` 时再反算验证还原状态。
- **Accept Queue（全连接队列）**：三次握手已完成，等待应用调用 `accept()` 领走的连接队列。其最大长度严格等于：**`min(listen(fd, backlog) 传入值, /proc/sys/net/core/somaxconn)`**！（Linux 5.4+ 默认 `somaxconn` 已由历史坑爹的 `128` 提升至 **`4096`**，但旧版内核或代码里写了 `listen(fd, 128)` 依然会截断！）。
  - **队列溢出灾难**：当后端业务卡顿来不及 `accept()` 导致全连接队列满时，默认 `tcp_abort_on_overflow = 0`，内核会**直接丢弃客户端发来的最终 `ACK`**（客户端误以为自己已 `ESTABLISHED`，发数据却被服务端重传 `SYN+ACK` 或静默丢包导致诡异卡死！）。

#### 2. 四次挥手：`TIME_WAIT` vs `CLOSE_WAIT` 终极辨析
- **`CLOSE_WAIT`（被动关闭方问题 —— 几乎 100% 是代码 Bug！）**
  - 对端发来 `FIN` 关连接，本地内核协议栈自动回了一个 `ACK`，于是本地连接进入 `CLOSE_WAIT`，**等着你自己的应用程序感知到 `read() == 0` 后调用 `close(fd)`**。
  - 如果线上看见成千上万个 `CLOSE_WAIT` 堆积，**绝不是内核参数问题，一定是业务代码忘了在异常/超时分支 `close(socket_fd)` 导致文件描述符泄漏**！
- **`TIME_WAIT`（主动关闭方正常保底机制，持续 `2 * MSL = 60s`）**
  - 只有**主动调用 `close()` 发出第一个 `FIN` 的那一方**在收到对方 `FIN` 并发出最后一个 `ACK` 后，才会进入长达 **60 秒**（Linux 硬编码 MSL 为 30s）的 `TIME_WAIT`。
  - **存在的两大理由**：① 防止最后一个 `ACK` 丢包，重传保底让对端正常关闭；② 让本次连接在网络中残留的迷途数据包彻底过期消亡，避免被立刻复用的同四元组新连接错误接收。
  - **高并发短连接下的隐患**：作为客户端（或反向代理 Nginx 连后端上游）频繁主动关闭连接，可能把本地 `32768–60999` 临时源端口耗尽（报错 `EADDRNOTAVAIL`）。解决之道：**优先改用长连接池 / HTTP Keep-Alive**，其次可开启 `net.ipv4.tcp_tw_reuse = 1` 允许在安全时间戳条件下作为客户端复用 `TIME_WAIT` 端口（*注意：早已废弃危险的 `tcp_tw_recycle`，Linux 4.12 已彻底删除，NAT 环境下开它会造成大面积丢包！*）。

#### 3. 工程高频坑：`SO_REUSEADDR` / `SO_REUSEPORT` 与 40ms 延迟陷阱
- **`SO_REUSEADDR`**：服务端重启时，旧的活跃连接还处在 `TIME_WAIT` 占据着 `0.0.0.0:8080`。不设 `SO_REUSEADDR`，重启会立刻报错 `Address already in use (EADDRINUSE)`！因此服务端 `bind` 前**几乎总是必开**。
- **`SO_REUSEPORT`**（Linux 3.9+）：允许多个进程/线程各自独立 `socket()` + `bind()` **同一个 IP+端口** 并各自 `listen()`！内核在底层对四元组做哈希，直接把连接均匀分发到不同工作进程各自的 Accept 队列里，彻底消灭单 `listen_fd` 惊群与锁竞争（Nginx `reuseport` 指令核心）。
- **Nagle 算法 + Delayed ACK 导致 40ms 诡异延迟**：默认开启的 Nagle 算法要求「若还有未确认的小数据包在途，必须攒够 MSS 或等上一个 ACK 回来才发下一个小包」；而对端开启了延迟确认（Delayed ACK，默认最多等 **40ms** 希望捎带回传数据再发 ACK）。当应用一次业务请求分两次小 `write()`（如先写 HTTP Header 再写 Body），就会互相死等触发 **40ms–200ms 阶梯延迟**！低延迟 TCP 服务务必设置 **`TCP_NODELAY`**（禁用 Nagle）或用 **`writev()`/`TCP_CORK`** 合并写。

---

### 3.4 I/O 多路复用演进：`select` / `poll` vs `epoll` 与 Reactor 模式

| 维度 | `select` | `poll` | `epoll` (Linux 独有) |
| :--- | :--- | :--- | :--- |
| **底层数据结构** | 固定长度位图 `fd_set` | 用户传入结构体数组 `pollfd[]` | 内核实例 **`eventpoll`：红黑树 `rbr` + 双向就绪链表 `rdllist`** |
| **连接数上限** | 编译期受 `FD_SETSIZE` 限制（通常 **1024**） | 无硬上限（受限于内存与 `ulimit -n`） | 无硬上限 |
| **每次调用开销** | 每次重新把全量 `fd_set` 从用户态拷进内核，内核轮询所有 fd (`O(n)`) | 每次重新拷贝全量 `pollfd[]`，内核轮询所有 fd (`O(n)`) | `epoll_ctl` 注册一次挂入红黑树 (`O(log n)`)；`epoll_wait` **只需直接摘取 `rdllist` (`O(ready)`)**！ |
| **就绪唤醒原理** | 遍历全部监视的 fd | 遍历全部监视的 fd | 回调驱动：Socket 收到数据时触发 `ep_poll_callback`，自动把自己塞进 `rdllist` |

#### `epoll` 的两大触发模式：LT（水平触发）vs ET（边缘触发）
- **Level-Triggered (LT，默认)**：只要内核缓冲区**还有数据没读完**，每次调 `epoll_wait()` 都会不断提醒你读。容错率高，阻塞与非阻塞 fd 都能用。
- **Edge-Triggered (ET，`EPOLLET`)**：内核**只在状态发生变化的一瞬间**（如缓冲区从空变为非空、或者新包到来）通知你**一次**！如果这次没把数据读干净，即使缓冲区里还剩 500 字节，下次 `epoll_wait()` 也**绝不会再通知你**，连接直接饿死！
  - **使用 `EPOLLET` 的三条铁律**：
    1. **所有加入的 fd 必须设为 `O_NONBLOCK` 非阻塞模式**（否则循环读干时会在最后一次无数据处永久阻塞卡死整个事件循环线程！）。
    2. 收到读事件后**必须 `while` 循环不断 `read()`，直到返回 `-1` 且 `errno == EAGAIN` / `EWOULDBLOCK`**，或读到 `0`（对端关闭 EOF）才停止。
    3. 写事件同理：当 `write()` 返回部分写入或 `EAGAIN`（内核发送缓冲区满）时，才临时用 `epoll_ctl(EPOLL_CTL_MOD)` 关注 `EPOLLOUT`；写完立刻取消关注 `EPOLLOUT`（否则发送缓冲区只要空闲就会一直触发可写通知，CPU 100% 空转！）。
- **高级选项**：
  - `EPOLLONESHOT`：防止在多线程 Worker 共享一个 `epoll_fd` 时，同一个连接的数据还没读完，第二个数据包又把另一个线程唤醒去读同一个 `fd` 导致数据错乱。
  - `EPOLLEXCLUSIVE`（Linux 4.5+）：多进程共监听同一个已打开的 `listen_fd` 时避免「惊群效应」，连接到来时仅唤醒一个等待中的 `epoll` 实例。

---

## 4. 关键系统调用与系统编程实践

### 非阻塞设置与安全的非阻塞 `read` 排干循环

```c
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

int set_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags == -1) return -1;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

/* ET 模式下标准的排干读取模型 */
int drain_read_et(int fd) {
    char buf[4096];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n > 0) {
            /* 将 buf[0..n) 交给协议解析或业务逻辑 */
            continue;
        }
        if (n == 0) {
            /* 对端正常关闭写端 (EOF / FIN) */
            return 0;
        }
        /* n < 0 */
        if (errno == EINTR) continue; /* 被信号打断，重试 */
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            /* 本轮内核接收缓冲区已彻底读空，安全退出循环等待下次 epoll 通知 */
            return 1;
        }
        /* 真正发生了 ECONNRESET 等 I/O 错误 */
        return -1;
    }
}
```

> **非阻塞 `connect()` 注意事项**：对非阻塞 TCP Socket 调用 `connect()`，由于无法瞬间完成三次握手，几乎总是立即返回 `-1` 且 **`errno == EINPROGRESS`**。正确做法是将其加入 `epoll` 监听 `EPOLLOUT`，可写就绪后必须再调一次 `getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len)` 检查 `err == 0` 才算真正连通！

---

## 5. 本机可观测窗口与实战命令

```bash
# 1. 现代 Linux 必用 ss 替代老旧的 netstat（直接走 Netlink 内核接口极快，不卡大并发机器）
ss -tunap               # 查看所有 TCP/UDP 连接及所属进程
ss -lnt                 # 查看监听端口及 Recv-Q(当前全连接队列堆积数) / Send-Q(全连接队列上限!)
ss -tin                 # 查看每个 TCP 连接内部真实参数: cwnd, rtt, bytes_acked, retrans, pacing_rate

# 2. 按 TCP 状态汇总统计（一眼诊断 TIME_WAIT 或 CLOSE_WAIT 爆炸）
ss -tan | awk 'NR>1 {++s[$1]} END {for (k in s) print k, s[k]}'

# 3. 查看网卡接口错误、丢包与软中断统计
ip -s link show
cat /proc/net/softnet_stat  # 每行对应一个CPU核: 第1列收包数, 第2列因RingBuffer满丢包数, 第3列time_squeeze(预算耗尽)!

# 4. 查看全局 TCP 协议栈异常计数器（重点看 ListenOverflows / ListenDrops / TCPSynRetrans）
nstat -az TcpExtListenOverflows TcpExtListenDrops TcpRetransSegs TcpExtTCPTimeWaitOverflow 2>/dev/null || grep -A 1 'TcpExt:' /proc/net/netstat

# 5. 查看当前系统关键网络队列参数
sysctl net.core.somaxconn net.ipv4.tcp_max_syn_backlog net.ipv4.tcp_syncookies net.ipv4.ip_local_port_range
```

---

## 6. 常见误区与工程排障陷阱

1. **误区一：「我给 `listen(fd, 1024)` 传了 1024，就能扛住 1024 个待接受连接了」**
   - **真相**：内核取 **`min(backlog, net.core.somaxconn)`**。如果容器或旧主机上 `/proc/sys/net/core/somaxconn` 只有 `128`，你传 `1024` 也会被默默截断为 `128`。验证真上限的黄金指令：`ss -lnt` 看目标监听行上的 **`Send-Q`** 列！如果 `Recv-Q` 持续接近 `Send-Q`，说明应用 `accept()` 慢或全连接队列太小正在丢连接。
2. **误区二：「线上出现大量 `TIME_WAIT` 是连接泄漏，必须立刻调内核参数强杀它们」**
   - **真相**：`TIME_WAIT` 是**主动关闭方**在连接彻底走完正常四次挥手后保留的保护状态（60秒自动消失），而 **`CLOSE_WAIT`** 才是应用程序忘了 `close()` 的真正连接泄漏！盲目开启不安全复用参数在复杂 NAT 环境下反而引发新连接数据包串流。
3. **误区三：「在 `epoll` `EPOLLET` 模式下每次收到事件只读一次固定 4096 字节缓冲区就返回，省得写循环」**
   - **真相**：如果对方一次性发来了 10 KiB 数据，第一次读走 4 KiB 后还有 6 KiB 留在内核接收队列里，但因为状态一直保持可读没有发生「空→非空」的边沿跃迁，**`epoll_wait()` 再也不会唤醒你**，剩下 6 KiB 数据永远死在内核里直到对端超断！使用 `EPOLLET` 就必须死守「非阻塞 + 读到 `EAGAIN`」规则。

---

## 7. 配套动手实验

请编译并运行第 7 个实验——一个**完全离线可验证的高并发 `epoll` Edge-Triggered (`EPOLLET`) 非阻塞 Echo Reactor 服务器与多路客户端测试框架**：
- 使用 3 路 `AF_UNIX` 双向流连接同时高密度收发超过 1 KiB 的多分组负载，而服务器故意每次仅按 **64 字节小块读取**，强迫触发 `EPOLLET` 的循环排干到 `EAGAIN`、处理非阻塞写入及 `EPOLLRDHUP` 干净断开！

- 实验源码：[07_epoll_reactor.c](../labs/07_epoll_reactor.c)

```bash
cd ../labs
make bin/07_epoll_reactor
./bin/07_epoll_reactor
```

---

## 8. 本章自测题

1. **用 `ss -lnt` 查看监听在 `0.0.0.0:80` 的 Nginx 进程时，发现 `Recv-Q` 长期等于 `Send-Q`（例如 `128 / 128`），同时客户端偶发建连超时或 `Connection reset`，这代表什么队列出了问题？怎么从应用和内核两方面排查解决？**
   <details>
   <summary>参考解析</summary>
   代表 **Accept Queue（TCP 全连接队列）已满并发生溢出**！在监听态 Socket 上，`Send-Q` 显示全连接队列最大容量，`Recv-Q` 显示当前排队等待用户进程 `accept()` 取走的连接数。排查解决：① 应用层面检查是否因工作线程阻塞（如同步慢磁盘、慢锁）来不及调用 `accept()`；② 增大进程配置中的 `listen` backlog 并同步调大内核 `/proc/sys/net/core/somaxconn`；③ 若是瞬时流量洪峰且希望失败快响应，可通过 `nstat` 观察 `TcpExtListenOverflows` 是否递增。
   </details>

2. **简述 `epoll_wait` 为什么在高并发稀疏活跃场景（例如 10 万长连接，每轮仅 200 个活跃）下时间复杂度远胜于 `select` 和 `poll`？**
   <details>
   <summary>参考解析</summary>
   `select` 和 `poll` 每次调用都必须把全部 10 万个关注句柄从用户态拷贝进内核，再在内核里做全表线性扫描，复杂度均为 `O(N)`。而 `epoll` 把「注册监视（`epoll_ctl` 插入红黑树，仅一次）」和「等待返回（`epoll_wait`）」彻底拆分，并利用网卡驱动/协议栈回调 `ep_poll_callback` 在数据到达时主动把活跃 fd 挂入双端就绪链表 `rdllist`。因此 `epoll_wait` 每次只需检查 `rdllist` 并只拷贝那 200 个活跃 fd 返回用户态，时间复杂度为 **`O(活跃数)`**，与总连接数 10 万无关。
   </details>

3. **在 `epoll` 事件循环中，为什么一般只按需注册 `EPOLLOUT`，而不能像 `EPOLLIN` 那样一直常驻关注 `EPOLLOUT`？**
   <details>
   <summary>参考解析</summary>
   对于绝大多数健康的 Socket，只要对端没堵死，内核发送缓冲区绝大多数时间都是未满且可写的！如果在默认水平触发（LT）模式下一直监听 `EPOLLOUT`，`epoll_wait()` 会**毫秒不停地立刻返回可写事件**，即使你根本没有数据要发送，导致事件循环线程陷入 100% CPU 死循环空转。因此工程上正确模式是：直接尝试非阻塞 `write()`，只有当真正遇到缓冲区满返回 `EAGAIN`（部分写入）时才挂载 `EPOLLOUT`，等把待发队列写干净后立刻移除 `EPOLLOUT`。
   </details>

---

## 9. 章节导航

- 上一章：[06. 信号、进程间通信（IPC）、线程同步与 `futex` 机制](./06-ipc-signals-and-concurrency.md)
- [返回学习总览](../README.md)
- 下一章：[08. 系统启动全链路、`systemd` 架构、设备模型与伪文件系统](./08-boot-systemd-and-devices.md)
