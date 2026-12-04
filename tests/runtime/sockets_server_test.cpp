// Firmware's listening sockets. Firmware's calls go through the header's names; the test's
// own clients and port holders step around them with (name)(...), which no function-like
// macro touches.
#include "lwip/sockets.h"

#include <gtest/gtest.h>
#include <poll.h>

#include <cerrno>
#include <chrono>
#include <cstring>
#include <functional>
#include <future>
#include <string>
#include <thread>

#include "preflash/net.h"

using namespace std::chrono_literals;

namespace {

sockaddr_in loopback(int port) {
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  a.sin_port = htons(static_cast<uint16_t>(port));
  return a;
}

sockaddr_in any_v4(int port) {
  sockaddr_in a = loopback(port);
  a.sin_addr.s_addr = htonl(INADDR_ANY);
  return a;
}

// A port of the computer's, held by a socket the firmware didn't open, so the firmware's
// bind to it is refused.
class HeldPort {
 public:
  // Below 57000, so that its substitutes fit under 65536.
  explicit HeldPort(int family = AF_INET, int type = SOCK_STREAM) {
    for (int port = 20000 + static_cast<int>(::getpid() % 1000) * 30; port < 57000; ++port) {
      fd_ = (socket)(family, type, 0);
      sockaddr_storage at{};
      socklen_t length = sizeof(sockaddr_in);
      if (family == AF_INET6) {
        auto* v6 = reinterpret_cast<sockaddr_in6*>(&at);
        v6->sin6_family = AF_INET6;
        v6->sin6_addr = in6addr_any;
        v6->sin6_port = htons(static_cast<uint16_t>(port));
        length = sizeof(sockaddr_in6);
      } else {
        *reinterpret_cast<sockaddr_in*>(&at) = any_v4(port);
      }
      if ((bind)(fd_, reinterpret_cast<sockaddr*>(&at), length) == 0 &&
          (type != SOCK_STREAM || (listen)(fd_, 1) == 0)) {
        port_ = port;
        return;
      }
      (close)(fd_);
    }
    ADD_FAILURE() << "no port to hold";
  }
  ~HeldPort() { (close)(fd_); }
  int port() const { return port_; }
  int fd() const { return fd_; }

 private:
  int fd_ = -1;
  int port_ = 0;
};

// A port nothing holds a moment ago.
int free_port() {
  const int fd = (socket)(AF_INET, SOCK_STREAM, 0);
  sockaddr_in a = any_v4(0);
  (bind)(fd, reinterpret_cast<sockaddr*>(&a), sizeof a);
  socklen_t length = sizeof a;
  (getsockname)(fd, reinterpret_cast<sockaddr*>(&a), &length);
  (close)(fd);
  return ntohs(a.sin_port);
}

// The computer's port behind the firmware's, from what status reports.
int host_port_of(int firmware) {
  for (const auto& p : preflash::web_ports()) {
    if (p.firmware == firmware) return p.host;
  }
  return 0;
}

// A client on the computer, outside the firmware.
int client_to(int port) {
  const int fd = (socket)(AF_INET, SOCK_STREAM, 0);
  const sockaddr_in a = loopback(port);
  if ((connect)(fd, reinterpret_cast<const sockaddr*>(&a), sizeof a) != 0) {
    (close)(fd);
    return -1;
  }
  return fd;
}

bool readable(int fd, int ms) {
  pollfd p{fd, POLLIN, 0};
  return ::poll(&p, 1, ms) > 0;
}

// A firmware TCP listener on the given address, or -1.
int firmware_listener(const sockaddr* address, socklen_t length, int family = AF_INET) {
  const int fd = socket(family, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  if (bind(fd, address, length) != 0 || listen(fd, 4) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

class ServerSockets : public ::testing::Test {
 protected:
  void SetUp() override {
    preflash::net_set_online(true);
    preflash::net_set_address_for_test(true);
  }
  void TearDown() override {
    preflash::net_set_address_for_test(false);
    preflash::net_set_online(true);
  }
};

}  // namespace

TEST_F(ServerSockets, BindRemapsARefusedPort) {
  HeldPort held;
  const sockaddr_in a = any_v4(held.port());
  const int fd = firmware_listener(reinterpret_cast<const sockaddr*>(&a), sizeof a);
  ASSERT_GE(fd, 0) << std::strerror(errno);

  sockaddr_in seen{};
  socklen_t length = sizeof seen;
  ASSERT_EQ(getsockname(fd, reinterpret_cast<sockaddr*>(&seen), &length), 0);
  EXPECT_EQ(ntohs(seen.sin_port), held.port());

  const int host = host_port_of(held.port());
  EXPECT_GE(host, held.port() + 8000);
  EXPECT_LT(host, held.port() + 8100);
  const int client = client_to(host);
  EXPECT_GE(client, 0);
  EXPECT_TRUE(readable(fd, 1000));
  (close)(client);
  close(fd);
}

TEST_F(ServerSockets, AnUnrefusedPortIsListedAsItself) {
  const int port = free_port();
  const sockaddr_in a = any_v4(port);
  const int fd = firmware_listener(reinterpret_cast<const sockaddr*>(&a), sizeof a);
  ASSERT_GE(fd, 0) << std::strerror(errno);
  EXPECT_EQ(host_port_of(port), port);
  close(fd);
}

TEST_F(ServerSockets, RebindAfterCloseGetsTheSamePort) {
  HeldPort held;
  const sockaddr_in a = any_v4(held.port());
  int fd = firmware_listener(reinterpret_cast<const sockaddr*>(&a), sizeof a);
  ASSERT_GE(fd, 0);
  const int first = host_port_of(held.port());
  close(fd);
  EXPECT_EQ(host_port_of(held.port()), 0);

  fd = firmware_listener(reinterpret_cast<const sockaddr*>(&a), sizeof a);
  ASSERT_GE(fd, 0);
  EXPECT_EQ(host_port_of(held.port()), first);
  close(fd);
  EXPECT_TRUE(preflash::web_ports().empty());
}

TEST_F(ServerSockets, Ipv6WildcardRemaps) {
  const int probe = (socket)(AF_INET6, SOCK_STREAM, 0);
  if (probe < 0) GTEST_SKIP() << "no IPv6 here";
  (close)(probe);
  // Held on IPv6, which macOS needs to refuse the bind: there an IPv4 holder doesn't.
  HeldPort held(AF_INET6);
  sockaddr_in6 a{};
  a.sin6_family = AF_INET6;
  a.sin6_addr = in6addr_any;
  a.sin6_port = htons(static_cast<uint16_t>(held.port()));
  const int fd = firmware_listener(reinterpret_cast<const sockaddr*>(&a), sizeof a, AF_INET6);
  ASSERT_GE(fd, 0) << std::strerror(errno);
  sockaddr_in6 seen{};
  socklen_t length = sizeof seen;
  ASSERT_EQ(getsockname(fd, reinterpret_cast<sockaddr*>(&seen), &length), 0);
  EXPECT_EQ(ntohs(seen.sin6_port), held.port());
  EXPECT_GE(host_port_of(held.port()), held.port() + 8000);
  close(fd);
}

TEST_F(ServerSockets, PortZeroPassesThrough) {
  const sockaddr_in a = any_v4(0);
  const int fd = firmware_listener(reinterpret_cast<const sockaddr*>(&a), sizeof a);
  ASSERT_GE(fd, 0);
  EXPECT_TRUE(preflash::web_ports().empty());
  close(fd);
}

TEST_F(ServerSockets, LoopbackUdpSendtoFollowsTheRemap) {
  // A UDP port held elsewhere, as a second run's control socket finds the first's.
  HeldPort held(AF_INET, SOCK_DGRAM);
  const int holder = held.fd();
  const int port = held.port();

  const int receiver = socket(AF_INET, SOCK_DGRAM, 0);
  const sockaddr_in at = loopback(port);
  ASSERT_EQ(bind(receiver, reinterpret_cast<const sockaddr*>(&at), sizeof at), 0)
      << std::strerror(errno);
  const int sender = socket(AF_INET, SOCK_DGRAM, 0);
  ASSERT_EQ(sendto(sender, "hi", 2, 0, reinterpret_cast<const sockaddr*>(&at), sizeof at), 2);
  ASSERT_TRUE(readable(receiver, 1000));
  char got[4] = {};
  EXPECT_EQ(recv(receiver, got, sizeof got, 0), 2);
  EXPECT_STREQ(got, "hi");
  EXPECT_FALSE(readable(holder, 0));  // nothing went to the other program's socket
  close(sender);
  close(receiver);
}

// lwIP takes an address in a sockaddr_storage with that struct's size, as ESP-IDF's server
// passes its control socket's; macOS refuses any length but the family's own.
TEST_F(ServerSockets, AStorageSizedAddressBindsAndSends) {
  sockaddr_storage at{};
  auto* v4 = reinterpret_cast<sockaddr_in*>(&at);
  v4->sin_family = AF_INET;
  v4->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  v4->sin_port = htons(static_cast<uint16_t>(free_port()));
  const int receiver = socket(AF_INET, SOCK_DGRAM, 0);
  ASSERT_EQ(bind(receiver, reinterpret_cast<const sockaddr*>(&at), sizeof at), 0)
      << std::strerror(errno);
  const int sender = socket(AF_INET, SOCK_DGRAM, 0);
  ASSERT_EQ(sendto(sender, "hi", 2, 0, reinterpret_cast<const sockaddr*>(&at), sizeof at), 2)
      << std::strerror(errno);
  ASSERT_TRUE(readable(receiver, 1000));
  close(sender);
  close(receiver);
}

TEST_F(ServerSockets, AcceptDropsWhileWiFiIsOff) {
  const int port = free_port();
  const sockaddr_in a = any_v4(port);
  const int fd = firmware_listener(reinterpret_cast<const sockaddr*>(&a), sizeof a);
  ASSERT_GE(fd, 0);
  ASSERT_EQ(fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK), 0);

  preflash::net_set_address_for_test(false);
  const int turned_away = client_to(port);
  ASSERT_GE(turned_away, 0);
  std::this_thread::sleep_for(50ms);
  EXPECT_EQ(accept(fd, nullptr, nullptr), -1);
  EXPECT_TRUE(errno == EAGAIN || errno == EWOULDBLOCK) << std::strerror(errno);
  ASSERT_TRUE(readable(turned_away, 1000));
  char c = 0;
  EXPECT_LE((recv)(turned_away, &c, 1, 0), 0);  // closed: the end of the stream or a reset
  (close)(turned_away);

  preflash::net_set_address_for_test(true);
  const int welcome = client_to(port);
  ASSERT_GE(welcome, 0);
  ASSERT_TRUE(readable(fd, 1000));
  sockaddr_storage peer{};
  socklen_t length = sizeof peer;
  const int conn = accept(fd, reinterpret_cast<sockaddr*>(&peer), &length);
  ASSERT_GE(conn, 0) << std::strerror(errno);
  EXPECT_EQ(peer.ss_family, AF_INET);
  close(conn);
  (close)(welcome);
  close(fd);
}

// A server's select saw a connection with Wi-Fi on, and Wi-Fi went before its accept ran.
// A board's accept would return that connection; this one turns it away and mustn't then
// block the server's thread, which also reads the server's stop message.
TEST_F(ServerSockets, ABlockingAcceptDoesNotWaitAfterATurnAway) {
  const int port = free_port();
  const sockaddr_in a = any_v4(port);
  const int fd = firmware_listener(reinterpret_cast<const sockaddr*>(&a), sizeof a);
  ASSERT_GE(fd, 0);
  const int client = client_to(port);
  ASSERT_TRUE(readable(fd, 1000));
  preflash::net_set_address_for_test(false);
  auto accepted = std::async(std::launch::async, [fd] {
    const int conn = accept(fd, nullptr, nullptr);
    return std::make_pair(conn, errno);
  });
  const bool returned = accepted.wait_for(2s) == std::future_status::ready;
  if (!returned) {
    preflash::net_set_address_for_test(true);
    (close)(client_to(port));  // lets the stuck accept go, so the test can end
  }
  ASSERT_TRUE(returned) << "accept blocked";
  const auto [conn, error] = accepted.get();
  EXPECT_EQ(conn, -1);
  EXPECT_EQ(error, ECONNABORTED);
  (close)(client);
  close(fd);
}

TEST_F(ServerSockets, SelectHidesConnectionsWhileWiFiIsOff) {
  const int port = free_port();
  const sockaddr_in a = any_v4(port);
  const int fd = firmware_listener(reinterpret_cast<const sockaddr*>(&a), sizeof a);
  ASSERT_GE(fd, 0);
  preflash::net_set_address_for_test(false);
  const int client = client_to(port);
  ASSERT_GE(client, 0);

  fd_set read_set;
  FD_ZERO(&read_set);
  FD_SET(fd, &read_set);
  timeval timeout{0, 200 * 1000};
  const auto started = std::chrono::steady_clock::now();
  EXPECT_EQ(select(fd + 1, &read_set, nullptr, nullptr, &timeout), 0);
  EXPECT_GE(std::chrono::steady_clock::now() - started, 150ms);
  EXPECT_FALSE(FD_ISSET(fd, &read_set));
  (close)(client);
  close(fd);
}

TEST_F(ServerSockets, SelectStillReportsAConnectionWithWiFiOn) {
  const int port = free_port();
  const sockaddr_in a = any_v4(port);
  const int fd = firmware_listener(reinterpret_cast<const sockaddr*>(&a), sizeof a);
  ASSERT_GE(fd, 0);
  const int client = client_to(port);
  fd_set read_set;
  FD_ZERO(&read_set);
  FD_SET(fd, &read_set);
  timeval timeout{1, 0};
  EXPECT_EQ(select(fd + 1, &read_set, nullptr, nullptr, &timeout), 1);
  EXPECT_TRUE(FD_ISSET(fd, &read_set));
  (close)(client);
  close(fd);
}

TEST_F(ServerSockets, AcceptedConnectionsAreCutWhenWiFiDrops) {
  const int port = free_port();
  const sockaddr_in a = any_v4(port);
  const int fd = firmware_listener(reinterpret_cast<const sockaddr*>(&a), sizeof a);
  ASSERT_GE(fd, 0);
  const int client = client_to(port);
  const int conn = accept(fd, nullptr, nullptr);
  ASSERT_GE(conn, 0);
  preflash::net_set_address_for_test(false);
  char c = 0;
  EXPECT_EQ(recv(conn, &c, 1, 0), -1);
  EXPECT_EQ(errno, ECONNABORTED);
  close(conn);
  (close)(client);
  close(fd);
}

TEST_F(ServerSockets, AcceptedConnectionsOutliveTheInternet) {
  const int port = free_port();
  const sockaddr_in a = any_v4(port);
  const int fd = firmware_listener(reinterpret_cast<const sockaddr*>(&a), sizeof a);
  ASSERT_GE(fd, 0);
  const int client = client_to(port);
  const int conn = accept(fd, nullptr, nullptr);
  ASSERT_GE(conn, 0);
  // A peer that looks public, as one reaching the board through a forwarded port would.
  preflash::sockets_set_peer_for_test(conn, "8.8.8.8");
  preflash::net_set_online(false);
  ASSERT_EQ((send)(client, "x", 1, 0), 1);
  char c = 0;
  EXPECT_EQ(recv(conn, &c, 1, 0), 1);
  close(conn);
  (close)(client);
  close(fd);
}

TEST_F(ServerSockets, TheLwipNamesAreTheSameCalls) {
  const int port = free_port();
  const sockaddr_in a = any_v4(port);
  const int fd = lwip_socket(AF_INET, SOCK_STREAM, 0);
  ASSERT_EQ(lwip_bind(fd, reinterpret_cast<const sockaddr*>(&a), sizeof a), 0);
  ASSERT_EQ(lwip_listen(fd, 1), 0);
  sockaddr_in seen{};
  socklen_t length = sizeof seen;
  ASSERT_EQ(lwip_getsockname(fd, reinterpret_cast<sockaddr*>(&seen), &length), 0);
  EXPECT_EQ(ntohs(seen.sin_port), port);
  const int client = client_to(port);
  fd_set read_set;
  FD_ZERO(&read_set);
  FD_SET(fd, &read_set);
  timeval timeout{1, 0};
  EXPECT_EQ(lwip_select(fd + 1, &read_set, nullptr, nullptr, &timeout), 1);
  const int conn = lwip_accept(fd, nullptr, nullptr);
  EXPECT_GE(conn, 0);
  lwip_close(conn);
  (close)(client);
  lwip_close(fd);
}

// The header's bind mustn't take std::bind's name from C++ firmware.
TEST(ServerSocketNames, StdBindStillBinds) {
  auto add = [](int x, int y) { return x + y; };
  auto add_two = std::bind(add, std::placeholders::_1, 2);
  EXPECT_EQ(add_two(3), 5);
  using namespace std;
  auto add_three = bind(add, placeholders::_1, 3);
  EXPECT_EQ(add_three(3), 6);
}
