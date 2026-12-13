
/* Host shim: the "system resolver" is scripted by the test (fake_getaddrinfo in net_p53_driver.c). */
#pragma once
#include <netdb.h>
int fake_getaddrinfo(const char *node, const char *service, const struct addrinfo *hints, struct addrinfo **res);
void fake_freeaddrinfo(struct addrinfo *res);
#define lwip_getaddrinfo fake_getaddrinfo
#define lwip_freeaddrinfo fake_freeaddrinfo
