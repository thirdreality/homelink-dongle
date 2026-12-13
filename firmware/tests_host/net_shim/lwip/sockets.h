
/* Host shim: lwIP socket names -> POSIX (tests_host only). */
#pragma once
#include <sys/socket.h>
#include <sys/select.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <unistd.h>
#define lwip_send send
#define lwip_recv recv
#define lwip_sendto sendto
#define lwip_recvfrom recvfrom
#define lwip_socket socket
#define lwip_connect connect
#define lwip_fcntl fcntl
#define lwip_select select
#define lwip_getsockopt getsockopt
#define lwip_setsockopt setsockopt
#define lwip_close close
