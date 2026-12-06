#define TCP_PENDING_MAX 128

/* 网卡驱动的 poll 循环（比如 e1000_poll）每处理完一个包，不管回调是不是
 * 真的"用上"了它，都会立刻把对应的 RX 描述符标记为空闲、可以被下一个
 * 包覆盖（"d->status = 0;" 无条件执行）——这个驱动层面没有另外留一份
 * 收包缓冲。所以三次握手最后一个 ACK 如果和客户端的请求数据挤在同一个
 * 包里（很常见：TCP 允许 ACK 捎带数据），或者数据包紧跟着单独的 ACK
 * 包到达、恰好也被这次 accept_cb 的同一轮 poll 看到，那这段数据在
 * accept_cb 手里就已经从网卡环形缓冲区里被取走了——如果 accept_cb 不
 * 顺手接住它，之后 net_tcp_recv() 用 tcp_cb 再去 poll 就永远看不到这个
 * 包了（已经被覆盖），实测复现：curl 发 GET 请求，httpd 侧 net_tcp_recv
 * 读到的永远是空的。rx_stage 就是用来在 accept_cb 里接住这份"卡在握手
 * 阶段"的数据，net_tcp_accept() 摘取连接时把它转交给 conn->rx_buf，
 * net_tcp_recv() 本来就会优先看 conn->rx_len 是否已经有数据。 */
#define TCP_PENDING_STAGE_CAP 2048

typedef struct {
    int      in_use;
    uint16_t port;         /* 监听端口，用于区分同一张表服务不同端口的场景 */
    uint32_t peer;
    uint16_t peer_port;
    uint8_t  peer_mac[6];
    uint32_t peer_seq;     /* 对端下一个期望序列号（= 收到的 SYN.seq + 1） */
    uint32_t isn;          /* 我们这边选的初始序列号，accept() 发 SYN-ACK 时才分配 */
    uint16_t win_adv;      /* SYN-ACK 通告过的窗口（= 当时 rx_stage 剩余空间） */
    int      syn_acked;    /* 已经发过 SYN-ACK，等对端最后一个 ACK */
    int      established;  /* 三次握手完成，等 accept() 取走 */
    int      accepting;    /* 一个 accept() 已预留此队列项 */
    uint8_t  rx_stage[TCP_PENDING_STAGE_CAP];
    uint32_t rx_stage_len;
} tcp_pending_t;

/* 多监听端口：内容引擎（Chromium 本地服务）常同时监听多个端口 */
#define NET_LISTEN_MAX 32
static uint16_t listen_ports[NET_LISTEN_MAX];
static int listen_port_count;

static int net_listen_has(uint16_t port) {
    for (int i = 0; i < listen_port_count; i++)
        if (listen_ports[i] == port) return 1;
    return 0;
}

static tcp_pending_t g_pending[TCP_PENDING_MAX];
static spinlock_t tcp_pending_lock;

static uint64_t tcp_pending_lock_irqsave(void) {
    uint64_t flags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    spinlock_acquire(&tcp_pending_lock);
    return flags;
}

static void tcp_pending_unlock_irqrestore(uint64_t flags) {
    spinlock_release(&tcp_pending_lock);
    if (flags & 0x200) __asm__ volatile("sti" ::: "memory");
}

static int tcp_pending_find(uint32_t peer, uint16_t peer_port) {
    for (int i = 0; i < TCP_PENDING_MAX; i++) {
        if (g_pending[i].in_use && g_pending[i].peer == peer && g_pending[i].peer_port == peer_port)
            return i;
    }
    return -1;
}

static int tcp_pending_alloc(void) {
    for (int i = 0; i < TCP_PENDING_MAX; i++) {
        if (!g_pending[i].in_use) return i;
    }
    return -1;
}

/* 监听端口入站处理：SYN 登记 pending、ACK 完成握手、捎带数据接进
 * rx_stage、RST 清槽。回环（本机对自身）也走这里，所以从 accept_cb
 * 抽成独立函数供 tcp_dispatch_cb 共用。 */
static int tcp_accept_ingress(const uint8_t *pkt, uint16_t len) {
    if (len < sizeof(eth_hdr_t) + 40) return 0;
    const eth_hdr_t *eth = (const eth_hdr_t *)pkt;
    if (ntohs(eth->type) != ETH_TYPE_IP) return 0;
    const ipv4_hdr_t *ip = (const ipv4_hdr_t *)(pkt + sizeof(eth_hdr_t));
    if (ip->proto != IP_PROTO_TCP ||
        (ip->dst != primary.ip && ip->dst != NET_LOOPBACK_V4)) return 0;
    uint32_t ihl = (ip->ver_ihl & 0x0F) * 4;
    const tcp_hdr_t *tcp = (const tcp_hdr_t *)((const uint8_t *)ip + ihl);
    uint64_t irq = tcp_pending_lock_irqsave();
    if (!net_listen_has(ntohs(tcp->dst))) {
        tcp_pending_unlock_irqrestore(irq);
        return 0;
    }
    uint8_t flags = tcp->flags;
    uint32_t seq = ntohl(tcp->seq);
    uint32_t peer = ip->src;
    uint16_t peer_port = ntohs(tcp->src);

    if ((flags & 0x02) && !(flags & 0x10)) {
        /* 新的 SYN：同一个 peer/port 重传的 SYN 复用已有槽位（不重置状态，
         * 避免正在等最后 ACK 的连接被 SYN 重传打回原形），否则找个空槽位；
         * 表满了就丢——客户端会自己重传 SYN。 */
        int slot = tcp_pending_find(peer, peer_port);
        if (slot < 0) slot = tcp_pending_alloc();
        if (slot < 0) {
            tcp_pending_unlock_irqrestore(irq);
            return 1;
        }
        if (!g_pending[slot].in_use) {
            tcp_pending_t *p = &g_pending[slot];
            memset(p, 0, sizeof(*p));
            p->in_use = 1;
            p->port = ntohs(tcp->dst);
            p->peer = peer;
            p->peer_port = peer_port;
            p->peer_seq = seq + 1;
            memcpy(p->peer_mac, eth->src, 6);
        }
        tcp_pending_unlock_irqrestore(irq);
        return 1; /* 仍让上层 poll 继续 drains，accept_cb 会忽略返回值 */
    }

    if (flags & 0x10) {
        int slot = tcp_pending_find(peer, peer_port);
        if (slot < 0) {
            tcp_pending_unlock_irqrestore(irq);
            return 1;
        }
        tcp_pending_t *p = &g_pending[slot];
        int became_est = 0;
        if (p->syn_acked && !p->established) {
            p->established = 1;
            became_est = 1;
        }

        /* 这个 ACK 可能捎带了数据（三次握手最后一个 ACK 和请求数据挤在
         * 一个包里，或者独立的数据包紧跟着到达、被这轮 poll 一起看到）
         * ——见 tcp_pending_t 定义处的注释，不接住的话这段数据会随着
         * RX 描述符被驱动回收而永久丢失。 */
        tcp_ack_packet_t window_ack;
        int send_window_ack = 0;
        if (p->established) {
            uint32_t ip_len = ntohs(ip->len);
            uint32_t thl = (tcp->off_flags_hi >> 4) * 4;
            const uint8_t *data = (const uint8_t *)tcp + thl;
            uint32_t dlen = ip_len > ihl + thl ? ip_len - ihl - thl : 0;
            if (dlen && seq == p->peer_seq) {
                uint32_t copy = dlen;
                if (p->rx_stage_len + copy > TCP_PENDING_STAGE_CAP)
                    copy = TCP_PENDING_STAGE_CAP - p->rx_stage_len;
                if (copy) {
                    memcpy(p->rx_stage + p->rx_stage_len, data, copy);
                    p->rx_stage_len += copy;
                    p->peer_seq += copy;
                    uint32_t stage_space = TCP_PENDING_STAGE_CAP - p->rx_stage_len;
                    uint16_t win = (uint16_t)(stage_space > 0xFFFFu ? 0xFFFFu : stage_space);
                    if (win < p->win_adv || copy < dlen) {
                        memcpy(window_ack.mac, p->peer_mac, sizeof(window_ack.mac));
                        window_ack.peer = p->peer;
                        window_ack.sport = p->port;
                        window_ack.dport = p->peer_port;
                        window_ack.seq = p->isn + 1;
                        window_ack.ack = p->peer_seq;
                        window_ack.window = win;
                        p->win_adv = win;
                        send_window_ack = 1;
                    }
                }
            }
        }
        tcp_pending_unlock_irqrestore(irq);
        if (send_window_ack)
            send_tcp(window_ack.mac, window_ack.peer, window_ack.sport,
                     window_ack.dport, window_ack.seq, window_ack.ack,
                     0x10, window_ack.window, 0, 0);
        if (became_est) linux_compat_epoll_notify();
        return 1;
    }

    if (flags & 0x04) {
        int slot = tcp_pending_find(peer, peer_port);
        if (slot >= 0) g_pending[slot].in_use = 0;
        tcp_pending_unlock_irqrestore(irq);
        return 1;
    }

    tcp_pending_unlock_irqrestore(irq);
    return 1;
}

/* 网卡路径的监听回调：直接转发给 tcp_accept_ingress */
static int accept_cb(const uint8_t *pkt, uint16_t len, void *arg) {
    (void)arg;
    (void)tcp_accept_ingress(pkt, len);
    return 0;
}

static int tcp_pending_flush_synacks(uint16_t port) {
    tcp_ack_packet_t synacks[32];
    int syn_count = 0;
    int established_found = 0;
    uint64_t irq = tcp_pending_lock_irqsave();
    for (int i = 0; i < TCP_PENDING_MAX; i++) {
        tcp_pending_t *p = &g_pending[i];
        if (p->in_use && p->port == port && !p->syn_acked && syn_count < 32) {
            p->isn = net_next_ephemeral_port();
            uint32_t stage_space = TCP_PENDING_STAGE_CAP - p->rx_stage_len;
            tcp_ack_packet_t *packet = &synacks[syn_count++];
            memcpy(packet->mac, p->peer_mac, sizeof(packet->mac));
            packet->peer = p->peer;
            packet->sport = port;
            packet->dport = p->peer_port;
            packet->seq = p->isn;
            packet->ack = p->peer_seq;
            packet->window = (uint16_t)(stage_space > 0xFFFFu
                ? 0xFFFFu : stage_space);
            p->win_adv = packet->window;
            p->syn_acked = 1;
        }
        if (p->in_use && p->port == port && p->established && !p->accepting)
            established_found = 1;
    }
    tcp_pending_unlock_irqrestore(irq);
    for (int i = 0; i < syn_count; i++) {
        tcp_ack_packet_t *packet = &synacks[i];
        send_tcp(packet->mac, packet->peer, packet->sport, packet->dport,
                 packet->seq, packet->ack, 0x12, packet->window, 0, 0);
    }
    return established_found;
}

uint32_t net_primary_ip(void) {
    return primary.ip;
}

int net_tcp_listen_ready(uint16_t port) {
    if (port == 0) return 0;
    if (tcp_pending_flush_synacks(port)) return 1;
    net_poll(accept_cb, NULL, 1);
    return tcp_pending_flush_synacks(port);
}

int net_tcp_listen(uint16_t port) {
    if (port == 0) return -1;
    if (!primary.dhcp_ok && net_dhcp() < 0) return -1;
    uint64_t irq = tcp_pending_lock_irqsave();
    int added = 0;
    if (!net_listen_has(port)) {
        if (listen_port_count >= NET_LISTEN_MAX) {
            tcp_pending_unlock_irqrestore(irq);
            return -1;
        }
        listen_ports[listen_port_count++] = port;
        added = 1;
    }
    /* 只清一次：第一张表刚建好时清掉可能残留的旧 pending；之后多端口
     * 共存时不能再整体清空，否则会把别的监听端口正在排队的握手也抹掉。 */
    if (added && listen_port_count == 1)
        memset(g_pending, 0, sizeof(g_pending));
    tcp_pending_unlock_irqrestore(irq);
    return 0;
}

int net_tcp_accept(uint16_t port, net_tcp_conn_t *conn,
                   uint32_t timeout_ms) {
    if (!conn || port == 0) {
        set_error("bad tcp accept");
        return -1;
    }
    memset(conn, 0, sizeof(*conn));
    if (!primary.dhcp_ok && net_dhcp() < 0) return -1;
    uint64_t pending_irq = tcp_pending_lock_irqsave();
    int listening = net_listen_has(port);
    tcp_pending_unlock_irqrestore(pending_irq);
    if (!listening) return -1;

    uint32_t elapsed = 0;
    int slot = -1;
    while (elapsed <= timeout_ms) {
        tcp_ack_packet_t synacks[32];
        int syn_count = 0;
        slot = -1;
        pending_irq = tcp_pending_lock_irqsave();
        for (int i = 0; i < TCP_PENDING_MAX; i++) {
            tcp_pending_t *p = &g_pending[i];
            if (p->in_use && p->port == port && !p->syn_acked && syn_count < 32) {
                p->isn = net_next_ephemeral_port();
                uint32_t stage_space = TCP_PENDING_STAGE_CAP - p->rx_stage_len;
                tcp_ack_packet_t *packet = &synacks[syn_count++];
                memcpy(packet->mac, p->peer_mac, sizeof(packet->mac));
                packet->peer = p->peer;
                packet->sport = port;
                packet->dport = p->peer_port;
                packet->seq = p->isn;
                packet->ack = p->peer_seq;
                packet->window = (uint16_t)(stage_space > 0xFFFFu
                    ? 0xFFFFu : stage_space);
                p->win_adv = packet->window;
                p->syn_acked = 1;
            }
        }

        for (int i = 0; i < TCP_PENDING_MAX; i++) {
            if (g_pending[i].in_use && g_pending[i].port == port &&
                g_pending[i].established && !g_pending[i].accepting) {
                slot = i;
                g_pending[i].accepting = 1;
                break;
            }
        }
        tcp_pending_unlock_irqrestore(pending_irq);
        for (int i = 0; i < syn_count; i++) {
            tcp_ack_packet_t *packet = &synacks[i];
            send_tcp(packet->mac, packet->peer, packet->sport, packet->dport,
                     packet->seq, packet->ack, 0x12,
                     packet->window, 0, 0);
        }
        if (slot >= 0) break;

        net_poll(accept_cb, NULL, 10000);
        task_yield();
        elapsed += 10;
    }

    if (slot < 0) {
        set_error("tcp accept timeout");
        return -1;
    }

    int aslot = tcp_conn_alloc();
    if (aslot < 0) {
        pending_irq = tcp_pending_lock_irqsave();
        if (g_pending[slot].in_use) g_pending[slot].accepting = 0;
        tcp_pending_unlock_irqrestore(pending_irq);
        set_error("tcp slots full");
        return -1;
    }
    pending_irq = tcp_pending_lock_irqsave();
    tcp_pending_t *p = &g_pending[slot];
    if (!p->in_use || !p->accepting || !p->established) {
        tcp_pending_unlock_irqrestore(pending_irq);
        tcp_conn_free(aslot);
        set_error("tcp pending connection disappeared");
        return -1;
    }
    conn->peer = p->peer;
    conn->sport = port;
    conn->dport = p->peer_port;
    conn->seq = p->isn + 1;
    conn->ack = p->peer_seq;
    memcpy(conn->mac, p->peer_mac, sizeof(conn->mac));
    conn->open = true;

    uint64_t tcp_irq = tcp_conn_table_lock_irqsave();
    tcp_conn_t *ac = &tcp_conns[aslot];
    ac->open = true;
    ac->peer = p->peer;
    ac->sport = port;
    ac->dport = p->peer_port;
    ac->seq = p->isn + 1;
    ac->ack = p->peer_seq;
    memcpy(ac->mac, p->peer_mac, 6);
    if (ac->rx_buf && p->rx_stage_len) {
        uint32_t copy = p->rx_stage_len;
        if (copy > NET_TCP_RXBUF_SIZE) copy = NET_TCP_RXBUF_SIZE;
        memcpy(ac->rx_buf, p->rx_stage, copy);
        ac->rx_len = copy;
        ac->rx_head = 0;   /* 预置数据从缓冲头部开始，读游标必须归零 */
    }
    conn->tcp_slot = aslot;
    conn->rx_len = ac->rx_len;
    p->in_use = 0;
    tcp_conn_table_unlock_irqrestore(tcp_irq);
    tcp_pending_unlock_irqrestore(pending_irq);
    return 0;
}

/* ---- 网络自检用的只读探针（供开机诊断打印 e1000 状态） ---- */
uint32_t net_e1000_reg(uint32_t off) { return reg_read(off); }
uint32_t net_e1000_rx0_status(void) { return (uint32_t)rx_desc[0].status; }
