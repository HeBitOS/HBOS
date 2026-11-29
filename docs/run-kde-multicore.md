# 用多核启动 KDE

在仓库根目录运行：

```sh
make run-kde
```

当前默认会给 QEMU 分配 2 个虚拟 CPU（`KDE_SMP=2`）、6 GiB 内存，并打开 GTK 显示窗口。窗口里的鼠标和键盘输入会送入 guest。退出 QEMU 后，serial 日志保存在 `build/tmp/monitor/serial.log`。

调整虚拟 CPU 数量：

```sh
make run-kde KDE_SMP=4
```

`KDE_SMP=4` 当前会在 AP idle/调度启动阶段触发异常并使 QEMU 复位，尚不可用。`KDE_SMP=1` 的 35 秒对照没有复位，但画面仍全黑且只提交 1 帧，也不能作为桌面可用配置。可用核数受宿主 CPU 和内存限制；更多 vCPU 不保证桌面更快。

即使 SMP/线程探针通过，也不代表 Plasma 和 Chromium 已稳定。最近双核实测的桌面帧提交和 Bilibili 页面仍未达到可用验收。

若需要比较单核和双核：

```sh
make run-kde KDE_SMP=1
make run-kde KDE_SMP=2
```

`KDE_SMP` 控制运行中的 guest vCPU 数；`make -j4 bios-iso` 中的 `-j4` 只控制宿主构建时的并行编译，不会增加 guest CPU。

启动前需有两个产物：

- `build/hbos-bios.iso`：`make run-kde` 会按 Makefile 依赖构建或更新它。
- `build/hbos-kde-chromium.img`：KDE rootfs 准备好后，用 `scripts/mk_kde_image.sh` 打包生成。`make run-kde` 不会自动构建这张磁盘镜像；若提示找不到它，需先运行打包脚本。

也可以覆盖运行参数：

```sh
make run-kde KDE_SMP=2 KDE_MEM=6144M KDE_DISPLAY=gtk
```

QEMU 使用 KVM 加速，因此宿主需要支持并允许 KVM。若启动时报已有进程占用镜像，先关闭正在运行的 KDE QEMU 实例，再重试。
