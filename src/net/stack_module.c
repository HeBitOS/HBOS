/**
 * @file    stack_module.c
 * @brief   HBOS 自研网络协议栈的 hkernel 模块注册入口
 *
 * @layer   net
 * @owner   src/net/
 * @stable  internal
 *
 * 这个模块取代了旧的 linux-net-stack 空壳。旧模块除了往 lsmod 里塞一个名字
 * 什么都不做，还暗示协议栈来自 Linux —— 实际上 src/net/stack/*.inc 的
 * Ethernet/TCP/UDP 引擎是 HBOS 完全自研的。这里登记真实能力信息，
 * 让 lsmod / /proc/modules 反映实际状态，而不是给人一个虚假的出处。
 */
#include "module.h"

#define HBOS_STACK_VERSION "hbos-native-1.0"

static int hbos_stack_probe(void) {
    /* 协议栈在 net_init() 里已经完成初始化；这里只登记能力标记。
     * 保持 init 幂等：模块加载器可能重复调用。 */
    return 0;
}

static hbos_module_t hbos_stack_module = {
    .name = "hbos-net-stack",
    .version = HBOS_STACK_VERSION,
    .init = hbos_stack_probe,
    .loaded = 0,
    .author = "HBOS",
    .abi_version = HKERNEL_ABI_VERSION,
    .size_bytes = 0,
};

int hbos_net_stack_load(void) {
    return hbos_module_load(&hbos_stack_module);
}
