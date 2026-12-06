/**
 * @file net.c
 * @brief 网络子系统实现：Intel E1000 / Realtek RTL8139 / AMD PCnet / VirtIO-net
 *        多驱动轮询收发，支持 DHCP、ARP、ICMP ping、DNS、TCP、HTTP 等协议
 */

#include "net.h"
#include "core/pmm.h"
#include "https.h"
#include "vfs.h"
#include "net_virtio.h"
#include "net/nic_r8169.h"
#include "net/nic_e1000e_ids.h"
#include "pci.h"
#include "string.h"
#include "smp.h"
#include "errno.h"

extern void console_puts(const char *s);
extern void console_putchar(char c);
extern void linux_compat_epoll_notify(void);

/** @brief 诊断用十进制打印（net.c 内部使用，避免依赖 tools 层） */
void net_diag_udec(uint64_t v) {
    char b[24]; int i = 0;
    if (!v) b[i++] = '0';
    else { char t[24]; int j = 0;
           while (v) { t[j++] = (char)('0' + (int)(v % 10)); v /= 10; }
           while (j) b[i++] = t[--j]; }
    b[i] = 0;
    console_puts(b);
}
#include "core/cpu.h"
#include "core/io.h"
#include "core/vmm.h"
#include "core/heap.h"
#include "core/task.h"
#include "core/wait.h"
#include "rtc_tz.h"

/** @brief PCI 设备类型：网络控制器 */
#define PCI_CLASS_NETWORK      0x02
/** @brief PCI 子类型：以太网控制器 */
#define PCI_SUBCLASS_ETHERNET  0x00

/** @brief E1000 控制寄存器偏移 */
#define E1000_CTRL   0x0000
/** @brief E1000 状态寄存器偏移 */
#define E1000_STATUS 0x0008
/** @brief E1000 中断屏蔽清除寄存器偏移 */
#define E1000_IMC    0x00D8
/** @brief E1000 接收控制寄存器偏移 */
#define E1000_RCTL   0x0100
/** @brief E1000 发送控制寄存器偏移 */
#define E1000_TCTL   0x0400
/** @brief E1000 发送帧间间隔寄存器偏移 */
#define E1000_TIPG   0x0410
/** @brief E1000 接收描述符基地址低 32 位 */
#define E1000_RDBAL  0x2800
/** @brief E1000 接收描述符基地址高 32 位 */
#define E1000_RDBAH  0x2804
/** @brief E1000 接收描述符环长度 */
#define E1000_RDLEN  0x2808
/** @brief E1000 接收描述符头指针 */
#define E1000_RDH    0x2810
/** @brief E1000 接收描述符尾指针 */
#define E1000_RDT    0x2818
/** @brief E1000 发送描述符基地址低 32 位 */
#define E1000_TDBAL  0x3800
/** @brief E1000 发送描述符基地址高 32 位 */
#define E1000_TDBAH  0x3804
/** @brief E1000 发送描述符环长度 */
#define E1000_TDLEN  0x3808
/** @brief E1000 发送描述符头指针 */
#define E1000_TDH    0x3810
/** @brief E1000 发送描述符尾指针 */
#define E1000_TDT    0x3818
/** @brief E1000 接收地址低 32 位（MAC 地址寄存器 0） */
#define E1000_RAL0   0x5400
/** @brief E1000 接收地址高 32 位（MAC 地址寄存器 0） */
#define E1000_RAH0   0x5404

/** @brief E1000 控制寄存器：链路建立（Set Link Up，自保持位） */
#define E1000_CTRL_SLU   (1U << 6)
/** @brief E1000 控制寄存器：MAC 自复位（自清位，置位后需轮询等待清零） */
#define E1000_CTRL_RST   (1U << 26)
/** @brief E1000 状态寄存器：链路已建立 */
#define E1000_STATUS_LU  (1U << 1)
/** @brief E1000 EEPROM/NVM 读寄存器偏移 */
#define E1000_EERD       0x0014
/** @brief EERD：启动一次读（自清位） */
#define E1000_EERD_START (1U << 0)
/** @brief EERD：读完成，数据在 bit16-31 */
#define E1000_EERD_DONE  (1U << 4)
/** @brief MAC 复位等待上限（毫秒）；真机上复位通常 <10ms，给足余量 */
#define E1000_RESET_TIMEOUT_MS   100U
/** @brief MDI 控制寄存器（PHY 读写统一走它；Linux e1000e regs.h: E1000_MDIC） */
#define E1000_MDIC               0x0020
#define E1000_MDIC_DATA_MASK     0x0000FFFFU  /**< 读回的数据 */
#define E1000_MDIC_REG_MASK      0x001F0000U  /**< PHY 寄存器号 */
#define E1000_MDIC_REG_SHIFT     16
#define E1000_MDIC_PHY_SHIFT     21
#define E1000_MDIC_OP_WRITE      0x04000000U
#define E1000_MDIC_OP_READ       0x08000000U
#define E1000_MDIC_READY         0x10000000U  /**< 事务完成 */
#define E1000_MDIC_ERROR         0x40000000U  /**< 事务失败 */
/** @brief IEEE 802.3 标准 PHY 寄存器：基本模式状态（BMSR）与链路位 */
#define E1000_MII_BMSR           0x01U
#define E1000_BMSR_LSTATUS       0x0004U
/** @brief MDIC 单次事务等待上限（毫秒）；典型 <50us，给足余量 */
#define E1000_MDIC_TIMEOUT_MS    10U
/** @brief MDIC 等待的自旋上限：PIT 未推进时的兜底 */
#define E1000_MDIC_STALL_SPINS   200000U
/** @brief 链路建立等待上限（毫秒）；千兆自协商在真机上可能耗时数秒 */
#define E1000_LINK_TIMEOUT_MS    4000U
/** @brief 链路等待的自旋上限：PIT tick 尚未推进（启动早期）时的兜底 */
#define E1000_LINK_STALL_SPINS   20000000U

/** @brief 接收描述符环大小 */
#define RX_COUNT 32
/** @brief 发送描述符环大小 */
#define TX_COUNT 16
/** @brief 单个数据包缓冲区大小（字节） */
#define PKT_SIZE 2048

/** @brief 以太网帧类型：IPv4 */
#define ETH_TYPE_IP  0x0800
/** @brief 以太网帧类型：ARP */
#define ETH_TYPE_ARP 0x0806
/** @brief IP 协议号：ICMP */
#define IP_PROTO_ICMP 1
/** @brief IP 协议号：TCP */
#define IP_PROTO_TCP  6
/** @brief IP 协议号：UDP */
#define IP_PROTO_UDP  17

/** @brief DHCP 客户端端口号 */
#define DHCP_CLIENT_PORT 68
/** @brief DHCP 服务器端口号 */
#define DHCP_SERVER_PORT 67
/** @brief DNS 服务端口号 */
#define DNS_PORT 53
/** @brief 默认公共 DNS 服务器（8.8.8.8），当链路未提供 DNS 时兜底使用。
 *  四个八位组都是 8，网络字节序与主机字节序相同，可直接用字面量。 */
#define DNS_FALLBACK_SERVER 0x08080808u
/* 127.0.0.1 的网络字节序表示（字节 7F 00 00 01 → u32 LE） */
#define NET_LOOPBACK_V4 0x0100007Fu
/** @brief DHCP 报文固定部分长度（含选项前缀） */
#define DHCP_FIXED_LEN 240
/** @brief 邻居缓存（ARP 表）条目数 */
#define NEIGH_CACHE_SIZE 16
/** @brief TCP 最大段大小（字节） */
#define TCP_MSS 1460
/**
 * @brief net_tcp_exchange 的接收总截止时间（ms）。
 *
 * 旧实现在 net_tcp_exchange 里用固定 80 次迭代当"总传输量预算"，把大响应
 * 截断在 80 个 TCP 段（PERFORMANCE.md §6.1.1）。修复后循环只由协议事件
 * （FIN/RST/收满/缓冲写满）终止，这个截止时间仅作对端彻底挂死时的兜底，
 * 同时顺带堵上 §5 待办 #11 说的"无 PIT 截止可卡数分钟"。
 */
#define NET_TCP_EXCHANGE_TIMEOUT_MS 30000u
/**
 * @brief "连续多久零进展"才判定对端停发（毫秒，墙钟计时）。
 *
 * 旧实现用固定轮数（16 轮 × 4 次 poll × 每轮 80000 自旋 + 10ms PIT tick
 * ≈ 640ms）判空闲，这个值**小于 RFC 6298 规定的最小 RTO（1000ms）**：
 * 合法但稍慢的服务端只要一次重传间隙超过 ~800ms（正文中途暂停、拥塞、
 * 慢链路），就会被误判成"对端停发"并报 tcp response truncated——
 * 对端既没停发也没丢数据，是本端提前放弃（双 ISO A/B 实测确认）。
 *
 * 轮数还隐含依赖"每轮耗时固定"这个不成立的假设（自旋次数、PIT 频率、
 * 驱动实现都影响单轮墙钟），故改为直接按墙钟判定，并取 ≥3×RTO 的余量，
 * 与 30s 绝对兜底形成两级保护。
 */
#define NET_TCP_EXCHANGE_IDLE_MS 5000u

/**
 * @brief E1000 接收描述符结构体
 */
typedef struct {
    volatile uint64_t addr;        /**< 缓冲区物理地址 */
    volatile uint16_t length;      /**< 接收到的数据包长度 */
    volatile uint16_t checksum;    /**< 数据包校验和 */
    volatile uint8_t status;       /**< 描述符状态（bit0=DD 表示完成） */
    volatile uint8_t errors;       /**< 接收错误标志 */
    volatile uint16_t special;     /**< 特殊字段（VLAN 等） */
} __attribute__((packed)) e1000_rx_desc_t;

/**
 * @brief E1000 发送描述符结构体
 */
typedef struct {
    volatile uint64_t addr;        /**< 缓冲区物理地址 */
    volatile uint16_t length;      /**< 数据包长度 */
    volatile uint8_t cso;          /**< 校验和偏移 */
    volatile uint8_t cmd;          /**< 命令字段（bit0=EOP, bit1=IFCS, bit3=RS） */
    volatile uint8_t status;       /**< 描述符状态（bit0=DD 表示发送完成） */
    volatile uint8_t css;          /**< 校验和起始位置 */
    volatile uint16_t special;     /**< 特殊字段（VLAN 等） */
} __attribute__((packed)) e1000_tx_desc_t;

/**
 * @brief 以太网帧头结构体
 */
typedef struct {
    uint8_t dst[6];                /**< 目标 MAC 地址 */
    uint8_t src[6];                /**< 源 MAC 地址 */
    uint16_t type;                 /**< 以太网类型（如 IP、ARP） */
} __attribute__((packed)) eth_hdr_t;

/**
 * @brief IPv4 报头结构体
 */
typedef struct {
    uint8_t ver_ihl;               /**< 版本号（高 4 位）与首部长度（低 4 位，以 4 字节为单位） */
    uint8_t tos;                   /**< 服务类型 */
    uint16_t len;                  /**< 总长度（含首部与数据） */
    uint16_t id;                   /**< 标识符 */
    uint16_t frag;                 /**< 片偏移与标志 */
    uint8_t ttl;                   /**< 生存时间 */
    uint8_t proto;                 /**< 上层协议号 */
    uint16_t csum;                 /**< 首部校验和 */
    uint32_t src;                  /**< 源 IP 地址（网络字节序） */
    uint32_t dst;                  /**< 目的 IP 地址（网络字节序） */
} __attribute__((packed)) ipv4_hdr_t;

/**
 * @brief UDP 报头结构体
 */
typedef struct {
    uint16_t src;                  /**< 源端口号 */
    uint16_t dst;                  /**< 目标端口号 */
    uint16_t len;                  /**< UDP 报文总长度 */
    uint16_t csum;                 /**< 校验和 */
} __attribute__((packed)) udp_hdr_t;

/**
 * @brief TCP 报头结构体（不含选项）
 */
typedef struct {
    uint16_t src;                  /**< 源端口号 */
    uint16_t dst;                  /**< 目标端口号 */
    uint32_t seq;                  /**< 序列号 */
    uint32_t ack;                  /**< 确认号 */
    uint8_t off_flags_hi;          /**< 数据偏移（高 4 位，以 4 字节为单位）与保留位 */
    uint8_t flags;                 /**< TCP 标志位（SYN/ACK/FIN/RST 等） */
    uint16_t win;                  /**< 接收窗口大小 */
    uint16_t csum;                 /**< 校验和 */
    uint16_t urg;                  /**< 紧急指针 */
} __attribute__((packed)) tcp_hdr_t;

/**
 * @brief ARP 数据包结构体
 */
typedef struct {
    uint16_t htype;                /**< 硬件类型（1=以太网） */
    uint16_t ptype;                /**< 协议类型（0x0800=IPv4） */
    uint8_t hlen;                  /**< 硬件地址长度（6） */
    uint8_t plen;                  /**< 协议地址长度（4） */
    uint16_t op;                   /**< 操作码（1=请求, 2=应答） */
    uint8_t sha[6];                /**< 发送方硬件地址 */
    uint32_t spa;                  /**< 发送方协议地址（IP） */
    uint8_t tha[6];                /**< 目标硬件地址 */
    uint32_t tpa;                  /**< 目标协议地址（IP） */
} __attribute__((packed)) arp_pkt_t;

/**
 * @brief DHCP 数据包结构体
 */
typedef struct {
    uint8_t op, htype, hlen, hops; /**< 操作码(1=请求,2=应答)、硬件类型、硬件地址长度、跳数 */
    uint32_t xid;                  /**< 事务 ID */
    uint16_t secs, flags;          /**< 秒数、标志位 */
    uint32_t ciaddr, yiaddr, siaddr, giaddr; /**< 客户端/分配/服务器/中继 IP 地址 */
    uint8_t chaddr[16];            /**< 客户端硬件地址 */
    uint8_t legacy[192];           /**< 传统引导文件名与服务器名字段 */
    uint32_t magic;                /**< DHCP 魔数（0x63825363） */
    uint8_t opts[312];             /**< DHCP 选项区域 */
} __attribute__((packed)) dhcp_pkt_t;

/** @brief 主网卡设备信息 */
static net_device_t primary;
/** @brief 网络子系统是否已初始化标志 */
static int initialized;
/** @brief E1000 MMIO 寄存器基地址指针 */
static volatile uint8_t *mmio;
/** @brief E1000 接收描述符环 */
static e1000_rx_desc_t rx_desc[RX_COUNT] __attribute__((aligned(16)));
/** @brief E1000 发送描述符环 */
static e1000_tx_desc_t tx_desc[TX_COUNT] __attribute__((aligned(16)));
/** @brief 接收数据包缓冲区 */
static uint8_t rx_buf[RX_COUNT][PKT_SIZE] __attribute__((aligned(16)));
/** @brief 发送数据包缓冲区 */
static uint8_t tx_buf[TX_COUNT][PKT_SIZE] __attribute__((aligned(16)));
/** @brief 发送描述符尾指针索引 */
static uint16_t tx_tail;
/**
 * @brief 接收描述符尾指针索引（RDT 的内存镜像）。
 *
 * E1000 的 RDT 是「软件私有」寄存器：硬件只读、不回写，只有驱动在初始化和
 * 每次回收描述符后写它。因此下一个待检查的描述符下标完全可以放在内存里，
 * 不必在每次轮询自旋里 reg_read(E1000_RDT)——MMIO 窗口是以 VMM_CD 映射的，
 * 每次读都是实打实的一笔 PCIe/VM-exit 事务，而结果恒等于驱动自己上次写的值。
 */
static uint16_t rx_tail;
/** @brief IP 报文标识符计数器 */
static uint32_t ip_id = 1;
/** @brief 原子分配临时端口及服务端初始序列号 */
static uint32_t next_port = 49152;
static uint16_t net_next_ephemeral_port(void) {
    uint32_t ticket = __atomic_fetch_add(&next_port, 1, __ATOMIC_RELAXED);
    return (uint16_t)(49152U + ((ticket - 49152U) % 16384U));
}
/** @brief 最近一次错误描述字符串 */
static const char *last_error = "ok";

/**
 * @brief 邻居缓存条目（ARP 表项）
 */
typedef struct {
    int valid;                     /**< 条目是否有效 */
    uint32_t ip;                   /**< IP 地址（网络字节序） */
    uint8_t mac[6];                /**< MAC 地址 */
    uint32_t age;                  /**< 老化时间戳（用于 LRU 替换） */
} neigh_entry_t;

/** @brief 邻居缓存（ARP 表） */
static neigh_entry_t neigh_cache[NEIGH_CACHE_SIZE];
/** @brief 邻居缓存时钟，用于 LRU 老化 */
static uint32_t neigh_clock;

/** @brief 16 位字节序交换 */
static uint16_t bswap16(uint16_t v) { return (uint16_t)((v << 8) | (v >> 8)); }
/** @brief 32 位字节序交换 */
static uint32_t bswap32(uint32_t v) {
    return ((v & 0xFF) << 24) | ((v & 0xFF00) << 8) |
           ((v >> 8) & 0xFF00) | ((v >> 24) & 0xFF);
}
/** @brief 主机序转网络序（16 位） */
#define htons(x) bswap16((uint16_t)(x))
/** @brief 网络序转主机序（16 位） */
#define ntohs(x) bswap16((uint16_t)(x))
/** @brief 主机序转网络序（32 位） */
#define htonl(x) bswap32((uint32_t)(x))
/** @brief 网络序转主机序（32 位） */
#define ntohl(x) bswap32((uint32_t)(x))

/**
 * @brief 从 E1000 MMIO 寄存器空间读取 32 位值
 * @param off 寄存器偏移量
 * @return 读取到的 32 位值
 */
static inline uint32_t reg_read(uint32_t off) {
    return *(volatile uint32_t *)(mmio + off);
}

/**
 * @brief 向 E1000 MMIO 寄存器空间写入 32 位值
 * @param off 寄存器偏移量
 * @param val 要写入的值
 */
static inline void reg_write(uint32_t off, uint32_t val) {
    *(volatile uint32_t *)(mmio + off) = val;
}

/**
 * @brief 根据 PCI 厂商 ID 和设备 ID 检测网卡驱动类型
 * @param vendor PCI 厂商 ID
 * @param device PCI 设备 ID
 * @return 对应的网卡驱动类型枚举值
 */
static net_driver_t detect_driver(uint16_t vendor, uint16_t device) {
    if (vendor == 0x8086) {
        /*
         * Intel 网卡分两代，必须**取并集**判定，不能只查 e1000e 表：
         *   - 老 8254x 家族（82540/82541/82545/82546/82547 等，0x1004~0x10B5）
         *     由本文件里原来的 e1000 后端驱动，它们的 ID **不在** e1000e 表里
         *     （e1000e 只管 82571 及以后）；漏掉就会出现"QEMU 的 e1000
         *     (82540EM, 0x100E) 反而认不出来"这种倒退。
         *   - 82571 及以后（82571/82572/82573/82574/82583/80003ES2LAN/
         *     82566/82567/ICH8~10/I217/I218/I219/I210/I211）走 e1000e 表
         *     （113 条，见 net/nic_e1000e_ids.h，照抄 Linux 7.2.8）。
         * 两张表的 ID 不重叠，并集即"所有能被 e1000 后端驱动的 Intel 网卡"。
         */
        switch (device) {
            case 0x1004: case 0x1008: case 0x1009: case 0x100C:
            case 0x100D: case 0x100E: case 0x100F: case 0x1010:
            case 0x1011: case 0x1012: case 0x1013: case 0x1014:
            case 0x1015: case 0x1016: case 0x1017: case 0x1018:
            case 0x1019: case 0x101A: case 0x101D: case 0x101E:
            case 0x1026: case 0x1027: case 0x1028: case 0x105E:
            case 0x105F: case 0x1060: case 0x1075: case 0x1076:
            case 0x1077: case 0x1078: case 0x1079: case 0x107A:
            case 0x107B: case 0x107C: case 0x108A: case 0x1099:
            case 0x10B5: case 0x10B9: case 0x10BA: case 0x10BB:
            case 0x10BC: case 0x10C4: case 0x10C5: case 0x10D5:
            case 0x10D6: case 0x10D9: case 0x10DA: case 0x10E5:
                return NET_DRIVER_E1000;
            default: break;
        }
        if (e1000e_model_name(device)) return NET_DRIVER_E1000;
    }
    if (vendor == 0x1022 && device == 0x2000) return NET_DRIVER_PCNET;
    if (vendor == 0x10EC && device == 0x8139) return NET_DRIVER_RTL8139;
    /* RTL8168/8111/8169/8101/8125 的真实型号要从 XID 寄存器读，device id 只
     * 用来认领——判定表放在驱动里，避免网卡家族扩充时改这里的 switch。 */
    if (r8169_probe(vendor, device)) return NET_DRIVER_R8169;
    if (vendor == 0x1AF4 && (device == 0x1000 || device == 0x1041)) return NET_DRIVER_VIRTIO_NET;
    return NET_DRIVER_UNKNOWN_ETHERNET;
}

/**
 * @brief 获取网卡驱动类型对应的名称字符串
 * @param driver 驱动类型枚举值
 * @return 驱动名称字符串
 */
const char *net_driver_name(net_driver_t driver) {
    switch (driver) {
        case NET_DRIVER_E1000: return "Intel E1000";
        case NET_DRIVER_RTL8139: return "Realtek RTL8139";
        case NET_DRIVER_VIRTIO_NET: return "VirtIO net";
        case NET_DRIVER_PCNET: return "AMD PCnet";
        case NET_DRIVER_R8169: return r8169_driver_name();
        case NET_DRIVER_UNKNOWN_ETHERNET: return "unknown ethernet";
        default: return "none";
    }
}

/**
 * @brief 设置最近一次网络操作的错误描述
 * @param msg 错误描述字符串，若为 NULL 则使用默认 "error"
 */
static void set_error(const char *msg) {
    last_error = msg ? msg : "error";
}

/**
 * @brief 获取最近一次网络操作的错误描述字符串
 * @return 错误描述字符串
 */
const char *net_last_error(void) {
    return last_error;
}

/**
 * @brief 通过当前主网卡发送一帧
 *
 * 统一入口而不是直接调 primary.send()：未探测到可用网卡时（或驱动初始化
 * 失败后）send 为 NULL，直接调用会跳到地址 0 触发内核异常，而调用方
 * （DHCP/ARP/TCP）拿到的应该只是一个 -1。
 *
 * @return 0 成功，-1 无可用网卡或驱动发送失败
 */
static int net_hw_send(const void *frame, uint16_t len) {
    static spinlock_t tx_lock;
    spinlock_acquire(&tx_lock);
    if (!primary.send) {
        set_error("no network device");
        spinlock_release(&tx_lock);
        return -1;
    }
    int result = primary.send(frame, len);
    spinlock_release(&tx_lock);
    return result;
}

/**
 * @brief 把 32 位累加器折叠回 16 位反码和（RFC 1071 的最终进位回卷）。
 */
static uint32_t checksum_fold(uint32_t sum) {
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    return sum;
}

/**
 * @brief 按 8 字节字累加一段字节到反码和累加器（RFC 1071）。
 *
 * 为什么整字累加是合法的：一个 8 字节字里装着 4 个 16 位大端字，而反码求和
 * 的模数是 65535，有 2^16 ≡ 1 (mod 65535)。因此把 4 个 lane 分别加进累加器、
 * 最后统一折叠，结果与"逐 16 位相加再折叠"逐位相同（加法可交换）。
 *
 * 为什么用 `(uint16_t)v` 分四次加而不是把 bswap 后的字整体加进 64 位：
 * 整体相加会在长载荷上溢出 64 位，而 2^64 也只是 ≡ 1 (mod 65535)，溢出一次
 * 就等价于给结果多加 1。这里每次最多加 4 个 ≤0xFFFF 的数，并在累加器过半时
 * 立即折叠，任何长度都不会溢出 uint32。
 *
 * x86_64 允许非对齐访问；用 memcpy 取字以避免严格别名/对齐的未定义行为。
 *
 * @param sum 现有累加器（可为 0，也可带伪首部）
 * @param data 数据指针
 * @param len  字节数
 * @return 未折叠的 32 位累加器
 */
static uint32_t checksum_add(uint32_t sum, const void *data, uint32_t len) {
    const uint8_t *p = (const uint8_t *)data;
    while (len >= 8) {
        uint64_t word;
        memcpy(&word, p, 8);
        word = __builtin_bswap64(word);   /* 低 16 位即网络序的第一个字 */
        sum += (uint16_t)word; word >>= 16;
        sum += (uint16_t)word; word >>= 16;
        sum += (uint16_t)word; word >>= 16;
        sum += (uint16_t)word;
        p += 8;
        len -= 8;
        if (sum >= 0x80000000u) sum = checksum_fold(sum);
    }
    while (len > 1) {
        sum += ((uint16_t)p[0] << 8) | p[1];
        p += 2;
        len -= 2;
    }
    if (len) sum += (uint16_t)p[0] << 8;
    return sum;
}

/**
 * @brief 计算数据的标准互联网校验和（RFC 1071）
 * @param data 数据指针
 * @param len 数据长度
 * @return 16 位校验和（网络字节序）
 */
static uint16_t checksum(const void *data, uint32_t len) {
    uint32_t sum = checksum_fold(checksum_add(0, data, len));
    return htons((uint16_t)~sum);
}

/**
 * @brief 计算 UDP 伪首部校验和
 * @param ip IPv4 首部指针
 * @param udp UDP 首部指针
 * @param payload 载荷数据指针
 * @param plen 载荷长度
 * @return 16 位校验和（网络字节序）
 */
static uint16_t udp_checksum(ipv4_hdr_t *ip, udp_hdr_t *udp, const uint8_t *payload, uint16_t plen) {
    uint32_t sum = 0;
    uint16_t udp_len = (uint16_t)(sizeof(udp_hdr_t) + plen);
    const uint8_t *src = (const uint8_t *)&ip->src;
    const uint8_t *dst = (const uint8_t *)&ip->dst;
    sum += ((uint16_t)src[0] << 8) | src[1]; sum += ((uint16_t)src[2] << 8) | src[3];
    sum += ((uint16_t)dst[0] << 8) | dst[1]; sum += ((uint16_t)dst[2] << 8) | dst[3];
    sum += IP_PROTO_UDP; sum += udp_len;
    sum = checksum_add(sum, udp, (uint32_t)sizeof(udp_hdr_t));
    sum = checksum_add(sum, payload, plen);
    sum = checksum_fold(sum);
    return htons((uint16_t)~sum);
}

/**
 * @brief 计算 TCP 伪首部校验和
 * @param ip IPv4 首部指针
 * @param tcp TCP 首部指针
 * @param payload 载荷数据指针
 * @param plen 载荷长度
 * @return 16 位校验和（网络字节序）
 */
static uint16_t tcp_checksum(ipv4_hdr_t *ip, tcp_hdr_t *tcp, const uint8_t *payload, uint16_t plen) {
    uint32_t sum = 0;
    uint16_t tcp_len = (uint16_t)(20 + plen);
    const uint8_t *src = (const uint8_t *)&ip->src;
    const uint8_t *dst = (const uint8_t *)&ip->dst;
    sum += ((uint16_t)src[0] << 8) | src[1]; sum += ((uint16_t)src[2] << 8) | src[3];
    sum += ((uint16_t)dst[0] << 8) | dst[1]; sum += ((uint16_t)dst[2] << 8) | dst[3];
    sum += IP_PROTO_TCP; sum += tcp_len;
    sum = checksum_add(sum, tcp, 20);
    sum = checksum_add(sum, payload, plen);
    sum = checksum_fold(sum);
    return htons((uint16_t)~sum);
}

/**
 * @brief 通过 E1000 发送一个以太网帧
 * @param frame 帧数据指针
 * @param len 帧长度
 * @return 0 成功，-1 失败
 */
static int e1000_send(const void *frame, uint16_t len) {
    if (!primary.link_ready || !mmio || len > PKT_SIZE) {
        set_error("e1000 not ready");
        primary.tx_errors++;
        return -1;
    }
    uint16_t idx = tx_tail;
    uint32_t wait = 0;
    while (!(tx_desc[idx].status & 1) && wait++ < 1000000) {}
    if (!(tx_desc[idx].status & 1)) {
        set_error("tx ring full");
        primary.tx_errors++;
        return -1;
    }
    memcpy(tx_buf[idx], frame, len);
    tx_desc[idx].length = len;
    tx_desc[idx].cmd = 0x0B;
    tx_desc[idx].status = 0;
    tx_tail = (uint16_t)((idx + 1) % TX_COUNT);
    reg_write(E1000_TDT, tx_tail);
    primary.tx_packets++;
    primary.tx_bytes += len;
    return 0;
}

/** @brief 数据包回调函数类型，用于 net_poll 中处理接收到的数据包 */
typedef int (*packet_cb_t)(const uint8_t *pkt, uint16_t len, void *arg);

/**
 * @brief 轮询接收数据包，对每个收到的包调用回调函数
 * @param cb 数据包回调函数
 * @param arg 传递给回调的用户参数
 * @param spins 最大轮询次数
 * @return 0 正常，-1 网卡未就绪，回调返回非零值时透传
 */
/* E1000 poll helper — called via dispatch */
static int e1000_poll(packet_cb_t cb, void *arg, uint32_t spins) {
    if (!primary.link_ready || !mmio) return -1;
    for (uint32_t s = 0; s < spins; s++) {
        /* 用内存镜像的 rx_tail 取代每次自旋一次不可缓存的 MMIO 读：见 rx_tail
         * 声明处的说明。剩余的工作只是查描述符的 DD 位（普通内存读）。 */
        uint32_t idx = (uint32_t)(rx_tail + 1) % RX_COUNT;
        e1000_rx_desc_t *d = &rx_desc[idx];
        if (!(d->status & 1)) continue;
        uint16_t len = d->length;
        int ret = 0;
        if (len >= sizeof(eth_hdr_t) && len <= PKT_SIZE && cb) {
            primary.rx_packets++;
            primary.rx_bytes += len;
            if (net_pkt_is_udp(rx_buf[idx], len)) {
                /* UDP 入全局队列，不喂给当前（很可能不是 UDP 消费者）的回调 */
                net_udp_queue(rx_buf[idx], len);
                ret = 1;
            } else {
                ret = cb(rx_buf[idx], len, arg);
            }
        } else {
            primary.rx_dropped++;
        }
        d->status = 0;
        rx_tail = (uint16_t)idx;
        reg_write(E1000_RDT, idx);
        if (ret) return ret;
    }
    return 0;
}

static int pcnet_poll(packet_cb_t cb, void *arg, uint32_t spins);
static int rtl8139_poll(packet_cb_t cb, void *arg, uint32_t spins);
static int virtio_poll(packet_cb_t cb, void *arg, uint32_t spins);
/* NIC rings and the shared TCP connection table are single-consumer state.
 * Chromium has several network threads under SMP, so polling must be
 * serialized even when each socket has its own connection slot. */
static spinlock_t net_poll_lock;
static spinlock_t net_init_lock;

/** @brief VirtIO-net send wrapper: keeps primary.* statistics in net.c. */
static int virtio_send(const void *frame, uint16_t len) {
    int r = virtio_net_send(frame, len);
    if (r == 0) {
        primary.tx_packets++;
        primary.tx_bytes += len;
    } else {
        primary.tx_errors++;
        set_error("virtio tx busy");
    }
    return r;
}

/** @brief VirtIO-net poll wrapper: forwards rx statistics to primary. */
static int virtio_poll(packet_cb_t cb, void *arg, uint32_t spins) {
    return virtio_net_poll(cb, arg, spins,
                           &primary.rx_packets, &primary.rx_bytes,
                           &primary.rx_dropped);
}

static int net_poll(packet_cb_t cb, void *arg, uint32_t spins) {
    spinlock_acquire(&net_poll_lock);
    int result;
    switch (primary.driver) {
    case NET_DRIVER_E1000:  result = e1000_poll(cb, arg, spins); break;
    case NET_DRIVER_RTL8139: result = rtl8139_poll(cb, arg, spins); break;
    case NET_DRIVER_PCNET:  result = pcnet_poll(cb, arg, spins); break;
    case NET_DRIVER_VIRTIO_NET: result = virtio_poll(cb, arg, spins); break;
    case NET_DRIVER_R8169:  result = r8169_poll(cb, arg, spins); break;
    default: result = -1; break;
    }
    spinlock_release(&net_poll_lock);
    return result;
}

int net_poll_frames(net_frame_callback_t callback, void *context,
                    uint32_t spins) {
    net_init();
    return net_poll(callback, context, spins);
}

/** 按 PIT 当前实际频率把毫秒转换为不会提前结束的 tick 截止点。 */
static uint64_t net_deadline_after_ms(uint32_t timeout_ms) {
    return pit_deadline_after_ms(timeout_ms);
}

static int net_before_deadline(uint64_t deadline) {
    return !pit_deadline_reached(deadline);
}

/**
 * @brief 构造以太网帧头
 * @param buf 输出缓冲区（至少 14 字节）
 * @param dst 目标 MAC 地址
 * @param type 以太网类型（如 ETH_TYPE_IP）
 */
static void make_eth(uint8_t *buf, const uint8_t dst[6], uint16_t type) {
    eth_hdr_t *eth = (eth_hdr_t *)buf;
    memcpy(eth->dst, dst, 6);
    memcpy(eth->src, primary.mac, 6);
    eth->type = htons(type);
}

/**
 * @brief 构造并发送一个 IPv4 数据包
 * @param dst_mac 下一跳 MAC 地址
 * @param dst_ip 目标 IP 地址
 * @param proto 上层协议号
 * @param payload 载荷数据
 * @param plen 载荷长度
 * @return 0 成功，-1 失败
 */
static int send_ip(const uint8_t dst_mac[6], uint32_t dst_ip, uint8_t proto,
                   const void *payload, uint16_t plen) {
    uint8_t frame[1514];
    make_eth(frame, dst_mac, ETH_TYPE_IP);
    ipv4_hdr_t *ip = (ipv4_hdr_t *)(frame + sizeof(eth_hdr_t));
    ip->ver_ihl = 0x45;
    ip->tos = 0;
    ip->len = htons((uint16_t)(sizeof(ipv4_hdr_t) + plen));
    ip->id = htons((uint16_t)__atomic_fetch_add(&ip_id, 1, __ATOMIC_RELAXED));
    ip->frag = htons(0x4000);
    ip->ttl = 64;
    ip->proto = proto;
    ip->src = primary.ip;
    ip->dst = dst_ip;
    ip->csum = 0;
    ip->csum = checksum(ip, sizeof(ipv4_hdr_t));
    memcpy(frame + sizeof(eth_hdr_t) + sizeof(ipv4_hdr_t), payload, plen);
    return net_hw_send(frame, (uint16_t)(sizeof(eth_hdr_t) + sizeof(ipv4_hdr_t) + plen));
}

/**
 * @brief 构造并发送一个 UDP 数据包（可自定义源 IP，用于 DHCP 阶段本机尚无 IP 的场景）
 * @param dst_mac 下一跳 MAC 地址
 * @param src_ip 源 IP 地址
 * @param dst_ip 目标 IP 地址
 * @param sport 源端口号
 * @param dport 目标端口号
 * @param payload 载荷数据
 * @param plen 载荷长度
 * @return 0 成功，-1 失败
 */
static int send_udp_raw(const uint8_t dst_mac[6], uint32_t src_ip, uint32_t dst_ip,
                        uint16_t sport, uint16_t dport, const void *payload, uint16_t plen) {
    uint8_t frame[1514];
    make_eth(frame, dst_mac, ETH_TYPE_IP);
    ipv4_hdr_t *ip = (ipv4_hdr_t *)(frame + sizeof(eth_hdr_t));
    udp_hdr_t *udp = (udp_hdr_t *)(frame + sizeof(eth_hdr_t) + sizeof(ipv4_hdr_t));
    uint8_t *data = frame + sizeof(eth_hdr_t) + sizeof(ipv4_hdr_t) + sizeof(udp_hdr_t);
    memcpy(data, payload, plen);
    ip->ver_ihl = 0x45; ip->tos = 0;
    ip->len = htons((uint16_t)(sizeof(ipv4_hdr_t) + sizeof(udp_hdr_t) + plen));
    ip->id = htons((uint16_t)__atomic_fetch_add(&ip_id, 1, __ATOMIC_RELAXED));
    ip->frag = htons(0x4000); ip->ttl = 64;
    ip->proto = IP_PROTO_UDP; ip->src = src_ip; ip->dst = dst_ip; ip->csum = 0;
    ip->csum = checksum(ip, sizeof(ipv4_hdr_t));
    udp->src = htons(sport); udp->dst = htons(dport);
    udp->len = htons((uint16_t)(sizeof(udp_hdr_t) + plen)); udp->csum = 0;
    udp->csum = udp_checksum(ip, udp, data, plen);
    return net_hw_send(frame, (uint16_t)(sizeof(eth_hdr_t) + sizeof(ipv4_hdr_t) + sizeof(udp_hdr_t) + plen));
}

/**
 * @brief 构造并发送一个 ARP 数据包
 * @param op ARP 操作码（1=请求, 2=应答）
 * @param target_ip 目标 IP 地址
 * @param target_mac 目标 MAC 地址（请求时可为 NULL）
 * @return 0 成功，-1 失败
 */
static int send_arp(uint16_t op, uint32_t target_ip, const uint8_t target_mac[6]) {
    uint8_t frame[sizeof(eth_hdr_t) + sizeof(arp_pkt_t)];
    uint8_t bcast[6] = {0xff,0xff,0xff,0xff,0xff,0xff};
    uint8_t zero[6] = {0,0,0,0,0,0};
    make_eth(frame, op == 1 ? bcast : target_mac, ETH_TYPE_ARP);
    arp_pkt_t *arp = (arp_pkt_t *)(frame + sizeof(eth_hdr_t));
    arp->htype = htons(1); arp->ptype = htons(ETH_TYPE_IP);
    arp->hlen = 6; arp->plen = 4; arp->op = htons(op);
    memcpy(arp->sha, primary.mac, 6); arp->spa = primary.ip;
    memcpy(arp->tha, op == 1 ? zero : target_mac, 6); arp->tpa = target_ip;
    return net_hw_send(frame, sizeof(frame));
}

/**
 * @brief 根据目标 IP 计算下一跳地址（直连或网关）
 * @param dst_ip 目标 IP 地址
 * @param next_hop 输出下一跳 IP 地址
 * @return 0 成功，-1 失败（接口未配置或无网关）
 */
static int net_route_next_hop(uint32_t dst_ip, uint32_t *next_hop) {
    if (!next_hop || !primary.dhcp_ok) {
        set_error("interface not configured");
        return -1;
    }
    if (((dst_ip ^ primary.ip) & primary.netmask) == 0) {
        *next_hop = dst_ip;
        return 0;
    }
    if (!primary.gateway) {
        set_error("gateway missing");
        return -1;
    }
    *next_hop = primary.gateway;
    return 0;
}

/**
 * @brief 在邻居缓存中查找指定 IP 对应的 MAC 地址
 * @param ip 目标 IP 地址
 * @param mac 输出 MAC 地址
 * @return 0 找到，-1 未找到
 */
static int neigh_lookup(uint32_t ip, uint8_t mac[6]) {
    for (int i = 0; i < NEIGH_CACHE_SIZE; i++) {
        if (neigh_cache[i].valid && neigh_cache[i].ip == ip) {
            memcpy(mac, neigh_cache[i].mac, 6);
            neigh_cache[i].age = ++neigh_clock;
            return 0;
        }
    }
    return -1;
}

/**
 * @brief 更新邻居缓存条目（若已存在则更新，否则替换最旧条目）
 * @param ip IP 地址
 * @param mac MAC 地址
 */
static void neigh_update(uint32_t ip, const uint8_t mac[6]) {
    int slot = -1;
    uint32_t oldest = 0xffffffffU;
    for (int i = 0; i < NEIGH_CACHE_SIZE; i++) {
        if (neigh_cache[i].valid && neigh_cache[i].ip == ip) {
            slot = i;
            break;
        }
        if (!neigh_cache[i].valid) {
            slot = i;
            break;
        }
        if (neigh_cache[i].age < oldest) {
            oldest = neigh_cache[i].age;
            slot = i;
        }
    }
    if (slot < 0) return;
    neigh_cache[slot].valid = 1;
    neigh_cache[slot].ip = ip;
    memcpy(neigh_cache[slot].mac, mac, 6);
    neigh_cache[slot].age = ++neigh_clock;
}

/** @brief ARP 解析等待上下文 */
typedef struct { uint32_t ip; uint8_t mac[6]; int found; } arp_wait_t;

/**
 * @brief ARP 数据包接收回调，用于等待指定 IP 的 ARP 应答
 * @param pkt 接收到的原始数据包
 * @param len 数据包长度
 * @param arg 指向 arp_wait_t 的指针
 * @return 1 找到目标 ARP 应答，0 继续轮询
 */
static int arp_cb(const uint8_t *pkt, uint16_t len, void *arg) {
    arp_wait_t *w = arg;
    if (len < sizeof(eth_hdr_t) + sizeof(arp_pkt_t)) return 0;
    const eth_hdr_t *eth = (const eth_hdr_t *)pkt;
    if (ntohs(eth->type) != ETH_TYPE_ARP) return 0;
    const arp_pkt_t *arp = (const arp_pkt_t *)(pkt + sizeof(eth_hdr_t));
    if (ntohs(arp->op) == 2) neigh_update(arp->spa, arp->sha);
    if (ntohs(arp->op) == 2 && arp->spa == w->ip) {
        memcpy(w->mac, arp->sha, 6);
        w->found = 1;
        return 1;
    }
    return 0;
}

/**
 * @brief 解析目标 IP 的 MAC 地址（先查缓存，未命中则发送 ARP 请求并等待应答）
 * @param ip 目标 IP 地址
 * @param mac 输出 MAC 地址
 * @return 0 成功，-1 超时
 */
static int arp_resolve(uint32_t ip, uint8_t mac[6]) {
    if (neigh_lookup(ip, mac) == 0) return 0;
    arp_wait_t w;
    w.ip = ip; w.found = 0;
    for (int attempt = 0; attempt < 3 && !w.found; attempt++) {
        if (send_arp(1, ip, 0) < 0) break;
        uint64_t deadline = net_deadline_after_ms(500);
        while (!w.found && net_before_deadline(deadline)) {
            net_poll(arp_cb, &w, 4096);
            task_yield();
        }
    }
    if (!w.found) {
        set_error("arp timeout");
        return -1;
    }
    memcpy(mac, w.mac, 6);
    neigh_update(ip, mac);
    return 0;
}

/**
 * @brief 经 MDIC 读一个 PHY 寄存器（IEEE 802.3 MII 管理接口）
 *
 * 为什么需要它：`STATUS.LU` 只在 8254x/8257x 上可靠。ICH8 家族（82566/82567、
 * I217/I218/I219）的链路状态在 **PHY** 里，必须经 MDIC 读 BMSR 的
 * `BMSR_LSTATUS` 位判定（Linux e1000e 的 `e1e_rphy()` → `e1000_read_phy_reg_mdic()`
 * 走的就是这条路）。只等 STATUS.LU 会让这些真机网卡"初始化成功但 link down"，
 * DHCP 直接失败——这正是笔记本板载网卡不可用的原因之一。
 *
 * @param reg  PHY 寄存器号（BMSR = 0x01）
 * @param phy  PHY 地址（0 是常规单 PHY 的地址）
 * @param out  输出 16 位寄存器值
 * @return 0 成功，-1 超时或 PHY 报错
 */
static int e1000_read_phy_mdic(uint8_t reg, uint8_t phy, uint16_t *out) {
    uint32_t cmd = ((uint32_t)(reg & 0x1FU) << E1000_MDIC_REG_SHIFT) |
                   ((uint32_t)(phy & 0x1FU) << E1000_MDIC_PHY_SHIFT) |
                   E1000_MDIC_OP_READ;
    reg_write(E1000_MDIC, cmd);

    hw_deadline_t deadline = hw_deadline_start();
    uint32_t v;
    for (;;) {
        v = reg_read(E1000_MDIC);
        if (v & E1000_MDIC_READY) break;
        if (v & E1000_MDIC_ERROR) return -1;
        if (hw_deadline_expired_ms(&deadline, E1000_MDIC_TIMEOUT_MS,
                                   E1000_MDIC_STALL_SPINS)) return -1;
        cpu_relax();
    }
    if (v & E1000_MDIC_ERROR) return -1;
    if (out) *out = (uint16_t)(v & E1000_MDIC_DATA_MASK);
    return 0;
}

/**
 * @brief 经 MDIC 判定链路是否已建立（读 BMSR 两次取"仍在线"语义）
 *
 * BMSR 的 LSTATUS 是 latch-low：链路曾经断开时该位会保持 0 直到被读走。
 * 因此按 Linux `mii_check_link()` 的做法连续读两次，以第二次为准。
 *
 * @return 1 链路已建立，0 未建立或 PHY 不可访问
 */
static int e1000_phy_link_up(void) {
    uint16_t bmsr = 0;
    if (e1000_read_phy_mdic(E1000_MII_BMSR, 0, &bmsr) < 0) return 0;
    if (e1000_read_phy_mdic(E1000_MII_BMSR, 0, &bmsr) < 0) return 0;
    return (bmsr & E1000_BMSR_LSTATUS) ? 1 : 0;
}

/**
 * @brief 通过 EERD 读取 EEPROM/NVM 中的一个 16 位字（8254x/8257x 半自动读）
 *
 * EERD 是"半自动"读：写入字地址并置 START，硬件读完后置 DONE，数据在
 * bit16-31。轮询必须有截止时间——集成网卡（尤其 ICH 系列）可能根本没有
 * 外挂 EEPROM，DONE 永远不来，无截止时间就会在启动路径上挂死。
 *
 * @param addr EEPROM 字地址
 * @param out  输出 16 位字；可为 NULL（只做可用性探测）
 * @return 0 成功，-1 超时（NVM 不存在或未就绪）
 */
static int e1000_read_eeprom(uint8_t addr, uint16_t *out) {
    reg_write(E1000_EERD, ((uint32_t)addr << 8) | E1000_EERD_START);
    uint64_t deadline = net_deadline_after_ms(10U);
    uint32_t v;
    while (!((v = reg_read(E1000_EERD)) & E1000_EERD_DONE)) {
        if (!net_before_deadline(deadline)) return -1;
        __asm__ volatile("pause");
    }
    if (out) *out = (uint16_t)(v >> 16);
    return 0;
}

/**
 * @brief 复位 E1000 MAC 并等待自清，随后重新置链路建立位
 *
 * 真机上固件可能把 MAC 留在半配置状态（例如 PXE 或 BIOS 只做了部分初始化），
 * 不先做一次 MAC 复位就配描述符环，收发会静默失效。RST 是自清位，必须轮询
 * 到硬件清零才能继续；超时则视为复位失败，交由调用方回退到下一台网卡。
 *
 * @return 0 成功，-1 超时
 */
static int e1000_reset_mac(void) {
    reg_write(E1000_CTRL, reg_read(E1000_CTRL) | E1000_CTRL_RST);
    uint64_t deadline = net_deadline_after_ms(E1000_RESET_TIMEOUT_MS);
    while (reg_read(E1000_CTRL) & E1000_CTRL_RST) {
        if (!net_before_deadline(deadline)) return -1;
        __asm__ volatile("pause");
    }
    /* 复位会清掉 SLU，必须重新置位，否则 PHY 侧不会进入链路建立流程。 */
    reg_write(E1000_CTRL, reg_read(E1000_CTRL) | E1000_CTRL_SLU);
    return 0;
}

/**
 * @brief 从 EEPROM/NVM 读出 6 字节 MAC 地址
 * @param mac 输出 6 字节 MAC
 * @return 0 成功，-1 NVM 不可用
 *
 * 8254x/8257x 上电时会把 EEPROM 的前三个字自动搬进 RAL0/RAH0，但 MAC 复位
 * 之后（以及部分集成网卡上）这份自动装载可能缺失，此时必须自己按 16 位字
 * 读回来，否则拿到全 0/全 F 的 MAC，DHCP 直接失败。
 */
static int e1000_read_mac_from_nvm(uint8_t mac[6]) {
    for (uint8_t i = 0; i < 3; i++) {
        uint16_t w;
        if (e1000_read_eeprom((uint8_t)(i * 2), &w) < 0) return -1;
        mac[i * 2]     = (uint8_t)(w & 0xFF);
        mac[i * 2 + 1] = (uint8_t)(w >> 8);
    }
    return 0;
}

/**
 * @brief 判断 MAC 地址是否可用（既非全 0 也非全 F）
 */
static int e1000_mac_is_valid(const uint8_t mac[6]) {
    int all_zero = 1, all_ones = 1;
    for (int i = 0; i < 6; i++) {
        if (mac[i] != 0x00) all_zero = 0;
        if (mac[i] != 0xFF) all_ones = 0;
    }
    return !all_zero && !all_ones;
}

/**
 * @brief 等待链路建立（STATUS.LU），轮询而非死等
 *
 * 真机上千兆自协商可能耗时数秒，QEMU/VBox 里 LU 也可能在复位后延迟置位，
 * 所以这里给一个较宽的截止时间：超时不当作初始化失败（网卡寄存器已配好，
 * 只是当前没有载波），把 link_ready 如实置为 false，让 `drivers` 诊断能
 * 区分"没驱动"和"插着网线但没协商上"。
 *
 * @return 1 链路已建立，0 超时
 */
static int e1000_wait_link_up(void) {
    hw_deadline_t deadline = hw_deadline_start();
    for (;;) {
        /* STATUS.LU 在 8254x/8257x 上可靠；ICH8 家族（I217/I218/I219）要看
         * PHY 的 BMSR_LSTATUS。两者取"或"：任一路径报告链路就绪即可，
         * 这样两代芯片用同一段代码就能正确判定。 */
        if (reg_read(E1000_STATUS) & E1000_STATUS_LU) return 1;
        if (e1000_phy_link_up()) return 1;
        if (hw_deadline_expired_ms(&deadline, E1000_LINK_TIMEOUT_MS,
                                   E1000_LINK_STALL_SPINS)) return 0;
        cpu_relax();
    }
}

/**
 * @brief 初始化 E1000 网卡硬件：映射 MMIO、复位 MAC、读取 MAC 地址、
 *        配置收发描述符环和控制寄存器并等待链路建立
 * @param pdev PCI 设备信息指针
 * @return 0 成功；-1 失败（BAR 不可用或 MAC 复位超时）
 */
static int e1000_init_hw(const pci_device_t *pdev) {
    if (primary.bar0_io || primary.bar0_base == 0) {
        set_error("e1000 requires MMIO BAR0");
        return -1;
    }
    uint64_t base = (uint64_t)(primary.bar0_base & ~0xFFFU);
    for (uint64_t off = 0; off < 0x20000; off += PAGE_SIZE)
        (void)vmm_map_page(base + off, base + off, VMM_W | VMM_CD);
    mmio = (volatile uint8_t *)(uintptr_t)primary.bar0_base;
    pci_enable_bus_master_mmio(pdev);

    /* 关中断：本驱动是纯轮询模型，硬件中断打开只会打断启动路径。 */
    reg_write(E1000_IMC, 0xFFFFFFFF);

    if (e1000_reset_mac() < 0) {
        set_error("e1000 MAC reset timeout");
        mmio = 0;
        return -1;
    }

    uint32_t lo = reg_read(E1000_RAL0);
    uint32_t hi = reg_read(E1000_RAH0);
    primary.mac[0] = (uint8_t)(lo & 0xFF);
    primary.mac[1] = (uint8_t)((lo >> 8) & 0xFF);
    primary.mac[2] = (uint8_t)((lo >> 16) & 0xFF);
    primary.mac[3] = (uint8_t)((lo >> 24) & 0xFF);
    primary.mac[4] = (uint8_t)(hi & 0xFF);
    primary.mac[5] = (uint8_t)((hi >> 8) & 0xFF);
    if (!e1000_mac_is_valid(primary.mac)) {
        /* 自动装载不可用：退回按字读 NVM，再不行才判定 MAC 无效。 */
        if (e1000_read_mac_from_nvm(primary.mac) < 0 ||
            !e1000_mac_is_valid(primary.mac)) {
            set_error("e1000 invalid MAC");
            return -1;
        }
        reg_write(E1000_RAL0, (uint32_t)primary.mac[0] |
                              ((uint32_t)primary.mac[1] << 8) |
                              ((uint32_t)primary.mac[2] << 16) |
                              ((uint32_t)primary.mac[3] << 24));
        /* bit31 = AV（Address Valid）：**必须置位**，否则地址过滤不生效，
         * 发往本机 MAC 的单播帧会被硬件丢弃 —— 表现是 tx 正常但 rx 恒为 0，
         * ARP 应答收不到，于是 ping/网关/一切 TCP 全部失败。 */
        reg_write(E1000_RAH0, ((uint32_t)primary.mac[4] |
                               ((uint32_t)primary.mac[5] << 8)) |
                              (1U << 31));
    }
    primary.mac_valid = true;

    for (int i = 0; i < RX_COUNT; i++) {
        rx_desc[i].addr = (uint64_t)(uintptr_t)rx_buf[i];
        rx_desc[i].status = 0;
    }
    for (int i = 0; i < TX_COUNT; i++) {
        tx_desc[i].addr = (uint64_t)(uintptr_t)tx_buf[i];
        tx_desc[i].status = 1;
    }
    reg_write(E1000_RDBAL, (uint32_t)(uintptr_t)rx_desc);
    reg_write(E1000_RDBAH, (uint32_t)((uint64_t)(uintptr_t)rx_desc >> 32));
    reg_write(E1000_RDLEN, sizeof(rx_desc));
    reg_write(E1000_RDH, 0);
    reg_write(E1000_RDT, RX_COUNT - 1);
    rx_tail = RX_COUNT - 1;   /* RDT 的内存镜像，必须与上面写入的值一致 */
    reg_write(E1000_RCTL, (1U << 1) | (1U << 2) | (1U << 15) | (1U << 26));
    reg_write(E1000_TDBAL, (uint32_t)(uintptr_t)tx_desc);
    reg_write(E1000_TDBAH, (uint32_t)((uint64_t)(uintptr_t)tx_desc >> 32));
    reg_write(E1000_TDLEN, sizeof(tx_desc));
    reg_write(E1000_TDH, 0);
    reg_write(E1000_TDT, 0);
    tx_tail = 0;
    reg_write(E1000_TCTL, (1U << 1) | (1U << 3) | (0x10U << 4) | (0x40U << 12));
    reg_write(E1000_TIPG, 10 | (8 << 10) | (6 << 20));

    /* 如实反映链路状态：超时不等于初始化失败，网卡寄存器此时已可用，
     * 只是当前没有载波（真机上未插网线、或自协商尚未完成）。 */
    primary.link_ready = e1000_wait_link_up() != 0;
    last_error = "ok";
    return 0;
}

/* ================================================================
 * Realtek RTL8139 driver — Linux 8139too-compatible polling path
 * ================================================================ */

#define RTL8139_RX_RING_SIZE 8192U
#define RTL8139_RX_ALLOC_SIZE (RTL8139_RX_RING_SIZE + 16U + PKT_SIZE)
#define RTL8139_TX_SLOTS 4U

#define RTL_MAC0       0x00
#define RTL_TX_STATUS0 0x10
#define RTL_TX_ADDR0   0x20
#define RTL_RX_BUF     0x30
#define RTL_CHIP_CMD   0x37
#define RTL_RX_BUF_PTR 0x38
#define RTL_INTR_MASK  0x3C
#define RTL_INTR_STAT  0x3E
#define RTL_TX_CONFIG  0x40
#define RTL_RX_CONFIG  0x44
#define RTL_CONFIG1    0x52
#define RTL_MEDIA_STAT 0x58

#define RTL_CMD_RESET  0x10
#define RTL_CMD_RX_EN  0x08
#define RTL_CMD_TX_EN  0x04
#define RTL_RX_EMPTY   0x01

#define RTL_RX_OK      0x0001
#define RTL_RX_BAD_ALIGN 0x0002
#define RTL_RX_CRC_ERR 0x0004
#define RTL_RX_TOO_LONG 0x0008
#define RTL_RX_RUNT    0x0010
#define RTL_RX_BAD_SYMBOL 0x0020
#define RTL_RX_ERROR_MASK (RTL_RX_BAD_ALIGN | RTL_RX_CRC_ERR | \
                           RTL_RX_TOO_LONG | RTL_RX_RUNT | RTL_RX_BAD_SYMBOL)

#define RTL_TX_HOST_OWNS 0x00002000U
#define RTL_TX_OK        0x00008000U
#define RTL_TX_OUT_OF_WINDOW 0x20000000U
#define RTL_TX_ABORTED   0x40000000U
#define RTL_TX_CARRIER_LOST 0x80000000U
#define RTL_TX_ERROR_MASK (RTL_TX_OUT_OF_WINDOW | RTL_TX_ABORTED | \
                           RTL_TX_CARRIER_LOST)

#define RTL_ISR_RX_OK       0x0001
#define RTL_ISR_RX_ERR      0x0002
#define RTL_ISR_TX_ERR      0x0008
#define RTL_ISR_RX_OVERFLOW 0x0010
#define RTL_ISR_RX_FIFO_OVER 0x0040

static uint16_t rtl8139_iobase;
static uint32_t rtl8139_rx_offset;
static uint8_t rtl8139_tx_slot;
static uint8_t rtl8139_rx_ring[RTL8139_RX_ALLOC_SIZE]
    __attribute__((aligned(16)));
static uint8_t rtl8139_tx_buf[RTL8139_TX_SLOTS][PKT_SIZE]
    __attribute__((aligned(16)));

static inline uint8_t rtl_in8(uint16_t reg) {
    uint8_t value;
    __asm__ volatile("inb %1, %0" : "=a"(value)
                     : "Nd"((uint16_t)(rtl8139_iobase + reg)));
    return value;
}

static inline uint16_t rtl_in16(uint16_t reg) {
    uint16_t value;
    __asm__ volatile("inw %1, %0" : "=a"(value)
                     : "Nd"((uint16_t)(rtl8139_iobase + reg)));
    return value;
}

static inline uint32_t rtl_in32(uint16_t reg) {
    uint32_t value;
    __asm__ volatile("inl %1, %0" : "=a"(value)
                     : "Nd"((uint16_t)(rtl8139_iobase + reg)));
    return value;
}

static inline void rtl_out8(uint16_t reg, uint8_t value) {
    __asm__ volatile("outb %0, %1" : : "a"(value),
                     "Nd"((uint16_t)(rtl8139_iobase + reg)));
}

static inline void rtl_out16(uint16_t reg, uint16_t value) {
    __asm__ volatile("outw %0, %1" : : "a"(value),
                     "Nd"((uint16_t)(rtl8139_iobase + reg)));
}

static inline void rtl_out32(uint16_t reg, uint32_t value) {
    __asm__ volatile("outl %0, %1" : : "a"(value),
                     "Nd"((uint16_t)(rtl8139_iobase + reg)));
}

/* 8139too uses a read-back after important writes to flush posted I/O. */
static inline void rtl_out8_flush(uint16_t reg, uint8_t value) {
    rtl_out8(reg, value);
    (void)rtl_in8(reg);
}

static int rtl8139_link_up(void) {
    return (rtl_in8(RTL_MEDIA_STAT) & 0x04U) == 0;
}

static int rtl8139_reset(void) {
    rtl_out8_flush(RTL_CHIP_CMD, RTL_CMD_RESET);
    for (uint32_t i = 0; i < 2000000U; i++) {
        if (!(rtl_in8(RTL_CHIP_CMD) & RTL_CMD_RESET)) break;
        if (i + 1U == 2000000U) {
            set_error("rtl8139 reset timeout");
            return -1;
        }
        __asm__ volatile("pause");
    }

    memset(rtl8139_rx_ring, 0, sizeof(rtl8139_rx_ring));
    memset(rtl8139_tx_buf, 0, sizeof(rtl8139_tx_buf));
    rtl8139_rx_offset = 0;
    rtl8139_tx_slot = 0;

    rtl_out32(RTL_RX_BUF, (uint32_t)(uintptr_t)rtl8139_rx_ring);
    for (uint32_t i = 0; i < RTL8139_TX_SLOTS; i++) {
        rtl_out32((uint16_t)(RTL_TX_ADDR0 + i * 4U),
                  (uint32_t)(uintptr_t)rtl8139_tx_buf[i]);
    }

    /* HBOS polls, so keep IRQs masked and acknowledge stale status. */
    rtl_out16(RTL_INTR_MASK, 0);
    rtl_out16(RTL_INTR_STAT, 0xFFFFU);
    rtl_out8_flush(RTL_CHIP_CMD, RTL_CMD_RX_EN | RTL_CMD_TX_EN);

    /*
     * 8 KiB ring, WRAP, 1024-byte DMA burst, no promiscuous mode:
     * accept own unicast, multicast and broadcast frames.
     */
    rtl_out32(RTL_RX_CONFIG, (7U << 13) | (6U << 8) |
                              (1U << 7) | 0x0EU);
    rtl_out32(RTL_TX_CONFIG, (3U << 24) | (6U << 8));
    __sync_synchronize();
    primary.link_ready = rtl8139_link_up();
    return 0;
}

static int rtl8139_init_hw(const pci_device_t *pdev) {
    if (!primary.bar0_io || !primary.bar0_base ||
        primary.bar0_base > 0xFFFFU) {
        set_error("rtl8139 requires I/O BAR0");
        return -1;
    }
    rtl8139_iobase = (uint16_t)primary.bar0_base;

    uint32_t cmd = pci_read32(pdev->bus, pdev->slot, pdev->func, 0x04);
    pci_write32(pdev->bus, pdev->slot, pdev->func, 0x04, cmd | 0x0005U);
    rtl_out8(RTL_CONFIG1, 0);

    if (rtl8139_reset() < 0) return -1;
    for (int i = 0; i < 6; i++) primary.mac[i] = rtl_in8(RTL_MAC0 + i);
    primary.mac_valid = (primary.mac[0] | primary.mac[1] | primary.mac[2] |
                         primary.mac[3] | primary.mac[4] | primary.mac[5]) != 0;
    if (!primary.mac_valid) {
        set_error("rtl8139 invalid MAC");
        primary.link_ready = false;
        return -1;
    }
    last_error = "ok";
    return 0;
}

static int rtl8139_recover(const char *reason) {
    primary.driver_resets++;
    if (rtl8139_reset() < 0) return -1;
    set_error(reason);
    return 0;
}

static int rtl8139_send(const void *frame, uint16_t len) {
    if (!frame || len > PKT_SIZE || len < sizeof(eth_hdr_t)) {
        primary.tx_errors++;
        set_error("rtl8139 invalid frame");
        return -1;
    }
    primary.link_ready = rtl8139_link_up();
    if (!primary.link_ready) {
        primary.tx_errors++;
        set_error("rtl8139 link down");
        return -1;
    }

    uint8_t slot = rtl8139_tx_slot;
    uint16_t status_reg = (uint16_t)(RTL_TX_STATUS0 + slot * 4U);
    uint32_t status = rtl_in32(status_reg);
    uint32_t wait;
    for (wait = 0; !(status & RTL_TX_HOST_OWNS) && wait < 2000000U; wait++) {
        status = rtl_in32(status_reg);
        __asm__ volatile("pause");
    }
    if (!(status & RTL_TX_HOST_OWNS)) {
        primary.tx_errors++;
        primary.tx_timeouts++;
        (void)rtl8139_recover("rtl8139 tx timeout");
        return -1;
    }
    if (status & RTL_TX_ERROR_MASK) {
        primary.tx_errors++;
        (void)rtl8139_recover("rtl8139 tx error");
        return -1;
    }

    uint16_t wire_len = len < 60U ? 60U : len;
    memcpy(rtl8139_tx_buf[slot], frame, len);
    if (wire_len > len) memset(rtl8139_tx_buf[slot] + len, 0, wire_len - len);
    __sync_synchronize();
    rtl_out32(status_reg, wire_len);
    rtl8139_tx_slot = (uint8_t)((slot + 1U) % RTL8139_TX_SLOTS);
    primary.tx_packets++;
    primary.tx_bytes += wire_len;
    last_error = "ok";
    return 0;
}

static int rtl8139_poll(packet_cb_t cb, void *arg, uint32_t spins) {
    primary.link_ready = rtl8139_link_up();
    if (!primary.link_ready) return -1;

    for (uint32_t s = 0; s < spins; s++) {
        uint16_t isr = rtl_in16(RTL_INTR_STAT);
        if (isr) rtl_out16(RTL_INTR_STAT, isr);
        if (isr & (RTL_ISR_RX_ERR | RTL_ISR_RX_OVERFLOW |
                   RTL_ISR_RX_FIFO_OVER)) {
            primary.rx_errors++;
            primary.rx_dropped++;
            (void)rtl8139_recover("rtl8139 rx overflow");
            return 0;
        }
        if (isr & RTL_ISR_TX_ERR) primary.tx_errors++;
        if (rtl_in8(RTL_CHIP_CMD) & RTL_RX_EMPTY) continue;

        uint8_t *packet = rtl8139_rx_ring + rtl8139_rx_offset;
        uint16_t status = *(volatile uint16_t *)packet;
        uint16_t rx_len = *(volatile uint16_t *)(packet + 2);
        if (!(status & RTL_RX_OK) || (status & RTL_RX_ERROR_MASK) ||
            rx_len < sizeof(eth_hdr_t) + 4U || rx_len > PKT_SIZE + 4U) {
            primary.rx_errors++;
            primary.rx_dropped++;
            (void)rtl8139_recover("rtl8139 bad rx frame");
            return 0;
        }

        uint16_t frame_len = (uint16_t)(rx_len - 4U); /* strip Ethernet CRC */
        primary.rx_packets++;
        primary.rx_bytes += frame_len;
        int ret;
        if (cb && net_pkt_is_udp(packet + 4, frame_len)) {
            net_udp_queue(packet + 4, frame_len);
            ret = 1;
        } else {
            ret = cb ? cb(packet + 4, frame_len, arg) : 0;
        }

        rtl8139_rx_offset = (rtl8139_rx_offset + rx_len + 4U + 3U) & ~3U;
        rtl8139_rx_offset %= RTL8139_RX_RING_SIZE;
        rtl_out16(RTL_RX_BUF_PTR,
                  (uint16_t)(rtl8139_rx_offset - 16U));
        if (ret) return ret;
    }
    return 0;
}

/* ================================================================
 * AMD PCnet-PCI II (Am79C970A) driver — I/O port based
 * ================================================================ */

static uint32_t pcnet_iobase;

static inline uint16_t pcnet_inw(uint16_t port) {
    uint16_t v; __asm__ volatile("inw %1, %0" : "=a"(v) : "Nd"(port)); return v;
}
static inline void pcnet_outw(uint16_t port, uint16_t val) {
    __asm__ volatile("outw %0, %1" : : "a"(val), "Nd"(port));
}

static uint16_t pcnet_read_csr(uint16_t reg) {
    pcnet_outw(pcnet_iobase + 0x12, reg);
    return pcnet_inw(pcnet_iobase + 0x10);
}
static void pcnet_write_csr(uint16_t reg, uint16_t val) {
    pcnet_outw(pcnet_iobase + 0x12, reg);
    pcnet_outw(pcnet_iobase + 0x10, val);
}
static uint16_t pcnet_read_bcr(uint16_t reg) {
    pcnet_outw(pcnet_iobase + 0x12, reg);
    return pcnet_inw(pcnet_iobase + 0x16);
}
static void pcnet_write_bcr(uint16_t reg, uint16_t val) {
    pcnet_outw(pcnet_iobase + 0x12, reg);
    pcnet_outw(pcnet_iobase + 0x16, val);
}

/* ── PCnet descriptor ring ───────────────────────────── */

#define PCNET_TX_COUNT 8
#define PCNET_RX_COUNT 16
#define PCNET_BUF_SIZE 2048

#pragma pack(push, 1)
typedef struct {
    volatile uint32_t base;      /* buffer physical address (16-byte aligned) */
    volatile int16_t  length;    /* negative=dev owns, positive=host owns */
    volatile uint16_t status;    /* TX: 0x0200=STP 0x0100=ENP 0x8000=OWN */
    volatile uint32_t msg_len;   /* reserved / message length */
    volatile uint32_t reserved;  /* Padding to 16 bytes */
} pcnet_desc_t;
#pragma pack(pop)

#pragma pack(push, 1)
typedef struct {
    uint16_t mode;       /* 0x0000 */
    uint8_t  rlen;       /* log2(RX descriptors) in bits 7:4 */
    uint8_t  tlen;       /* log2(TX descriptors) in bits 7:4 */
    uint8_t  padr[6];    /* MAC address */
    uint16_t reserved;
    uint8_t  ladrf[8];   /* logical address filter */
    uint32_t rx_ring;    /* RX descriptor ring physical address */
    uint32_t tx_ring;    /* TX descriptor ring physical address */
} pcnet_init_block_t;
#pragma pack(pop)

static pcnet_desc_t *pcnet_tx_desc;
static pcnet_desc_t *pcnet_rx_desc;
static uint8_t *pcnet_tx_buf[PCNET_TX_COUNT];
static uint8_t *pcnet_rx_buf[PCNET_RX_COUNT];
static uint16_t pcnet_tx_tail;

static int pcnet_init_hw(pci_device_t *dev) {
    pcnet_iobase = primary.bar0_base; /* I/O bar, clear flags */

    /* Enable bus mastering (PCI command reg offset 4, bit 2) */
    {
        uint32_t v = pci_read32(dev->bus, dev->slot, dev->func, 0x04);
        pci_write32(dev->bus, dev->slot, dev->func, 0x04, v | 0x0004);
    }

    /* Software Reset by reading RESET register (returns to 16-bit WIO mode) */
    (void)pcnet_inw(pcnet_iobase + 0x14);
    for (volatile int i = 0; i < 10000; i++) __asm__ volatile("" ::: "memory");

    /* Stop chip first to allow writing BCR registers */
    pcnet_write_csr(0, 0x0004);            /* STOP */
    for (volatile int i = 0; i < 10000; i++) __asm__ volatile("" ::: "memory");

    /* Set SWSTYLE to 2 (PCnet-PCI 32-bit style), which also sets SSIZE32 to 1 */
    pcnet_write_bcr(20, 0x0102);

    /* Match pcnet32 defaults: auto-select media, full duplex and auto padding. */
    pcnet_write_bcr(2, pcnet_read_bcr(2) | 0x0002);
    pcnet_write_bcr(9, pcnet_read_bcr(9) | 0x0003);
    pcnet_write_csr(4, 0x0915);

    /* Check if stop bit is set */
    uint16_t csr0 = pcnet_read_csr(0);
    if (!(csr0 & 0x0004)) {                /* STOP must be set */
        set_error("pcnet stop failed");
        return -1;
    }

    /* Read MAC from CSR12-14 */
    for (int i = 0; i < 3; i++) {
        uint16_t v = pcnet_read_csr(12 + (uint16_t)i);
        primary.mac[i * 2]     = (uint8_t)(v & 0xFF);
        primary.mac[i * 2 + 1] = (uint8_t)(v >> 8);
    }
    primary.mac_valid = true;

    /* Allocate descriptor rings (16-byte aligned) */
    size_t tx_ring_sz = PCNET_TX_COUNT * sizeof(pcnet_desc_t);
    size_t rx_ring_sz = PCNET_RX_COUNT * sizeof(pcnet_desc_t);
    pcnet_tx_desc = (pcnet_desc_t *)kmalloc(tx_ring_sz + 16);
    pcnet_rx_desc = (pcnet_desc_t *)kmalloc(rx_ring_sz + 16);
    if (!pcnet_tx_desc || !pcnet_rx_desc) {
        set_error("pcnet ring alloc failed");
        return -1;
    }
    uint64_t tx_phys = ((uint64_t)(uintptr_t)pcnet_tx_desc + 15) & ~15ULL;
    uint64_t rx_phys = ((uint64_t)(uintptr_t)pcnet_rx_desc + 15) & ~15ULL;
    pcnet_tx_desc = (pcnet_desc_t *)(uintptr_t)tx_phys;
    pcnet_rx_desc = (pcnet_desc_t *)(uintptr_t)rx_phys;
    memset(pcnet_tx_desc, 0, tx_ring_sz);
    memset(pcnet_rx_desc, 0, rx_ring_sz);

    /* Allocate packet buffers */
    for (int i = 0; i < PCNET_TX_COUNT; i++) {
        pcnet_tx_buf[i] = (uint8_t *)kmalloc(PCNET_BUF_SIZE);
        if (!pcnet_tx_buf[i]) { set_error("tx buf fail"); return -1; }
    }
    for (int i = 0; i < PCNET_RX_COUNT; i++) {
        pcnet_rx_buf[i] = (uint8_t *)kmalloc(PCNET_BUF_SIZE);
        if (!pcnet_rx_buf[i]) { set_error("rx buf fail"); return -1; }
    }

    /* Set up RX descriptors (give them to the device) */
    for (int i = 0; i < PCNET_RX_COUNT; i++) {
        pcnet_rx_desc[i].base   = (uint32_t)(uintptr_t)pcnet_rx_buf[i];
        pcnet_rx_desc[i].length = (int16_t)(-(int32_t)PCNET_BUF_SIZE);
        pcnet_rx_desc[i].status = 0x8000;  /* OWN */
    }

    /* Build InitBlock (16-byte aligned) */
    pcnet_init_block_t *ib = (pcnet_init_block_t *)kmalloc(sizeof(*ib) + 16);
    if (!ib) { set_error("initblock fail"); return -1; }
    uint64_t ib_phys = ((uint64_t)(uintptr_t)ib + 15) & ~15ULL;
    ib = (pcnet_init_block_t *)(uintptr_t)ib_phys;
    memset(ib, 0, sizeof(*ib));
    ib->mode = 0x0000;
    ib->rlen = 4U << 4; /* 2^4 = 16 descriptors */
    ib->tlen = 3U << 4; /* 2^3 = 8 descriptors */
    memcpy(ib->padr, primary.mac, 6);
    ib->rx_ring = (uint32_t)rx_phys;
    ib->tx_ring = (uint32_t)tx_phys;

    /* Write InitBlock address and issue INIT */
    uint32_t ib_addr = (uint32_t)(uintptr_t)ib;
    pcnet_write_csr(1, (uint16_t)(ib_addr & 0xFFFF));
    pcnet_write_csr(2, (uint16_t)(ib_addr >> 16));
    pcnet_write_csr(0, 0x0001);            /* INIT */
    for (volatile int i = 0; i < 500000; i++) {
        if (pcnet_read_csr(0) & 0x0100) break;  /* IDON */
    }
    if (!(pcnet_read_csr(0) & 0x0100)) {
        set_error("pcnet init timeout");
        return -1;
    }

    /* Start chip (WITHOUT IENA) */
    pcnet_write_csr(0, 0x0002);            /* STRT */
    pcnet_tx_tail = 0;
    primary.link_ready = true;
    return 0;
}

static int pcnet_send(const void *frame, uint16_t len) {
    if (!primary.link_ready || len > PCNET_BUF_SIZE) {
        primary.tx_errors++;
        return -1;
    }
    if (!(pcnet_read_csr(0) & 0x0010)) {
        primary.tx_errors++;
        set_error("pcnet tx engine stopped");
        return -1;
    }
    uint16_t idx = pcnet_tx_tail;
    /* Wait for device to finish with this descriptor */
    if (pcnet_tx_desc[idx].status & 0x8000) {
        primary.tx_errors++;
        return -1;
    }
    memcpy(pcnet_tx_buf[idx], frame, len);
    pcnet_tx_desc[idx].length = (int16_t)(-(int32_t)len);
    pcnet_tx_desc[idx].msg_len = 0;
    pcnet_tx_desc[idx].reserved = 0;
    __sync_synchronize();
    pcnet_tx_desc[idx].status = 0x8300;    /* OWN | STP | ENP */
    __sync_synchronize();
    pcnet_tx_tail = (uint16_t)((idx + 1) % PCNET_TX_COUNT);
    /* Demand transmit (WITHOUT IENA) */
    pcnet_write_csr(0, 0x0008);
    for (uint32_t wait = 0; pcnet_tx_desc[idx].status & 0x8000; wait++) {
        if (wait >= 2000000U) {
            primary.tx_errors++;
            primary.tx_timeouts++;
            set_error("pcnet tx timeout");
            return -1;
        }
        __asm__ volatile("pause");
    }
    if (pcnet_tx_desc[idx].status & 0x4000) {
        primary.tx_errors++;
        set_error("pcnet tx error");
        return -1;
    }
    primary.tx_packets++;
    primary.tx_bytes += len;
    return 0;
}

static int pcnet_poll(packet_cb_t cb, void *arg, uint32_t spins) {
    if (!primary.link_ready) return -1;
    for (uint32_t s = 0; s < spins; s++) {
        for (int i = 0; i < PCNET_RX_COUNT; i++) {
            pcnet_desc_t *d = &pcnet_rx_desc[i];
            if (d->status & 0x8000) continue;  /* device still owns */
            uint16_t status = d->status;
            uint16_t rlen = (uint16_t)(d->msg_len & 0xFFF);
            int ret = 0;
            if (!(status & 0x4000) && (status & 0x0300) == 0x0300 &&
                rlen >= sizeof(eth_hdr_t) + 4U && rlen <= PCNET_BUF_SIZE) {
                rlen = (uint16_t)(rlen - 4U); /* strip Ethernet CRC */
                primary.rx_packets++;
                primary.rx_bytes += rlen;
                if (cb) {
                    if (net_pkt_is_udp(pcnet_rx_buf[i], rlen)) {
                        net_udp_queue(pcnet_rx_buf[i], rlen);
                        ret = 1;
                    } else {
                        ret = cb(pcnet_rx_buf[i], rlen, arg);
                    }
                }
            } else {
                primary.rx_errors++;
                primary.rx_dropped++;
            }
            /* Return descriptor to device */
            d->length = (int16_t)(-(int32_t)PCNET_BUF_SIZE);
            d->status = 0x8000;
            if (ret) return ret;
        }
    }
    return 0;
}

/** @brief 候选网卡数量上限；真机上以太网控制器通常 1~3 个（含 USB/雷电坞），留足余量 */
#define NET_MAX_CANDIDATES 8

/** @brief 探测阶段收集到的以太网控制器候选列表 */
static pci_device_t net_candidates[NET_MAX_CANDIDATES];
/** @brief 候选列表中已收集的设备数量 */
static int net_candidate_count;

/**
 * @brief pci_enumerate_all() 回调：把以太网控制器收进候选列表
 *
 * 这里只按"大类=网络、子类=以太网"过滤，不判断驱动是否可用——能不能用放到
 * net_init() 里逐台试。旧实现用 pci_find_class() 只拿第一台，遇到第一台是
 * 没驱动的型号（例如双口主板上前一个是 2.5G 新片）就整个网络子系统放弃，
 * 后面那台本来能驱动的网卡也一起被丢掉，这正是真机上"网卡时有时无"的来源。
 */
static void net_collect_candidate(const pci_device_t *dev, void *ctx) {
    (void)ctx;
    if (dev->class_code != PCI_CLASS_NETWORK ||
        dev->subclass != PCI_SUBCLASS_ETHERNET) return;
    if (net_candidate_count >= NET_MAX_CANDIDATES) return;
    net_candidates[net_candidate_count++] = *dev;
}

/**
 * @brief 把候选设备的 PCI 位置与 BAR0 信息写入 primary
 *
 * 各驱动实现（e1000/rtl8139/pcnet/virtio）都从 primary.bar0_* 取自己的
 * 寄存器窗口，因此切换候选设备时必须先刷新这些字段。
 */
static void net_select_device(const pci_device_t *dev, net_driver_t driver) {
    primary.driver = driver;
    primary.bus = dev->bus; primary.slot = dev->slot; primary.func = dev->func;
    primary.vendor_id = dev->vendor_id; primary.device_id = dev->device_id;
    primary.bar0_raw = pci_bar(dev->bus, dev->slot, dev->func, 0);
    primary.bar0_io = (primary.bar0_raw & 1U) != 0;
    primary.bar0_base = primary.bar0_io ? (primary.bar0_raw & ~3U)
                                        : (primary.bar0_raw & ~0xFU);
}

/**
 * @brief 尝试用指定驱动初始化一台候选网卡
 *
 * 失败时把 primary 回滚到"未就绪"状态（send 置空、link/MAC 清掉），调用方
 * 可以安全地继续尝试下一台候选设备。
 *
 * @param dev   候选 PCI 设备
 * @param driver 该设备对应的驱动类型（调用方已判定不是 UNKNOWN）
 * @return 0 成功，-1 失败
 */
static int net_try_driver(const pci_device_t *dev, net_driver_t driver) {
    net_select_device(dev, driver);
    primary.send = 0;
    primary.mac_valid = false;
    primary.link_ready = false;
    memset(primary.mac, 0, sizeof(primary.mac));

    int rc = -1;
    switch (driver) {
        case NET_DRIVER_E1000:
            primary.send = e1000_send;
            rc = e1000_init_hw(dev);
            break;
        case NET_DRIVER_RTL8139:
            primary.send = rtl8139_send;
            rc = rtl8139_init_hw(dev);
            break;
        case NET_DRIVER_PCNET:
            primary.send = pcnet_send;
            rc = pcnet_init_hw((pci_device_t *)dev);
            break;
        case NET_DRIVER_VIRTIO_NET:
            primary.send = virtio_send;
            rc = virtio_net_init_hw(dev, primary.mac, &primary.mac_valid,
                                    &primary.link_ready);
            break;
        case NET_DRIVER_R8169:
            primary.send = r8169_send;
            rc = r8169_init_hw(dev, primary.mac, &primary.mac_valid,
                               &primary.link_ready);
            break;
        default:
            rc = -1;
            break;
    }

    if (rc < 0) {
        primary.send = 0;
        primary.mac_valid = false;
        primary.link_ready = false;
    }
    return rc;
}

/**
 * @brief 初始化网络子系统：枚举全部以太网控制器并逐台尝试驱动
 *
 * 按"先已知驱动、后未知型号"的顺序尝试：已知驱动里任何一台初始化成功就
 * 立即选定；全部失败时才把第一台未知型号填进 primary，供 `drivers`/`netinfo`
 * 诊断显示"检测到但没驱动"的厂商/设备 ID。
 */
void net_init(void) {
    spinlock_acquire(&net_init_lock);
    if (initialized) {
        spinlock_release(&net_init_lock);
        return;
    }
    initialized = 1;

    net_candidate_count = 0;
    pci_enumerate_all(net_collect_candidate, 0);
    if (net_candidate_count == 0) {
        set_error("no ethernet controller");
        spinlock_release(&net_init_lock);
        return;
    }

    int first_unknown = -1;
    for (int i = 0; i < net_candidate_count; i++) {
        net_driver_t driver = detect_driver(net_candidates[i].vendor_id,
                                            net_candidates[i].device_id);
        if (driver == NET_DRIVER_UNKNOWN_ETHERNET) {
            if (first_unknown < 0) first_unknown = i;
            continue;
        }
        if (net_try_driver(&net_candidates[i], driver) == 0) {
            primary.present = true;
            last_error = "ok";
            spinlock_release(&net_init_lock);
            return;
        }
    }

    if (first_unknown >= 0) {
        net_select_device(&net_candidates[first_unknown], NET_DRIVER_UNKNOWN_ETHERNET);
        primary.present = true;
        set_error("no driver for this NIC");
        spinlock_release(&net_init_lock);
        return;
    }
    set_error("no usable ethernet controller");
    spinlock_release(&net_init_lock);
}


/**
 * @brief 获取主网卡设备信息指针，若未初始化则自动调用 net_init
 * @return 主网卡设备信息的只读指针
 */
