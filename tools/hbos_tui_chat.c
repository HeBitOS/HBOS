#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SERVER_PORT 8081
#define MAX_TURNS   16

typedef struct {
    char *role;
    char *content;
} chat_msg_t;

static pid_t g_server_pid = -1;
static int g_anim_enabled = 1;
static int g_think_show = 0;
static int g_cols = 80;
static int g_rows = 25;
static int g_threads = 4;
static double g_last_tg = 0.0;
static double g_last_pp = 0.0;

static chat_msg_t g_msgs[MAX_TURNS * 2 + 2];
static int g_nmsgs = 0;

static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void sleep_ms(int ms) {
    struct timespec req = { ms / 1000, (ms % 1000) * 1000000L };
    nanosleep(&req, NULL);
}

static void cleanup_server(void) {
    if (g_server_pid > 0) {
        kill(g_server_pid, SIGTERM);
        for (int i = 0; i < 10; i++) {
            int st = 0;
            if (waitpid(g_server_pid, &st, WNOHANG) > 0) {
                g_server_pid = -1;
                return;
            }
            sleep_ms(30);
        }
        kill(g_server_pid, SIGKILL);
        waitpid(g_server_pid, NULL, 0);
        g_server_pid = -1;
    }
}

static void on_sigterm(int sig) {
    (void)sig;
    printf("\x1b[r\x1b[%d;1H\x1b[0m\n", g_rows);
    fflush(stdout);
    cleanup_server();
    _exit(0);
}

static void detect_winsize(void) {
    struct winsize ws;
    memset(&ws, 0, sizeof(ws));
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col >= 40 && ws.ws_row >= 12) {
        g_cols = ws.ws_col;
        g_rows = ws.ws_row;
    } else {
        g_cols = 80;
        g_rows = 25;
    }
    if (g_cols > 240) g_cols = 240;
}

/* Pure ASCII right-aligned HUD on row 1 so Flanterm fast-path draws it cleanly in one pass. */
static void update_hud(const char *badge, const char *ansi_color) {
    static int last_len = 0;
    int blen = (int)strlen(badge);
    if (blen > g_cols - 28) blen = g_cols - 28;
    if (blen < 4) return;
    int pad = (last_len > blen) ? (last_len - blen) : 0;
    int total_w = blen + pad;
    int col = g_cols - total_w + 1;
    if (col < 30) col = 30;

    char buf[256];
    int pos = 0;
    pos += snprintf(buf + pos, sizeof(buf) - pos, "\x1b[s\x1b[1;%dH", col);
    for (int i = 0; i < pad; i++) buf[pos++] = ' ';
    pos += snprintf(buf + pos, sizeof(buf) - pos, "%s%.*s\x1b[0m\x1b[u",
                    ansi_color, blen, badge);
    write(STDOUT_FILENO, buf, (size_t)pos);
    last_len = blen;
}

static void draw_chrome(void) {
    printf("\x1b[2J\x1b[1;1H");
    printf("\x1b[1;36m█\x1b[0m \x1b[1;37mHBOS v0.2-beta2\x1b[0m \x1b[90m|\x1b[0m \x1b[32mQwen3-0.6B-Q8\x1b[0m\n");
    printf("\x1b[36m");
    for (int i = 0; i < g_cols; i++) printf("─");
    printf("\x1b[0m");
    printf("\x1b[3;%dr\x1b[3;1H", g_rows);
    fflush(stdout);
    char hud[96];
    snprintf(hud, sizeof(hud), "[ .. INIT | %dT AVX512-VNNI ]", g_threads);
    update_hud(hud, "\x1b[1;33m");
}

static void draw_welcome_banner(void) {
    if (g_anim_enabled) {
        const char *lines[] = {
            "\x1b[38;2;34;211;238m  ██╗  ██╗██████╗  ██████╗ ███████╗     \x1b[38;2;167;139;250m█████╗ ██╗\x1b[0m",
            "\x1b[38;2;56;189;248m  ██║  ██║██╔══██╗██╔═══██╗██╔════╝    \x1b[38;2;139;92;246m██╔══██╗██║\x1b[0m",
            "\x1b[38;2;99;102;241m  ███████║██████╔╝██║   ██║███████╗    \x1b[38;2;52;211;153m███████║██║\x1b[0m",
            "\x1b[38;2;139;92;246m  ██╔══██║██╔══██╗██║   ██║╚════██║    \x1b[38;2;16;185;129m██╔══██║██║\x1b[0m",
            "\x1b[38;2;167;139;250m  ██║  ██║██████╔╝╚██████╔╝███████║    \x1b[38;2;34;211;238m██║  ██║██║\x1b[0m",
            "\x1b[38;2;196;181;253m  ╚═╝  ╚═╝╚═════╝  ╚═════╝ ╚══════╝    \x1b[38;2;103;232;249m╚═╝  ╚═╝╚═╝\x1b[0m",
        };
        for (int i = 0; i < 6; i++) {
            printf("%s\n", lines[i]);
            fflush(stdout);
            sleep_ms(35);
        }
    } else {
        printf("  \x1b[1;36mHBOS AI\x1b[0m | Native Kernel TUI | Qwen3-0.6B-Q8_0 (%d threads)\n", g_threads);
    }
    printf("  \x1b[90m原生 HBOS 内核直连推理 | 指令: \x1b[36m/anim off|on\x1b[90m 开关动画 | \x1b[36m/think show|fold\x1b[90m 思考过程 | \x1b[36m/clear\x1b[90m 清屏 | \x1b[36m/quit\x1b[90m 退出\x1b[0m\n\n");
    fflush(stdout);
}

static int connect_local(int timeout_ms) {
    (void)timeout_ms;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(SERVER_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int check_health(void) {
    int fd = connect_local(150);
    if (fd < 0) return 0;
    const char *req = "GET /health HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
    if (send(fd, req, strlen(req), 0) <= 0) {
        close(fd);
        return 0;
    }
    char resp[512];
    ssize_t n = recv(fd, resp, sizeof(resp) - 1, 0);
    close(fd);
    if (n <= 0) return 0;
    resp[n] = '\0';
    return strstr(resp, " 200 ") != NULL;
}

static void format_wave_bar(char *out, size_t cap, int frame, int width) {
    /* 1-col Box/Block glyphs only so HBOS console renders crisp symmetrical pulse. */
    int pos = 0;
    int period = (width > 2) ? (width - 1) * 2 : 2;
    int center = frame % period;
    if (center >= width) center = period - center;
    for (int i = 0; i < width && pos + 5 < (int)cap; i++) {
        int d = i - center;
        if (d < 0) d = -d;
        const char *g = "─";
        if (d == 0) g = "█";
        else if (d == 1) g = "▓";
        else if (d == 2) g = "▒";
        size_t gl = strlen(g);
        memcpy(out + pos, g, gl);
        pos += (int)gl;
    }
    out[pos] = '\0';
}

static int wait_for_server(void) {
    double t0 = now_sec();
    const char spin_chars[] = "|/-\\";
    int frame = 0;
    for (int iter = 0; iter < 450; iter++) {
        int st = 0;
        if (g_server_pid > 0 && waitpid(g_server_pid, &st, WNOHANG) > 0) {
            printf("\r\x1b[K  \x1b[1;31m[ERR]\x1b[0m llama-server exited early (status=%d)\n", st);
            g_server_pid = -1;
            return -1;
        }
        /* Only probe TCP health once per ~1.0s (first probe after 700ms) so kernel loopback logs
         * and framebuffer scrolling do not slow down model loading! */
        if (iter >= 7 && (iter % 10) == 7 && check_health()) {
            double dt = now_sec() - t0;
            draw_chrome();
            draw_welcome_banner();
            if (g_anim_enabled) {
                printf("  \x1b[1;32m[OK]\x1b[0m \x1b[32m模型加载完成\x1b[0m \x1b[90m(%.2fs | %dT AVX512-VNNI)\x1b[0m\n\n",
                       dt, g_threads);
            } else {
                printf("  [OK] Model ready (%.2fs, %d threads)\n\n", dt, g_threads);
            }
            fflush(stdout);
            char hud[96];
            snprintf(hud, sizeof(hud), "[ >> READY | %dT AVX512-VNNI ]", g_threads);
            update_hud(hud, "\x1b[1;32m");
            return 0;
        }
        double dt = now_sec() - t0;
        if (g_anim_enabled) {
            char bar[96];
            format_wave_bar(bar, sizeof(bar), frame, 14);
            printf("\r\x1b[K  \x1b[1;36m[%c]\x1b[0m \x1b[37m正在载入 Qwen3-0.6B-Q8_0\x1b[0m \x1b[36m[%s]\x1b[0m \x1b[33m%.1fs\x1b[0m",
                   spin_chars[frame & 3], bar, dt);
            fflush(stdout);
            if ((frame & 3) == 0) {
                char hud[96];
                snprintf(hud, sizeof(hud), "[ %c LOADING %.1fs | %dT VNNI ]",
                         spin_chars[(frame >> 2) & 3], dt, g_threads);
                update_hud(hud, "\x1b[1;33m");
            }
        } else if (iter == 0) {
            printf("  Loading Qwen3-0.6B-Q8_0...\n");
            fflush(stdout);
        }
        frame++;
        sleep_ms(90);
    }
    printf("\n  \x1b[1;31m[ERR]\x1b[0m Timed out waiting for llama-server\n");
    return -1;
}

static char *json_escape(const char *s) {
    size_t len = strlen(s);
    char *out = malloc(len * 6 + 4);
    if (!out) return NULL;
    size_t p = 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"') { out[p++] = '\\'; out[p++] = '"'; }
        else if (c == '\\') { out[p++] = '\\'; out[p++] = '\\'; }
        else if (c == '\n') { out[p++] = '\\'; out[p++] = 'n'; }
        else if (c == '\r') { out[p++] = '\\'; out[p++] = 'r'; }
        else if (c == '\t') { out[p++] = '\\'; out[p++] = 't'; }
        else if (c < 0x20) {
            p += (size_t)sprintf(out + p, "\\u%04x", (unsigned)c);
        } else {
            out[p++] = (char)c;
        }
    }
    out[p] = '\0';
    return out;
}

static void append_utf8(char *dst, size_t *pos, size_t cap, uint32_t cp) {
    if (cp < 0x80) {
        if (*pos + 1 < cap) dst[(*pos)++] = (char)cp;
    } else if (cp < 0x800) {
        if (*pos + 2 < cap) {
            dst[(*pos)++] = (char)(0xC0 | (cp >> 6));
            dst[(*pos)++] = (char)(0x80 | (cp & 0x3F));
        }
    } else if (cp < 0x10000) {
        if (*pos + 3 < cap) {
            dst[(*pos)++] = (char)(0xE0 | (cp >> 12));
            dst[(*pos)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            dst[(*pos)++] = (char)(0x80 | (cp & 0x3F));
        }
    }
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int json_extract_str(const char *json, const char *key, char *out, size_t cap) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return 0;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == ':') p++;
    if (*p != '"') return 0;
    p++;
    size_t pos = 0;
    while (*p && *p != '"') {
        if (*p == '\\' && p[1]) {
            p++;
            if (*p == 'n') { if (pos + 1 < cap) out[pos++] = '\n'; }
            else if (*p == 'r') { if (pos + 1 < cap) out[pos++] = '\r'; }
            else if (*p == 't') { if (pos + 1 < cap) out[pos++] = '\t'; }
            else if (*p == '"' || *p == '\\' || *p == '/') { if (pos + 1 < cap) out[pos++] = *p; }
            else if (*p == 'u' && p[1] && p[2] && p[3] && p[4]) {
                int a = hex_val(p[1]), b = hex_val(p[2]), c = hex_val(p[3]), d = hex_val(p[4]);
                if (a >= 0 && b >= 0 && c >= 0 && d >= 0) {
                    uint32_t cp = (uint32_t)((a << 12) | (b << 8) | (c << 4) | d);
                    append_utf8(out, &pos, cap, cp);
                    p += 4;
                }
            }
            p++;
        } else {
            if (pos + 1 < cap) out[pos++] = *p;
            p++;
        }
    }
    out[pos] = '\0';
    return 1;
}

static int json_extract_double(const char *json, const char *key, double *out) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return 0;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == ':') p++;
    if ((*p < '0' || *p > '9') && *p != '-') return 0;
    *out = strtod(p, NULL);
    return 1;
}

static void add_msg(const char *role, const char *content) {
    if (g_nmsgs >= MAX_TURNS * 2 + 1) {
        free(g_msgs[1].role);
        free(g_msgs[1].content);
        free(g_msgs[2].role);
        free(g_msgs[2].content);
        memmove(&g_msgs[1], &g_msgs[3], (size_t)(g_nmsgs - 3) * sizeof(chat_msg_t));
        g_nmsgs -= 2;
    }
    g_msgs[g_nmsgs].role = strdup(role);
    g_msgs[g_nmsgs].content = strdup(content);
    g_nmsgs++;
}

typedef struct {
    int in_think;
    int think_done;
    int think_tokens;
    int answer_tokens;
    int total_tokens;
    int frame;
    double t_start;
    double t_first_tok;
    double t_think_start;
    double t_think_end;
    double t_last_hud;
    double t_last_bar;
    double srv_pp;
    double srv_tg;
    char excerpt[48];
    int excerpt_len;
    char tag_buf[16];
    int tag_len;
    char *ans_acc;
    size_t ans_len;
    size_t ans_cap;
    int started_answer;
} stream_state_t;

static void push_excerpt(stream_state_t *st, const char *s) {
    for (const char *p = s; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c < 0x20 || c >= 0x80) {
            if (c == '\n' || c == ' ') c = ' ';
            else continue;
        }
        if (st->excerpt_len >= 28) {
            memmove(st->excerpt, st->excerpt + 1, 27);
            st->excerpt[27] = (char)c;
            st->excerpt[28] = '\0';
        } else {
            st->excerpt[st->excerpt_len++] = (char)c;
            st->excerpt[st->excerpt_len] = '\0';
        }
    }
}

static void render_think_progress(stream_state_t *st, const char *chunk, int is_reasoning) {
    if (!st->in_think) {
        st->in_think = 1;
        st->t_think_start = now_sec();
        if (!g_anim_enabled) {
            printf("  \x1b[90m[Thinking...]\x1b[0m\n");
            fflush(stdout);
        } else if (g_think_show) {
            printf("  \x1b[35m┌─ 深度思考 ────────────────────────────────────────\x1b[0m\n  \x1b[35m│\x1b[0m ");
            fflush(stdout);
        }
    }
    st->think_tokens++;
    st->total_tokens++;
    if (is_reasoning || chunk[0]) push_excerpt(st, chunk);

    double now = now_sec();
    double dt_gen = now - st->t_first_tok;
    double cur_tps = (st->total_tokens > 1 && dt_gen > 0.02)
                   ? ((double)(st->total_tokens - 1) / dt_gen) : 0.0;
    if (st->srv_tg > 0.1) cur_tps = st->srv_tg;

    if (now - st->t_last_hud >= 0.12) {
        st->t_last_hud = now;
        char hud[96];
        if (cur_tps > 0.5)
            snprintf(hud, sizeof(hud), "[ ** %4.1f tok/s | THINK %dt | %dT ]", cur_tps, st->think_tokens, g_threads);
        else
            snprintf(hud, sizeof(hud), "[ ** THINKING %dt | %dT VNNI ]", st->think_tokens, g_threads);
        update_hud(hud, "\x1b[1;35m");
    }

    if (g_think_show) {
        for (const char *p = chunk; *p; p++) {
            if (*p == '\n') printf("\n  \x1b[35m│\x1b[0m ");
            else putchar(*p);
        }
        fflush(stdout);
    } else if (g_anim_enabled && (now - st->t_last_bar >= 0.10 || st->think_tokens == 1)) {
        st->t_last_bar = now;
        const char spin[] = "|/-\\";
        char bar[96];
        format_wave_bar(bar, sizeof(bar), st->frame++, 12);
        double dt_t = now - st->t_think_start;
        printf("\r\x1b[K  \x1b[1;36m[%c]\x1b[0m \x1b[1;35m深度思考中\x1b[0m \x1b[36m[%s]\x1b[0m \x1b[33m%d tok\x1b[0m \x1b[90m(%.1fs | %.1f t/s)\x1b[0m \x1b[90m\"%s\"\x1b[0m",
               spin[st->frame & 3], bar, st->think_tokens, dt_t, cur_tps, st->excerpt);
        fflush(stdout);
    }
}

static void finish_thinking(stream_state_t *st) {
    if (!st->in_think || st->think_done) return;
    st->in_think = 0;
    st->think_done = 1;
    st->t_think_end = now_sec();
    double dt_t = st->t_think_end - st->t_think_start;
    if (dt_t < 0.01) dt_t = 0.01;
    double tps = (double)st->think_tokens / dt_t;
    if (g_think_show) {
        printf("\n  \x1b[35m└─ 思考完成 (%d tok | %.2fs | %.1f tok/s)\x1b[0m\n\n",
               st->think_tokens, dt_t, tps);
    } else if (g_anim_enabled) {
        printf("\r\x1b[K  \x1b[1;32m[OK]\x1b[0m \x1b[32m思考完成\x1b[0m \x1b[90m(%d tok | %.2fs | %.1f tok/s)\x1b[0m\n\n",
               st->think_tokens, dt_t, tps);
    } else {
        printf("  \x1b[90m[Thought %d tok in %.2fs]\x1b[0m\n", st->think_tokens, dt_t);
    }
    fflush(stdout);
}

static void emit_answer_text(stream_state_t *st, const char *s, size_t len) {
    if (!len) return;
    if (!st->started_answer) {
        st->started_answer = 1;
        printf("  \x1b[1;36mAI >\x1b[0m ");
    }
    fwrite(s, 1, len, stdout);
    fflush(stdout);

    if (st->ans_len + len + 1 > st->ans_cap) {
        size_t ncap = (st->ans_cap ? st->ans_cap * 2 : 2048) + len;
        char *nb = realloc(st->ans_acc, ncap);
        if (nb) { st->ans_acc = nb; st->ans_cap = ncap; }
    }
    if (st->ans_acc && st->ans_len + len < st->ans_cap) {
        memcpy(st->ans_acc + st->ans_len, s, len);
        st->ans_len += len;
        st->ans_acc[st->ans_len] = '\0';
    }
}

static void feed_content_text(stream_state_t *st, const char *chunk) {
    if (!chunk || !*chunk) return;
    if (st->t_first_tok <= 0.0) st->t_first_tok = now_sec();
    st->answer_tokens++;
    st->total_tokens++;

    /* Handle inline <think>...</think> tags if server emits them inside content. */
    const char *p = chunk;
    while (*p) {
        if (!st->in_think && !st->think_done && strncmp(p, "<think>", 7) == 0) {
            render_think_progress(st, "", 0);
            p += 7;
            continue;
        }
        if (st->in_think && strncmp(p, "</think>", 8) == 0) {
            finish_thinking(st);
            p += 8;
            while (*p == '\n') p++;
            continue;
        }
        if (st->in_think) {
            char one[2] = { *p, 0 };
            render_think_progress(st, one, 0);
            p++;
        } else {
            emit_answer_text(st, p, strlen(p));
            break;
        }
    }

    if (!st->in_think) {
        double now = now_sec();
        if (now - st->t_last_hud >= 0.12) {
            st->t_last_hud = now;
            double dt_gen = now - st->t_first_tok;
            double cur_tps = (st->total_tokens > 1 && dt_gen > 0.02)
                           ? ((double)(st->total_tokens - 1) / dt_gen) : 0.0;
            if (st->srv_tg > 0.1) cur_tps = st->srv_tg;
            char hud[96];
            if (cur_tps > 0.5)
                snprintf(hud, sizeof(hud), "[ >> %4.1f tok/s | %dt | %dT VNNI ]",
                         cur_tps, st->total_tokens, g_threads);
            else
                snprintf(hud, sizeof(hud), "[ >> STREAMING %dt | %dT VNNI ]",
                         st->total_tokens, g_threads);
            update_hud(hud, "\x1b[1;36m");
        }
    }
}

static void run_chat_turn(const char *prompt) {
    add_msg("user", prompt);

    size_t body_cap = 8192;
    for (int i = 0; i < g_nmsgs; i++) body_cap += strlen(g_msgs[i].content) * 6 + 64;
    char *body = malloc(body_cap);
    if (!body) return;

    size_t bp = 0;
    bp += (size_t)snprintf(body + bp, body_cap - bp,
                           "{\"model\":\"qwen3\",\"stream\":true,\"stream_options\":{\"include_usage\":true},\"messages\":[");
    for (int i = 0; i < g_nmsgs; i++) {
        char *esc = json_escape(g_msgs[i].content);
        bp += (size_t)snprintf(body + bp, body_cap - bp, "%s{\"role\":\"%s\",\"content\":\"%s\"}",
                               i ? "," : "", g_msgs[i].role, esc ? esc : "");
        free(esc);
    }
    bp += (size_t)snprintf(body + bp, body_cap - bp, "]}");

    int fd = connect_local(2000);
    if (fd < 0) {
        printf("  \x1b[1;31m[ERR]\x1b[0m Cannot connect to local llama-server\n\n");
        free(body);
        return;
    }

    char hdr[512];
    int hlen = snprintf(hdr, sizeof(hdr),
                        "POST /v1/chat/completions HTTP/1.1\r\n"
                        "Host: 127.0.0.1:%d\r\n"
                        "Content-Type: application/json\r\n"
                        "Content-Length: %zu\r\n"
                        "Connection: close\r\n\r\n",
                        SERVER_PORT, bp);
    char *req = malloc((size_t)hlen + bp + 1);
    if (req) {
        memcpy(req, hdr, (size_t)hlen);
        memcpy(req + hlen, body, bp);
        size_t total = (size_t)hlen + bp;
        size_t sent = 0;
        while (sent < total) {
            ssize_t w = send(fd, req + sent, total - sent, 0);
            if (w <= 0) break;
            sent += (size_t)w;
        }
        free(req);
    }
    free(body);

    stream_state_t st;
    memset(&st, 0, sizeof(st));
    st.t_start = now_sec();

    char hud[96];
    snprintf(hud, sizeof(hud), "[ .. PREFILL | %dT AVX512-VNNI ]", g_threads);
    update_hud(hud, "\x1b[1;33m");

    size_t rcap = 16384, rlen = 0;
    char *rbuf = malloc(rcap);
    int header_skipped = 0;
    char token_buf[4096];

    while (rbuf) {
        if (rlen + 4096 >= rcap) {
            rcap *= 2;
            char *nb = realloc(rbuf, rcap);
            if (!nb) break;
            rbuf = nb;
        }
        ssize_t n = recv(fd, rbuf + rlen, 4096, 0);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                sleep_ms(5);
                continue;
            }
            printf("  \x1b[31m[recv err=%d]\x1b[0m\n", errno);
            break;
        }
        if (n == 0) {
            if (!header_skipped && rlen == 0) printf("  \x1b[31m[EOF 0 bytes]\x1b[0m\n");
            break;
        }
        rlen += (size_t)n;
        rbuf[rlen] = '\0';

        if (!header_skipped) {
            char *sep = strstr(rbuf, "\r\n\r\n");
            if (!sep) continue;
            size_t drop = (size_t)(sep - rbuf) + 4;
            memmove(rbuf, rbuf + drop, rlen - drop + 1);
            rlen -= drop;
            header_skipped = 1;
        }

        char *line = rbuf;
        for (;;) {
            char *nl = strchr(line, '\n');
            if (!nl) break;
            *nl = '\0';
            if (nl > line && nl[-1] == '\r') nl[-1] = '\0';
            if (strncmp(line, "data: ", 6) == 0) {
                const char *js = line + 6;
                if (strcmp(js, "[DONE]") != 0) {
                    double v = 0.0;
                    if (json_extract_double(js, "prompt_per_second", &v) && v > 0.1)
                        st.srv_pp = v;
                    if (json_extract_double(js, "predicted_per_second", &v) && v > 0.1)
                        st.srv_tg = v;

                    if (json_extract_str(js, "reasoning_content", token_buf, sizeof(token_buf)) && token_buf[0]) {
                        if (st.t_first_tok <= 0.0) st.t_first_tok = now_sec();
                        render_think_progress(&st, token_buf, 1);
                    }
                    if (json_extract_str(js, "content", token_buf, sizeof(token_buf)) && token_buf[0]) {
                        if (st.in_think && strncmp(token_buf, "</think>", 8) != 0 && !strstr(token_buf, "</think>")) {
                            /* If server switched from reasoning_content to content, finish thinking cleanly. */
                            finish_thinking(&st);
                        }
                        feed_content_text(&st, token_buf);
                    }
                }
            }
            line = nl + 1;
        }
        size_t rem = rlen - (size_t)(line - rbuf);
        memmove(rbuf, line, rem + 1);
        rlen = rem;
    }

    close(fd);
    free(rbuf);
    if (st.in_think) finish_thinking(&st);

    double t_end = now_sec();
    double dt_total = t_end - st.t_start;
    double dt_gen = (st.t_first_tok > 0.0) ? (t_end - st.t_first_tok) : dt_total;
    if (dt_gen < 0.01) dt_gen = 0.01;
    double final_tg = st.srv_tg > 0.1 ? st.srv_tg : ((double)(st.total_tokens > 1 ? st.total_tokens - 1 : st.total_tokens) / dt_gen);
    double final_pp = st.srv_pp;
    g_last_tg = final_tg;
    g_last_pp = final_pp;

    if (st.ans_acc && st.ans_acc[0]) add_msg("assistant", st.ans_acc);
    free(st.ans_acc);

    printf("\n  \x1b[1;33m>>\x1b[90m ");
    if (final_pp > 0.1) printf("PP: \x1b[36m%.1f tok/s\x1b[90m | ", final_pp);
    printf("TG: \x1b[1;32m%.1f tok/s\x1b[90m | %d tokens | %.2fs\x1b[0m\n\n",
           final_tg, st.total_tokens, dt_total);
    fflush(stdout);

    if (final_pp > 0.1)
        snprintf(hud, sizeof(hud), "[ >> %.1f tok/s | PP %.0f t/s | %dT VNNI ]",
                 final_tg, final_pp, g_threads);
    else
        snprintf(hud, sizeof(hud), "[ >> %.1f tok/s | %dT AVX512-VNNI ]",
                 final_tg, g_threads);
    update_hud(hud, "\x1b[1;32m");
}

int main(int argc, char **argv) {
    if (getenv("HBOS_TUI_NO_ANIM") && strcmp(getenv("HBOS_TUI_NO_ANIM"), "1") == 0)
        g_anim_enabled = 0;
    if (access("/etc/hbos-tui-no-anim", F_OK) == 0)
        g_anim_enabled = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--no-anim") == 0) g_anim_enabled = 0;
    }

    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    g_threads = (ncpu > 0) ? (int)ncpu : 1;
    if (g_threads > 8) g_threads = 8;
    unsigned long mask = (g_threads >= 64) ? ~0UL : ((1UL << g_threads) - 1UL);

    char tbuf[16], maskbuf[32];
    snprintf(tbuf, sizeof(tbuf), "%d", g_threads);
    snprintf(maskbuf, sizeof(maskbuf), "0x%lx", mask);

    atexit(cleanup_server);
    signal(SIGINT, on_sigterm);
    signal(SIGTERM, on_sigterm);

    pid_t pid = fork();
    if (pid == 0) {
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) {
            dup2(dn, STDIN_FILENO);
            dup2(dn, STDOUT_FILENO);
            dup2(dn, STDERR_FILENO);
            if (dn > STDERR_FILENO) close(dn);
        }
        char *const sargv[] = {
            "/usr/bin/llama-server",
            "-m", "/models/Qwen3-0.6B-Q8_0.gguf",
            "--host", "127.0.0.1",
            "--port", "8081",
            "-t", tbuf,
            "-c", "2048",
            "-np", "1",
            "-lm", "none",
            "-fa", "on",
            "-ctk", "q8_0",
            "-ctv", "q8_0",
            "--poll", "100",
            "-C", maskbuf,
            "--cpu-strict", "1",
            NULL
        };
        execv(sargv[0], sargv);
        _exit(127);
    }
    g_server_pid = pid;

    detect_winsize();
    draw_chrome();
    draw_welcome_banner();
    if (wait_for_server() < 0) return 1;

    add_msg("system", "You are HBOS AI running natively on HBOS. Answer clearly and concisely.");

    char line[2048];
    for (;;) {
        printf("\x1b[1;36mYou >\x1b[0m ");
        fflush(stdout);
        if (!fgets(line, sizeof(line), stdin)) break;
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = '\0';
        }
        if (len == 0) continue;

        if (strcmp(line, "/quit") == 0 || strcmp(line, "/exit") == 0) {
            break;
        } else if (strcmp(line, "/anim off") == 0) {
            g_anim_enabled = 0;
            printf("  \x1b[33m[OK]\x1b[0m TUI animations OFF (top-right speed HUD stays live).\n\n");
            continue;
        } else if (strcmp(line, "/anim on") == 0) {
            g_anim_enabled = 1;
            printf("  \x1b[32m[OK]\x1b[0m TUI animations ON.\n\n");
            continue;
        } else if (strcmp(line, "/anim") == 0) {
            g_anim_enabled = !g_anim_enabled;
            printf("  \x1b[36m[OK]\x1b[0m TUI animations %s.\n\n", g_anim_enabled ? "ON" : "OFF");
            continue;
        } else if (strcmp(line, "/think show") == 0) {
            g_think_show = 1;
            printf("  \x1b[35m[OK]\x1b[0m Thinking trace EXPANDED.\n\n");
            continue;
        } else if (strcmp(line, "/think fold") == 0) {
            g_think_show = 0;
            printf("  \x1b[35m[OK]\x1b[0m Thinking trace FOLDED (animated pulse card).\n\n");
            continue;
        } else if (strcmp(line, "/clear") == 0) {
            for (int i = 1; i < g_nmsgs; i++) {
                free(g_msgs[i].role);
                free(g_msgs[i].content);
            }
            g_nmsgs = 1;
            draw_chrome();
            draw_welcome_banner();
            char hud[96];
            if (g_last_tg > 0.1)
                snprintf(hud, sizeof(hud), "[ >> %.1f tok/s | PP %.0f t/s | %dT VNNI ]",
                         g_last_tg, g_last_pp, g_threads);
            else
                snprintf(hud, sizeof(hud), "[ >> READY | %dT AVX512-VNNI ]", g_threads);
            update_hud(hud, "\x1b[1;32m");
            continue;
        } else if (strcmp(line, "/help") == 0) {
            printf("  \x1b[36mCommands:\x1b[0m /anim on|off  /think show|fold  /clear  /quit\n\n");
            continue;
        }

        run_chat_turn(line);
    }

    printf("\x1b[r\x1b[%d;1H\x1b[0m\nBye!\n", g_rows);
    cleanup_server();
    return 0;
}
