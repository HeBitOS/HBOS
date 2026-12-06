<p align="center">
  <img src="docs/logo/new-logo.png" alt="HBOS Logo" width="200">

</p>

# HBOS

**简体中文** · [English](README.md)


> He Bit OS — 面向 x86_64 的轻量实验操作系统

当前版本：`v0.2-beta1-pre1-gui.1` · 支持 BIOS / UEFI · 正在积极开发

GUI 版本：`HIVE 0.2-beta1-pre1-gui.1`（Toolkit API 1.4 / TUI Kit 1.0）

![HBOS 桌面截图](docs/screenshots/hive-desktop.jpg)

_实机截图来自 beta5 pre6（QEMU，浅色主题）。_

HBOS 从引导、内核、驱动、文件系统、网络栈到桌面环境均以“小而可用”为目标。
项目优先照顾低配置设备和清晰的模块边界；构建完成后直接运行在裸机或虚拟机，
不依赖 Linux 或其他宿主操作系统提供运行时。

> [!WARNING]
> HBOS 仍处于早期开发阶段，不适合保存重要数据或用于生产环境。UEFI 启动时
> 需要关闭 Secure Boot；真机支持取决于具体硬件。

## 项目概览

| 领域 | 当前能力 |
|---|---|
| 启动 | x86_64 长模式、Multiboot2 BIOS、UEFI、ISO 与硬盘镜像 |
| 内核 | 物理/虚拟内存、任务调度、系统调用、ELF/HAX 用户程序、动态链接 |
| 终端 | framebuffer/VGA 输出、ANSI 颜色、UTF-8/CJK、Shell 与命令历史 |
| 桌面 | [HIVE](https://github.com/HeBitOS/HIVE) 桌面、窗口管理、合成器、应用启动器 |
| 应用 | TinyCC、BusyBox applets、文件管理器、终端、编辑器、计算器、浏览器等 |
| 存储 | ramfs、FAT32、ext2、exFAT（读写）、HBFS；NVMe → AHCI → ATA PIO → USB MSC 自动选择 |
| 网络 | E1000、DHCP、ARP、ICMP、DNS、TCP、HTTP/HTTPS、用户态 socket API |
| 输入 | PS/2 键鼠、USB xHCI + EHCI HID 键鼠（含 HID 报告描述符解析） |

HBOS 也提供不包含桌面和图形应用的 no-GUI 构建，可单独验证内核、Shell、
文件系统、网络和用户态程序。

## 快速开始

### 1. 安装构建依赖

最省事的方式（自动识别 apt / pacman / dnf，装完再跑 `make deps` 检查一遍）：

```bash
sudo ./install.sh
```

手工安装，Ubuntu / Debian：

```bash
sudo apt update
sudo apt install build-essential nasm grub-pc-bin grub-efi-amd64-bin \
  xorriso mtools dosfstools qemu-system-x86 qemu-utils ovmf \
  python3 python3-pil python3-jsonschema python3-jinja2 python3-yaml \
  cmake llvm autoconf automake pkg-config
```

Arch Linux：

```bash
sudo pacman -Sy
sudo pacman -S --needed base-devel nasm grub xorriso mtools dosfstools \
  qemu-system-x86 qemu-img edk2-ovmf python python-pillow \
  python-jsonschema python-jinja python-yaml \
  cmake llvm autoconf automake pkgconf
```

其中几个容易被漏掉、但 `make` 一定会用到的：

| 依赖 | 谁需要它 |
|---|---|
| `cmake` + `python3-jsonschema/jinja2/yaml` | mbedTLS 走 CMake 构建，缺了会在生成头文件阶段报 `ModuleNotFoundError` |
| `llvm`（`llvm-objcopy`） | limine 的 `./configure` 要它，缺了报 `llvm-objcopy invalid` |
| `autoconf` / `automake` / `pkg-config` | limine 的 `./bootstrap` |
| `mtools` / `dosfstools` | 制作 FAT32 安装镜像、跑 `make fat32-smoke` |

Windows 推荐使用 WSL2 + Ubuntu。仓库也提供
`scripts/build-windows.ps1` 和 `scripts/build-windows.cmd` 作为入口。

### 2. 构建

```bash
git clone --recurse-submodules https://github.com/HeBitOS/HBOS.git
cd HBOS
make deps   # 递归拉齐子模块（含 mbedtls 嵌套子模块）+ 检查工具链
make
```

如果已经用普通 `git clone` 下载，或者子模块没拉全，`make deps` 同样能补齐；
等价的手工命令是：

```bash
git submodule update --init --recursive
```

`make deps` 是幂等的：已经就位的子模块不会重复下载，缺包时只打印对应发行版
的安装命令，不会自己 `sudo`。

默认生成：

- `build/hbos-bios.iso`
- `build/hbos-uefi.iso`

常用构建目标：

| 命令 | 作用 |
|---|---|
| `make` | 构建 BIOS 与 UEFI ISO |
| `make run` | 在 QEMU 中启动 BIOS 硬盘镜像 |
| `make run-uefi` | 在 QEMU 中启动 UEFI 硬盘镜像 |
| `make release` | 生成 ISO、VMware VMDK 和 VirtualBox VDI |
| `make smoke` | 构建并启动验证全部发布格式 |
| `make bench-boot` | 测量冷启动时间（BIOS/UEFI，分引导器与内核两段） |
| `make nogui` | 构建不含 HIVE 和内嵌应用的 BIOS/UEFI ISO |
| `make run-nogui` | 构建并在 QEMU 中启动 no-GUI BIOS 版 |
| `make run-nogui-uefi` | 构建并在 QEMU 中启动 no-GUI UEFI 版 |
| `make nogui-smoke` | 验证 no-GUI 的组件边界与启动 |
| `make core-only` | 构建 HIVE-capable 核心，但不打包应用 |
| `make hive-test` | 运行 HIVE 控件与事件测试 |
| `make chromium-baseline` | 检查 Chromium 兼容层阶段基线 |

运行 `make help` 可以查看完整目标列表。

### 3. 启动

QEMU 可直接使用上面的 `make run` / `make run-uefi`。虚拟机建议至少分配
`512 MiB` 内存：

- VMware BIOS：挂载 `build/hbos-bios.iso`
- VMware UEFI：关闭 Secure Boot，挂载 `build/hbos-uefi.iso`
- VirtualBox BIOS：关闭 EFI，挂载 `build/hbos-bios.iso`
- VirtualBox UEFI：启用 EFI、关闭 Secure Boot，挂载 `build/hbos-uefi.iso`

进入系统后可先运行：

```text
drivers
status
hive
```

`drivers` 用于确认输入设备、USB、块设备、文件系统和网卡是否被识别；
`hive` 启动图形桌面，`gui` 与 `startx` 保留为兼容别名。

### 4. 启动时间与开机菜单

BIOS 与 UEFI 的开机菜单等待时间由同一个变量控制（默认 1 秒，改动后自动重建
ISO/镜像）：

```sh
make                       # 默认：菜单显示 1 秒后自动进默认项
make BOOT_MENU_TIMEOUT=0   # 不等待：自动化/冒烟测试最快（约 1.9s 进内核）
make BOOT_MENU_TIMEOUT=5   # 旧行为：留足时间手动选择 text fallback
make bench-boot RUNS=5     # 实测冷启动时间（引导器阶段 + 内核阶段）
```

注意 `BOOT_MENU_TIMEOUT=0` 时 GRUB 的菜单**按键也唤不回来**（已实测），需要
在 gfxterm 失败的真机上手动选 text fallback 时请保留非零值。

参考数字（QEMU 512M，BIOS ISO）：默认配置约 **3.0 s**（其中内核阶段
**0.04 s**），`BOOT_MENU_TIMEOUT=0` 约 **1.9 s**。测量方法与历代对比见
[`docs/wiki/PERFORMANCE.md`](docs/wiki/PERFORMANCE.md)。
### 5. 构建失败对照表

| 报错 | 原因 | 处理 |
|---|---|---|
| `upload-pack: not our ref` / `没有包含 <sha>` | 子模块锁定了一个上游已不存在（或还没推上去）的 commit | `make deps`；仍有问题就 `git submodule sync --recursive && git submodule update --init --recursive` |
| `HAX-Compile 模块缺失：找不到 .../mk/hax-apps.mk` | `HAX-Compile` 子模块没拉，或拉到了不含 `mk/`、`tools/genhax.py` 的旧提交 | `make deps`；临时绕过用 `make HBOS_BUNDLE_APPS=0` |
| `mbedtls/ssl.h: No such file or directory` | mbedTLS 的嵌套子模块（`framework`、`tf-psa-crypto`、`mldsa-native`）没拉 | `make deps`，或 `git -C third_party/mbedtls submodule update --init --recursive` |
| `No module named 'jsonschema'` | 缺 mbedTLS CMake 生成脚本的 python 依赖 | `sudo apt install python3-jsonschema python3-jinja2 python3-yaml` |
| `Configure with --enable-uefi-x86-64 to build this port` | limine 的 configure 没开 UEFI | `cd limine-bin && ./configure --enable-uefi-x86-64 --enable-bios-x86-64` |
| `llvm-objcopy invalid` | 没有 `llvm-objcopy` | `sudo apt install llvm` |
| `设备上没有空间`（grub-mkrescue 阶段） | `/tmp` 太小（tmpfs 常见 10 MB） | `TMPDIR=$PWD/.tmp make` |

网络受限时，子模块拉取可以走代理；`make deps` 只是调用 `git submodule`，
沿用你 git 的代理配置。

limine 的 `./bootstrap` 还会再拉 8 个 pin 死 commit 的小仓库（flanterm、
libfdt、picoefi 等），第一次构建且网络不好时最容易卡在这一步；把代理配好
重试即可，已经拉过的不会重复下载。

## HIVE 桌面环境

[HIVE（HBOS Interface & Visual Environment）](https://github.com/HeBitOS/HIVE)
是 HBOS 的独立桌面项目，并以 `HIVE/` Git 子模块固定在 HBOS 仓库中。它包含
窗口管理器、合成器、桌面 Shell、用户态控件库和应用 SDK；HIVE 内部还递归
包含必需的 HPT 子模块。

当前 HIVE Toolkit API 1.4 提供：

- Label、Button、Textbox、Checkbox、Radio、Toggle、List、Dropdown、
  Progress、Slider、Spinbox、Scrollbar、Menu、Image、Canvas、Panel、
  Groupbox、Separator；
- 行布局、网格布局、控件树与窗口尺寸变化后的重新排布；
- 鼠标悬停、按下、拖动、松开和窗口外释放捕获；
- Tab 焦点、Enter/Space、方向键、Home/End、PageUp/PageDown；
- 集中式主题配置、文本选区和 UTF-8 安全编辑。

HBOS 暂时保留 HIVE runtime 的集成副本，以确保完整版本和 no-GUI 版本都能
持续构建。拆仓边界与迁移顺序见
[`docs/wiki/REPOSITORY_SPLIT_BOUNDARIES.md`](docs/wiki/REPOSITORY_SPLIT_BOUNDARIES.md)。
使用 `git clone --recurse-submodules` 会同时取得 HIVE、HPT 和其他依赖。
`make hive-sync` 默认同步仓库内的 `HIVE/`；若需要操作其他 HIVE 工作副本，
可显式传入 `HIVE_REPO=/path/to/HIVE`。

## 应用开发

HAX（HBOS Application eXecutable）是 HBOS 的用户应用格式。应用本质上是带
`.haxmeta` 元数据的 ELF64 用户态程序，可作为 TUI、GUI 或两者兼容的应用。

最小 TUI 应用：

```c
#include <hax.h>

HAX_APP("myapp", "My HBOS application", HAX_KIND_TUI);

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    hax_println("Hello, HBOS!");
    return 0;
}
```

把源码保存到 `app/myapp.c` 后运行 `make`，构建系统会自动生成并打包
`myapp.hax`。这只是开发示例，不作为系统预装应用。应用也可以放在独立仓库：

```bash
make APP_DIR=/path/to/apps hax-apps
```

图形应用优先包含 `<hive.h>`，只依赖公开的 HAX/HIVE SDK，不直接访问
framebuffer、窗口管理器或桌面私有状态。

完整开发资料：

- [HBOS HAX 应用开发手册（PDF）](HBOS_HAX_API.pdf)
- [HAX API HTML 源文档](docs/wiki/HBOS_HAX_API.html)
- [HIVE 桌面与控件 API](docs/wiki/HIVE_DESKTOP_API.md)

## 模块化构建

HBOS、HIVE 与应用遵循以下依赖方向：

```mermaid
graph TD
    App["应用 (Apps)"] --> SDK["HAX / HIVE SDK"]
    SDK --> HIVE["HIVE"]
    HIVE --> UAPI["HBOS Kernel UAPI / gui_service"]
    UAPI --> Core["HBOS Core<br/>(不依赖具体 GUI 或应用)"]
```

| 变体 | 命令 | HIVE | 内嵌应用 |
|---|---|---:|---:|
| 完整系统 | `make` | 是 | 是 |
| no-GUI | `make nogui` | 否 | 否 |
| GUI 核心 | `make core-only` | 是 | 否 |
| 外部应用 | `make APP_DIR=/path/to/apps hax-apps` | 仅 SDK | 单独产物 |

构建开关包括 `HBOS_ENABLE_GUI=0|1`、`HBOS_BUNDLE_APPS=0|1`、
`APP_DIR=/path` 和 `BUILD_DIR=/path`。

## 硬件支持

| 硬件 | 状态 | 说明 |
|---|---:|---|
| x86_64 CPU | 可用 | 需要长模式 |
| BIOS / UEFI | 可用 | UEFI 不支持 Secure Boot |
| PS/2 键盘、鼠标 | 可用 | 建议真机优先测试 |
| USB xHCI HID | 可用 | **多控制器**（不再只看第一台）；按 HID 报告描述符解析鼠标字段（report protocol），兼容 `bInterfaceProtocol=0` 的现代鼠标 |
| USB EHCI (USB 2.0) HID | 可用 | 真机键鼠主力总线；多控制器、根端口复位、EP0 控制传输、周期调度中断 IN（纯轮询） |
| AHCI SATA | 可用 | 优先块设备后端 |
| ATA PIO | 可用 | AHCI 不可用时回退 |
| Intel E1000 (8254x) | 可用 | 轮询收发、DHCP/协议栈已接通 |
| Intel E1000e / I219 | 可用 | 82571/82574/82583/80003ES2LAN/ICH8-10/I217/I218/I219 与 I210/I211；MAC 复位、NVM/flash 读 MAC、MDIC 链路判定 |
| Realtek RTL8168/8111/8169/8125 | 可用 | 按 XID 识别真实型号并走对应 PHY 配置；RTL8168h/8111h 等真机常见型号 |
| RTL8139 | 可用 | 轮询收发、DHCP/协议栈已接通 |
| VirtIO-net | 可用 | virtio 1.0 PCI 轮询收发，DHCP/协议栈已接通（QEMU 默认 0x1000/0x1041） |
| AC97 | 基础可用 | 依设备和虚拟机配置而定 |

发现真机问题时，请附上 `drivers`、`status` 和串口日志，并注明 CPU、主板、
存储控制器、网卡及启动方式。

## 仓库结构

```text
HBOS/
├── app/                HAX 应用源码与公开 SDK 头文件（用户自己的应用放这儿）
├── files/              用户放进发行镜像的素材（构建 release 时自动打包）
├── docs/
│   ├── agents/         AI 工作区：子系统地图与进度台账
│   ├── wiki/           人类读的长期参考文档（改代码后需同步）
│   └── */              某轮的证据、对比报告与截图
├── scripts/            构建、启动和 smoke test 脚本
├── src/
│   ├── boot/           启动期纯汇编：长模式入口、引导器 blob
│   ├── core/           任务、内存和中断核心
│   ├── app/            用户态应用框架（api/ 内核↔GUI 契约，legacy/ 旧式应用）
│   ├── gui/            桌面、WM、合成器、Wayland 与图形栈
│   ├── user/           用户态运行时、libc、动态链接器与 HAX 装载
│   ├── crypto/         TLS 使用的密码学实现
│   ├── graphics/       终端、字体与 GUI 图形资源
│   ├── input/          键盘与鼠标输入
│   ├── shell/          Shell 和命令注册
│   ├── tools/          系统、文件、网络和图形命令
│   └── */              其余驱动与文件系统平铺在 src/ 根
├── third_party/        移植的第三方组件
├── Makefile            构建入口
└── version.mk          版本号来源
```

构建产物严格镜像源码树：`src/gui/wm.c` → `build/gui/wm.o`。三种构建目录
互不干扰——`build/`（完整）、`build-nogui/`（无桌面）、`build-core/`
（仅内核）。

## 文档与路线图

| 文档 | 内容 |
|---|---|
| [`docs/README.md`](docs/README.md) | 文档索引与 PDF 生成方式 |
| [`docs/agents/README.md`](docs/agents/README.md) | AI 工作区约定：子系统地图、检索顺序、命名规范 |
| [`docs/agents/PROGRESS.md`](docs/agents/PROGRESS.md) | 主进度台账：当前阶段、已知坑、改动日志 |
| [`docs/wiki/HIVE_DESKTOP_API.md`](docs/wiki/HIVE_DESKTOP_API.md) | HIVE 控件、事件和应用迁移 |
| [`docs/wiki/REPOSITORY_SPLIT_BOUNDARIES.md`](docs/wiki/REPOSITORY_SPLIT_BOUNDARIES.md) | 内核、GUI、应用拆仓边界 |
| [`docs/CHROMIUM_COMPAT_BASELINE.md`](docs/CHROMIUM_COMPAT_BASELINE.md) | Chromium 兼容工作的阶段 1 基线 |
| [`CHROMIUM_COMPAT_ROADMAP.md`](CHROMIUM_COMPAT_ROADMAP.md) | Chromium 平台兼容层十阶段计划 |
| [`docs/wiki/LINUX_KDE_COMPAT.md`](docs/wiki/LINUX_KDE_COMPAT.md) | 轻量 Linux ABI 与原版 KDE 分阶段路线 |
| [`HIVE/docs/BROWSER_BILIBILI_UPGRADE.md`](HIVE/docs/BROWSER_BILIBILI_UPGRADE.md) | 浏览器现状、Vue/Bilibili 技术栈审计与分级验收方案 |
| [`docs/wiki/CODE_STYLE.md`](docs/wiki/CODE_STYLE.md) | 代码规范、注释规范（含头文件模板）与性能纪律 |
| [`docs/wiki/PERFORMANCE.md`](docs/wiki/PERFORMANCE.md) | 性能工作记录：测量方法、已做优化、刻意不改的项与待办清单 |

Chromium 的移植已推进到 **Wayland 合成器握手与首个 surface 创建**阶段：Debian
`chromium` 156 的主二进制能加载、能建立 `wl_display`/`wl_registry`/`wl_compositor`
连接，并走到 `wl_surface` + `wl_region` 的创建序列。当前剩余阻塞点是浏览器进程
内的一个 Chromium `LOG(FATAL)` trap（`int3`+`ud2`），正在定位。

> 路线图描述的是兼容层建设计划，而不是已经可用的 Chromium 浏览器。

排障要点：

* Chromium 为 PIE，**实测加载基址 `0x1100001000`**；文件内虚拟地址
  = 运行时地址 − `0x1100001000`。
* 用 `--disable-gpu --no-zygote` 启动可拿到完整的来宾栈回溯。
* 用 `--enable-logging=stderr` 把 Chromium 的 FATAL 消息送上串口；HBOS 内核
  侧需 `setenv stderr 1` 才会回显 stderr。

## HBOS Linux ABI 兼容层进展

HBOS 正在建设轻量级 Linux ABI 兼容层，长期目标是在不修改上游源码的情况下运行 **KDE/Qt/Plasma**。

---

### 核心特性与进展

* **核心 ABI & 系统调用**
  * 支持原生 x86-64 `syscall`、静态 ELF/PIE 加载。
  * 提供 `poll` / `epoll` / `eventfd` / `futex` / `memfd` 及 `MAP_SHARED` 基础支持。

* **网络与 AF_UNIX**
  * 支持 AF_UNIX 套接字、`getsockname`/`getpeername` 与 `SCM_RIGHTS` (文件描述符传递)。
  * 本地/对端地址及 Abstract Socket 语义已通过回归测试。

* **动态链接与重定位**
  * **流式加载**：主程序 `execve` 按 ELF 段流式加载，支持 `PT_INTERP`。
  * **符号重定位**：支持 `dlopen` 共享库（GD `__thread`）、GNU 符号版本/`dlvsym` 及 ring3 安全执行的 GNU IFUNC/IRELATIVE。
  * **并发安全**：Loader 采用按 TID 递归事务锁，覆盖构造函数重入与多线程并发引用压力。

* **进程与 Libc 兼容性**
  * **线程控制**：支持 `clone`/`clone3` 线程子集，可恢复新栈、FS/TLS 与 TID 生命周期。
  * **musl 1.2.5**：通过多线程 `pthread`、mutex、条件变量、读写锁、`pthread_once` 及 FPU 继承。
  * **glibc 2.43**：通过真实动态 loader、2.1 MiB `libc.so.6`、`malloc` 及基础 pthread/静态 TLS 验证。

* **文件系统与 VFS**
  * **目录与符号链接**：支持 `openat`/`renameat2` 目录整树改名（watch 随迁移）；提供无堆分配、最多 8 层的符号链接解析。
  * **文件监控 & 伪文件系统**：支持固定容量 `inotify` 机制，以及只读 `procfs` (`self/exe`, `maps`, `status` 等) 与 `sysfs`。

* **内存与信号处理**
  * **COW Fork**：原生 `fork` 基于物理页引用计数与软件 PTE 位实现 4 KiB 写时复制。
  * **Page Fault Handler**：Page Fault 转为同步 `SIGSEGV`，支持通过 `rt_sigreturn` 修复映射并重试故障指令。

> **注意**：完整 TLS ABI、复杂共享库程序和通用发行版 Linux 二进制目前仍不在支持范围内。

> 注：于0.2 beta1 pre2 kde.1我们实现了大部分linux程序的兼容，详情请见最新版本
---

## 当前进度与如何打开 Minecraft 26.3

### 现在做到哪里
- **内核与兼容层**：已修复 `pmm.c` 物理内存统计（不再因 `[3G, 4G)` PCI 空洞虚高）、`O_TMPFILE` 返回 `-EOPNOTSUPP`、`task_kill(pid, 0)` 存活判定、`libc/stdio` `%zu` 长度修饰符、HPT 在线/缓存搜索卡死、`tmpfs` 直接承载 `/tmp`，以及 `FS_CHUNK_SHIFT=6` + ext2 按需查找回退（解决大内存碎片化下新建存档时报 `NoSuchFileException` 的问题），并打通 Mesa 25 VirGL DRM/fence/ioctl 链路。
- **KDE Plasma 6 与 Chromium**：已移除默认 `Xwayland` 重复崩溃循环；`kwin_wayland` + `hbos_wl_fb` + `Konsole` + `plasmashell`（壁纸与完整底部任务栏 `y=1032..1080`）+ `Chromium` 在 `-m 6144M -smp 4 -enable-kvm` 下稳定启动（`HBOS_KDE_READY` 约 13–21 秒）。
- **Minecraft 26.3 (Fabulously Optimized)**：已在 OpenJDK 25 + Fabric + Sodium 0.9.2 + Wayland (`SDL_VIDEODRIVER=wayland`) + VirGL（`GALLIUM_DRIVER=virgl`、`/usr/lib/libhbos_wl_virgl.so`、`OpenGL 4.3 Core Profile`）下以 `1280x720` 窗口模式（`fullscreen:false`，保留底部 KDE 任务栏）顺利进入主菜单、创建并保存单人世界（`r.-1.-1.mca`），实机进入 3D 世界并开启 `F3` 调试面板（VirGL 实测约 14 fps）。
- **关于系统安装器 (`install`)**：内核内建命令 `hbos-install` 与 HIVE 桌面自带安装器（`src/installer_core.c`）确实会真实分区、格式化（`ext4`/`xfs`/`ext2`/`fat32`）、写 GRUB、拷内核并生成 `/etc/*` 配置；但 KDE 桌面里的 `/usr/bin/hbos-install-gui` 目前只用 `kdialog` 收集参数后在 Konsole 打印一条 `hbos-install --auto ...` 提示，尚未自动触发内核端写盘。其 `--profile` 里的 `kde`/`hive`/`gnome`/`nogui` 仅写入 `/etc/hbos-profile`，当前启动流程不会读取该文件（`gnome` 选项为占位配置，rootfs 无 GNOME Shell）。

### 怎么打开 Minecraft 26.3
1. **在宿主机启动 KDE 磁盘镜像**（VirGL + MC 26.3 建议 `6144` MB 内存与 KVM 4 核）：
   ```bash
   # VirGL 3D 硬件加速（推荐，需宿主机 QEMU 支持 virtio-vga-gl 与 /dev/dri/renderD128）
   make run-kde-gl KDE_MEM=6144 KDE_SMP=4

   # 软件渲染回退（llvmpipe）
   make run-kde KDE_MEM=4096 KDE_SMP=4
   ```
   在 HBOS 启动菜单直接按 `Enter`（选 `HIVE 桌面` 入口）即可拉起 KDE 会话。
2. **进入 KDE 后启动 MC 26.3**：
   - 点击桌面上的 **Minecraft 26.3** 快捷方式（`/tmp/home/Desktop/minecraft-26.3.desktop`）；或
   - 在 **Konsole** 终端直接执行：
     ```bash
     /usr/bin/minecraft-26.3-direct
     ```
   - 如需开机自动启动（测试用），可在系统内执行 `touch /etc/hbos-launch-mc`，下次进 KDE 会自动拉起游戏（日志写至 `/var/cache/hbos/mc-26.3.log`）。
   - 启动脚本在检测到 VirtIO-GPU（PCI `0x1050` 且存在 `/dev/dri/renderD128`）时会自动启用 `GALLIUM_DRIVER=virgl` 与 `/usr/lib/libhbos_wl_virgl.so`（配合 `ALSOFT_DRIVERS=null` 与 `1280x720` 窗口化，避免遮挡底部任务栏），否则自动回退到 `llvmpipe`。

### 法律与商标免责声明
- **NOT AN OFFICIAL MINECRAFT PRODUCT. NOT APPROVED BY OR ASSOCIATED WITH MOJANG OR MICROSOFT.**（本系统及项目**并非 Minecraft 官方产品，未获 Mojang 或 Microsoft 批准，亦与 Mojang 或 Microsoft 没有任何关联**。）
- “Minecraft” 为 Mojang Synergies AB / Microsoft Corporation 的注册商标；Java/OpenJDK、KDE Plasma、Chromium、Mesa 等名称及商标均归其各自所有者所有。
- 本仓库、启动脚本及任何公开发行产物均**不包含、不捆绑、不分发、亦不破解**任何 Minecraft 游戏本体（JAR）、资源文件、Mojang 二进制或微软专有软件。用户需自行提供正版授权副本并遵守《Minecraft 最终用户许可协议（EULA）》；所有相关说明与演示仅用于非商业性的操作系统 Linux ABI / Wayland / VirGL 兼容性研究与测试。

## 当前限制

- 项目 ABI、文件格式和桌面接口仍可能在 beta 阶段变化。
- 真机驱动覆盖有限，QEMU E1000 + AHCI 是最稳定的验证组合。
- 自研网络栈和浏览器仍以基础兼容性为主，不能替代成熟浏览器。
- HIVE runtime 正从内核链接代码迁移为独立用户态服务。
- 不提供 Secure Boot、权限隔离和生产级安全保证。

## 版本简史

- `0.2 beta1 pre1 gui.1`：Chromium 兼容性攻坚 —— 打通 Wayland 合成器握手与
  `wl_surface`/`wl_region` 创建序列；修复 `/tmp` 覆盖层持久化语义与 `F_GETFL`
  访问模式记账；169 个头文件全量模板化并落地索引，`make check-headers` 全绿。
- `beta5 pre6`：HIVE Toolkit API 1.4（Radio/Toggle/Dropdown/Spinbox/Groupbox/Separator）、TUI Kit 1.0 文本控件、浅色省墨控制台。
- `beta5 pre5`：HIVE Toolkit API 1.3、no-GUI 构建边界、浏览器/TLS 兼容性和模块化路线。
- `beta4`：新桌面、TinyCC、动态链接、BusyBox、网络栈和真机输入修复。
- `beta3`：桌面交互、任务栏、日历、字体、终端刷新与虚拟机启动改进。
- `beta2`：BIOS/UEFI 双 ISO、文件工作流、HBFS、系统自测与磁盘工具。
- `beta1`：CJK 输出、模块化 Shell、PS/2 输入和早期任务框架。

## License

HBOS 使用 [GNU General Public License v3.0](LICENSE) 发布。

---

## 安装 Debian 软件包（.deb）

HBOS 不跑 `dpkg`：`.deb` 先在宿主机转成 HPT 包并建仓，再在 HBOS 内用 `hpt` 安装。

```bash
python3 HPT/tools/pkg2hax.py pkg.deb -o out/                      # 单个包
python3 scripts/mk_deb_repo.py --out build/repo build/debs/*.deb  # 建仓（含依赖）
```

仓库送到 HBOS 有两种方式：**file 源**（烤进 ext2 数据盘，推荐，不受 2 MiB 网络上限限制）
或 **HTTP 源**（`hpt-server --root build/repo --port 8080`，QEMU 内主机地址 `10.0.2.2`）。

HBOS 内：

```text
run hpt init
run hpt source file /packages
run hpt update
run hpt install <包名>
run hpt list --installed
run hpt remove <包名>
```

一条命令搞定（转包 + 注入镜像 + 开机看效果）：

```bash
make install-app APP_DEB=./some-package.deb
```

## 宿主机直接读写客机文件系统

ext2 从 1 MiB 偏移开始（MBR 分区表），宿主机可用 `debugfs` 直接读写，无需开虚拟机：

```bash
make img-ls  P=/opt/cowsay-off/usr/share/cowsay/cows
make img-get P=/opt/.../bong.cow O=/tmp/bong.cow
make img-put F=./a.txt D=/opt/cowsay-off/usr/share/cowsay/cows/a.txt
```

## 往 ISO 里附加文件

```bash
make bios-iso ISO_PAYLOAD=./payload-dir     # 拷进 ISO 的 payload/
```

## 兼容性现状（能装 ≠ 能跑）

- 可用：ELF/ld.so/共享库闭包、常规文件 I/O、sqlite（含锁与 WAL）、线程与 futex、
  epoll/poll/eventfd、unix socket；
- 未实现：`statx`、`rseq`、`unlink` 后仍打开的 fd、真正的跨进程共享内存；
- **完全缺失：tty / termios / pty** —— 所有交互式程序都死在这里。

实例：`sl` 装得上，但

```text
hbos:/# run /opt/sl/usr/games/sl
Error opening te…                       ← ncurses: "Error opening terminal: …"
内核: ioctl(1, TCGETS) = -EBADF
```

所以 `sl`、`top`、`vim`、`bash`、`zsh` 这类程序要先补 termios；shell 还要 pty 与作业控制。

## 多语言

默认英文（`README.md`）。新增语言：建 `README.<lang>.md`，并在各语言版本顶部的语言行里登记。
