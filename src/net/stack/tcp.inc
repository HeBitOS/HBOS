#define NET_TCP_CONNS 64

typedef struct {
    bool used;                     /**< 槽是否被占用 */
    bool open;                     /**< 连接已建立（非握手期） */
    int connecting;                /**< 等待 SYN+ACK */
    int synack;                    /**< 收到 SYN+ACK */
    int finishing;                 /**< 正在发送握手最终 ACK */
    int rst;                       /**< 收到 RST */
    int fin;                       /**< 收到对端 FIN */
    int need_ack;                  /**< 收到数据待回 ACK */
    int acked;                     /**< 发送数据已被确认 */
    int tx_busy;                   /**< 同一 TCP 流上的发送串行化 */
    uint32_t want_ack;             /**< 发送后期望收到的 ACK 序号 */
    uint8_t mac[6];                /**< 下一跳 MAC */
    uint32_t peer;                 /**< 对端 IP（网络字节序） */
    uint16_t sport;                /**< 本端源端口 */
    uint16_t dport;                /**< 对端端口 */
    uint32_t seq;                  /**< 本端发送序列号（下一个要发的） */
    uint32_t ack;                  /**< 期望接收的对端序列号 */
    uint8_t rx_buf[NET_TCP_RXBUF_SIZE]; /**< 该连接接收缓冲（环形，见 rx_head） */
    uint32_t rx_len;               /**< 缓冲中未读字节数 */
    /**
     * @brief 环形接收缓冲的读起点（0..NET_TCP_RXBUF_SIZE-1）。
     *
     * 旧实现是"线性缓冲 + 每次 recv 后把剩余字节 memmove 到头部"：消费者用小
     * 块读取时（mbedtls 先读 5 字节 TLS 记录头，用户态 recv 按用户 buffer 长度
     * 读），每读走 k 字节就要搬动 (rx_len-k) 字节，一个 8 KiB 窗口内的总搬运量
     * 是 O(窗口²/k)。改成环形后，入队写到 (rx_head+rx_len)%cap、出队从 rx_head
     * 起读，两端最多各拆成两段 memcpy，接收路径的搬移量变成 O(交付字节数)。
     * 语义不变：可用空间仍是 cap - rx_len，ACK/窗口/丢弃策略与旧实现一致。
     */
    uint32_t rx_head;
    /**
     * @brief 最近一次向对端通告的接收窗口（= 当时的 NET_TCP_RXBUF_SIZE - rx_len）。
     *
     * 只用于判断"应用取走数据后窗口是否重新张开"：张开时必须补发窗口更新
     * ACK，否则对端在 win=0 之后永久停发（PERFORMANCE.md §6.1.7 约束 B5）。
     * 发包时的窗口字段本身每次按真实空闲量现算（§6.1.5②），不复用该缓存。
     */
    uint16_t win_adv;
    uint32_t in_seq;
    uint32_t out_seq;
} tcp_conn_t;

/**
 * @brief 该连接当前应通告的接收窗口 = 环形缓冲真实空闲量（§6.1.5②）。
 *
 * 旧实现把 win 硬编码为 4096：环有 8192 空闲却只报一半（吞吐砍半），
 * 环满时也不收缩到 0（流控语义完全丧失，并让 §6.1.5① 的"缓冲满仍推进
 * ACK"被锁死为不可达）。8192 < 65535，故不会溢出 TCP 窗口字段。
 */
static uint16_t tcp_conn_window(const tcp_conn_t *c) {
    uint32_t space = NET_TCP_RXBUF_SIZE - c->rx_len;
    if (space > 0xFFFFu) space = 0xFFFFu;
    return (uint16_t)space;
}

/**
 * @brief 把载荷追加进连接的环形接收缓冲（满则丢弃多余部分，与旧实现一致）。
 * @return 实际收下的字节数（≤ len）
 */
static uint32_t tcp_conn_append(tcp_conn_t *c, const uint8_t *data, uint32_t len) {
    uint32_t space = NET_TCP_RXBUF_SIZE - c->rx_len;
    if (len > space) len = space;
    if (!len) return 0;
    uint32_t tail = (c->rx_head + c->rx_len) % NET_TCP_RXBUF_SIZE;
    uint32_t first = NET_TCP_RXBUF_SIZE - tail;
    if (first > len) first = len;
    memcpy(c->rx_buf + tail, data, first);
    if (first < len) memcpy(c->rx_buf, data + first, len - first);
    c->rx_len += len;
    __atomic_fetch_add(&c->in_seq, 1, __ATOMIC_RELEASE);
    return len;
}

/**
 * @brief 从环形接收缓冲取出至多 cap 字节；剩余数据保持原位，不做搬移。
 * @return 实际取出的字节数（≤ cap）
 */
static uint32_t tcp_conn_read(tcp_conn_t *c, uint8_t *buf, uint32_t cap) {
    uint32_t count = c->rx_len;
    if (count > cap) count = cap;
    if (!count) return 0;
    uint32_t first = NET_TCP_RXBUF_SIZE - c->rx_head;
    if (first > count) first = count;
    memcpy(buf, c->rx_buf + c->rx_head, first);
    if (first < count) memcpy(buf + first, c->rx_buf, count - first);
    c->rx_head = (c->rx_head + count) % NET_TCP_RXBUF_SIZE;
    c->rx_len -= count;
    __atomic_fetch_add(&c->in_seq, 1, __ATOMIC_RELEASE);
    return count;
}

static tcp_conn_t tcp_conns[NET_TCP_CONNS];
static spinlock_t tcp_conn_table_lock;

static uint64_t tcp_conn_table_lock_irqsave(void) {
    uint64_t flags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    spinlock_acquire(&tcp_conn_table_lock);
    return flags;
}

static void tcp_conn_table_unlock_irqrestore(uint64_t flags) {
    spinlock_release(&tcp_conn_table_lock);
    if (flags & 0x200) __asm__ volatile("sti" ::: "memory");
}

static int tcp_conn_table_finish(uint64_t flags, int result) {
    tcp_conn_table_unlock_irqrestore(flags);
    return result;
}

/* 找一个空闲槽，找不到返回 -1 */
static int tcp_conn_alloc(void) {
    uint64_t irq = tcp_conn_table_lock_irqsave();
    for (int i = 0; i < NET_TCP_CONNS; i++) {
        if (!tcp_conns[i].used) {
            memset(&tcp_conns[i], 0, sizeof(tcp_conns[i]));
            tcp_conns[i].used = true;
            tcp_conn_table_unlock_irqrestore(irq);
            return i;
        }
    }
    tcp_conn_table_unlock_irqrestore(irq);
    return -1;
}

static void tcp_conn_free(int slot) {
    uint64_t irq = tcp_conn_table_lock_irqsave();
    if (slot >= 0 && slot < NET_TCP_CONNS)
        tcp_conns[slot].used = false;
    tcp_conn_table_unlock_irqrestore(irq);
}

static int  tcp_dispatch_cb(const uint8_t *pkt, uint16_t len, void *arg);
static int  tcp_accept_ingress(const uint8_t *pkt, uint16_t len);
static void tcp_loopback_rx(const uint8_t *frame, uint16_t len);

/**
 * @brief 构造并发送一个 TCP 数据包
 * @param mac 下一跳 MAC 地址
 * @param dst_ip 目标 IP 地址
 * @param sport 源端口号
 * @param dport 目标端口号
 * @param seq 序列号
 * @param ack 确认号
 * @param flags TCP 标志位（SYN=0x02, ACK=0x10, FIN=0x01, RST=0x04 等）
 * @param win 本端接收窗口通告（= 该连接环形缓冲真实空闲量，§6.1.5②；
 *            调用方用 tcp_conn_window() 现算，为 0 时合法通告 0 窗口）
 * @param data 载荷数据（可为 NULL）
 * @param dlen 载荷长度
 * @return 0 成功，-1 失败
 */
static int send_tcp(const uint8_t mac[6], uint32_t dst_ip, uint16_t sport, uint16_t dport,
                    uint32_t seq, uint32_t ack, uint8_t flags, uint16_t win,
                    const void *data, uint16_t dlen) {
    uint8_t frame[1514];
    make_eth(frame, mac, ETH_TYPE_IP);
    ipv4_hdr_t *ip = (ipv4_hdr_t *)(frame + sizeof(eth_hdr_t));
    tcp_hdr_t *tcp = (tcp_hdr_t *)(frame + sizeof(eth_hdr_t) + sizeof(ipv4_hdr_t));
    uint8_t *payload = (uint8_t *)tcp + 20;
    if (dlen) memcpy(payload, data, dlen);
    ip->ver_ihl = 0x45; ip->tos = 0; ip->len = htons((uint16_t)(20 + 20 + dlen));
    ip->id = htons((uint16_t)__atomic_fetch_add(&ip_id, 1, __ATOMIC_RELAXED));
    ip->frag = htons(0x4000); ip->ttl = 64; ip->proto = IP_PROTO_TCP;
    /* 回环到 127.0.0.1 时源也写 127.0.0.1，否则接收侧按 (peer==src) 匹配
     * 连接槽会失配（槽的 peer 是 127.0.0.1，而 src 是网卡 IP） */
    ip->src = (dst_ip == NET_LOOPBACK_V4) ? NET_LOOPBACK_V4 : primary.ip;
    ip->dst = dst_ip; ip->csum = 0; ip->csum = checksum(ip, 20);
    tcp->src = htons(sport); tcp->dst = htons(dport); tcp->seq = htonl(seq); tcp->ack = htonl(ack);
    tcp->off_flags_hi = 5 << 4; tcp->flags = flags; tcp->win = htons(win);
    tcp->csum = 0; tcp->urg = 0; tcp->csum = tcp_checksum(ip, tcp, payload, dlen);
    if (dst_ip == primary.ip || dst_ip == NET_LOOPBACK_V4) {
        /* 回环：直接注入接收侧，不走网卡（NIC 不会把发出的帧再收回来） */
        tcp_loopback_rx(frame, (uint16_t)(sizeof(eth_hdr_t) + 20 + 20 + dlen));
        return 0;
    }
    return net_hw_send(frame, (uint16_t)(sizeof(eth_hdr_t) + 20 + 20 + dlen));
}

/**
 * @brief TCP 数据包接收分发回调：按 (对端 IP, 本端源端口) 路由到对应
 * 连接槽，处理 SYN+ACK、数据段、FIN、RST 与 ACK 确认。arg 保留兼容
 * 不用（所有活动连接共享一个槽表）。
 * @return 1 有意义的包已处理，0 继续轮询
 */
static int tcp_dispatch_cb(const uint8_t *pkt, uint16_t len, void *arg) {
    (void)arg;
    if (len < sizeof(eth_hdr_t) + 40) return 0;
    const eth_hdr_t *eth = (const eth_hdr_t *)pkt;
    if (ntohs(eth->type) != ETH_TYPE_IP) return 0;
    const ipv4_hdr_t *ip = (const ipv4_hdr_t *)(pkt + sizeof(eth_hdr_t));
    if (ip->proto != IP_PROTO_TCP ||
        (ip->dst != primary.ip && ip->dst != NET_LOOPBACK_V4)) return 0;
    uint32_t ihl = (ip->ver_ihl & 0x0F) * 4;
    const tcp_hdr_t *tcp = (const tcp_hdr_t *)((const uint8_t *)ip + ihl);
    uint16_t dport = ntohs(tcp->dst);
    uint16_t sport = ntohs(tcp->src);
    uint64_t irq = tcp_conn_table_lock_irqsave();
    tcp_conn_t *c = 0;
    for (int i = 0; i < NET_TCP_CONNS; i++) {
        if (tcp_conns[i].used && tcp_conns[i].sport == dport &&
            tcp_conns[i].dport == sport &&
            tcp_conns[i].peer == ip->src) {
            c = &tcp_conns[i];
            break;
        }
    }
    if (!c) {
        tcp_conn_table_unlock_irqrestore(irq);
        if (tcp_accept_ingress(pkt, len)) return 0;
        /* 诊断：这条 TCP 段没能匹配到任何连接槽 —— 服务端回的数据可能就
         * 在这里被静默丢弃了（例如端口/对端不匹配、槽已被释放）。
         * Chromium 的 TLS 握手要收 ServerHello，丢了就永远等不到。 */
        static int nomatch_dbg;
        if (nomatch_dbg < 12) {
            nomatch_dbg++;
            console_puts("[TCP-NOMATCH] from ");
            net_diag_udec((uint64_t)ntohl(ip->src));
            console_puts(" dport=");
            net_diag_udec((uint64_t)ntohs(tcp->dst));
            console_puts(" sport=");
            net_diag_udec((uint64_t)ntohs(tcp->src));
            console_puts(" flags=");
            net_diag_udec((uint64_t)tcp->flags);
            console_puts(" dlen=");
            net_diag_udec((uint64_t)(ntohs(ip->len) >
                (uint32_t)((tcp->off_flags_hi >> 4) * 4) + (uint32_t)((ip->ver_ihl & 0x0F) * 4)
                ? ntohs(ip->len) - ((tcp->off_flags_hi >> 4) * 4) - ((ip->ver_ihl & 0x0F) * 4) : 0));
            console_puts(" slots=");
            for (int i = 0, shown = 0; i < NET_TCP_CONNS && shown < 4; i++) {
                if (!tcp_conns[i].used) continue;
                if (shown++) console_putchar(',');
                net_diag_udec(tcp_conns[i].sport);
                console_putchar('@');
                net_diag_udec((uint64_t)ntohl(tcp_conns[i].peer));
                console_putchar('/');
                net_diag_udec((uint64_t)tcp_conns[i].open);
                console_putchar((char)('0' + (i % 10)));
            }
            console_puts("\n");
        }
        return 0;
    }
    uint8_t flags = tcp->flags;
    uint32_t seq = ntohl(tcp->seq);
    uint32_t ip_len = ntohs(ip->len);
    uint32_t thl = (tcp->off_flags_hi >> 4) * 4;
    const uint8_t *data = (const uint8_t *)tcp + thl;
    uint32_t dlen = ip_len > ihl + thl ? ip_len - ihl - thl : 0;
    if (flags & 0x04) {
        /* 诊断：谁在重置我们。打印对端 IP/端口与双方序号，判断是我们发的
         * 段不被接受（对端 RST），还是本端状态已经错乱。 */
        static int rst_dbg;
        if (rst_dbg < 8) {
            rst_dbg++;
            console_puts("[TCP-RST] from ");
            net_diag_udec((uint64_t)ntohl(ip->src));
            console_puts(" port ");
            net_diag_udec((uint64_t)ntohs(tcp->src));
            console_puts(" seq=");
            net_diag_udec((uint64_t)ntohl(tcp->seq));
            console_puts(" our_ack=");
            net_diag_udec((uint64_t)c->ack);
            console_puts(" our_seq=");
            net_diag_udec((uint64_t)c->seq);
            console_puts("\n");
        }
        c->rst = 1;
        __atomic_fetch_add(&c->in_seq, 1, __ATOMIC_RELEASE);
        __atomic_fetch_add(&c->out_seq, 1, __ATOMIC_RELEASE);
        return tcp_conn_table_finish(irq, 1);
    }
    {
        /* 诊断：每条连接收到的 TCP 段（标志/数据长度），确认服务端是否回应。 */
        static int in_dbg;
        if (in_dbg < 16 && c->dport == 443) {
            in_dbg++;
            console_puts("[TCP-IN] flags=");
            net_diag_udec((uint64_t)flags);
            console_puts(" dlen=");
            net_diag_udec((uint64_t)dlen);
            console_puts(" seq=");
            net_diag_udec((uint64_t)seq);
            console_puts(" our_expect=");
            net_diag_udec((uint64_t)c->ack);
            console_puts(" peer_acks_our_seq=");
            net_diag_udec((uint64_t)ntohl(tcp->ack));
            console_puts(" our_seq=");
            net_diag_udec((uint64_t)c->seq);
            console_puts("\n");
        }
    }
    if ((c->connecting && (flags & 0x12) == 0x12 && !c->synack)) {
        static int sa_dbg;
        if (sa_dbg < 10) {
            sa_dbg++;
            console_puts("[TCP-SYNACK] from ");
            net_diag_udec((uint64_t)ntohl(ip->src));
            console_puts(" port ");
            net_diag_udec((uint64_t)ntohs(tcp->src));
            console_puts(" connecting=");
            net_diag_udec((uint64_t)(c->connecting ? 1 : 0));
            console_puts("\n");
        }
    }
    if (c->connecting && (flags & 0x12) == 0x12 && !c->synack) {
        c->ack = seq + 1;
        c->synack = 1;
        __atomic_fetch_add(&c->out_seq, 1, __ATOMIC_RELEASE);
        return tcp_conn_table_finish(irq, 1);
    }
    if ((flags & 0x10) && ntohl(tcp->ack) >= c->want_ack && c->want_ack) {
        c->acked = 1;
        __atomic_fetch_add(&c->out_seq, 1, __ATOMIC_RELEASE);
    }
    if (dlen && seq == c->ack) {
        /* §6.1.5①：只按"实际入队字节数"推进 ACK。旧代码丢弃
         * tcp_conn_append 的返回值并用原始 dlen 推进，缓冲满时 ACK 会
         * 越过被丢弃的字节 —— 对端据此不再重传，数据永久丢失。
         * 这里只确认真正进环的部分：对端会按未确认字节重传剩余部分。 */
        uint32_t staged = tcp_conn_append(c, data, dlen);
        c->ack += staged;
        if (staged) c->need_ack = 1;
        if (flags & 0x01) {
            /* §6.1.5③：FIN 携带的序列号是"最后数据字节 + 1"，只有它的
             * 前序数据全部就位（seq + dlen == c->ack）时才能接受；否则
             * 缺口未补齐，不得改写 c->ack 把丢数伪装成 EOF，改为丢掉
             * 这个 FIN 等对端重传缺口数据后再来。 */
            if (staged == dlen && c->ack == seq + dlen) {
                c->ack++;
                c->fin = 1;
                c->need_ack = 1;
                __atomic_fetch_add(&c->in_seq, 1, __ATOMIC_RELEASE);
                __atomic_fetch_add(&c->out_seq, 1, __ATOMIC_RELEASE);
            }
        }
        return tcp_conn_table_finish(irq, 1);
    }
    if (dlen && seq < c->ack) {
        /* 与已确认区间重叠（对端重传）。重叠部分已确认，但**超出**已确认
         * 末尾的新字节必须照常入环，不能只改 ACK —— 只改 ACK 而丢弃这些
         * 字节同样是"谎报 ACK"（与 §6.1.5① 同型）。 */
        uint32_t over = c->ack - seq;
        if (over < dlen) {
            uint32_t staged = tcp_conn_append(c, data + over, dlen - over);
            c->ack += staged;
        }
        c->need_ack = 1;
        return tcp_conn_table_finish(irq, 1);
    }
    if (dlen && (int32_t)(seq - c->ack) > 0) {
        c->need_ack = 1;
        return tcp_conn_table_finish(irq, 1);
    }
    if (flags & 0x01) {
        /* 纯 FIN（无载荷）：仅当它正好接在已确认数据之后才接受，否则
         * 说明中间有缺口，忽略（§6.1.5③，避免把丢数伪装成 EOF）。 */
        if (c->ack == seq) {
            c->ack++;
            c->fin = 1;
            c->need_ack = 1;
            __atomic_fetch_add(&c->in_seq, 1, __ATOMIC_RELEASE);
            __atomic_fetch_add(&c->out_seq, 1, __ATOMIC_RELEASE);
        }
        return tcp_conn_table_finish(irq, 1);
    }
    return tcp_conn_table_finish(irq, 0);
}

/* 回环接收：本机发往自身（本机 IP 或 127.0.0.1）的 TCP 帧不经过网卡，
 * 发送时直接同步交给接收侧——先按客户端连接槽分发，再试监听端口入站。
 * 回环不存在 ARP/MAC 语义，帧头 MAC 无意义。 */
static void tcp_loopback_rx(const uint8_t *frame, uint16_t len) {
    if (tcp_dispatch_cb(frame, len, 0)) return;
    tcp_accept_ingress(frame, len);
}

/* 轮询循环通用收尾：把各槽里待发的 ACK 发出去。并发/回环时其他连接
 * 的数据可能已由分发器缓冲进自己的槽，当前任务（可能在 connect 或
 * 轮询别的连接）不补 ACK 的话，对端会一直等 ACK 卡死。
 *
 * §6.1.7 约束 B5：应用把数据取走后空闲量变大（尤其是 win=0 → 重新张开），
 * 必须补发窗口更新 ACK，否则对端在收到 0 窗口后永久停发、双方死锁。
 * 窗口字段每次按当前真实空闲量现算（§6.1.5②），并记录本次通告值。 */
typedef struct {
    uint8_t mac[6];
    uint32_t peer, seq, ack;
    uint16_t sport, dport, window;
} tcp_ack_packet_t;

static void tcp_drain_acks(void) {
    tcp_ack_packet_t pending[NET_TCP_CONNS];
    int count = 0;
    uint64_t irq = tcp_conn_table_lock_irqsave();
    for (int i = 0; i < NET_TCP_CONNS; i++) {
        tcp_conn_t *c = &tcp_conns[i];
        if (!c->used) continue;
        uint16_t win = tcp_conn_window(c);
        /* Snapshot under the table lock; transmit only after releasing it. */
        if (c->need_ack || (c->open && win > c->win_adv)) {
            tcp_ack_packet_t *p = &pending[count++];
            memcpy(p->mac, c->mac, sizeof(p->mac));
            p->peer = c->peer;
            p->sport = c->sport;
            p->dport = c->dport;
            p->seq = c->seq;
            p->ack = c->ack;
            p->window = win;
            c->need_ack = 0;
            c->win_adv = win;
        }
    }
    tcp_conn_table_unlock_irqrestore(irq);
    for (int i = 0; i < count; i++) {
        tcp_ack_packet_t *p = &pending[i];
        send_tcp(p->mac, p->peer, p->sport, p->dport,
                 p->seq, p->ack, 0x10, p->window, 0, 0);
    }
}

/**
 * @brief 应用取走数据后补发窗口更新（PERFORMANCE.md §6.1.7 约束 B5）。
 *
 * 环形缓冲的空闲量在 recv 之后变大，尤其是"缓冲曾被填满 → 通告过 0 窗口
 * → 应用取空"这一翻转：不补发窗口更新，对端在收到 0 窗口后会永久停发，
 * 双方死锁。只在窗口确实张开（win > 上次通告值）时发一个纯 ACK，因此
 * 不会为每次 recv 都多打一个包。
 */
static void tcp_send_window_update(int slot) {
    tcp_ack_packet_t packet;
    uint64_t irq = tcp_conn_table_lock_irqsave();
    if (slot < 0 || slot >= NET_TCP_CONNS || !tcp_conns[slot].used ||
        !tcp_conns[slot].open) {
        tcp_conn_table_unlock_irqrestore(irq);
        return;
    }
    tcp_conn_t *c = &tcp_conns[slot];
    uint16_t win = tcp_conn_window(c);
    if (win <= c->win_adv) {
        tcp_conn_table_unlock_irqrestore(irq);
        return;
    }
    memcpy(packet.mac, c->mac, sizeof(packet.mac));
    packet.peer = c->peer;
    packet.sport = c->sport;
    packet.dport = c->dport;
    packet.seq = c->seq;
    packet.ack = c->ack;
    packet.window = win;
    c->win_adv = win;
    tcp_conn_table_unlock_irqrestore(irq);
    send_tcp(packet.mac, packet.peer, packet.sport, packet.dport,
             packet.seq, packet.ack, 0x10, packet.window, 0, 0);
}

/**
 * @brief 发起 TCP 三次握手，建立到指定 IP:port 的连接
 * @param ip 目标 IP 地址（网络字节序）
 * @param port 目标端口号
 * @param conn 输出 TCP 连接结构体
 * @return 0 成功，-1 失败（超时或被 RST）
 */
/* 连接准备（阻塞/非阻塞共用）：路由/ARP、分配槽、发 SYN */
static int net_tcp_connect_prepare(uint32_t ip, uint16_t port,
                                   net_tcp_conn_t *conn) {
    memset(conn, 0, sizeof(*conn));
    int loopback = (ip == primary.ip) || (ip == NET_LOOPBACK_V4);
    /* 回环目标不依赖网卡/DHCP：127.0.0.1 的 SYN 直接注入本机接收路径。
     * 之前无条件先 DHCP，没插网卡时 connect 127.0.0.1 报 "link down"，
     * Chromium 的 --remote-debugging-port 回环探活就被这里挡死。 */
    if (!loopback && !primary.dhcp_ok && net_dhcp() < 0) return -1;
    uint32_t next_hop;
    if (!loopback) {
        if (net_route_next_hop(ip, &next_hop) < 0) return -1;
        if (arp_resolve(next_hop, conn->mac) < 0) return -1;
    } else {
        /* 回环无 ARP：帧头 MAC 在注入路径中无意义，用自身 MAC 占位 */
        memcpy(conn->mac, primary.mac, 6);
    }
    conn->sport = net_next_ephemeral_port();
    conn->dport = port;
    conn->peer = ip;
    conn->seq = 0x10000000U + conn->sport;

    int slot = tcp_conn_alloc();
    if (slot < 0) {
        set_error("tcp slots full");
        return -1;
    }
    uint64_t irq = tcp_conn_table_lock_irqsave();
    tcp_conn_t *c = &tcp_conns[slot];
    c->connecting = 1;
    c->synack = 0;
    c->rst = 0;
    c->peer = ip;
    c->sport = conn->sport;
    c->dport = port;
    c->seq = conn->seq;
    memcpy(c->mac, conn->mac, 6);
    tcp_ack_packet_t syn;
    memcpy(syn.mac, c->mac, sizeof(syn.mac));
    syn.peer = c->peer;
    syn.sport = c->sport;
    syn.dport = c->dport;
    syn.seq = c->seq;
    syn.ack = 0;
    syn.window = tcp_conn_window(c);
    tcp_conn_table_unlock_irqrestore(irq);
    if (send_tcp(syn.mac, syn.peer, syn.sport, syn.dport,
                 syn.seq, syn.ack, 0x02, syn.window, 0, 0) < 0) {
        tcp_conn_free(slot);
        return -1;
    }
    conn->tcp_slot = slot;
    return 0;
}

/* 非阻塞 connect：发 SYN 立即返回，连接在槽里推进（finish 完成） */
int net_tcp_connect_start(uint32_t ip, uint16_t port, net_tcp_conn_t *conn) {
    if (!conn || port == 0) {
        set_error("bad tcp connect");
        return -1;
    }
    return net_tcp_connect_prepare(ip, port, conn);
}

/* 推进非阻塞 connect：SYN+ACK 已到则补最终 ACK 并置 open。
 * 返回 0 完成 / -1 失败 / 1 仍在进行 */
int net_tcp_finish_connect(net_tcp_conn_t *conn) {
    if (!conn) return -1;
    int slot = (conn->tcp_slot >= 0 && conn->tcp_slot < NET_TCP_CONNS)
                   ? conn->tcp_slot : -1;
    if (slot < 0) return -1;
    tcp_ack_packet_t packet;
    uint64_t irq = tcp_conn_table_lock_irqsave();
    tcp_conn_t *c = &tcp_conns[slot];
    if (!c->used) {
        tcp_conn_table_unlock_irqrestore(irq);
        /* 诊断：槽被释放了但调用方还拿着 fd —— 后续 read 会走到
         * "node 有效、槽无效"的降级路径，上层最终可能看到 ECONNRESET。 */
        static int slot_dbg;
        if (slot_dbg < 8) { slot_dbg++; console_puts("[TCP] finish_connect: slot gone\n"); }
        return -1;
    }
    if (!c->connecting) {
        int open = c->open;
        tcp_conn_table_unlock_irqrestore(irq);
        if (!open) {
            static int closed_dbg;
            if (closed_dbg < 8) { closed_dbg++; console_puts("[TCP] finish_connect: conn closed\n"); }
        }
        return open ? 0 : -1;
    }
    if (c->rst) {
        c->connecting = 0;
        c->open = false;
        conn->open = false;
        tcp_conn_table_unlock_irqrestore(irq);
        set_error("tcp reset");
        return -1;
    }
    if (!c->synack || c->finishing) {
        tcp_conn_table_unlock_irqrestore(irq);
        return 1;
    }
    c->finishing = 1;
    c->seq++;
    uint16_t win = tcp_conn_window(c);
    memcpy(packet.mac, c->mac, sizeof(packet.mac));
    packet.peer = c->peer;
    packet.sport = c->sport;
    packet.dport = c->dport;
    packet.seq = c->seq;
    packet.ack = c->ack;
    packet.window = win;
    tcp_conn_table_unlock_irqrestore(irq);

    int sent = send_tcp(packet.mac, packet.peer, packet.sport, packet.dport,
                        packet.seq, packet.ack, 0x10, packet.window, 0, 0);
    irq = tcp_conn_table_lock_irqsave();
    c = &tcp_conns[slot];
    if (!c->used) {
        tcp_conn_table_unlock_irqrestore(irq);
        return -1;
    }
    c->finishing = 0;
    if (sent < 0) {
        c->seq--;
        tcp_conn_table_unlock_irqrestore(irq);
        return -1;
    }
    {
        static int fin_ok_dbg;
        if (fin_ok_dbg < 10) {
            fin_ok_dbg++;
            console_puts("[TCP-FIN] sent final ACK for port ");
            net_diag_udec((uint64_t)packet.dport);
            console_puts("\n");
        }
    }
    c->win_adv = packet.window;
    c->connecting = 0;
    c->open = true;
    conn->open = true;
    conn->seq = c->seq;
    conn->ack = c->ack;
    tcp_conn_table_unlock_irqrestore(irq);
    return 0;
}

/* 阻塞 connect：prepare + 等待 SYN+ACK + finish */
int net_tcp_connect(uint32_t ip, uint16_t port, net_tcp_conn_t *conn) {
    if (!conn || port == 0) {
        set_error("bad tcp connect");
        return -1;
    }
    if (net_tcp_connect_prepare(ip, port, conn) < 0) return -1;
    int slot = conn->tcp_slot;
    for (int attempt = 0; attempt < 3; attempt++) {
        uint64_t deadline = net_deadline_after_ms(1000);
        while (net_before_deadline(deadline)) {
            int state = net_tcp_finish_connect(conn);
            if (state == 0) return 0;
            if (state < 0) break;
            net_poll(tcp_dispatch_cb, 0, 4096);
            tcp_drain_acks();
            task_yield();
        }
        uint64_t irq = tcp_conn_table_lock_irqsave();
        tcp_conn_t *c = &tcp_conns[slot];
        int retry = c->used && c->connecting && !c->synack && !c->rst;
        tcp_ack_packet_t syn;
        if (retry) {
            memcpy(syn.mac, c->mac, sizeof(syn.mac));
            syn.peer = c->peer;
            syn.sport = c->sport;
            syn.dport = c->dport;
            syn.seq = c->seq;
            syn.ack = 0;
            syn.window = tcp_conn_window(c);
        }
        tcp_conn_table_unlock_irqrestore(irq);
        if (retry)
            send_tcp(syn.mac, syn.peer, syn.sport, syn.dport,
                     syn.seq, syn.ack, 0x02, syn.window, 0, 0);
    }
    if (net_tcp_finish_connect(conn) != 0) {
        uint64_t irq = tcp_conn_table_lock_irqsave();
        int was_reset = tcp_conns[slot].used && tcp_conns[slot].rst;
        tcp_conn_table_unlock_irqrestore(irq);
        tcp_conn_free(conn->tcp_slot);
        conn->tcp_slot = -1;
        set_error(was_reset ? "tcp reset" : "tcp connect timeout");
        return -1;
    }
    return 0;
}

/**
 * @brief 通过已建立的 TCP 连接发送数据
 * @param conn TCP 连接结构体
 * @param data 待发送数据
 * @param len 数据长度（不超过 TCP_MSS）
 * @return 0 成功，-1 失败
 */
int net_tcp_send(net_tcp_conn_t *conn, const uint8_t *data, uint32_t len) {
    /* 超过 MSS 的写入必须**分段发出**，而不是拒绝。
     *
     * 旧实现直接 `len > TCP_MSS -> bad tcp send`。而真实客户端一次 write()
     * 经常远大于 1460 字节 —— 实测 Chromium 的 TLS ClientHello 是 1764 字节，
     * 于是第一个握手包就被拒，连接建好也永远发不出数据，最终报
     * ERR_CONNECTION_RESET（找了很多轮才定位到这里）。
     * 递归只有一层：分段后每个 chunk <= MSS，不会再进这个分支。 */
    if (conn && data && len > TCP_MSS) {
        uint32_t sent = 0;
        while (sent < len) {
            uint32_t chunk = len - sent;
            if (chunk > TCP_MSS) chunk = TCP_MSS;
            if (net_tcp_send(conn, data + sent, chunk) < 0)
                return -1;
            sent += chunk;
        }
        return (int)sent;
    }
    if (!conn || !data || len == 0 || len > TCP_MSS) {
        set_error("bad tcp send");
        return -1;
    }
    int slot = (conn->tcp_slot >= 0 && conn->tcp_slot < NET_TCP_CONNS)
                   ? conn->tcp_slot : -1;
    if (slot < 0) {
        set_error("tcp slot lost");
        return -1;
    }
    uint64_t irq = tcp_conn_table_lock_irqsave();
    tcp_conn_t *c = &tcp_conns[slot];
    if (!c->used || !c->open) {
        tcp_conn_table_unlock_irqrestore(irq);
        set_error("tcp connection closed");
        return -1;
    }
    if (c->tx_busy) {
        tcp_conn_table_unlock_irqrestore(irq);
        set_error("tcp send already active");
        return -1;
    }
    c->tx_busy = 1;
    c->want_ack = c->seq + len;
    c->acked = 0;
    uint32_t first_seq = c->seq;
    tcp_conn_table_unlock_irqrestore(irq);

    int acknowledged = 0;
    for (int attempt = 0; attempt < 3 && !acknowledged; attempt++) {
        tcp_ack_packet_t packet;
        irq = tcp_conn_table_lock_irqsave();
        c = &tcp_conns[slot];
        if (!c->used || c->rst || !c->open) {
            tcp_conn_table_unlock_irqrestore(irq);
            break;
        }
        packet.peer = c->peer;
        packet.sport = c->sport;
        packet.dport = c->dport;
        packet.seq = first_seq;
        packet.ack = c->ack;
        packet.window = tcp_conn_window(c);
        memcpy(packet.mac, c->mac, sizeof(packet.mac));
        tcp_conn_table_unlock_irqrestore(irq);
        {
            /* 诊断：把发出的前 16 字节打出来，确认内容没被破坏。
             * TLS ClientHello 应以 0x16 0x03 0x01 开头。 */
            static int tx_bytes_dbg;
            if (tx_bytes_dbg < 4) {
                tx_bytes_dbg++;
                console_puts("[TXBYTES] ");
                for (uint32_t q = 0; q < 16 && q < len; q++) {
                    const char *hx = "0123456789abcdef";
                    console_putchar(hx[(data[q] >> 4) & 0xF]);
                    console_putchar(hx[data[q] & 0xF]);
                    console_putchar(' ');
                }
                console_puts("\n");
            }
        }
        {
            /* 诊断：打印**实际写进 TCP 头**的 seq/ack/len，以及连接标识，
             * 用来核对我们发的序号与服务端确认的是否同一个连接。 */
            static int txseq_dbg;
            if (txseq_dbg < 10) {
                txseq_dbg++;
                console_puts("[TXSEQ] sport=");
                net_diag_udec((uint64_t)packet.sport);
                console_puts(" seq=");
                net_diag_udec((uint64_t)packet.seq);
                console_puts(" ack=");
                net_diag_udec((uint64_t)packet.ack);
                console_puts(" len=");
                net_diag_udec((uint64_t)len);
                console_puts("\n");
            }
        }
        if (send_tcp(packet.mac, packet.peer, packet.sport, packet.dport,
                     packet.seq, packet.ack, 0x18, packet.window,
                     data, (uint16_t)len) < 0)
            break;
        irq = tcp_conn_table_lock_irqsave();
        c = &tcp_conns[slot];
        if (c->used) c->win_adv = packet.window;
        tcp_conn_table_unlock_irqrestore(irq);
        uint64_t deadline = net_deadline_after_ms(1000);
        while (net_before_deadline(deadline)) {
            irq = tcp_conn_table_lock_irqsave();
            c = &tcp_conns[slot];
            acknowledged = c->used && c->acked;
            int stopped = !c->used || c->rst || !c->open;
            tcp_conn_table_unlock_irqrestore(irq);
            if (acknowledged || stopped) break;
            net_poll(tcp_dispatch_cb, 0, 4096);
            tcp_drain_acks();
            task_yield();
        }
    }
    irq = tcp_conn_table_lock_irqsave();
    c = &tcp_conns[slot];
    if (!c->used || c->rst || !c->open) {
        if (c->used) {
            c->open = false;
            c->tx_busy = 0;
        }
        conn->open = false;
        tcp_conn_table_unlock_irqrestore(irq);
        set_error("tcp reset");
        return -1;
    }
    if (!acknowledged || !c->acked || c->seq != first_seq) {
        c->tx_busy = 0;
        c->want_ack = 0;
        tcp_conn_table_unlock_irqrestore(irq);
        set_error("tcp send acknowledgement timeout");
        return -1;
    }
    c->seq += len;
    {
        static int tx_ok_dbg;
        if (tx_ok_dbg < 12) {
            tx_ok_dbg++;
            console_puts("[TXOK] len=");
            net_diag_udec((uint64_t)len);
            console_puts(" seq=");
            net_diag_udec((uint64_t)c->seq);
            console_puts("\n");
        }
    }
    conn->seq = c->seq;
    conn->ack = c->ack;
    conn->rx_len = c->rx_len;
    c->tx_busy = 0;
    c->want_ack = 0;
    tcp_conn_table_unlock_irqrestore(irq);
    return 0;
}

/**
 * @brief 从已建立的 TCP 连接接收数据
 * @param conn TCP 连接结构体
 * @param buf 输出缓冲区
 * @param cap 缓冲区容量
 * @param len 输出实际接收到的字节数
 * @param poll_rounds 最大轮询次数
 * @return 0 成功，-1 连接被 RST
 */
static int tcp_recv_try_locked(int slot, net_tcp_conn_t *conn, uint8_t *buf,
                               uint32_t cap, uint32_t *received) {
    tcp_conn_t *c = &tcp_conns[slot];
    if (!c->used) return -2;
    if (c->rx_len) {
        *received = tcp_conn_read(c, buf, cap);
        conn->rx_len = c->rx_len;
        conn->ack = c->ack;
        if (c->fin && !c->rx_len) {
            c->open = false;
            conn->open = false;
        }
        return 1;
    }
    if (c->rst) {
        c->open = false;
        conn->open = false;
        return -1;
    }
    if (c->fin || !c->open) {
        c->open = false;
        conn->open = false;
        return 0;
    }
    return 2;
}

int net_tcp_recv(net_tcp_conn_t *conn, uint8_t *buf, uint32_t cap,
                 uint32_t *len, uint32_t poll_rounds) {
    if (!conn || !buf || !len || cap == 0) {
        set_error("bad tcp recv");
        return -1;
    }
    *len = 0;
    int slot = (conn->tcp_slot >= 0 && conn->tcp_slot < NET_TCP_CONNS)
                   ? conn->tcp_slot : -1;
    if (slot < 0) return 0;

    for (uint32_t attempt = 0; ; attempt++) {
        uint64_t irq = tcp_conn_table_lock_irqsave();
        int state = tcp_conns[slot].used
            ? tcp_recv_try_locked(slot, conn, buf, cap, len) : -2;
        tcp_conn_table_unlock_irqrestore(irq);

        if (state == 1) {
            tcp_send_window_update(slot);
            return 0;
        }
        if (state == -1) {
            set_error("tcp reset");
            return -1;
        }
        if (state <= 0) return 0;
        if (attempt >= poll_rounds) return 0;

        /* Never hold the connection-table lock while polling: the packet
         * dispatcher takes the same lock to deliver data. */
        net_poll(tcp_dispatch_cb, 0, 80000);
        tcp_drain_acks();
        task_yield();
    }
}

int net_tcp_peek(net_tcp_conn_t *conn, uint8_t *buf, uint32_t cap, uint32_t *len) {
    if (!conn || !buf || !len || cap == 0) {
        set_error("bad tcp peek");
        return -1;
    }
    *len = 0;
    int slot = (conn->tcp_slot >= 0 && conn->tcp_slot < NET_TCP_CONNS)
                   ? conn->tcp_slot : -1;
    if (slot < 0) return 0;

    net_poll(tcp_dispatch_cb, 0, 20000);
    tcp_drain_acks();

    uint64_t irq = tcp_conn_table_lock_irqsave();
    tcp_conn_t *c = &tcp_conns[slot];
    int rc = 0;
    if (!c->used) {
        conn->open = false;
    } else if (c->rx_len) {
        uint32_t count = c->rx_len < cap ? c->rx_len : cap;
        uint32_t first = NET_TCP_RXBUF_SIZE - c->rx_head;
        if (first > count) first = count;
        memcpy(buf, c->rx_buf + c->rx_head, first);
        if (count > first) memcpy(buf + first, c->rx_buf, count - first);
        *len = count;
    } else if (c->rst) {
        c->open = false;
        conn->open = false;
        rc = -1;
    } else if (c->fin || !c->open) {
        c->open = false;
        conn->open = false;
    }
    tcp_conn_table_unlock_irqrestore(irq);
    if (rc < 0) set_error("tcp reset");
    return rc;
}

void net_tcp_io_seq(const net_tcp_conn_t *conn, uint32_t *in_seq, uint32_t *out_seq) {
    if (in_seq) *in_seq = 0;
    if (out_seq) *out_seq = 0;
    if (!conn || conn->tcp_slot < 0 || conn->tcp_slot >= NET_TCP_CONNS) return;
    tcp_conn_t *c = &tcp_conns[conn->tcp_slot];
    if (!c->used) return;
    if (in_seq) *in_seq = __atomic_load_n(&c->in_seq, __ATOMIC_ACQUIRE);
    if (out_seq) *out_seq = __atomic_load_n(&c->out_seq, __ATOMIC_ACQUIRE);
}

/**
 * @brief 发送 TCP FIN 包关闭连接
 * @param conn TCP 连接结构体
 */
void net_tcp_close(net_tcp_conn_t *conn) {
    if (!conn) return;
    int slot = (conn->tcp_slot >= 0 && conn->tcp_slot < NET_TCP_CONNS)
                   ? conn->tcp_slot : -1;
    tcp_ack_packet_t packet;
    int send_fin = 0;
    if (slot >= 0) {
        uint64_t irq = tcp_conn_table_lock_irqsave();
        tcp_conn_t *c = &tcp_conns[slot];
        if (c->used) {
            if (c->open && !c->fin) {
                memcpy(packet.mac, c->mac, sizeof(packet.mac));
                packet.peer = c->peer;
                packet.sport = c->sport;
                packet.dport = c->dport;
                packet.seq = c->seq;
                packet.ack = c->ack;
                packet.window = tcp_conn_window(c);
                c->seq++;
                send_fin = 1;
            }
            c->used = false;
        }
        tcp_conn_table_unlock_irqrestore(irq);
    } else if (conn->open) {
        memcpy(packet.mac, conn->mac, sizeof(packet.mac));
        packet.peer = conn->peer;
        packet.sport = conn->sport;
        packet.dport = conn->dport;
        packet.seq = conn->seq;
        packet.ack = conn->ack;
        packet.window = NET_TCP_RXBUF_SIZE;
        send_fin = 1;
    }
    if (conn->dport == 443) {
        static int close_dbg;
        if (close_dbg < 20) {
            close_dbg++;
            console_puts("[TCP-CLOSE] sport=");
            net_diag_udec(conn->sport);
            console_puts(" slot=");
            net_diag_udec(slot < 0 ? 999 : (uint64_t)slot);
            console_putchar('\n');
        }
    }
    if (send_fin) {
        send_tcp(packet.mac, packet.peer, packet.sport, packet.dport,
                 packet.seq, packet.ack, 0x11, packet.window, 0, 0);
        conn->seq++;
    }
    /* 槽位释放不依赖 open 状态：net_tcp_recv 收到对端 FIN 时会把
     * conn->open 置 false，旧代码在这里提前 return，导致槽永久泄漏，
     * 8 个连接槽被几次请求耗光后所有新连接报 "tcp slots full"。 */
    conn->open = false;
    conn->tcp_slot = -1;
}

/* 非消费式就绪查询（Linux poll/epoll 用）：数据可读 = 槽 rx_len > 0
 * 或收到 FIN（EOF 可读）。连接未登记槽时回退到 conn 自带缓冲。 */
int net_tcp_rx_available(const net_tcp_conn_t *conn) {
    if (!conn) return 0;
    int slot = (conn->tcp_slot >= 0 && conn->tcp_slot < NET_TCP_CONNS)
                   ? conn->tcp_slot : -1;
    if (slot < 0) return conn->rx_len > 0;
    uint64_t irq = tcp_conn_table_lock_irqsave();
    int ready = tcp_conns[slot].used &&
        (tcp_conns[slot].rx_len > 0 || tcp_conns[slot].fin || tcp_conns[slot].rst);
    tcp_conn_table_unlock_irqrestore(irq);
    return ready;
}

int net_tcp_conn_open(const net_tcp_conn_t *conn) {
    if (!conn) return 0;
    int slot = (conn->tcp_slot >= 0 && conn->tcp_slot < NET_TCP_CONNS)
                   ? conn->tcp_slot : -1;
    if (slot < 0) return conn->open;
    uint64_t irq = tcp_conn_table_lock_irqsave();
    int open = tcp_conns[slot].used && tcp_conns[slot].open;
    tcp_conn_table_unlock_irqrestore(irq);
    return open;
}

/* 泵一轮网络收包分发：把 NIC 收到的 TCP 帧交给分发器落进各连接槽，
 * 并立刻排空延迟 ACK，确保处于 poll/epoll 等待中的连接及时确认收包窗口。 */
void net_pump(void) {
    net_poll(tcp_dispatch_cb, 0, 128);
    tcp_drain_acks();
}

/* UDP 收包队列：UDP(DNS/NTP/DHCP)响应到达时，任何在轮询的任务
 * （httpd 的 accept_cb、poll/epoll 的 tcp_dispatch_cb）都会把包从网卡
 * 描述符消费掉并丢弃——驱动回调后无条件回收 RX 描述符。对策：驱动层
 * 认出 UDP 包就入全局队列（不调用当前回调），UDP 等待者（dns_cb/
 * ntp_cb/dhcp_cb）在自己的轮询循环里显式排空队列。 */
