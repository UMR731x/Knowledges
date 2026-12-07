# 02. 程序如何变成进程：编译、ELF 格式、动态链接与 `execve` 加载

## 1. 本章定位与学习目标

一个静态躺在磁盘上的 `hello.c` 源码文件，是如何一步步变成内存中运行着、拥有堆栈与共享库的进程？中间发生了无数工程师日常踩坑却很少细究的魔法：`undefined reference` 报错来自哪一步？`ldd` 看到的共享库什么时候被加载？什么是 GOT/PLT 延迟绑定与安全加固 RELRO？`execve()` 又是如何把环境变量和 `argc`/`argv` 塞给 `main()` 的？

学完本章，你应该能清晰掌握：
1. 预处理 → 编译 → 汇编 → 链接四阶段各自解决什么问题，静态库（`.a`）与动态库（`.so`）的链接机制区别；
2. ELF 文件的双重视图：**链接视图（Section）** 与 **执行视图（Segment / Program Header）**；
3. 位置无关代码（PIC）与 **GOT / PLT** 动态符号解析原理，以及 **RELRO** 如何防御 GOT 劫持；
4. 内核 `execve()` 装载 ELF 并转交控制权给动态链接器 `ld-linux-x86-64.so.2` 的完整过程。

---

## 2. 核心心智模型与全景架构图

ELF（Executable and Linkable Format）文件设计最精妙之处在于**一套文件，两套视角**：链接器关心代码/数据按属性分类（Section），而操作系统内核加载器只关心哪些区域以何种权限映射进虚拟内存（Segment）。

```text
  链接视图 (Linking View, 给 ld 看)           执行视图 (Execution View, 给内核 execve 看)
+-----------------------------------+       +-----------------------------------+
| ELF Header (魔数 7f 45 4c 46, 入口) |       | ELF Header                        |
+-----------------------------------+       +-----------------------------------+
| Program Header Table (可选)       |       | Program Header Table (必须)        |
+-----------------------------------+       | - PT_PHDR / PT_INTERP (动态链接器) |
| .interp ("/lib64/ld-linux...")    |  ---\ | - PT_LOAD #1 (R + X, 代码/只读段)  |
| .text   (机器指令)                 |  ---/ | - PT_LOAD #2 (R + W, 数据/BSS段)   |
| .rodata (字符串字面量/const)       |       | - PT_DYNAMIC (动态链接元数据)      |
| .plt    (过程链接表跳板)           |       | - PT_GNU_STACK (栈不可执行 NX)     |
+-----------------------------------+       | - PT_GNU_RELRO (重定位后只读区)    |
| .data   (已初始化全局/静态变量)    |       +-----------------------------------+
| .got / .got.plt (全局偏移表)       |       |                                   |
| .bss    (未初始化全局/静态, 占0字节)|  ===> | 内核按 PT_LOAD 将多个相邻同权限    |
+-----------------------------------+       | Section 打包合并映射为虚拟内存页！  |
| .symtab / .strtab / .rela.*       |       | (.bss 由 p_memsz > p_filesz 零填充)|
+-----------------------------------+       +-----------------------------------+
| Section Header Table (节头表)     |
+-----------------------------------+
```

---

## 3. 底层机制深度剖析

### 3.1 从 C 源码到可执行文件的四步走

以 `gcc -O2 main.c -o app` 为例，底层依次调用预处理器、编译器、汇编器和链接器：

1. **预处理（Preprocessing, `cpp` -> `.i`）**：展开 `#include` 头文件、替换 `#define` 宏、处理 `#ifdef` 条件编译、删除注释。
2. **编译（Compilation, `cc1` -> `.s`）**：词法/语法/语义分析，优化后生成特定 CPU 架构的汇编代码。**此时对外部函数（如 `printf`）只生成 `call printf` 符号引用，并不知道它最终在内存哪个地址**。
3. **汇编（Assembly, `as` -> `.o`）**：将汇编翻译成机器码，产出 **可重定位目标文件（Relocatable Object File）**。它记录了本文件导出的符号、未解析的外部符号以及重定位表（`.rela.text`）。
4. **链接（Linking, `ld` -> 可执行文件 / `.so`）**：
   - **符号解析（Symbol Resolution）**：把所有 `.o` 和库文件中未定义的符号（`U`）与定义符号匹配起来；找不到就报 `undefined reference`。
   - **重定位（Relocation）**：合并同类 Section，分配最终虚拟地址，修补指令里的占位地址。

> **静态库 `.a` 与动态库 `.so` 的本质差异**：
> - **静态库（`libfoo.a`）** 只是多个 `.o` 文件用 `ar` 打包的归档压缩包。链接器只把**被用到的那个 `.o`** 复制进最终可执行文件。注意链接顺序：`gcc main.o -lfoo` 中依赖者必须放前面，因为 `ld` 默认只从左向右单趟扫描。
> - **动态库（`libfoo.so`）** 不把代码复制进可执行文件，只在可执行文件中写入依赖名（`DT_NEEDED`）和动态符号表，运行时映射到进程地址空间并被多个进程**在物理内存中共享只读代码页**。

### 3.2 ELF 关键节区（Section）与程序段（Segment）

- **`.text`**：只读可执行（`AX`），存放编译后的机器指令。
- **`.rodata`**：只读（`A`），存放字符串常量（如 `"hello"`）和大型 `const` 表。向此区域写入会触发硬件写保护缺页异常 `SIGSEGV`。
- **`.data`**：可读写（`WA`），存放已初始化且初值非零的全局变量和 `static` 局部变量。
- **`.bss`**：可读写（`WA`），存放未初始化或初始化为 `0` 的全局/静态变量。**它在磁盘上几乎不占空间**（Program Header 中 `p_memsz > p_filesz`），内核装载时把多出来的部分映射为全零匿名页。
- **常见 Segment 类型（`readelf -l` 可见）**：
  - `PT_LOAD`：真正需要映射进内存的段。典型程序至少有只读/代码加载段和读写数据段（现代工具链为安全还会分出纯只读段避免 `.rodata` 与代码页同享 `X` 权限）。
  - `PT_INTERP`：记录动态链接器路径（在 Arch Linux x86_64 上通常是 `/lib64/ld-linux-x86-64.so.2`）。
  - `PT_GNU_STACK`：标记堆栈默认权限；现代程序不包含 `E`（Executable）标志，开启 **NX（No-Execute）** 防止栈溢出注入 shellcode。

### 3.3 位置无关代码（PIC）与 GOT / PLT 动态绑定机制

动态库可能在任意进程中被加载到**完全不同的虚拟地址**（加上 ASLR 地址空间随机化）。如果 `.text` 代码段里写死绝对地址，就必须在加载时修改代码页，导致无法多进程共享同一份物理代码页！

于是编译共享库必须加 `-fPIC`（Position Independent Code），核心思想是：**代码段里不写死外部变量/函数的绝对地址，而是通过「PC 相对寻址（`rip` 偏移）」去查读写数据段里的一张跳转表**：
- **GOT（Global Offset Table）**：存放外部全局变量和函数的**真实运行时内存地址**，位于可写数据区，每个进程私有。
- **PLT（Procedure Linkage Table）**：一段位于只读代码区的微型跳板桩代码，用来支持 **延迟绑定（Lazy Binding）**。

**首次调用 `printf()` 发生了什么？**
1. `.text` 调用 `printf@plt`（PLT 条目）。
2. PLT 第 1 条指令间接跳转到 `.got.plt` 中存放的地址。
3. **第一次调用时**，`.got.plt` 里放的并不是真 `printf` 地址，而是 **指回 PLT 下一条指令的地址**，把符号索引压栈并跳去调用动态链接器 `_dl_runtime_resolve`。
4. 动态链接器在已加载的 `libc.so.6` 中查出真 `printf` 地址，**回填覆盖 `.got.plt` 对应表项**，并跳转到 `printf`。
5. **第二次及以后调用**：PLT 直接跳进 `.got.plt` 中已经写好的真实 `printf` 地址，零解析开销！

> **安全机制 RELRO（Relocation Read-Only）**：
> 攻击者如果通过堆/栈漏洞改写 `.got.plt` 里的指针，就能劫持控制流。编译选项 `-Wl,-z,relro,-z,now`（**Full RELRO**）会要求链接器在程序启动进入 `main()` **之前**一次性解析完所有动态符号，然后调用 `mprotect()` 将整个 `.got` / `.got.plt` 区域设为只读（`PT_GNU_RELRO`），彻底消除延迟绑定期间的 GOT 篡改风险（`Partial RELRO` 仅保护 `.got`，不保护 `.got.plt`）。

### 3.4 内核 `execve()` 装载流程与进程初始内存栈布局

当父进程 `fork()` 后调用 `execve("/path/to/app", argv, envp)` 时，内核做了以下关键动作：
1. **权限与格式识别**：读取文件头 256 字节，识别是 `#!` 脚本（Shebang，转而递归装载解析器如 `/bin/bash`）还是 ELF 魔数 `\x7fELF`（交给内核 `fs/binfmt_elf.c` 处理）。
2. **摧毁旧躯壳，重建虚拟空间**：销毁原进程原有的 `mm_struct` 页表和 VMA，创建全新的虚拟地址空间（**注：PID 不变，未设 `FD_CLOEXEC` 的文件描述符保留**）。
3. **映射 ELF 与动态链接器**：
   - 按可执行文件的 `PT_LOAD` 建立 VMA 映射。
   - 若存在 `PT_INTERP`（动态链接程序），内核并不把控制权直接交给程序的 `_start`，而是**同样把 `ld-linux-x86-64.so.2` 映射进内存，把初始指令寄存器 `RIP` 设为动态链接器的入口地址**！
   - 映射 `[vdso]`、`[vvar]` 与初始用户栈 `[stack]`（受 ASLR 随机偏移）。
4. **往新用户栈压入启动数据**（从高地址到低地址）：
   - 环境变量字符串 & 参数字符串本身
   - **Auxiliary Vector (`auxv`)**：内核悄悄塞给用户态（特别是 `ld.so` 和 `glibc`）的关键元数据对，例如 `AT_PHDR`（主程序头表地址）、`AT_ENTRY`（主程序入口 `_start`）、`AT_PAGESZ`（页大小 4096）、`AT_SYSINFO_EHDR`（vDSO 地址）、`AT_RANDOM`（16 字节内核真随机数，用于初始化 Stack Canary 栈金丝雀和 ASLR）。
   - `envp` 指针数组 + `NULL`
   - `argv` 指针数组 + `NULL`
   - 栈顶 `argc`
5. **返回用户态执行**：动态链接器率先运行，读取 `DT_NEEDED` 加载所有 `.so`（查找路径：`LD_LIBRARY_PATH` → `DT_RPATH`/`DT_RUNPATH` → `/etc/ld.so.cache` → `/lib`、`/usr/lib`），执行重定位与全局构造函数（`.init_array`），最后跳转至主程序的 **`_start`**（由 `crt1.o` 提供），`_start` 再调用 `__libc_start_main()` 初始化 `libc` 并最终进入我们熟悉的 **`main(argc, argv, envp)`**。

---

## 4. 关键系统调用与系统编程实践

### 运行期显式动态加载插件：`dlopen` / `dlsym`
动态链接除了启动期由 `ld.so` 自动完成，程序也可以在运行时按需加载 `.so`（需要链接 `-ldl`，glibc >= 2.34 已整合进 `libc`）：

```c
#include <dlfcn.h>
#include <stdio.h>

int main(void) {
    /* RTLD_NOW: 立即完成重定位；RTLD_LAZY: 延迟到首次调用 */
    void *handle = dlopen("libm.so.6", RTLD_LAZY);
    if (!handle) {
        fprintf(stderr, "dlopen error: %s\n", dlerror());
        return 1;
    }

    double (*cosine)(double) = NULL;
    *(void **)(&cosine) = dlsym(handle, "cos");
    char *err = dlerror();
    if (err) {
        fprintf(stderr, "dlsym error: %s\n", err);
        dlclose(handle);
        return 1;
    }

    printf("cos(0.0) = %f\n", cosine(0.0));
    dlclose(handle);
    return 0;
}
```

### 如何用环境勾子拦截库函数（`LD_PRELOAD` 原理）
因为动态链接器按库加载顺序搜索第一个匹配的导出符号，环境变量 `LD_PRELOAD=/path/to/hook.so` 会迫使 `ld.so` **最先**加载你的共享库。常见内存分析器（`jemalloc`、`tcmalloc`、`AddressSanitizer`）或 Mock 工具就是通过导出自定义 `malloc`/`free` 并用 `dlsym(RTLD_NEXT, "malloc")` 转发给原实现来工作的。*(注意：Set-UID 特权程序出于安全原因会忽略 `LD_PRELOAD`！)*

---

## 5. 本机可观测窗口与实战命令

本机已自带全套 GNU binutils 工具，无需额外安装即可对任意二进制进行手术级剖析：

```bash
# 1. 查看 ELF 文件头（魔数、架构、入口点地址、PIE 类型 DYN vs EXEC）
readelf -h /bin/ls

# 2. 查看段表 Program Headers（内核 execve 真正映射的视图与权限 R/W/E）
readelf -lW /bin/ls

# 3. 查看节区表 Section Headers（.text, .rodata, .data, .bss, .got.plt 等）
readelf -SW /bin/ls

# 4. 查看动态依赖、RPATH/RUNPATH 与动态符号
readelf -d /bin/ls
ldd /bin/ls

# 5. 查看目标文件符号表（T=代码段全局, t=局部, D=数据, B=BSS, U=未定义需外部链接）
nm -D /usr/lib/libc.so.6 | grep ' printf$' | head -n 5

# 6. 直接反汇编 PLT 跳板桩，验证 GOT 间接跳转指令
objdump -d -j .plt /bin/ls | head -n 35

# 7. 查看内核传递的 Auxiliary Vector（无需额外工具，环境变量即可触发）
LD_SHOW_AUXV=1 /bin/true
```

---

## 6. 常见误区与工程排障陷阱

1. **误区一：「`.bss` 段里全是 0，所以二进制文件在磁盘上也很占体积」**
   - **真相**：在 ELF 中，`.bss` 仅在节头表中记下大小而不存储实际字节内容。只有当程序被 `execve()` 加载进虚拟内存时，内核才将超出磁盘大小（`p_memsz - p_filesz`）的部分映射为写时清零的匿名页。因此定义 `static char buf[100 * 1024 * 1024];` 不会让编译出来的可执行文件变大 100 MB。
2. **误区二：「静态编译 `gcc -static` 的程序可以彻底脱离内核版本和环境独立运行」**
   - **真相**：`glibc` 并不适合完全静态链接。它内部的 NSS（用户组查询 `/etc/passwd`、DNS 解析 `getaddrinfo`）高度依赖运行期 `dlopen("libnss_*.so")` 动态加载匹配同版本 glibc 的插件。如果真需要单文件静态二进制分发，工程上通常采用 **`musl libc`（如 Alpine Linux / Rust musl target / Go 纯净模式）**。
3. **误区三：「为什么 `readelf -h` 显示现代可执行文件类型也是 `DYN (Position-Independent Executable)`？」**
   - **真相**：现代发行版（包括 Arch Linux）的 GCC 默认开启 **`-fPIE -pie`**。开启 PIE 后可执行文件本质上也是一个可重定位的共享对象类型 `ET_DYN`（只是带程序入口），这样内核在 `execve()` 时才能对主程序的代码段和数据段也实施 **ASLR 随机基址化**，防止攻击者利用固定地址构造 ROP 攻击链。

---

## 7. 配套动手实验

请编译并运行第 2 个实验，并在运行前先用 `readelf` 剖析它的 ELF 布局，做到**静态二进制结构与动态 `/proc/self/maps` 虚拟内存图一一对应**：

- 实验源码：[02_elf_memory_layout.c](../labs/02_elf_memory_layout.c)

```bash
cd ../labs
make bin/02_elf_memory_layout
readelf -lW bin/02_elf_memory_layout
./bin/02_elf_memory_layout
```

在输出中验证：
- 函数地址落在 `r-xp` 代码映射区间，字符串字面量落在 `r--p` 只读段，已初始化全局变量与 `.bss` 落在 `rw-p` 数据段。
- `malloc()` 小块落在 `[heap]`，大块落在匿名的匿名映射区，局部变量落在 `[stack]`，且运行两次地址因 ASLR 而发生改变。

---

## 8. 本章自测题

1. **为什么 C 语言中修改字符串字面量 `char *s = "abc"; s[0] = 'x';` 会直接段错误（`SIGSEGV`），而 `char s[] = "abc"; s[0] = 'x';` 却正常？**
   <details>
   <summary>参考解析</summary>
   前者中 `"abc"` 存储在 ELF 的 `.rodata` 只读节区，内核加载时通过 `PT_LOAD` 将其映射为只读权限（`r--p`），当代码试图写入时触发硬件 MMU 写保护异常，内核发送 `SIGSEGV`。后者 `char s[] = "abc"` 是在当前函数的**栈帧**上分配了 4 字节局部数组（`rw-p` 可读写），并用 `.rodata` 中的内容做了一次拷贝初始化，因此修改栈上副本完全合法。
   </details>

2. **简述 `execve()` 调用成功后，原进程的 PID 和已经打开的文件描述符会发生什么变化？**
   <details>
   <summary>参考解析</summary>
   `execve()` 只是「夺舍重生」——替换当前进程的地址空间映像与执行代码，**进程 PID 与父子关系保持不变**。所有未设置 `FD_CLOEXEC` 标志的打开文件描述符（最典型的是继承自 Shell 的标准输入/输出/错误 `0/1/2`）依然保持打开状态；而设置了 `O_CLOEXEC` / `FD_CLOEXEC` 的描述符会被内核在切换新程序时自动关闭，避免敏感句柄泄露给子进程。
   </details>

3. **为什么编译共享库必须使用 `-fPIC`，而不带 `-fPIC` 为什么也能勉强编译（或报 relocation R_X86_64_PC32 错误）？**
   <details>
   <summary>参考解析</summary>
   不使用 PIC 时，指令中可能嵌入了绝对地址或假设符号位移在 32 位有符号范围内，x86_64 链接共享库时加载基址不确定会直接导致重定位类型无法表达而链接报错（即便强制加文本重定位 `TEXTREL`，加载时也会迫使动态链接器修改代码页并触发 COW，使所有进程失去共享同一物理代码页的内存红利，且与 W^X 安全策略冲突）。使用 `-fPIC` 后，所有跨模块符号访问全部通过偏移不变的 GOT 表间接寻址，保持 `.text` 绝对只读且纯共享。
   </details>

---

## 9. 章节导航

- 上一章：[01. Linux 全景架构、硬件抽象、中断/异常与系统调用机制](./01-architecture-and-syscalls.md)
- [返回学习总览](../README.md)
- 下一章：[03. 进程、线程、生命周期与现代 Linux 调度器（CFS → EEVDF）](./03-process-thread-and-scheduling.md)
