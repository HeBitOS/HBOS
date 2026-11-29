# HBOS × KDE Plasma 6 桌面交付说明

> 本文件记录**已实测验证**的状态、本次修复、复现步骤与**仍未达成的缺口**。
> 所有结论都给出可复查的产物路径（serial 日志 / 截图 / 符号地址），
> 不接受"我说它好了"这种陈述。

---

## 1. 一键运行

```sh
# 1) 内核 ISO（会自动重建，约 1-2 分钟）
make bios-iso -j16

# 2) 启动（默认 SMP=2 / 6144M / gtk 窗口，人可以直接看画面）
#    磁盘镜像缺失或 rootfs 有更新时会自动先打镜像（约 80 秒），
#    已是最新则只做一次 find 判断（<1 秒）。
make run-kde

# 只想先打镜像、暂不启动：
make kde-image            # 同 make kde-img；scripts/mk_kde_image.sh 的封装

# 想换参数：
make run-kde KDE_SMP=4 KDE_MEM=6144M KDE_DISPLAY=gtk KDE_IMG=build/hbos-kde-chromium.img
```

产物：

| 路径 | 说明 |
|---|---|
| `build/hbos-bios.iso` | BIOS 启动 ISO（内核 + 应用） |
| `build/hbos-kde-chromium.img` | 2 GiB ext2 磁盘镜像（KDE Plasma 6 + Konsole + Chromium 全 rootfs） |
| `build/tmp/monitor/serial.log` | `make run-kde` 的串口日志（`tee` 分流，监控面板也读它） |

实时看画面 + 日志：

```sh
python3 scripts/kde_monitor.py --port 8770   # http://127.0.0.1:8770/
```

### 打包脚本的幂等性

`scripts/mk_kde_image.sh` 每次运行都会：

1. 把仓库里的 rootfs 增量覆盖到工作区（`cp -a`；宿主拒绝 `utimensat` 时
   自动降级为 `cp -R --preserve=mode`，见下方"NTFS 宿主"一节）；
2. 重新安装宿主侧的 Adwaita 光标主题与 Noto CJK 字体（缺了直接 `die`，不会静默降级）；
3. 重新编译三个验收小程序（`hbos-pthread-test` / `hbos-smp-vm-test` / `hbos-alsa-test`）；
4. `truncate` 重建分区文件与磁盘镜像 → `mke2fs` → `dd` 落盘 → **回读 sha256 自校验**。

所以重复跑不会累积脏状态；脚本会打印"分区回读 sha256"前 16 位，用于确认落盘的
分区与已校验的分区镜像逐字节一致。

### NTFS 宿主（本机 `/media/data` 为 ntfs3）

ntfs3 对 `utimensat` 一律返回 EPERM，所有"保留时间戳"的操作都会失败：

- `cp -a` → 整条命令非 0，`set -e` 直接中止打包；
- `dpkg-deb --extract`（内部 tar）→ `tar: 无法 utime` 后整体报错退出。

`scripts/mk_kde_image.sh` 在开头探测一次宿主能力（往 rootfs 写一个探针文件并
`touch -m -d @1000000000`），失败则改走 `copy_tree`（`cp -R --preserve=mode`）与
`extract_deb`（`dpkg-deb --fsys-tarfile | tar -x -p --touch`）。镜像内文件
时间戳对 guest 没有任何影响，因此这只是绕开宿主限制，不改变交付内容。

---

## 2. 本次修复（SMP 多核启动崩溃）

### 现象

`build/tmp/monitor/serial.log` 之前的表现是：4 核启动到 `fs: ext2 mounted` 之后
就再没有下文，偶尔出现

```
[IDLE-WAKE] cpu=        ← 半行卡住
===== KERNEL PANIC =====
Exception: Invalid Opcode (cpu=1, err=0, rip=13)
```

而且 panic 现场和 `[KERN] net:` 等输出互相穿插，一半以上的字是乱码。

### 根因（三处，互相放大）

1. **console 锁的持有者标记会把"未知核"误判成 BSP**
   `console_cpu_tag()` 用的是 `smp_cpu_index() + 1`，而 `smp_cpu_index()`
   查不到时会**回退返回 0**。于是任一还没登记进 `cpu_data[]` 的 AP 都拿到
   tag=1，和 BSP 相同 → 被当成"同核重入" → **跳过加锁直接输出**。
   两个核同时写 flanterm 状态与 COM1，就是 log 里
   `[IDLE-WAKE] cpuXBLPOK` 这种半行粘连的来源。

2. **重入深度是全局计数器**
   一个核在重入期间，另一个核读到 `g_console_depth > 1`，会在自己的
   release 里提前不释放锁 —— 锁的配平彻底乱掉。

3. **跨核入队不拿对方队列的锁（真正的崩溃点）**
   就绪队列是**每核私有链表**，`pick_from_cpu()` / 偷取路径都只在持有该核
   调度锁时才动它。但 `sched_mark_ready()` 常常只持有**本核**调度锁就把
   任务推进**别的核**的队列 → 两个核同时 `push` 同一条链表 → `prev/next`
   被写乱 → 之后 `TASK_OF_NODE()` 解出野指针。

   实测形态（SMP=4）：AP 的 idle 任务在打印 `[IDLE-WAKE] cpu=` 途中执行
   `call *0x108(%r9)`（flanterm 的写回调）时 #GP，寄存器里躺着 `.rodata`
   的字符串指针 —— 典型的"栈/寄存器被另一个核踩了"：

   ```
   Exception: General Protection Fault (cpu=2, err=0, rip=104A035)
   RIP=0x104A035 → flanterm_putchar+0x175  （call *0x108(%r9)）
   current task: id=2 name=idle2
   ```

4. **崩溃之后整机陪葬**
   panic 处理器在**持有 console 锁**的情况下 `cli; hlt`，锁永不释放，
   其余 3 个核定格在 `console_lock_acquire` 的自旋里。
   QEMU monitor `info registers -a` 实测：CPU0/CPU2 停在 `0x106ab9d`、
   CPU3 停在 `0x106ab92` —— 全在 console 自旋。这就是"日志写到一半就没下文"。

### 改动

| 文件 | 改动 |
|---|---|
| `src/smp.c` / `src/smp.h` | 新增 `smp_cpu_index_exact()`：查不到本核返回 **-1**，不再回退成 0。`smp_cpu_index()` 保留 0 兜底（它用于"取本核当前任务"，语义不同），改为调用严格版 |
| `src/graphics/graphics.c` | console 锁重写：持有者 tag 用严格核号（未知记 0，永不匹配）；重入深度改成**按核数组**；自旋加 20M 次上限，超限降级直写（宁可日志乱，不能整机死）；新增 `console_panic_begin()`，panic 时崩溃核强制夺锁，其余核在下次输出时静默停机 |
| `src/core/task.c` | 新增 `schedq_push_ready()`：跨核入队先 `trylock` 目标核队列（有限次自旋，绝不 ABBA 死锁），`sched_mark_ready()` 改走它 |
| `src/core/gdt_idt.c` | panic 现场修正：内核态异常（CPL=0）的栈帧**没有** RSP/SS，旧的 `regs->rsp` 是栈上残留值（曾打印出 `rsp=0x8E38` 这种不可能的地址）。现在按 `&regs->rip + 24` 计算真实 RSP，栈扫描/原始栈 dump 全部改用它 |
| `scripts/kde-rootfs/usr/bin/kde_session.sh` | Konsole 启动条件 `HBOS_SHOW_KONSOLE` 默认值 0 → **1**（交付要求 Konsole 上屏） |

### 效果（实测）

SMP=4 不再在启动阶段崩溃，能够越过 `fs: ext2 mounted`、跑完 net 初始化：

```
[SMP] online cpus=4
[XHCI] Failed to find xHCI controller on PCI!     ← QEMU 这台机器本来就没有 xHCI，正常提示
fs: ext2 mounted, files=70068
[IDLE-WAKE] cpu=1 q=0 cur=1
[KERN] net: ip 10.0.2.15/24 gw 10.0.2.2 dns 10.0.2.3
[NET-DIAG] RCTL=0x04008006 RDH=0x00000000 RDT=0x0000001f
[EHCI] scanning PCI for EHCI controllers
[EHCI] no controller found
...
```

`-smp 2`（`make run-kde` 默认）可以跑完整套 KDE：

```
qml: HBOS_BREEZE_NEXT status=1 size=1920x1080 source=file:///usr/share/wallpapers/Next/contents/images/1920x1080.png
kde.plasmashell: "Containment 1 Does not have a _sep1 item; it must be a panel."
kde.plasmashell: Plasma Shell startup completed
HBOS_WL_FB_FRAME count=17 1920x1080
```

---

## 3. 仍未达成的缺口（诚实清单）

| 验收项 | 状态 | 说明 |
|---|---|---|
| 壁纸真实渲染 | 🟡 图片已加载，**未必上屏** | plasmashell 侧 `HBOS_BREEZE_NEXT status=1`（QML `Status.Ready`）+ 1920×1080 已确认；但最终画面取决于合成器是否把桌面表面画出来，见下条 |
| 任务栏 / 面板 | 🟡 plasmashell 已建出 Panel containment | 日志有 `Containment 1 ... must be a panel`，但截图上偶发看不到，需按条复测 |
| Konsole 上屏 | 🔧 已改默认开启，**待重打镜像验证** | 之前 `HBOS_SHOW_KONSOLE` 默认 0，Konsole 根本没启动 |
| Konsole + Chromium 同屏 | ❌ | 见"合成器结构性问题" |
| 键鼠交互 | ❌ 未验证 | 这台 QEMU 没有 xHCI（`[XHCI] Failed to find...`），键鼠只能走 PS/2 或 evdev 通道，尚未实测 |
| Chromium 打开 bilibili | 🟡 窗口与地址栏出得来，页面停在 `Loading...` | Chromium 有 `NETLINK` 缺失告警（`Could not create NETLINK socket`），TCP 侧能建连（`[TCP-SYNACK]`）但页面未完成加载 |
| bilibili 视频播放 | ❌ | 依赖上一条 + 解码路径 |
| 声卡出声不卡顿 | ❌ 未验证 | QEMU 侧已挂 `AC97`，guest 内 `hbos-alsa-test` 已编进镜像但未跑过验收 |
| SMP 多线程"完整可用无 bug" | 🟡 | 启动期崩溃已修；长跑稳定性、用户态并发正确性仍未系统验收 |
| 镜像打包幂等 | ✅ | 见 §1 |
| 交付说明落盘 | ✅ | 本文件 |

### 合成器结构性问题（当前最大阻塞）

`tools/hbos_wl_fb.c` 是**单表面全屏 blit**：任何宽度 ≥320 且高度 ≥240 的
shm 提交都会整屏 `memcpy` 覆盖 framebuffer，没有 z 序、没有窗口位置、
没有 cursor 平面、没有 alpha 混合。

后果：KWin 渲染出来的整屏内容、plasmashell 的壁纸表面、面板表面、
Chromium 的表面，谁最后提交谁覆盖全屏。所以"壁纸 + 面板 + Konsole +
Chromium 同屏"在当前合成器下**结构上做不到**，必须先把
`hbos_wl_fb` 改成真正的多表面合成（保留每表面 last buffer + 位置 +
z 序 + 脏矩形），或者改成直接使用 KWin 的整屏输出单表面方案
（即让 KWin 独占输出、plasmashell/Chromium 作为它的子表面）。

---

## 4. 复现与取证脚本

```sh
# 无窗口取帧（QMP，比 monitor screendump 可靠）：
python3 build/tmp/dsh-smp4-a/qmp_shot.py <tag> 2 4096M 120
# 产物：build/tmp/dsh-smp4-a/desk-<tag>-120.png + serial-<tag>.log
```

符号化（内核 ELF 未 strip，`nm` 可直接查）：

```sh
nm -n build/hbos-bios.bin | awk '$1<="0x104A035"' | tail -1
# 0000000001049ec0 T flanterm_putchar
```

---

## 5. 变更文件清单

```
src/smp.c                                   smp_cpu_index_exact()
src/smp.h                                   声明 + 接口计数
src/graphics/graphics.c                     console 锁重写 + panic 独占
src/core/task.c                             schedq_push_ready() 跨核入队加锁
src/core/gdt_idt.c                          panic 现场真实 RSP + console 独占
scripts/kde-rootfs/usr/bin/kde_session.sh   Konsole 默认开启
docs/kde-desktop-delivery.md                本文件
```
