// The mDNS component's stand-in: it answers nobody, but firmware that announces itself runs.
#include <gtest/gtest.h>

#include <string>

#include "mdns.h"

namespace {

int count(const std::string& text, const std::string& part) {
  int n = 0;
  for (size_t at = text.find(part); at != std::string::npos; at = text.find(part, at + 1)) ++n;
  return n;
}

class Mdns : public ::testing::Test {
 protected:
  void TearDown() override { mdns_free(); }
};

}  // namespace

TEST_F(Mdns, BeforeInitIsInvalidState) {
  EXPECT_EQ(mdns_hostname_set("thing"), ESP_ERR_INVALID_STATE);
  EXPECT_EQ(mdns_service_add(nullptr, "_http", "_tcp", 80, nullptr, 0), ESP_ERR_INVALID_STATE);
}

TEST_F(Mdns, HostnameRoundTrips) {
  ASSERT_EQ(mdns_init(), ESP_OK);
  ASSERT_EQ(mdns_hostname_set("thing"), ESP_OK);
  char name[MDNS_NAME_BUF_LEN] = {};
  ASSERT_EQ(mdns_hostname_get(name), ESP_OK);
  EXPECT_STREQ(name, "thing");
}

TEST_F(Mdns, FreeForgetsTheName) {
  ASSERT_EQ(mdns_init(), ESP_OK);
  ASSERT_EQ(mdns_hostname_set("thing"), ESP_OK);
  mdns_free();
  ASSERT_EQ(mdns_init(), ESP_OK);
  char name[MDNS_NAME_BUF_LEN] = {};
  EXPECT_EQ(mdns_hostname_get(name), ESP_ERR_INVALID_STATE);
}

TEST_F(Mdns, CallsSucceedAfterInit) {
  ASSERT_EQ(mdns_init(), ESP_OK);
  EXPECT_EQ(mdns_instance_name_set("Thing"), ESP_OK);
  mdns_txt_item_t txt[] = {{"path", "/"}, {"board", "test"}};
  EXPECT_EQ(mdns_service_add("Thing", "_http", "_tcp", 80, txt, 2), ESP_OK);
  EXPECT_EQ(mdns_service_instance_name_set("_http", "_tcp", "Other"), ESP_OK);
  EXPECT_EQ(mdns_service_txt_set("_http", "_tcp", txt, 1), ESP_OK);
  EXPECT_EQ(mdns_service_txt_item_set("_http", "_tcp", "path", "/x"), ESP_OK);
  EXPECT_EQ(mdns_service_port_set("_http", "_tcp", 8080), ESP_OK);
  EXPECT_EQ(mdns_service_remove("_http", "_tcp"), ESP_OK);
  EXPECT_EQ(mdns_service_remove_all(), ESP_OK);
}

TEST_F(Mdns, HostnameLogsOncePerName) {
  ASSERT_EQ(mdns_init(), ESP_OK);
  testing::internal::CaptureStdout();
  mdns_hostname_set("thing");
  mdns_hostname_set("thing");
  mdns_hostname_set("other");
  const std::string out = testing::internal::GetCapturedStdout();
  EXPECT_EQ(count(out, "mdns: would answer as thing.local"), 1) << out;
  EXPECT_EQ(count(out, "mdns: would answer as other.local"), 1) << out;
}
