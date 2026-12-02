#pragma once

// lwIP's BSD sockets, run on the computer's own. Firmware gets the host's types and constants,
// and the calls that open, use and close a connection go through Preflash, which refuses
// them as the simulated Wi-Fi and internet would and cuts connections when either goes.
// Calls on anything Preflash didn't open, such as a file closed with close(), pass straight
// through.

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

#include "lwip/inet.h"

// macOS names the idle time before keepalive probes differently.
#if defined(__APPLE__) && !defined(TCP_KEEPIDLE) && defined(TCP_KEEPALIVE)
#define TCP_KEEPIDLE TCP_KEEPALIVE
#endif

#ifdef __cplusplus
extern "C" {
#endif

int preflash_lwip_socket(int domain, int type, int protocol);
int preflash_lwip_connect(int fd, const struct sockaddr* address, socklen_t length);
int preflash_lwip_close(int fd);
ssize_t preflash_lwip_send(int fd, const void* data, size_t size, int flags);
ssize_t preflash_lwip_recv(int fd, void* data, size_t size, int flags);
int preflash_lwip_setsockopt(int fd, int level, int name, const void* value, socklen_t length);
int preflash_lwip_getsockopt(int fd, int level, int name, void* value, socklen_t* length);
int preflash_lwip_shutdown(int fd, int how);
int preflash_lwip_getaddrinfo(const char* node, const char* service, const struct addrinfo* hints,
                              struct addrinfo** result);
void preflash_lwip_freeaddrinfo(struct addrinfo* list);

#ifdef __cplusplus
}
#endif

#ifdef __cplusplus
// C++ headers read after this one have members by these names, std::ofstream's close() for
// one. A call with no arguments keeps its own name, which is never a socket call; any
// other goes to Preflash. The name inside the expansion isn't expanded again.
#define PREFLASH_LWIP_SECOND_(first, second, ...) second
#define socket(...) PREFLASH_LWIP_SECOND_(__VA_OPT__(, ) preflash_lwip_socket, socket, )(__VA_ARGS__)
#define connect(...) PREFLASH_LWIP_SECOND_(__VA_OPT__(, ) preflash_lwip_connect, connect, )(__VA_ARGS__)
#define close(...) PREFLASH_LWIP_SECOND_(__VA_OPT__(, ) preflash_lwip_close, close, )(__VA_ARGS__)
#define send(...) PREFLASH_LWIP_SECOND_(__VA_OPT__(, ) preflash_lwip_send, send, )(__VA_ARGS__)
#define recv(...) PREFLASH_LWIP_SECOND_(__VA_OPT__(, ) preflash_lwip_recv, recv, )(__VA_ARGS__)
#define setsockopt(...) \
  PREFLASH_LWIP_SECOND_(__VA_OPT__(, ) preflash_lwip_setsockopt, setsockopt, )(__VA_ARGS__)
#define getsockopt(...) \
  PREFLASH_LWIP_SECOND_(__VA_OPT__(, ) preflash_lwip_getsockopt, getsockopt, )(__VA_ARGS__)
#define shutdown(...) PREFLASH_LWIP_SECOND_(__VA_OPT__(, ) preflash_lwip_shutdown, shutdown, )(__VA_ARGS__)
#define getaddrinfo(...) \
  PREFLASH_LWIP_SECOND_(__VA_OPT__(, ) preflash_lwip_getaddrinfo, getaddrinfo, )(__VA_ARGS__)
#define freeaddrinfo(...) \
  PREFLASH_LWIP_SECOND_(__VA_OPT__(, ) preflash_lwip_freeaddrinfo, freeaddrinfo, )(__VA_ARGS__)
#else
#define socket(...) preflash_lwip_socket(__VA_ARGS__)
#define connect(...) preflash_lwip_connect(__VA_ARGS__)
#define close(...) preflash_lwip_close(__VA_ARGS__)
#define send(...) preflash_lwip_send(__VA_ARGS__)
#define recv(...) preflash_lwip_recv(__VA_ARGS__)
#define setsockopt(...) preflash_lwip_setsockopt(__VA_ARGS__)
#define getsockopt(...) preflash_lwip_getsockopt(__VA_ARGS__)
#define shutdown(...) preflash_lwip_shutdown(__VA_ARGS__)
#define getaddrinfo(...) preflash_lwip_getaddrinfo(__VA_ARGS__)
#define freeaddrinfo(...) preflash_lwip_freeaddrinfo(__VA_ARGS__)
#endif

#define lwip_socket preflash_lwip_socket
#define lwip_connect preflash_lwip_connect
#define lwip_close preflash_lwip_close
#define lwip_send preflash_lwip_send
#define lwip_recv preflash_lwip_recv
#define lwip_setsockopt preflash_lwip_setsockopt
#define lwip_getsockopt preflash_lwip_getsockopt
#define lwip_shutdown preflash_lwip_shutdown
#define lwip_getaddrinfo preflash_lwip_getaddrinfo
#define lwip_freeaddrinfo preflash_lwip_freeaddrinfo
