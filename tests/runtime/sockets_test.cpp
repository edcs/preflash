// Firmware's lwIP sockets, which run on the computer's own. Everything firmware calls here
// goes through the header's names; the test's own server steps around them with (name)(...),
// which no function-like macro touches.
#include "lwip/sockets.h"
#include "lwip/netdb.h"

#include <gtest/gtest.h>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>

#include <atomic>
#include <chrono>
#include <cerrno>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "preflash/net.h"
#include "preflash/trace.h"

using namespace std::chrono_literals;

namespace {

// For the test's own sends, which step around the header.
#ifdef MSG_NOSIGNAL
constexpr int kNoSignal = MSG_NOSIGNAL;
#else
constexpr int kNoSignal = 0;
#endif

// One connection at a time on 127.0.0.1, handled as the test asks.
class Server {
 public:
  enum class Mode { Echo, Silent, HangUp };

  explicit Server(Mode mode) : mode_(mode) {
    listener_ = (socket)(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    EXPECT_EQ(::bind(listener_, reinterpret_cast<sockaddr*>(&a), sizeof a), 0);
    EXPECT_EQ(::listen(listener_, 4), 0);
    socklen_t length = sizeof a;
    ::getsockname(listener_, reinterpret_cast<sockaddr*>(&a), &length);
    port_ = ntohs(a.sin_port);
    thread_ = std::thread([this] { run(); });
  }

  ~Server() {
    stop_ = true;
    thread_.join();
    (close)(listener_);
  }

  int port() const { return port_; }
  std::string port_text() const { return std::to_string(port_); }

 private:
  bool readable(int fd) {
    pollfd p{fd, POLLIN, 0};
    return ::poll(&p, 1, 20) > 0;
  }

  void run() {
    while (!stop_) {
      if (!readable(listener_)) continue;
      const int fd = ::accept(listener_, nullptr, nullptr);
      if (fd < 0) continue;
#ifdef SO_NOSIGPIPE
      const int on = 1;
      (setsockopt)(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
#endif
      if (mode_ != Mode::HangUp) serve(fd);
      (close)(fd);
    }
  }

  // Until the client goes or the test ends.
  void serve(int fd) {
    char buffer[256];
    while (!stop_) {
      if (!readable(fd)) continue;
      const ssize_t n = (recv)(fd, buffer, sizeof buffer, 0);
      if (n <= 0) return;
      if (mode_ == Mode::Echo) (send)(fd, buffer, static_cast<size_t>(n), kNoSignal);
    }
  }

  Mode mode_;
  int listener_ = -1;
  int port_ = 0;
  std::atomic<bool> stop_{false};
  std::thread thread_;
};

sockaddr_in loopback(int port) {
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(static_cast<uint16_t>(port));
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  return a;
}

sockaddr_in public_address() {
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(9);
  inet_pton(AF_INET, "203.0.113.1", &a.sin_addr);
  return a;
}

// A firmware socket connected to the server, or -1.
int connect_to(const Server& server) {
  const int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  const sockaddr_in a = loopback(server.port());
  if (connect(fd, reinterpret_cast<const sockaddr*>(&a), sizeof a) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

// Net records from the trace, as "op|data".
class NetTrace {
 public:
  NetTrace() {
    id_ = preflash::trace::subscribe([this](const preflash::trace::Record& r) {
      if (r.stream != preflash::trace::Stream::Net || std::string(r.subject) != "socket") return;
      std::lock_guard<std::mutex> lock(mutex_);
      rows_ += std::string(r.op) + "|" + r.data + (r.injected ? "|injected" : "") + "\n";
    });
  }
  ~NetTrace() { preflash::trace::unsubscribe(id_); }

  bool saw(const std::string& row) {
    for (int tries = 0; tries < 200; ++tries) {
      {
        std::lock_guard<std::mutex> lock(mutex_);
        if (rows_.find(row + "\n") != std::string::npos) return true;
      }
      std::this_thread::sleep_for(5ms);
    }
    return false;
  }
  std::string rows() {
    std::lock_guard<std::mutex> lock(mutex_);
    return rows_;
  }

 private:
  std::mutex mutex_;
  std::string rows_;
  int id_ = 0;
};

class Sockets : public testing::Test {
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

TEST_F(Sockets, ConnectsSendsAndReceivesOverLoopback) {
  Server server(Server::Mode::Echo);
  addrinfo hints{};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* found = nullptr;
  ASSERT_EQ(getaddrinfo("127.0.0.1", server.port_text().c_str(), &hints, &found), 0);
  ASSERT_NE(found, nullptr);

  const int fd = socket(found->ai_family, found->ai_socktype, found->ai_protocol);
  ASSERT_GE(fd, 0);
  const int size = 8192;
  EXPECT_EQ(setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof size), 0);
  int got = 0;
  socklen_t got_length = sizeof got;
  EXPECT_EQ(getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &got, &got_length), 0);
  EXPECT_GT(got, 0);
  ASSERT_EQ(connect(fd, found->ai_addr, found->ai_addrlen), 0) << std::strerror(errno);
  freeaddrinfo(found);

  ASSERT_EQ(send(fd, "hello", 5, 0), 5);
  char buffer[16] = {};
  size_t have = 0;
  while (have < 5) {
    const ssize_t n = recv(fd, buffer + have, sizeof buffer - have, 0);
    ASSERT_GT(n, 0);
    have += static_cast<size_t>(n);
  }
  EXPECT_EQ(std::string(buffer, have), "hello");

  // A receive timeout lets an idle recv give up, as on the device.
  timeval timeout{0, 100 * 1000};
  ASSERT_EQ(setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout), 0);
  errno = 0;
  EXPECT_EQ(recv(fd, buffer, sizeof buffer, 0), -1);
  EXPECT_TRUE(errno == EAGAIN || errno == EWOULDBLOCK) << std::strerror(errno);

  EXPECT_EQ(shutdown(fd, SHUT_WR), 0);
  EXPECT_EQ(close(fd), 0);
}

TEST_F(Sockets, TheLwipNamesAreTheSameCalls) {
  Server server(Server::Mode::Echo);
  addrinfo* found = nullptr;
  ASSERT_EQ(lwip_getaddrinfo("127.0.0.1", server.port_text().c_str(), nullptr, &found), 0);
  lwip_freeaddrinfo(found);
  const int fd = lwip_socket(AF_INET, SOCK_STREAM, 0);
  ASSERT_GE(fd, 0);
  const int on = 1;
  EXPECT_EQ(lwip_setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on), 0);
  int value = 0;
  socklen_t length = sizeof value;
  EXPECT_EQ(lwip_getsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &value, &length), 0);
  const sockaddr_in a = loopback(server.port());
  ASSERT_EQ(lwip_connect(fd, reinterpret_cast<const sockaddr*>(&a), sizeof a), 0);
  ASSERT_EQ(lwip_send(fd, "x", 1, 0), 1);
  char c = 0;
  ASSERT_EQ(lwip_recv(fd, &c, 1, 0), 1);
  EXPECT_EQ(c, 'x');
  EXPECT_EQ(lwip_shutdown(fd, SHUT_RDWR), 0);
  EXPECT_EQ(lwip_close(fd), 0);
}

TEST_F(Sockets, NoAddressRefusesConnectWithHostUnreachable) {
  Server server(Server::Mode::Echo);
  NetTrace trace;
  preflash::net_set_address_for_test(false);
  const int fd = socket(AF_INET, SOCK_STREAM, 0);
  ASSERT_GE(fd, 0);
  const sockaddr_in a = loopback(server.port());
  errno = 0;
  EXPECT_EQ(connect(fd, reinterpret_cast<const sockaddr*>(&a), sizeof a), -1);
  EXPECT_EQ(errno, EHOSTUNREACH);
  EXPECT_TRUE(trace.saw("connect|127.0.0.1:" + server.port_text() + " no Wi-Fi (injected)|injected"))
      << trace.rows();
  close(fd);
}

TEST_F(Sockets, NoAddressFailsGetaddrinfoForAName) {
  preflash::net_set_address_for_test(false);
  addrinfo* found = nullptr;
  EXPECT_EQ(getaddrinfo("localhost", "80", nullptr, &found), EAI_FAIL);
  EXPECT_EQ(found, nullptr);
}

TEST_F(Sockets, NoAddressStillResolvesANumericHost) {
  preflash::net_set_address_for_test(false);
  addrinfo* found = nullptr;
  ASSERT_EQ(getaddrinfo("127.0.0.1", "80", nullptr, &found), 0);
  ASSERT_NE(found, nullptr);
  freeaddrinfo(found);
}

TEST_F(Sockets, OfflineRefusesAPublicAddressButNotALocalOne) {
  Server server(Server::Mode::Echo);
  NetTrace trace;
  preflash::net_set_online(false);
  const int fd = socket(AF_INET, SOCK_STREAM, 0);
  ASSERT_GE(fd, 0);
  const sockaddr_in remote = public_address();
  errno = 0;
  EXPECT_EQ(connect(fd, reinterpret_cast<const sockaddr*>(&remote), sizeof remote), -1);
  EXPECT_EQ(errno, ENETUNREACH);
  EXPECT_TRUE(trace.saw("connect|203.0.113.1:9 offline (injected)|injected")) << trace.rows();
  close(fd);

  const int local = connect_to(server);
  ASSERT_GE(local, 0);
  EXPECT_TRUE(trace.saw("connect|127.0.0.1:" + server.port_text())) << trace.rows();
  close(local);

  // A public literal still resolves offline, as in lwIP. The connect is what fails.
  addrinfo hints{};
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* found = nullptr;
  ASSERT_EQ(getaddrinfo("203.0.113.1", "80", &hints, &found), 0);
  ASSERT_NE(found, nullptr);
  const int again = socket(found->ai_family, found->ai_socktype, 0);
  ASSERT_GE(again, 0);
  errno = 0;
  EXPECT_EQ(connect(again, found->ai_addr, found->ai_addrlen), -1);
  EXPECT_EQ(errno, ENETUNREACH);
  close(again);
  freeaddrinfo(found);
}

TEST_F(Sockets, AConnectTooShortForItsFamilyIsRefused) {
  const int fd = socket(AF_INET, SOCK_STREAM, 0);
  ASSERT_GE(fd, 0);
  const sockaddr_in a = loopback(9);
  errno = 0;
  EXPECT_EQ(connect(fd, reinterpret_cast<const sockaddr*>(&a), 4), -1);
  EXPECT_EQ(errno, EINVAL);
  close(fd);
}

TEST_F(Sockets, OfflineLocalhostByNameResolves) {
  preflash::net_set_online(false);
  addrinfo hints{};
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* found = nullptr;
  ASSERT_EQ(getaddrinfo("localhost", "80", &hints, &found), 0);
  ASSERT_NE(found, nullptr);
  for (addrinfo* a = found; a; a = a->ai_next) EXPECT_TRUE(preflash::is_local_address(a->ai_addr));
  freeaddrinfo(found);
}

TEST_F(Sockets, LinkDownWakesABlockedRecvWithConnectionAborted) {
  Server server(Server::Mode::Silent);
  NetTrace trace;
  const int fd = connect_to(server);
  ASSERT_GE(fd, 0);
  std::atomic<bool> done{false};
  ssize_t result = 0;
  int error = 0;
  std::thread reader([&] {
    char c;
    result = recv(fd, &c, 1, 0);
    error = errno;
    done = true;
  });
  std::this_thread::sleep_for(50ms);  // let it block; it passes either way
  preflash::net_set_address_for_test(false);
  for (int tries = 0; tries < 100 && !done; ++tries) std::this_thread::sleep_for(10ms);
  EXPECT_TRUE(done.load());
  if (!done) shutdown(fd, SHUT_RDWR);
  reader.join();
  EXPECT_EQ(result, -1);
  EXPECT_EQ(error, ECONNABORTED);

  errno = 0;
  EXPECT_EQ(send(fd, "x", 1, 0), -1);
  EXPECT_EQ(errno, ECONNABORTED);
  EXPECT_TRUE(trace.saw("cut|127.0.0.1:" + server.port_text() + " (injected)|injected")) << trace.rows();
  close(fd);
}

TEST_F(Sockets, GoingOfflineCutsOnlyPublicPeers) {
  Server server(Server::Mode::Echo);
  const int local = connect_to(server);
  ASSERT_GE(local, 0);
  const int remote = connect_to(server);
  ASSERT_GE(remote, 0);
  preflash::sockets_set_peer_for_test(remote, "203.0.113.1");

  preflash::net_set_online(false);

  ASSERT_EQ(send(local, "y", 1, 0), 1);
  char c = 0;
  ASSERT_EQ(recv(local, &c, 1, 0), 1);
  EXPECT_EQ(c, 'y');

  errno = 0;
  EXPECT_EQ(recv(remote, &c, 1, 0), -1);
  EXPECT_EQ(errno, ECONNABORTED);
  close(local);
  close(remote);
}

namespace {

// Opens pairs until one takes the number given, as other threads may take it first. Closes
// the rest. False if none did.
bool reuse(int fd, int (*open_pair)(int (&)[2]), int (&taken)[2]) {
  std::vector<int> others;
  bool found = false;
  for (int tries = 0; tries < 64 && !found; ++tries) {
    int ends[2] = {-1, -1};
    if (open_pair(ends) != 0) break;
    if (ends[0] == fd || ends[1] == fd) {
      taken[0] = ends[0];
      taken[1] = ends[1];
      found = true;
    } else {
      others.push_back(ends[0]);
      others.push_back(ends[1]);
    }
  }
  for (int other : others) (close)(other);
  return found;
}

int open_pipe(int (&ends)[2]) { return ::pipe(ends); }
int open_socketpair(int (&ends)[2]) { return ::socketpair(AF_UNIX, SOCK_STREAM, 0, ends); }

}  // namespace

TEST_F(Sockets, AReusedFdIsNotCut) {
  const int fd = socket(AF_INET, SOCK_STREAM, 0);
  ASSERT_GE(fd, 0);
  preflash::sockets_set_peer_for_test(fd, "203.0.113.1");
  ASSERT_EQ(close(fd), 0);
  int ends[2] = {-1, -1};
  ASSERT_TRUE(reuse(fd, open_pipe, ends));
  preflash::net_set_address_for_test(false);
  ASSERT_EQ(::write(ends[1], "z", 1), 1);
  char c = 0;
  ASSERT_EQ(::read(ends[0], &c, 1), 1);
  EXPECT_EQ(c, 'z');
  (close)(ends[0]);
  (close)(ends[1]);
}

// A socket closed behind the wrapper's back, its number then taken by another socket: the
// cut sees the new one isn't the one it recorded and leaves it alone.
TEST_F(Sockets, AnFdClosedAroundTheWrapperAndReusedIsNotCut) {
  const int fd = socket(AF_INET, SOCK_STREAM, 0);
  ASSERT_GE(fd, 0);
  preflash::sockets_set_peer_for_test(fd, "203.0.113.1");
  struct stat before{};
  ASSERT_EQ(::fstat(fd, &before), 0);
  (close)(fd);
  int pair[2] = {-1, -1};
  ASSERT_TRUE(reuse(fd, open_socketpair, pair));
  struct stat after{};
  ASSERT_EQ(::fstat(fd, &after), 0);
  if (before.st_dev == after.st_dev && before.st_ino == after.st_ino) {
    (close)(pair[0]);
    (close)(pair[1]);
    GTEST_SKIP() << "this system gives sockets no inode numbers to tell them apart";
  }
  preflash::net_set_address_for_test(false);
  ASSERT_EQ((send)(pair[0], "q", 1, kNoSignal), 1);
  char c = 0;
  ASSERT_EQ((recv)(pair[1], &c, 1, 0), 1);
  EXPECT_EQ(c, 'q');
  (close)(pair[0]);
  (close)(pair[1]);
}

TEST_F(Sockets, ASocketMadeElsewhereStillFollowsTheRouteRule) {
  Server server(Server::Mode::Echo);
  preflash::net_set_address_for_test(false);
  const int fd = (socket)(AF_INET, SOCK_STREAM, 0);  // the host's own, not tracked
  ASSERT_GE(fd, 0);
  const sockaddr_in a = loopback(server.port());
  errno = 0;
  EXPECT_EQ(connect(fd, reinterpret_cast<const sockaddr*>(&a), sizeof a), -1);
  EXPECT_EQ(errno, EHOSTUNREACH);
  (close)(fd);
}

TEST_F(Sockets, LookupWithNowhereToPutTheResultFails) {
  EXPECT_EQ(getaddrinfo("127.0.0.1", "80", nullptr, nullptr), EAI_FAIL);
}

TEST_F(Sockets, UntrackedFdsPassThrough) {
  int ends[2] = {-1, -1};
  ASSERT_EQ(::pipe(ends), 0);
  EXPECT_EQ(close(ends[0]), 0);
  EXPECT_EQ(close(ends[1]), 0);
  errno = 0;
  EXPECT_EQ(::write(ends[1], "z", 1), -1);
  EXPECT_EQ(errno, EBADF);
}

TEST_F(Sockets, APeerThatHangsUpDoesNotRaiseSigpipe) {
  // The default action, so a SIGPIPE would end the test process.
  struct sigaction before{};
  struct sigaction fallback{};
  fallback.sa_handler = SIG_DFL;
  sigemptyset(&fallback.sa_mask);
  ASSERT_EQ(sigaction(SIGPIPE, &fallback, &before), 0);

  Server server(Server::Mode::HangUp);
  const int fd = connect_to(server);
  ASSERT_GE(fd, 0);
  ssize_t sent = 0;
  for (int tries = 0; tries < 200 && sent >= 0; ++tries) {
    sent = send(fd, "data", 4, 0);
    std::this_thread::sleep_for(5ms);
  }
  int error = errno;
  // The first failure may be the reset; the sends after it are the ones that raise SIGPIPE.
  for (int more = 0; more < 3 && sent == -1; ++more) {
    sent = send(fd, "data", 4, 0);
    error = errno;
  }
  sigaction(SIGPIPE, &before, nullptr);
  EXPECT_EQ(sent, -1);
  EXPECT_TRUE(error == EPIPE || error == ECONNRESET) << std::strerror(error);
  close(fd);
}
