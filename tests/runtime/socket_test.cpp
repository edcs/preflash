#include <gtest/gtest.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "bsp/audio.h"

// Firmware's socket calls, named directly: lwip/sockets.h would rename this file's own.
extern "C" {
int preflash_lwip_socket(int domain, int type, int protocol);
int preflash_lwip_bind(int fd, const struct sockaddr* address, socklen_t length);
int preflash_lwip_listen(int fd, int backlog);
int preflash_lwip_close(int fd);
}
#include "fake_clock.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "host/window.h"
#include "preflash/audio.h"
#include "preflash/net.h"
#include "preflash/platform.h"
#include "preflash/board.h"
#include "preflash/buttons.h"
#include "preflash/bus.h"
#include "preflash/control.h"
#include "preflash/hardware.h"
#include "preflash/panel.h"
#include "preflash/socket.h"
#include "preflash/touch.h"
#include "preflash/trace.h"

using nlohmann::json;
namespace fs = std::filesystem;

namespace {

std::string socket_path(const char* name) {
  // Short, because a socket's path has to fit in 104 bytes.
  return "/tmp/pf" + std::to_string(getpid()) + name + ".sock";
}

sockaddr_un address_of(const std::string& path) {
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  std::strncpy(addr.sun_path, path.c_str(), sizeof addr.sun_path - 1);
  return addr;
}

int connect_to(const std::string& path) {
  const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
  const sockaddr_un addr = address_of(path);
  if (connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof addr) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

int listen_on(const std::string& path) {
  const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
  const sockaddr_un addr = address_of(path);
  EXPECT_EQ(bind(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof addr), 0);
  EXPECT_EQ(listen(fd, 4), 0);
  return fd;
}

class Client {
 public:
  explicit Client(const std::string& path) : fd_(connect_to(path)) {
    EXPECT_GE(fd_, 0);
    timeval wait = {5, 0};
    setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof wait);
    preflash::platform::ignore_hang_ups(fd_);
  }
  ~Client() {
    if (fd_ >= 0) close(fd_);
  }

  // Stops early if the server hangs up.
  void send_raw(const std::string& text) {
    size_t sent = 0;
    while (sent < text.size()) {
      const ssize_t wrote =
          preflash::platform::send_some(fd_, text.data() + sent, text.size() - sent);
      if (wrote <= 0) return;
      sent += static_cast<size_t>(wrote);
    }
  }

  json read_line() {
    for (;;) {
      const size_t end = buffer_.find('\n');
      if (end != std::string::npos) {
        const std::string line = buffer_.substr(0, end);
        buffer_.erase(0, end + 1);
        return json::parse(line);
      }
      char chunk[65536];
      const ssize_t got = read(fd_, chunk, sizeof chunk);
      if (got <= 0) return json();
      buffer_.append(chunk, static_cast<size_t>(got));
    }
  }

  json call(json request) {
    request["id"] = ++id_;
    send_raw(request.dump() + "\n");
    json reply = read_line();
    EXPECT_EQ(reply["id"], id_);
    return reply;
  }

 private:
  int fd_;
  int id_ = 0;
  std::string buffer_;
};

}  // namespace

// Runs before the suite below, whose server keeps the socket for the rest of the process.
TEST(SocketClaim, NeedsNoSocketWithoutTheVariable) {
  unsetenv("PREFLASH_SOCKET");
  std::string error;
  EXPECT_TRUE(preflash::socket::claim(&error)) << error;
}

TEST(SocketClaim, ClearsAStaleSocketAndKeepsItPrivate) {
  const std::string path = socket_path("stale");
  close(listen_on(path));
  ASSERT_TRUE(fs::exists(path));
  setenv("PREFLASH_SOCKET", path.c_str(), 1);

  std::string error;
  EXPECT_TRUE(preflash::socket::claim(&error)) << error;
  struct stat info {};
  ASSERT_EQ(stat(path.c_str(), &info), 0);
  EXPECT_TRUE(S_ISSOCK(info.st_mode));
  EXPECT_EQ(info.st_mode & 0777, 0600u);
  const int fd = connect_to(path);
  EXPECT_GE(fd, 0);
  close(fd);
  fs::remove(path);
}

TEST(SocketClaim, RefusesASocketALiveAppAnswersOn) {
  const std::string path = socket_path("live");
  const int server = listen_on(path);
  std::thread live([server] {
    const int client = accept(server, nullptr, nullptr);
    char buffer[256];
    ASSERT_GT(read(client, buffer, sizeof buffer), 0);
    const std::string reply = R"({"id":1,"ok":true,"project":"other-project","pid":4242})"
                              "\n";
    write(client, reply.data(), reply.size());
    close(client);
  });
  setenv("PREFLASH_SOCKET", path.c_str(), 1);

  std::string error;
  EXPECT_FALSE(preflash::socket::claim(&error));
  live.join();
  EXPECT_NE(error.find("other-project"), std::string::npos) << error;
  EXPECT_NE(error.find("4242"), std::string::npos) << error;
  EXPECT_TRUE(fs::exists(path));
  close(server);
  fs::remove(path);
}

// Two apps starting together must not both find the socket stale, so one waits its turn.
TEST(SocketClaim, WaitsForAnotherClaimToFinish) {
  const std::string path = socket_path("turn");
  const std::string lock_path = path + ".lock";
  const int lock = open(lock_path.c_str(), O_CREAT | O_RDWR, 0600);
  ASSERT_GE(lock, 0);
  ASSERT_EQ(flock(lock, LOCK_EX), 0);
  setenv("PREFLASH_SOCKET", path.c_str(), 1);

  std::atomic<bool> claimed{false};
  std::thread claimer([&] {
    std::string error;
    EXPECT_TRUE(preflash::socket::claim(&error)) << error;
    claimed = true;
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  EXPECT_FALSE(claimed);
  flock(lock, LOCK_UN);
  claimer.join();
  EXPECT_TRUE(claimed);
  close(lock);
  fs::remove(path);
  fs::remove(lock_path);
}

// A holder whose answer is malformed still holds the socket, and mustn't stop startup.
TEST(SocketClaim, ToleratesAHolderAnsweringWithBadTypes) {
  const std::string path = socket_path("types");
  const int server = listen_on(path);
  std::thread live([server] {
    const int client = accept(server, nullptr, nullptr);
    char buffer[256];
    ASSERT_GT(read(client, buffer, sizeof buffer), 0);
    const std::string reply = R"({"id":1,"ok":true,"project":7,"pid":"seven"})"
                              "\n";
    write(client, reply.data(), reply.size());
    close(client);
  });
  setenv("PREFLASH_SOCKET", path.c_str(), 1);

  std::string error;
  EXPECT_FALSE(preflash::socket::claim(&error));
  live.join();
  EXPECT_NE(error.find("another app"), std::string::npos) << error;
  close(server);
  fs::remove(path);
}

// Whatever holds the socket without answering is named, so a stuck holder can be found.
TEST(SocketClaim, NamesTheProcessOfAHolderThatWontSayWhoItIs) {
  const std::string path = socket_path("mute");
  const int server = listen_on(path);
  std::thread live([server] {
    const int client = accept(server, nullptr, nullptr);
    char buffer[256];
    read(client, buffer, sizeof buffer);
    write(client, "\n", 1);
    close(client);
  });
  setenv("PREFLASH_SOCKET", path.c_str(), 1);

  std::string error;
  EXPECT_FALSE(preflash::socket::claim(&error));
  live.join();
  EXPECT_NE(error.find("another app (pid " + std::to_string(getpid()) + ", runtime_tests)"),
            std::string::npos)
      << error;
  close(server);
  fs::remove(path);
}

TEST(SocketClaim, GivesATricklingHolderOneDeadlineInAll) {
  const std::string path = socket_path("slow");
  const int server = listen_on(path);
  std::atomic<bool> done{false};
  std::thread live([&] {
    const int client = accept(server, nullptr, nullptr);
    // claim hangs up at its deadline, before done is set, and a write after that would raise
    // SIGPIPE at the process.
    preflash::platform::ignore_hang_ups(client);
    while (!done) {
      if (preflash::platform::send_some(client, "x", 1) != 1) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    close(client);
  });
  setenv("PREFLASH_SOCKET", path.c_str(), 1);

  const auto start = std::chrono::steady_clock::now();
  std::string error;
  EXPECT_FALSE(preflash::socket::claim(&error));
  const auto took = std::chrono::steady_clock::now() - start;
  done = true;
  live.join();
  EXPECT_LT(took, std::chrono::seconds(3));
  close(server);
  fs::remove(path);
}

TEST(SocketClaim, LeavesAFileThatIsNotASocket) {
  const std::string path = socket_path("file");
  std::ofstream(path) << "keep me";
  setenv("PREFLASH_SOCKET", path.c_str(), 1);

  std::string error;
  EXPECT_FALSE(preflash::socket::claim(&error));
  EXPECT_NE(error.find(path), std::string::npos) << error;
  EXPECT_TRUE(fs::exists(path));
  fs::remove(path);
}

TEST(SocketClaim, WontFollowASymlinkAtTheLock) {
  const std::string path = socket_path("sym");
  const std::string lock = path + ".lock";
  const std::string target = path + ".target";
  unlink(path.c_str());
  unlink(lock.c_str());
  unlink(target.c_str());
  ASSERT_EQ(symlink(target.c_str(), lock.c_str()), 0);
  setenv("PREFLASH_SOCKET", path.c_str(), 1);
  std::string error;
  EXPECT_FALSE(preflash::socket::claim(&error));
  EXPECT_NE(error.find("couldn't lock"), std::string::npos) << error;
  EXPECT_FALSE(fs::exists(target));
  unsetenv("PREFLASH_SOCKET");
  unlink(lock.c_str());
}

TEST(SocketClaim, SaysWhenThePathIsTooLong) {
  const std::string path = "/tmp/" + std::string(200, 'x');
  setenv("PREFLASH_SOCKET", path.c_str(), 1);
  std::string error;
  EXPECT_FALSE(preflash::socket::claim(&error));
  EXPECT_NE(error.find("too long"), std::string::npos) << error;
}

class SocketServe : public testing::Test {
 protected:
  static void SetUpTestSuite() {
    path_ = new std::string(socket_path("serve"));
    // No process-wide ignore: the server has to keep a hung-up client from ending the app
    // itself, as it must before serial::start has run.
    ASSERT_NE(signal(SIGPIPE, SIG_DFL), SIG_ERR);
    setenv("PREFLASH_SOCKET", path_->c_str(), 1);
    setenv("PREFLASH_PROJECT", "demo", 1);
    std::string error;
    ASSERT_TRUE(preflash::socket::claim(&error)) << error;
    ASSERT_TRUE(preflash::socket::serve());
  }
  static void TearDownTestSuite() { fs::remove(*path_); }

  static const std::string& path() { return *path_; }

 private:
  static inline std::string* path_ = nullptr;
};

TEST_F(SocketServe, HelloGivesTheProtocolAndProject) {
  Client client(path());
  const json reply = client.call({{"op", "hello"}});
  EXPECT_EQ(reply["ok"], true);
  EXPECT_EQ(reply["protocol"], 1);
  EXPECT_EQ(reply["project"], "demo");
  EXPECT_EQ(reply["board"], "Test");
  EXPECT_EQ(reply["pid"], getpid());
}

TEST_F(SocketServe, StatusDescribesTheRunningApp) {
  Client client(path());
  const json reply = client.call({{"op", "status"}});
  EXPECT_EQ(reply["ok"], true);
  EXPECT_EQ(reply["project"], "demo");
  EXPECT_EQ(reply["board"], "Test");
  EXPECT_EQ(reply["width"], 16);
  EXPECT_EQ(reply["height"], 8);
  EXPECT_EQ(reply["pid"], getpid());
  EXPECT_TRUE(reply["uptime_ms"].is_number_integer());
  EXPECT_TRUE(reply["backlight"].is_number_integer());
  EXPECT_TRUE(reply["rotation"].is_number_integer());
  EXPECT_EQ(reply["board_rotation"], preflash::hardware::rotation());
  EXPECT_TRUE(reply["frames"].is_number_integer());
  EXPECT_TRUE(reply["fps"].is_number_integer());
  EXPECT_EQ(reply["wifi"], "off");
}

TEST_F(SocketServe, StatusListsTheFirmwaresWebPorts) {
  Client client(path());
  EXPECT_EQ(client.call({{"op", "status"}})["web_ports"], json::array());
  preflash::net_set_address_for_test(true);
  const int fd = preflash_lwip_socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  ASSERT_EQ(preflash_lwip_bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a), 0);
  socklen_t length = sizeof a;
  ::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &length);
  const int port = ntohs(a.sin_port);
  preflash_lwip_close(fd);  // a port that was free a moment ago

  const int listener = preflash_lwip_socket(AF_INET, SOCK_STREAM, 0);
  a.sin_port = htons(static_cast<uint16_t>(port));
  ASSERT_EQ(preflash_lwip_bind(listener, reinterpret_cast<sockaddr*>(&a), sizeof a), 0);
  ASSERT_EQ(preflash_lwip_listen(listener, 1), 0);
  EXPECT_EQ(client.call({{"op", "status"}})["web_ports"],
            json::array({{{"firmware", port}, {"host", port}}}));
  preflash_lwip_close(listener);
  preflash::net_set_address_for_test(false);
}

TEST_F(SocketServe, AnUnknownOpNamesTheOp) {
  Client client(path());
  const json reply = client.call({{"op", "nonesuch"}});
  EXPECT_EQ(reply["ok"], false);
  EXPECT_NE(reply["error"].get<std::string>().find("nonesuch"), std::string::npos);
}

TEST_F(SocketServe, ARequestWithNoOpIsAnError) {
  Client client(path());
  const json reply = client.call(json::object());
  EXPECT_EQ(reply["ok"], false);
}

TEST_F(SocketServe, BadJsonGetsAnErrorAndTheConnectionCarriesOn) {
  Client client(path());
  client.send_raw("this isn't json\n");
  const json reply = client.read_line();
  EXPECT_EQ(reply["ok"], false);
  EXPECT_TRUE(reply["id"].is_null());
  EXPECT_EQ(client.call({{"op", "hello"}})["ok"], true);
}

TEST_F(SocketServe, ALineTooLongToBeARequestEndsTheConnection) {
  Client client(path());
  client.send_raw(std::string(2 * 1024 * 1024, 'x'));
  EXPECT_EQ(client.read_line()["ok"], false);
  EXPECT_TRUE(client.read_line().is_null());
}

TEST_F(SocketServe, SendReachesTheConsoleQueue) {
  static std::atomic<int> seen{0};
  preflash::add_control("socket_note", [](std::vector<std::string> args) {
    seen = args.size() == 1 && args[0] == "hello" ? 1 : 2;
  });
  ASSERT_TRUE(preflash::start_console_reader());
  Client client(path());
  EXPECT_EQ(client.call({{"op", "send"}, {"line", "@sim socket_note hello"}})["ok"], true);
  for (int i = 0; i < 500 && seen == 0; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  EXPECT_EQ(seen, 1);
}

TEST_F(SocketServe, AFullConsoleQueueIsAnError) {
  ASSERT_TRUE(preflash::start_console_reader());
  // The first line holds the queue up until the test is done.
  static std::atomic<bool> let_go{false};
  preflash::add_control("socket_padding", [](std::vector<std::string>) {
    while (!let_go) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  });
  Client client(path());
  bool refused = false;
  const std::string padding = "@sim socket_padding " + std::string(200 * 1000, 'x');
  for (int i = 0; i < 100 && !refused; ++i) {
    const json reply = client.call({{"op", "send"}, {"line", padding}});
    refused = reply["ok"] == false;
    if (refused) EXPECT_NE(reply["error"].get<std::string>().find("full"), std::string::npos);
  }
  let_go = true;
  EXPECT_TRUE(refused);
}

TEST_F(SocketServe, SendNeedsOneLine) {
  Client client(path());
  EXPECT_EQ(client.call({{"op", "send"}})["ok"], false);
  EXPECT_EQ(client.call({{"op", "send"}, {"line", 7}})["ok"], false);
  EXPECT_EQ(client.call({{"op", "send"}, {"line", "one\ntwo"}})["ok"], false);
}

// Replies are never dropped, so a client that sends and never reads gets cut off, and what
// it had already sent after the limit doesn't run. An id comes back as given, which makes
// each reply as long as its request.
TEST_F(SocketServe, AClientPilingUpRepliesIsCutOffAtOnce) {
  static std::atomic<bool> ran{false};
  preflash::add_control("socket_late", [](std::vector<std::string>) { ran = true; });
  ASSERT_TRUE(preflash::start_console_reader());

  const std::string long_request =
      json({{"id", std::string(900 * 1000, 'x')}, {"op", "hello"}}).dump() + "\n";
  std::string batch;
  for (int i = 0; i < 90; ++i) batch += long_request;
  batch += json({{"id", 1}, {"op", "send"}, {"line", "@sim socket_late"}}).dump() + "\n";
  Client client(path());
  client.send_raw(batch);
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  EXPECT_FALSE(ran);
}

// macOS raises SIGPIPE for a socket at the process, so masking it on the writer's thread
// isn't enough, and this would end the whole app. Linux does so for a write without
// MSG_NOSIGNAL when the thread doesn't mask it.
TEST_F(SocketServe, AClientThatHangsUpMidReplyLeavesTheAppRunning) {
  const std::string long_request =
      json({{"id", std::string(900 * 1000, 'x')}, {"op", "hello"}}).dump() + "\n";
  {
    Client client(path());
    client.send_raw(long_request + long_request + long_request);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  Client client(path());
  EXPECT_EQ(client.call({{"op", "hello"}})["ok"], true);
}

// Copying JSON recurses, on a thread with a small stack.
TEST_F(SocketServe, ARequestNestedTooDeepIsRefused) {
  Client client(path());
  client.send_raw("{\"op\":\"hello\",\"id\":" + std::string(900 * 1000, '[') + "\n");
  EXPECT_EQ(client.read_line()["ok"], false);
  const std::string closed =
      "{\"op\":\"hello\",\"id\":" + std::string(5000, '[') + std::string(5000, ']') + "}\n";
  client.send_raw(closed);
  EXPECT_EQ(client.read_line()["ok"], false);
  EXPECT_EQ(client.call({{"op", "hello"}})["ok"], true);
}

TEST_F(SocketServe, TouchPressesAndReleases) {
  while (preflash::touch::pop()) {
  }
  Client client(path());
  EXPECT_EQ(client.call({{"op", "touch"}, {"x", 3}, {"y", 4}, {"ms", 0}})["ok"], true);
  const auto down = preflash::touch::pop();
  const auto up = preflash::touch::pop();
  ASSERT_TRUE(down && up);
  EXPECT_EQ(down->x, 3);
  EXPECT_EQ(down->y, 4);
  EXPECT_TRUE(down->down);
  EXPECT_FALSE(up->down);
}

TEST_F(SocketServe, TouchMustLandOnThePanel) {
  Client client(path());
  EXPECT_EQ(client.call({{"op", "touch"}, {"x", 16}, {"y", 0}})["ok"], false);
  EXPECT_EQ(client.call({{"op", "touch"}, {"x", 0}, {"y", -1}})["ok"], false);
  EXPECT_EQ(client.call({{"op", "touch"}, {"x", 0}, {"y", 0}, {"ms", -1}})["ok"], false);
  EXPECT_EQ(client.call({{"op", "touch"}, {"x", "0"}, {"y", 0}})["ok"], false);
  EXPECT_EQ(client.call({{"op", "touch"}, {"x", 0.5}, {"y", 0}})["ok"], false);
  EXPECT_FALSE(preflash::touch::pop());
}

TEST_F(SocketServe, PointerPressMoveAndReleaseReachTouchInOrder) {
  while (preflash::touch::pop()) {
  }
  Client client(path());
  EXPECT_EQ(client.call({{"op", "pointer"}, {"x", 10}, {"y", 4}, {"down", true}})["ok"], true);
  EXPECT_EQ(client.call({{"op", "pointer"}, {"x", 12}, {"y", 4}, {"down", true}})["ok"], true);
  EXPECT_EQ(client.call({{"op", "pointer"}, {"x", 12}, {"y", 4}, {"down", false}})["ok"], true);
  const int want[3][3] = {{10, 4, 1}, {12, 4, 1}, {12, 4, 0}};
  for (const auto& w : want) {
    const auto e = preflash::touch::pop();
    ASSERT_TRUE(e);
    EXPECT_EQ(e->x, w[0]);
    EXPECT_EQ(e->y, w[1]);
    EXPECT_EQ(e->down, w[2] == 1);
  }
  EXPECT_FALSE(preflash::touch::pop());
}

TEST_F(SocketServe, PointerOffThePanelClampsToTheEdge) {
  while (preflash::touch::pop()) {
  }
  Client client(path());
  EXPECT_EQ(client.call({{"op", "pointer"}, {"x", -5}, {"y", 9999}, {"down", true}})["ok"], true);
  const auto e = preflash::touch::pop();
  ASSERT_TRUE(e);
  EXPECT_EQ(e->x, 0);
  EXPECT_EQ(e->y, 7);  // the suite's board is 16 by 8
  EXPECT_TRUE(e->down);
}

TEST_F(SocketServe, AMissingDownIsAPointerError) {
  while (preflash::touch::pop()) {
  }
  Client client(path());
  const json reply = client.call({{"op", "pointer"}, {"x", 1}, {"y", 1}});
  EXPECT_EQ(reply["ok"], false);
  EXPECT_EQ(reply["error"], "pointer needs x, y and down");
  EXPECT_EQ(client.call({{"op", "pointer"}, {"x", "1"}, {"y", 1}, {"down", true}})["ok"], false);
  EXPECT_EQ(client.call({{"op", "pointer"}, {"x", 1}, {"y", 1}, {"down", 1}})["ok"], false);
  EXPECT_FALSE(preflash::touch::pop());
}

TEST_F(SocketServe, ASubscriberSeesFrameNumbersRise) {
  Client client(path());
  ASSERT_EQ(client.call({{"op", "subscribe"}, {"streams", {"frames"}}})["ok"], true);
  const uint16_t pixel = 0xffff;
  for (int i = 0; i < 3; ++i) {
    preflash::panel::draw(0, 0, 1, 1, &pixel);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  const uint64_t last = preflash::panel::frames_drawn();
  uint64_t seen = 0;
  int events = 0;
  for (json line = client.read_line(); line.is_object(); line = client.read_line()) {
    ASSERT_EQ(line["event"], "frame");
    const uint64_t number = line["frame"];
    EXPECT_GT(number, seen);
    seen = number;
    ++events;
    if (number == last) break;
  }
  EXPECT_EQ(seen, last);
  EXPECT_GE(events, 1);
}

TEST_F(SocketServe, AStalledSubscriberGetsOnlyTheNewestFrame) {
  Client client(path());
  // Reply lines the client doesn't read fill the socket, so the server's writer is stuck on
  // the first of them while the frames below come.
  for (int i = 0; i < 400; ++i) client.send_raw("{\"op\":\"frame\",\"id\":-1}\n");
  client.send_raw("{\"op\":\"subscribe\",\"id\":-2,\"streams\":[\"frames\"]}\n");
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  const uint16_t pixel = 0x1234;
  for (int i = 0; i < 1000; ++i) preflash::panel::draw(0, 0, 1, 1, &pixel);
  const uint64_t last = preflash::panel::frames_drawn();
  int events = 0;
  uint64_t seen = 0;
  for (json line = client.read_line(); line.is_object(); line = client.read_line()) {
    if (!line.contains("event")) continue;
    ASSERT_EQ(line["event"], "frame");
    ++events;
    seen = line["frame"];
    if (seen == last) break;
  }
  EXPECT_EQ(seen, last);
  EXPECT_LE(events, 2);
}

TEST_F(SocketServe, TheFrameReplyNamesItsFrame) {
  const uint16_t pixel = 0xffff;
  for (int i = 0; i < 5; ++i) preflash::panel::draw(0, 0, 1, 1, &pixel);
  Client client(path());
  const json reply = client.call({{"op", "frame"}});
  EXPECT_EQ(reply["ok"], true);
  EXPECT_EQ(reply["frame"], preflash::panel::frames_drawn());
}

TEST_F(SocketServe, FrameGivesThePanelAndLeavesTheWindowsCopyAlone) {
  const uint16_t pixels[2] = {0xf800, 0x07e0};
  preflash::panel::draw(0, 0, 2, 1, pixels);
  std::vector<uint8_t> seen;
  ASSERT_TRUE(preflash::panel::take_frame(&seen));
  preflash::panel::draw(0, 0, 2, 1, pixels);

  Client client(path());
  const json reply = client.call({{"op", "frame"}});
  EXPECT_EQ(reply["ok"], true);
  EXPECT_EQ(reply["width"], 16);
  EXPECT_EQ(reply["height"], 8);
  EXPECT_EQ(reply["format"], "rgb565le");
  const std::string data = reply["data"];
  EXPECT_EQ(data.size(), (16 * 8 * 2 + 2) / 3 * 4u);
  EXPECT_EQ(data.substr(0, 4), "APjg");  // the first pixel and half of the second
  EXPECT_TRUE(preflash::panel::take_frame(&seen));
}

TEST_F(SocketServe, ShotWritesAFileOrSaysWhyNot) {
  const std::string file = socket_path("shot") + ".bmp";
  Client client(path());
  EXPECT_EQ(client.call({{"op", "shot"}, {"path", file}})["ok"], true);
  EXPECT_TRUE(fs::exists(file));
  fs::remove(file);
  const json failed = client.call({{"op", "shot"}, {"path", "/nonexistent/folder/shot.bmp"}});
  EXPECT_EQ(failed["ok"], false);
  EXPECT_NE(failed["error"].get<std::string>().find("/nonexistent/folder"), std::string::npos);
  EXPECT_EQ(client.call({{"op", "shot"}})["ok"], false);
}

TEST_F(SocketServe, SubscribeKnowsOnlyItsStreams) {
  Client client(path());
  EXPECT_EQ(client.call({{"op", "subscribe"}})["ok"], false);
  const json reply = client.call({{"op", "subscribe"}, {"streams", {"nonesuch"}}});
  EXPECT_EQ(reply["ok"], false);
  EXPECT_NE(reply["error"].get<std::string>().find("nonesuch"), std::string::npos);
  EXPECT_EQ(client.call({{"op", "subscribe"}, {"streams", {"serial"}}})["ok"], true);
  // Asking twice doesn't replay twice.
  EXPECT_EQ(client.call({{"op", "subscribe"}, {"streams", {"serial"}}})["ok"], true);
  EXPECT_EQ(client.call({{"op", "subscribe"}, {"streams", {"audio"}}})["ok"], true);
  EXPECT_EQ(client.call({{"op", "subscribe"}, {"streams", {"audio"}}})["ok"], true);
}

namespace {

std::vector<int16_t> decode_samples(const std::string& text) {
  const std::string alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string bytes;
  unsigned bits = 0;
  int have = 0;
  for (const char ch : text) {
    if (ch == '=') break;
    bits = (bits << 6) | static_cast<unsigned>(alphabet.find(ch));
    have += 6;
    if (have >= 8) {
      have -= 8;
      bytes += static_cast<char>((bits >> have) & 0xff);
    }
  }
  std::vector<int16_t> samples(bytes.size() / sizeof(int16_t));
  std::memcpy(samples.data(), bytes.data(), samples.size() * sizeof(int16_t));
  return samples;
}

esp_codec_dev_sample_info_t sound_format(uint32_t rate, uint8_t channels) {
  esp_codec_dev_sample_info_t fs = {};
  fs.sample_rate = rate;
  fs.channel = channels;
  fs.bits_per_sample = 16;
  return fs;
}

}  // namespace

TEST_F(SocketServe, AudioSubscriberHearsFormatSamplesAndStop) {
  esp_codec_dev_handle_t speaker = bsp_audio_codec_speaker_init();
  esp_codec_dev_close(speaker);
  Client client(path());
  ASSERT_EQ(client.call({{"op", "subscribe"}, {"streams", {"audio"}}})["ok"], true);
  auto fs = sound_format(16000, 2);
  ASSERT_EQ(esp_codec_dev_open(speaker, &fs), ESP_CODEC_DEV_OK);
  std::vector<int16_t> pcm(320);  // 10 ms of stereo
  for (size_t i = 0; i < pcm.size(); ++i) pcm[i] = static_cast<int16_t>(i * 37 - 5000);
  ASSERT_EQ(esp_codec_dev_write(speaker, pcm.data(), static_cast<int>(pcm.size() * 2)),
            ESP_CODEC_DEV_OK);
  ASSERT_EQ(esp_codec_dev_close(speaker), ESP_CODEC_DEV_OK);

  const json format = client.read_line();
  EXPECT_EQ(format, json({{"event", "audio_format"}, {"rate", 16000}, {"channels", 2}}));
  const json sound = client.read_line();
  ASSERT_EQ(sound["event"], "audio");
  EXPECT_EQ(decode_samples(sound["data"]), pcm);
  EXPECT_EQ(client.read_line(), json({{"event", "audio_stop"}}));

  // Subscribing while the codec is open starts with its format.
  ASSERT_EQ(esp_codec_dev_open(speaker, &fs), ESP_CODEC_DEV_OK);
  Client late(path());
  ASSERT_EQ(late.call({{"op", "subscribe"}, {"streams", {"audio"}}})["ok"], true);
  EXPECT_EQ(late.read_line(), json({{"event", "audio_format"}, {"rate", 16000}, {"channels", 2}}));
  ASSERT_EQ(esp_codec_dev_close(speaker), ESP_CODEC_DEV_OK);
}

// Sound written after a listener hangs up reaches no one, and costs nothing.
TEST_F(SocketServe, AnAudioSubscriberThatHangsUpIsForgotten) {
  esp_codec_dev_handle_t speaker = bsp_audio_codec_speaker_init();
  esp_codec_dev_close(speaker);
  const size_t taps = preflash::audio::tap_count();
  {
    Client client(path());
    ASSERT_EQ(client.call({{"op", "subscribe"}, {"streams", {"audio"}}})["ok"], true);
    EXPECT_EQ(preflash::audio::tap_count(), taps + 1);
  }
  for (int i = 0; i < 200 && preflash::audio::tap_count() != taps; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  EXPECT_EQ(preflash::audio::tap_count(), taps);
  auto fs = sound_format(16000, 1);
  ASSERT_EQ(esp_codec_dev_open(speaker, &fs), ESP_CODEC_DEV_OK);
  std::vector<int16_t> pcm(160);
  EXPECT_EQ(esp_codec_dev_write(speaker, pcm.data(), static_cast<int>(pcm.size() * 2)),
            ESP_CODEC_DEV_OK);
  EXPECT_EQ(esp_codec_dev_close(speaker), ESP_CODEC_DEV_OK);
  Client other(path());
  EXPECT_EQ(other.call({{"op", "status"}})["ok"], true);
}

// Firmware's sound takes its own time, however far behind a listener falls: the listener
// loses its oldest sound and hears how much.
TEST_F(SocketServe, AStalledAudioSubscriberDoesNotSlowTheCodec) {
  // The codec's pacing runs on a fake clock, so the waits it asks for are exact. A tap
  // that waited on the stuck client would not return at all.
  FakeClock fake;
  preflash::audio::set_clock_for_test(fake.clock());
  struct RealClockAfter {
    ~RealClockAfter() { preflash::audio::set_clock_for_test({}); }
  } real_clock_after;
  esp_codec_dev_handle_t speaker = bsp_audio_codec_speaker_init();
  esp_codec_dev_close(speaker);
  Client client(path());
  // Replies the client doesn't read fill the socket, so the server's writer is stuck.
  for (int i = 0; i < 400; ++i) client.send_raw("{\"op\":\"frame\",\"id\":-1}\n");
  client.send_raw("{\"op\":\"subscribe\",\"id\":-2,\"streams\":[\"audio\"]}\n");
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  auto fs = sound_format(48000, 2);
  ASSERT_EQ(esp_codec_dev_open(speaker, &fs), ESP_CODEC_DEV_OK);
  std::vector<int16_t> pcm(48000);  // 500 ms of stereo
  const auto start = fake.now;
  const auto wall = std::chrono::steady_clock::now();
  for (int i = 0; i < 3; ++i) {
    ASSERT_EQ(esp_codec_dev_write(speaker, pcm.data(), static_cast<int>(pcm.size() * 2)),
              ESP_CODEC_DEV_OK);
  }
  // Far over what three writes cost, and far under never.
  EXPECT_LT(std::chrono::steady_clock::now() - wall, std::chrono::seconds(10));
  // Each write's deadline is the end of the sound so far, less the codec's 20 ms play-ahead.
  EXPECT_EQ(fake.wakes_after(start), (std::vector<long long>{480'000, 980'000, 1'480'000}));
  ASSERT_EQ(esp_codec_dev_close(speaker), ESP_CODEC_DEV_OK);
  json line;
  do {
    line = client.read_line();
    ASSERT_TRUE(line.is_object());
  } while (line.value("event", "") != "dropped");
  EXPECT_EQ(line, json({{"event", "dropped"}, {"stream", "audio"}, {"frames", 24000}}));
  int sounds = 0;
  for (line = client.read_line(); line.value("event", "") == "audio"; line = client.read_line()) {
    ++sounds;
  }
  EXPECT_EQ(sounds, 2);
  EXPECT_EQ(line, json({{"event", "audio_stop"}}));
}

TEST_F(SocketServe, ASubscriberToTheTraceHearsItUnderItsOwnEvent) {
  EXPECT_FALSE(preflash::trace::on());
  {
    Client client(path());
    EXPECT_EQ(client.call({{"op", "subscribe"}, {"streams", {"trace"}}})["ok"], true);
    EXPECT_TRUE(preflash::trace::on());
    preflash::trace::note(preflash::trace::Stream::Net, "wifi", "from a test", "data", true);
    json row;
    do {
      row = client.read_line();
      ASSERT_TRUE(row.is_object());
    } while (row.value("op", "") != "from a test");
    EXPECT_EQ(row["event"], "trace");
    EXPECT_EQ(row["stream"], "net");
    EXPECT_EQ(row["detail"], "data");
    EXPECT_EQ(row["injected"], true);
  }
  // Hanging up ends the subscription, on the connection's own thread.
  for (int i = 0; i < 200 && preflash::trace::on(); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  EXPECT_FALSE(preflash::trace::on());
}

TEST_F(SocketServe, AClientThatNeverReadsTheTraceCostsFirmwareNothing) {
  Client stuck(path());
  EXPECT_EQ(stuck.call({{"op", "subscribe"}, {"streams", {"trace"}}})["ok"], true);
  const std::string text(100, 'x');
  const auto start = std::chrono::steady_clock::now();
  for (int i = 0; i < 500000; ++i) preflash::trace::note(preflash::trace::Stream::Net, "wifi", "flood", text);
  EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(10));
  Client other(path());
  EXPECT_EQ(other.call({{"op", "status"}})["ok"], true);
}

TEST_F(SocketServe, SavingTheTraceNamesWhereItWent) {
  const fs::path file = fs::temp_directory_path() / ("pfsave" + std::to_string(getpid()));
  Client client(path());
  const json saved = client.call({{"op", "trace_save"}, {"path", file.string()}});
  EXPECT_EQ(saved["ok"], true);
  EXPECT_EQ(saved["path"], file.string());
  EXPECT_TRUE(saved["records"].is_number());
  EXPECT_TRUE(fs::exists(file));
  fs::remove(file);
  const json bad = client.call({{"op", "trace_save"}, {"path", "/no/such/folder/x"}});
  EXPECT_EQ(bad["ok"], false);
  EXPECT_NE(bad["error"].get<std::string>().find("/no/such/folder/x"), std::string::npos);
}

TEST_F(SocketServe, SavingWithNoPathUsesTheStateFolder) {
  const fs::path state = fs::temp_directory_path() / ("pfstate" + std::to_string(getpid()));
  fs::create_directories(state);
  setenv("PREFLASH_STATE", state.c_str(), 1);
  Client client(path());
  const json saved = client.call({{"op", "trace_save"}});
  ASSERT_EQ(saved["ok"], true);
  const fs::path file = saved["path"].get<std::string>();
  EXPECT_EQ(file.parent_path(), state);
  EXPECT_TRUE(fs::exists(file));
  fs::remove_all(state);
  unsetenv("PREFLASH_STATE");
  EXPECT_EQ(client.call({{"op", "trace_save"}})["ok"], false);
}

TEST_F(SocketServe, TasksListWhatFirmwareStartedWithItsDeclaredStack) {
  static std::atomic<bool> finish{false};
  finish = false;
  ASSERT_EQ(xTaskCreate(
                [](void*) {
                  while (!finish) vTaskDelay(1);
                  vTaskDelete(nullptr);
                },
                "listed", 3072, nullptr, 1, nullptr),
            pdPASS);
  Client client(path());
  const auto find_task = [&client]() -> json {
    const json reply = client.call({{"op", "tasks"}});
    for (const json& task : reply["tasks"]) {
      if (task["name"] == "listed") return task;
    }
    return json();
  };
  json listed = find_task();
  ASSERT_TRUE(listed.is_object());
  EXPECT_EQ(listed["stack"], 3072);
  for (int i = 0; i < 100 && listed["state"] != "blocked"; ++i) listed = find_task();
  EXPECT_EQ(listed["state"], "blocked");
  finish = true;
  for (int i = 0; i < 200 && !find_task().is_null(); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  EXPECT_TRUE(find_task().is_null());
}

TEST_F(SocketServe, NvsListsNamespacesAndKeysAndNotValues) {
  const fs::path state = fs::temp_directory_path() / ("pfnvsop" + std::to_string(getpid()));
  setenv("PREFLASH_STATE", state.c_str(), 1);
  ASSERT_EQ(nvs_flash_init(), ESP_OK);
  nvs_handle_t handle;
  ASSERT_EQ(nvs_open("Wifi/1", NVS_READWRITE, &handle), ESP_OK);
  ASSERT_EQ(nvs_set_blob(handle, "ssid", "secret", 6), ESP_OK);
  Client client(path());
  EXPECT_EQ(client.call({{"op", "nvs"}})["namespaces"][0]["keys"].size(), 0u) << "not committed yet";
  ASSERT_EQ(nvs_commit(handle), ESP_OK);
  const json reply = client.call({{"op", "nvs"}});
  ASSERT_EQ(reply["namespaces"].size(), 1u);
  EXPECT_EQ(reply["namespaces"][0]["name"], "Wifi/1");
  EXPECT_EQ(reply["namespaces"][0]["keys"][0]["key"], "ssid");
  EXPECT_EQ(reply["namespaces"][0]["keys"][0]["size"], 6);
  EXPECT_EQ(reply.dump().find("secret"), std::string::npos);
  nvs_close(handle);
  nvs_flash_deinit();
  fs::remove_all(state);
  unsetenv("PREFLASH_STATE");
  EXPECT_EQ(client.call({{"op", "nvs"}})["namespaces"].size(), 0u);
}

TEST_F(SocketServe, HardwareReadsAndChanges) {
  preflash::Board board{};
  board.i2c = {{"pcf85063", 0x51, 0}};
  preflash::hardware::load(board);
  Client client(path());
  const json before = client.call({{"op", "hardware"}});
  ASSERT_EQ(before["ok"], true);
  EXPECT_GE(before["items"].size(), 2u);
  const json changed =
      client.call({{"op", "hardware_set"}, {"name", "internet"}, {"value", "offline"}});
  EXPECT_EQ(changed["ok"], true);
  bool offline = false;
  for (const json& item : changed["items"]) {
    offline = offline || (item["name"] == "internet" && item["value"] == "offline");
  }
  EXPECT_TRUE(offline);
  client.call({{"op", "hardware_set"}, {"name", "internet"}, {"value", "real"}});
  const json bad = client.call({{"op", "hardware_set"}, {"name", "toaster"}, {"value", "on"}});
  EXPECT_EQ(bad["ok"], false);
  EXPECT_EQ(bad["error"], "no hardware called toaster");
  EXPECT_EQ(client.call({{"op", "hardware_set"}, {"name", "rtc"}})["ok"], false);
  preflash::hardware::load(preflash::Board{});
}

TEST_F(SocketServe, ClientsComeAndGo) {
  for (int i = 0; i < 20; ++i) {
    Client client(path());
    EXPECT_EQ(client.call({{"op", "hello"}})["ok"], true);
  }
  Client one(path());
  Client two(path());
  EXPECT_EQ(one.call({{"op", "hello"}})["ok"], true);
  EXPECT_EQ(two.call({{"op", "hello"}})["ok"], true);
  EXPECT_EQ(one.call({{"op", "status"}})["ok"], true);
}

// A half-closed client still gets its reply, so that a one-shot from nc works.
TEST_F(SocketServe, ARequestThenHangingUpOneWayStillGetsItsReply) {
  const int fd = connect_to(path());
  ASSERT_GE(fd, 0);
  const std::string request = R"({"id":9,"op":"hello"})"
                              "\n";
  ASSERT_EQ(write(fd, request.data(), request.size()), static_cast<ssize_t>(request.size()));
  shutdown(fd, SHUT_WR);
  std::string text;
  char chunk[1024];
  ssize_t got;
  while ((got = read(fd, chunk, sizeof chunk)) > 0) text.append(chunk, static_cast<size_t>(got));
  close(fd);
  EXPECT_EQ(json::parse(text)["id"], 9);
}

namespace {

// The stock 4B's three: PWR on the AXP2101, BOOT on GPIO0 and RST on EN.
preflash::Board board_with_buttons() {
  return preflash::parse_board(R"({
    "name": "T", "display": {"width": 16, "height": 8}, "i2c": [],
    "backlight": {"pin": 4, "active_low": true}, "audio_codec": "none",
    "buttons": [{"name": "PWR", "kind": "axp2101"},
                {"name": "BOOT", "kind": "gpio", "pin": 0, "active_low": true},
                {"name": "RST", "kind": "reset"}]})");
}

}  // namespace

TEST_F(SocketServe, ListsButtonsAndBoardRotation) {
  preflash::buttons::load(board_with_buttons());
  Client client(path());
  const json reply = client.call({{"op", "status"}});
  EXPECT_EQ(reply["board_rotation"], preflash::hardware::rotation());
  const json want = json::array({
      {{"name", "PWR"}, {"wiring", "AXP2101 PWRON"}, {"down", false}},
      {{"name", "BOOT"}, {"wiring", "GPIO0, active low"}, {"down", false}},
      {{"name", "RST"}, {"wiring", "EN"}, {"down", false}},
  });
  EXPECT_EQ(reply["buttons"], want);
  preflash::buttons::load(preflash::Board{});
}

// The window's press lands where a script's does, so a script sees it held.
TEST_F(SocketServe, AButtonFromTheWindowShowsInStatus) {
  preflash::buttons::load(board_with_buttons());
  preflash::window::handle({{"op", "button"}, {"name", "BOOT"}, {"down", true}});
  Client client(path());
  const json reply = client.call({{"op", "status"}});
  EXPECT_EQ(reply["buttons"][1]["name"], "BOOT");
  EXPECT_EQ(reply["buttons"][1]["down"], true);
  EXPECT_FALSE(preflash::gpio_read(0));
  preflash::window::handle({{"op", "button"}, {"name", "BOOT"}, {"down", false}});
  EXPECT_TRUE(preflash::gpio_read(0));
  preflash::buttons::load(preflash::Board{});
}

// The window says what its mouse holds on each connect, which replaces the window's holds and
// leaves a script's alone.
TEST_F(SocketServe, TheWindowsHelloReplacesOnlyTheWindowsHolds) {
  using preflash::buttons::Owner;
  preflash::buttons::load(board_with_buttons());
  ASSERT_EQ(preflash::buttons::set("PWR", true, Owner::Script), "");
  preflash::window::handle({{"op", "hello"}, {"held", {"BOOT", "NOPE"}}});
  EXPECT_EQ(preflash::buttons::held_by(Owner::Window), std::vector<std::string>{"BOOT"});
  EXPECT_EQ(preflash::buttons::held(), (std::vector<std::string>{"PWR", "BOOT"}));
  EXPECT_FALSE(preflash::gpio_read(0));
  preflash::buttons::load(preflash::Board{});
}

// The mouse let go of BOOT while the app restarted, so nobody heard it: the next hello lacks
// it, and BOOT comes up. The script's PWR stays down.
TEST_F(SocketServe, AReleaseWhileDisconnectedLetsGoOnTheNextHello) {
  using preflash::buttons::Owner;
  preflash::buttons::load(board_with_buttons());
  preflash::window::handle({{"op", "button"}, {"name", "BOOT"}, {"down", true}});
  ASSERT_EQ(preflash::buttons::set("PWR", true, Owner::Script), "");
  setenv("PREFLASH_HELD", preflash::buttons::held_env().c_str(), 1);
  preflash::buttons::load(board_with_buttons());  // as the restarted app does
  unsetenv("PREFLASH_HELD");
  EXPECT_FALSE(preflash::gpio_read(0));
  preflash::window::handle({{"op", "hello"}, {"held", json::array()}});
  EXPECT_FALSE(preflash::buttons::down("BOOT"));
  EXPECT_TRUE(preflash::gpio_read(0));
  EXPECT_TRUE(preflash::buttons::down("PWR"));
  preflash::buttons::load(preflash::Board{});
}

// A window that died and came back holds nothing, and says so: a script's hold stays.
TEST_F(SocketServe, ARespawnedWindowsEmptyHelloLeavesAScriptsHold) {
  preflash::buttons::load(board_with_buttons());
  Client client(path());
  ASSERT_EQ(client.call({{"op", "button"}, {"name", "BOOT"}, {"action", "press"}})["ok"], true);
  preflash::window::handle({{"op", "hello"}, {"held", json::array()}});
  EXPECT_TRUE(preflash::buttons::down("BOOT"));
  EXPECT_FALSE(preflash::gpio_read(0));
  EXPECT_EQ(client.call({{"op", "status"}})["buttons"][1]["down"], true);
  preflash::buttons::load(preflash::Board{});
}

// A restart waits for a request under way to queue its reply, as a release of RST needs, and
// waits for nothing when nothing is under way.
TEST_F(SocketServe, ARestartWaitsForRepliesUnderWay) {
  using Clock = std::chrono::steady_clock;
  preflash::buttons::load(board_with_buttons());
  Client client(path());
  ASSERT_EQ(client.call({{"op", "status"}})["ok"], true);
  auto start = Clock::now();
  preflash::socket::wait_for_replies();
  EXPECT_LT(Clock::now() - start, std::chrono::milliseconds(100));

  client.send_raw(json({{"id", 7}, {"op", "button"}, {"name", "BOOT"}, {"action", "tap"},
                        {"ms", 200}}).dump() +
                  "\n");
  while (preflash::buttons::held().empty()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  start = Clock::now();
  preflash::socket::wait_for_replies();
  EXPECT_GE(Clock::now() - start, std::chrono::milliseconds(100));
  EXPECT_FALSE(preflash::buttons::down("BOOT"));
  const json reply = client.read_line();
  EXPECT_EQ(reply["id"], 7);
  EXPECT_EQ(reply["ok"], true);
  preflash::buttons::load(preflash::Board{});
}

// A script's tap lets go of its own press only, so the window's hold stays.
TEST_F(SocketServe, ATapLeavesAnotherOwnersHold) {
  preflash::buttons::load(board_with_buttons());
  preflash::window::handle({{"op", "button"}, {"name", "BOOT"}, {"down", true}});
  Client client(path());
  EXPECT_EQ(client.call({{"op", "button"}, {"name", "BOOT"}, {"action", "tap"}, {"ms", 0}})["ok"],
            true);
  EXPECT_TRUE(preflash::buttons::down("BOOT"));
  EXPECT_FALSE(preflash::gpio_read(0));
  preflash::window::handle({{"op", "button"}, {"name", "BOOT"}, {"down", false}});
  EXPECT_TRUE(preflash::gpio_read(0));
  preflash::buttons::load(preflash::Board{});
}

TEST_F(SocketServe, TapPressesThenReleases) {
  preflash::buttons::load(board_with_buttons());
  Client watcher(path());
  ASSERT_EQ(watcher.call({{"op", "subscribe"}, {"streams", {"trace"}}})["ok"], true);
  Client client(path());
  const json reply = client.call({{"op", "button"}, {"name", "BOOT"}, {"action", "tap"}, {"ms", 50}});
  EXPECT_EQ(reply["ok"], true);
  EXPECT_TRUE(preflash::gpio_read(0));
  std::vector<json> rows;
  while (rows.size() < 2) {
    const json row = watcher.read_line();
    ASSERT_TRUE(row.is_object());
    if (row.value("stream", "") == "button") rows.push_back(row);
  }
  EXPECT_EQ(rows[0]["name"], "BOOT");
  EXPECT_EQ(rows[0]["down"], true);
  EXPECT_EQ(rows[1]["name"], "BOOT");
  EXPECT_EQ(rows[1]["down"], false);
  EXPECT_GE(rows[1]["us"].get<int64_t>() - rows[0]["us"].get<int64_t>(), 50000);
  preflash::buttons::load(preflash::Board{});
}

TEST_F(SocketServe, PressAndReleaseHoldUntilLetGo) {
  preflash::buttons::load(board_with_buttons());
  Client client(path());
  EXPECT_EQ(client.call({{"op", "button"}, {"name", "BOOT"}, {"action", "press"}})["ok"], true);
  EXPECT_FALSE(preflash::gpio_read(0));
  EXPECT_EQ(client.call({{"op", "status"}})["buttons"][1]["down"], true);
  EXPECT_EQ(client.call({{"op", "button"}, {"name", "BOOT"}, {"action", "release"}})["ok"], true);
  EXPECT_TRUE(preflash::gpio_read(0));
  const json bad = client.call({{"op", "button"}, {"name", "BOOT"}, {"action", "wiggle"}});
  EXPECT_EQ(bad["ok"], false);
  EXPECT_EQ(bad["error"], "button needs a name and an action: press, release or tap");
  EXPECT_EQ(client.call({{"op", "button"}, {"name", "BOOT"}, {"action", "tap"}, {"ms", -1}})["ok"],
            false);
  preflash::buttons::load(preflash::Board{});
}

TEST_F(SocketServe, UnknownNameListsTheBoardsButtons) {
  preflash::buttons::load(board_with_buttons());
  Client client(path());
  const json reply = client.call({{"op", "button"}, {"name", "FOO"}, {"action", "press"}});
  EXPECT_EQ(reply["ok"], false);
  EXPECT_EQ(reply["error"], "no button named FOO: the board has PWR, BOOT, RST");
  preflash::buttons::load(preflash::Board{});
}
