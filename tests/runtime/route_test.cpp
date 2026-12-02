#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <gtest/gtest.h>

#include <cstring>
#include <string>
#include <vector>

#include "preflash/net.h"

namespace {

// Room for either family, filled from text.
struct Address {
  sockaddr_storage storage{};
  const sockaddr* get() const { return reinterpret_cast<const sockaddr*>(&storage); }
};

Address address(const std::string& text) {
  Address a;
  if (text.find(':') == std::string::npos) {
    auto* v4 = reinterpret_cast<sockaddr_in*>(&a.storage);
    v4->sin_family = AF_INET;
    v4->sin_port = htons(80);
    EXPECT_EQ(inet_pton(AF_INET, text.c_str(), &v4->sin_addr), 1) << text;
  } else {
    auto* v6 = reinterpret_cast<sockaddr_in6*>(&a.storage);
    v6->sin6_family = AF_INET6;
    v6->sin6_port = htons(80);
    EXPECT_EQ(inet_pton(AF_INET6, text.c_str(), &v6->sin6_addr), 1) << text;
  }
  return a;
}

// Leaves the network as the next test expects it.
class Route : public testing::Test {
 protected:
  void TearDown() override {
    preflash::net_set_address_for_test(false);
    preflash::net_set_online(true);
    preflash::set_online_listener(nullptr);
  }
};

}  // namespace

TEST_F(Route, LocalAddresses) {
  const std::vector<std::string> local = {"127.0.0.1",   "10.1.2.3", "172.16.0.1", "172.31.255.255",
                                          "192.168.77.5", "169.254.1.1", "::1",     "fd00::1",
                                          "fe80::1",     "::ffff:192.168.1.1"};
  const std::vector<std::string> remote = {"172.32.0.1", "8.8.8.8", "203.0.113.1", "2001:db8::1",
                                           "::ffff:8.8.8.8"};
  for (const std::string& text : local) EXPECT_TRUE(preflash::is_local_address(address(text).get())) << text;
  for (const std::string& text : remote) EXPECT_FALSE(preflash::is_local_address(address(text).get())) << text;
  EXPECT_FALSE(preflash::is_local_address(nullptr));
}

TEST_F(Route, RouteNeedsAnAddressThenTheInternetForPublicOnes) {
  const Address loopback = address("127.0.0.1");
  const Address remote = address("203.0.113.1");

  preflash::net_set_address_for_test(false);
  EXPECT_EQ(preflash::route_to(loopback.get()), preflash::Route::NoLink);
  EXPECT_EQ(preflash::route_to(remote.get()), preflash::Route::NoLink);

  preflash::net_set_address_for_test(true);
  EXPECT_TRUE(preflash::net_has_address());
  EXPECT_EQ(preflash::route_to(loopback.get()), preflash::Route::Open);
  EXPECT_EQ(preflash::route_to(remote.get()), preflash::Route::Open);

  preflash::net_set_online(false);
  EXPECT_EQ(preflash::route_to(loopback.get()), preflash::Route::Open);
  EXPECT_EQ(preflash::route_to(remote.get()), preflash::Route::Offline);
}

TEST_F(Route, OnlineListenerHearsOnlyChanges) {
  std::vector<bool> heard;
  preflash::set_online_listener([&](bool online) { heard.push_back(online); });
  preflash::net_set_online(false);
  preflash::net_set_online(false);
  preflash::net_set_online(true);
  EXPECT_EQ(heard, (std::vector<bool>{false, true}));
}

TEST_F(Route, TheTestSeamFiresTheLinkListener) {
  std::vector<bool> heard;
  preflash::set_link_listener([&](bool up) { heard.push_back(up); });
  preflash::net_set_address_for_test(true);
  preflash::net_set_address_for_test(true);
  preflash::net_set_address_for_test(false);
  preflash::set_link_listener(nullptr);
  EXPECT_EQ(heard, (std::vector<bool>{true, false}));
}
