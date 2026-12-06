/**
 * @file    install_req.h
 * @brief   /dev/hbos-install-req：把图形安装器的请求交回内核真正执行
 *
 * @layer   tools
 * @owner   src/tools/
 * @stable  internal
 *
 * 依赖    src/devfs.h（devfs_new_node）、src/shell/shell.h（cmd_execute）、
 *         src/core/task.h（task_create / task_sleep_ticks）
 * 被依赖  src/tools/tool.h 的 tool_init_all()；GUI 侧脚本
 *         scripts/kde-rootfs/usr/bin/hbos-install-gui
 *
 * 索引头文件
 *   宏    INSTALL_REQ_PATH     设备节点路径，GUI 脚本按此路径写请求
 *         INSTALL_REQ_MAX      单条安装请求的最大字节数
 *   函数  tool_install_req_init  注册设备节点并启动请求处理任务
 *
 * ── 为什么需要这个设备 ─────────────────────────────────────────────
 *
 * `hbos-install` 是**内核 shell 内建命令**（`src/tools/installer.c` 通过
 * `src/tools/tool.h` 的命令表注册），不是 rootfs 里的 ELF 程序。所以 KDE
 * 会话里的 bash 脚本 `exec hbos-install --auto ...` 只会得到
 * "command not found" —— 这正是旧的 `hbos-install-gui` 最后只能 `echo`
 * 一行命令了事的原因：**它没有任何办法真的执行**。用户在 KDE 里点完四步
 * 向导、看到确认框、点"继续"，磁盘上一个字节都没变。
 *
 * 这里补上那条缺失的通路：一个 devfs 字符设备 `/dev/hbos-install-req`。
 *
 *   GUI 脚本（rootfs 里的 bash）        内核
 *   ──────────────────────────         ────
 *   open(O_WRONLY)                      devfs 节点 ops->write
 *   write("hbos-install --auto …")      → 校验 + 存请求 + 置 pending
 *   open(O_RDONLY) / read() 轮询        ops->read → 返回状态与进度
 *
 * 用户态写进来的是**命令行文本**，内核原样交给 `cmd_execute()` —— 与人在
 * 控制台敲的是同一条解析与执行路径（同一个 argv 解析、同一个
 * `cmd_hbos_install`、同一个 `inst_execute`）。这条链路上没有任何"看起来
 * 像在装"的中间层。
 *
 * ── 为什么不是 FIFO / 管道 ─────────────────────────────────────────
 *
 * HBOS 的 pipe 是内核内 `posix_pipe` 对象，只能由 `pipe(2)` 创建、靠 fd
 * 继承传给子进程；**没有"按路径 open 一个 FIFO"的实现**（无 mknod/FIFO
 * 支持）。KDE 会话是独立进程树，与内核 shell 之间不存在 fd 继承关系，
 * 所以管道这条路走不通。devfs 字符设备是唯一已经具备"按路径 open + write
 * 落到内核回调"的现成机制（`src/devfs.c` 的 devfs_new_node）。
 *
 * ── 安全边界（重要）───────────────────────────────────────────────
 *
 * 这个设备等价于"把一行内核 shell 命令交给内核执行"，所以写入口做三层
 * 约束，而不是无脑转发：
 *
 *   1. **只接受 hbos-install 命令**：去掉前导空白后必须以 `hbos-install`
 *      开头，且后面紧跟空白或行尾（挡住 `hbos-installx` 这类前缀绕过）。
 *   2. **字符白名单**：只允许 `[A-Za-z0-9 ._:/=+-]`。不含 shell 元字符
 *      （`;` `|` `&` `$` 反引号 `>` `<` 双引号 单引号 反斜杠 与通配符），
 *      因此即便将来解析器支持重定向/管道，也注入不进来。
 *   3. **单行、有上限**：`\n` 视为请求结束，超过 INSTALL_REQ_MAX 直接
 *      拒绝；同一时刻只接受一个请求（安装本身是破坏性的独占操作）。
 *
 * 校验失败时 write 返回 `-EINVAL`，并让 read 能取到原因，不会静默丢弃。
 */
#ifndef HBOS_TOOLS_INSTALL_REQ_H
#define HBOS_TOOLS_INSTALL_REQ_H

/** 设备节点路径：GUI 脚本按此路径写请求 */
#define INSTALL_REQ_PATH "/dev/hbos-install-req"

/** 单条安装请求的最大长度（不含结尾 NUL） */
#define INSTALL_REQ_MAX  256

/**
 * @brief 注册 /dev/hbos-install-req 并启动请求处理任务
 *
 * 幂等：重复调用只注册一次。必须在 devfs_init() 之后、shell_run() 之前调用
 * （即 tool_init_all() 里）。
 */
void tool_install_req_init(void);

#endif /* HBOS_TOOLS_INSTALL_REQ_H */
