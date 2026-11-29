/**
 * @file net.h
 * @brief 网络子系统头文件，基于 Intel E1000 网卡实现，支持 DHCP、ARP、ICMP、DNS、TCP、HTTP 等协议
 *
 * @layer   net
 * @owner   src/
 * @stable  internal
 *
 * 依赖    见文件正文 #include；本文件刻意不引入更高层的头
 * 被依赖  见 docs/agents/ 对应子系统地图
 *
 * 索引头文件
 *   类型  net_driver_t    网卡驱动类型
 *         net_device_t    结构体 / 类型别名
 *         net_tcp_conn_t  结构体 / 类型别名
 *   宏    NET_TCP_RXBUF_SIZE  接收缓冲区
 *   函数  net_init                初始化网络子系统，探测并配置网卡硬件
 *         net_primary             获取主网卡设备信息指针，若未初始化则自动调…
 *         net_driver_name         获取网卡驱动类型对应的名称字符串
 *         net_last_error          获取最近一次网络操作的错误描述字符串
 *         net_dhcp                通过 DHCP 协议自动获取 IP 地址、…
 *         net_configure           手动配置网络参数（IP、子网掩码、网关、D…
 *         net_ping                向指定 IP 发送 ICMP Echo R…
 *         net_dns_resolve         通过 DNS 协议解析域名为 IPv4 地址
 *         net_dns_resolve_ipv6    通过 DNS 协议解析域名的 AAAA 记…
 *         net_ntp_sync            通过 NTP 协议向服务器（域名或点分 I…
 *         net_tcp_connect         发起 TCP 三次握手，建立到指定 IP:…
 *         net_tcp_connect_start   非阻塞 connect：只发 SYN 立即…
 *         net_tcp_finish_connect  推进非阻塞 connect：收到 SYN+…
 *         net_tcp_send            通过已建立的 TCP 连接发送数据
 *         net_tcp_recv            从已建立的 TCP 连接接收数据
 *         net_tcp_close           发送 TCP FIN 包关闭连接
 *         net_tcp_listen          在指定端口上开始 TCP 监听
 *         net_tcp_rx_available    非消费式查询：连接接收缓冲是否有数据可读（…
 *         net_tcp_conn_open       非消费式查询：连接是否仍打开（可写）
 *         net_pump                泵一次网络收包分发（供 poll/epol…
 *         net_udp_queue           驱动层调用：UDP 收包入全局队列（避免被…
 *         net_pkt_is_udp          判断帧是否为 IPv4 UDP
 *         net_tcp_accept          接受一个 TCP 客户端连接
 *         net_parse_ipv4          将点分十进制 IPv4 字符串解析为网络字…
 *         net_ipv4_to_str         将网络字节序的 32 位 IPv4 地址转…
 */
#ifndef HBOS_NET_H
#define HBOS_NET_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

/** @brief TCP 连接接收缓冲区大小（字节） */
#define NET_TCP_RXBUF_SIZE 32768

/**
 * @brief 网卡驱动类型枚举
 */
typedef enum {
    NET_DRIVER_NONE = 0,           /**< 未检测到网卡驱动 */
    NET_DRIVER_E1000,              /**< Intel E1000 系列网卡 */
    NET_DRIVER_RTL8139,            /**< Realtek RTL8139 网卡 */
    NET_DRIVER_VIRTIO_NET,         /**< VirtIO 虚拟网卡 */
    NET_DRIVER_PCNET,              /**< AMD PCnet-PCI II (Am79C970A) */
    NET_DRIVER_R8169,              /**< Realtek RTL8168/8111/8169/8101/8125 */
    NET_DRIVER_UNKNOWN_ETHERNET    /**< 未知以太网卡 */
} net_driver_t;

/**
 * @brief 网络设备信息结构体，描述主网卡的状态与配置
 */
typedef struct {
    bool present;                  /**< 网卡是否存在 */
    bool mac_valid;                /**< MAC 地址是否有效 */
    net_driver_t driver;           /**< 网卡驱动类型 */
    uint8_t bus;                   /**< PCI 总线号 */
    uint8_t slot;                  /**< PCI 插槽号 */
    uint8_t func;                  /**< PCI 功能号 */
    uint16_t vendor_id;            /**< PCI 厂商 ID */
    uint16_t device_id;            /**< PCI 设备 ID */
    uint32_t bar0_raw;             /**< BAR0 原始值 */
    uint32_t bar0_base;            /**< BAR0 基地址（去除 I/O 或内存标志位） */
    bool bar0_io;                  /**< BAR0 是否为 I/O 端口映射（否则为内存映射） */
    uint8_t mac[6];                /**< 网卡 MAC 地址 */
    bool link_ready;               /**< 链路是否就绪 */
    bool dhcp_ok;                  /**< DHCP 是否已成功获取地址 */
    uint32_t ip;                   /**< 本机 IPv4 地址（网络字节序） */
    uint32_t netmask;              /**< 子网掩码（网络字节序） */
    uint32_t gateway;              /**< 默认网关地址（网络字节序） */
    uint32_t dns;                  /**< DNS 服务器地址（网络字节序） */
    uint64_t rx_packets;           /**< 已接收数据包计数 */
    uint64_t tx_packets;           /**< 已发送数据包计数 */
    uint64_t rx_bytes;             /**< 已接收字节数 */
    uint64_t tx_bytes;             /**< 已发送字节数 */
    uint64_t rx_dropped;           /**< 接收丢包计数 */
    uint64_t rx_errors;            /**< 接收硬件/帧错误计数 */
    uint64_t tx_errors;            /**< 发送错误计数 */
    uint64_t tx_timeouts;          /**< 发送队列超时计数 */
    uint64_t driver_resets;        /**< 驱动执行的硬件恢复次数 */

    /* ── Driver vtable ────────────────────────────────── */
    int (*send)(const void *frame, uint16_t len);   /**< 发送以太网帧 */
} net_device_t;

/**
 * @brief TCP 连接结构体，维护一条 TCP 连接的状态与缓冲区
 */
typedef struct {
    bool open;                     /**< 连接是否处于打开状态 */
    uint32_t peer;                 /**< 对端 IPv4 地址（网络字节序） */
    uint32_t seq;                  /**< 本端发送序列号 */
    uint32_t ack;                  /**< 本端期望接收的确认号 */
    uint16_t sport;                /**< 本端源端口 */
    uint16_t dport;                /**< 对端目标端口 */
    uint8_t mac[6];                /**< 对端 MAC 地址 */
    uint8_t rx_buf[NET_TCP_RXBUF_SIZE]; /**< 接收缓冲区 */
    uint32_t rx_len;               /**< 接收缓冲区中未读取的数据长度 */
    int tcp_slot;                  /**< net.c 多连接 TCP 槽索引（-1 未登记） */
} net_tcp_conn_t;

/** Raw Ethernet frame callback used by protocol-stack adapters. */
typedef int (*net_frame_callback_t)(const uint8_t *frame, uint16_t length,
                                    void *context);

/** @brief 初始化网络子系统，探测并配置网卡硬件 */
void net_init(void);

/** @brief 获取主网卡设备信息指针，若未初始化则自动调用 net_init */
const net_device_t *net_primary(void);

/** @brief 获取网卡驱动类型对应的名称字符串 */
const char *net_driver_name(net_driver_t driver);

/** @brief 获取最近一次网络操作的错误描述字符串 */
const char *net_last_error(void);

/**
 * Poll raw Ethernet frames through the active NIC driver.
 *
 * This is the hardware boundary used by the optional lwIP IPv6 adapter.
 * The existing IPv4 stack continues to use its protocol-specific callbacks.
 */
int net_poll_frames(net_frame_callback_t callback, void *context,
                    uint32_t spins);

/** @brief 通过 DHCP 协议自动获取 IP 地址、子网掩码、网关和 DNS 配置 */
int net_dhcp(void);

/** @brief 手动配置网络参数（IP、子网掩码、网关、DNS） */
int net_configure(uint32_t ip, uint32_t netmask, uint32_t gateway, uint32_t dns);

/** @brief 向指定 IP 发送 ICMP Echo Request 并等待回复 */
int net_ping(uint32_t ip, uint32_t timeout_ms);

/** @brief 通过 DNS 协议解析域名为 IPv4 地址 */
int net_dns_resolve(const char *name, uint32_t *out_ip);

/** @brief 通过 DNS 协议解析域名的 AAAA 记录（16 字节网络序） */
int net_dns_resolve_ipv6(const char *name, uint8_t out_address[16]);

/** @brief 通过 NTP 协议向服务器（域名或点分 IP）同步时间，写入
 *  g_rtc_ntp_correction_sec（见 rtc_tz.h）。0 成功，-1 失败。 */
int net_ntp_sync(const char *server);

/** @brief 发起 TCP 三次握手，建立到指定 IP:port 的连接 */
int net_tcp_connect(uint32_t ip, uint16_t port, net_tcp_conn_t *conn);

/** @brief 非阻塞 connect：只发 SYN 立即返回（连接状态在槽里推进） */
int net_tcp_connect_start(uint32_t ip, uint16_t port, net_tcp_conn_t *conn);

/**
 * @brief 推进非阻塞 connect：收到 SYN+ACK 时补发最终 ACK 并置 open。
 * @return 0 完成，-1 失败（RST/槽丢失），1 仍在进行（EINPROGRESS）
 */
int net_tcp_finish_connect(net_tcp_conn_t *conn);

/* IPv4 datagrams. Handles survive dup/fork via retain/close. Addresses use
 * the same host-order representation as net_tcp_connect. */
int net_udp_open(void);
int net_udp_retain(int handle);
void net_udp_close(int handle);
int net_udp_bind(int handle, uint16_t port);
int net_udp_bind_address(int handle, uint32_t ip, uint16_t port);
int net_udp_connect(int handle, uint32_t ip, uint16_t port);
int net_udp_name(int handle, int peer, uint32_t *ip, uint16_t *port);
int net_udp_ready(int handle);
int net_udp_send(int handle, uint32_t ip, uint16_t port, const void *data, size_t count);
int net_udp_recv(int handle, void *data, size_t count, uint32_t *ip, uint16_t *port, int peek);

/** @brief 通过已建立的 TCP 连接发送数据 */
int net_tcp_send(net_tcp_conn_t *conn, const uint8_t *data, uint32_t len);

/** @brief 从已建立的 TCP 连接接收数据 */
int net_tcp_recv(net_tcp_conn_t *conn, uint8_t *buf, uint32_t cap, uint32_t *len, uint32_t poll_rounds);

/** @brief 非消费式窥探 TCP 接收缓冲（MSG_PEEK 语义，不推进 rx_head） */
int net_tcp_peek(net_tcp_conn_t *conn, uint8_t *buf, uint32_t cap, uint32_t *len);

/** @brief 发送 TCP FIN 包关闭连接 */
void net_tcp_close(net_tcp_conn_t *conn);

/** @brief 在指定端口上开始 TCP 监听 */
int net_tcp_listen(uint16_t port);

/** @brief 非消费式查询：连接接收缓冲是否有数据可读（含 FIN/EOF） */
int net_tcp_rx_available(const net_tcp_conn_t *conn);

/** @brief 非消费式查询：连接是否仍打开（可写） */
int net_tcp_conn_open(const net_tcp_conn_t *conn);

/** @brief 读取连接收发序列号（用于 EPOLLET 边沿去重后重武装） */
void net_tcp_io_seq(const net_tcp_conn_t *conn, uint32_t *in_seq, uint32_t *out_seq);

/** @brief 泵一次网络收包分发（供 poll/epoll 等待循环处理 AF_INET 收包） */
void net_pump(void);

/** @brief 驱动层调用：UDP 收包入全局队列（避免被 TCP 轮询丢弃） */
void net_udp_queue(const uint8_t *pkt, uint16_t len);

/** @brief UDP 等待者调用：排空全局 UDP 队列交给自己的回调 */
void net_udp_drain(int (*cb)(const uint8_t *, uint16_t, void *), void *arg);

/** @brief 判断帧是否为 IPv4 UDP */
int net_pkt_is_udp(const uint8_t *pkt, uint16_t len);

/** @brief 接受一个 TCP 客户端连接 */
int net_tcp_accept(uint16_t port, net_tcp_conn_t *conn, uint32_t timeout_ms);

/** @brief 非阻塞检查监听端口是否有已完成握手等待 accept 的连接（并推进 SYN-ACK） */
int net_tcp_listen_ready(uint16_t port);

/** @brief 获取主网卡当前 IPv4 地址（网络字节序） */
uint32_t net_primary_ip(void);

/** @brief 一次性完成 TCP 连接、发送请求、接收响应、关闭连接的完整交互 */
int net_tcp_exchange(uint32_t ip, uint16_t port, const uint8_t *request, uint32_t request_len,
                     uint8_t *response, uint32_t response_cap, uint32_t *response_len);

/** @brief 发送 HTTP 请求，支持自定义方法（GET/POST 等） */
int net_http_request(const char *method, const char *host, uint32_t ip, uint16_t port,
                     const char *path, char *out, uint32_t out_cap, uint32_t *out_len);

/** @brief 发送 HTTP GET 请求的便捷封装 */
int net_http_get(const char *host, uint32_t ip, uint16_t port, const char *path,
                 char *out, uint32_t out_cap, uint32_t *out_len);

/** @brief 将点分十进制 IPv4 字符串解析为网络字节序的 32 位整数 */
uint32_t net_parse_ipv4(const char *s);

/** @brief 将网络字节序的 32 位 IPv4 地址转换为点分十进制字符串 */
void net_ipv4_to_str(uint32_t ip, char out[16]);

#endif
