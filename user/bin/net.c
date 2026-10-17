/* net - the network interface: address, link, packet counters. */
#include "cu.h"
#include <emuru/net.h>

int main(int argc, char **argv) {
    if (cu_help(argc, argv, "usage: net\n")) return 0;
    emuru_net_info i;
    long r = emuru_net_info_get(&i);
    if (r < 0) { cu_error("net", r == EMURU_EPERM ? "this program was not granted the network" : "no network (%ld)", r); return 1; }
    printf("link       %s  %02x:%02x:%02x:%02x:%02x:%02x\n", i.link_up ? "up" : "down", i.mac[0], i.mac[1], i.mac[2], i.mac[3], i.mac[4], i.mac[5]);
    if (i.configured)
        printf("address    %u.%u.%u.%u/%u.%u.%u.%u via %u.%u.%u.%u\n", i.address[0], i.address[1], i.address[2], i.address[3],
               i.netmask[0], i.netmask[1], i.netmask[2], i.netmask[3], i.gateway[0], i.gateway[1], i.gateway[2], i.gateway[3]);
    else
        printf("address    not configured\n");
    printf("packets    %llu in, %llu out, %llu dropped\n", (unsigned long long)i.rx_packets, (unsigned long long)i.tx_packets,
           (unsigned long long)i.dropped_packets);
    return 0;
}
