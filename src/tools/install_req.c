/**
 * @file    install_req.c
 * @brief   /dev/hbos-install-req 的实现（请求校验、状态回报、内核侧执行）
 *
 * 设计说明见 install_req.h 的文件头。这里只强调三件实现上的取舍：
 *
 * 1. **执行走 cmd_execute()，不复制安装逻辑**。请求文本被原样交给内核
 *    shell 的命令解析器，因此 GUI 触发的安装与人在控制台敲
 *    `hbos-install --auto ...` 走的是同一份代码。任何"GUI 专用安装路径"
 *    都会随时间与真实路径分叉，这正是本次要修的病根。
 *
 * 2. **专用内核任务轮询，不用中断**。安装是长事务（分区表 → 格式化 →
 *    写 GRUB → 拷内核 → 写配置），必须在普通任务上下文里跑；写入口只做
 *    "记下请求 + 置 pending"，立刻返回，避免 bash 的 write() 被安装过程
 *    卡死几十秒。
 *
 * 3. **状态是只读快照**。每次 read() 都从偏移 0 返回当前状态全文，
 *    GUI 侧不需要维护游标，也不需要 seek。
 */
#include "install_req.h"

#include "../core/task.h"
#include "../devfs.h"
#include "../errno.h"
#include "../graphics/graphics.h"
#include "../shell/shell.h"
#include "../string.h"
#include "../sys/stat.h"
#include "../vfs.h"

/* ── 与安装器核心的窄接口 ────────────────────────────────────────
 *
 * 只为了"让 GUI 能读到真实结果与进度"，不给它任何写入口。实现在
 * src/tools/installer.c，见那里的 tool_installer_last_result /
 * tool_installer_set_progress_sink。 */
extern int tool_installer_last_result(void);
extern void tool_installer_set_progress_sink(void (*sink)(int pct, const char *msg));

/* ── 状态机 ────────────────────────────────────────────────────── */

#define REQ_STATUS_MAX 160

static char req_cmd[INSTALL_REQ_MAX + 1];   /* 待执行/正在执行的命令行 */
static volatile int req_pending;            /* 1 = 有请求等着被执行 */
static volatile int req_running;            /* 1 = 安装任务正在跑 */
static int req_started;                     /* 设备与任务已注册（幂等） */

static char req_status[REQ_STATUS_MAX];
static int  req_last_pct;

/** 覆盖写状态文本（单写者：写入口 / 安装任务，均为短串拷贝） */
static void req_set_status(const char *text) {
    int i = 0;
    if (!text) text = "";
    for (; text[i] && i < REQ_STATUS_MAX - 1; i++) req_status[i] = text[i];
    req_status[i] = '\0';
}

static void req_append(char *dst, int cap, const char *src) {
    int pos = 0;
    if (!dst || !src) return;
    while (pos + 1 < cap && dst[pos]) pos++;
    for (int i = 0; src[i] && pos + 1 < cap; i++) dst[pos++] = src[i];
    dst[pos] = '\0';
}

static void req_append_int(char *dst, int cap, int v) {
    char tmp[12];
    int n = 0;
    unsigned int u = (v < 0) ? 0u : (unsigned int)v;
    do { tmp[n++] = (char)('0' + (u % 10u)); u /= 10u; } while (u && n < 11);
    if (v < 0) req_append(dst, cap, "-");
    while (n--) {
        char one[2];
        one[0] = tmp[n];
        one[1] = '\0';
        req_append(dst, cap, one);
    }
}

/* ── 请求校验 ────────────────────────────────────────────────────
 *
 * 见 install_req.h 的"安全边界"。校验失败返回 NULL（原因写进 *why），
 * 成功返回去掉首尾空白与结尾换行后的命令文本指针（指向入参缓冲区）。 */

static int req_is_space(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

/** 白名单：字母数字与 ` . _ : / = + -`。刻意不含任何 shell 元字符。 */
static int req_char_ok(char c) {
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) return 1;
    if (c >= '0' && c <= '9') return 1;
    switch (c) {
        case ' ': case '.': case '_': case ':':
        case '/': case '=': case '+': case '-':
            return 1;
        default:
            return 0;
    }
}

/**
 * @brief 校验一条安装请求
 * @param raw   用户态写入的原始字节（可含结尾换行，允许被就地修改）
 * @param len   字节数
 * @param why   失败原因（成功时置空）
 * @return 指向 raw 内部的合法命令文本；不合法返回 NULL
 */
static char *req_validate(char *raw, uint32_t len, const char **why) {
    uint32_t i;
    if (!raw || len == 0) { *why = "空请求"; return NULL; }

    /* 去掉结尾的换行/空白（bash 的 echo / printf 都会带一个 '\n'）。 */
    while (len > 0 && req_is_space(raw[len - 1])) len--;
    raw[len] = '\0';
    if (len == 0) { *why = "空请求"; return NULL; }

    /* 中间不允许出现换行：一条 write 只能是一条命令。 */
    for (i = 0; i < len; i++) {
        if (raw[i] == '\n' || raw[i] == '\r') { *why = "只接受单行请求"; return NULL; }
    }
    for (i = 0; i < len; i++) {
        if (!req_char_ok(raw[i])) { *why = "请求含非法字符"; return NULL; }
    }

    /* 前导空白跳过。 */
    char *cmd = raw;
    while (*cmd == ' ' || *cmd == '\t') cmd++;

    /* 必须以 hbos-install 开头，且后面是空白或行尾（挡住 hbos-installx）。 */
    static const char kPrefix[] = "hbos-install";
    for (i = 0; kPrefix[i]; i++) {
        if (cmd[i] != kPrefix[i]) { *why = "只接受 hbos-install 命令"; return NULL; }
    }
    if (cmd[i] != '\0' && cmd[i] != ' ' && cmd[i] != '\t') {
        *why = "只接受 hbos-install 命令";
        return NULL;
    }

    *why = "";
    return cmd;
}

/* ── 设备读写回调 ──────────────────────────────────────────────── */

static int install_req_write(vfs_node_t *node, uint32_t offset,
                             const void *buf, uint32_t count) {
    (void)node; (void)offset;
    if (!buf || count == 0) return -EINVAL;
    if (count > INSTALL_REQ_MAX) return -EINVAL;

    if (req_running || req_pending) {
        req_set_status("rejected 上一个安装请求仍在执行\n");
        return -EBUSY;
    }

    /* 复制到私有缓冲再校验：不改调用方的内存，也保证 req_cmd 始终是
     * 一条完整的、以 NUL 结尾的命令。 */
    char scratch[INSTALL_REQ_MAX + 1];
    memcpy(scratch, buf, count);
    scratch[count] = '\0';

    const char *why = "";
    char *cmd = req_validate(scratch, count, &why);
    if (!cmd) {
        req_set_status("rejected ");
        req_append(req_status, REQ_STATUS_MAX, why);
        req_append(req_status, REQ_STATUS_MAX, "\n");
        console_puts("[INSTALL-REQ] 拒绝请求: ");
        console_puts(why);
        console_puts("\r\n");
        return -EINVAL;
    }

    int i = 0;
    for (; cmd[i] && i < INSTALL_REQ_MAX; i++) req_cmd[i] = cmd[i];
    req_cmd[i] = '\0';

    req_last_pct = 0;
    req_set_status("queued\n");
    req_pending = 1;

    console_puts("[INSTALL-REQ] 已接受: ");
    console_puts(req_cmd);
    console_puts("\r\n");
    return (int)count;
}

static int install_req_read(vfs_node_t *node, uint32_t offset,
                            void *buf, uint32_t count) {
    (void)node;
    if (!buf) return -EINVAL;
    /* 只读快照：每次从 0 开始给全文，GUI 不必维护游标。 */
    uint32_t len = (uint32_t)strlen(req_status);
    if (offset >= len) return 0;
    uint32_t avail = len - offset;
    if (count > avail) count = avail;
    memcpy(buf, req_status + offset, count);
    return (int)count;
}

static const vfs_ops_t install_req_ops = {
    .read = install_req_read,
    .write = install_req_write,
};

/* ── 进度与结果回报 ────────────────────────────────────────────── */

/** inst_execute 的进度回调 → 设备状态文本（GUI 靠它显示进度条）。 */
static void install_req_progress(int pct, const char *msg) {
    req_last_pct = pct;
    req_set_status("running ");
    req_append_int(req_status, REQ_STATUS_MAX, pct);
    req_append(req_status, REQ_STATUS_MAX, "% ");
    req_append(req_status, REQ_STATUS_MAX, msg ? msg : "");
    req_append(req_status, REQ_STATUS_MAX, "\n");
}

/* ── 后台执行任务 ──────────────────────────────────────────────── */

static void install_req_task(void *arg) {
    (void)arg;
    for (;;) {
        if (!req_pending) {
            task_sleep_ticks(10);   /* 100 Hz 下约 100 ms 轮询一次 */
            continue;
        }

        req_pending = 0;
        req_running = 1;
        req_set_status("running 0% 开始执行\n");

        console_puts("[INSTALL-REQ] 开始执行: ");
        console_puts(req_cmd);
        console_puts("\r\n");

        /* 与人在控制台输入完全相同的路径。 */
        cmd_execute(req_cmd);

        req_running = 0;
        int rc = tool_installer_last_result();
        if (rc == 0) {
            req_set_status("done 安装完成\n");
            console_puts("[INSTALL-REQ] 完成: 安装成功\r\n");
        } else if (rc == -1) {
            req_set_status("failed 安装失败（详见控制台日志）\n");
            console_puts("[INSTALL-REQ] 完成: 安装失败\r\n");
        } else {
            /* -2：命令没有走到 inst_execute（例如参数非法、没检测到磁盘）。
             * 不能报 done，否则 GUI 会骗用户"装好了"。 */
            req_set_status("failed 命令未执行安装（参数错误或无可写磁盘）\n");
            console_puts("[INSTALL-REQ] 完成: 命令未执行安装\r\n");
        }
    }
}

/* ── 注册 ──────────────────────────────────────────────────────── */

void tool_install_req_init(void) {
    if (req_started) return;
    req_started = 1;

    vfs_node_t *node = devfs_new_node();
    if (!node) {
        console_puts("[INSTALL-REQ] 无法分配 /dev 节点，GUI 安装通路不可用\r\n");
        return;
    }
    strncpy(node->name, INSTALL_REQ_PATH, VFS_MAX_NAME - 1);
    node->name[VFS_MAX_NAME - 1] = '\0';
    node->type = VFS_NODE_CHARDEV;
    node->mode = S_IFCHR | 0666;
    node->ops = &install_req_ops;
    node->private_data = 0;
    node->size = 0;

    req_set_status("idle\n");
    tool_installer_set_progress_sink(install_req_progress);

    /* 后台任务：写入口只置 pending，真正的安装在这里跑。 */
    int tid = task_create("install-req", install_req_task, 0);
    if (tid < 0) {
        console_puts("[INSTALL-REQ] 无法创建安装任务，GUI 安装通路不可用\r\n");
        return;
    }
    console_puts("[INSTALL-REQ] ");
    console_puts(INSTALL_REQ_PATH);
    console_puts(" ready\r\n");
}
