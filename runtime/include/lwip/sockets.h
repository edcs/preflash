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

// The server side. A port the computer refuses is moved (see sockets.cpp), and while the
// simulated Wi-Fi is down, connections that arrive are turned away before firmware sees them.
int preflash_lwip_bind(int fd, const struct sockaddr* address, socklen_t length);
int preflash_lwip_listen(int fd, int backlog);
int preflash_lwip_accept(int fd, struct sockaddr* address, socklen_t* length);
int preflash_lwip_select(int count, fd_set* read_set, fd_set* write_set, fd_set* error_set,
                         struct timeval* timeout);
int preflash_lwip_getsockname(int fd, struct sockaddr* address, socklen_t* length);
ssize_t preflash_lwip_sendto(int fd, const void* data, size_t size, int flags,
                             const struct sockaddr* address, socklen_t length);

#ifdef __cplusplus
}
#endif

#ifdef __cplusplus
#include <functional>
#include <type_traits>
#include <utility>

// bind is also std::bind, and std::bind(f, ...) would become std::preflash_lwip_bind(f, ...).
// So that name also binds functions, for std and for an unqualified call alike. <functional>
// is read above, before the macros, so its own declaration keeps its name.
template <class F, class... Args,
          typename std::enable_if<!std::is_integral<typename std::decay<F>::type>::value,
                                  int>::type = 0>
auto preflash_lwip_bind(F&& f, Args&&... args)
    -> decltype((std::bind)(std::forward<F>(f), std::forward<Args>(args)...)) {
  return (std::bind)(std::forward<F>(f), std::forward<Args>(args)...);
}
namespace std {
using ::preflash_lwip_bind;
}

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
#define bind(...) PREFLASH_LWIP_SECOND_(__VA_OPT__(, ) preflash_lwip_bind, bind, )(__VA_ARGS__)
#define listen(...) PREFLASH_LWIP_SECOND_(__VA_OPT__(, ) preflash_lwip_listen, listen, )(__VA_ARGS__)
#define accept(...) PREFLASH_LWIP_SECOND_(__VA_OPT__(, ) preflash_lwip_accept, accept, )(__VA_ARGS__)
#define select(...) PREFLASH_LWIP_SECOND_(__VA_OPT__(, ) preflash_lwip_select, select, )(__VA_ARGS__)
#define getsockname(...) \
  PREFLASH_LWIP_SECOND_(__VA_OPT__(, ) preflash_lwip_getsockname, getsockname, )(__VA_ARGS__)
#define sendto(...) PREFLASH_LWIP_SECOND_(__VA_OPT__(, ) preflash_lwip_sendto, sendto, )(__VA_ARGS__)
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
#define bind(...) preflash_lwip_bind(__VA_ARGS__)
#define listen(...) preflash_lwip_listen(__VA_ARGS__)
#define accept(...) preflash_lwip_accept(__VA_ARGS__)
#define select(...) preflash_lwip_select(__VA_ARGS__)
#define getsockname(...) preflash_lwip_getsockname(__VA_ARGS__)
#define sendto(...) preflash_lwip_sendto(__VA_ARGS__)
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
#define lwip_bind preflash_lwip_bind
#define lwip_listen preflash_lwip_listen
#define lwip_accept preflash_lwip_accept
#define lwip_select preflash_lwip_select
#define lwip_getsockname preflash_lwip_getsockname
#define lwip_sendto preflash_lwip_sendto
