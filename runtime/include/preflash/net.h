#pragma once

#include <sys/socket.h>

#include <chrono>
#include <functional>
#include <vector>

namespace preflash {

// How the station stands: "off", "disconnected", "connecting" or "connected".
const char* wifi_state();

// Makes the next join attempts fail the way a wrong password does, so a project's
// failure handling can be seen. An attempt already under way finishes as it began.
void wifi_force_join_failure(bool on);

// Going out of range drops a link that's up or joining, with WIFI_REASON_NO_AP_FOUND and the
// address lost, and every join until it's back in range fails after 3 seconds with the
// same reason, as the device gives up searching. Setting the value it already has does
// nothing, and coming back in range does nothing more: the firmware rejoins when it
// chooses to.
void wifi_set_in_range(bool in_range);

// Online is the default. Offline, public addresses are unreachable and time never syncs,
// as with no route out, while HTTP and sockets still reach the LAN and localhost. The
// Wi-Fi link itself stays as the firmware left it.
void net_set_online(bool online);
bool net_online();

// True while the station holds an address: from GOT_IP until it's lost.
bool net_has_address();

// Addresses on the network the board sits on, which stay reachable with the internet
// gone: loopback, the private and link-local ranges, and their IPv4-mapped forms.
bool is_local_address(const sockaddr* address);

// Whether firmware can reach an address: not at all without an address of its own, and
// only local ones while offline.
enum class Route { Open, NoLink, Offline };
Route route_to(const sockaddr* address);

// A TCP port firmware listens on, and the computer's port that serves it. They differ when
// the computer refused the firmware's own (see the lwIP bind).
struct WebPort {
  int firmware;
  int host;
};

// The ports firmware listens on, in the order it bound them. A bind to port 0 isn't one.
std::vector<WebPort> web_ports();

// One listener each, called after a change and outside the radio's and the interface's
// locks, so they may read the network's state. Calls come in the order the changes
// happened, one at a time. An empty function removes it.
// A listener may run while the hardware panel's lock is held (a panel change applies the
// Wi-Fi and internet settings), and while the listeners' own lock is. So it mustn't call
// hardware::*, esp_wifi_*, net_set_online, net_set_address_for_test or the listener
// setters, nor wait on another thread that might.
void set_link_listener(std::function<void(bool up)> listener);
void set_online_listener(std::function<void(bool online)> listener);

// Gives or takes the station's address without a join, so tests of what runs over the
// network needn't run one. The link listener hears it as a real change.
void net_set_address_for_test(bool has);

// Test seam: records an IPv4 address as the peer of an HTTP client's current connection,
// since a local test server can't be a public one.
void http_set_peer_for_test(struct esp_http_client* client, const char* address);

// Test seam: records an IPv4 address as the peer of a firmware socket, for the same reason.
void sockets_set_peer_for_test(int fd, const char* address);

}  // namespace preflash

namespace preflash::wifi {

// The clock the radio's timed work runs on. A test's sleep_until must return soon even
// before the wake time, as the radio checks again for new work after each one. A member
// left empty is steady_clock's own, so set_clock_for_test({}) puts the real clock back.
// Set it while no join or scan is pending.
struct Clock {
  std::function<std::chrono::steady_clock::time_point()> now;
  std::function<void(std::chrono::steady_clock::time_point)> sleep_until;
};
void set_clock_for_test(Clock clock);

}  // namespace preflash::wifi
