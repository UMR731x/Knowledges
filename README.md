# Knowledges — 计算机系统与底层原理知识库

本仓库用于沉淀系统级、体系化的计算机底层工程知识与配套动手实验（文档 + 可编译运行的 C/Python 探究代码）。

## 当前已收录专题

- **[Linux 系统核心全景与底层机制](./linux-core/README.md)**
  - 从硬件特权级、系统调用与 ELF 装载出发，贯通进程调度、虚拟内存、VFS 与存储 I/O、IPC 与并发原语、网络协议栈与 `epoll`、系统启动与 `systemd`、安全与容器底座（Namespaces / cgroups v2 / OverlayFS），最终落脚于 eBPF 与生产级可观测性排障。
  - 包含 **10 篇深度体系化教材** + **8 个可直接在本机编译验证的底层实验**。

## 快速开始

```bash
# 进入 Linux 核心实验目录并一次性编译、运行全部验证实验
cd linux-core/labs
make test
```

阅读顺序建议从 [Linux 核心学习总览](./linux-core/README.md) 开始，按路线图分阶段推进，每读完一章即运行对应实验并用 `/proc`、`/sys`、`readelf`、`ss`、`ip` 等工具在终端中亲眼验证内核行为。
