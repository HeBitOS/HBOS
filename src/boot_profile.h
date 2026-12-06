/**
 * @file    boot_profile.h
 * @brief   按 /etc/hbos-profile 决定开机进入哪个桌面/会话（纯函数，可宿主机单测）
 *
 * 背景：安装器从第一天就把用户选的桌面写进 `/etc/hbos-profile`
 * （`src/installer_core.c` 的 `write_vfs_text("/etc/hbos-profile", ...)`），
 * 但**全仓库没有任何代码读它** —— 于是 `kde` / `gnome` 这些选项对启动行为
 * 毫无影响，用户以为"选了 KDE 就是 KDE"，实际仍然是写死的那条启动链。
 *
 * 这里把"读到的 profile 字符串 → 该启动哪个会话"做成一个不碰任何内核状态的
 * 纯函数，好处有两条：
 *   1. 启动路径（`src/shell/shell.c` 的 `shell_run()`）只负责"读文件 + 调用 +
 *      执行返回的命令"，选择逻辑不再散落在 if/else 里；
 *   2. 降级规则可以被宿主机穷举单测（`tests/host/test_boot_profile.c`），
 *      包括"gnome 根本没装"这种在 QEMU 里很难断言的分支。
 *
 * 硬性要求：**绝不静默假装支持**。任何一个没真正接上的会话都必须
 * `fallback=1` 且 `note` 里写清原因，由调用方打印到串口/控制台。
 *
 * @layer   boot
 * @owner   src/
 * @stable  internal
 *
 * 依赖    <stdint.h> 与自身；刻意不依赖 string.h/console，便于宿主直编
 * 被依赖  src/shell/shell.c, tests/host/test_boot_profile.c
 *
 * 索引头文件
 *   类型  boot_session_t     解析后应当启动的会话
 *         boot_profile_env_t 解析所需的环境事实（构建类型、KDE 是否真的在）
 *         boot_profile_plan_t 解析结果（会话 + 是否降级 + 给用户看的说明）
 *   宏    BOOT_PROFILE_NOTE_MAX 说明文字缓冲区长度
 *   函数  boot_profile_resolve            profile 文本 → 启动方案
 *         boot_profile_session_command    会话 → 内核 shell 命令名（或 NULL）
 *         boot_profile_session_name       会话 → 人类可读名字
 */
#ifndef HBOS_BOOT_PROFILE_H
#define HBOS_BOOT_PROFILE_H

#include <stdint.h>

/** 说明文字（note）缓冲区长度：够放一句"xx 未安装，回退到 yy" */
#define BOOT_PROFILE_NOTE_MAX 128

/** 解析后应当启动的会话。NONE 表示"profile 没给结论，沿用原有启动选择"。 */
typedef enum {
    BOOT_SESSION_NONE = 0,  /**< 没有 /etc/hbos-profile 或内容无法识别 */
    BOOT_SESSION_KDE,       /**< KDE Plasma 6（scripts/kde-rootfs 那套会话） */
    BOOT_SESSION_HIVE,      /**< HIVE 原生桌面（内建 GUI） */
    BOOT_SESSION_SHELL      /**< 纯命令行 Shell（nogui 的语义） */
} boot_session_t;

/** 解析所需的环境事实。全部由调用方在启动时探测后填入，便于测试构造。 */
typedef struct {
    int gui_build;      /**< 非 0 表示本内核链接了图形桌面（HBOS_ENABLE_GUI） */
    int kde_available;  /**< 非 0 表示 /etc/hbos-autostart 与 /etc/hbos-kde-auto 都在 */
} boot_profile_env_t;

/** 解析结果。 */
typedef struct {
    boot_session_t session;             /**< 应当启动的会话（NONE = 沿用原逻辑） */
    int            fallback;            /**< 非 0 表示请求的会话不可用、已降级 */
    char           requested[16];       /**< 规范化后的请求值（小写，可能为空串） */
    char           note[BOOT_PROFILE_NOTE_MAX]; /**< 要打印给用户的一行说明 */
} boot_profile_plan_t;

/**
 * @brief 把 /etc/hbos-profile 的内容解析成启动方案
 * @param raw 文件内容（可为 NULL；允许前后空白、大小写混写、结尾换行）
 * @param env 环境事实（不可为 NULL）
 * @param out 输出方案（不可为 NULL）
 * @return 0 成功（含"NONE + 未知 profile"这种软失败），-1 参数非法
 */
int boot_profile_resolve(const char *raw, const boot_profile_env_t *env,
                         boot_profile_plan_t *out);

/**
 * @brief 会话对应的内核 shell 命令名
 * @param session 会话
 * @return "kde" / "hive" / NULL（NONE 与 SHELL 不需要执行命令）
 */
const char *boot_profile_session_command(boot_session_t session);

/**
 * @brief 会话的人类可读名字（用于日志）
 * @param session 会话
 * @return 静态字符串，永不返回 NULL
 */
const char *boot_profile_session_name(boot_session_t session);

#endif /* HBOS_BOOT_PROFILE_H */
