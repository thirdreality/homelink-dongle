/* NO_SYS stand-in for lwip/tcpip.h. tcpip_input is the test's (direct ip_input, counted). */
#pragma once
#include "lwip/err.h"
#include "lwip/pbuf.h"
#include "lwip/netif.h"
#define LOCK_TCPIP_CORE()
#define UNLOCK_TCPIP_CORE()
err_t tcpip_input(struct pbuf *p, struct netif *inp);
