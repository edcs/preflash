#include <arpa/inet.h>
#include <netinet/in.h>

#include <cstdint>
#include <cstring>

#include "preflash/net.h"

namespace preflash {
namespace {

// Host byte order.
bool is_local_v4(uint32_t ip) {
  const auto in = [ip](uint32_t network, int bits) { return (ip >> (32 - bits)) == (network >> (32 - bits)); };
  return in(0x7f000000, 8)      // 127.0.0.0/8
         || in(0x0a000000, 8)   // 10.0.0.0/8
         || in(0xac100000, 12)  // 172.16.0.0/12
         || in(0xc0a80000, 16)  // 192.168.0.0/16
         || in(0xa9fe0000, 16);  // 169.254.0.0/16
}

bool is_local_v6(const uint8_t (&ip)[16]) {
  static const uint8_t kLoopback[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
  static const uint8_t kMapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
  if (std::memcmp(ip, kLoopback, 16) == 0) return true;
  if ((ip[0] & 0xfe) == 0xfc) return true;                     // fc00::/7
  if (ip[0] == 0xfe && (ip[1] & 0xc0) == 0x80) return true;    // fe80::/10
  if (std::memcmp(ip, kMapped, 12) == 0) {                     // ::ffff:a.b.c.d
    return is_local_v4(uint32_t{ip[12]} << 24 | uint32_t{ip[13]} << 16 | uint32_t{ip[14]} << 8 | ip[15]);
  }
  return false;
}

}  // namespace

bool is_local_address(const sockaddr* address) {
  if (!address) return false;
  if (address->sa_family == AF_INET) {
    sockaddr_in v4;
    std::memcpy(&v4, address, sizeof v4);  // the caller's buffer may not be aligned for it
    return is_local_v4(ntohl(v4.sin_addr.s_addr));
  }
  if (address->sa_family == AF_INET6) {
    sockaddr_in6 v6;
    std::memcpy(&v6, address, sizeof v6);
    uint8_t ip[16];
    std::memcpy(ip, &v6.sin6_addr, 16);
    return is_local_v6(ip);
  }
  return false;
}

Route route_to(const sockaddr* address) {
  if (!net_has_address()) return Route::NoLink;
  if (!net_online() && !is_local_address(address)) return Route::Offline;
  return Route::Open;
}

}  // namespace preflash
