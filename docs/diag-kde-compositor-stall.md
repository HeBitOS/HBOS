# 诊断：KDE 合成器提交首帧后停滞（hbos_wl_fb frame count=1）

**日期**：2026-12-06
**复现命令**：`/tmp/run_mc.sh`（QEMU + `-device virtio-vga-gl` + `-display egl-headless,rendernode=/dev/dri/renderD128`）
**证据来源**：`build/tmp/monitor/serial.log`、guest 内 `/var/cache/hbos/diag/plasmashell.log`

## 现象

1. `HBOS_WL_FB_FRAME count=1 1920x1080` —— 帧缓冲只被提交 **1 帧**，之后 `count` 不再增长。
2. 屏幕截图（`build/tmp/monitor/screen.png`）为纯黑，仅有一个鼠标指针。
3. `plasmashell.log` 显示 plasmashell **确实启动了**：加载了 Breeze 壁纸（`HBOS_BREEZE_NEXT status=1 size=1920x1080`）、
   执行了布局脚本、创建了 panel 与 digitalclock，但在 `[2.891] Panel 1 Seems to have a middle-click paste action defined; deleting it!`
   之后再无输出，**从未打印 `Plasma Shell startup completed`**。
4. guest 系统本身**没有死**：`[EXEC] pid=584 t=273231 path=/usr/bin/sleep` 说明进程调度、系统调用、
   `sleep` 阻塞唤醒都在正常工作，时间推进到 273 秒。
5. `kwin_wayland`（pid 33）仍存在，但不再提交帧；`hbos_wl_fb`（pid 31）也没有崩溃退出。

## 结论

不是内核死锁、不是 plasmashell 崩溃、不是 DRM 上屏失败（首帧成功说明 DRM/scanout 链路是通的）。
是 **KWin 在合成首个真实桌面内容后阻塞**，导致 `wl_surface.commit` 不再到达 `hbos_wl_fb`，
于是 `hbos_wl_fb` 永远等不到下一帧，画面停在首帧（首帧为清屏黑 + 指针）。

## 与历史记录的关系

Gemini 会话（`b4180a88-…`）中最后未解决的阻塞是
「Xwayland 卡在递归锁 `input_mutex` (`0x24b6e0`) 的 `FUTEX_WAIT_PRIVATE`」。
本次现象（合成器不再出帧）与之一致，但本次**已排除** DISPLAY 污染这一干扰项
（`kde_session.sh` 的 `export DISPLAY=:0` 已改为按 X0 socket 存在与否决定）。

## 下一步待查

- KWin 主线程是否卡在某个 futex（需 guest 内 `/proc/<pid>/stack` 或内核侧加 futex 等待者打印）。
- `hbos_wl_fb` 的 `wl_callback_send_done` 是否被正确触发（若 KWin 依赖 frame callback 节流，
  callback 未送达会让它永久等待）。
- 重点怀疑 `tools/hbos_wl_fb.c` 中新增的 scanline-diff 脏区路径：在
  `fb_restore_cursor_underlay()` 与 `g_cursor_drawn` 状态机之间存在潜在的自锁/状态卡死。
