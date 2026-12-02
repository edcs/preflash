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

#include <sys/stat.h>

#include <cerrno>
#include <cstring>
#include <iterator>
#include <mutex>
#include <string>
#include <unordered_map>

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
};

struct Table {
  std::mutex mutex;
  std::unordered_map<int, Tracked> sockets;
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
      return !preflash::is_local_address(reinterpret_cast<const sockaddr*>(&s.peer));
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

}  // namespace

namespace preflash {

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

}  // extern "C"
