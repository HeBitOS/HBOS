#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

int main(void) {
    struct ifaddrs *head = NULL;
    if (getifaddrs(&head) != 0) {
        printf("HBOS_NETLINK: FAIL getifaddrs errno=%d\n", errno);
        return 1;
    }

    unsigned ipv4 = 0;
    for (const struct ifaddrs *it = head; it; it = it->ifa_next) {
        if (!it->ifa_addr || it->ifa_addr->sa_family != AF_INET) continue;
        const struct sockaddr_in *sin = (const struct sockaddr_in *)it->ifa_addr;
        char address[INET_ADDRSTRLEN] = {0};
        if (!inet_ntop(AF_INET, &sin->sin_addr, address, sizeof(address)))
            continue;
        printf("HBOS_NETLINK: IFACE %s %s flags=0x%x\n",
               it->ifa_name ? it->ifa_name : "?", address, it->ifa_flags);
        ipv4++;
    }
    freeifaddrs(head);
    if (!ipv4) {
        puts("HBOS_NETLINK: FAIL no IPv4 interface");
        return 2;
    }
    printf("HBOS_NETLINK: PASS (%u IPv4 interface)\n", ipv4);
    return 0;
}
