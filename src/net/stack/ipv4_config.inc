const net_device_t *net_primary(void) {
    net_init();
    return &primary;
}

/**
 * @brief 向 DHCP 选项区追加一个 TLV 选项
 * @param p 指向选项区写入位置的指针（写入后自动前移）
 * @param code 选项代码
 * @param len 选项值长度
 * @param data 选项值数据
 */
static void dhcp_opt(uint8_t **p, uint8_t code, uint8_t len, const void *data) {
    *(*p)++ = code; *(*p)++ = len; memcpy(*p, data, len); *p += len;
}

/**
 * @brief 构造并发送 DHCP 数据包（Discover/Request）
 * @param msg DHCP 消息类型（1=Discover, 3=Request）
 * @param xid 事务 ID
 * @param req_ip 请求的 IP 地址（用于 Request 阶段）
 * @param server 服务器标识 IP（用于 Request 阶段）
 * @return 0 成功，-1 失败
 */
static int send_dhcp(uint8_t msg, uint32_t xid, uint32_t req_ip, uint32_t server) {
    dhcp_pkt_t d;
    memset(&d, 0, sizeof(d));
    d.op = 1; d.htype = 1; d.hlen = 6; d.xid = htonl(xid); d.flags = htons(0x8000);
    memcpy(d.chaddr, primary.mac, 6); d.magic = htonl(0x63825363);
    uint8_t *o = d.opts;
    dhcp_opt(&o, 53, 1, &msg);
    if (req_ip) dhcp_opt(&o, 50, 4, &req_ip);
    if (server) dhcp_opt(&o, 54, 4, &server);
    uint8_t params[] = {1,3,6};
    dhcp_opt(&o, 55, sizeof(params), params);
    *o++ = 255;
    uint8_t bcast[6] = {0xff,0xff,0xff,0xff,0xff,0xff};
    return send_udp_raw(bcast, 0, 0xFFFFFFFFU, DHCP_CLIENT_PORT, DHCP_SERVER_PORT, &d, sizeof(d));
}

/** @brief DHCP 等待上下文，用于收集 DHCP 应答中的各项配置 */
typedef struct { uint32_t xid, yiaddr, server, mask, router, dns; uint8_t type; int found; } dhcp_wait_t;

/**
 * @brief DHCP 数据包接收回调，解析 DHCP Offer/ACK 并提取 IP、掩码、网关、DNS 等配置
 * @param pkt 接收到的原始数据包
 * @param len 数据包长度
 * @param arg 指向 dhcp_wait_t 的指针
 * @return 1 成功匹配到目标 DHCP 应答，0 继续轮询
 */
static int dhcp_cb(const uint8_t *pkt, uint16_t len, void *arg) {
    dhcp_wait_t *w = arg;
    if (len < sizeof(eth_hdr_t) + sizeof(ipv4_hdr_t) + sizeof(udp_hdr_t) + DHCP_FIXED_LEN) return 0;
    const eth_hdr_t *eth = (const eth_hdr_t *)pkt;
    if (ntohs(eth->type) != ETH_TYPE_IP) return 0;
    const ipv4_hdr_t *ip = (const ipv4_hdr_t *)(pkt + sizeof(eth_hdr_t));
    if (ip->proto != IP_PROTO_UDP) return 0;
    uint32_t ihl = (ip->ver_ihl & 0x0F) * 4;
    const udp_hdr_t *udp = (const udp_hdr_t *)((const uint8_t *)ip + ihl);
    if (ntohs(udp->dst) != DHCP_CLIENT_PORT) return 0;
    uint16_t udp_len = ntohs(udp->len);
    if (udp_len < sizeof(udp_hdr_t) + DHCP_FIXED_LEN) return 0;
    const dhcp_pkt_t *d = (const dhcp_pkt_t *)((const uint8_t *)udp + sizeof(udp_hdr_t));
    if (ntohl(d->xid) != w->xid) return 0;
    w->yiaddr = d->yiaddr;
    const uint8_t *o = d->opts;
    uint32_t opt_len = udp_len - sizeof(udp_hdr_t) - DHCP_FIXED_LEN;
    if (ntohl(d->magic) != 0x63825363U) return 0;
    for (uint32_t i = 0; i < opt_len && o[i] != 255;) {
        if (o[i] == 0) { i++; continue; }
        if (i + 1 >= opt_len) break;
        uint8_t code = o[i++], olen = o[i++];
        if (i + olen > opt_len) break;
        if (code == 53 && olen >= 1) w->type = o[i];
        if (code == 54 && olen >= 4) memcpy(&w->server, &o[i], 4);
        if (code == 1 && olen >= 4) memcpy(&w->mask, &o[i], 4);
        if (code == 3 && olen >= 4) memcpy(&w->router, &o[i], 4);
        if (code == 6 && olen >= 4) memcpy(&w->dns, &o[i], 4);
        i += olen;
    }
    w->found = 1;
    return 1;
}

/**
 * @brief 通过 DHCP 协议自动获取 IP 地址、子网掩码、网关和 DNS 配置
 * @return 0 成功，-1 失败（链路未就绪或超时）
 */
int net_dhcp(void) {
    net_init();
    if (!primary.link_ready || !primary.mac_valid) {
        set_error("link down");
        return -1;
    }
    uint32_t xid = 0x48424F53U;
    dhcp_wait_t w;
    memset(&w, 0, sizeof(w)); w.xid = xid;
    for (int attempt = 0; attempt < 3 && !w.found; attempt++) {
        if (send_dhcp(1, xid, 0, 0) < 0) break;
        uint64_t deadline = net_deadline_after_ms(1000);
        while (!w.found && net_before_deadline(deadline)) {
            net_udp_drain(dhcp_cb, &w);   /* 一次即可：排空循环内部自会处理整条队列 */
            net_poll(dhcp_cb, &w, 4096);
            task_yield();
        }
    }
    if (!w.found || w.type != 2) {
        set_error("dhcp discover timeout");
        return -1;
    }
    uint32_t offer = w.yiaddr, server = w.server;
    memset(&w, 0, sizeof(w)); w.xid = xid;
    for (int attempt = 0; attempt < 3 && !w.found; attempt++) {
        if (send_dhcp(3, xid, offer, server) < 0) break;
        uint64_t deadline = net_deadline_after_ms(1000);
        while (!w.found && net_before_deadline(deadline)) {
            net_udp_drain(dhcp_cb, &w);   /* 一次即可：排空循环内部自会处理整条队列 */
            net_poll(dhcp_cb, &w, 4096);
            task_yield();
        }
    }
    if (!w.found || w.type != 5) {
        set_error("dhcp request timeout");
        return -1;
    }
    primary.ip = w.yiaddr;
    primary.netmask = w.mask;
    primary.gateway = w.router;
    primary.dns = w.dns;
    primary.dhcp_ok = true;
    memset(neigh_cache, 0, sizeof(neigh_cache));
    if (primary.gateway) {
        uint8_t mac[6];
        (void)arp_resolve(primary.gateway, mac);
    }
    return 0;
}

/**
 * @brief 手动配置网络参数（IP、子网掩码、网关、DNS）
 * @param ip IPv4 地址（网络字节序）
 * @param netmask 子网掩码（网络字节序）
 * @param gateway 默认网关（网络字节序）
 * @param dns DNS 服务器地址（网络字节序）
 * @return 0 成功，-1 参数无效
 */
int net_configure(uint32_t ip, uint32_t netmask, uint32_t gateway, uint32_t dns) {
    net_init();
    if (!primary.link_ready || !primary.mac_valid || ip == 0 || netmask == 0) {
        set_error("bad interface config");
        return -1;
    }
    primary.ip = ip;
    primary.netmask = netmask;
    primary.gateway = gateway;
    primary.dns = dns;
    primary.dhcp_ok = true;
    memset(neigh_cache, 0, sizeof(neigh_cache));
    return 0;
}

/** @brief ICMP ping 等待上下文 */
typedef struct { uint16_t id; int ok; } ping_wait_t;

/**
 * @brief ICMP 数据包接收回调，等待匹配的 Echo Reply
 * @param pkt 接收到的原始数据包
 * @param len 数据包长度
 * @param arg 指向 ping_wait_t 的指针
 * @return 1 收到匹配的 Echo Reply，0 继续轮询
 */
static int ping_cb(const uint8_t *pkt, uint16_t len, void *arg) {
    ping_wait_t *w = arg;
    if (len < sizeof(eth_hdr_t) + sizeof(ipv4_hdr_t) + 8) return 0;
    const eth_hdr_t *eth = (const eth_hdr_t *)pkt;
    if (ntohs(eth->type) != ETH_TYPE_IP) return 0;
    const ipv4_hdr_t *ip = (const ipv4_hdr_t *)(pkt + sizeof(eth_hdr_t));
    if (ip->proto != IP_PROTO_ICMP || ip->dst != primary.ip) return 0;
    const uint8_t *icmp = (const uint8_t *)ip + ((ip->ver_ihl & 0x0F) * 4);
    if (icmp[0] == 0 && ntohs(*(const uint16_t *)(icmp + 4)) == w->id) {
        w->ok = 1; return 1;
    }
    return 0;
}

/**
 * @brief 向指定 IP 发送 ICMP Echo Request 并等待 Echo Reply
 * @param ip 目标 IP 地址（网络字节序）
 * @param timeout_ms 超时时间（毫秒）
 * @return 0 成功，-1 超时或网络未配置
 */
int net_ping(uint32_t ip, uint32_t timeout_ms) {
    if (!primary.dhcp_ok && net_dhcp() < 0) return -1;
    uint8_t mac[6];
    uint32_t next_hop;
    if (net_route_next_hop(ip, &next_hop) < 0) return -1;
    if (arp_resolve(next_hop, mac) < 0) return -1;
    uint8_t icmp[32];
    memset(icmp, 0, sizeof(icmp));
    icmp[0] = 8;
    *(uint16_t *)(icmp + 4) = htons(0x4842);
    *(uint16_t *)(icmp + 6) = htons(1);
    for (int i = 8; i < 32; i++) icmp[i] = (uint8_t)i;
    *(uint16_t *)(icmp + 2) = checksum(icmp, sizeof(icmp));
    ping_wait_t w = {0x4842, 0};
    if (send_ip(mac, ip, IP_PROTO_ICMP, icmp, sizeof(icmp)) < 0) return -1;
    uint64_t deadline = net_deadline_after_ms(timeout_ms ? timeout_ms : 1000U);
    while (!w.ok && net_before_deadline(deadline)) {
        net_udp_drain(ping_cb, &w);
        net_poll(ping_cb, &w, 4096);
        task_yield();
    }
    if (!w.ok) {
        set_error("icmp timeout");
        return -1;
    }
    return 0;
}

/**
 * @brief 将 DNS 域名编码为 DNS 报文中的标签格式（长度前缀 + 数据 + 终止零）
 * @param name 域名字符串（如 "example.com"）
 * @param out 输出缓冲区
 * @param cap 输出缓冲区容量
 * @return 编码后字节数，-1 表示缓冲区不足或域名过长
 */
static int dns_encode(const char *name, uint8_t *out, uint32_t cap) {
    uint32_t pos = 0, lab = 0, lab_pos = 0;
    while (name[pos]) {
        if (lab_pos >= cap) return -1;
        uint32_t len_pos = lab_pos++;
        uint8_t len = 0;
        while (name[pos] && name[pos] != '.') {
            if (lab_pos >= cap || len >= 63) return -1;
            out[lab_pos++] = (uint8_t)name[pos++];
            len++;
        }
        out[len_pos] = len;
        if (name[pos] == '.') pos++;
        lab++;
    }
    if (lab == 0 || lab_pos >= cap) return -1;
    out[lab_pos++] = 0;
    return (int)lab_pos;
}

/** @brief DNS 解析等待上下文 */
typedef struct {
    uint16_t id;
    uint16_t sport;
    uint16_t query_type;
    uint32_t server;
    uint8_t answer[16];
    uint8_t answer_length;
    int found;
    int completed;
} dns_wait_t;

/**
 * @brief DNS 响应接收回调，解析 DNS 应答报文提取 A 或 AAAA 记录
 * @param pkt 接收到的原始数据包
 * @param len 数据包长度
 * @param arg 指向 dns_wait_t 的指针
 * @return 1 收到匹配的完整响应，0 继续轮询
 */
static int dns_cb(const uint8_t *pkt, uint16_t len, void *arg) {
    dns_wait_t *w = arg;
    if (len < sizeof(eth_hdr_t) + sizeof(ipv4_hdr_t) +
              sizeof(udp_hdr_t) + 12U)
        return 0;
    const eth_hdr_t *eth = (const eth_hdr_t *)pkt;
    if (ntohs(eth->type) != ETH_TYPE_IP) return 0;
    const ipv4_hdr_t *ip = (const ipv4_hdr_t *)(pkt + sizeof(eth_hdr_t));
    uint16_t ip_header_length = (uint16_t)((ip->ver_ihl & 0x0F) * 4);
    if (ip_header_length < sizeof(ipv4_hdr_t) ||
        len < sizeof(eth_hdr_t) + ip_header_length + sizeof(udp_hdr_t) ||
        ip->proto != IP_PROTO_UDP || ip->src != w->server ||
        ip->dst != primary.ip)
        return 0;
    const udp_hdr_t *udp =
        (const udp_hdr_t *)((const uint8_t *)ip + ip_header_length);
    if (ntohs(udp->src) != DNS_PORT || ntohs(udp->dst) != w->sport)
        return 0;
    const uint8_t *dns = (const uint8_t *)udp + sizeof(udp_hdr_t);
    uint16_t ulen = ntohs(udp->len);
    if (ulen < sizeof(udp_hdr_t) + 12 ||
        sizeof(eth_hdr_t) + ip_header_length + ulen > len)
        return 0;
    uint16_t dns_len = (uint16_t)(ulen - sizeof(udp_hdr_t));
    if (ntohs(*(const uint16_t *)dns) != w->id) return 0;
    if ((dns[2] & 0x80U) == 0) return 0;
    uint16_t qd = ntohs(*(const uint16_t *)(dns + 4));
    uint16_t an = ntohs(*(const uint16_t *)(dns + 6));
    uint32_t pos = 12;
    for (uint16_t q = 0; q < qd; q++) {
        while (pos < dns_len && dns[pos]) pos += dns[pos] + 1;
        if (pos + 5 > dns_len) return 0;
        pos += 5;
    }
    for (uint16_t a = 0; a < an && pos + 12 <= dns_len; a++) {
        while (pos < dns_len) {
            uint8_t lb = dns[pos++];
            if (!lb) break;
            if ((lb & 0xC0U) == 0xC0U) {
                if (pos >= dns_len) return 0;
                pos++;
                break;
            }
            if ((lb & 0xC0U) || pos + lb > dns_len) return 0;
            pos += lb;
        }
        if (pos + 10 > dns_len) return 0;
        uint16_t type = ntohs(*(const uint16_t *)(dns + pos)); pos += 2;
        uint16_t record_class =
            ntohs(*(const uint16_t *)(dns + pos)); pos += 2;
        pos += 4;
        uint16_t rdlen = ntohs(*(const uint16_t *)(dns + pos)); pos += 2;
        if (record_class == 1 && type == w->query_type &&
            rdlen == w->answer_length && pos + rdlen <= dns_len) {
            memcpy(w->answer, dns + pos, rdlen);
            w->found = 1;
            w->completed = 1;
            return 1;
        }
        if (pos + rdlen > dns_len) return 0;
        pos += rdlen;
    }
    w->completed = 1;
    return 1;
}

static int net_dns_query_server(const char *name, uint16_t query_type,
                                uint8_t *answer, uint8_t answer_length,
                                uint32_t server_override) {
    if (!name || !answer ||
        !((query_type == 1 && answer_length == 4) ||
          (query_type == 28 && answer_length == 16))) {
        set_error("bad dns query");
        return -1;
    }
    if (!primary.dhcp_ok && net_dhcp() < 0) return -1;
    uint8_t mac[6];
    /* 链路未提供 DNS（DHCP 未下发或静态配置留空）时，兜底用公共 DNS 8.8.8.8，
     * 这样"网络未配置 DNS"也能解析域名，而不是直接报错。 */
    uint32_t dns_server = server_override ? server_override :
        (primary.dns ? primary.dns : DNS_FALLBACK_SERVER);
    uint32_t next_hop;
    if (net_route_next_hop(dns_server, &next_hop) < 0) return -1;
    if (arp_resolve(next_hop, mac) < 0) return -1;
    uint8_t msg[300];
    memset(msg, 0, sizeof(msg));
    uint16_t id = (uint16_t)(0x4248U ^ (uint16_t)pit_get_ticks() ^
                             (uint16_t)__atomic_load_n(&next_port, __ATOMIC_RELAXED));
    *(uint16_t *)(msg + 0) = htons(id);
    *(uint16_t *)(msg + 2) = htons(0x0100);
    *(uint16_t *)(msg + 4) = htons(1);
    int qn = dns_encode(name, msg + 12, sizeof(msg) - 16);
    if (qn < 0) {
        set_error("bad dns name");
        return -1;
    }
    uint32_t len = 12 + (uint32_t)qn;
    *(uint16_t *)(msg + len) = htons(query_type); len += 2;
    *(uint16_t *)(msg + len) = htons(1); len += 2;

    for (int attempt = 0; attempt < 3; attempt++) {
        uint16_t sport = net_next_ephemeral_port();
        dns_wait_t w;
        memset(&w, 0, sizeof(w));
        w.id = id;
        w.sport = sport;
        w.query_type = query_type;
        w.server = dns_server;
        w.answer_length = answer_length;
        if (send_udp_raw(mac, primary.ip, dns_server, sport, DNS_PORT,
                         msg, (uint16_t)len) < 0) break;
        uint64_t deadline = net_deadline_after_ms(1000);
        while (!w.completed && net_before_deadline(deadline)) {
            net_udp_drain(dns_cb, &w);
            net_poll(dns_cb, &w, 4096);
            task_yield();
        }
        if (w.found) {
            memcpy(answer, w.answer, answer_length);
            return 0;
        }
        if (w.completed) {
            set_error("dns record not found");
            return -1;
        }
    }
    set_error("dns timeout");
    return -1;
}

static int net_dns_query(const char *name, uint16_t query_type,
                         uint8_t *answer, uint8_t answer_length) {
    return net_dns_query_server(name, query_type, answer, answer_length, 0);
}

#define DNS_DOH_SERVER htonl(0xDF050505u)
#define DNS_DOH_OUTPUT_CAP 4096u
#define DNS_DOH_CA_MAX (512u * 1024u)

static const char *dns_json_space(const char *p, const char *end) {
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n'))
        p++;
    return p;
}

static const char *dns_json_skip_string(const char *p, const char *end) {
    if (p >= end || *p != '"') return NULL;
    for (p++; p < end; p++) {
        if (*p == '\\') {
            if (++p >= end) return NULL;
        } else if (*p == '"') {
            return p + 1;
        }
    }
    return NULL;
}

static const char *dns_json_skip_value(const char *p, const char *end,
                                       unsigned depth) {
    p = dns_json_space(p, end);
    if (p >= end || depth > 16) return NULL;
    if (*p == '"') return dns_json_skip_string(p, end);
    if (*p == '{' || *p == '[') {
        char close = (*p == '{') ? '}' : ']';
        p++;
        for (;;) {
            p = dns_json_space(p, end);
            if (p >= end) return NULL;
            if (*p == close) return p + 1;
            if (*p == ',' || *p == ':') { p++; continue; }
            p = dns_json_skip_value(p, end, depth + 1);
            if (!p) return NULL;
        }
    }
    while (p < end && *p != ',' && *p != ']' && *p != '}' &&
           *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n')
        p++;
    return p;
}

static int dns_json_string(const char **cursor, const char *end,
                           char *out, uint32_t cap) {
    const char *p = *cursor;
    if (p >= end || *p++ != '"' || !cap) return -1;
    uint32_t n = 0;
    while (p < end && *p != '"') {
        char c = *p++;
        if (c == '\\') {
            if (p >= end) return -1;
            c = *p++;
            if (c == 'u') return -1;
            if (c != '"' && c != '\\' && c != '/') return -1;
        }
        if (n + 1 >= cap) return -1;
        out[n++] = c;
    }
    if (p >= end) return -1;
    out[n] = '\0';
    *cursor = p + 1;
    return 0;
}

static const char *dns_json_answer_array(const char *json, const char *end) {
    const char *p = dns_json_space(json, end);
    if (p >= end || *p++ != '{') return NULL;
    for (;;) {
        char key[32];
        p = dns_json_space(p, end);
        if (p >= end || *p == '}') return NULL;
        if (dns_json_string(&p, end, key, sizeof(key)) < 0) return NULL;
        p = dns_json_space(p, end);
        if (p >= end || *p++ != ':') return NULL;
        p = dns_json_space(p, end);
        if (strcmp(key, "Answer") == 0)
            return (p < end && *p == '[') ? p : NULL;
        p = dns_json_skip_value(p, end, 0);
        if (!p) return NULL;
        p = dns_json_space(p, end);
        if (p < end && *p == ',') { p++; continue; }
        return NULL;
    }
}

static int dns_json_first_a(const char *json, uint32_t length,
                            uint32_t *address) {
    const char *end = json + length;
    const char *p = dns_json_answer_array(json, end);
    if (!p) return -1;
    p++;
    for (;;) {
        p = dns_json_space(p, end);
        if (p >= end || *p == ']') return -1;
        if (*p == ',') { p++; continue; }
        if (*p++ != '{') return -1;
        int type = -1;
        char data[256] = {0};
        for (;;) {
            char key[32];
            p = dns_json_space(p, end);
            if (p >= end) return -1;
            if (*p == '}') { p++; break; }
            if (dns_json_string(&p, end, key, sizeof(key)) < 0) return -1;
            p = dns_json_space(p, end);
            if (p >= end || *p++ != ':') return -1;
            p = dns_json_space(p, end);
            if (strcmp(key, "type") == 0) {
                if (p >= end || *p < '0' || *p > '9') return -1;
                type = 0;
                while (p < end && *p >= '0' && *p <= '9') {
                    type = type * 10 + (*p++ - '0');
                    if (type > 65535) return -1;
                }
            } else if (strcmp(key, "data") == 0 && p < end && *p == '"') {
                if (dns_json_string(&p, end, data, sizeof(data)) < 0) return -1;
            } else {
                p = dns_json_skip_value(p, end, 0);
                if (!p) return -1;
            }
            p = dns_json_space(p, end);
            if (p < end && *p == ',') { p++; continue; }
            if (p < end && *p == '}') { p++; break; }
            return -1;
        }
        if (type == 1 && data[0]) {
            uint32_t parsed = net_parse_ipv4(data);
            if (parsed) { *address = parsed; return 0; }
        }
        p = dns_json_space(p, end);
        if (p < end && *p == ',') p++;
        else if (p >= end || *p != ']') return -1;
    }
}

static int dns_doh_body(char *response, uint32_t length,
                        char **body, uint32_t *body_length) {
    if (!response || length < 12 || memcmp(response, "HTTP/1.", 7) != 0 ||
        response[9] != '2' || response[10] != '0' || response[11] != '0')
        return -1;
    for (uint32_t i = 0; i + 3 < length; i++) {
        if (response[i] == '\r' && response[i + 1] == '\n' &&
            response[i + 2] == '\r' && response[i + 3] == '\n') {
            char *payload = response + i + 4;
            uint32_t payload_length = length - i - 4;
            int chunked = 0;
            for (uint32_t h = 0; h + 7 <= i; h++) {
                static const char chunked_text[] = "chunked";
                uint32_t c = 0;
                for (; c < 7; c++) {
                    char ch = response[h + c];
                    if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
                    if (ch != chunked_text[c]) break;
                }
                if (c == 7) { chunked = 1; break; }
            }
            if (chunked) {
                uint32_t read_pos = 0, write_pos = 0;
                for (;;) {
                    uint32_t chunk_size = 0;
                    int digits = 0;
                    while (read_pos < payload_length &&
                           payload[read_pos] != '\r' &&
                           payload[read_pos] != ';') {
                        unsigned char c = (unsigned char)payload[read_pos++];
                        uint32_t nibble;
                        if (c >= '0' && c <= '9') nibble = c - '0';
                        else if (c >= 'a' && c <= 'f') nibble = c - 'a' + 10;
                        else if (c >= 'A' && c <= 'F') nibble = c - 'A' + 10;
                        else return -1;
                        if (chunk_size > (UINT32_MAX - nibble) / 16U)
                            return -1;
                        chunk_size = chunk_size * 16U + nibble;
                        digits++;
                    }
                    if (!digits || read_pos >= payload_length) return -1;
                    while (read_pos < payload_length &&
                           payload[read_pos] != '\r') read_pos++;
                    if (read_pos + 1 >= payload_length ||
                        payload[read_pos] != '\r' ||
                        payload[read_pos + 1] != '\n') return -1;
                    read_pos += 2;
                    if (!chunk_size) break;
                    if (chunk_size > payload_length - read_pos ||
                        read_pos + chunk_size + 2 > payload_length) return -1;
                    memmove(payload + write_pos, payload + read_pos, chunk_size);
                    write_pos += chunk_size;
                    read_pos += chunk_size;
                    if (payload[read_pos] != '\r' ||
                        payload[read_pos + 1] != '\n') return -1;
                    read_pos += 2;
                }
                *body = payload;
                *body_length = write_pos;
            } else {
                *body = payload;
                *body_length = payload_length;
            }
            return 0;
        }
    }
    return -1;
}

static uint64_t dns_doh_backoff_until_ticks = 0;

typedef struct {
    char name[128];
    uint32_t ip;
    uint64_t expire_ticks;
} dns_doh_cache_entry_t;

#define DNS_DOH_CACHE_SIZE 64
static dns_doh_cache_entry_t dns_doh_cache[DNS_DOH_CACHE_SIZE];
static uint32_t dns_doh_cache_cursor;
static spinlock_t dns_doh_cache_lock;
static char *dns_doh_ca_pem_cached;
static uint32_t dns_doh_ca_pem_len;

static int dns_doh_cache_lookup(const char *name, uint32_t *address) {
    if (!name || !address) return -1;
    uint64_t now = pit_get_ticks();
    spinlock_acquire(&dns_doh_cache_lock);
    for (int i = 0; i < DNS_DOH_CACHE_SIZE; i++) {
        if (dns_doh_cache[i].ip && dns_doh_cache[i].expire_ticks > now &&
            strcmp(dns_doh_cache[i].name, name) == 0) {
            *address = dns_doh_cache[i].ip;
            spinlock_release(&dns_doh_cache_lock);
            return 0;
        }
    }
    spinlock_release(&dns_doh_cache_lock);
    return -1;
}

static void dns_doh_cache_store(const char *name, uint32_t ip) {
    if (!name || !ip) return;
    size_t nlen = strlen(name);
    if (nlen == 0 || nlen >= sizeof(dns_doh_cache[0].name)) return;
    uint64_t exp = pit_get_ticks() + pit_ticks_from_ms(300000);
    spinlock_acquire(&dns_doh_cache_lock);
    for (int i = 0; i < DNS_DOH_CACHE_SIZE; i++) {
        if (dns_doh_cache[i].ip && strcmp(dns_doh_cache[i].name, name) == 0) {
            dns_doh_cache[i].ip = ip;
            dns_doh_cache[i].expire_ticks = exp;
            spinlock_release(&dns_doh_cache_lock);
            return;
        }
    }
    uint32_t slot = dns_doh_cache_cursor++ % DNS_DOH_CACHE_SIZE;
    memcpy(dns_doh_cache[slot].name, name, nlen + 1);
    dns_doh_cache[slot].ip = ip;
    dns_doh_cache[slot].expire_ticks = exp;
    spinlock_release(&dns_doh_cache_lock);
}

static volatile uint32_t dns_doh_inflight;

static int net_dns_doh_resolve(const char *name, uint32_t *address) {
    if (dns_doh_cache_lookup(name, address) == 0)
        return 0;
    /* Serialize concurrent DoH HTTPS handshakes: lwIP/mbedTLS secure_https_get_ipv4
     * is not re-entrant, so concurrent calls collide with TCP connection failed
     * and leak synthetic 198.18.x.x fake-IPs into Bilibili/Chromium. */
    while (__atomic_exchange_n(&dns_doh_inflight, 1, __ATOMIC_ACQUIRE) != 0)
        task_yield();
    if (dns_doh_cache_lookup(name, address) == 0) {
        __atomic_store_n(&dns_doh_inflight, 0, __ATOMIC_RELEASE);
        return 0;
    }
    uint64_t now_ticks = pit_get_ticks();
    if (dns_doh_backoff_until_ticks && now_ticks < dns_doh_backoff_until_ticks) {
        __atomic_store_n(&dns_doh_inflight, 0, __ATOMIC_RELEASE);
        return -1;
    }
    uint8_t wire_name[256];
    char path[320];
    char *response = NULL;
    uint32_t response_length = 0;
    int result = -1;

    if (dns_encode(name, wire_name, sizeof(wire_name)) < 0) goto cleanup;
    static const char prefix[] = "/resolve?name=";
    uint32_t path_length = sizeof(prefix) - 1;
    memcpy(path, prefix, path_length);
    for (uint32_t i = 0; name[i]; i++) {
        unsigned char c = (unsigned char)name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '-' || c == '.'))
            goto cleanup;
        if (path_length + 1 >= sizeof(path)) goto cleanup;
        path[path_length++] = (char)c;
    }
    static const char suffix[] = "&type=A";
    if (path_length + sizeof(suffix) > sizeof(path)) goto cleanup;
    memcpy(path + path_length, suffix, sizeof(suffix));

    if (!dns_doh_ca_pem_cached) {
        vfs_node_t *ca_node = vfs_lookup("/etc/ssl/certs/ca-certificates.crt");
        if (!ca_node || ca_node->type != VFS_NODE_FILE || !ca_node->size ||
            ca_node->size > DNS_DOH_CA_MAX)
            goto cleanup;
        char *buf = kmalloc((size_t)ca_node->size + 1U);
        if (!buf) goto cleanup;
        uint32_t offset = 0;
        while (offset < ca_node->size) {
            int got = vfs_read(ca_node, offset, buf + offset,
                               ca_node->size - offset);
            if (got <= 0) {
                kfree(buf);
                goto cleanup;
            }
            offset += (uint32_t)got;
        }
        buf[offset] = '\0';
        spinlock_acquire(&dns_doh_cache_lock);
        if (!dns_doh_ca_pem_cached) {
            dns_doh_ca_pem_cached = buf;
            dns_doh_ca_pem_len = offset;
            buf = NULL;
        }
        spinlock_release(&dns_doh_cache_lock);
        if (buf) kfree(buf);
    }

    response = kmalloc(DNS_DOH_OUTPUT_CAP);
    if (!response) goto cleanup;

    hbos_https_request_v2_t request;
    memset(&request, 0, sizeof(request));
    request.version = HBOS_HTTPS_REQUEST_V2_VERSION;
    request.host = "dns.alidns.com";
    request.path = path;
    request.ca_pem = dns_doh_ca_pem_cached;
    request.output = response;
    request.ca_pem_length = dns_doh_ca_pem_len;
    request.output_capacity = DNS_DOH_OUTPUT_CAP;
    request.port = 443;
    const uint32_t doh_servers[2] = {
        DNS_DOH_SERVER,
        htonl(0xDF060606u),
    };
    int https_rc = -1;
    for (int attempt = 0; attempt < 4; attempt++) {
        response_length = 0;
        uint32_t srv = doh_servers[attempt & 1];
        https_rc = secure_https_get_ipv4(&request, srv, &response_length);
        if (https_rc == 0) break;
        task_sleep_ticks(5);
    }
    if (https_rc < 0) {
        console_puts("[DNS-DOH] HTTPS failed: ");
        console_puts(secure_https_last_error());
        console_putchar('\n');
        goto cleanup;
    }

    char *body = NULL;
    uint32_t body_length = 0;
    if (dns_doh_body(response, response_length, &body, &body_length) < 0) {
        console_puts("[DNS-DOH] HTTP framing failed\n");
        goto cleanup;
    }
    if (dns_json_first_a(body, body_length, address) < 0) {
        console_puts("[DNS-DOH] JSON parse failed: ");
        uint32_t preview = body_length < 320 ? body_length : 320;
        for (uint32_t i = 0; i < preview; i++) {
            char c = body[i];
            console_putchar(c >= 0x20 && c <= 0x7E ? c : '.');
        }
        console_putchar('\n');
        goto cleanup;
    }
    dns_doh_cache_store(name, *address);
    result = 0;

cleanup:
    if (response) kfree(response);
    __atomic_store_n(&dns_doh_inflight, 0, __ATOMIC_RELEASE);
    return result;
}

static uint16_t dns_read_u16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static void dns_write_u16(uint8_t *p, uint16_t value) {
    p[0] = (uint8_t)(value >> 8);
    p[1] = (uint8_t)value;
}

static int dns_parse_question(const uint8_t *packet, uint32_t length,
                              char *name, uint32_t name_capacity,
                              uint16_t *query_type, uint32_t *question_end) {
    if (!packet || length < 17 || dns_read_u16(packet + 4) != 1 ||
        !(dns_read_u16(packet + 2) & 0x8000u))
        return -1;
    uint32_t pos = 12;
    uint32_t used = 0;
    for (;;) {
        if (pos >= length) return -1;
        uint8_t label = packet[pos++];
        if (!label) break;
        if ((label & 0xC0u) || label > 63 || pos + label > length ||
            used + label + (used ? 1u : 0u) >= name_capacity)
            return -1;
        if (used) name[used++] = '.';
        for (uint8_t i = 0; i < label; i++) {
            uint8_t c = packet[pos++];
            if (c < 0x21 || c > 0x7E) return -1;
            name[used++] = (char)c;
        }
    }
    if (pos + 4 > length) return -1;
    name[used] = '\0';
    *query_type = dns_read_u16(packet + pos);
    if (dns_read_u16(packet + pos + 2) != 1) return -1;
    *question_end = pos + 4;
    return 0;
}

static int dns_skip_rr_name(const uint8_t *packet, uint32_t length,
                            uint32_t *position) {
    uint32_t pos = *position;
    for (;;) {
        if (pos >= length) return -1;
        uint8_t label = packet[pos++];
        if (!label) break;
        if ((label & 0xC0u) == 0xC0u) {
            if (pos >= length) return -1;
            pos++;
            *position = pos;
            return 0;
        }
        if ((label & 0xC0u) || label > 63 || pos + label > length)
            return -1;
        pos += label;
    }
    *position = pos;
    return 0;
}

static int dns_has_synthetic_a(const uint8_t *packet, uint32_t length,
                               char *name, uint32_t name_capacity,
                               uint32_t *question_end) {
    uint16_t query_type;
    if (dns_parse_question(packet, length, name, name_capacity, &query_type,
                           question_end) < 0 || query_type != 1)
        return 0;
    uint32_t pos = *question_end;
    uint16_t answers = dns_read_u16(packet + 6);
    for (uint16_t i = 0; i < answers; i++) {
        if (dns_skip_rr_name(packet, length, &pos) < 0 || pos + 10 > length)
            return 0;
        uint16_t type = dns_read_u16(packet + pos);
        uint16_t klass = dns_read_u16(packet + pos + 2);
        uint16_t rdlength = dns_read_u16(packet + pos + 8);
        pos += 10;
        if (pos + rdlength > length) return 0;
        if (type == 1 && klass == 1 && rdlength == 4 &&
            packet[pos] == 198 && (packet[pos + 1] == 18 ||
                                   packet[pos + 1] == 19))
            return 1;
        pos += rdlength;
    }
    return 0;
}

static uint32_t dns_make_a_response(uint8_t *packet, uint32_t capacity,
                                    uint32_t question_end, uint32_t address) {
    const uint32_t response_length = question_end + 16;
    if (response_length > capacity) return 0;
    uint16_t flags = dns_read_u16(packet + 2);
    flags = (uint16_t)((flags | 0x8080u) & ~0x020Fu);
    dns_write_u16(packet + 2, flags);
    dns_write_u16(packet + 4, 1);
    dns_write_u16(packet + 6, 1);
    dns_write_u16(packet + 8, 0);
    dns_write_u16(packet + 10, 0);
    uint32_t pos = question_end;
    packet[pos++] = 0xC0;
    packet[pos++] = 0x0C;
    dns_write_u16(packet + pos, 1); pos += 2;
    dns_write_u16(packet + pos, 1); pos += 2;
    packet[pos++] = 0;
    packet[pos++] = 0;
    packet[pos++] = 1;
    packet[pos++] = 44;
    dns_write_u16(packet + pos, 4); pos += 2;
    memcpy(packet + pos, &address, 4);
    return response_length;
}

/**
 * @brief 通过 DNS 协议解析域名为 IPv4 地址
 * @param name 域名字符串
 * @param out_ip 输出解析到的 IPv4 地址（网络字节序）
 * @return 0 成功，-1 失败（参数无效或解析超时）
 */
int net_dns_resolve(const char *name, uint32_t *out_ip) {
    if (!name || !out_ip) {
        set_error("bad dns query");
        return -1;
    }
    uint32_t literal = net_parse_ipv4(name);
    if (literal) {
        *out_ip = literal;
        return 0;
    }
    int status = net_dns_query(name, 1, (uint8_t *)out_ip, 4);
    if (status == 0) {
        uint32_t host_ip = ntohl(*out_ip);
        if ((host_ip & 0xFFFE0000u) != 0xC6120000u) return 0;
    }
    /* Some upstream resolvers intentionally synthesize 198.18/15 answers.
     * Query a public resolver directly over UDP before the DoH fallback. The
     * fetched records are still checked by the caller's TLS certificate
     * validation, while avoiding dependence on a second TLS handshake from a
     * network stack whose DNS endpoint itself may be filtered. */
    {
        uint8_t public_answer[4];
        if (net_dns_query_server(name, 1, public_answer, sizeof(public_answer),
                                 DNS_FALLBACK_SERVER) == 0) {
            uint32_t candidate;
            memcpy(&candidate, public_answer, sizeof(candidate));
            uint32_t candidate_host = ntohl(candidate);
            if ((candidate_host & 0xFFFE0000u) != 0xC6120000u) {
                *out_ip = candidate;
                console_puts("[DNS-UDP-PUBLIC] fallback success\n");
                set_error("ok");
                return 0;
            }
        }
    }
    if (!primary.dhcp_ok || net_dns_doh_resolve(name, out_ip) < 0) {
        if (status == 0) {
            set_error("ok");
            return 0;
        }
        set_error("DNS and DoH lookup failed");
        return -1;
    }
    console_puts("[DNS-DOH] secure fallback success\n");
    set_error("ok");
    return 0;
}

int net_dns_resolve_ipv6(const char *name, uint8_t out_address[16]) {
    return net_dns_query(name, 28, out_address, 16);
}

/** @brief NTP 服务端口号（RFC 5905） */
#define NTP_PORT 123
/** @brief NTP 时间戳纪元 (1900-01-01) 到 Unix 纪元 (1970-01-01) 的秒数差 */
#define NTP_UNIX_EPOCH_DELTA 2208988800ULL

/** @brief NTP 应答等待上下文 */
typedef struct { uint16_t sport; uint64_t unix_sec; int found; } ntp_wait_t;

/**
 * @brief NTP 应答接收回调，从 Transmit Timestamp 字段提取服务器时间
 * @return 1 收到匹配的应答，0 继续轮询
 */
static int ntp_cb(const uint8_t *pkt, uint16_t len, void *arg) {
    ntp_wait_t *w = arg;
    if (len < sizeof(eth_hdr_t) + sizeof(ipv4_hdr_t) + sizeof(udp_hdr_t) + 48) return 0;
    const eth_hdr_t *eth = (const eth_hdr_t *)pkt;
    if (ntohs(eth->type) != ETH_TYPE_IP) return 0;
    const ipv4_hdr_t *ip = (const ipv4_hdr_t *)(pkt + sizeof(eth_hdr_t));
    if (ip->proto != IP_PROTO_UDP || ip->dst != primary.ip) return 0;
    const udp_hdr_t *udp = (const udp_hdr_t *)((const uint8_t *)ip + ((ip->ver_ihl & 0x0F) * 4));
    if (ntohs(udp->dst) != w->sport) return 0;
    uint16_t ulen = ntohs(udp->len);
    if (ulen < sizeof(udp_hdr_t) + 48) return 0;
    const uint8_t *ntp = (const uint8_t *)udp + sizeof(udp_hdr_t);
    int mode = ntp[0] & 0x07;
    if (mode != 4 && mode != 5) return 0;   /* 4=server, 5=broadcast（宽松接受） */
    uint32_t tx_sec = ntohl(*(const uint32_t *)(ntp + 40));
    if (tx_sec < (uint32_t)NTP_UNIX_EPOCH_DELTA) return 0;   /* 应答里没给出合理时间戳 */
    w->unix_sec = (uint64_t)tx_sec - NTP_UNIX_EPOCH_DELTA;
    w->found = 1;
    return 1;
}

/**
 * @brief 通过 NTP 协议向服务器同步时间
 * @param server 服务器域名或点分 IP（如 "pool.ntp.org" 或 "132.163.96.1"）
 * @return 0 成功（已更新 g_rtc_ntp_correction_sec），-1 失败
 */
int net_ntp_sync(const char *server) {
    if (!server || !*server) {
        set_error("bad ntp server");
        return -1;
    }
    uint32_t ntp_server;
    if (net_dns_resolve(server, &ntp_server) < 0) return -1;
    uint8_t mac[6];
    uint32_t next_hop;
    if (net_route_next_hop(ntp_server, &next_hop) < 0) return -1;
    if (arp_resolve(next_hop, mac) < 0) return -1;

    uint8_t req[48];
    memset(req, 0, sizeof(req));
    req[0] = (0 << 6) | (4 << 3) | 3;   /* LI=0, VN=4, Mode=3 (client) */

    for (int attempt = 0; attempt < 3; attempt++) {
        uint16_t sport = net_next_ephemeral_port();
        ntp_wait_t w = {sport, 0, 0};
        if (send_udp_raw(mac, primary.ip, ntp_server, sport, NTP_PORT,
                         req, sizeof(req)) < 0) break;
        uint64_t deadline = net_deadline_after_ms(1000);
        while (!w.found && net_before_deadline(deadline)) {
            net_udp_drain(ntp_cb, &w);
            net_poll(ntp_cb, &w, 4096);
            task_yield();
        }
        if (w.found) {
            int64_t cmos_epoch = rtc_tz_cmos_epoch_now();
            g_rtc_ntp_correction_sec = (long long)w.unix_sec - cmos_epoch;
            return 0;
        }
    }
    set_error("ntp timeout");
    return -1;
}

/**
 * @brief 多连接 TCP 槽：每个活动连接一个状态槽，接收分发回调按
 * (对端 IP, 本端源端口) 路由，任意连接轮询时其余连接的数据也会落进
 * 各自的 rx_buf，不再互相丢弃（Chromium/Linux AF_INET socket 需要
 * 并发连接）。
 */
