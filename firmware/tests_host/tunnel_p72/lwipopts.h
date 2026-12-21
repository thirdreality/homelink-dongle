/* Host lwIP config for the P7.2 tunnel test: NO_SYS (single thread), everything that matters to the tunnel data
 * plane copied from the target's lwipopts_user.h: no pbuf pool, heap pbufs, 360-byte link headroom, IP_FORWARD,
 * NAPT 128 entries. Not covered here: tcpip_thread hand-over and locking (target only). */
#pragma once
#define NO_SYS                        1
#define SYS_LIGHTWEIGHT_PROT          0
#define LWIP_NETCONN                  0
#define LWIP_SOCKET                   0
#define LWIP_NETIF_API                0
#define LWIP_IPV4                     1
#define LWIP_IPV6                     0
#define LWIP_ARP                      1
#define LWIP_ETHERNET                 1
#define LWIP_ICMP                     1
#define LWIP_RAW                      1
#define LWIP_UDP                      1
#define LWIP_TCP                      1
#define LWIP_DHCP                     0
#define LWIP_DNS                      0
#define LWIP_STATS                    1
#define LWIP_STATS_DISPLAY            0
#define MEM_LIBC_MALLOC               1
#define MEMP_MEM_MALLOC               0
#define MEM_ALIGNMENT                 8
#define MEMP_NUM_PBUF                 48
#define MEMP_NUM_TCP_PCB              8
#define MEMP_NUM_UDP_PCB              8
#define PBUF_POOL_SIZE                0
#define PBUF_LINK_ENCAPSULATION_HLEN  360
#define IP_REASS_MAX_PBUFS            4
#define MEMP_NUM_REASSDATA            4
#define TCP_MSS                       (1500 - 40)
#define LWIP_CHKSUM_ALGORITHM         3
#define ETHARP_SUPPORT_STATIC_ENTRIES 1
#define LWIP_NETIF_STATUS_CALLBACK    1
#define LWIP_NETIF_LINK_CALLBACK      1
#define IP_FORWARD                    1
#define IP_NAPT                       1
#define IP_NAPT_MAX                   128
#define IP_PORTMAP_MAX                8
/* SYNC 14aa2e13: muse/tunnel_relay.c (linked for real) joins multicast groups and sets the multicast TTL; same
 * three switches as the target's PSRAM build (lwipopts_user.h). */
#define LWIP_IGMP                     1
#define LWIP_MULTICAST_TX_OPTIONS     1
#define SO_REUSE                      1
#define LWIP_RAND()                   ((u32_t)rand())
