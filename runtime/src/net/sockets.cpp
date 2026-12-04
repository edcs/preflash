// Firmware's lwIP sockets, as real sockets on the computer. The simulated network decides
// what gets through: no address refuses every connect, offline refuses public peers, and
// losing either cuts the connections that can no longer stand, so firmware sees what it
// would on the device.

#include <arpa/inet.h>
#include "lwip/sockets.h"

// The header's names for firmware; this file calls the host's.
#undef socket
#undef connect
#undef close
#undef send
#undef recv
#undef setsockopt
#undef getsockopt
#undef shutdown
#undef getaddrinfo
#undef freeaddrinfo
#undef bind
#undef listen
#undef accept
#undef select
#undef getsockname
#undef sendto

#include <poll.h>
#include <sys/stat.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "preflash/net.h"
#include "preflash/platform.h"
#include "preflash/trace.h"

namespace {

struct Tracked {
  // Which socket the number held when it was made, so a cut can tell if it's been
  // closed around this file and the number reused.
  dev_t device;
  ino_t inode;
  bool has_peer = false;
  sockaddr_storage peer{};
  bool connected = false;
  bool cut = false;
  // A connection this side accepted, which only the Wi-Fi can cut: its clients are on the
  // board's own network, or reach it from outside through that.
  bool accepted = false;
  // Set by a bind to a port: the one firmware asked for, and the computer's behind it,
  // which differ when the computer refused the first.
  int firmware_port = 0;
  int host_port = 0;
  int type = 0;  // SOCK_STREAM or SOCK_DGRAM, from the bind
  bool listening = false;
  uint64_t bound_order = 0;
};

struct Table {
  std::mutex mutex;
  std::unordered_map<int, Tracked> sockets;
  uint64_t binds = 0;
};

// Never destroyed, as firmware threads may still use sockets while the process exits.
Table& table() {
  static Table& t = *new Table;
  return t;
}

std::string peer_text(const sockaddr_storage& peer) {
  char ip[INET6_ADDRSTRLEN] = "?";
  if (peer.ss_family == AF_INET) {
    const auto& v4 = reinterpret_cast<const sockaddr_in&>(peer);
    inet_ntop(AF_INET, &v4.sin_addr, ip, sizeof ip);
    return std::string(ip) + ":" + std::to_string(ntohs(v4.sin_port));
  }
  const auto& v6 = reinterpret_cast<const sockaddr_in6&>(peer);
  inet_ntop(AF_INET6, &v6.sin6_addr, ip, sizeof ip);
  return "[" + std::string(ip) + "]:" + std::to_string(ntohs(v6.sin6_port));
}

void trace_socket(const char* op, const std::string& data, bool injected = false) {
  if (preflash::trace::on()) preflash::trace::note(preflash::trace::Stream::Net, "socket", op, data, injected);
}

// Called with the table's lock held. Shuts the connection both ways, which wakes a thread
// blocked on it; the mark turns what it then sees into ECONNABORTED.
void cut_locked(std::unordered_map<int, Tracked>::iterator it, Table& t) {
  const int fd = it->first;
  struct stat now{};
  if (fstat(fd, &now) != 0 || !S_ISSOCK(now.st_mode) || now.st_dev != it->second.device ||
      now.st_ino != it->second.inode) {
    t.sockets.erase(it);  // closed behind our back; the number is someone else's now
    return;
  }
  if (it->second.cut) return;
  it->second.cut = true;
  shutdown(fd, SHUT_RDWR);
  trace_socket("cut", peer_text(it->second.peer) + " (injected)", true);
}

// Called by the network, possibly with the hardware panel's lock held: this only marks and
// shuts down under the table's own lock.
void cut_where(bool (*should_cut)(const Tracked&)) {
  Table& t = table();
  std::lock_guard<std::mutex> lock(t.mutex);
  for (auto it = t.sockets.begin(); it != t.sockets.end();) {
    auto next = std::next(it);
    // A socket that never asked for a peer has no connection to lose.
    if (it->second.has_peer && should_cut(it->second)) cut_locked(it, t);
    it = next;
  }
}

void on_link(bool up) {
  if (!up) cut_where([](const Tracked&) { return true; });
}

void on_online(bool online) {
  if (!online) {
    cut_where([](const Tracked& s) {
      return !s.accepted &&
             !preflash::is_local_address(reinterpret_cast<const sockaddr*>(&s.peer));
    });
  }
}

// The listeners are stored in wifi.cpp, whose statics may not be built yet while this
// file's are, so they're registered with the first socket instead, before it exists.
void listen_to_the_network() {
  static std::once_flag once;
  std::call_once(once, [] {
    preflash::set_link_listener(on_link);
    preflash::set_online_listener(on_online);
  });
}

bool is_cut(int fd) {
  Table& t = table();
  std::lock_guard<std::mutex> lock(t.mutex);
  auto it = t.sockets.find(fd);
  return it != t.sockets.end() && it->second.cut;
}

int aborted() {
  errno = ECONNABORTED;
  return -1;
}

// A substitute is the firmware's port plus this, or the next free one of the hundred after.
constexpr int kSubstituteOffset = 8000;
constexpr int kSubstitutes = 100;

bool is_ip(const sockaddr* address, socklen_t length) {
  if (!address) return false;
  if (address->sa_family == AF_INET) return length >= sizeof(sockaddr_in);
  if (address->sa_family == AF_INET6) return length >= sizeof(sockaddr_in6);
  return false;
}

// The family's own size. lwIP takes a longer length, such as a sockaddr_storage's, which
// ESP-IDF's server passes; macOS refuses it.
socklen_t family_length(const sockaddr* address) {
  return address->sa_family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6);
}

int port_of(const sockaddr* address) {
  if (address->sa_family == AF_INET) {
    return ntohs(reinterpret_cast<const sockaddr_in*>(address)->sin_port);
  }
  return ntohs(reinterpret_cast<const sockaddr_in6*>(address)->sin6_port);
}

void set_port(sockaddr* address, int port) {
  const auto value = htons(static_cast<uint16_t>(port));
  if (address->sa_family == AF_INET) {
    reinterpret_cast<sockaddr_in*>(address)->sin_port = value;
  } else {
    reinterpret_cast<sockaddr_in6*>(address)->sin6_port = value;
  }
}

bool is_loopback(const sockaddr* address) {
  if (address->sa_family == AF_INET) {
    return (ntohl(reinterpret_cast<const sockaddr_in*>(address)->sin_addr.s_addr) >> 24) == 127;
  }
  const auto& v6 = reinterpret_cast<const sockaddr_in6*>(address)->sin6_addr;
  if (IN6_IS_ADDR_LOOPBACK(&v6)) return true;
  return IN6_IS_ADDR_V4MAPPED(&v6) && v6.s6_addr[12] == 127;
}

// Turns a connection away as a board without Wi-Fi would: the client sees a reset.
void turn_away(int fd, const sockaddr_storage& peer) {
  const linger now{1, 0};
  setsockopt(fd, SOL_SOCKET, SO_LINGER, &now, sizeof now);
  close(fd);
  trace_socket("drop", peer_text(peer) + " no Wi-Fi (injected)", true);
}

bool tracked_listener(int fd) {
  Table& t = table();
  std::lock_guard<std::mutex> lock(t.mutex);
  auto it = t.sockets.find(fd);
  return it != t.sockets.end() && it->second.listening && it->second.type == SOCK_STREAM;
}

// Turns away every connection waiting on the listener, without blocking on it.
void turn_away_waiting(int fd) {
  pollfd p{fd, POLLIN, 0};
  while (poll(&p, 1, 0) > 0 && (p.revents & POLLIN)) {
    sockaddr_storage peer{};
    socklen_t length = sizeof peer;
    const int conn = accept(fd, reinterpret_cast<sockaddr*>(&peer), &length);
    if (conn < 0) return;
    turn_away(conn, peer);
  }
}

}  // namespace

namespace preflash {

std::vector<WebPort> web_ports() {
  Table& t = table();
  std::vector<std::pair<uint64_t, WebPort>> found;
  {
    std::lock_guard<std::mutex> lock(t.mutex);
    for (const auto& [fd, s] : t.sockets) {
      if (s.listening && s.type == SOCK_STREAM && s.firmware_port != 0) {
        found.push_back({s.bound_order, WebPort{s.firmware_port, s.host_port}});
      }
    }
  }
  std::sort(found.begin(), found.end(),
            [](const auto& a, const auto& b) { return a.first < b.first; });
  std::vector<WebPort> ports;
  for (const auto& entry : found) ports.push_back(entry.second);
  return ports;
}

void sockets_set_peer_for_test(int fd, const char* address) {
  Table& t = table();
  std::lock_guard<std::mutex> lock(t.mutex);
  auto it = t.sockets.find(fd);
  if (it == t.sockets.end()) return;
  sockaddr_in v4{};
  v4.sin_family = AF_INET;
  inet_pton(AF_INET, address, &v4.sin_addr);
  it->second.peer = {};
  std::memcpy(&it->second.peer, &v4, sizeof v4);
  it->second.has_peer = true;
}

}  // namespace preflash

extern "C" {

int preflash_lwip_socket(int domain, int type, int protocol) {
  listen_to_the_network();
  const int fd = socket(domain, type, protocol);
  if (fd < 0) return fd;
  // A peer that's gone must fail the send, as lwIP does, not end the process.
  preflash::platform::ignore_hang_ups(fd);
  struct stat made{};
  if (fstat(fd, &made) != 0) return fd;  // untracked, as if opened elsewhere
  Tracked tracked;
  tracked.device = made.st_dev;
  tracked.inode = made.st_ino;
  Table& t = table();
  std::lock_guard<std::mutex> lock(t.mutex);
  t.sockets.insert_or_assign(fd, tracked);
  return fd;
}

int preflash_lwip_connect(int fd, const struct sockaddr* address, socklen_t length) {
  Table& t = table();
  // route_to reads the whole struct of the family it claims, so a shorter one is refused
  // here; anything not IP isn't network traffic and goes through as it is.
  if (!address) return connect(fd, address, length);
  const sa_family_t family = address->sa_family;
  if (family != AF_INET && family != AF_INET6) return connect(fd, address, length);
  const socklen_t whole = family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6);
  if (length < whole) {
    errno = EINVAL;
    return -1;
  }
  sockaddr_storage peer{};
  std::memcpy(&peer, address, whole);
  // Recorded before the route is asked, so a cut that lands while this connects still
  // reaches it. A socket this file didn't make (from a file without lwip/sockets.h) can't
  // be cut, but its connect still follows the route rule.
  {
    std::lock_guard<std::mutex> lock(t.mutex);
    auto it = t.sockets.find(fd);
    if (it != t.sockets.end()) {
      it->second.peer = peer;
      it->second.has_peer = true;
      // A socket whose last connect never got through may try again.
      if (!it->second.connected) it->second.cut = false;
    }
  }
  switch (preflash::route_to(reinterpret_cast<const sockaddr*>(&peer))) {
    case preflash::Route::NoLink:
      trace_socket("connect", peer_text(peer) + " no Wi-Fi (injected)", true);
      errno = EHOSTUNREACH;
      return -1;
    case preflash::Route::Offline:
      trace_socket("connect", peer_text(peer) + " offline (injected)", true);
      errno = ENETUNREACH;
      return -1;
    case preflash::Route::Open:
      break;
  }
  trace_socket("connect", peer_text(peer));
  const int result = connect(fd, address, length);
  const int error = errno;
  if (result == 0 || error == EINPROGRESS) {
    std::lock_guard<std::mutex> lock(t.mutex);
    auto it = t.sockets.find(fd);
    if (it != t.sockets.end()) {
      it->second.connected = true;
      // Cut while connecting: the shutdown may have come before there was anything to shut.
      if (it->second.cut) {
        shutdown(fd, SHUT_RDWR);
        return aborted();
      }
    }
  }
  errno = error;
  return result;
}

int preflash_lwip_close(int fd) {
  {
    Table& t = table();
    std::lock_guard<std::mutex> lock(t.mutex);
    t.sockets.erase(fd);
  }
  return close(fd);
}

ssize_t preflash_lwip_send(int fd, const void* data, size_t size, int flags) {
  if (is_cut(fd)) return aborted();
#ifdef MSG_NOSIGNAL
  flags |= MSG_NOSIGNAL;
#endif
  const ssize_t sent = send(fd, data, size, flags);
  if (sent < 0 && is_cut(fd)) return aborted();
  return sent;
}

ssize_t preflash_lwip_recv(int fd, void* data, size_t size, int flags) {
  if (is_cut(fd)) return aborted();
  const ssize_t got = recv(fd, data, size, flags);
  // A cut wakes a blocked recv with the end of the stream, which isn't what happened.
  if (got <= 0 && is_cut(fd)) return aborted();
  return got;
}

int preflash_lwip_setsockopt(int fd, int level, int name, const void* value, socklen_t length) {
  return setsockopt(fd, level, name, value, length);
}

int preflash_lwip_getsockopt(int fd, int level, int name, void* value, socklen_t* length) {
  return getsockopt(fd, level, name, value, length);
}

int preflash_lwip_shutdown(int fd, int how) { return shutdown(fd, how); }

int preflash_lwip_getaddrinfo(const char* node, const char* service, const struct addrinfo* hints,
                              struct addrinfo** result) {
  if (!result) return EAI_FAIL;  // as lwIP
  *result = nullptr;
  // A numeric host needs no lookup, so it resolves whatever the link does, as in lwIP.
  // Connecting to it is what fails when the network is out of reach.
  unsigned char scratch[sizeof(in6_addr)];
  const bool numeric = node && (inet_pton(AF_INET, node, scratch) == 1 ||
                                inet_pton(AF_INET6, node, scratch) == 1);
  if (!numeric && !preflash::net_has_address()) return EAI_FAIL;
  const int status = getaddrinfo(node, service, hints, result);
  if (numeric || status != 0 || preflash::net_online()) return status;
  // Offline, only what's on the local network is any use. Each entry is freed on its own,
  // which freeaddrinfo does for any run of them.
  addrinfo** link = result;
  while (*link) {
    addrinfo* entry = *link;
    if (preflash::is_local_address(entry->ai_addr)) {
      link = &entry->ai_next;
      continue;
    }
    *link = entry->ai_next;
    entry->ai_next = nullptr;
    freeaddrinfo(entry);
  }
  return *result ? 0 : EAI_FAIL;
}

void preflash_lwip_freeaddrinfo(struct addrinfo* list) {
  if (list) freeaddrinfo(list);
}

int preflash_lwip_bind(int fd, const struct sockaddr* address, socklen_t length) {
  if (!is_ip(address, length)) return bind(fd, address, length);
  length = family_length(address);
  if (port_of(address) == 0) return bind(fd, address, length);
  Table& t = table();
  {
    std::lock_guard<std::mutex> lock(t.mutex);
    if (t.sockets.find(fd) == t.sockets.end()) return bind(fd, address, length);
  }
  int type = 0;
  socklen_t type_length = sizeof type;
  getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &type_length);
  const int wanted = port_of(address);
  int bound = wanted;
  int result = bind(fd, address, length);
  const int refusal = errno;
  if (result != 0 && (refusal == EACCES || refusal == EADDRINUSE)) {
    // On a board the port is the firmware's own; here another program, another run or the
    // computer's rules may have it. A port near it keeps the number recognisable.
    sockaddr_storage moved{};
    std::memcpy(&moved, address, std::min<size_t>(length, sizeof moved));
    for (int port = wanted + kSubstituteOffset;
         port < wanted + kSubstituteOffset + kSubstitutes && port <= 65535; ++port) {
      set_port(reinterpret_cast<sockaddr*>(&moved), port);
      result = bind(fd, reinterpret_cast<const sockaddr*>(&moved), length);
      if (result == 0) {
        bound = port;
        break;
      }
      if (errno != EADDRINUSE && errno != EACCES) break;
    }
    if (result != 0) {
      errno = refusal;
      return -1;
    }
    if (type == SOCK_STREAM) {
      std::printf("preflash: the web server's port %d is on localhost:%d (%s)\n", wanted, bound,
                  refusal == EACCES
                      ? ("port " + std::to_string(wanted) +
                         " needs permission: preflash allow-low-ports").c_str()
                      : ("port " + std::to_string(wanted) + " is in use").c_str());
      std::fflush(stdout);
    }
  }
  if (result != 0) return result;
  trace_socket("bind", bound == wanted ? std::to_string(wanted)
                                       : std::to_string(wanted) + " → " + std::to_string(bound));
  std::lock_guard<std::mutex> lock(t.mutex);
  auto it = t.sockets.find(fd);
  if (it != t.sockets.end()) {
    it->second.firmware_port = wanted;
    it->second.host_port = bound;
    it->second.type = type;
    it->second.bound_order = ++t.binds;
  }
  return 0;
}

int preflash_lwip_listen(int fd, int backlog) {
  const int result = listen(fd, backlog);
  if (result != 0) return result;
  Table& t = table();
  std::lock_guard<std::mutex> lock(t.mutex);
  auto it = t.sockets.find(fd);
  if (it != t.sockets.end()) it->second.listening = true;
  return result;
}

int preflash_lwip_accept(int fd, struct sockaddr* address, socklen_t* length) {
  if (!tracked_listener(fd)) return accept(fd, address, length);
  for (;;) {
    sockaddr_storage peer{};
    socklen_t peer_length = sizeof peer;
    const int conn = accept(fd, reinterpret_cast<sockaddr*>(&peer), &peer_length);
    if (conn < 0) return conn;
    // Without Wi-Fi nobody could have reached the board, so firmware never hears of it.
    // A blocking accept mustn't then wait for the next client: a server's select saw this
    // one before the Wi-Fi went, and its thread also reads the server's stop message. So
    // with nothing else queued, it reports the connection gone, as accept does for one that
    // died in the queue.
    if (!preflash::net_has_address()) {
      turn_away(conn, peer);
      pollfd p{fd, POLLIN, 0};
      const bool blocking = (fcntl(fd, F_GETFL) & O_NONBLOCK) == 0;
      if (blocking && poll(&p, 1, 0) <= 0) {
        errno = ECONNABORTED;
        return -1;
      }
      continue;
    }
    preflash::platform::ignore_hang_ups(conn);
    struct stat made{};
    if (fstat(conn, &made) == 0) {
      Tracked tracked;
      tracked.device = made.st_dev;
      tracked.inode = made.st_ino;
      tracked.has_peer = true;
      tracked.peer = peer;
      tracked.connected = true;
      tracked.accepted = true;
      Table& t = table();
      std::lock_guard<std::mutex> lock(t.mutex);
      auto it = t.sockets.insert_or_assign(conn, tracked).first;
      // The Wi-Fi may have gone while this was let in, after the cut looked for connections.
      if (!preflash::net_has_address()) cut_locked(it, t);
    }
    trace_socket("accept", peer_text(peer));
    if (address && length) {
      std::memcpy(address, &peer, std::min<size_t>(*length, peer_length));
      *length = peer_length;
    }
    return conn;
  }
}

int preflash_lwip_select(int count, fd_set* read_set, fd_set* write_set, fd_set* error_set,
                         struct timeval* timeout) {
  using Clock = std::chrono::steady_clock;
  const fd_set read_was = read_set ? *read_set : fd_set{};
  const fd_set write_was = write_set ? *write_set : fd_set{};
  const fd_set error_was = error_set ? *error_set : fd_set{};
  const auto deadline =
      timeout ? Clock::now() + std::chrono::seconds(timeout->tv_sec) +
                    std::chrono::microseconds(timeout->tv_usec)
              : Clock::time_point::max();
  for (;;) {
    timeval left{};
    if (timeout) {
      const auto remaining = std::max(Clock::duration::zero(), deadline - Clock::now());
      const auto us = std::chrono::duration_cast<std::chrono::microseconds>(remaining).count();
      left.tv_sec = static_cast<time_t>(us / 1000000);
      left.tv_usec = static_cast<suseconds_t>(us % 1000000);
    }
    int ready = select(count, read_set, write_set, error_set, timeout ? &left : nullptr);
    if (ready <= 0 || !read_set || preflash::net_has_address()) return ready;
    // A connection arriving without Wi-Fi is turned away here, so it never wakes firmware.
    for (int fd = 0; fd < count; ++fd) {
      if (FD_ISSET(fd, read_set) && tracked_listener(fd)) {
        turn_away_waiting(fd);
        FD_CLR(fd, read_set);
        --ready;
      }
    }
    if (ready > 0) return ready;
    if (timeout && Clock::now() >= deadline) return 0;
    *read_set = read_was;
    if (write_set) *write_set = write_was;
    if (error_set) *error_set = error_was;
  }
}

int preflash_lwip_getsockname(int fd, struct sockaddr* address, socklen_t* length) {
  const int result = getsockname(fd, address, length);
  if (result != 0 || !address || !length || !is_ip(address, *length)) return result;
  // Firmware sees the port it asked for, as on the board.
  Table& t = table();
  std::lock_guard<std::mutex> lock(t.mutex);
  auto it = t.sockets.find(fd);
  if (it != t.sockets.end() && it->second.firmware_port != 0) {
    set_port(address, it->second.firmware_port);
  }
  return result;
}

ssize_t preflash_lwip_sendto(int fd, const void* data, size_t size, int flags,
                             const struct sockaddr* address, socklen_t length) {
  if (!is_ip(address, length)) return sendto(fd, data, size, flags, address, length);
  length = family_length(address);
  if (!is_loopback(address)) return sendto(fd, data, size, flags, address, length);
  // A datagram to a port of this run's own that was moved goes where it was moved to, as a
  // server's stop message reaches its own control socket.
  const int port = port_of(address);
  int moved_to = 0;
  {
    Table& t = table();
    std::lock_guard<std::mutex> lock(t.mutex);
    for (const auto& [other, s] : t.sockets) {
      if (s.type == SOCK_DGRAM && s.firmware_port == port && s.host_port != port) {
        moved_to = s.host_port;
        break;
      }
    }
  }
  if (moved_to == 0) return sendto(fd, data, size, flags, address, length);
  sockaddr_storage to{};
  std::memcpy(&to, address, std::min<size_t>(length, sizeof to));
  set_port(reinterpret_cast<sockaddr*>(&to), moved_to);
  return sendto(fd, data, size, flags, reinterpret_cast<const sockaddr*>(&to), length);
}

}  // extern "C"
