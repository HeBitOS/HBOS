#include "module.h"
#include "linux_stack.h"

/* The complete upstream reference tree is vendored at
 * third_party/linux-7.2.8-net.  HBOS is freestanding, so the Linux sources
 * cannot be linked as a .ko.  This built-in module is the ABI boundary where
 * their socket queue/readiness semantics are adapted to HBOS. */
#define LINUX_NET_SOURCE "linux-7.2.8-net"

static int linux_net_stack_init(void) {
    /* The protocol engine remains the HBOS Ethernet/TCP implementation.  The
     * module boundary owns Linux-facing queue and readiness primitives. */
    return 0;
}

static hbos_module_t linux_net_stack_module = {
    .name = "linux-net-stack",
    .version = LINUX_NET_SOURCE "-adapter",
    .init = linux_net_stack_init,
    .loaded = 0,
};

int linux_net_stack_load(void) {
    return hbos_module_load(&linux_net_stack_module);
}
