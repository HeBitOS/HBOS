/* tests/host/test_boot_profile.c — /etc/hbos-profile → 启动会话的降级矩阵。
 *
 * 为什么必须放宿主机跑：这条链路的错误形态是"**静默**当成别的桌面启动"，
 * 在 QEMU 里表现为"开机画面看起来正常"，极难断言；而它的全部输入只有
 * (profile 文本, 构建类型, KDE 是否在) 三个变量，完全可以在宿主上穷举。
 *
 * 被测代码是 src/boot_profile.c 的**原文件**，不做符号改名（它不依赖内核
 * string.h / VFS / console），所以这里直接 #include 源码，连 .c 都不用另编。
 */
#include <stdio.h>
#include <string.h>

#include "../../src/boot_profile.c"

static int failures;
#define CHECK(e) do { if (!(e)) { printf("  [FAIL] %s:%d %s\n", __FILE__, __LINE__, #e); failures++; } } while (0)

static boot_profile_plan_t run(const char *raw, int gui, int kde) {
    boot_profile_env_t env;
    boot_profile_plan_t plan;
    env.gui_build = gui;
    env.kde_available = kde;
    memset(&plan, 0xAA, sizeof(plan));   /* 先填垃圾，验证函数确实写满字段 */
    CHECK(boot_profile_resolve(raw, &env, &plan) == 0);
    return plan;
}

static int note_has(const boot_profile_plan_t *p, const char *needle) {
    return strstr(p->note, needle) != NULL;
}

int main(void) {
    boot_profile_plan_t p;

    printf("[PROFILE] kde：KDE 真在 → 直接进 KDE\n");
    p = run("kde\n", 1, 1);
    CHECK(p.session == BOOT_SESSION_KDE);
    CHECK(p.fallback == 0);
    CHECK(p.note[0] == '\0');
    CHECK(strcmp(boot_profile_session_command(p.session), "kde") == 0);

    printf("[PROFILE] kde：KDE 缺标记 → 降级 HIVE 且必须说明原因\n");
    p = run("kde", 1, 0);
    CHECK(p.session == BOOT_SESSION_HIVE);
    CHECK(p.fallback == 1);
    CHECK(note_has(&p, "kde"));
    CHECK(note_has(&p, "回退到 hive"));
    CHECK(strcmp(boot_profile_session_command(p.session), "hive") == 0);

    printf("[PROFILE] kde：no-GUI 构建 → 降级 SHELL\n");
    p = run("kde\n", 0, 1);
    CHECK(p.session == BOOT_SESSION_SHELL);
    CHECK(p.fallback == 1);
    CHECK(note_has(&p, "回退到 shell"));
    CHECK(boot_profile_session_command(p.session) == NULL);

    printf("[PROFILE] hive：GUI 构建 → HIVE，不降级\n");
    p = run("hive\n", 1, 0);
    CHECK(p.session == BOOT_SESSION_HIVE);
    CHECK(p.fallback == 0);
    CHECK(p.note[0] == '\0');

    printf("[PROFILE] hive：no-GUI 构建 → SHELL 且说明\n");
    p = run("hive", 0, 0);
    CHECK(p.session == BOOT_SESSION_SHELL);
    CHECK(p.fallback == 1);
    CHECK(note_has(&p, "no-GUI"));

    printf("[PROFILE] gnome：rootfs 根本没装 → 必须降级并打印，绝不静默\n");
    p = run("gnome\n", 1, 1);
    CHECK(p.session == BOOT_SESSION_HIVE);
    CHECK(p.fallback == 1);
    CHECK(note_has(&p, "gnome"));
    CHECK(note_has(&p, "GNOME Shell"));
    CHECK(note_has(&p, "回退到 hive"));
    /* 同一个 gnome 在 no-GUI 构建下退到 shell，而不是假装有图形 */
    p = run("gnome", 0, 0);
    CHECK(p.session == BOOT_SESSION_SHELL);
    CHECK(p.fallback == 1);

    printf("[PROFILE] nogui → SHELL，不降级\n");
    p = run("nogui\n", 1, 1);
    CHECK(p.session == BOOT_SESSION_SHELL);
    CHECK(p.fallback == 0);

    printf("[PROFILE] 空/缺失 → NONE，完全不干预原有启动选择\n");
    p = run(NULL, 1, 1);
    CHECK(p.session == BOOT_SESSION_NONE);
    CHECK(p.fallback == 0);
    CHECK(p.note[0] == '\0');
    p = run("", 1, 1);
    CHECK(p.session == BOOT_SESSION_NONE);
    p = run("\n\n   \t\r\n", 1, 1);
    CHECK(p.session == BOOT_SESSION_NONE);
    p = run("# 只有注释\n", 1, 1);
    CHECK(p.session == BOOT_SESSION_NONE);

    printf("[PROFILE] 大小写/空白/行尾注释/CRLF 都要容错\n");
    p = run("  KDE  \r\n", 1, 1);
    CHECK(p.session == BOOT_SESSION_KDE);
    CHECK(strcmp(p.requested, "kde") == 0);
    p = run("GnOmE # 我想要的桌面\n", 1, 1);
    CHECK(p.session == BOOT_SESSION_HIVE);
    CHECK(p.fallback == 1);
    CHECK(strcmp(p.requested, "gnome") == 0);
    p = run("\tNoGui\r\n", 1, 1);
    CHECK(p.session == BOOT_SESSION_SHELL);

    printf("[PROFILE] 未知取值 → NONE + 提示，不猜\n");
    p = run("xfce\n", 1, 1);
    CHECK(p.session == BOOT_SESSION_NONE);
    CHECK(p.fallback == 0);
    CHECK(note_has(&p, "xfce"));
    CHECK(note_has(&p, "未知取值"));

    printf("[PROFILE] 超长输入不得溢出（缓冲区必须截断）\n");
    {
        char big[512];
        memset(big, 'z', sizeof(big) - 1);
        big[sizeof(big) - 1] = '\0';
        p = run(big, 1, 1);
        CHECK(p.session == BOOT_SESSION_NONE);
        CHECK(strlen(p.requested) < sizeof(p.requested));
        CHECK(strlen(p.note) < sizeof(p.note));
    }

    printf("[PROFILE] 会话名/命令映射自洽\n");
    CHECK(strcmp(boot_profile_session_name(BOOT_SESSION_KDE), "kde") == 0);
    CHECK(strcmp(boot_profile_session_name(BOOT_SESSION_HIVE), "hive") == 0);
    CHECK(strcmp(boot_profile_session_name(BOOT_SESSION_SHELL), "shell") == 0);
    CHECK(boot_profile_session_name(BOOT_SESSION_NONE) != NULL);
    CHECK(boot_profile_session_command(BOOT_SESSION_NONE) == NULL);
    CHECK(boot_profile_session_command(BOOT_SESSION_SHELL) == NULL);

    printf("[PROFILE] 参数校验\n");
    {
        boot_profile_env_t env = {1, 1};
        CHECK(boot_profile_resolve("kde", NULL, &p) == -1);
        CHECK(boot_profile_resolve("kde", &env, NULL) == -1);
    }

    if (failures) {
        printf("test_boot_profile: FAIL (%d failures)\n", failures);
        return 1;
    }
    printf("test_boot_profile: PASS\n");
    return 0;
}
