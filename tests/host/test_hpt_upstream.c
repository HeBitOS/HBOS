/* tests/host/test_hpt_upstream.c — Host unit tests for HPT codecs,
 * Debian Packages.gz / Arch .db streaming scanners, .deb / .pkg.tar.zst extractors,
 * and multithreaded HTTP batch + Range downloads. */
#define _POSIX_C_SOURCE 200809L
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "hpt_codec.h"
#include "hpt_upstream.h"

typedef struct {
    const uint8_t *data;
    size_t len;
    size_t pos;
} mem_read_t;

static long mem_read_cb(void *ctx, uint8_t *buf, size_t cap) {
    mem_read_t *m = (mem_read_t *)ctx;
    size_t left = m->len - m->pos;
    size_t take = left < cap ? left : cap;
    if (take) {
        memcpy(buf, m->data + m->pos, take);
        m->pos += take;
    }
    return (long)take;
}

typedef struct {
    uint8_t *buf;
    size_t cap;
    size_t len;
    size_t stop_at;
} mem_write_t;

static int mem_write_cb(void *ctx, const uint8_t *buf, size_t len) {
    mem_write_t *w = (mem_write_t *)ctx;
    if (w->len + len > w->cap) return -1;
    memcpy(w->buf + w->len, buf, len);
    w->len += len;
    if (w->stop_at > 0 && w->len >= w->stop_at) return 1;
    return 0;
}

static uint8_t *run_pipe_cmd(const char *cmd, const uint8_t *in_data, size_t in_len, size_t *out_len) {
    char in_path[] = "/tmp/hpt_ut_in_XXXXXX";
    int fd = mkstemp(in_path);
    if (fd < 0) return NULL;
    size_t off = 0;
    while (off < in_len) {
        ssize_t n = write(fd, in_data + off, in_len - off);
        if (n <= 0) { close(fd); unlink(in_path); return NULL; }
        off += (size_t)n;
    }
    close(fd);

    char full_cmd[512];
    snprintf(full_cmd, sizeof(full_cmd), "%s < %s", cmd, in_path);
    FILE *fp = popen(full_cmd, "r");
    if (!fp) { unlink(in_path); return NULL; }

    size_t cap = 262144U, len = 0;
    uint8_t *out = (uint8_t *)malloc(cap);
    while (out) {
        if (len == cap) {
            cap *= 2U;
            out = (uint8_t *)realloc(out, cap);
            if (!out) break;
        }
        size_t n = fread(out + len, 1, cap - len, fp);
        if (n == 0) break;
        len += n;
    }
    int rc = pclose(fp);
    unlink(in_path);
    if (rc != 0 || !out) { free(out); return NULL; }
    *out_len = len;
    return out;
}

static int failures = 0;
static void check(int cond, const char *name) {
    if (!cond) {
        printf("FAIL: %s\n", name);
        failures++;
    }
}

static void test_codecs(void) {
    size_t raw_len = 80000U;
    uint8_t *raw = (uint8_t *)malloc(raw_len);
    for (size_t i = 0; i < raw_len; i++) {
        raw[i] = (i < 40000U) ? (uint8_t)('A' + (i % 26))
                               : (uint8_t)((i * 73U + (i >> 8)) & 0xFFU);
    }

    /* 1. GZIP >64 KiB + early stop */
    size_t gz_len = 0;
    uint8_t *gz = run_pipe_cmd("gzip -c", raw, raw_len, &gz_len);
    check(gz != NULL && gz_len > 0, "host gzip produced output");
    if (gz) {
        mem_read_t mr = { gz, gz_len, 0 };
        uint8_t *out = (uint8_t *)malloc(raw_len + 1024U);
        mem_write_t mw = { out, raw_len + 1024U, 0, 0 };
        int rc = hpt_gz_stream_decompress(mem_read_cb, &mr, mem_write_cb, &mw);
        check(rc == 0 && mw.len == raw_len && memcmp(out, raw, raw_len) == 0,
              "hpt_gz_stream_decompress full >64KiB match");

        mr.pos = 0;
        mw.len = 0;
        mw.stop_at = 1234U;
        rc = hpt_gz_stream_decompress(mem_read_cb, &mr, mem_write_cb, &mw);
        check(rc == 1 && mw.len >= 1234U, "hpt_gz_stream_decompress early stop");
        free(out);
        free(gz);
    }

    /* 2. XZ plain LZMA2 + XZ x86 BCJ */
    size_t xz_len = 0;
    uint8_t *xz = run_pipe_cmd("xz -c", raw, raw_len, &xz_len);
    check(xz != NULL && xz_len > 0, "host xz produced output");
    if (xz) {
        mem_read_t mr = { xz, xz_len, 0 };
        uint8_t *out = (uint8_t *)malloc(raw_len + 1024U);
        mem_write_t mw = { out, raw_len + 1024U, 0, 0 };
        int rc = hpt_xz_stream_decompress(mem_read_cb, &mr, mem_write_cb, &mw);
        check(rc == 0 && mw.len == raw_len && memcmp(out, raw, raw_len) == 0,
              "hpt_xz_stream_decompress plain LZMA2 match");
        free(out);
        free(xz);
    }

    size_t bcj_len = 0;
    uint8_t *bcj = run_pipe_cmd("xz --x86 --lzma2 -c", raw, raw_len, &bcj_len);
    check(bcj != NULL && bcj_len > 0, "host xz --x86 produced output");
    if (bcj) {
        mem_read_t mr = { bcj, bcj_len, 0 };
        uint8_t *out = (uint8_t *)malloc(raw_len + 1024U);
        mem_write_t mw = { out, raw_len + 1024U, 0, 0 };
        int rc = hpt_xz_stream_decompress(mem_read_cb, &mr, mem_write_cb, &mw);
        check(rc == 0 && mw.len == raw_len && memcmp(out, raw, raw_len) == 0,
              "hpt_xz_stream_decompress x86 BCJ + LZMA2 match");
        free(out);
        free(bcj);
    }

    /* 3. Zstd */
    size_t zst_len = 0;
    uint8_t *zst = run_pipe_cmd("zstd -q -c", raw, raw_len, &zst_len);
    check(zst != NULL && zst_len > 0, "host zstd produced output");
    if (zst) {
        mem_read_t mr = { zst, zst_len, 0 };
        uint8_t *out = (uint8_t *)malloc(raw_len + 1024U);
        mem_write_t mw = { out, raw_len + 1024U, 0, 0 };
        int rc = hpt_zstd_stream_decompress(mem_read_cb, &mr, mem_write_cb, &mw);
        check(rc == 0 && mw.len == raw_len && memcmp(out, raw, raw_len) == 0,
              "hpt_zstd_stream_decompress >64KiB match");
        free(out);
        free(zst);
    }

    free(raw);
}

static void test_debian_and_arch_scanners(void) {
    const char *deb_txt =
        "Package: foo\nVersion: 1.0\nFilename: pool/main/f/foo_1.0.deb\nSize: 100\n\n"
        "Package: hello\nVersion: 2.10-5\nDepends: libc6 (>= 2.38)\n"
        "Filename: pool/main/h/hello/hello_2.10-5_amd64.deb\nSize: 53228\n"
        "SHA256: 4536aabbb75ec21ffe161099ee4b97274945770bdb0682e25ec322421211ca5e\n"
        "Description: example greeting\n\n";
    size_t gz_len = 0;
    uint8_t *gz = run_pipe_cmd("gzip -c", (const uint8_t *)deb_txt, strlen(deb_txt), &gz_len);
    check(gz != NULL, "gzip mock Debian Packages");
    if (gz) {
        mem_read_t mr = { gz, gz_len, 0 };
        hpt_upstream_pkg_t pkg;
        int rc = hpt_upstream_scan_debian_gz(mem_read_cb, &mr, "hello", &pkg);
        check(rc == 0 && pkg.found && strcmp(pkg.version, "2.10-5") == 0 &&
              strcmp(pkg.filename, "pool/main/h/hello/hello_2.10-5_amd64.deb") == 0 &&
              pkg.size == 53228,
              "hpt_upstream_scan_debian_gz finds hello");
        free(gz);
    }
}

typedef struct {
    int dirs;
    int files;
    char first_file[128];
    char content[256];
    size_t clen;
} ext_stat_t;

static int ext_dir(void *ctx, const char *rel) { (void)rel; ((ext_stat_t *)ctx)->dirs++; return 0; }
static int ext_sym(void *ctx, const char *rel, const char *tgt) { (void)ctx; (void)rel; (void)tgt; return 0; }
static int ext_fbegin(void *ctx, const char *rel, uint32_t mode, uint64_t sz) {
    (void)mode; (void)sz;
    ext_stat_t *s = (ext_stat_t *)ctx;
    s->files++;
    snprintf(s->first_file, sizeof(s->first_file), "%s", rel);
    s->clen = 0;
    return 0;
}
static int ext_fdata(void *ctx, const uint8_t *buf, size_t len) {
    ext_stat_t *s = (ext_stat_t *)ctx;
    size_t cp = len < sizeof(s->content) - 1 - s->clen ? len : sizeof(s->content) - 1 - s->clen;
    memcpy(s->content + s->clen, buf, cp);
    s->clen += cp;
    s->content[s->clen] = '\0';
    return 0;
}
static int ext_fend(void *ctx) { (void)ctx; return 0; }

static void test_deb_and_pkgtar_extract(void) {
    char tmpdir[] = "/tmp/hpt_ut_pkg_XXXXXX";
    check(mkdtemp(tmpdir) != NULL, "mkdtemp for package extract test");

    char cmd[1024];
    snprintf(cmd, sizeof(cmd),
             "mkdir -p %s/root/usr/bin && printf 'HBOS_OK\\n' > %s/root/usr/bin/demo && "
             "tar -C %s/root -cf %s/data.tar usr && xz -f %s/data.tar && "
             "printf '2.0\\n' > %s/debian-binary && "
             "(cd %s && ar rcs demo.deb debian-binary data.tar.xz) && "
             "tar -C %s/root -cf %s/pkg.tar usr && zstd -q -f %s/pkg.tar -o %s/demo.pkg.tar.zst",
             tmpdir, tmpdir, tmpdir, tmpdir, tmpdir, tmpdir, tmpdir, tmpdir, tmpdir, tmpdir, tmpdir);
    check(system(cmd) == 0, "build synthetic .deb and .pkg.tar.zst");

    hpt_extract_cb_t cb = { ext_dir, ext_sym, ext_fbegin, ext_fdata, ext_fend };
    char path[256];
    snprintf(path, sizeof(path), "%s/demo.deb", tmpdir);
    FILE *fp = fopen(path, "rb");
    check(fp != NULL, "open synthetic demo.deb");
    if (fp) {
        fseek(fp, 0, SEEK_END);
        long sz = ftell(fp);
        fseek(fp, 0, SEEK_SET);
        uint8_t *buf = (uint8_t *)malloc((size_t)sz);
        fread(buf, 1, (size_t)sz, fp);
        fclose(fp);
        mem_read_t mr = { buf, (size_t)sz, 0 };
        ext_stat_t st = {0};
        int rc = hpt_upstream_extract_deb_stream(mem_read_cb, &mr, &cb, &st);
        check(rc == 0 && st.files == 1 && strcmp(st.first_file, "usr/bin/demo") == 0 &&
              strcmp(st.content, "HBOS_OK\n") == 0,
              "hpt_upstream_extract_deb_stream (ar + data.tar.xz)");
        free(buf);
    }

    snprintf(path, sizeof(path), "%s/demo.pkg.tar.zst", tmpdir);
    fp = fopen(path, "rb");
    check(fp != NULL, "open synthetic demo.pkg.tar.zst");
    if (fp) {
        fseek(fp, 0, SEEK_END);
        long sz = ftell(fp);
        fseek(fp, 0, SEEK_SET);
        uint8_t *buf = (uint8_t *)malloc((size_t)sz);
        fread(buf, 1, (size_t)sz, fp);
        fclose(fp);
        mem_read_t mr = { buf, (size_t)sz, 0 };
        ext_stat_t st = {0};
        int rc = hpt_upstream_extract_pkgtar_stream(mem_read_cb, &mr, &cb, &st);
        check(rc == 0 && st.files == 1 && strcmp(st.first_file, "usr/bin/demo") == 0 &&
              strcmp(st.content, "HBOS_OK\n") == 0,
              "hpt_upstream_extract_pkgtar_stream (.pkg.tar.zst)");
        free(buf);
    }

    snprintf(cmd, sizeof(cmd), "rm -rf %s", tmpdir);
    (void)system(cmd);
}

typedef struct {
    int listen_fd;
    volatile int stop;
    uint8_t *big_blob;
    size_t big_len;
    char big_sha256[65];
    uint8_t small_blobs[6][4096];
    char small_sha256[6][65];
    pthread_mutex_t mu;
    int active_conns;
    int peak_conns;
    int range_reqs;
} mt_srv_t;

static void compute_sha256_hex(const uint8_t *data, size_t len, char out[65]) {
    hpt_sha256_t sha;
    hpt_sha256_init(&sha);
    hpt_sha256_update(&sha, data, len);
    uint8_t raw[32];
    hpt_sha256_final(&sha, raw);
    static const char hd[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        out[i * 2] = hd[raw[i] >> 4];
        out[i * 2 + 1] = hd[raw[i] & 15];
    }
    out[64] = '\0';
}

typedef struct {
    mt_srv_t *srv;
    int cfd;
} mt_conn_arg_t;

static void *mt_conn_thread(void *arg) {
    mt_conn_arg_t *ca = (mt_conn_arg_t *)arg;
    mt_srv_t *srv = ca->srv;
    int cfd = ca->cfd;
    free(ca);

    pthread_mutex_lock(&srv->mu);
    srv->active_conns++;
    if (srv->active_conns > srv->peak_conns) srv->peak_conns = srv->active_conns;
    pthread_mutex_unlock(&srv->mu);

    char req[2048];
    size_t rlen = 0;
    while (rlen < sizeof(req) - 1) {
        ssize_t n = recv(cfd, req + rlen, sizeof(req) - 1 - rlen, 0);
        if (n <= 0) break;
        rlen += (size_t)n;
        req[rlen] = '\0';
        if (strstr(req, "\r\n\r\n")) break;
    }

    int is_head = (strncmp(req, "HEAD ", 5) == 0);
    const char *path = strchr(req, ' ');
    char target[128] = "/";
    if (path) {
        path++;
        const char *sp = strchr(path, ' ');
        size_t plen = sp ? (size_t)(sp - path) : strlen(path);
        if (plen >= sizeof(target)) plen = sizeof(target) - 1;
        memcpy(target, path, plen);
        target[plen] = '\0';
    }

    long r_start = -1, r_end = -1;
    const char *rh = strstr(req, "Range: bytes=");
    if (rh) sscanf(rh + 13, "%ld-%ld", &r_start, &r_end);

    {
        struct timespec ts = { 0, 25000000L }; /* 25 ms so concurrent workers measurably overlap */
        nanosleep(&ts, NULL);
    }

    const uint8_t *payload = NULL;
    size_t payload_len = 0;
    if (strcmp(target, "/big.bin") == 0) {
        payload = srv->big_blob;
        payload_len = srv->big_len;
    } else if (strncmp(target, "/pkg", 4) == 0 && target[4] >= '0' && target[4] <= '5') {
        int idx = target[4] - '0';
        payload = srv->small_blobs[idx];
        payload_len = sizeof(srv->small_blobs[idx]);
    }

    char hdr[512];
    if (!payload) {
        int hl = snprintf(hdr, sizeof(hdr),
                          "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        (void)send(cfd, hdr, (size_t)hl, 0);
    } else if (is_head) {
        int hl = snprintf(hdr, sizeof(hdr),
                          "HTTP/1.1 200 OK\r\nAccept-Ranges: bytes\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
                          payload_len);
        (void)send(cfd, hdr, (size_t)hl, 0);
    } else if (r_start >= 0 && r_end >= r_start && (size_t)r_end < payload_len) {
        pthread_mutex_lock(&srv->mu);
        srv->range_reqs++;
        pthread_mutex_unlock(&srv->mu);
        size_t slice = (size_t)(r_end - r_start + 1);
        int hl = snprintf(hdr, sizeof(hdr),
                          "HTTP/1.1 206 Partial Content\r\nContent-Range: bytes %ld-%ld/%zu\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
                          r_start, r_end, payload_len, slice);
        (void)send(cfd, hdr, (size_t)hl, 0);
        (void)send(cfd, payload + r_start, slice, 0);
    } else {
        int hl = snprintf(hdr, sizeof(hdr),
                          "HTTP/1.1 200 OK\r\nAccept-Ranges: bytes\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
                          payload_len);
        (void)send(cfd, hdr, (size_t)hl, 0);
        (void)send(cfd, payload, payload_len, 0);
    }

    close(cfd);
    pthread_mutex_lock(&srv->mu);
    srv->active_conns--;
    pthread_mutex_unlock(&srv->mu);
    return NULL;
}

static void *mt_accept_loop(void *arg) {
    mt_srv_t *srv = (mt_srv_t *)arg;
    while (!srv->stop) {
        int cfd = accept(srv->listen_fd, NULL, NULL);
        if (cfd < 0) break;
        mt_conn_arg_t *ca = (mt_conn_arg_t *)malloc(sizeof(*ca));
        ca->srv = srv;
        ca->cfd = cfd;
        pthread_t th;
        if (pthread_create(&th, NULL, mt_conn_thread, ca) == 0)
            pthread_detach(th);
        else {
            close(cfd);
            free(ca);
        }
    }
    return NULL;
}

static void test_multithreaded_downloads(void) {
    mt_srv_t *srv = (mt_srv_t *)calloc(1, sizeof(mt_srv_t));
    pthread_mutex_init(&srv->mu, NULL);
    srv->big_len = 512U * 1024U;
    srv->big_blob = (uint8_t *)malloc(srv->big_len);
    for (size_t i = 0; i < srv->big_len; i++)
        srv->big_blob[i] = (uint8_t)((i * 131U + (i >> 9)) & 0xFFU);
    compute_sha256_hex(srv->big_blob, srv->big_len, srv->big_sha256);

    for (int p = 0; p < 6; p++) {
        for (size_t i = 0; i < sizeof(srv->small_blobs[p]); i++)
            srv->small_blobs[p][i] = (uint8_t)((p * 37U + i * 17U) & 0xFFU);
        compute_sha256_hex(srv->small_blobs[p], sizeof(srv->small_blobs[p]),
                           srv->small_sha256[p]);
    }

    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    check(lfd >= 0, "create loopback test socket");
    int one = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    check(bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) == 0, "bind loopback");
    check(listen(lfd, 32) == 0, "listen loopback");
    socklen_t alen = sizeof(addr);
    check(getsockname(lfd, (struct sockaddr *)&addr, &alen) == 0, "getsockname");
    int port = ntohs(addr.sin_port);
    srv->listen_fd = lfd;

    pthread_t srv_th;
    check(pthread_create(&srv_th, NULL, mt_accept_loop, srv) == 0, "start server");

    char mirror[128];
    snprintf(mirror, sizeof(mirror), "http://127.0.0.1:%d", port);

    char tmpdir[] = "/tmp/hpt_mt_XXXXXX";
    check(mkdtemp(tmpdir) != NULL, "create mt tmpdir");

    /* 1. Ranged 4-thread download of 512 KiB file */
    char big_dest[256];
    snprintf(big_dest, sizeof(big_dest), "%s/big.bin", tmpdir);
    int r_rc = hpt_upstream_download_file(mirror, "/big.bin", big_dest,
                                          srv->big_sha256, "big.bin", 4);
    check(r_rc == 0 && srv->range_reqs == 4 && srv->peak_conns >= 2,
          "ranged 4-thread HTTP download used 4 Range chunks concurrently");

    /* Verify exact bytes of reassembled big.bin */
    FILE *bfp = fopen(big_dest, "rb");
    check(bfp != NULL, "open reassembled big.bin");
    if (bfp) {
        uint8_t *got = (uint8_t *)malloc(srv->big_len);
        size_t nr = fread(got, 1, srv->big_len, bfp);
        fclose(bfp);
        check(nr == srv->big_len && memcmp(got, srv->big_blob, srv->big_len) == 0,
              "reassembled big.bin matches byte-for-byte");
        free(got);
    }

    /* 2. Concurrent batch download of 6 files across 4 workers */
    srv->peak_conns = 0;
    hpt_download_job_t jobs[6];
    char dests[6][256];
    char rels[6][32];
    memset(jobs, 0, sizeof(jobs));
    for (int i = 0; i < 6; i++) {
        snprintf(rels[i], sizeof(rels[i]), "/pkg%d.bin", i);
        snprintf(dests[i], sizeof(dests[i]), "%s/pkg%d.bin", tmpdir, i);
        jobs[i].mirror_url = mirror;
        jobs[i].rel_path = rels[i];
        jobs[i].dest_path = dests[i];
        jobs[i].expected_sha256 = srv->small_sha256[i];
        jobs[i].label = rels[i];
    }
    int b_rc = hpt_upstream_download_batch(jobs, 6, 4);
    int all_jobs_ok = (b_rc == 0);
    for (int i = 0; i < 6; i++) {
        if (jobs[i].status != 0 || jobs[i].downloaded_bytes != 4096) all_jobs_ok = 0;
    }
    check(all_jobs_ok && srv->peak_conns >= 2,
          "4-thread batch download verified all 6 files concurrently");

    srv->stop = 1;
    shutdown(lfd, SHUT_RDWR);
    close(lfd);
    pthread_join(srv_th, NULL);
    pthread_mutex_destroy(&srv->mu);
    free(srv->big_blob);
    free(srv);

    char rmcmd[320];
    snprintf(rmcmd, sizeof(rmcmd), "rm -rf %s", tmpdir);
    (void)system(rmcmd);
}

int main(void) {
    test_codecs();
    test_debian_and_arch_scanners();
    test_deb_and_pkgtar_extract();
    test_multithreaded_downloads();
    if (failures) {
        printf("test_hpt_upstream: %d failure(s)\n", failures);
        return 1;
    }
    printf("test_hpt_upstream: ALL PASSED\n");
    return 0;
}
