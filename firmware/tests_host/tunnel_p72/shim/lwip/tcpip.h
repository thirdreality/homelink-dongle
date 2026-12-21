/* NO_SYS stand-in for lwip/tcpip.h. tcpip_input is the test's (direct ip_input, counted). */
#pragma once
#include "lwip/err.h"
#include "lwip/pbuf.h"
#include "lwip/netif.h"
#include "lwip/sys.h"   /* SYNC 14aa2e13: sys_now() for muse/tunnel_relay.c (the real tcpip.h pulls it in too) */
#define LOCK_TCPIP_CORE()
#define UNLOCK_TCPIP_CORE()
err_t tcpip_input(struct pbuf *p, struct netif *inp);
