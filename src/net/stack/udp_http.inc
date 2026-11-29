#define NET_UDP_QUEUE 8
typedef struct { uint8_t pkt[1514]; uint16_t len; } udp_queue_ent_t;
static udp_queue_ent_t g_udp_queue[NET_UDP_QUEUE];
static int g_udp_head;
static int g_udp_tail;
static spinlock_t g_udp_queue_lock;

static uint64_t udp_queue_lock_irqsave(void) {
    uint64_t flags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    spinlock_acquire(&g_udp_queue_lock);
    return flags;
}

static void udp_queue_unlock_irqrestore(uint64_t flags) {
    spinlock_release(&g_udp_queue_lock);
    if (flags & 0x200) __asm__ volatile("sti" ::: "memory");
}

/* Userspace UDP sockets are separate from the kernel DHCP/DNS queue. */
#define UDP_SOCKETS 64
#define UDP_DATAGRAMS 8
#define UDP_PAYLOAD 1472
typedef struct {
    uint32_t ip;
    uint16_t port, size;
    uint8_t data[UDP_PAYLOAD];
} udp_datagram_t;
typedef struct {
    uint32_t refs, peer_ip, bound_ip;
    uint16_t local_port, peer_port;
    unsigned head, count;
    udp_datagram_t packets[UDP_DATAGRAMS];
} udp_socket_t;
static udp_socket_t udp_sockets[UDP_SOCKETS];
static spinlock_t udp_socket_lock;
static uint16_t udp_next_port = 49152;
static uint64_t udp_lock(void) {
    uint64_t flags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    spinlock_acquire(&udp_socket_lock);
    return flags;
}
static void udp_unlock(uint64_t flags) {
    spinlock_release(&udp_socket_lock);
    if (flags & 0x200) __asm__ volatile("sti" ::: "memory");
}
static udp_socket_t *udp_socket(int h) {
    return h >= 0 && h < UDP_SOCKETS && udp_sockets[h].refs ? &udp_sockets[h] : NULL;
}
int net_udp_open(void) {
    uint64_t irq = udp_lock();
    for (int i=0; i<UDP_SOCKETS; i++) if (!udp_sockets[i].refs) {
        memset(&udp_sockets[i],0,sizeof(udp_sockets[i]));
        udp_sockets[i].refs=1;
        udp_unlock(irq); return i;
    }
    udp_unlock(irq); return -ENFILE;
}
int net_udp_retain(int h) {
    uint64_t irq=udp_lock();udp_socket_t *s=udp_socket(h);
    if (s) s->refs++;
    udp_unlock(irq);return s?0:-EBADF;
}
void net_udp_close(int h) {
    uint64_t irq=udp_lock();udp_socket_t *s=udp_socket(h);
    if (s && --s->refs==0) memset(s,0,sizeof(*s));
    udp_unlock(irq);
}
static int udp_bind_locked(udp_socket_t *s, uint16_t port) {
    for (unsigned attempt=0; attempt<16384; attempt++) {
        uint16_t candidate=port?port:udp_next_port++;
        if (udp_next_port < 49152) udp_next_port=49152;
        int taken=0;
        for (int i=0;i<UDP_SOCKETS;i++)
            if (&udp_sockets[i]!=s && udp_sockets[i].refs && udp_sockets[i].local_port==candidate) {taken=1;break;}
        if (!taken) {s->local_port=candidate;return 0;}
        if (port) break;
    }
    return -EADDRINUSE;
}
int net_udp_bind(int h,uint16_t port) {
    uint64_t irq=udp_lock();udp_socket_t *s=udp_socket(h);
    int r=s?udp_bind_locked(s,port):-EBADF;udp_unlock(irq);return r;
}
int net_udp_bind_address(int h,uint32_t ip,uint16_t port) {
    uint64_t irq=udp_lock();udp_socket_t *s=udp_socket(h);
    int r=s?udp_bind_locked(s,port):-EBADF;
    if(s && !r)s->bound_ip=ip;
    udp_unlock(irq);return r;
}
int net_udp_connect(int h,uint32_t ip,uint16_t port) {
    uint64_t irq=udp_lock();udp_socket_t *s=udp_socket(h);int r=-EBADF;
    if (s) {r=s->local_port?0:udp_bind_locked(s,0);s->peer_ip=ip;s->peer_port=port;}
    udp_unlock(irq);return r;
}
int net_udp_name(int h,int peer,uint32_t *ip,uint16_t *port) {
    uint64_t irq=udp_lock();udp_socket_t *s=udp_socket(h);
    if(s) {*ip=peer?s->peer_ip:ntohl(primary.ip);*port=peer?s->peer_port:s->local_port;}
    int r=!s?-EBADF:peer&&!s->peer_port?-ENOTCONN:0;
    udp_unlock(irq);return r;
}
int net_udp_ready(int h) {
    uint64_t irq=udp_lock();udp_socket_t *s=udp_socket(h);
    int r=s?(int)s->count:-EBADF;udp_unlock(irq);return r;
}
int net_udp_send(int h,uint32_t ip,uint16_t port,const void *data,size_t count) {
    if(count>UDP_PAYLOAD)return -EMSGSIZE;
    uint64_t irq=udp_lock();udp_socket_t *s=udp_socket(h);uint16_t sport=0;int r=-EBADF;
    if(s) {
        if(!port){ip=s->peer_ip;port=s->peer_port;}
        r=s->local_port?0:udp_bind_locked(s,0);sport=s->local_port;
    }
    udp_unlock(irq);if(r)return r;if(!port)return -EDESTADDRREQ;
    uint32_t destination=htonl(ip);
    uint32_t hop=((destination&primary.netmask)==(primary.ip&primary.netmask))?destination:primary.gateway;
    uint8_t mac[6];if(arp_resolve(hop,mac)<0)return -EHOSTUNREACH;
    return send_udp_raw(mac,primary.ip,destination,sport,port,data,(uint16_t)count)<0?-EIO:(int)count;
}
int net_udp_recv(int h,void *data,size_t count,uint32_t *ip,uint16_t *port,int peek) {
    static volatile uint32_t dns_udp_debug_count;
    uint64_t irq=udp_lock();udp_socket_t *s=udp_socket(h);int r=-EBADF;
    int dns_response=0,dns_debug=0;uint32_t datagram_size=0;
    if(s && !s->count)r=-EAGAIN;
    else if(s) {
        udp_datagram_t *p=&s->packets[s->head];size_t n=p->size;
        datagram_size=p->size;
        if(n>count)n=count;memcpy(data,p->data,n);if(ip)*ip=p->ip;if(port)*port=p->port;r=(int)n;
        dns_response=!peek && p->port==DNS_PORT && n==p->size;
        if (p->port == DNS_PORT &&
            __atomic_fetch_add(&dns_udp_debug_count, 1, __ATOMIC_RELAXED) < 16)
            dns_debug = 1;
        if(!peek){s->head=(s->head+1)%UDP_DATAGRAMS;s->count--;}
    }
    udp_unlock(irq);
    char query_name[256] = {0};
    uint32_t question_end = 0;
    uint16_t query_type = 0;
    int parsed_question = r > 0 && datagram_size == (uint32_t)r &&
        dns_parse_question((const uint8_t *)data, datagram_size, query_name,
                           sizeof(query_name), &query_type,
                           &question_end) == 0;
    int synthetic_a = dns_response && parsed_question && query_type == 1 &&
        dns_has_synthetic_a((const uint8_t *)data, datagram_size,
                            query_name, sizeof(query_name), &question_end);
    if (dns_debug) {
        console_puts("[DNS-UDP] reply type=");
        net_diag_udec(parsed_question ? query_type : 0);
        console_puts(" name=");
        console_puts(query_name[0] ? query_name : "?");
        console_puts(" synthetic=");
        console_puts(synthetic_a ? "yes\n" : "no\n");
    }
    if (synthetic_a) {
        uint32_t answer = 0;
        if (net_dns_doh_resolve(query_name, &answer) == 0) {
            uint32_t response_length = dns_make_a_response(
                (uint8_t *)data, (uint32_t)count, question_end, answer);
            if (response_length) {
                r = (int)response_length;
            }
        } else {
            /* Never leak synthetic 198.18.x.x fake-IPs into Chromium/Electron's
             * DNS cache; drop the poisoned reply so the resolver retries. */
            r = 0;
        }
    }
    return r;
}
static int udp_socket_deliver(const uint8_t *pkt,uint16_t len) {
    if(len<42)return 0;
    const eth_hdr_t *eth=(const eth_hdr_t *)pkt;
    const ipv4_hdr_t *ip=(const ipv4_hdr_t *)(pkt+sizeof(*eth));
    unsigned ihl=(ip->ver_ihl&15)*4;
    if(ntohs(eth->type)!=ETH_TYPE_IP || ip->proto!=IP_PROTO_UDP || ihl<20 || len<14+ihl+8)return 0;
    const udp_hdr_t *udp=(const udp_hdr_t *)((const uint8_t *)ip+ihl);
    unsigned size=ntohs(udp->len);if(size<8 || size>len-14-ihl || size-8>UDP_PAYLOAD)return 0;
    uint16_t dport=ntohs(udp->dst),sport=ntohs(udp->src);uint32_t source=ntohl(ip->src);
    uint64_t irq=udp_lock();
    for(int i=0;i<UDP_SOCKETS;i++) {
        udp_socket_t *s=&udp_sockets[i];
        if(!s->refs || !s->local_port || s->local_port!=dport ||
           (s->bound_ip && s->bound_ip!=ntohl(ip->dst)) ||
           (s->peer_port && (s->peer_port!=sport || s->peer_ip!=source)))continue;
        if(s->count<UDP_DATAGRAMS) {
            udp_datagram_t *p=&s->packets[(s->head+s->count)%UDP_DATAGRAMS];
            p->ip=source;p->port=sport;p->size=size-8;memcpy(p->data,(const uint8_t *)udp+8,size-8);s->count++;
        }
        udp_unlock(irq);return 1;
    }
    udp_unlock(irq);return 0;
}

void net_udp_queue(const uint8_t *pkt, uint16_t len) {
    if (udp_socket_deliver(pkt,len)) return;
    uint64_t irq = udp_queue_lock_irqsave();
    int next = (g_udp_tail + 1) % NET_UDP_QUEUE;
    if (next == g_udp_head || len > sizeof(g_udp_queue[0].pkt)) {
        udp_queue_unlock_irqrestore(irq);
        return;
    }
    memcpy(g_udp_queue[g_udp_tail].pkt, pkt, len);
    g_udp_queue[g_udp_tail].len = len;
    g_udp_tail = next;
    udp_queue_unlock_irqrestore(irq);
}

/* 只消费回调认领（返回非 0）的包：多个 UDP 等待者（DNS/NTP/DHCP）并发时，
 * 某个等待者排空队列不能把别人的响应也一起丢掉——否则后到的响应永远等不到
 * 认领者，DNS 就会超时。回调不认领的包留在队列里等对应的等待者来取。
 * 认领语义由各回调实现：dns_cb/dhcp_cb/ntp_cb 只在 ID/XID 匹配时返回 1。 */
void net_udp_drain(int (*cb)(const uint8_t *, uint16_t, void *), void *arg) {
    uint64_t irq = udp_queue_lock_irqsave();
    if (g_udp_head == g_udp_tail) {
        udp_queue_unlock_irqrestore(irq);
        return;
    }
    int head = g_udp_head, tail = g_udp_tail;
    int w = head, r = head;
    while (r != tail) {
        if (cb(g_udp_queue[r].pkt, g_udp_queue[r].len, arg)) {
            r = (r + 1) % NET_UDP_QUEUE;      /* 认领：跳过 */
        } else {
            if (w != r) g_udp_queue[w] = g_udp_queue[r];
            w = (w + 1) % NET_UDP_QUEUE;
            r = (r + 1) % NET_UDP_QUEUE;
        }
    }
    g_udp_tail = w;                            /* 全认领时 head==tail==w，队列空 */
    udp_queue_unlock_irqrestore(irq);
}

int net_pkt_is_udp(const uint8_t *pkt, uint16_t len) {
    if (len < sizeof(eth_hdr_t) + 20) return 0;
    const eth_hdr_t *eth = (const eth_hdr_t *)pkt;
    if (ntohs(eth->type) != ETH_TYPE_IP) return 0;
    const ipv4_hdr_t *ip = (const ipv4_hdr_t *)(pkt + sizeof(eth_hdr_t));
    return ip->proto == IP_PROTO_UDP;
}

/**
 * @brief 解析 HTTP 响应头里的 Content-Length（十进制），返回 -1 表示没有/非法。
 * @param hdr_end 输出头部结束偏移（"\r\n\r\n" 之后），未找到头部时为 0
 */
static long http_content_length(const uint8_t *resp, uint32_t len, uint32_t *hdr_end) {
    uint32_t limit = len < 16384u ? len : 16384u;
    for (uint32_t i = 0; i + 3 < limit; i++) {
        if (resp[i] != '\r' || resp[i + 1] != '\n' ||
            resp[i + 2] != '\r' || resp[i + 3] != '\n') continue;
        uint32_t hend = i + 4;
        if (hdr_end) *hdr_end = hend;
        /* 在头部区域内找 Content-Length（大小写不敏感，忽略前导空白） */
        for (uint32_t j = 0; j + 15 < hend; j++) {
            if (resp[j] != '\r' && resp[j] != '\n') continue;
            uint32_t k = j + 1;
            const char *key = "content-length:";
            uint32_t m = 0;
            while (key[m] && k + m < hend) {
                uint8_t ch = resp[k + m];
                if (ch >= 'A' && ch <= 'Z') ch = (uint8_t)(ch - 'A' + 'a');
                if (ch != (uint8_t)key[m]) break;
                m++;
            }
            if (key[m]) continue;
            k += m;
            while (k < hend && (resp[k] == ' ' || resp[k] == '\t')) k++;
            if (k >= hend || resp[k] < '0' || resp[k] > '9') continue;
            long value = 0;
            while (k < hend && resp[k] >= '0' && resp[k] <= '9') {
                value = value * 10 + (resp[k] - '0');
                if (value > 0x7FFFFFFF) return -1;
                k++;
            }
            return value;
        }
        return -1;
    }
    return -1;
}

/**
 * @brief HTTP 响应完整性判定（§6.1.7 约束 A2）。
 *
 * 旧代码只在 total==0 时报错，短读被静默当成功（正是"wget 无报错但少字节"
 * 的来源）。这里在响应看起来是完整 HTTP 报文时校验：
 *   - 带 Content-Length 的响应必须收满该长度；
 *   - 头部完整但没有 Content-Length（HTTP/1.0 服务端用 close 定界）时必须
 *     收到 FIN 才算收全；
 *   - 头部本身就被截断在中间时判为截断。
 * 返回 1 完整，0 明确截断。
 */
static int http_response_complete(const uint8_t *resp, uint32_t total, int saw_fin) {
    uint32_t hdr_end = 0;
    if (total < 12u || memcmp(resp, "HTTP/", 5) != 0) return 1;
    long clen = http_content_length(resp, total, &hdr_end);
    if (clen >= 0) return (uint32_t)clen <= total - hdr_end;
    if (hdr_end) return saw_fin;
    return 0;
}

/**
 * @brief 一次性完成 TCP 连接、发送请求、接收响应、关闭连接的完整交互
 * @param ip 目标 IP 地址（网络字节序）
 * @param port 目标端口号
 * @param request 请求数据
 * @param request_len 请求长度
 * @param response 响应输出缓冲区
 * @param response_cap 响应缓冲区容量
 * @param response_len 输出实际接收到的响应长度
 * @return 0 成功，-1 失败
 */
int net_tcp_exchange(uint32_t ip, uint16_t port, const uint8_t *request, uint32_t request_len,
                     uint8_t *response, uint32_t response_cap, uint32_t *response_len) {
    if (!request || !request_len || !response || !response_len || response_cap == 0 || port == 0 ||
        request_len > TCP_MSS) {
        set_error("bad tcp exchange");
        return -1;
    }
    net_tcp_conn_t conn;
    if (net_tcp_connect(ip, port, &conn) < 0) return -1;
    if (net_tcp_send(&conn, request, request_len) < 0) {
        net_tcp_close(&conn);
        return -1;
    }
    /* §6.1.1 直接原因：旧代码是 `for (int i = 0; i < 80; ...)` —— 因为
     * e1000_poll 认领一个包就返回（589）而 tcp_dispatch_cb 对数据段返回 1，
     * net_tcp_recv 每轮只吃进一个 TCP 段，于是 80 次迭代 = 恰好 80 段，
     * 与文件大小/分段大小无关地把传输砍断（113760 字节 = 80 段边界）。
     * 迭代次数绝不能当"总传输量预算"用：这里改成只由协议事件决定终止
     * ——收到 FIN 且缓冲排空（EOF）、RST、响应缓冲写满、或响应收全
     * （Content-Length 满足 / 无长度定界且已 FIN）；再加一个 PIT 绝对
     * 截止时间兜底，避免对端彻底挂死时无限自旋（PERFORMANCE.md §5 待办
     * #11：旧循环每轮 80000 自旋、无截止，这里用 4 轮 × 小自旋 + 截止）。 */
    uint64_t deadline = net_deadline_after_ms(NET_TCP_EXCHANGE_TIMEOUT_MS);
    uint32_t total = 0;
    uint32_t hdr_end = 0;
    long clen = -2;   /* -2 = 头部还没收全，尚未判定；-1 = 头部完整但无 Content-Length */
    int saw_fin = 0;
    /* 空闲判定基于墙钟而非轮数：每轮耗时并不固定（自旋次数、PIT 频率、
     * 驱动实现都会影响），按轮数折算出的等待时间无法保证覆盖对端 RTO。 */
    uint64_t idle_deadline = net_deadline_after_ms(NET_TCP_EXCHANGE_IDLE_MS);
    int saw_progress = 0;
    while (total + 1 < response_cap && net_before_deadline(deadline)) {
        uint32_t got = 0;
        if (net_tcp_recv(&conn, response + total, response_cap - total - 1, &got, 4) < 0) break;
        total += got;
        if (!conn.open) { saw_fin = 1; break; }   /* 收到 FIN 且缓冲排空 = EOF */
        if (got) {
            saw_progress = 1;
            /* 有进展就把空闲窗口整体后移，等价于"连续 N 毫秒零字节" */
            idle_deadline = net_deadline_after_ms(NET_TCP_EXCHANGE_IDLE_MS);
            /* §6.1.7 约束 A2：已知 Content-Length 时收满即完成，不再等 FIN
             * （HTTP/1.1 keep-alive 服务端可能不关连接）。头部只解析一次。 */
            if (clen == -2) {
                long v = http_content_length(response, total, &hdr_end);
                if (v >= 0) clen = v;
                else if (hdr_end) clen = -1;
            }
            if (clen >= 0 && (uint32_t)clen <= total - hdr_end) break;
        } else if (saw_progress && !net_before_deadline(idle_deadline)) {
            /* 已有正文但连续 NET_TCP_EXCHANGE_IDLE_MS 零字节：对端停发。
             * 必须先有进展才允许走这条：连接刚建立、请求刚发出时对端还在
             * 处理，此时零字节是正常的（首个响应尚未到达），交给 30s 绝对
             * 兜底，否则慢启动的服务端会被误判。 */
            break;
        }
    }
    /* 诊断：把"为什么停下"打出来。
     * 大响应截断时，必须区分：对端发了 FIN（连接正常结束但没发完）、
     * 空闲判定超时（本端提前放弃）、recv 出错、还是响应缓冲写满。 */
    {
        extern void net_diag_udec(uint64_t v);
        console_puts("[HTTP-LOOP] total=");
        net_diag_udec(total);
        console_puts(" cap=");
        net_diag_udec((uint64_t)response_cap);
        console_puts(" clen=");
        net_diag_udec((uint64_t)(clen < 0 ? 0 : clen));
        console_puts((clen < 0) ? "(none)" : "");
        console_puts(" hdr_end=");
        net_diag_udec(hdr_end);
        console_puts(" fin=");
        net_diag_udec((uint64_t)saw_fin);
        console_puts(" open=");
        net_diag_udec((uint64_t)(conn.open ? 1 : 0));
        console_puts("\n");
    }
    net_tcp_close(&conn);
    response[total < response_cap ? total : response_cap - 1] = 0;
    *response_len = total;
    if (!total) {
        set_error("tcp response timeout");
        return -1;
    }
    /* §6.1.7 约束 A2：旧代码只在 total==0 时报错，短读被静默当成功——
     * 这正是"wget 无报错却少字节"的出处（2805-2808）。现在明确截断
     * （头部/Content-Length 可判定且未收满）必须报错，不再伪装成功。 */
    int complete = (clen >= 0) ? ((uint32_t)clen <= total - hdr_end)
                               : http_response_complete(response, total, saw_fin);
    if (!complete) {
        set_error("tcp response truncated");
        return -1;
    }
    return 0;
}

/**
 * @brief 发送 HTTP 请求，支持自定义方法（GET/POST 等）
 * @param method HTTP 方法字符串
 * @param host 主机名（用于 Host 头）
 * @param ip 目标 IP 地址（网络字节序）
 * @param port 目标端口号
 * @param path 请求路径
 * @param out 响应输出缓冲区
 * @param out_cap 缓冲区容量
 * @param out_len 输出实际响应长度
 * @return 0 成功，-1 失败
 */
int net_http_request(const char *method, const char *host, uint32_t ip, uint16_t port,
                     const char *path, char *out, uint32_t out_cap, uint32_t *out_len) {
    if (!method || !host || !path || !out || !out_len || out_cap == 0 || port == 0) {
        set_error("bad http request");
        return -1;
    }
    char req[1024];
    uint32_t n = 0;
    const char *b = " HTTP/1.0\r\nHost: ";
    const char *c = "\r\nConnection: close\r\nAccept-Encoding: identity\r\n"
                    "User-Agent: Mozilla/5.0 (Windows NT 10.0; Win64; x64) "
                    "AppleWebKit/537.36 (KHTML, like Gecko) "
                    "Chrome/131.0.0.0 Safari/537.36\r\n\r\n";
    for (const char *p = method; *p && n < sizeof(req); p++) req[n++] = *p;
    if (n < sizeof(req)) req[n++] = ' ';
    for (const char *p = path; *p && n < sizeof(req); p++) req[n++] = *p;
    for (const char *p = b; *p && n < sizeof(req); p++) req[n++] = *p;
    for (const char *p = host; *p && n < sizeof(req); p++) req[n++] = *p;
    for (const char *p = c; *p && n < sizeof(req); p++) req[n++] = *p;
    return net_tcp_exchange(ip, port, (const uint8_t *)req, n, (uint8_t *)out, out_cap, out_len);
}

/**
 * @brief 发送 HTTP GET 请求的便捷封装
 * @param host 主机名
 * @param ip 目标 IP 地址（网络字节序）
 * @param port 目标端口号
 * @param path 请求路径
 * @param out 响应输出缓冲区
 * @param out_cap 缓冲区容量
 * @param out_len 输出实际响应长度
 * @return 0 成功，-1 失败
 */
int net_http_get(const char *host, uint32_t ip, uint16_t port, const char *path,
                 char *out, uint32_t out_cap, uint32_t *out_len) {
    return net_http_request("GET", host, ip, port, path, out, out_cap, out_len);
}

/**
 * @brief 将点分十进制 IPv4 字符串解析为网络字节序的 32 位整数
 * @param s 点分十进制字符串（如 "192.168.1.1"）
 * @return 网络字节序的 IPv4 地址，格式无效时返回 0
 */
uint32_t net_parse_ipv4(const char *s) {
    if (!s) return 0;
    uint32_t parts[4] = {0,0,0,0};
    for (int i = 0; i < 4; i++) {
        if (*s < '0' || *s > '9') return 0;
        while (*s >= '0' && *s <= '9') {
            parts[i] = parts[i] * 10 + (uint32_t)(*s++ - '0');
            if (parts[i] > 255) return 0;
        }
        if (i < 3) { if (*s++ != '.') return 0; }
    }
    if (*s) return 0;
    return htonl((parts[0] << 24) | (parts[1] << 16) | (parts[2] << 8) | parts[3]);
}

/**
 * @brief 将网络字节序的 32 位 IPv4 地址转换为点分十进制字符串
 * @param ip IPv4 地址（网络字节序）
 * @param out 输出缓冲区（至少 16 字节）
 */
void net_ipv4_to_str(uint32_t ip, char out[16]) {
    uint32_t h = ntohl(ip);
    uint8_t p[4] = {(uint8_t)(h >> 24), (uint8_t)(h >> 16), (uint8_t)(h >> 8), (uint8_t)h};
    uint32_t n = 0;
    for (int i = 0; i < 4; i++) {
        char tmp[3]; int t = 0;
        do { tmp[t++] = (char)('0' + (p[i] % 10)); p[i] /= 10; } while (p[i]);
        while (t--) out[n++] = tmp[t];
        if (i != 3) out[n++] = '.';
    }
    out[n] = 0;
}

/* beta5 M5: 之前这里是一整套全局单变量（listen_port/listen_peer/...），
 * net_tcp_accept() 一进来就 `if (!listen_syn_acked) return -1;` ——但
 * listen_syn_acked 只有 accept_cb() 自己能置位，而 accept_cb() 只在这同
 * 一个"已经 syn_acked"的门槛后面才会被 net_poll() 调用。也就是说全新
 * listen() 之后第一次 accept() 永远在真正开始收包之前就直接失败退出，
 * httpd 的 `while(1){ accept(); continue; }` 循环会原地空转，从来碰不到
 * 网络——不是"同一时间只能一个连接"，是压根一个都建立不起来（QEMU
 * hostfwd + curl 实测复现：请求发出去后 httpd 侧从没打印过一行日志）。
 *
 * 现在改成一张小的"待处理连接"表：每收到一个 SYN 都在表里认领一个空
 * 位（不再要求"必须已经有一个在等"），accept() 对表里还没发过 SYN-ACK
 * 的项发 SYN-ACK，对已经完成三次握手的项直接摘下来交给调用方——这样
 * 一次 accept() 循环期间收到的第二个客户端 SYN 不会被无声丢弃，而是排
 * 在表里等下一次 accept() 调用来处理，不用等前一个连接完全处理完。 */
