#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <gtest/gtest.h>

#include <algorithm>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <ctime>
#include <functional>
#include <future>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_https_ota.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "esp_sntp.h"
#include "esp_wifi.h"
#include "mbedtls/base64.h"
#include "preflash/trace.h"
#include "preflash/net.h"
#include "stepped_clock.h"

namespace {

using namespace std::chrono_literals;

struct Seen {
  esp_event_base_t base;
  int32_t id;
  int reason;       // for a disconnect
  uint32_t number;  // for a finished scan
  uint32_t ip;      // for a new address
  void* netif;      // for a new address
};

// Records every event the default loop delivers, in order.
class EventLog {
 public:
  static void on_event(void* self, esp_event_base_t base, int32_t id, void* data) {
    auto* log = static_cast<EventLog*>(self);
    Seen seen{base, id, 0, 0, 0, nullptr};
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
      seen.reason = static_cast<wifi_event_sta_disconnected_t*>(data)->reason;
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_SCAN_DONE) {
      seen.number = static_cast<wifi_event_sta_scan_done_t*>(data)->number;
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
      seen.ip = static_cast<ip_event_got_ip_t*>(data)->ip_info.ip.addr;
      seen.netif = static_cast<ip_event_got_ip_t*>(data)->esp_netif;
    }
    {
      std::lock_guard<std::mutex> lock(log->mutex_);
      log->seen_.push_back(seen);
    }
    log->changed_.notify_all();
  }

  bool wait_for(esp_event_base_t base, int32_t id, Seen* out = nullptr) {
    std::unique_lock<std::mutex> lock(mutex_);
    const auto find = [&]() -> const Seen* {
      for (const Seen& s : seen_) {
        if (s.base == base && s.id == id) return &s;
      }
      return nullptr;
    };
    if (!changed_.wait_for(lock, 3s, [&] { return find() != nullptr; })) return false;
    if (out) *out = *find();
    return true;
  }

  std::vector<Seen> snapshot() {
    std::lock_guard<std::mutex> lock(mutex_);
    return seen_;
  }

 private:
  std::mutex mutex_;
  std::condition_variable changed_;
  std::vector<Seen> seen_;
};

class Wifi : public testing::Test {
 protected:
  void SetUp() override {
    ASSERT_EQ(esp_event_loop_create_default(), ESP_OK);
    ASSERT_EQ(esp_netif_init(), ESP_OK);
    netif_ = esp_netif_create_default_wifi_sta();
    ASSERT_NE(netif_, nullptr);
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ASSERT_EQ(esp_wifi_init(&cfg), ESP_OK);
    ASSERT_EQ(esp_wifi_set_mode(WIFI_MODE_STA), ESP_OK);
    ASSERT_EQ(esp_event_handler_register(ESP_EVENT_ANY_BASE, ESP_EVENT_ANY_ID,
                                         &EventLog::on_event, &log_),
              ESP_OK);
  }

  void TearDown() override {
    esp_wifi_stop();
    esp_wifi_deinit();
    esp_netif_destroy(netif_);
    esp_event_loop_delete_default();
    preflash::wifi_force_join_failure(false);
    preflash::wifi_set_in_range(true);
    preflash::set_link_listener(nullptr);
    preflash::wifi::set_clock_for_test({});
  }

  bool has(esp_event_base_t base, int32_t id) {
    for (const Seen& s : log_.snapshot()) {
      if (s.base == base && s.id == id) return true;
    }
    return false;
  }

  bool wait_for_count(esp_event_base_t base, int32_t id, size_t count) {
    const auto end = std::chrono::steady_clock::now() + 3s;
    while (std::chrono::steady_clock::now() < end) {
      size_t n = 0;
      for (const Seen& s : log_.snapshot()) n += s.base == base && s.id == id;
      if (n >= count) return true;
      std::this_thread::sleep_for(10ms);
    }
    return false;
  }

  void join(const char* ssid, const char* password = "secret-password") {
    wifi_config_t config = {};
    std::memcpy(config.sta.ssid, ssid, std::strlen(ssid));
    std::memcpy(config.sta.password, password, std::strlen(password));
    config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    config.sta.pmf_cfg.capable = true;
    ASSERT_EQ(esp_wifi_set_config(WIFI_IF_STA, &config), ESP_OK);
    ASSERT_EQ(esp_wifi_connect(), ESP_OK);
  }

  EventLog log_;
  esp_netif_t* netif_ = nullptr;
  SteppedClock clock_;
};

}  // namespace

TEST_F(Wifi, ConnectPostsGotIp) {
  ASSERT_EQ(esp_wifi_start(), ESP_OK);
  join("Preflash Fake Home");
  Seen got_ip{};
  ASSERT_TRUE(log_.wait_for(IP_EVENT, IP_EVENT_STA_GOT_IP, &got_ip));
  EXPECT_NE(got_ip.ip, 0u);
  EXPECT_EQ(got_ip.netif, netif_);

  // The order the firmware sees: started, connected, then an address.
  std::vector<int32_t> order;
  for (const Seen& s : log_.snapshot()) order.push_back(s.base == IP_EVENT ? 1000 + s.id : s.id);
  const std::vector<int32_t> expected = {WIFI_EVENT_STA_START, WIFI_EVENT_STA_CONNECTED,
                                         1000 + IP_EVENT_STA_GOT_IP};
  EXPECT_EQ(order, expected);

  esp_netif_ip_info_t info;
  ASSERT_EQ(esp_netif_get_ip_info(netif_, &info), ESP_OK);
  EXPECT_EQ(info.ip.addr, got_ip.ip);
  wifi_ap_record_t ap;
  ASSERT_EQ(esp_wifi_sta_get_ap_info(&ap), ESP_OK);
  EXPECT_STREQ(reinterpret_cast<const char*>(ap.ssid), "Preflash Fake Home");
}

TEST_F(Wifi, ScanListsSimulatedNetworks) {
  ASSERT_EQ(esp_wifi_start(), ESP_OK);
  ASSERT_EQ(esp_wifi_scan_start(nullptr, false), ESP_OK);
  Seen done{};
  ASSERT_TRUE(log_.wait_for(WIFI_EVENT, WIFI_EVENT_SCAN_DONE, &done));
  ASSERT_GT(done.number, 1u);

  uint16_t count = 20;
  wifi_ap_record_t records[20];
  ASSERT_EQ(esp_wifi_scan_get_ap_records(&count, records), ESP_OK);
  ASSERT_EQ(count, done.number);
  bool has_open = false, has_secured = false;
  for (uint16_t i = 0; i < count; ++i) {
    const std::string ssid(reinterpret_cast<const char*>(records[i].ssid));
    EXPECT_EQ(ssid.rfind("Preflash Fake ", 0), 0u) << ssid;
    (records[i].authmode == WIFI_AUTH_OPEN ? has_open : has_secured) = true;
  }
  EXPECT_TRUE(has_open);
  EXPECT_TRUE(has_secured);

  // The list is handed over once, as on the device.
  count = 20;
  EXPECT_NE(esp_wifi_scan_get_ap_records(&count, records), ESP_OK);
}

TEST_F(Wifi, ForcedFailureDisconnectsWithAuthReason) {
  ASSERT_EQ(esp_wifi_start(), ESP_OK);
  preflash::wifi_force_join_failure(true);
  join("Preflash Fake Home");
  Seen gone{};
  ASSERT_TRUE(log_.wait_for(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, &gone));
  EXPECT_EQ(gone.reason, WIFI_REASON_AUTH_FAIL);
  std::this_thread::sleep_for(300ms);
  for (const Seen& s : log_.snapshot()) {
    EXPECT_FALSE(s.base == IP_EVENT) << "an address came after a failed join";
    EXPECT_FALSE(s.base == WIFI_EVENT && s.id == WIFI_EVENT_STA_CONNECTED)
        << "connected after a failed join";
  }

  // Turning it off lets the next attempt through.
  preflash::wifi_force_join_failure(false);
  ASSERT_EQ(esp_wifi_connect(), ESP_OK);
  EXPECT_TRUE(log_.wait_for(IP_EVENT, IP_EVENT_STA_GOT_IP));
}

TEST_F(Wifi, TheTraceShowsAJoinAndWhoStoppedIt) {
  std::mutex mutex;
  std::vector<std::string> rows;
  const int id = preflash::trace::subscribe([&](const preflash::trace::Record& r) {
    std::lock_guard<std::mutex> lock(mutex);
    if (r.stream == preflash::trace::Stream::Net) {
      rows.push_back(std::string(r.op) + "|" + r.data + (r.injected ? "|injected" : ""));
    }
  });
  const auto seen = [&](const std::string& row) {
    for (int tries = 0; tries < 200; ++tries) {
      {
        std::lock_guard<std::mutex> lock(mutex);
        if (std::find(rows.begin(), rows.end(), row) != rows.end()) return true;
      }
      std::this_thread::sleep_for(5ms);
    }
    return false;
  };
  ASSERT_EQ(esp_wifi_start(), ESP_OK);
  preflash::wifi_force_join_failure(true);
  join("Preflash Fake Home");
  EXPECT_TRUE(seen("join|Preflash Fake Home"));
  EXPECT_TRUE(seen("join failed|Preflash Fake Home (injected)|injected"));
  preflash::wifi_force_join_failure(false);
  ASSERT_EQ(esp_wifi_connect(), ESP_OK);
  EXPECT_TRUE(seen("connected|Preflash Fake Home"));
  ASSERT_TRUE(log_.wait_for(IP_EVENT, IP_EVENT_STA_GOT_IP));
  ASSERT_EQ(esp_wifi_disconnect(), ESP_OK);
  EXPECT_TRUE(seen("disconnected|Preflash Fake Home"));
  preflash::trace::unsubscribe(id);
}

TEST_F(Wifi, DisconnectReportsAssocLeaveAndConnectNeedsStart) {
  EXPECT_EQ(esp_wifi_connect(), ESP_ERR_WIFI_NOT_STARTED);
  ASSERT_EQ(esp_wifi_start(), ESP_OK);
  EXPECT_EQ(esp_wifi_connect(), ESP_ERR_WIFI_SSID);
  join("Preflash Fake Guest", "");
  ASSERT_TRUE(log_.wait_for(IP_EVENT, IP_EVENT_STA_GOT_IP));
  ASSERT_EQ(esp_wifi_disconnect(), ESP_OK);
  Seen gone{};
  ASSERT_TRUE(log_.wait_for(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, &gone));
  EXPECT_EQ(gone.reason, WIFI_REASON_ASSOC_LEAVE);
  EXPECT_EQ(esp_wifi_disconnect(), ESP_ERR_WIFI_NOT_CONNECT);
}

TEST_F(Wifi, DisconnectAndStopDropTheAddressAndPostLostIp) {
  ASSERT_EQ(esp_wifi_start(), ESP_OK);
  join("Preflash Fake Home");
  ASSERT_TRUE(log_.wait_for(IP_EVENT, IP_EVENT_STA_GOT_IP));
  ASSERT_EQ(esp_wifi_disconnect(), ESP_OK);
  ASSERT_TRUE(log_.wait_for(IP_EVENT, IP_EVENT_STA_LOST_IP));
  esp_netif_ip_info_t info;
  ASSERT_EQ(esp_netif_get_ip_info(netif_, &info), ESP_OK);
  EXPECT_EQ(info.ip.addr, 0u);

  ASSERT_EQ(esp_wifi_connect(), ESP_OK);
  ASSERT_TRUE(wait_for_count(IP_EVENT, IP_EVENT_STA_GOT_IP, 2));
  ASSERT_EQ(esp_wifi_stop(), ESP_OK);
  ASSERT_TRUE(wait_for_count(IP_EVENT, IP_EVENT_STA_LOST_IP, 2));
  ASSERT_EQ(esp_netif_get_ip_info(netif_, &info), ESP_OK);
  EXPECT_EQ(info.ip.addr, 0u);
}

TEST_F(Wifi, AJoinKeepsTheFailureSettingItBeganWith) {
  ASSERT_EQ(esp_wifi_start(), ESP_OK);
  preflash::wifi_force_join_failure(true);
  join("Preflash Fake Home");
  preflash::wifi_force_join_failure(false);  // after the join began, so too late for it
  Seen gone{};
  ASSERT_TRUE(log_.wait_for(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, &gone));
  EXPECT_EQ(gone.reason, WIFI_REASON_AUTH_FAIL);
  wifi_ap_record_t ap;
  EXPECT_EQ(esp_wifi_sta_get_ap_info(&ap), ESP_ERR_WIFI_NOT_CONNECT);
}

TEST_F(Wifi, AFullLengthNetworkNameJoinsWithoutReadingPastIt) {
  ASSERT_EQ(esp_wifi_start(), ESP_OK);
  const std::string name(32, 'n');
  join(name.c_str());
  ASSERT_TRUE(log_.wait_for(IP_EVENT, IP_EVENT_STA_GOT_IP));
  wifi_ap_record_t ap;
  ASSERT_EQ(esp_wifi_sta_get_ap_info(&ap), ESP_OK);
  EXPECT_EQ(std::string(reinterpret_cast<const char*>(ap.ssid)), name.substr(0, 32));
}

TEST_F(Wifi, ConnectRefusedWhileScanning) {
  ASSERT_EQ(esp_wifi_start(), ESP_OK);
  join("Preflash Fake Home");  // sets the config; the join itself isn't needed here
  ASSERT_TRUE(log_.wait_for(IP_EVENT, IP_EVENT_STA_GOT_IP));
  ASSERT_EQ(esp_wifi_disconnect(), ESP_OK);
  ASSERT_EQ(esp_wifi_scan_start(nullptr, false), ESP_OK);
  EXPECT_EQ(esp_wifi_connect(), ESP_ERR_WIFI_STATE);
  ASSERT_EQ(esp_wifi_scan_stop(), ESP_OK);
  EXPECT_EQ(esp_wifi_connect(), ESP_OK);
}

TEST_F(Wifi, OutOfRangeDropsTheLinkWithNoApFound) {
  ASSERT_EQ(esp_wifi_start(), ESP_OK);
  join("Preflash Fake Home");
  ASSERT_TRUE(log_.wait_for(IP_EVENT, IP_EVENT_STA_GOT_IP));
  EXPECT_TRUE(preflash::net_has_address());
  preflash::wifi_set_in_range(false);
  Seen gone{};
  ASSERT_TRUE(log_.wait_for(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, &gone));
  EXPECT_EQ(gone.reason, WIFI_REASON_NO_AP_FOUND);
  EXPECT_EQ(gone.reason, 201);
  ASSERT_TRUE(log_.wait_for(IP_EVENT, IP_EVENT_STA_LOST_IP));
  EXPECT_FALSE(preflash::net_has_address());
  EXPECT_STREQ(preflash::wifi_state(), "disconnected");
}

TEST_F(Wifi, OutOfRangeDropsAJoinUnderWay) {
  preflash::wifi::set_clock_for_test(clock_.clock());
  ASSERT_EQ(esp_wifi_start(), ESP_OK);
  join("Preflash Fake Home");
  preflash::wifi_set_in_range(false);  // before the join's 150 ms are up
  Seen gone{};
  ASSERT_TRUE(log_.wait_for(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, &gone));
  EXPECT_EQ(gone.reason, WIFI_REASON_NO_AP_FOUND);
  EXPECT_STREQ(preflash::wifi_state(), "disconnected");
  clock_.advance(1s);
  std::this_thread::sleep_for(100ms);
  EXPECT_FALSE(has(WIFI_EVENT, WIFI_EVENT_STA_CONNECTED)) << "the lapsed join still connected";
  EXPECT_FALSE(has(IP_EVENT, IP_EVENT_STA_GOT_IP));
}

TEST_F(Wifi, JoinsFailSlowlyWhileOutOfRange) {
  preflash::wifi::set_clock_for_test(clock_.clock());
  ASSERT_EQ(esp_wifi_start(), ESP_OK);
  preflash::wifi_set_in_range(false);
  join("Preflash Fake Home");
  clock_.advance(2500ms);
  std::this_thread::sleep_for(100ms);  // time for the radio to act, were it due
  EXPECT_STREQ(preflash::wifi_state(), "connecting");
  EXPECT_FALSE(has(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED)) << "gave up before 2.5 s";
  clock_.advance(500ms);
  Seen gone{};
  ASSERT_TRUE(log_.wait_for(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, &gone));
  EXPECT_EQ(gone.reason, WIFI_REASON_NO_AP_FOUND);
  EXPECT_STREQ(preflash::wifi_state(), "disconnected");
  EXPECT_FALSE(has(WIFI_EVENT, WIFI_EVENT_STA_CONNECTED));
}

TEST_F(Wifi, AJoinThatBeganOutOfRangeStillFails) {
  preflash::wifi::set_clock_for_test(clock_.clock());
  ASSERT_EQ(esp_wifi_start(), ESP_OK);
  preflash::wifi_set_in_range(false);
  join("Preflash Fake Home");
  preflash::wifi_set_in_range(true);
  clock_.advance(3s);
  Seen gone{};
  ASSERT_TRUE(log_.wait_for(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, &gone));
  EXPECT_EQ(gone.reason, WIFI_REASON_NO_AP_FOUND);
}

TEST_F(Wifi, ScansFindNothingWhileOutOfRange) {
  ASSERT_EQ(esp_wifi_start(), ESP_OK);
  preflash::wifi_set_in_range(false);
  ASSERT_EQ(esp_wifi_scan_start(nullptr, false), ESP_OK);
  Seen done{};
  ASSERT_TRUE(log_.wait_for(WIFI_EVENT, WIFI_EVENT_SCAN_DONE, &done));
  EXPECT_EQ(done.number, 0u);
}

TEST_F(Wifi, BackInRangeLetsTheFirmwareRejoin) {
  ASSERT_EQ(esp_wifi_start(), ESP_OK);
  join("Preflash Fake Home");
  ASSERT_TRUE(log_.wait_for(IP_EVENT, IP_EVENT_STA_GOT_IP));
  preflash::wifi_set_in_range(false);
  ASSERT_TRUE(log_.wait_for(IP_EVENT, IP_EVENT_STA_LOST_IP));
  const size_t before = log_.snapshot().size();
  preflash::wifi_set_in_range(true);
  std::this_thread::sleep_for(300ms);
  EXPECT_EQ(log_.snapshot().size(), before) << "coming back in range posted an event";
  EXPECT_STREQ(preflash::wifi_state(), "disconnected");
  ASSERT_EQ(esp_wifi_connect(), ESP_OK);
  EXPECT_TRUE(wait_for_count(IP_EVENT, IP_EVENT_STA_GOT_IP, 2));
  EXPECT_TRUE(preflash::net_has_address());
}

TEST_F(Wifi, LinkListenerHearsDownAndUp) {
  std::mutex mutex;
  std::vector<std::string> heard;
  // Reading the radio and the interface from inside shows the listener holds neither lock.
  preflash::set_link_listener([&](bool up) {
    const std::string row = std::string(up ? "up " : "down ") + preflash::wifi_state() +
                            (preflash::net_has_address() ? " with address" : " no address");
    std::lock_guard<std::mutex> lock(mutex);
    heard.push_back(row);
  });
  const auto heard_now = [&] {
    std::lock_guard<std::mutex> lock(mutex);
    return heard;
  };
  const auto wait_heard = [&](size_t n) {
    for (int tries = 0; tries < 300 && heard_now().size() < n; ++tries) std::this_thread::sleep_for(10ms);
    return heard_now();
  };
  ASSERT_EQ(esp_wifi_start(), ESP_OK);
  join("Preflash Fake Home");
  ASSERT_TRUE(log_.wait_for(IP_EVENT, IP_EVENT_STA_GOT_IP));
  EXPECT_EQ(wait_heard(1), (std::vector<std::string>{"up connected with address"}));
  ASSERT_EQ(esp_wifi_disconnect(), ESP_OK);
  EXPECT_EQ(wait_heard(2),
            (std::vector<std::string>{"up connected with address", "down disconnected no address"}));
  ASSERT_EQ(esp_wifi_connect(), ESP_OK);
  ASSERT_TRUE(wait_for_count(IP_EVENT, IP_EVENT_STA_GOT_IP, 2));
  preflash::wifi_set_in_range(false);
  EXPECT_EQ(wait_heard(4), (std::vector<std::string>{"up connected with address", "down disconnected no address",
                                                     "up connected with address",
                                                     "down disconnected no address"}));
}

TEST(Events, HandlersRunInPostOrderAndUnregister) {
  ASSERT_EQ(esp_event_loop_create_default(), ESP_OK);
  EXPECT_EQ(esp_event_loop_create_default(), ESP_ERR_INVALID_STATE);
  static EventLog log;
  ASSERT_EQ(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &EventLog::on_event, &log),
            ESP_OK);
  for (int32_t id : {WIFI_EVENT_STA_START, WIFI_EVENT_STA_STOP, WIFI_EVENT_SCAN_DONE}) {
    wifi_event_sta_scan_done_t data{};
    ASSERT_EQ(esp_event_post(WIFI_EVENT, id, &data, sizeof data, portMAX_DELAY), ESP_OK);
  }
  ASSERT_TRUE(log.wait_for(WIFI_EVENT, WIFI_EVENT_SCAN_DONE));
  const auto seen = log.snapshot();
  ASSERT_EQ(seen.size(), 3u);
  EXPECT_EQ(seen[0].id, WIFI_EVENT_STA_START);
  EXPECT_EQ(seen[1].id, WIFI_EVENT_STA_STOP);
  EXPECT_EQ(seen[2].id, WIFI_EVENT_SCAN_DONE);
  EXPECT_EQ(esp_event_handler_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, &EventLog::on_event),
            ESP_OK);
  EXPECT_EQ(esp_event_handler_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, &EventLog::on_event),
            ESP_ERR_NOT_FOUND);
  ASSERT_EQ(esp_event_loop_delete_default(), ESP_OK);
}

namespace {

struct SelfPost {
  esp_event_loop_handle_t loop = nullptr;
  std::promise<std::vector<esp_err_t>> results;
};

void post_until_full(void* arg, esp_event_base_t, int32_t, void*) {
  auto* state = static_cast<SelfPost*>(arg);
  std::vector<esp_err_t> results;
  for (int i = 0; i < 4; ++i)
    results.push_back(esp_event_post_to(state->loop, WIFI_EVENT, WIFI_EVENT_STA_STOP, nullptr, 0,
                                        portMAX_DELAY));
  state->results.set_value(results);
}

}  // namespace

// A handler can't wait for room that only its own loop could make, so a post from the
// loop's own task never waits, as on a device.
TEST(Events, PostFromTheLoopsOwnTaskToAFullQueueTimesOut) {
  esp_event_loop_args_t args = {};
  args.queue_size = 2;
  args.task_name = "own_loop";
  SelfPost state;
  ASSERT_EQ(esp_event_loop_create(&args, &state.loop), ESP_OK);
  ASSERT_EQ(esp_event_handler_register_with(state.loop, WIFI_EVENT, WIFI_EVENT_STA_START,
                                            post_until_full, &state),
            ESP_OK);
  auto done = state.results.get_future();
  ASSERT_EQ(esp_event_post_to(state.loop, WIFI_EVENT, WIFI_EVENT_STA_START, nullptr, 0, 0), ESP_OK);
  ASSERT_EQ(done.wait_for(3s), std::future_status::ready) << "the handler waited on its own loop";
  EXPECT_EQ(done.get(), (std::vector<esp_err_t>{ESP_OK, ESP_OK, ESP_ERR_TIMEOUT, ESP_ERR_TIMEOUT}));
  ASSERT_EQ(esp_event_loop_delete(state.loop), ESP_OK);
}

namespace {

struct SntpHits {
  std::atomic<int> count{0};
  std::atomic<long> seconds{0};
};
SntpHits g_hits;

void on_sync(struct timeval* tv) {
  g_hits.seconds = static_cast<long>(tv->tv_sec);
  ++g_hits.count;
}

bool wait_sync(std::chrono::milliseconds limit) {
  const auto end = std::chrono::steady_clock::now() + limit;
  while (std::chrono::steady_clock::now() < end) {
    if (sntp_get_sync_status() == SNTP_SYNC_STATUS_COMPLETED) return true;
    std::this_thread::sleep_for(10ms);
  }
  return false;
}

// Syncing needs Wi-Fi joined, which these tests grant unless they say otherwise.
class Sntp : public testing::Test {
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

TEST_F(Sntp, SyncsFromTheMacClock) {
  g_hits.count = 0;
  g_hits.seconds = 0;
  sntp_set_time_sync_notification_cb(on_sync);
  esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
  esp_sntp_setservername(0, "pool.ntp.org");
  EXPECT_STREQ(esp_sntp_getservername(0), "pool.ntp.org");
  EXPECT_EQ(sntp_get_sync_status(), SNTP_SYNC_STATUS_RESET);

  timeval before, after;
  gettimeofday(&before, nullptr);
  esp_sntp_init();
  EXPECT_TRUE(esp_sntp_enabled());
  // The status turns before the callback runs, so wait for the callback itself.
  const auto end = std::chrono::steady_clock::now() + 3s;
  while (g_hits.count.load() == 0 && std::chrono::steady_clock::now() < end)
    std::this_thread::sleep_for(10ms);
  ASSERT_GE(g_hits.count.load(), 1);
  ASSERT_TRUE(wait_sync(3s));
  gettimeofday(&after, nullptr);
  // Reading COMPLETED reset it.
  EXPECT_EQ(sntp_get_sync_status(), SNTP_SYNC_STATUS_RESET);

  // The clock firmware sees is the computer's, running on without a step.
  EXPECT_GE(g_hits.count.load(), 1);
  EXPECT_GE(g_hits.seconds.load(), static_cast<long>(before.tv_sec));
  EXPECT_LE(g_hits.seconds.load(), static_cast<long>(after.tv_sec));
  EXPECT_LE(after.tv_sec - before.tv_sec, 5);

  esp_sntp_stop();
  EXPECT_FALSE(esp_sntp_enabled());
  sntp_set_time_sync_notification_cb(nullptr);
}

TEST_F(Sntp, ACallbackMayStopTheService) {
  static std::atomic<bool> stopped{false};
  stopped = false;
  sntp_set_time_sync_notification_cb([](struct timeval*) {
    esp_sntp_stop();
    stopped = true;
  });
  esp_sntp_init();
  const auto end = std::chrono::steady_clock::now() + 3s;
  while (!stopped && std::chrono::steady_clock::now() < end) std::this_thread::sleep_for(10ms);
  EXPECT_TRUE(stopped.load());
  EXPECT_FALSE(esp_sntp_enabled());
  sntp_set_time_sync_notification_cb(nullptr);
  esp_sntp_init();  // starts again, so the stop left it in a clean state
  esp_sntp_stop();
}

TEST_F(Sntp, NoWifiNeverSyncsUntilAnAddress) {
  preflash::net_set_online(true);
  preflash::net_set_address_for_test(false);
  esp_sntp_init();
  EXPECT_FALSE(wait_sync(400ms));
  preflash::net_set_address_for_test(true);
  EXPECT_TRUE(wait_sync(3s));
  esp_sntp_stop();
}

TEST_F(Sntp, OfflineNeverSyncsUntilOnline) {
  preflash::net_set_online(false);
  esp_sntp_init();
  EXPECT_FALSE(wait_sync(400ms));
  preflash::net_set_online(true);
  EXPECT_TRUE(wait_sync(3s));
  esp_sntp_stop();
}

namespace {

// Serves plain HTTP on a loopback port, one connection at a time, until stopped.
class LocalServer {
 public:
  LocalServer() {
    fd_ = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof addr);
    listen(fd_, 8);
    socklen_t len = sizeof addr;
    getsockname(fd_, reinterpret_cast<sockaddr*>(&addr), &len);
    port_ = ntohs(addr.sin_port);
    thread_ = std::thread([this] { serve(); });
  }
  ~LocalServer() {
    stop_ = true;
    shutdown(fd_, SHUT_RDWR);
    close(fd_);
    thread_.join();
  }
  std::string url(const char* path) const {
    return "http://127.0.0.1:" + std::to_string(port_) + path;
  }
  int port() const { return port_; }
  void release() { release_ = true; }
  std::string last_request() {
    std::lock_guard<std::mutex> lock(mutex_);
    return last_request_;
  }

 private:
  void serve() {
    while (!stop_) {
      const int client = accept(fd_, nullptr, nullptr);
      if (client < 0) return;
      // A client that speaks something else, such as TLS, gets dropped instead of waited on.
      timeval patience{0, 300000};
      setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &patience, sizeof patience);
      std::string request;
      char buf[1024];
      while (request.find("\r\n\r\n") == std::string::npos) {
        const ssize_t n = recv(client, buf, sizeof buf, 0);
        if (n <= 0) break;
        request.append(buf, static_cast<size_t>(n));
      }
      {
        std::lock_guard<std::mutex> lock(mutex_);
        last_request_ = request;
      }
      std::string reply;
      if (request.rfind("GET /big", 0) == 0) {
        const std::string body(300000, 'x');
        reply = "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(body.size()) +
                "\r\nConnection: close\r\n\r\n" + body;
      } else if (request.rfind("GET /stall", 0) == 0) {
        // Five bytes now and five once the test lets go, so a read can land between.
        const std::string head =
            "HTTP/1.1 200 OK\r\nContent-Length: 10\r\nConnection: close\r\n\r\nhello";
        send(client, head.data(), head.size(), 0);
        for (int i = 0; i < 300 && !release_.load(); ++i)
          std::this_thread::sleep_for(10ms);
        reply = "world";
      } else if (request.rfind("GET /missing", 0) == 0) {
        reply = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
      } else if (request.rfind("GET /chunked", 0) == 0) {
        reply = "HTTP/1.1 200 OK\r\nTransfer-Encoding: Chunked\r\nConnection: close\r\n\r\n"
                "5\r\nhello\r\n0\r\n\r\n";
      } else if (request.rfind("GET /moved", 0) == 0) {
        reply = "HTTP/1.1 302 Found\r\nLocation: /hello\r\nContent-Length: 0\r\n"
                "Connection: close\r\n\r\n";
      } else {
        const std::string body = "hello from the test server";
        reply = "HTTP/1.1 200 OK\r\nX-Preflash: yes\r\nContent-Length: " +
                std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
      }
      size_t sent = 0;
      while (sent < reply.size()) {
        const ssize_t n = send(client, reply.data() + sent, reply.size() - sent, 0);
        if (n <= 0) break;
        sent += static_cast<size_t>(n);
      }
      close(client);
    }
  }

  int fd_ = -1;
  int port_ = 0;
  std::atomic<bool> stop_{false};
  std::atomic<bool> release_{false};
  std::thread thread_;
  std::mutex mutex_;
  std::string last_request_;
};

struct Reply {
  esp_err_t open = ESP_FAIL;
  int64_t headers = -2;
  int status = 0;
  std::string body;
};

// The same calls the firmware's https_get makes.
Reply get(const std::string& url, bool* got_header = nullptr) {
  esp_http_client_config_t cfg = {};
  cfg.url = url.c_str();
  cfg.timeout_ms = 3000;
  cfg.user_agent = "preflash-test";
  esp_http_client_handle_t client = esp_http_client_init(&cfg);
  Reply reply;
  reply.open = esp_http_client_open(client, 0);
  if (reply.open == ESP_OK) {
    reply.headers = esp_http_client_fetch_headers(client);
    reply.status = esp_http_client_get_status_code(client);
    char* value = nullptr;
    if (got_header && esp_http_client_get_header(client, "X-Preflash", &value) == ESP_OK)
      *got_header = value && std::string(value) == "yes";
    char buf[256];
    for (;;) {
      const int n = esp_http_client_read(client, buf, sizeof buf);
      if (n <= 0) break;
      reply.body.append(buf, static_cast<size_t>(n));
    }
  }
  esp_http_client_close(client);
  esp_http_client_cleanup(client);
  return reply;
}

}  // namespace

// The firmware has joined Wi-Fi in every test but the ones that say otherwise.
class Http : public testing::Test {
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

TEST_F(Http, GetsFromALocalServer) {
  LocalServer server;
  bool header_seen = false;
  const Reply reply = get(server.url("/hello"), &header_seen);
  EXPECT_EQ(reply.open, ESP_OK);
  EXPECT_EQ(reply.status, 200);
  EXPECT_EQ(reply.headers, 26);
  EXPECT_EQ(reply.body, "hello from the test server");
  EXPECT_TRUE(header_seen);
  EXPECT_NE(server.last_request().find("User-Agent: preflash-test"), std::string::npos);
}

TEST_F(Http, ReportsStatusAndFollowsRedirects) {
  LocalServer server;
  EXPECT_EQ(get(server.url("/missing")).status, 404);
  const Reply moved = get(server.url("/moved"));
  EXPECT_EQ(moved.status, 200);
  EXPECT_EQ(moved.body, "hello from the test server");
}

TEST_F(Http, ReadsABodyLargerThanOneBufferAndPerformStreamsToTheHandler) {
  LocalServer server;
  EXPECT_EQ(get(server.url("/big")).body.size(), 300000u);

  std::string collected;
  esp_http_client_config_t cfg = {};
  const std::string url = server.url("/hello");
  cfg.url = url.c_str();
  cfg.user_data = &collected;
  cfg.event_handler = [](esp_http_client_event_t* e) -> esp_err_t {
    if (e->event_id == HTTP_EVENT_ON_DATA)
      static_cast<std::string*>(e->user_data)->append(static_cast<char*>(e->data),
                                                       static_cast<size_t>(e->data_len));
    return ESP_OK;
  };
  esp_http_client_handle_t client = esp_http_client_init(&cfg);
  ASSERT_EQ(esp_http_client_perform(client), ESP_OK);
  EXPECT_EQ(esp_http_client_get_status_code(client), 200);
  EXPECT_EQ(collected, "hello from the test server");
  esp_http_client_cleanup(client);
}

TEST_F(Http, StreamedReadsDispatchDataEventsAndCompleteWithoutDraining) {
  LocalServer server;
  std::string collected;
  esp_http_client_config_t cfg = {};
  const std::string url = server.url("/hello");
  cfg.url = url.c_str();
  cfg.user_data = &collected;
  cfg.event_handler = [](esp_http_client_event_t* e) -> esp_err_t {
    if (e->event_id == HTTP_EVENT_ON_DATA)
      static_cast<std::string*>(e->user_data)->append(static_cast<char*>(e->data),
                                                       static_cast<size_t>(e->data_len));
    return ESP_OK;
  };
  esp_http_client_handle_t client = esp_http_client_init(&cfg);
  ASSERT_EQ(esp_http_client_open(client, 0), ESP_OK);
  ASSERT_GT(esp_http_client_fetch_headers(client), 0);
  char first[5];
  ASSERT_EQ(esp_http_client_read(client, first, sizeof first), 5);
  // Pull until the transfer has finished, leaving the rest of the body unread.
  while (!esp_http_client_is_complete_data_received(client)) {
    char one;
    if (esp_http_client_read(client, &one, 1) <= 0) break;
  }
  EXPECT_TRUE(esp_http_client_is_complete_data_received(client));
  EXPECT_EQ(collected.substr(0, 5), "hello");
  esp_http_client_cleanup(client);
}

TEST_F(Http, NegativePostFieldLengthIsRefused) {
  esp_http_client_config_t cfg = {};
  cfg.url = "http://127.0.0.1:1/";
  esp_http_client_handle_t client = esp_http_client_init(&cfg);
  EXPECT_EQ(esp_http_client_set_post_field(client, "abc", -1), ESP_ERR_INVALID_ARG);
  esp_http_client_cleanup(client);
}

TEST_F(Http, ChunkedIsRecognisedInAnyCase) {
  LocalServer server;
  esp_http_client_config_t cfg = {};
  const std::string url = server.url("/chunked");
  cfg.url = url.c_str();
  esp_http_client_handle_t client = esp_http_client_init(&cfg);
  ASSERT_EQ(esp_http_client_open(client, 0), ESP_OK);
  esp_http_client_fetch_headers(client);
  EXPECT_TRUE(esp_http_client_is_chunked_response(client));
  esp_http_client_cleanup(client);
}

TEST_F(Http, EventsSeeTheUserDataSetAfterInit) {
  LocalServer server;
  std::string first, second;
  esp_http_client_config_t cfg = {};
  const std::string url = server.url("/hello");
  cfg.url = url.c_str();
  cfg.user_data = &first;
  cfg.event_handler = [](esp_http_client_event_t* e) -> esp_err_t {
    if (e->event_id == HTTP_EVENT_ON_DATA)
      static_cast<std::string*>(e->user_data)->append(static_cast<char*>(e->data),
                                                       static_cast<size_t>(e->data_len));
    return ESP_OK;
  };
  esp_http_client_handle_t client = esp_http_client_init(&cfg);
  ASSERT_EQ(esp_http_client_set_user_data(client, &second), ESP_OK);
  ASSERT_EQ(esp_http_client_perform(client), ESP_OK);
  EXPECT_EQ(first, "");
  EXPECT_EQ(second, "hello from the test server");
  esp_http_client_cleanup(client);
}

TEST_F(Http, PerformKeepsTheErrnoOfAFailedConnection) {
  int port;
  {
    LocalServer server;
    port = server.port();
  }
  esp_http_client_config_t cfg = {};
  const std::string url = "http://127.0.0.1:" + std::to_string(port) + "/";
  cfg.url = url.c_str();
  esp_http_client_handle_t client = esp_http_client_init(&cfg);
  EXPECT_EQ(esp_http_client_perform(client), ESP_ERR_HTTP_CONNECT);
  EXPECT_EQ(esp_http_client_get_errno(client), ECONNREFUSED);
  esp_http_client_cleanup(client);
}

TEST_F(Http, GetHeaderFindsRequestHeadersFirst) {
  LocalServer server;
  esp_http_client_config_t cfg = {};
  const std::string url = server.url("/hello");
  cfg.url = url.c_str();
  esp_http_client_handle_t client = esp_http_client_init(&cfg);
  ASSERT_EQ(esp_http_client_set_header(client, "X-Preflash", "mine"), ESP_OK);
  char* value = nullptr;
  ASSERT_EQ(esp_http_client_get_header(client, "x-preflash", &value), ESP_OK);
  ASSERT_NE(value, nullptr);
  EXPECT_STREQ(value, "mine");
  ASSERT_EQ(esp_http_client_perform(client), ESP_OK);
  ASSERT_EQ(esp_http_client_delete_header(client, "X-Preflash"), ESP_OK);
  ASSERT_EQ(esp_http_client_get_header(client, "X-Preflash", &value), ESP_OK);
  ASSERT_NE(value, nullptr);
  EXPECT_STREQ(value, "yes");  // the reply's, once there is no request header of that name
  esp_http_client_cleanup(client);
}

TEST_F(Http, OfflineFails) {
  // A public address (TEST-NET-3) that nothing would answer: the block must come
  // at once, not from a timeout.
  preflash::net_set_online(false);
  std::mutex mutex;
  std::string trace;
  const int id = preflash::trace::subscribe([&](const preflash::trace::Record& r) {
    std::lock_guard<std::mutex> lock(mutex);
    if (r.stream == preflash::trace::Stream::Net) trace += std::string(r.data) + "\n";
  });
  const Reply reply = get("http://203.0.113.1:9/");
  EXPECT_EQ(reply.open, ESP_ERR_HTTP_CONNECT);
  esp_http_client_config_t cfg = {};
  cfg.url = "http://203.0.113.1:9/";
  esp_http_client_handle_t client = esp_http_client_init(&cfg);
  const auto start = std::chrono::steady_clock::now();
  EXPECT_EQ(esp_http_client_perform(client), ESP_ERR_HTTP_CONNECT);
  EXPECT_LT(std::chrono::steady_clock::now() - start, 2s);
  esp_http_client_cleanup(client);
  // The trace thread is asynchronous, so give it a moment to deliver.
  for (int tries = 0; tries < 200; ++tries) {
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (trace.find("offline (injected)") != std::string::npos) break;
    }
    std::this_thread::sleep_for(5ms);
  }
  preflash::trace::unsubscribe(id);
  {
    std::lock_guard<std::mutex> lock(mutex);
    EXPECT_NE(trace.find("offline (injected)"), std::string::npos) << trace;
  }
  preflash::net_set_online(true);
  LocalServer server;
  EXPECT_EQ(get(server.url("/hello")).status, 200);
}

TEST_F(Http, NoWifiFailsWithoutTouchingTheNetwork) {
  LocalServer server;
  preflash::net_set_address_for_test(false);
  EXPECT_EQ(get(server.url("/hello")).open, ESP_ERR_HTTP_CONNECT);
  esp_http_client_config_t cfg = {};
  const std::string url = server.url("/hello");
  cfg.url = url.c_str();
  esp_http_client_handle_t client = esp_http_client_init(&cfg);
  EXPECT_EQ(esp_http_client_perform(client), ESP_ERR_HTTP_CONNECT);
  esp_http_client_cleanup(client);
  EXPECT_EQ(server.last_request(), "");  // nothing ever connected
  preflash::net_set_address_for_test(true);
  EXPECT_EQ(get(server.url("/hello")).status, 200);
}

TEST_F(Http, OfflineStillReachesALocalServer) {
  LocalServer server;
  preflash::net_set_online(false);
  const Reply reply = get(server.url("/hello"));
  EXPECT_EQ(reply.open, ESP_OK);
  EXPECT_EQ(reply.status, 200);
}

TEST_F(Http, OfflineStillReachesLocalhostByName) {
  LocalServer server;
  preflash::net_set_online(false);
  const Reply reply = get("http://localhost:" + std::to_string(server.port()) + "/hello");
  EXPECT_EQ(reply.open, ESP_OK);
  EXPECT_EQ(reply.status, 200);
}

namespace {

// Reads what a stalled stream gives: the first five bytes, then the rest once the
// server is released. Returns the first read, then the second.
std::pair<int, int> stalled_reads(LocalServer& server, const char* peer, bool offline_before_second) {
  esp_http_client_config_t cfg = {};
  const std::string url = server.url("/stall");
  cfg.url = url.c_str();
  cfg.timeout_ms = 3000;
  esp_http_client_handle_t client = esp_http_client_init(&cfg);
  EXPECT_EQ(esp_http_client_open(client, 0), ESP_OK);
  esp_http_client_fetch_headers(client);
  if (peer) preflash::http_set_peer_for_test(client, peer);
  char buf[16];
  const int first = esp_http_client_read(client, buf, sizeof buf);
  if (offline_before_second) preflash::net_set_online(false);
  server.release();
  const int second = esp_http_client_read(client, buf, sizeof buf);
  esp_http_client_close(client);
  esp_http_client_cleanup(client);
  return {first, second};
}

}  // namespace

TEST_F(Http, AStreamToTheLanKeepsReadingWhenOffline) {
  LocalServer server;
  const auto [first, second] = stalled_reads(server, nullptr, true);
  EXPECT_EQ(first, 5);
  EXPECT_EQ(second, 5);
}

TEST_F(Http, AStreamToAPublicPeerStopsWhenOffline) {
  LocalServer server;
  const auto [first, second] = stalled_reads(server, "203.0.113.1", true);
  EXPECT_EQ(first, 5);
  EXPECT_EQ(second, -1);
}

TEST_F(Http, RefusedConnectionFailsToOpen) {
  int port;
  {
    LocalServer server;  // its port is closed again once it goes
    port = server.port();
  }
  const Reply reply = get("http://127.0.0.1:" + std::to_string(port) + "/");
  EXPECT_EQ(reply.open, ESP_ERR_HTTP_CONNECT);
}

TEST_F(Http, HttpsToAPlainServerFailsTheHandshake) {
  LocalServer server;
  const Reply reply = get("https://127.0.0.1:" + std::to_string(server.port()) + "/");
  EXPECT_NE(reply.open, ESP_OK);
}

TEST(Base64, MatchesMbedtlsForTheSizesTheConsoleUses) {
  unsigned char out[16];
  size_t len = 0;
  const unsigned char data[] = {'f', 'o', 'o', 'b', 'a'};
  ASSERT_EQ(mbedtls_base64_encode(out, sizeof out, &len, data, 5), 0);
  EXPECT_EQ(std::string(reinterpret_cast<char*>(out), len), "Zm9vYmE=");
  EXPECT_EQ(out[len], '\0');
  // The text fits but its NUL doesn't, which mbedtls refuses too, and says what it needs.
  unsigned char tight[8];
  EXPECT_EQ(mbedtls_base64_encode(tight, sizeof tight, &len, data, 5),
            MBEDTLS_ERR_BASE64_BUFFER_TOO_SMALL);
  EXPECT_EQ(len, 9u);
}

TEST(Ota, ReportsNoUpdateAvailable) {
  const esp_partition_t* running = esp_ota_get_running_partition();
  const esp_partition_t* spare = esp_ota_get_next_update_partition(nullptr);
  ASSERT_NE(running, nullptr);
  ASSERT_NE(spare, nullptr);
  EXPECT_NE(running, spare);
  EXPECT_EQ(esp_ota_get_next_update_partition(running), spare);
  EXPECT_EQ(esp_ota_get_next_update_partition(spare), running);

  esp_ota_img_states_t state;
  ASSERT_EQ(esp_ota_get_state_partition(running, &state), ESP_OK);
  EXPECT_EQ(state, ESP_OTA_IMG_VALID);
  EXPECT_EQ(esp_ota_get_last_invalid_partition(), nullptr);
  esp_app_desc_t desc;
  EXPECT_EQ(esp_ota_get_partition_description(running, &desc), ESP_OK);
  EXPECT_EQ(esp_ota_get_partition_description(spare, &desc), ESP_ERR_NOT_FOUND);

  // Asking for the message before OTA is reached would print it for every project.
  testing::internal::CaptureStdout();
  esp_https_ota_handle_t handle = reinterpret_cast<esp_https_ota_handle_t>(1);
  esp_http_client_config_t http = {};
  http.url = "http://127.0.0.1:1/firmware.bin";
  esp_https_ota_config_t config = {};
  config.http_config = &http;
  EXPECT_NE(esp_https_ota_begin(&config, &handle), ESP_OK);
  EXPECT_EQ(handle, nullptr);
  EXPECT_NE(esp_https_ota_begin(&config, &handle), ESP_OK);
  EXPECT_NE(esp_ota_set_boot_partition(spare), ESP_OK);
  const std::string logged = testing::internal::GetCapturedStdout();
  const size_t first = logged.find("not simulated");
  ASSERT_NE(first, std::string::npos) << logged;
  EXPECT_EQ(logged.find("not simulated", first + 1), std::string::npos) << "logged more than once";
}

TEST_F(Wifi, StateFollowsTheLink) {
  EXPECT_STREQ(preflash::wifi_state(), "off");
  ASSERT_EQ(esp_wifi_start(), ESP_OK);
  EXPECT_STREQ(preflash::wifi_state(), "disconnected");
  join("Preflash Fake Home");
  EXPECT_STREQ(preflash::wifi_state(), "connecting");
  Seen got_ip{};
  ASSERT_TRUE(log_.wait_for(IP_EVENT, IP_EVENT_STA_GOT_IP, &got_ip));
  EXPECT_STREQ(preflash::wifi_state(), "connected");
  ASSERT_EQ(esp_wifi_stop(), ESP_OK);
  EXPECT_STREQ(preflash::wifi_state(), "off");
}
