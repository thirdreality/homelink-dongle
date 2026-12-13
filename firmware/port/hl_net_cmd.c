/* HomeLink-616: `hl_net` diagnostics (shell).
 *   hl_net status             lwIP DNS servers (from DHCP unless overridden)
 *   hl_net resolve <host>     every candidate hl_net_connect would try, with its source (cache/system/public DNS)
 *   hl_net dns <ip> [ip2]     TEST-ONLY: override the lwIP DNS servers (lost on reboot / DHCP renew).
 *                             Not needed for the cloud since P5.3 (hl_net_connect falls back by itself). */
#include <stdio.h>
#include <string.h>
#include "lwip/dns.h"
#include "lwip/tcpip.h"
#include "lwip/inet.h"
#include "shell.h"
#include "hl_net.h"

static void print_dns(void) {
    for (u8_t i = 0; i < DNS_MAX_SERVERS; i++) {
        printf("[net] dns%u %s\r\n", (unsigned)i, ipaddr_ntoa(dns_getserver(i)));
    }
}

static int hl_net_cmd(int argc, char **argv) {
    if (argc >= 3 && !strcmp(argv[1], "dns")) {
        for (int i = 2; i < argc && i < 2 + DNS_MAX_SERVERS; i++) {
            ip_addr_t a;
            if (!ipaddr_aton(argv[i], &a)) {
                printf("[net] bad ip %s\r\n", argv[i]);
                return -1;
            }
            LOCK_TCPIP_CORE();
            dns_setserver((u8_t)(i - 2), &a);
            UNLOCK_TCPIP_CORE();
        }
        print_dns();
    } else if (argc >= 2 && !strcmp(argv[1], "status")) {
        print_dns();
    } else if (argc >= 3 && !strcmp(argv[1], "resolve")) {
        unsigned ips[12];
        const char *src[12];
        int n = hl_net_resolve_all(argv[2], ips, src, 12);
        if (n <= 0) printf("[net] %s -> no answer\r\n", argv[2]);
        for (int i = 0; i < n; i++) {
            struct in_addr a;
            a.s_addr = ips[i];
            printf("[net] %s -> %s (%s)\r\n", argv[2], inet_ntoa(a), src[i]);
        }
    } else {
        printf("usage: hl_net status | resolve <host> | dns <ip> [ip2] (test only)\r\n");
    }
    return 0;
}
SHELL_CMD_EXPORT_ALIAS(hl_net_cmd, hl_net, hl_net status|resolve host|dns ip [ip2]);
