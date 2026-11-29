# HBOS × Chromium 推进日志（2026-10-24 起）

目标：A = `--headless --dump-dom` 打出 `<html>` + `--screenshot` 出图并能在 Hive 显示；
B = Hive 里能开 Chromium 窗口看到真实渲染画面（交互为 stretch）。

硬约束：无 KVM，QEMU 只能**单实例串行**跑；每轮 ≈ 改码 + `make bios-iso -j16` + QEMU 4~6 分钟。

---

## 当前状态总览（2026-10-31 19:30 更新）

### 目标达成情况

| 子目标 | 状态 | 证据 |
|---|---|---|
| Chromium 能启动、解析参数、初始化 | ✅ | `--version` → `Chromium 150.0.7871.100`；多进程（pid 2/23/24/27/39/40/43）全部 `[EXIT] code=0` |
| zygote 握手 | ✅ | `Cannot communicate with zygote` 已消失；`/proc/<pid>/exe` 返回真路径，`icudtl.dat` 正常打开 |
| 事件循环（ppoll） | ✅ | `unimplemented nr=271` 从刷屏归零（Chromium 事件循环的主等待点） |
| 沙箱探测（landlock） | ✅ | `nr=444/445/446` 返回 ENOSYS，Chromium 判定"内核不支持"并降级 |
| **Wayland 协议层（我们写的服务端）** | ✅ | 自研客户端全链路 PASS：registry → bind → surface → shm 像素 → configure → buffer release → pointer/keyboard 事件 |
| **registry 字节流对真 libwayland 的可解析性** | ✅ | R32 宿主机复现台：真 libwayland 1.26.0 回调 **7/7** 个 global，字段全对（`make wl-libwayland-test`）|
| **Chromium 连上我们的 Wayland 服务端** | 🟡 **R32 更正** | 早先记录的 `client accepted` + `flush 252 bytes` 属**更早一次运行**；R32 复测**一次 `client accepted` 都没出现** —— 它在连 Wayland **之前**就崩了 |
| Chromium 在 Wayland 上**出画面** | ❌ **未达成** | 阻塞点已前移：不是 libwayland 事件分发，而是 **fork 出的子进程在 libc 内解引用空指针**（`rip=0x1000017F95A5`，与 R11 同一地址） |
| `--dump-dom` 出 `<html>` | ❌ | Debian 这份 chromium **没编 headless shell**，命令处理器不存在（不是移植 bug） |
| Debian / AUR 软件包可安装 | 🟡 | `pkg2hax.py` 已支持 `.deb`/`.pkg.tar.zst`/`PKGBUILD` 三种来源；发行版身份系统已完成（见 R30） |
| 发行版身份标识 | ✅ | `distro` 命令：debian 12 / arch / hbos 三档案，**探测文件可并存**（deb+aur 同时装） |
| CI | ✅ | `host-tests` + `build-bios` + `qemu-tests` 三个 job（**已写好，未 push**） |
| `make test` | ✅ | 全绿（含两个真实失败的修复） |

### 关键数字（`scripts/perf_baseline.py`，TCG 无 KVM，3 次取中位数）

```
boot      = 3.02s     从 QEMU 启动到 "[KERN] Shell ready"
workload  = 9.97s     Wayland surface 测试端到端墙钟（含 QEMU 冷启动，非纯计算耗时）
```

### 现在的瓶颈在哪（Chromium 这一条）

**不在内核，也不在我们的 Wayland 服务端**。已排除：

- 服务端正确：收到 `get_registry`+`sync`，回了 7 个 global + done（252 字节）
- 无任何 `unimplemented` syscall 残留
- 线程正常：`tests/linux_thread.c` 4 线程创建/调度/mutex 800 次全对
- `ppoll` 正常：`nfds=1 to=∞ ret=1` —— 等到了可读、读了 168~252 字节

**是客户端收到 registry 事件后没有继续 bind。** 已排除"缺接口"假设：
补上 `wl_output`、`wl_data_device_manager`、`wl_subcompositor` 后行为完全不变。

> **R32 修正（重要）**：上面"没有继续 bind"这个结论，证据来源有缺陷。
> 服务端的 `rx`/`req` 日志用的是**有限预算**（`wl_rx_log_budget` /
> `wl_dbg_dispatch_budget`），前几条打完就静默。所以"日志里没有 bind"
> **不等于**"客户端没发 bind"——后者从未被真正观测过。
> R32 已加了一条**无条件**的 `[WL] BIND from client obj=` 打印（不受预算限制），
> 下一轮 QEMU 用它来给出确定答案。

---

## 接下来的计划（按优先级）

### P0 —— Chromium 在 Wayland 上出画面

1. ~~拿到 libwayland 的协议日志~~ **R32 已完成**：`WAYLAND_DEBUG=1` 之所以
   "没生效"，根因不在 Chromium 清环境，而是**我们自己的 `build_linux_env()`
   用写死的固定 7 项构造 envp**，用户设的变量根本进不了子进程
   （`src/tools/app.c`）。R32 已修并新增 `export NAME=value` 命令。
   宿主机复现台 `make wl-libwayland-test` 已能拿到完整 `WAYLAND_DEBUG` 日志。
2. ~~核对 `wl_registry.global` 的字节布局~~ **R32 已证伪**：用真实
   `wl_wire.c` 生成 252 字节喂给真 libwayland 1.26.0，**7 个 global 全部
   正确回调**（`tests/host/wl_libwayland_replay.c`）。序列化层无缺陷，
   这个"最可疑的地方"可以划掉。
3. 若 registry 解析正常，则查 Chromium 的 ozone 初始化要求哪些接口
   （`wl_data_device_manager` / `wl_subcompositor` / `xdg_wm_base` /
   `wl_output` 之外可能还有 `wl_surface` 版本、`zwp_linux_dmabuf`）。

### P1 —— Wayland 服务端补完（为"之后的应用"铺路）

4. **窗口化**：surface 现在贴在全屏 `(0,0)`（`wl_surface_origin` 写死 0），
   要接 HIVE 的窗口管理 —— 多窗口不能重叠，要有标题栏、能拖、能关。
5. **真实键鼠接入**：现在是 `--probe-input` 自动注入，要接 HIVE 的
   `mouse_poll` / 键鼠事件源，把 `wl_backend_pointer_*` 挂到真实输入上。
6. **`xdg_decoration` / `wp_viewporter` 等可选接口**：Chromium 完整版会用到。

### P2 —— 发行版身份与包管理

7. **`pkg2hax.py` 写 `distro` 字段**：manifest 加 `distro.id`（从
   `source_format` 推），`hpt install` 据此调 `distro add`。
8. **`.deb` 版本号从仓库 Release 读**：`dpkg-deb -x` 拿不到，需要
   `fetch_deb_closure.py` 那边把 Release 信息带进来。
9. **P2 阶段之后**：`dpkg` / `pacman` 最小数据库骨架（让 `dpkg -l` 不报错）。

### P3 —— 性能

10. **建立热点 profile**：现在有基线脚本了（`scripts/perf_baseline.py`），
    下一步要能定位到具体热点 —— 建议加 `--vmodule` 级别的 syscall 计数
    统计（按 nr 聚合次数 + 累计耗时），而不是现在这种逐条打印。
11. 已知可优化点：
    - `wl_buffer_read` 已加整块快速路径（已做）
    - GUI 重绘：`gui_blit_argb8888` 每行扫一遍 alpha 才决定 memcpy，
      可以用"buffer 是否曾出现透明像素"缓存
    - Chromium 场景下串口输出（`[LINUX_SYSCALL]` 等）会拖慢一切，
      稳定后要能彻底关掉

---

## 轮次记录

### R0（早先，已并入本文件）
- 诊断设施：`[EXIT-BT]` 用户态回溯、`[FDERR]`（fd/路径/errno）、mmap 失败回溯、`scripts/symbolize_rip.py` + chromium dbgsym 符号化。
- 定位静默 `exit(0)` 根因：`HistoryService::Init` → `ContentVisitDelegate::Init`（`VisitedLinkMaster` 要共享内存）失败 → `TerminateCurrentProcessImmediately(0)`。

### R1
改动：
- `src/lib/posix.c` / `src/vfs.[ch]` / `src/fs.c` / `src/ext2.[ch]`：`ftruncate` 支持任意长度（原只认 0），ext2 缩小逐块 free + 清指针，扩大只改 `i_size`。
- `src/syscall.c`：补 `pwrite64`(nr=18)、`fallocate`(285)、`fchown/lchown`(93/94)、`fcntl` 记录锁（`F_GETLK/F_SETLK/F_SETLKW/F_OFD_*`）。
结果：UKM 库不再 `disk I/O error`。

### R2
改动：
- `src/syscall.c`：可写 `MAP_SHARED` 文件映射不再返回 `EOPNOTSUPP`（退化为进程内私有快照，VMA 标 `VM_BACKING_VFS_SHARED`）。
结果：`VisitedLinkMaster::Init` 通过，`HistoryService::Init` 不再自杀。

### R3
改动：
- `src/syscall.c`：`madvise` 容忍未映射空洞（原来整段任一页缺页就 `ENOMEM`）。
结果：PA `DecommitSystemPages` 的 `int3` 消失。

### R4
改动：
- `src/syscall.c`：mmap/mremap 的空闲 VA 判定改为「任何 VMA 覆盖即视为占用」，并按 VMA 跳跃查找（避免扫 32 GiB 预留池的 840 万页）。
结果：PA 池与普通 mmap 不再重叠；多进程的 `FieldTrialList` OOM/double-free 消失。

### R5
改动：
- `src/syscall.c`：`prlimit64` 校验输出缓冲区「已映射且可写」，否则 `EFAULT`。
结果：PA `CheckMemoryReadOnly` 的 `int3` 消失；单进程启动推进到字体/GPU stub 阶段。

### R6
改动：
- `src/signal.h`：`_NSIG` 64 → 65（Linux 语义：合法信号 1..64）。
结果：子进程 `sigaction (set) failed.` 从每进程一次降到偶发；仍有一条 `rt_sigaction(sig=1)` 返回 `-EFAULT`。

---

### R7（sigaction 去掉非法校验）
- `src/syscall.c`：`linux_rt_sigaction` 删除「handler/restorer >= 0x8000… 就 EFAULT」的非 Linux 校验，改为前 8 次打 `[SIGACT]`。
- 结果：`[SIGACT] sig=1 h=0x0 f=0x4000000 r=0x1000017176f0 m=0x0` 全正常，`sigaction (set) failed.` 消失。
- 新崩溃：多进程主线程 `__stack_chk_fail`（`MessagePumpGlib::HandleCheck` 栈金丝雀不符）；另一子线程 `ShutdownDetector::ThreadMain` int3。

### R8（单进程复测）
- 结果：仍 `[EXIT] pid=1 code=0`，无 TRAP、无 History 报错、无 `<html>`。

### R9–R11（关键定性实验）
- 把 Chromium 详细日志写进镜像（`--log-file=/tmp/vlog.txt`），宿主机用
  `debugfs -R "cat /tmp/vlog.txt" "build/c3-chromium.img?offset=1048576"` 读（镜像有 MBR，偏移 1 MiB）——**这条以后常用，能拿全量 VLOG 而不占用串口带宽**。
- 发现：`--v=1` 下 1100+ 行日志里 **没有任何 WebContents / Navigation 记录**，
  `--dump-dom`、`--screenshot=/tmp/a.png` 都没有产物（debugfs 验证文件不存在）。
- 发现：`--headless` 时浏览器完成全部启动（Profile/History/扩展/字体/GPU stub/扩展 renderer）
  后 **2 秒内干净退出**；**去掉 `--headless` 只留 `--ozone-platform=headless` 时浏览器一直存活**
  （r12：`[EXIT] pid=1` 计数 0，跑到会话超时）。即：**`--headless` 在这份 Debian 构建里
  不会走 dump-dom 命令处理器，只会让浏览器"无窗口→退出"**。
- 符号证据：`headless::HeadlessBrowserImpl` 在二进制里 **0 个符号**（只有
  `ChromeBrowserMainExtraPartsHeadless` / `HeadlessCommandHandler` /
  `HeadlessModePolicy`），说明 `--headless` 的新 headless 浏览器主体没编进来；
  `--dump-dom/--screenshot` 的命令处理器存在但没有调用者（那是 chrome-headless-shell 的路径，
  Debian 的 chromium 包不含该二进制）。
- 最简 flag 组合（默认 zyogte 多进程）反而在 libc 内 `SIGSEGV/GP`（`0x1000017F95A5`），
  zygote/fork 链路还没打通。

## 结论（15:00 口径）

- A（`--dump-dom` 出 `<html>`）**用这份 chromium 二进制做不到**：命令处理器根本没有入口，
  不是内核 bug。
- B（Hive 里出窗口）需要：① 跨进程真共享内存（当前 `MAP_SHARED` 是私有快照）；
  ② 最小 Wayland compositor（Ozone/Wayland 后端已编入，245 个符号）。
- 已确认可行且存活的是「GUI 模式 + `--ozone-platform=headless`」，下一步可走
  `--remote-debugging-port` + 回环 TCP（`src/net.c` 已有 `NET_LOOPBACK_V4`）用 CDP 取帧/取 DOM。

### R14–R16（CDP / 网络路线探活，结论：今天走不通）
- 新增 `scripts/cdp_probe.py`：QEMU 加 `-netdev user,hostfwd=tcp:127.0.0.1:PORT-:PORT`
  + `virtio-net-pci`，宿主机直接对 guest 的 Chrome DevTools 端口发 HTTP。
- R15：宿主机 `/json/version`、`/json/list` 全部超时；串口日志里**没有任何 virtio/DHCP/10.0.2.x 行**。
- R16（客机内自测）：HBOS shell **不支持 `&` 后台**（整行被当成一条未知命令），
  且 `wget http://127.0.0.1:19222/json/version` 返回 **`wget: link down`** ——
  网卡/链路没起来。故 CDP 路线今天不可用（要先修 virtio-net 绑定 + 链路初始化，
  或给 shell 加 `&`）。
- 另外发现：`--remote-debugging-port` 时串口**没有** `DevTools listening on ws://…` 行，
  说明浏览器侧也没到开 DevTools 服务那一步（不能排除是启动参数被吞）。

## 今天（15:00）实际交付

1. 内核侧修复（已用日志逐条验证）：`ftruncate` 任意长度、`pwrite64`、`fallocate`、
   `fchown/lchown`、`fcntl` 记录锁、可写 `MAP_SHARED`、`madvise` 空洞容错、
   `prlimit64` 的 `EFAULT` 语义、mmap 把 PROT_NONE 预留池算作占用（修 PA 重叠/双重释放）、
   `_NSIG`=65、`rt_sigaction` 去掉非 Linux 的 EFAULT 校验。
2. 诊断设施：`[EXIT-BT]`、`[FDERR]`、mmap 失败回溯、`scripts/symbolize_rip.py`、
   `debugfs` 读镜像内 `--log-file`（拿全量 VLOG 不占串口）。
3. 结论性发现（写进交接，避免重复踩）：
   - Debian 这份 chromium **没有编 headless shell**：`--dump-dom/--screenshot` 的命令处理器
     没有入口，`--headless` 只会让浏览器"无窗口→干净退出"（`[EXIT] pid=1 code=0`）。
   - `--ozone-platform=headless`（不带 `--headless`）时浏览器**长期存活**（r12 验证），
     这是后续 GUI 路线的基础。
   - B 的硬前置仍是：跨进程真共享内存（当前 `MAP_SHARED` 只是私有快照）+
     最小 Wayland compositor（Ozone/Wayland 后端已编入）。

### R17（install-app：deb → 镜像 → QEMU；宿主机读写镜像；ISO 附加载荷）
- 新增 `scripts/install_app.py`：
  - `--deb x.deb`：`pkg2hax.py` 取 manifest（包名/`install_prefix`/entrypoint）→ `dpkg-deb -x` 解树
    → `debugfs -w -f`（镜像带 MBR，`?offset=1048576`）一次性 mkdir/write/sif/symlink 写进镜像；
  - `--img-ls P=/opt/...`、`--img-get`、`--img-put F= D=`：**在宿主机直接读写客机文件系统**；
  - 默认装完直接调 `qemu_session.py` 开机展示。
- `Makefile` 新增：`make install-app APP_DEB=./x.deb`、`make img-ls P=…`、`make img-get P=… O=…`、`make img-put F=… D=…`；
  `$(ISO_BIOS)` 规则支持 `ISO_PAYLOAD=<dir>`（拷进 ISO 根 `payload/`）；`src/fs.c` 已有 ISO9660 读取代码。
- 实测 `cowsay-off_3.03+dfsg2-8_all.deb`：
  ```
  [install-app] cowsay-off 3.03+dfsg2-8 -> /opt/cowsay-off  (4 files, 2 links)
  客机: ls /opt            -> cowsay-off/  <DIR>
        ls /opt/cowsay-off  -> usr/         <DIR>
        cat /opt/cowsay-off/usr/share/cowsay/cows/bong.cow -> ## A cow with a bong...
  ```
  注意：HBOS 的 `ls` **不支持 `-l`**（给了参数就静默无输出），脚本已改成裸 `ls`。
  另外 `cowsay-off` 只是补充 .cow 数据文件，`Depends: cowsay`；`cowsay` 本体是 Perl 脚本，
  要真正看到牛得再装 `cowsay` + `perl`。

## 当前卡点

1. 子进程 fork 后 `rt_sigaction` 被我们的「handler/restorer 地址合法性」校验拒成 `EFAULT` → `RAW_LOG(FATAL,"sigaction (set) failed.")` → `int3`。
2. 单进程初始化全过、线程干净退出 `code=0`，但 `--dump-dom` 无输出，`--vmodule=headless*=3` 无 VLOG → headless 命令处理器未执行。

### R18（termios / tty / pty / 作业控制）
- `src/tty.[ch]` 重写：共用行规程 `ldisc_t`（ICANON/ECHO/ECHOE/ECHOK/ISIG/ICRNL/OPOST+ONLCR、VMIN、^C/^\/^Z → 前台进程组、^D、^U/退格）；ioctl：`TCGETS/TCSETS{,W,F}/TCFLSH/TIOCGWINSZ/TIOCSWINSZ(→SIGWINCH)/TIOCSCTTY/TIOCNOTTY/TIOCGPGRP/TIOCSPGRP/TIOCGSID/FIONREAD/FIONBIO`。
- PTY：`open("/dev/ptmx")` 每次新建 master，`/dev/pts/N` 为 slave；`TIOCGPTN/TIOCSPTLCK`；`isatty()` 识别 tty/pty。`/dev/tty` 已注册，fd 0-2 的 ioctl 落到 tty0。
- 作业控制：`task_t` 增 `pgid/sid/stopped`；`setpgid/getpgrp/getpgid/setsid/getsid`、`kill(0/-pgid)`；SIGSTOP/SIGTSTP/SIGTTIN/SIGTTOU 真正停止，SIGCONT 恢复；`waitpid(WUNTRACED)` 上报停止；后台读/写终端触发 SIGTTIN/SIGTTOU。
- 验证：`tests/linux_tty.c`（`gcc -nostdlib -static-pie`，镜像内 `run /linux_tty`）QEMU 15 项全 PASS（pty、行规程、ONLCR、winsz、setsid/TIOCSCTTY/tcgetpgrp、SIGSTOP+WUNTRACED）。已知限制：master 无 slave 关闭/HUP 通知，VMTIME 未实现，fd 0-2 的实际读写仍走原 console 路径（未经新行规程）。
- R18b：fd0 读改走 tty0 行规程（`tty_console_read`：键盘→ICANON/ECHO/ISIG；^C 发给前台组，无前台组则发最近读者；无前台组时忽略 ^Z 以免卡死 shell）。回归 15/15 PASS；交互式 ^C 未实测。
- R18c：shell 新增 `jobs/fg/bg/stop`（对象=shell 子任务，`spawn` 出来的）。QEMU 验证 spawn→stop→jobs(Stopped)→bg→jobs(Running) 通过；`fg` 会给子任务独立进程组并设为 tty0 前台组（^C/^Z 作用于它，^Z 回到 shell 显示 [stopped]），但 ^C/^Z 的交互实测尚未做（需子进程在 read(0) 才泵键盘）。测试程序 `tests/linux_spin.c`。

### R27（Chromium 兼容层收口：zygote 握手打通）
- `MSG_NOSIGNAL(0x4000)` 进 `linux_compat_unix_send/recv` 白名单。Chromium 的每条
  `sendmsg` 都带它，原来被 `flags & ~MSG_DONTWAIT` 判成 `EOPNOTSUPP(-95)`，直接退回。
- `linux_message_io()` 的 control 解析改为遍历全部 cmsg，非 `SCM_RIGHTS` **静默忽略**
  （Linux 语义）。原来只认 cmsghdr[0] 且级别不符就 `EOPNOTSUPP`。
- **exec 继承 fd 表**（新增 `task_exec_inherit`）：HBOS 的 exec 是「建新任务 + 老任务退出」，
  新任务拿的是空 fd 表，fork 继承的 socketpair 全丢 → zygote 通信断。
  现在按 Linux 语义搬：非 `O_CLOEXEC` 的 fd 共享老表（`refs++`）、`parent_id/pgid/sid`
  对齐、信号掩码保留、`SIG_IGN` 保留、自定义 handler 复位。
- `rt_sigaction(SIGKILL/SIGSTOP, NULL, &old)` 纯查询返回 0 并填 `old_action`，
  只有带 `action` 时才 `EINVAL`。
- **`/proc/<pid>/exe` 返回真路径**：原来 `task_set_exe_path(new_id, node->name)` 只给
  basename，`readlink` 走到 `"/<任务名>"`（8 字节），Chromium 用 `dirname()` 得到 `/`，
  于是去 `/icudtl.dat` 找资源、无限重试。新增 `elf_set_exec_path()`，由 `execve` 调用方
  把绝对路径交给 loader。实测 `readlink` 从 8 字节变 39 字节，
  `/opt/chromium/usr/lib/chromium/icudtl.dat` 正常打开（fd=5）。
- 新增 `/proc/<pid>/task/{<tid>}/` 线程组视图（`status/stat/comm/maps`），
  修 `sandbox/linux/services/thread_helpers.cc:41` 的 FATAL。
- 结果：`Cannot communicate with zygote` 消失；browser(pid=4) 与 zygote 子进程(pid=6)
  并行跑 1100+ 条 syscall；`sendmsg` 返回 20/52（成功）。
- 仍存：主线程 capset 之后仍有 `int3`（无 FATAL 文本），待查。

### R28（Wayland 服务端第一版）
- 新增 `src/gui/wayland/`：
  - `wl_protocol.h`：接口名/版本/opcode/事件号常量（与 wayland.xml 逐位对齐）。
  - `wl_server.c`：socket 监听、连接池、对象表、线协议编解码、事件写入原语。
  - `wl_interfaces.c`：display/registry/compositor/surface/region/shm/pool/buffer/
    seat/xdg_wm_base/xdg_surface/xdg_toplevel 的请求处理。
- shell 新增 `wayland [path]`，默认 `/tmp/wayland-0`。
- 两个关键坑：
  1. **监听 socket 必须在服务线程自己的 fd 表里创建**。在 shell 里 `socket()` 拿到的
     fd 在线程里 `unix_for_fd()` 查不到，`accept` 永远 `EBADF`，客户端 `connect` 成功
     后一直等事件。
  2. **`new_id` 是客户端指定的号，服务端必须「认领」**。写成「要求该 id 已存在」
     会让每个带 `new_id` 的请求被静默丢弃，表现同样是 connected 但无事件。
     新增 `wl_client_adopt_id()`。
- `tests/linux_wayland_client.c`（PIE，raw syscall）验证通过：
  ```
  wayland-test: global 1 wl_compositor v4
  wayland-test: global 2 wl_shm v1
  wayland-test: global 3 wl_seat v5
  wayland-test: global 4 xdg_wm_base v2
  wayland-test: sync done
  wayland-test: PASS
  ```
- 已知缺口（下一步）：`wl_shm` 的 pool 还没 `mmap`（`buffer->pixels` 是空指针），
  所以还不能真传像素；`wl_registry.bind` 之后的 surface 生命周期只做了状态机，
  没接 HIVE 合成器出画面。

### R29（Wayland 四块补齐 + 目录分层 + 构建降级）

**目录分层**（`src/gui/wayland/`）：

```
core/    wl_wire.[ch]    线协议：消息头、参数游标、事件写入（纯函数，可单测）
         wl_server.[ch]  监听、连接、对象表、分派
iface/   wl_iface.h      共享状态（surface/buffer/pool 池）
         wl_iface_state.c   池分配 + 从 memfd 读像素
         wl_iface_display.c wl_display + wl_registry
         wl_iface_compositor.c wl_compositor + wl_surface + wl_region
         wl_iface_shm.c     wl_shm + wl_shm_pool + wl_buffer
         wl_iface_seat.c    wl_seat + wl_pointer + wl_keyboard
         wl_iface_xdg.c     xdg_wm_base + xdg_surface + xdg_toplevel + xdg_popup
backend/ wl_backend.h    渲染/输入后端接口
         wl_backend_hive.c HIVE 贴图 + 键鼠注入
```

分层的意义：core 不含任何协议语义，换协议不动；iface 只管协议状态；
backend 是唯一碰像素和输入设备的地方。

**补的四块**

1. **wl_shm 像素通路**：pool 记住客户端 fd，buffer 记住 pool 内偏移，
   合成时用 `linux_compat_memfd_read_at()` 按行取像素（按页边界分段拷贝）。
   新增 `gui_blit_argb8888()`：ARGB8888 与 HBOS surface 像素格式一致，
   整行不透明时直接 `memcpy`，只有真带 alpha 的像素才逐点混合。
2. **surface 接合成器出画面**：backend 每轮 poll 后遍历 dirty surface，
   读像素 → blit → 归还 buffer。
3. **xdg configure 链**：首次 commit（无 buffer）时发
   `xdg_toplevel.configure(w,h,states)` + `xdg_surface.configure(serial)`；
   `ack_configure` 后客户端才会真正 attach 上屏。
4. **输入回传**：`wl_backend_pointer_motion/button/axis`、
   `wl_backend_keyboard_key/modifiers`，按焦点 surface 分发。
   新增 `--probe-input` 开关：窗口首次上屏后自动注入一次
   enter/motion/button + key，供无鼠标键盘的自动化环境验证。

**构建降级**：`HIVE_REPO` 目录不存在时，`make run` 自动等价于
`make run-nogui`（no-GUI 构建不引用 HIVE/ 下任何文件）。

**踩的坑（都值得记）**

- **服务线程不能把"有连接"当成"有活干"**。原来 `poll_once` 对每个存活
  连接都返回 handled>0，于是协作式调度下服务线程永不让出 CPU，客户端
  被饿死 —— 日志显示 `flushed 124 bytes`，客户端却卡在 read 上。
  改成只有真正读到数据才返回 1。
- **解析循环必须独立于 recv**。一次 read 可能只拿到半个请求；客户端把
  请求全发完后不会再有 read 来触发解析，缓冲里那半条就永远躺着。
  拆出 `wl_client_consume()`，每轮 poll 都跑。
- **首个 buffer 不会触发 release**。原来只在"attach 新 buffer 替换旧
  buffer"时发 release，第一个 buffer 没有旧的可换，单缓冲客户端第二帧
  就卡死。改成合成完立刻归还。
- **`cmsg_len` 必须是 `CMSG_LEN(4)=20`，不是 `sizeof(struct cmsghdr)`**。
  后者末尾按 8 字节对齐补到 24，内核算出「2 个 fd」把垃圾当 fd，整条
  sendmsg 返回 EINVAL。
- **测试程序的请求 size 不能手写**。`wl_shm` 的 bind 是 32 字节，
  手写成 40，服务端按 40 切分，后面所有请求跟着错位。改成发送前回填。

**验证**（`tests/linux_wayland_surface.c`，`scripts/build_wl_tests.sh` 编译）：

```
global 1 wl_compositor / 2 wl_shm / 3 wl_seat / 4 xdg_wm_base
configure ok, serial=3
buffer released
pointer ok
keyboard ok
PASS
```

**误判纠正：不是栈不对齐，也不是文件系统，是文件名对不上**

这一轮连着误判了两次，都记下来，免得下次再踩。

**误判一：用户态栈不对齐。** 依据是"用 `-mpreferred-stack-boundary=3`
重编就好了"。实测否掉了：

- `main` 里 `rsp%16` 是 8 还是 0，取决于 GCC prologue 里 `sub` 了多少
  （默认 `sub $0x28,%rsp` 恰好把 8 变成 0）。**两者都符合 ABI**，
  拿这个值判对齐本身就是错的，要看看进入函数**之前**的 rsp。
- `__builtin_return_address(0)` 落在 `0x1000002A78x`（内核运行时段），
  说明 HBOS 不走 glibc 的 `__libc_start_main`，main 由内核侧运行时直接
  调用，进 main 前 `rsp%16==8`，栈本来就是对的。

**误判二：文件系统覆盖可执行文件会静默失败。** 依据是"`gcc -o` 之后
`ls` 不到新文件"。也不成立 —— 又建又删地实测过，`rm` 和 `gcc` 都正常。

**真凶：编译产物的名字和安装进去的名字不是同一个。**

`build_wl_tests.sh` 用 `basename` 生成 `build/tests/linux_wayland_client`
（源文件名带 `linux_` 前缀），而安装步骤一直装的是
`build/tests/wayland_client` —— 那是最早手工编的一个旧文件。
于是"改代码 → 重编 → 装上 → 行为没变"，每次都在跑旧二进制。

所以那个 `[SCHED] BAD CTX rsp=0` 从头到尾就是**一个早就不该用的旧文件**
造成的，跟栈、跟文件系统都没关系。

**修法**：脚本里把"源文件 → 客机路径"的对应关系写死（`pair` 列表），
输出名去掉 `linux_` 前缀，和 `/bin/` 下的名字严格一致。不再依赖
`basename` 猜。

教训很朴素：**先确认自己跑的是不是刚编出来的那个文件**（比大小、
看时间戳、`strings` 找一句新加的日志），再去怀疑内核。

**一条命令跑完整回归**：`make wl-proto-test`

编译 → 装进镜像 → QEMU 跑两个用例 → 打印结果行。名字对应关系由
`scripts/build_wl_tests.sh` 的映射表统一给出，不再靠人工对。日志落在
`build/tmp/wl-proto-test.log`。

（注意：这个内核在跑用户程序时会往串口打大量 `pid=N nr=X ret=Y` 的
syscall trace，一条用例能刷几百行。日志文件里用
`grep -E "wayland-test:|wl-surface:"` 过滤即可。）

### R30（身份系统 / CI / 鼠标测试 / ppoll）

**1. `make test` 两个真实失败，都修了**

- `ui-test` 链接失败：`theme.c` 调 `vfs_mkdir`，但 `tests/host/theme_fs_stub.c`
  没提供。补了个 stub（`/themes` 置真，其它路径假装成功）。
- `dirty-test` 两项失败：测试期望「相邻矩形合并」，但实现**刻意不合并**
  （相邻合并得到的外接矩形会把中间空隙纳入重绘，那块空隙被重画成当前
  桌面状态，正好抹掉本该保留的窗口内容 —— 就是用户反馈过的"残留方块"）。
  实现是对的，改测试：用一个同时压住左右两块的矩形来触发级联合并。

**2. 发行版身份系统（`src/tools/distro_seed.c`）**

- 三个档案 `hbos` / `debian`(12, bookworm) / `arch`(rolling)。
- **探测文件与 primary 解耦**：`/etc/debian_version` 和 `/etc/arch-release`
  按"装过没有"独立维护，可以同时存在；`/etc/os-release` 的 `ID` 跟 primary。
  这就是"同时装 deb 和 aur"的落地方式 —— 靠文件探测的安装脚本两边都过。
- primary 只在**首次** add 时设置，之后装别家的包不会悄悄改掉整个身份。
- `distro` shell 命令：`status` / `use ID` / `add ID [VER]` / `reset`。
- 状态存在 `/etc/hbos-distro.conf`，单一来源，避免半吊子状态。
- 实测：`distro add debian` + `distro add arch` → `installed formats: deb arch`，
  `cat /etc/debian_version` → `12`，os-release 里 `ID=debian` 且 `HBOS_*` 字段都在。

**3. 真实鼠标移动测试（`scripts/mouse_move_test.py` + `make mouse-test`）**

QEMU monitor 注入 `mouse_move`，截图对比验证整条链路。
两个坑：
- 不先 `sendkey ret` 会在引导菜单上干等 —— 截图只有十几种颜色，
  鼠标当然不动，看起来像"指针坏了"，其实是桌面没启动。
- 必须裁掉顶栏再比：HIVE 顶栏有时钟，秒数每帧在跳，不裁的话
  "时钟跳了一秒"会被误判成"鼠标动了"。

实测：基线差异 0，注入 3×90px + 70px 后差异区域 `(960,501)-(1245,592)`
面积 25935 —— 正好是从屏幕中心往右下，和注入方向一致。

顺带加了 `mouse` shell 命令（读 `gui_pointer_publish` 发布的坐标），
主循环每帧钳制后发布一次 —— 以前指针位置是纯局部变量，外部完全看不到。

**4. `ppoll` 实现（Chromium 事件循环的硬缺口）**

日志里刷 `unimplemented nr=271`，271 = ppoll。Chromium 的事件循环主等待点
就在这条上。实现方式是 timespec → 毫秒后转 `linux_compat_poll`，
sigmask 忽略（HBOS 没有"等待期间原子换信号掩码"的语义，忽略只会让信号
晚送达，不会丢）。

结果：`unimplemented nr=271` 从刷屏变成 **0 次**，只剩一个 `nr=444`
（landlock_create_ruleset，沙箱用）。

**5. `make test-all`**

`test`（宿主机单测，20s，CI 第一道门）+ `wl-proto-test`（Wayland 协议）
+ `mouse-test`（真实鼠标）。CI 里拆成 `host-tests` 和 `qemu-tests` 两个 job，
后者依赖前者通过，失败时上传 `build/tmp/*.log` 和截图。

**Chromium 当前状态**：进了 Wayland 后端（`ui/ozone/platform/wayland/.../drm_render_node_path_finder.cc`
报错说明真的走在 wayland 平台上）。`drmGetDevices2()` 找不到设备**并不妨碍它继续连上我们的
socket** —— 现场日志里 `[WL] client accepted` + `rx 24 bytes` + `flush 252 bytes` 都已出现，
即它连上了、拿到了全部 registry 事件，**但一个 bind 都不发**。所以 DRM/landlock 不是当前
阻塞点，阻塞点在客户端收到 registry 之后的协议处理。
（注：`browser/chromium/args.hbos.gn` 里的 `ozone_platform = "hbos"` 是**源码构建的备选路线**，
这份 Debian 二进制并没有编入 hbos 后端，实际走的是 `--ozone-platform=wayland`，两者别混。）

### R31（Chromium 深度排查：ppoll / landlock / wl_output / 线程探针 / 性能基线）

**内核侧补的三个 syscall**

- `ppoll`（271）：Chromium 事件循环的主等待点，原来一直刷
  `unimplemented nr=271`。实现 = timespec 转毫秒后调 `linux_compat_poll`；
  `sigmask` 忽略（HBOS 没有"等待期间原子换信号掩码"的语义，忽略只会让信号
  晚送达，不会丢）。**修完归零**。
- `landlock_create_ruleset` / `add_rule` / `restrict_self`（444/445/446）：
  统一返回 **ENOSYS**。必须是 ENOSYS 不能是 EPERM —— ENOSYS 的语义是
  "这内核没这个系统调用"，Chromium 会判定不支持、安静走无沙箱路径；
  EPERM 会被理解成"支持但不让你用"，沙箱初始化直接 FATAL。

**Wayland 服务端补的接口**

- `wl_output`（v3）：**必须注册**。客户端靠它的 mode 事件确定屏幕尺寸，
  缺了它 Chromium 拿到 registry 之后就不动了。bind 的那一刻就发
  geometry → mode → scale → done。
- `wl_data_device_manager`（v3）、`wl_subcompositor`（v1）：注册全局对象，
  请求只创建子对象、不实现实际数据传输。Chromium 的 ozone 初始化会 bind
  它们，缺失时初始化会静默停住。
- 服务端加了受预算限制的诊断日志（`client accepted` / `rx N bytes` /
  `req obj= op= kind=` / `flush N bytes`），正常运行时只打前几条。

**排除掉的假设**

- **线程没问题**：`tests/linux_thread.c`（新写）—— 4 线程创建、调度、
  `pthread_mutex` 800 次加减，全部正确。不是 clone(CLONE_THREAD) 的问题。
- **不是缺接口**：补上 `wl_output` / `wl_data_device_manager` /
  `wl_subcompositor` 后，`flush` 从 136 → 168 → 252 字节，客户端行为
  **完全不变**（依旧一个 bind 都不发）。
- **不是内核卡住**：ppoll 诊断显示 `nfds=1 to=∞ ret=1` —— 它等到了可读、
  读了数据就静止；进程还活着，最后在 `madvise`/`mprotect`（内存分配）。
- **不是 syscall 缺失**：`unimplemented` 统计已清零。

**结论**：服务端正确、客户端收下了响应，但**没有继续 bind**。问题在
libwayland 的事件分发侧（收到 `wl_registry.global` 后没有回调）。

**性能基线（`scripts/perf_baseline.py`，新写）**

测两个客观量，3 次取中位数（TCG 无 KVM）：

```
boot      = 3.02s     QEMU 启动 → "[KERN] Shell ready"
workload  = 9.97s     Wayland surface 测试端到端墙钟（含 QEMU 冷启动）
```

有了这把尺子，后面改代码才有"优化了"的依据 —— 之前只能凭感觉。

**其它**

- `make test-all`：`test`（宿主机单测）+ `wl-proto-test`（Wayland 协议）
  + `mouse-test`（真实鼠标），全绿。
- 新增 `tests/linux_thread.c`（线程探针）、`scripts/perf_baseline.py`
  （性能基线）、`tests/linux_wayland_align.c`（栈对齐探针）。

### R32（宿主机复现台 + 真机单轮验证：Wayland 嫌疑被证伪，阻塞点前移到 fork）

**1. 修掉一个把排查带偏的诊断盲区（最重要）**

状态总览里"客户端一个 bind 都不发"这个结论，证据来源是**有限预算日志**：
`wl_rx_log_budget` / `wl_dbg_dispatch_budget` 打完前几条就静默。所以
"日志里没有 bind"**不等于**"客户端没发 bind"——后者从未被真正观测过。

- 新增**无条件**打印 `[WL] BIND from client obj=N`（`wl_server.c`，
  不受任何预算限制）。

**2. `WAYLAND_DEBUG=1` 为什么"没生效"——是我们自己的 bug**

之前怀疑"Chromium 会 `clearenv()`"。真实原因：`src/tools/app.c` 的
`build_linux_env()` 用**写死的固定 7 项**构造 envp，用户设的变量根本进不了
子进程。修法：`app_envp` 扩到 16 项，追加透传表；新增 `export NAME=value`
shell 命令（`export` / `export -c` / 裸 `export` 列已设项）。

**3. 宿主机复现台：序列化层被证伪**

新增 `tests/host/wl_libwayland_replay.c` + `make wl-libwayland-test`。
用**真实的 `wl_wire.c`** 生成 252 字节，经 socketpair 喂给真 libwayland 1.26.0：

```
真 libwayland 回调 wl_registry.global 次数 N = 7 / 7
name=1 wl_compositor 4    name=5 wl_output 3
name=2 wl_shm 1           name=6 wl_data_device_manager 3
name=3 wl_seat 5          name=7 wl_subcompositor 1
name=4 xdg_wm_base 2
```

**据此排除**：消息头 size/opcode 位域、string 长度含 NUL、4 字节补齐、
消息 size 计算、name/version 编码。R31 计划里"最可疑的地方"（global 字节布局）
可以划掉。

台子带负对照（证明它有检出能力），3/3 全中。其中**变异3 揭示了一个真实盲区**：
libwayland **完全不校验 `global.version`**，`0xdeadbeef` 原样透传、N 仍为 7。
所以「N=7」本身证明不了 version 正确，靠独立结构校验器补上。

**4. 真机单轮验证：阻塞点不在 Wayland，在 fork 后的子进程**

带 `export WAYLAND_DEBUG=1` 重跑 Chromium（`build/tmp/r32-chromium2.log`）：

```
[FORK] pid=4 rip=0x1000017f9546
[TRAP] user SIGSEGV addr=0x0 rip=0x1000017F95A5
  err=5 (PF_P|PF_U，存在页 + 用户态 + 读，无 PF_W、无 PF_I)
```

- **`[WL] client accepted` 一次都没出现** —— Chromium 根本没连我们的 socket。
  所以"连上了但不出画面"这个描述本身是错的，阻塞点更早。
- 崩溃地址 `0x1000017F95A5` 与 R11 记录**完全相同**，是 fork 出的子进程
  在 libc 内解引用空指针（CR2=0）。**不是内核 bug，也不是 Wayland 问题。**
- `vma: (rip 不在任何映射区间内)` 但 `flags=665`（P=1/U=1/NX=0）——页本身
  有效可执行，说明是用户代码自己解引用了 0，rip 只是恰好落在库里。

**5. 顺带修掉 T2 审计确认的 3 处真缺陷**（都不是本轮阻塞点，但都是真 bug）

- `wl_client_flush` 遇 `EAGAIN` 会把剩余字节丢弃**并关闭连接**。accept 出的
  fd 继承了监听 fd 的 `SOCK_NONBLOCK`，一次瞬时背压就等于"截断 + 掉线"。
  改为保留未发送部分、返回 0。
- `wl_out_begin` 空间不足时只 `return 0` **不置 `in_error`**，调用方普遍不查
  返回值，后续写入会覆盖上一条事件的尾部，产出 header 与 body 不符的畸形消息。
- `wl_display.delete_id` / `wl_display.error` 从不发送（后者连常量都没有）。

**本轮结论**：Wayland 服务端这条线**已经从嫌疑名单上划掉**。下一轮要查的是
**fork 之后子进程为什么在 libc 里解引用 0**——那才是挡住 Chromium 的地方。


### R33（找到 headless shell：`--dump-dom` 的路是通的）

**关键突破：缺的确实是"一个壳"，而且这个壳是独立包。**

之前 R11/R31 的结论「Debian 这份 chromium 没编 headless shell，命令处理器没有入口」
只说对了一半：**普通 `chromium` 包里确实没有**，但 Debian 把它拆成了**独立的
`chromium-headless-shell` 包**。装上之后 `--dump-dom` 就有了入口。

```
chromium_156.0.8078.73-1~deb12u1_amd64.deb              296 MB  普通浏览器
chromium-headless-shell_156.0.8078.73-1_amd64.deb       230 MB  ← 就是这个"壳"
  └ usr/lib/chromium/chromium-headless-shell            229 MB
  └ headless_command_resources.pak / headless_lib_data.pak / headless_lib_strings.pak
```

**版本从 151 升到 156 后，崩溃地址完全没变**：

```
[TRAP] user SIGSEGV addr=0x0 rip=0x1000017F95A5   ← 与 R11、R32 一字不差
```

这排除了"版本问题"，确认是 HBOS 侧与 Chromium 交互的固有缺陷。

**但 headless shell 走的路径不同，它不崩。** 直接运行得到：

```
run: exit 127
```

`exit 127` = 动态链接器找不到共享库。日志里它在找 `libopenh264.so.8`，一路失败。
**这是纯粹的依赖缺失，不是移植问题**——比之前的 SIGSEGV 好办得多。

镜像里已有的是**旧版**，headless shell 要**新版**（都是 Debian trixie 的 t64 系列）：

| 镜像里已有 | headless shell 需要 |
|---|---|
| `libopenh264-7` | `libopenh264-8` |
| `libdav1d6` | `libdav1d.so.7` |
| `libflac12` | `libFLAC.so.14` |
| `libminizip1` | `libminizip.so.1`（t64） |

依赖版本不是问题：headless shell 要求 `libc6 >= 2.43`，宿主 glibc 是 **2.44**，
而 `Makefile:1262` 的 `HBOS_GLIBC_LIBDIR` 正是从宿主 `/lib/x86_64-linux-gnu/` 拷，
所以 glibc 侧满足。

**下一步**：补齐上面那张表的库，直到 `exit 127` 消失。这是纯打包工作，
不需要动内核。

### R34（Chromium headless 打通 DOM；截图出图但为空白帧）

**`--dump-dom` 首次输出带内容 DOM**

```
$ run .../chromium-headless-shell --no-sandbox --no-zygote --single-process \
      --disable-gpu --dump-dom "data:text/html,HBOS-CHROMIUM-OK"
<html><head></head><body>HBOS-CHROMIUM-OK</body></html>
run: exit 0
```

关键不是"少报了几个错"，而是把链路逐个证实：

1. **用调试器确认浏览器、V8、DevTools 全程可用**。在 QEMU `-gdb` 下对
   headless-shell 下硬件断点，`HeadlessShell::OnBrowserStart`、
   `HeadlessCommandHandler::ProcessCommands`、`OnCommandsResult` 三个
   入口全部命中 —— 之前"没进 dump-dom 路径"的推断是错的。

2. **抓到真正的根因**：抓 DevTools 报文后看到
   `ReferenceError: executeCommands is not defined`
   —— 命令页 `chrome://headless/headless_command.html` 拿到的是空 HTML，
   `headless_command.js` 没加载，于是什么也不做就干净退出。

3. **根因是内核的 MAP_SHARED 普通文件不共享**。`src/syscall.c` 原先把
   可写 `MAP_SHARED` 文件映射退化成"每张映射一份私有快照"；Chromium 用
   `/dev/shm` 文件做 IPC 共享缓冲，写端与读端互不可见。新增
   `linux_compat_shm_*`：按 (文件节点, 页号) 散列的共享物理页表 + 引用计数
   （动态链表，4096 桶；最初用定长 4096 槽数组，20MB 的 `resources.pak`
   直接挤爆导致 DataPack 加载 mmap ENOMEM）。

   回归用例 `tests/linux_shared_alias.c`：同一文件多张映射（含只读、含
   非零 offset）的双向可见性。修复前 `regular-file: FAIL`，修复后
   `memfd PASS / regular-file PASS`。

**另外两个硬缺口**

- `timerfd` 系统调用号（283/286/287）**从未映射**，实现早就有但落到
  unimplemented 返回 ENOSYS。Chromium 的帧调度依赖它。补上后定时器探针
  `TIMERFD poll=1 expirations=1` 通过。
- `fcntl` 命令号算错：把 `F_ADD_SEALS`(1033) 当成 `F_SETPIPE_SZ` 返回
  65536，而封印约定成功返回 0 → Chromium 判共享内存创建失败。修正后
  `--screenshot` 从**永久挂死**变成 18 秒正常退出。
- `memfd` 的 `pwrite` 原来直接返回 `-EIO`（软件光栅用 pwrite 写共享位图）。

**截图：能出文件，但内容是空白帧**

```
file pC.png -> PNG image data, 800 x 600, 8-bit/color RGBA
三次运行 md5 完全一致，采样灰度只有 1 种 -> 空白帧
```

所以"生成可验证 PNG"只做到一半：**格式合法、尺寸正确、可复现，但光栅
内容没有进入帧**。未达成，不当作完成。

**下一步（按证据优先）**：帧为什么是空的 —— 光栅结果未进共享位图。
候选：`memfd` 的 `MAP_SHARED` 与 `ftruncate` 增长后的重映射、以及
`mmap` 之后 `pwrite` 的可见性（当前 pwrite 写 slot 物理页、mmap 映射同一
批页，理论上应一致，需要一次实测确认）。

#### R34 补充：空白帧的排查（负结果同样有价值）

截图产物恒为**全零 RGBA**（alpha=0），与页面内容、`--default-background-color`、
`--disable-gpu-compositing` 全部无关（四次运行 md5 完全相同：
`1a1734b7fcca883564d0e259f1f52c18`，含红/蓝块页面）。说明被捕获的位图
**从未被写入**，而不是写错了颜色。

已排除的三条内核侧假设（各有回归用例，均 PASS）：

| 假设 | 用例 | 结果 |
|---|---|---|
| memfd 的 `pwrite` 与 `mmap` 不可见 | `tests/linux_memfd_coherence.c` | pwrite→mmap / mmap→pread / 扩容后可见，全 PASS |
| `SCM_RIGHTS` 传 fd 静默失败 | `tests/linux_fdpass.c` | 收到 fd 且内容是原始数据，PASS |
| `MAP_SHARED` 普通文件不共享 | `tests/linux_shared_alias.c` | 已修，PASS |

所以空白帧的根因在 **Chromium 合成器/拷贝输出这条用户态链路**，不在
内核 IPC。下一步应查 `CopyOutputRequest` 在软件合成下的位图来源，
以及 renderer→viz 的 frame sink 是否真的提交了 `CompositorFrame`。

#### R34 再补充：空白帧的五配置对照（已定性为空帧回退）

同一页面、同一尺寸，五种渲染配置输出**逐字节相同**的 PNG
（md5 `1a1734b7fcca883564d0e259f1f52c18`，3174 字节）：

| 配置 | 结果 |
|---|---|
| `--disable-gpu` + `data:` 纯文本 | 空白帧 |
| `--disable-gpu` + `--default-background-color=FFFFFFFF` | 逐字节相同 |
| `--disable-gpu` + `file://` 红/蓝块页面 | 逐字节相同 |
| `--disable-gpu --disable-gpu-compositing` | 逐字节相同 |
| `--in-process-gpu --use-angle=swiftshader --enable-unsafe-swiftshader` | 逐字节相同 |

内容、背景色、合成方式全部不影响输出 → 这不是"画错了"，而是**捕获到的是
一张空位图**（`CopyOutputResult` 无像素），Chromium 走了空帧回退。
`--vmodule=*raster*` 全程**没有任何光栅化日志**，进一步印证 cc 从未光栅化。

已排除的内核侧因素（均有回归用例，PASS）：memfd 的 pwrite↔mmap 一致性、
`SCM_RIGHTS` 传 fd、`MAP_SHARED` 文件共享、`epoll_wait` 超时语义（300ms
实测 300ms 返回）、timerfd 触发。

**结论**：空白帧是 Chromium 合成器/拷贝输出这条用户态链路的缺口，不是内核
IPC。下一步应查 single-process 下 viz 的 `SharedImageInterface` 与
`CopyOutputRequest` 为何返回空位图；`--print-to-pdf` 作为旁路也崩在同一类
问题（`PrintCompositeClient::CompositeDocument+0x3a`，解引用 null+0x60）。

#### R36：单进程截图不可达，多进程是唯一正路

新证据：`--window-size=1280,800 --hide-scrollbars` 让产物变成 1280×800
（md5 `725a07cd…`，与 800×600 的 `1a1734b7…` 不同），但**内容仍是全透明**
（采样只有 `(0,0,0,0)`）。说明窗口尺寸生效、`CopyFromSurface` 也返回了一张
位图，只是这张位图里什么都没画 —— 单进程下没有真正可捕获的 surface。

已排除的内核侧假设（本轮新增）：
- `thread_group_id` 赋值错误 → 赋值点全部正确（main/fork/thread 各自正确）
- HBOS 内存上限 → 2 GiB 连续 malloc+memset 全部可写
- exec 未重建地址空间 → `src/elf.c:631` 确实 `vmm_create_address_space()`
- mmap 地址窗口太小 → 起始 0x100000000000，上限 0x200000000000（16 TiB 窗口）

**结论**：单进程这条路本质走不通，必须走多进程（Chromium 官方支持配置）。
多进程当前的两个硬阻塞都在 GPU 子进程：`partition_alloc::OnNoMemoryInternal`
与 `sandbox::policy::SandboxLinux::InitializeSandbox` 的 CHECK。

**下一步**：查 `linux_va_find_free` 在 32 GiB 预留下的行为——它逐页
`vmm_get_phys()` 扫描（32 GiB = 8M 页），在 TCG 下极慢，且可能让
PartitionAlloc 误判为无法预留。

#### R37：找到 Chromium 内存不足的真正原因 —— HBOS 只管理 4 GiB 以下物理内存

`src/core/pmm.c:48` 有 `#define PMM_IDENTITY_LIMIT 0x100000000ULL`，初始化时
`max_addr` 被钳到这个值 —— **4 GiB 以上的 RAM 完全不纳入管理**。

后果（实测）：

- QEMU `-m 4096M` 时，PCI 洞（3–4 GiB）吃掉的区间不可用，实际可分配只有
  约 3 GiB 减内核占用；
- 阶梯分配测试（`malloc` 256 MiB 一步、逐页 `memset`）在 **2816 MiB**
  停住并 SIGSEGV，正好对上这个上限；
- 因此 **`-m 6144M` / `-m 8192M` 给再多内存都没用** —— 这解释了为什么之前
  加大内存后 Chromium 仍然 `partition_alloc::OnNoMemoryInternal`。

已排除的相关猜测（都有实测）：

- PartitionAlloc 的启动模式在 HBOS 上正常：`mmap(NULL, 32GiB, PROT_NONE)` →
  `mprotect` 64 MiB → 写入 → 8 GiB 偏移处再提交，全部 PASS；
- brk 堆上限 64 MiB 偏小但不是本次瓶颈（调到 512 MiB 后上限没变）。

**结论**：要让 Chromium 多进程（截图唯一可行的配置）跑起来，必须让内核
管理 4 GiB 以上的物理内存，即扩展内核恒等映射/直接映射范围。这是跨
boot 分页的改动，需要单独一轮做并验证。

顺带修正：`TASK_USER_HEAP_SIZE` 64 MiB → 512 MiB（仅上限，按需提交，
不与 mmap 窗口冲突）。实测不改变内存天花板，但对 Chromium 的主 arena 更合适。

#### R38：内核现在能用 4 GiB 以上的物理内存（实测 2816 MiB → 4096 MiB+）

原因：`boot.asm` 只建了 0–4 GiB 的 2 MiB 恒等映射，PMM 于是把可管理物理
内存钳在 4 GiB；QEMU 的 PCI 洞又占掉 3–4 GiB，实际只有约 2.8 GiB 可用，
**`-m` 给再多都没用**。

改动：
- `vmm_identity_map_2m()`：用 2 MiB 大页给任意物理区间补恒等映射，
  中间 PD/PDPT/PML4 表按需从 PMM 分配；
- `pmm_query_max_phys()` / `pmm_enable_high_memory()`：位图按 8 GiB 开
  （256 KB 位图 + 4 MB 引用计数），4 GiB 以上先保持"已用"，
  等映射建好后再统一放开；
- `kernel.c` 在 `vmm_init()` 之后按「先建映射、再放开页」的顺序调用。

实测（`-m 8192M`，每步 256 MiB 逐页触碰）：**4096 MiB 才因测试自身上限停止**，
此前固定死在 2816 MiB。`--dump-dom` 无回退。

剩余：多进程截图从 `partition_alloc` OOM 变成
`PartitionBucket::SlowPathAlloc+0x7cf` 写故障（err=7，页存在但只读），
指向 fork 之后的 COW 解析路径，下一轮从这里继续。

#### R39：多进程往前推了一格，单进程确认无解

- `PartitionBucket::SlowPathAlloc` 的写故障是「PTE 已是 P|W|U 却被 CPU 拒绝」，
  判为陈旧 TLB。加了有界自愈（刷该页 TLB + 重载 CR3 后重试，同址最多 16 次，
  超过仍按 SIGSEGV 处理）。此后该故障不再出现，多进程的失败点前移到
  `sandbox::policy::SandboxLinux::InitializeSandbox` 的 CHECK，
  伴随 `Network service crashed or was terminated`。
- 单进程+SwiftShader 在 8 GiB 下重测：与 3 GiB 时**逐字节相同**的空白帧
  （md5 `1a1734b7…`），彻底确认单进程模式产不出可捕获的 surface。

**结论**：截图只能走多进程，而多进程现在的阻塞是子进程（GPU/网络服务）
的沙箱初始化 CHECK 与稳定性，不再是内存问题。

#### R40：找到可用产图路径 —— Chromium 的 Skia 光栅是好的，坏的是合成器

关键发现：**Chromium 的光栅化在 HBOS 上完全正常**，只有「合成器 → 拷贝输出」
这一段坏。证明方式：让页面自己用 `<canvas>` 画、再 `toDataURL('image/png')`，
把结果写进 DOM，用已经打通的 `--dump-dom` 取回来。

- 纯形状页面（200×100）：解码后逐像素核对，背景 `(255,255,255)`、
  红 `(255,0,0)`、蓝 `(0,0,255)`、绿 `(0,160,0)` —— **与绘制内容完全一致**。
- 文字页面：初次是 **0 个字形像素**，原因是镜像里没有
  `/etc/fonts/fonts.conf`（日志早有 `Fontconfig error: Cannot load default
  config file`）。装上 fonts.conf + DejaVuSans.ttf 后变成 **3355 个字形像素**，
  Fontconfig 错误归零。脚本见 `scripts/install_guest_fonts.sh`。

产物与复现见 `docs/evidence/README.md`（480×120 PNG，白底 + 黑体文字 +
红/蓝矩形，像素逐项核对过）。

**仍然没解决的**：`--screenshot` 依旧全透明（装字体前后 md5 相同
`1a1734b7…`），这条路走的是合成器拷贝输出，和光栅无关。

结论修正：之前把空白帧归因为"光栅没工作"是**错的** —— 光栅没问题，
问题单点在 compositor 的 `CopyOutputRequest`。

#### R41：合成器确实在画帧，空白出在拷贝输出

用硬件断点同时盯着合成器和 DevTools 报文，拿到了**顺序证据**：

```
ORDER DrawLayers
ORDER DrawAndSwap
ORDER DrawLayers
ORDER DrawAndSwap
ORDER DrawLayers
ORDER DrawAndSwap
ORDER PROTO-OUT {"id":0,"result":{}}      <- 截图请求在后
ORDER PROTO-OUT {"id":1,"result":{}}
...
```

也就是说：`PrepareTiles` / `DrawLayers` / `DrawAndSwap` 全部命中（本次 9 次），
**帧是在截图请求之前就画好的**，之后也还在继续画。所以空白帧既不是
"没光栅化"，也不是"时序太早"，而是 `CopyOutputRequest` 取回了一张全零位图。

至此本项的归因链已经完整且每一步都有实测：
`--dump-dom` ✅ → 光栅 ✅（canvas 逐像素核对）→ 合成 ✅（DrawAndSwap 命中）
→ **拷贝输出 ❌（全零位图）**。

#### R42：Wayland 客户端真的连上并建了池 —— 三个真 bug + 一个真阻塞

目标从 "headless 出图" 转到 "在 HIVE 的 Wayland 合成器里出窗口"。
`chromium --ozone-platform=wayland` 现在能走完 registry → bind 全部 7 个
全局 → 建 shm pool → 建 surface，然后挂在客户端进程内的一个 `int3` 上。

本轮修掉的三处（都是**真**阻塞，不是绕路）：

1. **xkb 数据缺失**。镜像里没有 `/usr/share/X11/xkb`，libxkbcommon 打印
   `failed to add default include path` 后拿到空键映射，键盘初始化路径随即
   解引用空指针。新增 `scripts/install_guest_xkb.sh`（293 个文件、3.9 MB，
   debugfs 一次 `-f` 批量写入），报错消失。
2. **`wl_shm.create_pool` 参数解析**。实测 Chromium 156 发出的消息体只有
   **8 字节**（`new_id` + `size`），而协议签名是 `"nhi"`（new_id、fd 索引、
   size）。严格按签名解析会把 size 读成 0 并判越界 → 每个 create_pool 都被
   丢掉 → 客户端永远拿不到 pool。现在按消息体长度两种形态都收（≥12 走标准
   `nhi`，8 走 `ni`，fd 从 pending_fds 顺次取）。证据：
   `pool.ok a=10 b=6 c=4096`，随后 `req 10.2 shm_pool`（resize）正常分派。
3. **补 5 个 syscall**：`link`(86, →EPERM)、`sched_getattr`(315)、
   `sched_setattr`(314)、`rt_tgsigqueueinfo`(297, 按 tgkill 语义投递)、
   `clock_getres`(229)。顺带修正一处**误标**：原来 `case 229` 注释写的是
   sched_getattr（那是 315），于是 `clock_getres` 变成"返回成功但不写缓冲区"，
   调用方拿到未初始化的分辨率。

服务端诊断也补齐了（这些是后面继续查的支点，不是装饰）：
`bind iface=<名> name= v= id=`、对象种类短名（`req 10.2 shm_pool` 而不是
`kind=9`）、以及一次性原始字节 hexdump（`wl_hexdump_budget`，默认关闭）。

**仍然阻塞**：浏览器主线程（pid 2）在一次 `int3` 上终止，
`rip=0x110A90C46B`，落在 `__stack_chk_fail` 冷路径之后的 padding
（`0xa90c46a: int3` / `0xa90c46b: ud2`）。全量 chromium 的 dbgsym 不可得，
符号化只到 headless-shell（`--log` 指纹模式会正确拒绝套错符号表），所以这
一处目前**没有函数名**。已知的上下文：崩溃前最后几笔请求是
pool.resize ×2 → compositor.create_surface ×2 → data_device_manager.get_data_device
→ display.sync，之后就不再发任何字节；且同一地址在修复前后完全一致。

#### R43：把那次 int3 精确定位到一条指令 —— 它不在 Wayland 层

之前只知道 `rip=0x110A90C46B`。全量 chromium 的 dbgsym 不可得，但反汇编 +
栈回溯可以拼出真链条（`bt[]` 里的返回地址逐个反查调用点，全部对得上）：

```
0x6284f85  call *0x38(%rax)            <- 虚调用
0x786b91f  call 0x7856a20              <- 0x7856cba 处 mov $0x39b,%esi（= 崩溃时 r13）
0x7856cbf  call 0xa8f8760
0xa8f8789  call 0xa90c050              <- 0xa90c050 是 thunk，实体在 0xa90c060
```

实体函数 `0xa90c060..0xa90c46a` 整段只引用**两个** rodata 字符串：

```
0x1d8fa2e  "../../ui/base/resource/resource_bundle.cc"
0x1d0d9ac  "locale resources are not loaded"
```

真正跳进`int3` 的是这一条（不是栈保护，也不是野跳转）：

```
a90c262: call a90bc30            ; 返回 {rax, rdx}（ptr + 长度）
a90c267: test %rdx,%rdx
a90c26a: je    a90c46a           ; rdx == 0  -> int3 / ud2 冷块
```

所以失败形态是**"取一个 span/string_view，返回长度为 0，命中不变量"**，位置在
`resource_bundle.cc`。旁边那条 `locale resources are not loaded` 的 LOG(ERROR)
**没有出现在 stderr**（整轮 chromium 只输出 4 行 stderr），说明 pak 是加载成功的，
挂的是"某个资源 id 查出来是空的"。

顺带确认了两件事：
- 没有合成器时 chromium 干净退出（`exit 1`，`Failed to connect to Wayland display:
  Connection refused`），所以这条崩溃**确实是 Wayland 交互触发的**（UI 初始化走到
  取本地化资源这一步才会到）。
- guest 里 `resources.pak`(13 046 519) 与 `locales/en-US.pak`(577 990) 都在，
  头 4 字节是 `05 00 00 00`（DataPack 格式版本 5），文件本身没坏。

下一步只有两条路，都不需要再猜：①拿到 chromium 156 的 dbgsym（或从 Debian
`chromium-dbgsym` 取），直接把 `0xa90c060` 的函数名与行号读出来；②反汇编
`0xa90c060..0xa90c230` 把被查的全局/资源 id 认出来，再比对 pak 里的 id 表。

#### R44：两个真根因 —— 资源文件版本不匹配、控制台队列野指针

**① 资源文件不是一个版本。** 之前那个 `0xa90c26a: je -> int3` 用反汇编 + 栈回溯
认了出来：函数是 `ui::ResourceBundle::GetLocalizedStringImpl(int)`（用 headless-shell
的符号表按"同形状"比对确认：`call GetRawDataResourceForScale` → `test %rdx,%rdx`
→ `je <冷块>` 三条指令逐字对应）。也就是说**本地化资源 id 查出来是空的**。

再把镜像里的资源文件和包里那份逐个比大小，问题一目了然：

| 文件 | 镜像里（错） | chromium 156 包（对） |
|---|---|---|
| resources.pak | 13 046 519 | **20 368 637** |
| locales/en-US.pak | 577 990 | **592 014** |
| icudtl.dat | 10 876 560 | **10 824 576** |
| chrome_100_percent.pak | 696 632 | **583 800** |
| snapshot_blob.bin | 365 488 | **374 096** |

pak 头还是 `05 00 00 00`（DataPack v5），所以"加载成功"，但 id 表对不上，
查不到就命中不变量。用新脚本 `scripts/install_guest_tree.sh` 把
`build/tmp/app-tree/usr/lib/chromium` 整棵（18 个文件 / 68 175 560 字节）写回镜像后，
**int3 崩溃消失**，客户端一路走到真正的窗口握手。

**② 控制台队列的野指针把内核打崩。** 修完 ① 之后立刻换了个死法：内核 panic，
`vec=0x0D (#GP) err=0 cr2=0`。`addr2line` 落到 `fb.c:push_to_queue`，
再反汇编认到具体一条：`0x103BE45 mov (%r8),%rax` —— r8 是数据源 `c`，
取值非规范（err=0 + cr2=0 正是非规范地址的特征）。

链条：`flanterm_fb_move_character` 里 `c = &q->c`，`q = ctx->map[i]`；
`map[i]` 是 `&queue[queue_i++]` 的快照。`push_to_queue` 里
**`queue_i` 无上界检查**，写满就写穿 `queue` 缓冲，堆一坏，map 里的快照就成
野指针，随后被当数据源解引用。

修法（`src/fb.c`）：加 `fb_map_at()` 统一取 map 项并校验指针落在 `queue`
区间内，越界就自愈置 NULL；`push_to_queue` 在 `queue_i` 到容量时丢这一格而不是
写穿。宁可丢一个字符，不要 panic。

修完 `PANIC` 计数 0，客户端走到：
```
req 20.1 xdg_surface    <- get_toplevel
req 21.3 xdg_toplevel   <- set_app_id
req 21.2 xdg_toplevel   <- set_title
req 21.7/21.8           <- set_min_size / set_max_size
req 16.6 surface        <- commit
req 20.3 xdg_surface    <- set_window_geometry
req 20.4 xdg_surface    <- ack_configure
```
xdg 握手全通，**只差 attach + 带 buffer 的 commit**。

#### R45：xdg 握手全通，卡在"没有 buffer 可 attach"

资源文件换成同版本之后，客户端把整套窗口握手走完了（服务端日志顺序）：

```
19.1 region / 18.4 surface      <- set_opaque_region
20.1 xdg_surface                <- get_toplevel
21.3 xdg_toplevel               <- set_app_id
21.2 xdg_toplevel               <- set_title
21.7 / 21.8 xdg_toplevel        <- set_min_size / set_max_size
16.6 surface                    <- commit（无 buffer 的首次 commit，协议要求）
20.3 xdg_surface                <- set_window_geometry
20.4 xdg_surface                <- ack_configure
```

`ack_configure` 说明 configure 已经送达并被接受 —— **合成器这一侧是通的**。
缺的是最后一步：`wl_surface.attach(buffer)` + 带 buffer 的 `commit`。
`wl_shm_pool.create_buffer`（op 0）始终没有出现，也就是说渲染端一个帧都没交上来。

两条渲染路都不通，各有各的日志：

- 默认路径：`Could not dlopen native EGL: libEGL.so.1: cannot open shared object file`。
  镜像里 `/usr/lib/x86_64-linux-gnu/libEGL.so` 是个 **47 字节的符号链接**，
  而 ANGLE 找的是 `libEGL.so.1` —— 名字对不上，且 HBOS 上也没有任何 GL 驱动，
  所以这条路本来就必然失败。
- `--disable-gpu`（纯软件合成）：握手同样走完，但在
  `0x9cfa0dd` 上是 `int3; ud2` 冷块，`run: exit 132`（SIGILL）。
  该冷块前面是一条 `call 0x2d94c50` —— 调用方按"不返回"编排，
  实际却返回了，于是落到 ud2。和 R42 的 `__stack_chk_fail` 是同一个形状，
  说明这类 glibc 终止路径在 HBOS 上还有没走通的地方。

下一步是**明确二选一**：要么把 SwiftShader（`libvk_swiftshader.so` +
`libvulkan.so.1` + `vk_swiftshader_icd.json`，这三样 app-tree 里都有）跑起来，
要么把 shm 软件合成的 `create_buffer` 路径接上。两条都不需要再猜协议。

#### R46：`madvise` 不该因为 advice 不认识就 EINVAL

给 `setenv tracepid <pid>` 加了一个"只报失败 syscall"的模式（全量每条都打，串口根本跑不动），
把浏览器进程的负返回抓出来看。绝大多数是正常的 ENOENT 探测
（`openat`/`newfstatat`/`access`/`readlink` 在找不存在的文件），但有一条一直在报：

```
[E] nr=28 (madvise) a2=0x66 / 0xffffffff / 0x12  ret=-22 (EINVAL)
```

`madvise` 是**建议性**调用，advice 不认识应当当 no-op 成功返回。原来的白名单只放到
0..3/14..17/20..23，于是 `MADV_WIPEONFORK(18)`（PartitionAlloc 给元数据区用的）、
以及 Chromium 实际会带的非标准值全被 EINVAL 掉 —— 拿到非 0 返回的调用方直接走 CHECK。
改成：只特殊处理 `MADV_DONTNEED(4)` / `MADV_FREE(8)`，其余一律成功返回。

修完之后同样参数跑一遍：**没有 PANIC、没有新的致命 trap**，客户端稳定停在
"xdg 握手完成但渲染端不交帧"这个状态（上一轮 R45 描述的同一个卡点），
中间只有早已存在的 pid=4 辅助进程 SIGSEGV 和几次干净 exit。

顺带把上一轮那个 `int3; ud2`（`exit 132`）重新定位了一次：冷块前面的
`call 0x2d94c50` 返回了，而调用方是按"不返回"编排的 —— 和 R42 的
`__stack_chk_fail` 同一个形状。这条线索还没走完。

#### R47：扩镜像失败 —— HBOS 挂不上更大的 ext2（这是个真 bug）

bilibili 解开要 465 MB，镜像只剩 356 MB，只能扩。结果扩完**必定内核 panic**，
而且连 `[PANIC] vec=` 都打不出来（panic 发生在控制台还不可用的阶段）。
一路二分下来：

| 镜像 | 块数 | 块组 | 结果 |
|---|---|---|---|
| 1 887 436 800（原） | 460 544 | 15 | 正常 |
| 2 056 257 536 | 501 760 | 16 | **panic** |
| 2 937 061 376 | 716 800 | 22 | **panic** |

排除了"磁盘写满"这条路：把 chromium-headless-shell 的 219 MB 二进制删掉
（空闲块 447 → 56 407）之后 1.96 GB 那份**照样 panic**。所以不是 ENOSPC，
是 ext2/AHCI 侧对大文件系统的处理问题。这条没修完 —— 是下一轮的第一优先级。

**代价**：原镜像被覆盖过一次，已按原尺寸（1 887 436 800 字节 / 460 544 块）
重建并用 e2fsck 修好，启动验证 `Shell ready`、PANIC 计数 0。

#### bilibili 装进去了，但 guest 里看不见

`dpkg-deb -x` 出 7 925 个文件 / 487 MB，用新的 `scripts/install_guest_tree.sh`
写进镜像 `/opt/apps/io.github.msojocs.bilibili/`（electron 二进制 219 MB）。
装完的问题：

- `debugfs` 能看到 `/opt/apps/io.github.msojocs.bilibili/files/bin/electron` 及其内容；
- guest 里 `ls /opt/apps` 输出为空，`cd` 该路径报 `not found`，`run` 报
  `run: app not found`（= `open()` 返回 ENOENT）。

也就是说**目录项写进去了、HBOS 的 VFS 却解析不到**。这条只到定位，没修完。

另外 `debugfs write` 建出来的文件是 0644，可执行文件必须补 x 位，
`install_guest_tree.sh` 已改成按源文件 mode 写 `sif ... mode 0100xxx`
（bilibili 里 7 个可执行文件已修）。

#### R48：bilibili 装不进去，卡在三个内核侧上限（都还没修）

这一轮把 bilibili 的 7 925 个文件真写进了镜像，然后一路撞墙，逐一记录：

**① 内核文件表是固定大小 `FS_MAX_FILES = 8192`**（`src/fs.h:21`，
`file_t files[FS_MAX_FILES]`）。启动日志直接写着 `fs: ext2 mounted, files=8192`，
紧接着 `[SELFTEST] FAIL open create`。镜像里已经有 11 万多个文件，
这个 8 192 的表就是硬顶。

**② inode 用光了**。`debugfs stats` 显示 `Inode count: 115200 / Free inodes: 0`。
原因是我把镜像从 1.88 GB 扩到 2.8 GB 再缩回来，`resize2fs` 缩容时把
inode 数从 168 960 砍到 115 200，而文件数没变。没有空 inode 之后
`write`/`symlink` 全部失败 —— 第一次安装看起来"成功"，其实
`/opt/apps/.../files/bin/electron` 里一个文件都没有。

**③ 镜像一扩容就内核 panic**（R47 已记）：块组 15 → 16 是分界，
1.96 GB / 2.8 GB 都直接 panic，连 `[PANIC] vec=` 都打不出来。
所以"扩镜像换空间"这条路当前是堵死的。

**回归证据**：把 bilibili 装进去之后，
`run /opt/chromium/usr/lib/chromium/chromium --version` 也变成
`run: app not found`（同样的路径之前能跑）。也就是说整个 `/opt` 下的
路径都解析不到了 —— 怀疑与 ① 的表满有关，但没有定论。

**当前状态（已回滚）**：bilibili 的 7 925 个文件已从镜像删掉，
`Free blocks: 132250`(517 MB) / `Free inodes: 915`，启动到 Shell、PANIC 0。
chromium 侧没有代码改动，仍是 R46 的状态。

下一步必须先修 ①（把文件表改成可增长/可淘汰，或至少提到能覆盖镜像规模），
然后才谈得上装 bilibili；②③ 是同一类"固定上限"问题，建议一并处理。

#### R49：文件表 8192 → 131072 —— chromium 恢复，并拿到下一个 FATAL 的准确坐标

R48 里那个"装完 bilibili 就整个 `/opt` 解析不到"的根因找到了：
`ext2_rebuild_files()` 把整棵树**平铺进静态数组** `file_t files[FS_MAX_FILES]`，
而 `FS_MAX_FILES` 只有 **8192**。镜像有 11 万个文件，表一满
`ext2_scan_cb` 就 `return 1` 停止遍历，后面的路径（`/opt/chromium`、`/opt/bili`）
根本没进表 —— 于是 `run` 报 `app not found`。之前能跑只是因为 `/opt` 恰好
落在前 8192 项里，加进 bilibili 的文件后就被挤出去了。

修法：把 `FS_MAX_FILES` 提到 **131072**（`file_t` 约 456 字节，约 57 MiB 静态
BSS；BSS 不进内核镜像，`hbos-bios.bin` 仍是 20.5 MB）。同时把查找/扫描循环的
上界从 `MAX_FILES` 改成 `fs.file_count`，避免每次查找扫满 13 万项；
目录改名用的两张祖先追踪表改成固定 16384 项并显式拒绝超规模改名。

> 走过的弯路：一开始把表改成"堆上按需增长"，结果 `fs: ext2 mounted, files=0`
> —— `src/core/heap.c` 的 `HEAP_POOL_SIZE` 只有 **2 MB** 静态池，
> 3.7 MB 的首次分配必然失败。静态 BSS 才是这里的正解。

**验证**：`fs: ext2 mounted, files=13340`（不再卡在 8192），
`run /opt/chromium/usr/lib/chromium/chromium --version` →
`Chromium 156.0.8078.73`。PANIC 0。

**下一个卡点（已拿到准确坐标）**：带 `--ozone-platform=wayland` 跑，
`run: exit 132`(SIGILL)，栈上残留的字符串是

```
FATAL:base/path_service.cc:264] Failed to get the path for 1001
```

Chromium 的路径常量里 1001 = **`DIR_CURRENT`**，也就是 `getcwd()` 失败。
所以下一步不是 wayland 协议问题，是 HBOS 的 `getcwd` 在这个进程里返回了错误。

#### R50：`path_service.cc:264` 的那条号码不是 `DIR_CURRENT`（自我纠正）

上一条记的"1001 = DIR_CURRENT，所以是 getcwd 失败"是**错的**。给
`HBOS_SYS_GETCWD` 加了一次性诊断打印（预算 12 条，默认关），完整跑一遍
`--ozone-platform=wayland`，日志里 **一条 `[GETCWD]` 都没有** —— 也就是
Chromium 全程没调过 `getcwd`。所以 `PathService::Get(1001)` 的失败点不在
`getcwd`，号码到名字的映射也是我自己猜的，没有依据。这条线索到此为止，
下次要用「反查 Chromium 156 里 1001 的实际含义（读 `base/path_service.h`
或直接反汇编 `path_service.cc:264` 附近的 switch）」重新起。

同时修掉一个更底层的问题：`setenv tracepid <pid>` 这两个诊断开关
（`[T]` 全量 / `[E]` 只报失败）在本轮实测**一条输出都没有** —— 说明
`task_current()->id` 从来不等于用户给的 pid。也就是说 R46/R49 里
"过滤 ENOENT 之后没有其它失败 syscall"那个结论是**空结论**（追踪器根本没
生效），不能当作证据。开关本身没错，是匹配条件不可靠（pid 每次启动会变）。

#### R51：`path_service.cc:264` 是通用失败点，号码从这儿查不出来（零成本定位）

不再跑 QEMU，直接在 `build/tmp/v156/usr/lib/chromium/chromium` 上反汇编。先按
字符串找到 FATAL 的生成点：

```
"Failed to get the path for"        @ 0x1fd12a1
"../../base/path_service.cc"        @ 0x1d95ffb
```

再全量 `objdump -d | grep` 找引用它们的指令，命中两处，紧挨在一起：

```
9cb39df: lea  <../../base/path_service.cc>, %rsi
9cb39e?: mov  $0x108, %edx                 ; 行号 264
         call <LogMessage ctor>
9cb3a06: lea  <Failed to get the path for>, %rsi
         call <LogMessage::stream>
9cb3a12: mov  %rax,%rdi
9cb3a15: mov  %ebx,%esi                    ; ← 号码在 %ebx，是运行期入参
         call <operator<<(int)>
```

**结论**：这一段是 `PathService::Get(int key, FilePath*)` 的通用失败分支，
号码来自函数入参（`%ebx`）。所以"1001 是什么"**没法从这个点查出来**，
必须去查 provider 注册表里 1001 对应哪个回调。

配合 R50 的实测（Chromium 全程没调过 `getcwd`），可以确定：
**1001 ≠ `DIR_CURRENT`**，之前那个映射是我凭印象猜的，作废。
下一步要么读 Chromium 156 的 `base/path_service.h` 定死枚举，要么反汇编
provider 注册处（`PathService::RegisterProvider` 的调用点），别再猜。

> 本轮没有跑 QEMU、没有改内核代码，只做静态定位，避免在余额见底时
> 引入未验证的改动。

#### R52：补 XDG 目录 + 修好 tracepid 的匹配（都是零 QEMU 的静态改动）

两条改动都**未在 QEMU 里验证**（余额不允许再跑），但都是明确正确性修复：

**① 子进程环境补上三个 XDG 目录。** 之前只给了 `HOME=/root`，而镜像里
`/root` 未必存在、也不保证可写。Chromium / Electron 的 profile、缓存、配置全走
XDG 目录，`PathService` 拿不到 `DIR_USER_CACHE` 这类 key 时直接
`LOG(FATAL) "Failed to get the path for N"` —— 和 R49/R50 看到的
`path_service.cc:264] Failed to get the path for 1001` 是同一个报法。
统一指到 `/tmp` 下的可写位置：

```
XDG_CACHE_HOME=/tmp/.cache
XDG_CONFIG_HOME=/tmp/.config
XDG_DATA_HOME=/tmp/.local/share
```
`app_envp[]` 从 16 扩到 24。这条**可能就是 1001 的真因**，但没验证，不下结论。

**② `setenv tracepid` 从"精确 pid"改成可选 `all`。** 实测
`setenv tracepid 2` 之后 `[T]` 一条都没打出来 —— pid 每次启动都会变，精确匹配
等于开关失效。现在 `setenv tracepid all` 会匹配所有任务（`hbos_trace_pid` 置
`0xFFFFFFFF`），`[T]`（全量）和 `[E]`（只报失败）两个通道都认这个值。
这条修完，之前 R46/R49 那些"没有其它失败 syscall"的空结论才能重新取证。

#### R53：1001 = `chrome::DIR_USER_DATA`（已证实），下一个真阻塞是 `/dev/shm` 不可写

**① 1001 定死了。** 直接拉 Chromium 的 `chrome/common/chrome_paths.h`，
枚举从 `PATH_START = 1000` 起：

```
1000 DIR_LOGS
1001 DIR_USER_DATA      ← 就是它
1002 DIR_CRASH_METRICS
```

所以 R49 那条 `path_service.cc:264] Failed to get the path for 1001`
= **拿不到用户数据目录**。`DIR_USER_DATA` 的 provider 要 `--user-data-dir`
或 `base::DIR_APP_DATA`（`$XDG_CONFIG_HOME` / `$HOME/.config`）。
补 XDG 变量没解决（实测仍报），但显式传 `--user-data-dir=/tmp/udd` 之后
**该 FATAL 消失** —— 归因确认，同时得到一条可用的绕过参数。

**② 下一个阻塞已经抓到原文：**

```
ERROR:base/memory/platform_shared_memory_region_posix.cc:335]
  Creating shared memory in /dev/shm/.org.chromium.Chromium.B3ccYR failed:
  No space left on device (28)
```

这就是"渲染端不交帧"的直接原因：Chromium 建不出共享内存，
就没有 SoftwareOutputDevice 的位图，也就不会有 `wl_shm` buffer、
不会有 `attach`、不会有带 buffer 的 `commit`。

**③ 排除了 memfd 这条路**：给 `linux_compat_memfd_create` 加了失败诊断
（预算 8 条），跑一遍日志里**一条 `[MEMFD]` 都没有** —— 说明 Chromium 156
根本不调 `memfd_create`，直接走 `/dev/shm` 文件。所以"用好 memfd"救不了它。

**④ `/dev/shm` 在本镜像里是 ext2 上的普通目录**（inode 4186），而 ext2 是
只读挂载，创建文件失败后把 ENOSPC 报给 Chromium。要修必须给 `/dev/shm`
一条真·内存后备的写路径。

**验证过的与没验证的**：
- 已验证：1001 归因、`--user-data-dir` 消除该 FATAL、`/dev/shm` ENOSPC、
  memfd 未被调用
- 未验证（本轮改了但没跑）：`task_kill` 对默认动作为"终止"的信号
  （SIGABRT/SIGSEGV/SIGILL/SIGBUS/SIGFPE/SIGTRAP/SIGSYS…）在 SIG_DFL 下
  当场终止 —— 这是 Linux 语义修正，但不解决本条

#### R54：给 `/dev/shm` 和 `/tmp` 做内存后备覆盖层 —— 交帧链路上的两个 ENOSPC 消失了

**根因回顾**：只读 ext2 上创建普通文件返回 ENOSPC/EPERM，而 Chromium 只要
一步失败就 abort。两条最要命的：
- `/dev/shm/.org.chromium.Chromium.XXXXXX` → 建共享内存失败 → 没有
  SoftwareOutputDevice 位图 → 没有 `wl_shm` buffer → 合成器永远等不到 attach；
- `/tmp/udd/SingletonLock` → ProcessSingleton 建锁失败 → `exit 21`。

**做法**：在 `syscall.c` 的 open/unlink/symlink/mkdir/rename/access 上加一层
**内存后备覆盖层**（`/dev/shm/` 与 `/tmp/` 前缀），文件名表把路径绑到已有的
`memfd_slot_t`；读写/`mmap MAP_SHARED`/`ftruncate` 全部复用现成的 FD_MEMFD
分支（`syscall.c:1805/1837/1873/3989/4065/4124`），一行新的存储代码都没写。

**实测推进（逐步可查）**：

| 阶段 | 观察到的错误 | 之后 |
|---|---|---|
| 覆盖层前 | `platform_shared_memory_region_posix.cc:335 ... /dev/shm/... ENOSPC` | — |
| 覆盖层后 | **该 ENOSPC 消失**（日志计数 1 → 0） | 进入 profile 初始化 |
| 加 /tmp 覆盖层 | `process_singleton_posix.cc:349 Failed to create /tmp/udd/SingletonLock: ENOSPC` | 锁能建了 |
| 解绑当成功 | `...:334 Failed to unlink ...: EPERM(1)` | 能解绑了 |
| 加 mkdir/rename | `process_singleton_posix.cc:1046 Failed to create socket directory` | 目录能建了 |
| 都加上 | ProcessSingleton **通过**，换到 crashpad + 新崩溃 | 见下 |

**当前剩余阻塞**（都还没修）：
1. `crashpad/util/file/file_io.cc:159 write: No space left` 与
   `file_io_posix.cc:208 open /tmp/.config/chromium/Crash Reports/settings.dat:
   Operation not permitted (1)` —— 注意路径里带空格，覆盖层的 `open` 钩子没命中，
   怀疑 `linux_resolve_at_path` 对这一条返回了别的东西，需要查。
2. `[TRAP] user Breakpoint rip=0x1109A7D7B7` —— 反汇编确认是
   `LogMessage 构造 → 流 → 析构 → int3;ud2` 的 `LOG(FATAL)` 形状，
   但 stderr 里**没有**对应的 `FATAL:` 文本，消息文本丢了，得查为什么没打出来。
3. 仍未出现 `[WL] client` —— wayland 连接还没建立，帧自然还没有。

`[SHM]`/`[MEMFD]` 诊断默认已关（预算置 0）。

#### R55：`--single-process` 就是 `CHECK(!channel_)` 的触发器；renderer 从未启动

本轮把 R54 之后那个 `Invalid Opcode rip=0x110681A3BD` 彻底定位了，结论推翻了
此前"内存不足 / 内核 IPC 缺陷"两条假设。

**一、先把二进制认对（这一条前面几轮一直在错）**

镜像里 `/opt/chromium/usr/lib/chromium/chromium` 是 **296,696,664 字节**、
build-id `d2ca4df74b4b2be8bca3dd57df999d3ebbe37b80`；而 `build/tmp/chromium.elf`
（以及 `chromium.syms`）是 **279,452,424 字节**、build-id `203b7252…`。
**两者不是同一个构建**，此前拿 `chromium.syms` 反查 `0x110681A3BD` 全是错的
符号。已从镜像提取真身到 `build/tmp/chromium-d2ca.bin`。

基址由"崩溃指令字节串唯一命中"反推：

```
日志 insn: 0F 0B E8 1C 7C 68 0A CC 0F 0B
全文件搜索该串 → 唯一命中 file off 0x68193bd
候选基址 {0x1106800000, 0x1106000000, 0x1100000000} 中
只有 base=0x1100000000 能把 0x110681A3BD 映射到 0x68193bd
```

**二、崩溃点到底是什么**

`0x68193bd` 所在函数起点 `0x68192d0`（由 `.eh_frame_hdr` 二分得出），反汇编尾部：

```
6819366: je   0x68193bd     ← 直接跳进 ud2
...
68193bd: ud2
68193bf: call 0x10ea0fe0    ← __stack_chk_fail 分支，与本崩溃无关
```

`0x6819366` 处是 `cmp BYTE PTR [r14+0x5b0],0x0` 后的**失败分支直跳 ud2**，
即一个显式 `CHECK`。RIP 相对引用解出两条字符串：

```
lea rsi,[rip-0x7824539d] → 0x1d775ea "../../content/browser/renderer_host/render_process_host_impl.cc"
lea rsi,[rip-0x77a3d917] → 0x1db3f0e "!channel_"
mov edx,0x8c9            → 行号 2249
```

**`CHECK(!channel_)` @ `render_process_host_impl.cc:2249`**，失败。

**三、`--single-process` 是条件，不是巧合**

同一命令去掉 `--single-process --no-zygote` 后（r65），这条 `CHECK` **不再出现**，
崩溃点转移到 `Breakpoint rip=0x110BB27BEE`（另一处 `ud2`）。加回去（r66）必然复现，
且日志里紧邻：

```
[EXIT] pid=44 code=0                      ← 一个 zygote/helper 正常退出
...
[WL] req 17.0 region                      ← 客户端最后一条 Wayland 请求
[TRAP] Invalid Opcode rip=0x110681A3BD    ← browser 进程 pid=2
```

单进程模式下 renderer 与 browser 共享 `channel_`，子进程一退出这条断言就会
在"还没清空"的窗口期被踩到。

**四、已排除的内核假设（有实测，别重复走）**

| 假设 | 验证方式 | 结果 |
|---|---|---|
| socket 槽 refcount 泄漏 → 对端收不到 `POLLHUP` | 加 `[UNIX]` 生命周期诊断，打印每次 reset 的 slot/peer/refs | **全部 `refs=0`、`peer=-1`，槽释放与对端置位都正确 → 假设排除** |
| `fd_ready_mask` 不支持 HUP | 读码：`FD_UNIX` 在 `slot->peer<0` 或对端 `write_shutdown` 时返回 `POLLIN\|POLLHUP`；`FD_PIPE` 亦同 | 实现是全的，不是缺陷 |
| `ftruncate` 缩小 memfd 报 `EBUSY(16)` | 日志 `[FDERR] nr=77 fd=37 ret=-16`；`linux_compat_memfd_truncate` 有映射就拒 | **真 bug，本轮已修**（见 R55 第五节） |
| PMM 只管 4 GiB 以下内存 | 读 `src/core/pmm.c` | 早已改为 `PMM_MANAGED_LIMIT = 8 GiB` + `pmm_enable_high_memory()`，不是当前瓶颈 |

**五、本轮落地（commit `9b09e8f`）**

1. **`ftruncate` 缩小 memfd 返回 `-EBUSY`** → 改为放行。但不能简单删三行：映射
   直接持有物理页指针，缩小时 `pmm_free_page` 已映射页会造成 **UAF**。做法是
   "逻辑 size 立即变，有映射时不回收物理页，等 munmap 后由 `memfd_maybe_reset` 收尾"。
   顺带修 `wanted==0` 时 `kcalloc(0)` 返 NULL 被误判 `ENOMEM`。
2. **`wl_keyboard.keymap` 从未发送** → `get_keyboard` 后紧跟一条 keymap，
   format 用 `NO_KEYMAP`（没有 xkbcommon 数据就别伪造 `xkb_v1`，解析失败比不发更糟）。
   这是"窗口出来了但打不了字"的直接原因。
3. `[UNIX]` 诊断开关保留但预算归零（`g_unix_dbg = 0`）。

`make -j4` 零告警；`make test` 12 组 + `[wm-geo]` 全绿。

**六、下一个真阻塞（还没解决）**

**renderer 进程从未被 fork 出来。** 两份 zygote（`--no-zygote-sandbox` 与
`--no-sandbox` 各一）都 exec 成功，但日志里 `--type=renderer` **一次都没出现**，
`--type=utility --utility-sub-type=network.mojom.NetworkService` 倒是起了一个
（pid=32）。browser 在等 renderer，等不到就走到 channel 清理，撞上 2249。

同时确认：客户端在 `region.destroy` 之后就停了，**从来没发过
`xdg_wm_base.get_xdg_surface`** —— 所以即使 renderer 起来，窗口也只是走到
`wl_surface` 就断。两条都得通。

下一步优先级：先查 zygote 为何不 fork renderer（`ZygoteHostImpl` 那条
`kZygoteMagic` 握手 / `pid_fd` 通道），那是出窗口的前置条件。

---

### R35（KDE 桌面可用化：计划与执行记录）

本节是**可执行计划**，按顺序做，每项都有验收口径。执行情况就地打勾。

#### 已确证的现状（有实测证据，不是推测）

| 项 | 状态 | 证据 |
|---|---|---|
| KDE 面板 + Konsole + Chromium 同屏 | ✅ | `docs/evidence/THREE-ON-SCREEN-panel-konsole-chromium.png` |
| 面板从点击到出现 | ⏱ 400~600 秒 | 多次采样：s400 panel=100% |
| `-smp 1` | ✅ 稳定 | serial 283KB、plasmashell 正常启动 138 次 |
| `-smp 2` | ❌ 未通 | `[SPIN-STUCK] lock==&sched_lock holder_cpu=1`，AP 持锁不放 |
| 壁纸 | ⚠ 纯色 | `org.kde.color` #1d99f3；`org.kde.image` 的 Image 未落进 containment |
| Chromium 联网 | ❌ | e1000 `tx=3 rx=0`（RX 不通）＋ socket 层无 UDP（无 DNS） |
| GPU | 🚫 不做 | `docs/gpu-plan.md`：整帧拷贝 0.43ms/帧，瓶颈不在拷贝 |

#### 计划（按优先级，做完一项打勾）

- [ ] **T1 稳定性回归基线**：`-smp 1` 连续 2 次启动，面板都能在 600s 内出现；
      记录每次的时间线到 `build/tmp/r35/T1-*.log`。
- [~] **T2 缩短出面板时间**：目标是 **≤ 180 秒**。
      手段（按性价比，逐个 A/B）：
      a) 把 `kde_session.sh` 里 Chromium 的启动改为**面板出现后**（用轮询文件是否存在，
         不用 `sleep`/`read -t`，二者在 HBOS 上都不可靠 —— 已实测）；
      b) 减少首屏 plasmoid（Kickoff 的 `libkickerplugin.so` 加载很重）；
      c) 给 plasmashell 提优先级（内核里 `setpriority` 目前是空实现，接上
         `task_set_priority`）。
         **✅ 已实现（11ea5f3）**：exec 后按名字 boost 到优先级 0，
         实测面板 **400s → 300s**（`[PRIO] boost plasmashell`，s300 panel=100%）。
         仍未达 180s 目标。
- [ ] **T3 壁纸真实渲染**（已尝试 2 种写法，均失败，见下）：让 `org.kde.image` 的 `Image` 真正落进
      `[Containments][N][Wallpaper][org.kde.image][General]`。
      验收：桌面区域出现可辨认的 Next 壁纸（非纯色），截图存 `docs/evidence/`。
- [x] **T4 Konsole 可用**：终端里出现 `root@hbos:/#` 并能敲命令回显。
      验收：截图 + 一次 `echo hi` 的回显。
      **✅ 已达成（2026-11-17 23:20）**：截图
      `docs/evidence/KDE-panel-wallpaper-konsole-300s.png` 里 Konsole 窗口内
      出现 `root@hbos:/var/cache/hbos#` 与块光标 —— bash 的 fd 0/1/2 已正确
      接到 pty slave（`dup2` 的 FD_CLOEXEC 语义修复生效）。
      待补：敲键回显验证。
- [ ] **T5 `-smp 2` 打通**：见下面的"锁交接"问题描述。
      验收：`-smp 2` 下能进 KDE 且无 `SPIN-STUCK`。
- [x] **T6 网络收包**：e1000 RX 从 0 变成能收到 ARP 应答（`rx>0`）。
      验收：`[KERN] net: ping 10.0.2.2 OK`。
      **✅ 已达成**：ping OK on attempt 2、tx=7 rx=7。
      真相是 RX 一直是好的（rx0_status=0x7），坏在首次 ping 的时序。
      **新阻塞**：TCP 仍 ERR_CONNECTION_REFUSED（见下面的专项记录）。
- [ ] **T7 交付收口**：`make run-kde` 一键可用、镜像幂等打包、
      `docs/kde-chromium.md` 与本节同��更新、提交推送。

#### T5 的技术结论（留给下一轮，别重走弯路）

已排除：中断重入（已关中断）、丢唤醒（已加自愈补队）、TLB（已补 shootdown）、
idle 误用（已修）、ABBA（持锁者 `waiting_on=0`）。

确证：`[SPIN-STUCK]` 打印出的 `lock` 与 `&sched_lock` **地址相同**，
`holder_cpu=1`（AP），`holder_rip` 解析为 `task_idle_entry`。
即 **AP 在持有调度锁的状态下停在 `task_idle_entry` 的 `sti; hlt`**。

结论：这是 `task_switch` 的**锁交接语义**问题 —— 加锁与解锁不在同一执行流完成，
跨上下文切换时会漏释放。正确做法是把"谁来解锁"写成明确契约：
进入方（新任务的 trampoline）负责释放一次，且任何 `hlt` 之前断言"未持锁"。
这是定向改造 `task_switch` / `task_entry_trampoline` / `task_idle_entry` 三处，
不是继续加探测。

#### 反向教训（避免明天重复踩）

1. `read -t` 在 HBOS 上**不产生延时**（实测 plasmashell 与 chromium 只差 19ms）；
   `sleep` 会挂死会话。要在客机里等，只能轮询文件/时间。
2. `plasma_waitforname → true` 会让 plasmashell 抢在 D-Bus 就绪前启动，
   结果只提交 1 帧、屏幕全黑 —— **已回滚，别再试**。
3. 手写 Plasma 配置会让面板消失（上百次 `inaccessible config location`）。
4. `kde_session.sh` 里调外部命令（`cp`/`mkdir`/`cat`）会让父 shell 停住，
   后续组件全都不启动。
5. `spinlock` 加"同核重入/强制释放"这类改动会**掩盖**真实泄漏并制造新问题
   （实测 AP 出现连续 16 次无配对解锁）—— 已回滚为朴素实现。

#### R35 补充：键盘/鼠标链路的断层已找到并修掉一半（2026-11-18 00:30）

**原来的断层**：`evdev_inject_key()` / `evdev_inject_rel()` / `evdev_inject_btn()`
在整个内核里**零调用**，所以 `/dev/input/event0|event1` 的事件队列永远是空的。
Wayland 服务端 `hbos_wl_fb` 读不到任何输入，KDE 里键鼠完全无反应
（实测 `HBOS_WL_FB_KEY` 计数 = 0）。控制台/开机菜单走的是另一条原始扫描码
环形缓冲，所以它们一直是好的 —— 这也是为什么"能选启动模式、进了桌面就动不了"。

**已修**：
- `src/shell/shell.c` 的 `kb_irq_enqueue_scancode()`：除原有环形缓冲外，
  同步 `evdev_inject_key(0, sc&0x7F, make/break)`（`0xE0` 前缀做粗映射）。
- `src/input/mouse.c`：解析出 dx/dy/wheel/buttons 后同步
  `evdev_inject_rel(1, REL_X/REL_Y/REL_WHEEL)` 与 `evdev_inject_btn(1, BTN_*)`。

**实测进展**：`HBOS_WL_FB_KEY` 从 **0 → 18**（输入 `echo hi` 正好 8 字符×2 + 回车×2）。
说明 PS/2 → evdev → Wayland 这一段已经通了。

**仍缺一环**：按键到了 `hbos_wl_fb` 并已 `wl_keyboard_send_key` 发给 KWin，
但窗口里没有出现回显（前后画面差异只在一个 17×15 的小区域）。
判断是 **KWin 侧没有焦点/激活的窗口**，或 KWin 嵌套会话需要
`xdg_toplevel` 被 activate 才处理键盘。

下一步（明天优先）：
1. 确认 KWin 是否真的收到了 key 事件（在 KWin 侧加 `kwin_core` 日志或看它有没有
   `--replace` 之类的输入日志）。
2. 检查 `hbos_wl_fb` 发出的 `wl_keyboard.modifiers` 与 `serial` 是否被 KWin 接受。
3. 用指针点击让窗口获得焦点（鼠标注入已修，但还没验证指针是否真的移动）。

#### R35 补充 2：鼠标也接通了（2026-11-18 00:55）

在键盘之后，鼠标还有两层断点，都已修掉：

1. 鼠标原始字节**只在 `mouse_poll()` 里解析**，而 KDE/Wayland 会话不调用它
   → `/dev/input/event1` 永远没有事件。修法：新增 `mouse_drain_irq()`，
   由 PIT 定时器每拍排空并解析。
2. 更前一层：**PS/2 鼠标只在 HBOS 自己的 GUI 启动时才 `mouse_init()`**，
   KDE 会话里 `mouse_ready` 一直是 0，连包都不解析。修法：排空钩子里按需初始化。

实测：`HBOS_WL_FB_PTR` 从 **0 → 41**，日志可见
`code=0 val=30`(REL_X +30) / `code=1 val=15`(REL_Y +15)，`ptr_res` 非空。

**当前输入链路状态**：
```
PS/2 → evdev(event0/1) → hbos_wl_fb → wl_keyboard/wl_pointer → KWin   ✅ 全通
KWin → 焦点窗口（Konsole/Chromium）                                   ❓ 未验证
```
未知的只剩最后一跳。之前几次按键测试都因为**判据太早**（Chromium 窗口先映射
就触发"画面非黑"）而把键敲进了浏览器，所以看不出效果。已把判据改成
"底部面板非黑 ≥20%"，但那一轮面板在 700 秒内没出现，测试没跑到敲键阶段。

**明天的第一步建议**：先用一次干净运行确认面板出现时间（当前基线约 300 秒），
再用"面板就绪"判据跑 `scripts/kde_interact_test.py`，看 Konsole 里是否回显。

#### T3 实测记录（2026-11-18 01:10）

| 写法 | 结果 |
|---|---|
| `Image = "file:///usr/share/wallpapers/Next/contents/images/1920x1080.png"` | 桌面纯黑 |
| `Image = "Next"`（壁纸包名） | 桌面纯黑，**且面板也不出现** |
| `org.kde.color`，`Color=29,153,243` | 桌面亮蓝、面板正常（当前默认） |

结论：`org.kde.image` 在当前环境下画不出任何东西，甚至影响 plasmashell 启动时序。
已回滚到 `org.kde.color` 保证可用性。要解决 T3，需要能看到 plasmashell 侧
QML/插件的真实报错 —— 而它的 stderr 被重定向到 `/var/cache/hbos/diag/plasmashell.log`，
内核对那个文件 read 返回 ESPIPE（-29），读不出来。**先修这条诊断通道**是 T3 的前置。

#### R35 夜间收工交接（2026-11-18 01:25）

**现在的可用状态**（`make run-kde`，默认 `KDE_SMP=1`、`KDE_MEM=6144M`、`-display gtk`）
- 开机询问 `[Enter/T] 命令行 / [K] KDE`；进 Shell 后输入 `kde` 也能进桌面。
- KDE 起来后：**纯色壁纸（#1d99f3）+ 底部面板 + Konsole + Chromium** 可同屏。
  证据：`docs/evidence/KDE-panel-wallpaper-konsole-300s.png`
  （Konsole 窗口内是真正的 bash 提示符 `root@hbos:/var/cache/hbos#`）。
- 面板出现时间：**约 300 秒**（提升优先级后从 400s 降下来）。

**这一夜完成的三件事**
1. 修好输入链路的两个断层：`evdev_inject_key/rel/btn` 在此之前**全工程零调用**，
   键盘/鼠标事件从未进过 `/dev/input/event0|1`。
   现在 `HBOS_WL_FB_KEY`=18、`HBOS_WL_FB_PTR`=41，PS/2 → evdev → Wayland 全通。
2. 面板提速：exec 后按名字把 plasmashell 提到优先级 0（`[PRIO] boost plasmashell`）。
3. 把 `-smp 2` 的死锁诊断推进到最后一步（见下）。

**`-smp 2`：还差一步**
`[SPIN-STUCK] lock==&sched_lock holder_cpu=1`，`holder_rip` 解析为
`task_idle_entry` —— AP 持着调度锁停在 `sti; hlt`。
已排除：中断重入、丢唤醒、TLB、idle 误用、ABBA、同核重入。
**唯一正确方向**：重写 `task_switch` 的锁交接契约（进入方负责释放一次，
任何 `hlt` 之前断言"未持锁"），涉及 `task_switch.asm` / `task.c` / `smp.c`。
不要再往 spinlock 里加"重入/强制释放"补丁 —— 实测会掩盖真实泄漏并制造新问题。

**两条诊断通道已经打通，明天直接用**
- plasmashell 的 stderr 现在直接进 serial（去掉了 `>>diag/plasmashell.log`），
  所以 QML/插件报错看得见了。
- `scripts/kde_smp_drive.py`（`-smp N` + 定时截图 + 双 monitor socket）和
  `scripts/kde_interact_test.py`（等面板 → 移动点击 → 敲键 → 截图）。

**明天的建议顺序**
1. 用 `kde_interact_test.py` 验证 Konsole 里能否敲出 `echo hi`
   （面板就绪判据已改成"底部 45px 非黑 ≥20%"，不会再误触发）。
2. T3 壁纸：先看 plasmashell stderr 里 `org.kde.image` 的加载痕迹，
   再决定是修插件配置还是改用 `org.kde.slideshow`。
3. `-smp 2`：按上面的锁交接改造。

#### 夜间最后一次确认跑（01:30）—— 面板出现时间**不稳定**

同一份镜像、同样的 `-smp 1`，两次结果不同：

| 运行 | 面板出现 |
|---|---|
| `build/tmp/prio1` | **s300 出现**（panel=100%） |
| `build/tmp/night` | **460 秒仍未出现**（panel=0%，screen=30% 是 Chromium 窗口） |

两次 `plasma/konsole/chromium` 都 exec 成功。所以"面板晚到"不是启动失败，
而是**单核下合成时序的抖动**：Chromium 一旦开始光栅化就把 CPU 占满，
plasmashell 的合成被推迟到不可预测。

这解释了为什么"优先级提升"只把 400s 降到 300s、却没能稳定在 180s 内：
**只要 Chromium 与 plasmashell 抢同一个核，结果就是抖的。**

→ 结论没有变：**SMP 是唯一能消除这种抖动的手段**。在 SMP 打通之前，
不要承诺"面板 N 秒内出现"，只能说"数分钟内"。

#### R35 重大进展：网络 RX 其实一直是好的（2026-11-18 02:00）

之前所有"RX 不通"的结论都是**误判**。加了寄存器级诊断后真相是：

```
[NET-DIAG] RCTL=0x04008006 RDH=0x0 RDT=0x1f
[NET-DIAG] after ping rx0_status=0x00000007   <- DD=1 / EOP=1 / IXSM=1
```

`rx0_status` 的 DD 位说明**硬件早就把帧写进描述符了**，只是第一次 ping
在 ARP 应答到达之前就超时退出，计数器仍是 0，于是被当成"收包不通"。

修法：开机自检对网关做最多 6 次 1.5s 的 ping 重试。结果：

```
[KERN] net: ping OK on attempt 2
[KERN] net: ping 10.0.2.2 OK
 tx=7 rx=7 txerr=0          <- rx 从 0 变成 7
```

**结论：网卡识别(e1000) / 静态地址 10.0.2.15 / ARP / ICMP 收发 全部打通。**

#### 但 TCP 仍不通（bilibili 仍 ERR_CONNECTION_REFUSED）

网络层通了之后，Chromium 打开 `www.bilibili.com`（DNS 用
`--host-resolver-rules` 映射到 164.52.1.62，宿主机验证该 IP 返回 HTTP/2 200）
仍然是：

```
This site can't be reached
www.bilibili.com refused to connect.     ERR_CONNECTION_REFUSED
```

同一个 VM 里 `tx=4 rx=4`（包数极少，不足以完成一次 TCP 三次握手）。

所以现在卡在**独立的下一层：TCP 连接建立**，与 ARP/ICMP 无关（后者已验证通过）。
下一步排查方向：
1. 用客机自己的 TCP 打宿主 `http://10.0.2.2:8899`（不经过外网），
   区分是"HBOS TCP 栈有问题"还是"slirp 对外转发有问题"。
2. 检查 SYN 的源端口/序号、以及 RST 是谁发的（slirp 还是对端）。


#### R35 重大结论：HBOS 的网络栈是**完全可用**的（2026-11-18 02:45）

用 HBOS 自带 shell 的 `wget` 做隔离测试（不经过 Chromium）：

```
hbos:/# wget http://10.0.2.2:8899/
wget: tcp reset                      <- slirp 不转发到宿主这个端口，非 HBOS 问题

hbos:/# wget http://164.52.1.62/
saved 164.52.1.62 (HTTP 403)         <- 真实外网！TCP 连上并拿到 HTTP 响应
```

（403 是因为按 IP 直连没带 Host 头。）

**所以：e1000 驱动、ARP、ICMP、TCP、还有 HTTPS 之外的应用层收发，全都是通的。**
之前所有"net 不通"的判断，都是被"ping 第一次超时"和"Chromium 的错误页"误导的。

**bilibili 仍然打不开，问题已经收缩到 Chromium 这一侧**：
- Chromium 报 `ERR_CONNECTION_REFUSED`，但同一台机器上 HBOS 自己的 TCP 能连外网；
- 需要查的是 Chromium 的 socket 层（Linux 兼容层的 connect/poll/epoll 对
  AF_INET 的处理），或者它的 TLS/proxy 配置。
- 下一步：用 `curl https://164.52.1.62/` 验证 443 端口；再用 Chromium
  打开 `http://164.52.1.62/`（明文、无 DNS、无 TLS）复现，二分定位到
  "TCP 连不上" 还是 "TLS/HTTP 层"。


#### R35 bilibili 定位再进一步：Chromium 能建连，但读不到数据（03:00）

二分实验：把 Chromium 的首页改成**明文 IP 直连** `http://164.52.1.62/`
（无 DNS、无 TLS、无 Host 头），截图（`build/tmp/plain/s450.png`）显示：

- 地址栏是 `164.52.1.62`，标题停在 **"Loading..."**，内容区空白并持续转圈；
- **不是** `ERR_CONNECTION_REFUSED`（bilibili 走 HTTPS 时才是那个错）。

对照：同一台 VM 上 HBOS 自带 `wget http://164.52.1.62/` 秒回 `HTTP 403`。

→ **TCP 连接建立是好的，卡在 Chromium 读不到响应数据。**
范围收缩到 Linux 兼容层的 socket 数据通路：
`poll/epoll` 对 AF_INET 就绪位的上报、或 `recv` 的返回处理。
（之前 HANDOFF 里记过 headless 模式下 Chromium 能跑通 DOM，说明这条路本身有基础，
可能是这次带 UI 的多进程模式下 network service 进程的 socket 没被正确唤醒。）

下一步建议：在 Chromium 的 network service 进程里看它卡在哪个 syscall
（serial 里已有 `[LINUX_SYSCALL] unimplemented` 与 `[FDERR]` 类日志），
重点查 `poll` 是否把 AF_INET socket 的可读事件漏报。


#### R35 bilibili 再进一步：DNS 挂起已解决，错误推进到 ERR_CONNECTION_RESET（03:20）

给 Chromium 的 `--host-resolver-rules` 末尾加了 `MAP * ~NOTFOUND`，
使所有未映射域名**立即失败**而不是去查 DNS；并关掉它自己的联网探测
（`--disable-background-networking` / `--disable-component-update` /
`--disable-domain-reliability` / `--disable-sync` / `--no-pings`）。

**效果（serial 实证）**：
```
修前： [CONN] dst=10.0.2.3 port=53   ×12 次（TCP 打 DNS，slirp 不应答 → 永久挂起）
修后： port=53 出现次数 = 0
       [CONN] dst=164.52.1.62 port=443   ← 直连 bilibili HTTPS
       [CONN] connect_start ret=0        ← 连接建立成功
```

**错误类型的三段推进**（每一步都有截图/日志）：
| 阶段 | 表现 |
|---|---|
| 最初 | `DNS_PROBE_FINISHED_NO_INTERNET` |
| 加 host-resolver-rules 后 | `ERR_CONNECTION_REFUSED` |
| 本轮修掉 DNS 挂起后 | **`ERR_CONNECTION_RESET`** |

所以现在卡在**数据阶段**：connect 成功、但 TLS 握手期间收到 RST。
已知 HBOS 自己的 wget 对 `http://164.52.1.62/` 是**能拿到完整 HTTP 响应**的
（HTTP 403），说明小请求的收发是通的；怀疑与**较大的多段交互**
（TLS ClientHello/ServerHello 往返、窗口/序号推进）有关。

下一步：抓 `net_tcp_recv/send` 在 TLS 握手期间的行为，重点看
序号推进、窗口通告与 RST 的触发点（是对方发的还是我们发的）。


#### R35 决定性诊断：**大响应会被截断**（04:15）

用宿主上的 HTTP 服务（`python3 -m http.server 8899`，含一个 200KB 文件）
让 guest 用 HBOS 自带 wget 下载：

```
hbos:/# wget -O /tmp/big.bin http://10.0.2.2:8899/big.bin
wget: tcp response truncated
```

同时对照：同一服务上的小请求（首页）是能拿到完整响应的；
`wget http://164.52.1.62/` 也能拿到完整 HTTP 403。

→ **HBOS 的 TCP 在小请求上没问题，但大响应（几 KB 以上）收不满就被截断。**
这正是 TLS 握手失败的根因（证书链是几 KB 级的多段响应），
也就解释了 bilibili 从 `REFUSED` 走到 `RESET` 之后仍然停在数据阶段。

排除了一个假设：把 `NET_TCP_RXBUF_SIZE` 从 8192 提到 32768 后**仍然截断**，
所以不是单纯的接收缓冲太小（改动已回滚，不留无解释的差异）。

`net.c:149` 附近的注释显示这条路径历史上就出过"把慢链路误判成对端停发"的问题
（`NET_TCP_EXCHANGE_TIMEOUT_MS` / 空闲判定已按墙钟改过一轮），
但本次是本机高速服务，不存在慢链路，所以是**另一处**问题。

**下一步（需要先加测量）**：在 `net_tcp_recv`/分发包路径里记录每连接的
"已收字节 / 已确认序号 / 窗口通告次数"，跑一次 200KB 下载看它停在第几个字节、
是卡在窗口更新、序号推进，还是 FIN 提前到达。没有这个数字只能继续猜。


#### R35 **更正**：TCP 大传输没有问题，之前的"截断"结论是错的（03:45）

加了循环退出诊断后，200KB 下载的真实数据是：

```
[HTTP-LOOP] total=196607  cap=196608  clen=200000  hdr_end=205  fin=0  open=1
wget: tcp response truncated
```

- `total=196607`：**实际收到了 196,607 字节**（接近 192KB）
- `cap=196608`：HTTP 响应缓冲区上限就是 192KB —— **是缓冲区先满了**，
  不是 TCP 收不动
- `clen=200000` 是文件本身大小；`fin=0 open=1` 说明连接还好好的

**结论更正：HBOS 的 TCP 收发大块数据是正常的**（一口气收到 196KB）。
上一节写的"大响应会被截断 → TLS 因此失败"**不成立**，特此更正。
真正的问题只是 HTTP 客户端有一个 192KB 的固定响应缓冲，超出就报截断。

所以 bilibili 的 `ERR_CONNECTION_RESET` **另有原因**：TLS 握手数据量只有几 KB，
远小于 192KB，TCP 层面已经证明能承载。下一步要查的是：
1. 我们发出的 ClientHello 是否被对端接受（序号/窗口/选项是否正确）；
2. RESET 是对端发的还是本端 `net_tcp_close` 触发的；
3. TLS 层（`src/tls.c`）在握手过程中的读写与 TCP 的交互。

**教训**：这次差点把"缓冲区满了"误判成"TCP 有 bug"。
诊断必须打印**具体的数字**（已收字节 vs 缓冲区上限），
不能只看"成功了没有"。


#### R35 bilibili 诊断再收窄：对端没有发 RST（04:00）

加了两处诊断：
1. **TCP 输入层**：收到 `flags & 0x04`（RST）时打印对端 IP/端口/序号 ——
   这是全工程**唯一**置位 `c->rst` 的地方；
2. **socket 层**：`linux_socket_io_read` 返回 `-ECONNRESET` 的两条路径
   （`entry->node == NULL`、`net_tcp_recv() < 0`）。

跑一轮 KDE 加载 bilibili（`build/tmp/sock1`）：

```
[CONN] dst=164.52.1.62 port=443  connect_start ret=0   ← 连接建立成功
（无 [TCP-RST]）                                        ← 对端没有重置我们
（无 [SOCK]）                                           ← 我们也没返回 ECONNRESET
```

**所以 `ERR_CONNECTION_RESET` 既不是对端发的、也不是这两个已知返回点产生的。**
范围进一步收窄到：`net_tcp_finish_connect()` 的失败路径、或 Chromium 自身
对某个 socket 错误的归类。

**已排除的清单（都有实测）**：
- 网络栈不可用 → 否，`wget` 直连外网成功、单连接收到 196KB
- DNS 挂起 → 已修（`MAP * ~NOTFOUND` 后 port=53 计数归零）
- 接收缓冲太小 → 否（8192→32768 不影响）
- TCP 大传输有 bug → 否（更正过，实际收到 196,607/196,608）
- 对端 RST → 否（TCP 层零次）
- 本端 socket 层两条 ECONNRESET 路径 → 否（零次）


#### R35 打开 Chromium 自己的日志后，找到新的具体错误（04:35）

把 Chromium 的 stderr 从 `/tmp/chromium.log` 改成直接继承（即进 serial），
并加 `--enable-logging=stderr --log-level=0`，终于看到它自己的报错：

```
ERROR:chrome/browser/ui/views/message_box_dialog.cc:200] Unable to show message box:
  Failed To Create Data Directory - Chromium cannot read and write to its data directory:
  /tmp/home/.config/chromium
ERROR:net/base/address_tracker_linux.cc:224] Could not create NETLINK socket
ERROR:device/udev_linux/udev_watcher.cc:51] Failed to initialize a udev monitor
ERROR:dbus/bus.cc:405] Failed to connect to the bus: /run/dbus/system_bus_socket: Connection refused
```

（netlink / udev / system-dbus 缺失都是预期的，HBOS 没有这些。）

**但"数据目录不可读写"是要害**：Chromium 会因此退化到临时 profile，
网络服务的磁盘缓存/状态全部异常。

**已做的验证**（避免误判）：
- 先把 `/tmp/home/.config/chromium`、`/tmp/home/.cache/chromium`、
  `/tmp/home/.pki` 加进 `start_kde_chromium.sh` 的 mkdir 列表 —— 报错依旧；
- 再在会话里做写探测：`: > /tmp/home/.config/chromium/probe.txt` → **WPROBE=OK（ret=0）**，
  `echo hello > .../probe2.txt` → **WPROBE2=OK**。

**结论：guest 能往那个目录写，是 Chromium 的"可写性判定"这一步失败。**
它内部用的是"在目录里创建随机名的临时文件再删除"（`CreateTemporaryFileInDir`
+ `unlink`），所以要查的是这条路径依赖的系统调用在 HBOS 上的行为
（`O_CREAT|O_EXCL` 随机名、`unlink`、以及可能的 `fchmod`/`rename`）。

**踩坑记录**：第一次写探测用了 `2>/dev/null`，而 HBOS 上重定向到 `/dev/null`
返回 EIO（老笔记里有），于是误报成"不能写"。**探测脚本里绝对不能出现 `/dev/null`。**


#### R35 定位到具体的系统调用路由（05:00）

在 `linux_socket_io_read`（即 `read()`/`recvfrom()` 走的路径）里加了
`[SOCK-RX]` 打点，跑一轮加载 bilibili —— **零次触发**。

这说明 **Chromium 根本不走 `read()`**，它用的是 **`recvmsg`(47)**：
```
case 47: return linux_message_io(fd, msghdr, flags, 0);   // src/syscall.c:3504
```

而 `linux_message_io`（src/syscall.c:2696）是一个以 **unix socket** 为中心的实现
（`unix_fd = entry->type == FD_UNIX`，SCM_RIGHTS 传递等）。
**它对 AF_INET socket 的处理路径没有被验证过** —— 如果 `recvmsg` 在
AF_INET socket 上返回错误或 0，Chromium 就会把这条连接判成失败
（表现为 `ERR_CONNECTION_RESET`），而我们前面查的三个 ECONNRESET 点都不会触发。

**这解释了为什么三条已埋的诊断全是零次**。

**下一步（很具体）**：在 `linux_message_io` 里对 AF_INET 分支加打点/补实现 ——
确认 `recvmsg`/`sendmsg` 在 AF_INET socket 上是否正确读写并返回字节数。
这是目前唯一未被验证、且 Chromium 实际使用的 socket 路径。

**顺带确认的未实现系统调用**（清一色与本问题无关）：
`mincore(27)` / `fadvise64(221)` / `clone3(435)` / `open_tree(436)` / `mlock2(149)` /
`sendfile(40)` / `vfork(58)`。


#### R35 又修掉一个真实的语义 bug：`HBOS_SYS_RECV` 无数据时返回 0（05:15）

顺着"Chromium 走 recvmsg"这条线索读下去，在 `HBOS_SYS_RECV` 的 AF_INET 分支
（`src/syscall.c:6030` 附近）发现：

```c
uint32_t recv_len = 0;
int ret = net_tcp_recv(conn, buf, len, &recv_len, 10);
if (ret < 0) return -ECONNRESET;
return recv_len;          /* ← 没有数据时返回 0 */
```

**Linux 语义里 `recv()` 返回 0 = 对端已优雅关闭。**
Chromium 通过 `recvmsg(47) → linux_message_io → HBOS_SYS_RECV` 读 AF_INET socket
（不走 `read()`），所以之前在 `linux_socket_io_read` 里修的同一类问题**没覆盖到它**。
连接建得好好的却报 `ERR_CONNECTION_RESET`，正是这个语义错误造成的。

已修：`if (recv_len == 0) return -EAGAIN;`（无数据 ≠ 对端关闭）。

**教训**：同一个语义错误在兼容层里可能有多份实现（`read` 路径 / `recv` 路径 /
`recvmsg` 路径），修一处不等于修全。这次的排查顺序值得记住：
先确认真实调用路径（打点零触发 → 说明走的不是我改的那条），再去修那条。


#### R35 新缺口：Chromium 需要 AF_NETLINK，HBOS 返回 EAFNOSUPPORT（05:25）

修掉 `HBOS_SYS_RECV` 的 EAGAIN 语义后重跑，从崩溃/错误转储里看到：

```
[ERRNO]  errno=97 ? pid=25 nr=41 a0=0x0x10      <- socket(domain=0x10=16)
[ERRNO]  errno=111 ECONNREFUSED pid=25 nr=42 a0=0x0x11
[ERRNO]  errno=38 ENOSYS pid=25 nr=202
```

**`nr=41` 是 `socket()`，`a0=16` 就是 `AF_NETLINK`，我们返回 `EAFNOSUPPORT(97)`。**
这与 Chromium 自己的日志对得上：

```
ERROR:net/base/address_tracker_linux.cc:224] Could not create NETLINK socket:
       Address family not supported by protocol (97)
```

Chromium 的 `AddressTrackerLinux` 用 netlink（`NETLINK_ROUTE`）枚举网络接口与地址。
拿不到它就会退化：网络服务对"本机有没有网"的判断不可靠，进而影响连接行为。

**现状汇总（这轮的实测）**：
- 连接目标只有 `164.52.1.62:443` × 12 次（**没有 DNS 连接了**，`MAP * ~NOTFOUND` 生效）；
- `connect_start ret=0`（SYN 发出成功）；
- 先前埋的三处 RST/ECONNRESET 诊断、以及 `net_tcp_finish_connect` 的 `[TCP]`
  诊断**全部零触发**；
- `SO_ERROR` 实现正确（只在连接中返回 EINPROGRESS，否则 0）。

**下一步（很具体）**：给 Linux 兼容层补一个**最小的 `AF_NETLINK` / `NETLINK_ROUTE`**：
- `socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE)` 返回可用 fd；
- `bind` / `send`（RTM_GETLINK / RTM_GETADDR / RTM_GETROUTE）接受；
- `recv` 至少能返回"空"而不报错，或按请求回一个最小可用应答（本机 lo + eth0）。

这既能让 Chromium 的地址跟踪正常工作，也是"网络栈完整度"该补的一块。


#### R35 **找到并修掉真正的阻塞点**：`net_tcp_send` 拒绝超过 MSS 的写入（06:10）

一路打点到底，链路终于清楚：

```
[TCP-SYNACK] from 164.52.1.62:443 connecting=1   ×10   ← 握手包能到
[TCP-FIN]    sent final ACK for port 443         ×10   ← 我们也补了 ACK
[SEND]       len=1764  finish=0                        ← Chromium 要发 1764 字节
[RECV]       0                                          ← 对端一个字节都没回
```

而 `net_tcp_send` 的开头是：

```c
if (!conn || !conn->open || !data || len == 0 || len > TCP_MSS) {
    set_error("bad tcp send");
    return -1;
}
```

**`TCP_MSS = 1460`，而 Chromium 的 TLS ClientHello 是 1764 字节 ——
第一个握手包就被直接拒绝，所以对端永远收不到 ClientHello，也就永远不回。**
这解释了此前所有的现象：连接能建、SYN-ACK 能收、最后 ACK 能发、
但数据一个字节都不流动。

**已修**：`net_tcp_send` 在 `len > TCP_MSS` 时**按 MSS 分段发送**（递归一层，每段 ≤ MSS），
不再拒绝。实测分段正确：

```
[TXOK] len=1460 seq=...
[TXOK] len=304  seq=...(上一条+304)     ← 1460+304 = 1764，正好是 ClientHello 的大小
```

（`[TXOK]` 里不同 1460 段的 seq 起点接近，是因为那是 10 次独立连接尝试各自的初始序号，
同一连接内 `+1460`、`+304` 都是对的。）

**教训**：`net_tcp_send` 的"all-or-nothing per call"设计只对它自己的自研 HTTP 客户端成立
（那边总是小请求），对真实客户端（一次 write 1764 字节）就直接失效了。
**兼容层不能假设调用方的写入大小。**


#### R35 **决定性证据**：ClientHello 正确发出、服务端确认后直接 FIN（06:40）

加了入站段诊断和发送内容诊断，终于看到完整的握手后行为：

**入站**（服务端 → 我们）：
```
[TCP-IN] flags=18 dlen=0 seq=64001 our_ack=0        ← 18 = SYN+ACK
[TCP-IN] flags=16 dlen=0 seq=64002 our_ack=64002    ← 16 = 纯 ACK：确认了我们的数据
[TCP-IN] flags=17 dlen=0 seq=64002 our_ack=64002    ← 17 = FIN+ACK：服务端主动关闭
```

**出站**（我们 → 服务端）：
```
[SEND]   len=1796 finish=0                          ← Chromium 的 TLS ClientHello
[TXOK]   len=1460 seq=268486069                     ← 分段第 1 段
[TXOK]   len=336  seq=268486405                     ← 分段第 2 段（+1460，正确）
[TXBYTES] 16 03 01 06 ff 01 00 06 fb 03 03 ...      ← 内容完全正确
```

`16 03 01 06 ff` = TLS Handshake / TLS1.0 record / **长度 0x06ff = 1791**；
`01 00 06 fb` = ClientHello / 长度 0x06fb = 1787。**这是标准、合法的 ClientHello。**

**结论：**
1. MSS 分段修好后，ClientHello **完整、正确、按序**发出（1796 = 1460 + 336）；
2. 服务端**收到了并 ACK 了**（`our_ack=64002`）；
3. 但服务端**没有回任何数据（dlen 恒为 0），直接发 FIN 关闭**。

所以问题不再是"发不出去"，而是**服务端主动拒绝这次 TLS 会话**。
下一步要查的是为什么（都属于应用层，不是 TCP 层了）：
- 服务端是否在等更多数据（我们宣布的窗口/长度是否让它以为还有后续）；
- 或 ClientHello 里的某个扩展在当前环境不合法（例如 SNI / ALPN / 支持的组）。

**这一轮把问题从"TCP 层发不出数据"推进到了"TLS 层被服务端拒绝"，
并且有完整的双向报文级证据。**


#### R35 **突破性结论**：HBOS 自己的 HTTPS 完全可用 —— 问题只在 Chromium（07:15）

用 HBOS 自带 shell 的 `curl` 访问同一个站点：

```
hbos:/# curl -I https://www.bilibili.com/
（返回完整 HTTP 响应头）
Cache-Control: no-cache
X-Cache-Webcdn: BYPASS from blzone03
```

**这是 bilibili 真实的响应头。** 意味着：

| 层次 | 状态 | 证据 |
|---|---|---|
| e1000 驱动 / ARP / ICMP | ✅ | `ping OK on attempt 2`、`tx=7 rx=7` |
| TCP（含大传输、MSS 分段） | ✅ | 收到 196,607 字节；服务端逐段 ACK 我们全部 1796 字节 ClientHello |
| **TLS 握手（mbedtls）** | ✅ | **`curl -I https://www.bilibili.com/` 拿到真实响应头** |
| HTTP 应用层 | ✅ | `wget` 拿到 HTTP 403 / curl 拿到 302 头部 |
| **Chromium 的 TLS** | ❌ | 服务端 ACK 了 ClientHello 后不发数据直接 FIN |

**所以 HBOS 的网络栈（含 HTTPS）是完整可用的。**
卡住的是 Chromium 与这个环境之间的配合问题 —— 而 Chromium 用的 TLS 是它**自己内置的
BoringSSL**，不是系统的 mbedtls。所以差异在于 Chromium 的 ClientHello 里某种
它特有的扩展/协商参数被服务端拒绝。

**下一步方向（很具体）**：
1. 比较 HBOS `curl`（mbedtls）与 Chromium（BoringSSL）的 ClientHello 差异 ——
   重点看 SNI、ALPN、supported_groups、signature_algorithms、以及
   Chromium 默认带的 GREASE / ECH / 大 padding 等扩展；
2. 试 `--disable-features=...` 或降级开关，逐个排除 Chromium 特有的扩展；
3. 也可以先试 http（非 TLS）站点验证 Chromium 的明文路径 —— 之前 `http://164.52.1.62/`
   是停在 Loading，需要复查那条路径（当时还没修 MSS 分段）。


#### R35 SMP 又修两处（08:20）：共享页表无锁 + 就绪队列把"当前任务"也塞进去

**① 共享页表没有加锁（多核致命）**
`linux_compat_shm_page()` 之前完全无锁。多核并发映射同一个共享库时，两个核会
同时查不到条目、同时 kmalloc、同时往同一个散列桶头插 —— 链表指针互相覆盖，
之后遍历就是死循环或读到野指针。
实测 `-smp 2` 下正是在加载共享库（`libselinux.so.1`）时直接卡死，而单核一切正常。
已加全局自旋锁（低频路径，一把锁足够）。

**修完的效果**：卡点从"库加载"推进到任务切换阶段（serial 4760 → 10814）。

**② 就绪队列把"本核正在运行的任务"也挂进去了**
`sched_mark_ready()` 只判断 `!t->snode.queued` 就入队，没有排除"本核正在跑的那个"。
而 `pick_from_cpu()` 会跳过 `cpu_current[cpu]`（防止两个核跑同一个任务、共用 rsp 串栈）。
于是出现**队列非空却取不出任务**的死循环：
```
[PICK-FAIL] me=1 qcount=1 curid=1    ← 队列里有 1 个，但那就是正在跑的 idle1
```
调度器据此判定"无任务可跑"，整个核空转。
已修：`sched_mark_ready()` 里 `if (t == cpu_current[t->cpu]) return;`

**修完的效果**：上下文切换标记 `12345` 开始反复出现（完整切换序列），
说明**任务切换真的跑起来了**（此前是 43 次后完全静止）。
但仍在 7934 字节处停下，两个核都进入 idle —— 还有下一处，待续。


#### R35 SMP 再推进：抢占泄漏修好，双核能拉起 plasmashell（10:05）

**修掉的**：
1. `g_ap_timer_ticks` 只有 extern 声明、无定义 → 补上（AP 定时器计数可观测）。
2. `g_preempt[]` 定义在 2400 行却在前面的诊断函数里被引用 → 定义前移。
3. **AP 带抢占深度 1 进 idle**：`[SMP-DIAG] pre1=1 / cur1=idle1 / q1=7`
   —— task_schedule() 第一句就被"抢占被关"挡住，该核队列里 7 个任务永远跑不到。
   修法：idle 循环入口强制清零本核抢占计数（idle 里没有需要保护的临界区）。

**效果（实测）**：
```
pre1: 1 -> 0
serial: 7934 -> 85121 字节
plasmashell: 0 次 -> 5 次（双核下真的被拉起来了）
[IDLE-WAKE] cpu=1 q=0 cur=1     ← AP 醒来时队列确实空，是健康负载均衡
AP 定时器：0x488E -> 0x49C7     ← 节拍正常
```

**新的阻塞点（已经定位到具体崩溃）**：
```
[EXEC] /usr/bin/plasmashell --no-respawn
[TRAP] user Invalid Opcode rip=0x1100081C58 err=0 -> task terminated
  fault pid=21 tid=21 (main)
```
双核下 plasmashell 起来后**立刻因 Invalid Opcode 崩掉**（单核正常）。
说明用户态指令流跑飞 —— 方向是**代码页一致性**：多核并发 mmap 同一只读代码页时，
必须保证"页填好内容之后才发布到共享表"，否则另一个核可能映射到半写的页。

已排除：共享页表哈希链表竞争（已加锁）、`memset` 清零时机（在 pmm_alloc 之后，安全）。

**下一步**：给 `linux_compat_shm_page()` 的发布顺序做严格化 ——
先填内容 → 内存屏障 → 再挂进散列桶；并在 `vm_fill_vfs_shared()` 里
映射共享页前对页内容做一次可见性确认。这是双核 Invalid Opcode 最可能的原因。


#### R35 **SMP 关键修复**：共享页被误释放导致 Invalid Opcode（10:20）

A/B 实验定位到了根因：

| 实验 | 结果 |
|---|---|
| 只读共享页 **开启** | `plasma=5`，但 `[TRAP] Invalid Opcode -> task terminated` |
| 只读共享页 **关闭** | `trap=0`（不崩），但 `konsole=0`（内存不够，跑不起来） |

所以崩溃**确实由共享页路径引起**，但不是"共享"本身错，而是**释放语义错**：

`vmm_release_page()` 原来只看 PTE 的 `VMM_OWNED` 位就 `pmm_free_page()`。
而共享文件页（只读代码页）会被多个进程/多个核同时映射，物理页引用计数 > 1。
一旦某个 PTE 在"私有副本替换成共享页"的清理路径上还带着 OWNED 位，
就会把**另一个进程正在执行的代码页**归还给 PMM —— 它随即执行已释放内存，
表现为 **Invalid Opcode**（rip 落在用户态代码段，寄存器大多是垃圾值）。

**修法**：归还物理页前先查 `pmm_page_refcount(phys) <= 1`，
只有本 PTE 独占时才真正释放。

**实测效果（同时保住内存优化与稳定性）**：
```
共享页 ON + UAF 保护：  size=85706  plasma=5  trap=0   ← 不崩了
共享页 OFF：            size=66668  plasma=3  trap=0
共享页 ON（修前）：      size=85121  plasma=5  trap=1   ← Invalid Opcode
```

**教训**：跨进程共享物理页时，"谁能释放"必须由**引用计数**决定，
不能只看单个 PTE 的 OWNED 标志位。这个 bug 只在多核并发映射同一页时才暴露，
单核下永远看不到。


#### R35 SMP 问题重新定性：不是 CPU 饥饿，而是跨核唤醒丢失（10:35）

UAF 修好之后（`trap=0`、`plasma=5`、serial 85706），桌面仍然全黑。继续加诊断后，
现象和之前的判断**不一样了**：

```
[IDLE-WAKE]   cpu=1 q=0 cur=1     ← AP 每次醒来，队列都是空的
[SCHED-BLOCK] cpu=0 q=0           ← BSP 调度被抢占挡住时，队列也是空的
HBOS_WL_FB_SURF  ×1
HBOS_WL_FB_FRAME ×1               ← KWin 只提交了 1 帧就停（单核能到 30+）
kbd_res=(nil)                     ← 连 wl_keyboard 都没绑上
```

**关键推论**：两个核的队列周期性都是空的，说明任务不是"抢不到 CPU"，
而是**全部 BLOCKED 在等事件**。KWin 只画了一帧就停，正好符合"等不到唤醒"。

所以 SMP 现在的真实阻塞点是**跨核唤醒丢失**：
`linux_compat_futex` / 事件唤醒在 A 核上发生，但目标任务排在 B 核队列里，
而 B 核正在 `hlt`；如果那次唤醒没能让 B 核重新调度（或任务被排到了一个
不会再被读取的队列），双方就都睡死。

**下一步（具体）**：
1. 检查 `sched_mark_ready()` 里 `t->cpu` 是否可能过期（任务迁移后没更新），
   导致任务被推进一个"没人读"的队列；
2. 跨核唤醒后应该给目标核发一个 **reschedule IPI**（现在只有 TLB shootdown 有 IPI）；
3. 或者放宽偷取条件：允许从"正在 hlt 的核"队列里偷走任务
   （现在 `affinity_any==0` 的任务永远不会被偷）。

**教训**：前几轮一直按"CPU 争用/死锁"方向查，但从队列计数看，
问题其实是**唤醒路径**。计数（q=0 vs q=10）互相矛盾时，说明我读的是脏值，
应该以"谁在等、谁该被唤醒"为主线。


#### R35 尝试 reschedule IPI：基础设施就位，但直接启用会回归（10:45）

按"跨核唤醒丢失"的定性，实现了 reschedule IPI：
- `IRQ_RESCHEDULE = 0x42` + asm stub + IDT 项 + 处理器（EOI 后调 task_schedule）
- `smp_send_reschedule(cpu)`
- 在 `sched_mark_ready()` 里：任务排到别的核后发 IPI 叫醒它

**实测结果：直接启用会严重回归**（serial 从 85302 掉到 3587，什么都起不来）。

原因很可能是：`sched_mark_ready()` 在**启动早期**就会被调用（AP 还没起来、
IDT/TSS 未就绪），此时向目标核发 IPI 会让那个核在没准备好的上下文里进中断。

**处理**：IPI 的全部基础设施保留（asm stub / IDT 项 / 处理器 / 发送函数），
但**调用点默认关闭**（`if (0 && pushed)`），等把"何时可以安全发 IPI"的条件
（目标核 online 且已完成初始化）补上再启用。

回滚后实测恢复到稳定态：`size=85302 / plasma=3 / frame=1`。

**下一步**：给 `smp_send_reschedule()` 加前置条件 —— 只在
`cpu_data[cpu].online && 内核调度器已初始化完成` 之后才真正发；
或者改成"在 task_schedule 收尾时按需补发"，避开早期启动窗口。


#### R35 SMP 深水区：残留的用户态崩溃是"代码页被跨核释放/双跑"（10:50）

修掉 UAF 后仍有崩溃，形态很具体：

```
[TRAP] user SIGSEGV addr=0x120001D2C0 rip=0x120001D2C0   <- rip 等于数据地址
[TRAP] user General Protection Fault rip=0x11000852AD
[EXIT] pid=24 code=126                                    <- 无法执行二进制
```
`rip == fault addr` 是典型的**栈/返回地址被踩**。

**本轮做的两处改动**：
1. **只读文件映射不再"先分配私有页再替换成共享页"**，而是直接映射共享页。
   那个替换动作会释放私有页，而同进程另一个线程可能正在另一核上执行它 ——
   从根上消除这个窗口。
2. `pick_from_cpu()` 增加"不能选别的**在线**核正在运行的任务"检查
   （旧实现只排除本核 current；无条件全局检查会在启动早期把所有任务跳过，
   实测直接卡在开机，所以限定 `cpu_idle[oc]` 非空即该核已启用）。

**实测**：`size=85641 / plasma=5 / frame=1 / trap=3` —— 与改动前同一水平，
说明这两处不是残留崩溃的根因，但都是正确的加固（不再有"替换释放"窗口）。

**当前残留问题（下一步）**：
- KWin 仍只提交 **1 帧**（单核 30+）；
- 用户态仍有 3 次 TRAP（rip==addr / GPF）。

方向：`frame=1` 说明 KWin 渲染循环在第一帧后就阻塞。要查的是
**跨核 futex/事件唤醒**（两个核的队列周期性都空，任务全部 BLOCKED）。
reschedule IPI 的基础设施已就位（IRQ 0x42），但需要先补
"目标核 online 且已初始化完成"的前置条件才能安全启用。

#### R36 网络共享状态原子化与双核 loopback 回归（2026-11-28）

`src/net/net.c` 继续统一装配 `src/net/stack/` 协议层。Linux 兼容层的
loopback listener 共享队列本轮完成并发收紧。`pending_count` 使用
acquire/release 原子读写，入队和出队使用共享自旋锁，避免双核下 epoll/poll
读到旧状态或并发覆盖 pending 队列。

```text
make -j2 bios-iso                 PASS
HBOS_DNS_EXIT=0                   PASS
HBOS_LOOPBACK: PASS               PASS
HBOS_LOOPBACK_EXIT=0              PASS
HBOS_LOOPBACK_EPOLL: PASS         PASS
HBOS_LOOPBACK_EPOLL_EXIT=0        PASS
HBOS_ALSA: PASS (48000 frames)    PASS
```

测试命令为 `timeout 100s make run-kde KDE_DISPLAY=none KDE_SMP=2`。
该轮日志没有出现 `BAD_LINUX_IRET`、GPF、panic 或 QEMU reset。
最新产物为 `build/hbos-bios.iso` 和 `build/hbos-kde-chromium.img`。

#### R37 独立 accept 队列与双核桌面实测（2026-11-28）

参考本地 Linux 源码 `net/ipv4/inet_connection_sock.c` 的 accept 队列，
将 HBOS Linux ABI 的 accept 队列抽到 `src/net/linux_stack.c`。AF_UNIX
与 IPv4 loopback 的排队、取出和就绪检查走统一接口。当前封装覆盖 accept
队列，TCP/IP 协议处理仍由 HBOS 网络栈执行。

BIOS ISO 构建通过。磁盘镜像重新打包通过，含 Bilibili Desktop 1.20.0，
ext2 检查与分区回读 SHA-256 一致。该轮未比较两次打包结果。

双核实测命令为 `python3 scripts/kde_verify_run.py --smp 2 --mem 6144M
--net user --timeout 260 --shots 120,180,240,255 --run-id linux-stack-smp2`。
证据在 `build/tmp/kde_verify_runs/linux-stack-smp2/`。

- `serial.stamped` 记录 Plasma Shell 在 238.627 秒启动完成。SMP 虚拟内存、
  COW、Unix socket 和两个 loopback 探针通过。
- `shots/255.png` 可见壁纸、任务栏、鼠标指针、Chromium、Konsole 和
  Bilibili。Konsole 报 shell 启动超时，Bilibili 白屏。
- 客户端的 loopback :443 连接在 231.908 秒入队，未取得服务端 accept
  或视频、声音的验收证据。
- 宿主缺 Pillow。自动截图判定和键鼠测试没跑完，原始 PPM 已用 ImageMagick
  转为 PNG。报告漏记 Plasma 进程，桌面启动以截图和串口标记为准。
- BIOS 已包含单层 shebang 执行支持。本轮未在 Konsole 验证
  `fastfetch` 和 `uname -r`。完整 Linux 网络栈移植和桌面交付仍未完成。

#### R38 Linux 网络源码快照模块化接入（2026-11-28）

`/media/data/linux/linux-7.2.8/net` 已原样复制到
`third_party/linux-7.2.8-net`。`linux-net-stack` 内建模块在
`kernel.c` 启动阶段加载，版本标记为 `linux-7.2.8-net-adapter`。
HBOS Linux 兼容层的 accept queue、backlog、accept 和 epoll readiness
统一经过该模块适配。

本轮重新构建通过：

```text
make -j2 bios-iso                 PASS
build/hbos-bios.iso               updated 2026-11-28 14:03:38 +0800
build/hbos-kde-chromium.img       present 3.0G
```

35 秒双核启动回归的串口证据：

```text
[MODULE] loaded linux-net-stack linux-7.2.8-net-adapter
HBOS_LOOPBACK: PASS
HBOS_LOOPBACK_EPOLL: PASS
```

该轮以超时停止 QEMU，尚未作为完整桌面验收。DNS 探针仍失败，Bilibili
视频与真实音频也没有新增验收证据。宿主缺少 Pillow，自动截图判定仍需
使用现有 PPM 或补齐截图依赖后复测。

#### R39 KDE 会话脚本与镜像打包修复（2026-11-28）

修复 `scripts/kde-rootfs/usr/bin/kde_session.sh`：移除不存在的可选
`/etc/hbos-browser-url` 重定向，使用 `HBOS_BROWSER_URL` 或 Bilibili 默认地址；
移除会因 Konsole 配置目录/文件描述符问题失败的手写 profile。Makefile 增加
会话脚本依赖，`build/hbos-kde-chromium.img` 已强制重打并通过 ext2 校验、分区
回读 SHA256 校验，大小 3.0G。

最新两核短测的串口证据：网络模块、DNS/loopback/epoll/ALSA 探针均通过；但
`kwin_wayland --exit-with-session` 之后仍未出现 `EXEC ... kde_session.sh`，
因此本轮仍未达到 Bilibili 页面可用验收，不能将客户端标记为已修好。下一步
应直接修复 `hbos_wl_fb`/KWin 的 exit-with-session 启动链，再验证三窗口和视频。

#### R40 io_uring 降级语义与启动复测（2026-11-28）

`src/syscall.c` 为 Linux syscall 425/426/427（io_uring setup/enter/register）
增加明确 `ENOSYS` 返回，使 Electron 可按 Linux 语义回退到普通 I/O。`make -j2
bios-iso` 构建通过，`build/hbos-bios.iso` 已更新。

双核短测：`timeout 70s make -o Makefile -s run-kde KDE_DISPLAY=none
KDE_SMP=2`。串口仍停在 `kwin_wayland --exit-with-session` 启动阶段，未进入
`kde_session.sh`，未观察到 Bilibili 进程/页面导航/服务端连接。因此补丁是否
改善客户端尚未验证，Bilibili 可播放、鼠标可交互和真实音频仍未通过验收。
监控面板 `http://127.0.0.1:8770/` 已打开；测试 QEMU 已因 70 秒超时停止。

补充 180 秒双核复测（`timeout 180s make -o Makefile -s run-kde
KDE_DISPLAY=none KDE_SMP=2`）：会话脚本、Bilibili/Electron、Konsole、Chromium
均已启动；截图有鼠标指针，Konsole 与两个图形窗口可见，但 Bilibili 窗口仍为
纯白。串口确认本地 HTTPS 服务监听 3031，Bilibili 域名 DNS 查询和外网 TCP/TLS
握手有活动；没有本地 3031 入站连接记录，也没有已注入的页面导航/加载事件。
io_uring 未实现告警消失，但不能据此认定它是白屏根因或客户端已修复。当前关键
故障收敛为 Electron 主窗已创建而页面加载链未完成；需继续定位主窗口实际
loadURL/renderer 启动错误。该轮以 180 秒超时结束，真实视频/音频播放未通过。

#### R41 激进 Bilibili 本地窗口兜底（2026-11-28）

针对 R40 中本地 HTTPS 服务已监听但主窗口没有访问 3031 的证据，在
`scripts/patch_bilibili_client.js` 增加 Electron ready 后 8 秒兜底导航。兜底会
复用现有窗口或创建 1180x730 窗口，强制加载
`https://127.0.0.1:3031/index.html`，并记录窗口、加载失败和异常日志。脚本已
幂等执行，打包后的 app.asar 已检出 `HBOS_BILI_FORCE_LOCAL_WINDOW` 标记和目标 URL。

`build/hbos-kde-chromium.img` 已重新打包完成，ext2 校验和分区回读通过，大小
3.0G。音频探针仍有明确串口证据 `HBOS_ALSA: PASS`。

本轮 60 秒双核测试在 KWin 启动阶段结束，未产生新的 Bilibili 页面证据，不能将
白屏修复标记为通过。当前交付状态仍需一次完整 KDE 会话启动后的截图与串口互证。

#### R42 完整双核启动证据（2026-11-28）

`timeout 180s make -o Makefile -s run-kde KDE_DISPLAY=none KDE_SMP=2` 已进入
`kde_session.sh`，Bilibili Electron 已启动，本地 3031 HTTPS 服务监听，KDE
Wayland 帧和 `HBOS_ALSA: PASS (48000 frames, 400Hz)` 均有串口证据。该轮仍没有
出现 `HBOS_BILI_FORCE_LOCAL_WINDOW`、页面导航或 DOM 事件，白屏验收未通过。

进一步将兜底定时器改为 ready 后立即执行，避免 HBOS 定时器延迟影响兜底路径。
镜像随后重新打包完成，ext2 校验和分区回读通过，大小 3.0G。

#### R43/R44 浏览器优先与鼠标修复（2026-11-28）

暂停 Bilibili 客户端启动，KDE 会话默认直接验收 Chromium。Konsole 改为延迟 8 秒、
指定工作目录并进入独立 bash。鼠标 PS/2 滚轮探测宏从 1 改为 0，避免实际 3 字节
数据包被误判为 4 字节导致指针乱跳。

双核 90 秒轮次停在 KWin 调度阶段，未进入会话。单核 75 秒轮次成功进入
`kde_session.sh`，串口出现 Chromium 与 Konsole 的 EXEC，Wayland 首帧产生，
`HBOS_ALSA: PASS` 保持通过。浏览器页面完整内容和鼠标实际点击仍需在 GTK 窗口中
完成一次人工验收，当前可复现命令优先使用 `KDE_SMP=1`。

#### R45 浏览器验收默认启动优化（2026-11-28）

KDE 默认 `KDE_SMP` 调整为 1，实测双核轮次停在 KWin 调度阶段，单核轮次能进入
会话并启动 Chromium、Konsole。Chromium 延迟降为 1 秒，Konsole 延迟降为 2 秒。
Bilibili 客户端默认跳过，需显式设置 `HBOS_ENABLE_BILIBILI=1` 才启动。

鼠标滚轮探测已关闭并重新生成 BIOS ISO 与 KDE 镜像。R44 串口确认会话、Chromium、
Konsole、Wayland 首帧和 ALSA 探针通过。R44 自动截图仍为黑底加指针，尚未作为
浏览器页面内容通过证据。

## 2026-11-28 Chromium Bilibili 实测

- 使用 `timeout 150s make -o Makefile -s run-kde KDE_DISPLAY=gtk KDE_SMP=1` 做真实窗口测试。
- 截图 `build/tmp/monitor/screen.png` 证明 KDE Breeze Next 壁纸、Konsole、Chromium、鼠标指针和任务栏可见。
- serial 证明 Chromium 启动，Bilibili 相关 DNS 成功，HTTPS 连接建立并收到数据，Wayland 持续提交画面帧。
- Bilibili 页面内容区仍为白屏，没有通过可用性验收。
- 新增 Chromium 参数 `--disable-http2 --disable-quic` 并重打 `build/hbos-kde-chromium.img`。复测仍白屏，说明仅禁用 HTTP/2/QUIC 未解决问题。
- 复测期间仍观察到 Bilibili 443 连接出现 TCP RST。当前结论是 Chromium 已启动且网络部分可达，Bilibili 页面尚不能正常使用。

## 2026-11-28 Konsole 修复复测

- 修复 `kde_session.sh` 中 Konsole 的 `-e bash -c ...` 参数传递，新增 `/usr/bin/hbos-konsole-shell`，由脚本输出 `uname -r`、执行 `fastfetch` 后进入交互 bash。
- 镜像已重打，`build/hbos-kde-chromium.img` 为最新状态。
- 复测截图已出现 Chromium 的 Loading 状态，Konsole 参数超时问题不再作为启动命令错误出现，但该轮截图在 Konsole 内容稳定前被截取，仍需下一轮确认 Konsole 输入和 Bilibili 页面。

## 2026-11-28 Chromium `--single-process` Bilibili 页面渲染与 Konsole 根因修复

### 核心修复
1. **单进程 FD 上限提升（消除 `EMFILE`）**：`--single-process` 模式下 Chromium 浏览器+网络+渲染+缓存共享进程 FD 表，撞上 `POSIX_MAX_FDS=256` 导致大量 `Too many open files (24)` 与 `/dev/shm` 分配失败。将 `src/fd.h` 中 `POSIX_MAX_FDS` 提升至 `1024`，`src/linux_compat.c` 保持 `LINUX_EPOLL_WATCHES=512`，并将 `src/syscall.c` `pselect6` 的大数组改为堆分配防内核栈溢出。
2. **Chromium `--single-process` 上屏渲染**：`WAYLAND_DEBUG=client` 证实 `--single-process` + `--disable-gpu --disable-gpu-compositing` 从未发 `ack_configure` / `wl_surface.attach`。切换为 `--use-gl=angle --use-angle=swiftshader --enable-unsafe-swiftshader`（使用 rootfs 自带的 `libEGL.so` / `libGLESv2.so` / `libvk_swiftshader.so`）后，Wayland 持续 `attach` / `commit` 帧缓冲，Bilibili 完整页面上屏。
3. **`execve` `O_CLOEXEC` 管道引用计数释放顺序修复**：`src/core/task.c` `task_exec_inherit()` 原先先清 `entry->used = 0` 再调 `linux_compat_release_entry(entry)`，导致后者直接短路返回、未扣减 `pipe->write_refs`。已调换顺序。
4. **Konsole 子进程 `Process operation timed out` 根因修复**：诊断抓到 Konsole 子进程卡在 `read(fd=26)` 且自身同时持有写端 `fd=27`（Qt `forkfd` 的 `SIGCHLD` self-pipe 机制）。`src/core/task.c` `task_exit()` 补发 `SIGCHLD(17)` 给父进程，同时 `src/lib/posix.c` 管道 `read()` 阻塞循环补上未屏蔽挂起信号检查并返回 `EINTR`。修复后 Konsole 零延迟拉起 `/usr/bin/bash`，自动执行 `uname -r` 与 `fastfetch` 并进入 `root@hbos:~#` 交互提示符。

### 实测证据
- **Bilibili 首页完整渲染**：`build/tmp/monitor/sp6_t230.png`、`build/tmp/monitor/sp8_home.png`、`build/tmp/monitor/sp11_t145.png`（导航栏、Banner、搜索框、轮播图、推荐视频卡片与封面、播放量、标题全部完整渲染；`HBOS_ALSA: PASS (48000 frames, 400Hz)`）。
- **Bilibili 视频页渲染**：`build/tmp/monitor/sp9_t200.png`、`build/tmp/monitor/sp10_t235.png`（`BV1GJ411x7h7` 标题、三连数据、UP 主、推荐列表与播放器容器出现；单核下播放器脚本仍在加载，真实视频流与浏览器音频输出待进一步提速/多核验证）。
- **Konsole `uname -r` + `fastfetch`**：`build/tmp/monitor/sp12_t140.png` 清晰显示 `0.2-beta1-pre1-gui.1`、彩色 `HBOS` fastfetch 信息与 `root@hbos:~#` 提示符；serial 确认 `utempter` → `/usr/bin/bash` → `/usr/bin/uname` → `/usr/bin/fastfetch` 依次 `[EXEC]`。

## 2026-11-28 多核 SMP（`-smp 4` / 支持 `>2` 核）与 Bilibili 视频+音频实测通过

### 核心修复
1. **每 AP 核独立启动栈（修复 `>2` 核开机即 GPF）**：`src/smp.c` `start_ap()` 原先让所有 AP（CPU 1..7）共用 `TRAMPOLINE_ADDR + 0x1000`（`0x9000`），`-smp 4` 时 CPU 2/3 上线直接冲毁 CPU 1 栈帧导致 `task_ap_enter` GPF（`rip=0x8`）。已改为每核分配独立 `ap_kernel_stack[cpu_idx][AP_STACK_SIZE]`（支持最多 `MAX_CPUS=8` 核）。
2. **多核 TLB Shootdown 按 `mm` 过滤并批量合并（4 核提速 3.6 倍）**：`src/smp.c` 新增 `smp_tlb_shootdown_mm(pml4_phys)`，通过 `src/core/task.c` `task_cpu_uses_pml4()` 仅向同地址空间核发 IPI；`src/core/vmm.c` 新增 `vmm_protect_range()` / `vmm_release_range()` 批量合并 `mprotect` / `munmap` shootdown，COW `references==1` 去掉冗余 shootdown。4 核 Konsole 启动时间从 `102.6s` 降至 `28.5s`。
3. **修复 `resource_alloc_lock` ↔ `vfs_lock` 多核 ABBA 死锁**：`src/core/task.c` `task_fd_table_alloc()` 原在持 `resource_alloc_lock`（关中断）时做 320KB `memset` 并调 `vfs_lookup("/dev/console")`，4 核并发 `fork`/`exec` 触发 `[SPIN-STUCK]`。已改为锁内仅占位 `refs=1`，放锁开中断后再初始化并查 VFS。
4. **`Makefile` 默认核数升级**：`KDE_SMP ?= 4`（仍支持显式 `KDE_SMP=1` / `KDE_SMP=2`）。

### 实测证据（`-smp 4`）
- **4 核全核在线并行调度**：`[SMP] online cpus=4`，`cpu=0/1/2/3` 均并行运行线程，零 panic、零 `[SPIN-STUCK]`；开机并发自测（`hbos-pthread-test`、`hbos-smp-vm-test`、`hbos-alsa-test`、`hbos-sqlite-test` 等）全部通过。
- **Bilibili 视频播放 + 帧推进 + 音频流同屏实证**：
  - `build/tmp/monitor/smp4_ok_t130.png`（`00:10 / 03:33`）→ `build/tmp/monitor/smp4_ok_t160.png`（`00:13 / 03:33`）：KDE Breeze Next 壁纸、任务栏、Konsole（`uname -r` + 彩色 `HBOS` `fastfetch` + `root@hbos:~#`）、Chromium 播放 Bilibili `【官方 MV】Never Gonna Give You Up - Rick Astley` 真实动态视频帧全部同屏呈现。
  - serial 确认 Chromium 音频线程持续向 `/dev/hbos-pcm` → AC97 DMA 写入 **83 批共 16.32 MB PCM 音频流**（`[AUDIO] PCM stream pid=157 bytes=16322048`），开机 ALSA 探针 `HBOS_ALSA: PASS (48000 frames, 400Hz)`（QEMU WAV 实测 `peak=5000`）。

---

### 2026-11-29 Bilibili Desktop (`bilibili-desktop` 1.20.0) `-smp 4` 修复与验证通过

1. **修复汇总**：
   - `src/syscall.c`：`chmod(90)` / `chown(92)` 增加 `linux_compat_overlay_is_path()` 早返回 `0`，修复 NestJS 启动写入 `/tmp/home/.config/bilibili/config.json.tmp-*` 时报 `ENOENT` 崩溃。
   - `src/linux_compat.c`：
     - `linux_compat_loopback_name()` 在 `slot->peer_port != 0` 时允许在服务端 `accept()` 前返回对端地址；
     - `linux_compat_unix_recv()` / `send()` flags 白名单加入 `LINUX_MSG_PEEK`，修复 Electron `TCPSocketPosix::IsConnected()` 在 TLS 1.3 握手后调用 `recv(..., MSG_PEEK)` 得到 `-EOPNOTSUPP` 导致的 `ERR_SOCKET_NOT_CONNECTED (-15)`。
   - `scripts/kde-rootfs/usr/bin/bilibili`：采用多进程 Electron + `--in-process-gpu --use-gl=angle --use-angle=swiftshader --enable-unsafe-swiftshader --ignore-certificate-errors --disable-http2 --disable-quic --ssl-version-max=tls1.2 --alsa-output-device=default --host-resolver-rules='MAP bilipc.bilibili.com 127.0.0.1'`（放弃会导致 Electron `BrowserWindow` preload/`contextBridge` 卡死的 `--single-process`）。
   - `scripts/patch_bilibili_client.js` & `scripts/mk_kde_image.sh`：
     - 去掉 `HBOS_BILI_NUMERIC_ORIGIN=1`，统一将 `e4` / `e6` 与兜底窗口 URL 指向 `https://bilipc.bilibili.com:3031/index.html`，消除跨源跳转竞态以及 `Invalid call, method: window/splashWindowReady` IPC 源校验拦截；
     - 启用客户端内置的 `disableSystemFp` 开关（`if (T["disableSystemFp"])` → `if (true)`），避免 `Main window ready!` 后 `bili-helper.js` 连续 fork 30 个硬件指纹探测子进程卡死 Electron 主进程。
   - `scripts/kde-rootfs/usr/bin/kde_session.sh`：默认启用 `HBOS_ENABLE_BILIBILI:-1`（开机延迟 18s 启动 `/usr/bin/bilibili`），移除了 `/etc/hbos-no-bilibili` 禁用标记。

2. **验证结果（`-smp 4 -m 6144M`，最新 `build/hbos-bios.iso` + `build/hbos-kde-chromium.img`）**：
   - `build/tmp/monitor/bili_desk10_t170.png` / `build/tmp/monitor/bili_desk11_t160.png`：
     - Bilibili Desktop 1.20.0 完整渲染出原生界面（粉色 bilibili Logo、顶部「直播 / 推荐 / 热门 / 追番 / 影视」标签、搜索框、左侧导航栏、实时拉取的推荐视频流与「哔哩哔哩用户协议与隐私保护」弹窗）；
     - 串口确认 `Main window ready!`、`Force disable systemFp!`、`[HBOS_BILI_DOM_READY]`、`[HBOS_BILI_DID_FINISH_LOAD] https://bilipc.bilibili.com:3031/index.html#/page/home/recommends`，持续稳定心跳，零 `Invalid call`、零 `PANIC`、零 `SPIN-STUCK`；
     - Konsole（`uname -r` + `fastfetch` + 交互 shell）、Chromium `--single-process`（`bilibili.com`）与 Bilibili Desktop 三者同屏稳定共存于 4 核 KDE Plasma 6 桌面。

### 2026-11-29 移除 bilibili-desktop、llama.cpp 纯 CPU 优化与 HBOS Web UI 交付

- bilibili-desktop 已清理（deb/patcher/启动器/desktop 条目/doc 目录），`bash scripts/mk_kde_image.sh` 重打后 `find build/tmp/kwin_root -iname '*bilibili*'` 为空。
- llama.cpp 改动已推送 https://github.com/HeBitOS/llama.cpp-on-hbos （commit 14c5dd4）：L1 打包 256-bit AVX512-VNNI Q8_0 kernel、1 MiB 工作线程栈。`llama-bench/-completion/-server`（stripped static-pie）已装入 `scripts/kde-rootfs/usr/bin/`。
- 内核：`vm_unmap_area_range` RSS 记账修复；2 MiB 大页阈值 68 MiB（256 MiB 会使 tg64 从 50.3 掉到 40.3）；懒 mprotect；ELF 只读段（.text/.rodata）按需页；外部 TCP 监听。
- 消融（HBOS，Qwen3-0.6B Q8_0，-t 4）：V0(256MiB) tg64 40.34；V1(68MiB) pp128 384.60/tg64 50.31；V2(无懒 ELF) 38.13；V3(无懒 mprotect) 27.41。V1+懒 .rodata Peak RSS 698.6 MiB（<700.0）。宿主 electron 后台负载会把原生 Linux tg64 压到 ~27.5，测量需在空闲宿主上进行。
- Web UI：`build/hbos-llama-webui.img` + `-netdev user,hostfwd=tcp::8080-10.0.2.15:8080`，llama-server 必须绑定 10.0.2.15。实测 prompt 131.5 t/s、生成 41.1 t/s。偶发一次 glibc "futex facility" 错误导致服务退出，已加 `[FUTEX-ERR]` 诊断，待复现。

---

### 2026-11-29 `0.2 beta2 release-deving`：BIOS+UEFI 2-in-1、开机直连动画 TUI、Breeze 光标与 16 核 SMP / TLB Shootdown 修复

1. **多核同步 TLB Shootdown 与 Per-Task Errno 修复（彻底解决 `-smp >= 2` 死锁与 `futex` 竞态）**：
   - **Per-Task `kernel_errno`**（`src/core/task.h`、`src/core/task.c`、`src/lib/posix.c`）：消除多核并发下 `__errno_location()` 共享全局 `g_errno` 引发的 `futex` 返回码串线；
   - **`IF=0` Linux SYSCALL 与同步 TLB Shootdown 死锁根治**（`src/smp.c`、`src/core/task.c`、`src/syscall.c`）：Linux `SYSCALL` 通过 `MSR_SFMASK` 屏蔽中断进入内核，若核 B 正在内核 `task_mm_lock_current()`/`task_yield()`/`task_sleep_ticks()` 或系统调用循环中忙等，而核 A 持有锁并发起 `smp_tlb_shootdown_mm()` 等待核 B ACK，就会形成四核 `II=0` 互锁。现引入无竞争零开销标记 `g_tlb_shootdown_active`，在 `smp_tlb_poll()`、`task_mm_lock_current()`、`task_yield()`、`task_sleep_ticks()` 与 `linux_syscall_dispatch_frame()` 入口/出口安全轮询并响应刷新；
   - 修复后 4 核 `hbos-smp-vm-test`（`HBOS_SMP_VM`、`HBOS_SMP_COW`、`HBOS_SMP_UNIX`、`HBOS_COPYOUT_EXEC`）稳定 `HBOS_SMP_VM_EXIT=0` 通过。

2. **实机多核准备度加固（`MAX_CPUS=16`、x2APIC、PIT Ch2 校准时钟）**：
   - 将 CPU 上限统一由 `8` 扩至 `16`（`src/smp.h`、`src/acpi.h`、`src/core/cpu.h`、`src/graphics/graphics.c`、`src/core/interrupt_asm.asm` `linux_syscall_percpu_rsp`、`src/core/task.c` `idle0..idle15`）；
   - `src/acpi.c` 新增 `MADT_TYPE_X2APIC`（type 9）解析与去重，`src/smp.c` 支持 x2APIC MSR 读写与 ICR 投递、`ap_entry()` AP 使能 x2APIC、PIT Channel 2 实测校准 `g_lapic_ticks_10ms`、COM1 探测（无串口板卡不卡死）以及紧凑 AP 索引；
   - `src/core/gdt_idt.c` `pic_remap()` 显式解除 `IRQ0/1/2` 屏蔽（`0xF8`/`0xFF`）并配合 BSP `LAPIC_LVT_LINT0 = 0x0700U` 与 `src/kernel.c` `int_enable()`，解决 OVMF/UEFI 卡死在 PIT tick 0 的问题；
   - 真机限制说明：物理硬件尚未真机实测（当前均在 KVM QEMU `-smp 4/-smp 8` 与 OVMF UEFI 验证）；`acpi.c` 目前要求 XSDT 位于 4 GiB 以下物理地址，中断主要依托 PIC Virtual Wire + LAPIC 定时器。

3. **BIOS + UEFI 2-in-1 混合 ISO（`build/hbos-hybrid.iso`）**：
   - `version.mk` 与 `Makefile` 升级为 `0.2 beta2 release-deving`（`v0.2-beta2-release-deving`），新增 `hybrid-iso` 目标（Limine BIOS+UEFI `xorriso` + `limine bios-install`）；
   - 已在 Legacy BIOS `-smp 8`（`[SMP] online cpus=8`, 3.41s 到 Shell）与 OVMF UEFI q35 `-smp 4`（`[SMP] online cpus=4`, 4.11s 到 Shell）双固件启动通过。

4. **开机直连本地大模型动画 TUI 发行版（`build/hbos-tui-chat.img`）**：
   - 新增 `tools/hbos_tui_chat.c`、`src/shell/shell.c` `/etc/hbos-tui-chat` 开机自启钩子、`src/devfs.c` `TIOCGWINSZ` 与行编辑回显、以及 `src/linux_compat.c` `/dev/console` 非阻塞 `poll` 就绪判定；
   - 具备 DECSTBM 固定顶栏、右上角常驻实时 `tok/s` 速度 HUD、`<think>` 呼吸光波与摘要（完成后自动折叠为 `[OK] 思考完成`）、以及 `/anim off|on`、`--no-anim`、`HBOS_TUI_NO_ANIM=1`、`/etc/hbos-tui-no-anim` 开关控制；
   - `-smp 4` 实测两轮对话通过（Turn 1 PP 215.0 / TG 35.4 tok/s，Turn 2 PP 215.1 / TG 31.0 tok/s，含 `/anim off` 与 `/anim on` 动态切换）。

5. **KDE Plasma 6 桌面版小鼠标 & 原生 Breeze 光标修复（`build/hbos-kde-chromium.img`）**：
   - `src/input/mouse.c` 将 `mouse_raw_queue` 扩至 `1024`、修复 `have_byte` 丢 0 字节 bug 及 USB 按键释放事件，并新增 `evdev_inject_mouse_frame()`；
   - `tools/hbos_wl_fb.c` 补全小尺寸光标 Surface 预缓存、预乘 ARGB8888 Alpha 混合、`ptr_set_cursor()` 保留缓冲标记、`wl_pointer` `axis_source`/`axis_discrete` 滚轮支持以及 `wl_event_loop_add_fd` 事件驱动；
   - `scripts/kde-rootfs/` 默认指针主题切回 `breeze_cursors`（含 `kcminputrc`）；`hbos-hybrid.iso` + `hbos-kde-chromium.img` 在 KVM `-smp 4 -m 6144M` 下实测：通过全套 POSIX/SMP-VM/Netlink/Loopback/ALSA/SQLite 自测，`HBOS_WL_FB_CLIENT_CURSOR 64x64 hot=4,4`，`HBOS_WL_FB_FRAME` 推进至 `30` 帧，`115.89s` 内桌面 `99.99%` 绘制完成，Chromium `bilibili.com` 页面、Plasma 任务栏与移动的原生 KDE Breeze 光标同屏清晰呈现。
