#pragma once

#include <sys/socket.h>

#include <chrono>
#include <functional>

namespace preflash {

// How the station stands: "off", "disconnected", "connecting" or "connected".
const char* wifi_state();

// Makes the next join attempts fail the way a wrong password does, so a project's
// failure handling can be seen. An attempt already under way finishes as it began.
void wifi_force_join_failure(bool on);

// Out of range drops a link that's up or joining, with WIFI_REASON_NO_AP_FOUND and the
// address lost, and every join until it's back in range fails after 3 seconds with the
// same reason, as the device gives up searching. Coming back in range does nothing more:
// the firmware rejoins when it chooses to.
void wifi_set_in_range(bool in_range);

// Online is the default. Offline, HTTP fails to connect and time never syncs, as with
// no route out, while the Wi-Fi link itself stays as the firmware left it.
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

// One listener each, called after a change and outside the radio's and the interface's
// locks, so they may read the network's state. Calls come in the order the changes
// happened, one at a time. A listener mustn't set a listener or change what it hears
// about. An empty function removes it.
void set_link_listener(std::function<void(bool up)> listener);
void set_online_listener(std::function<void(bool online)> listener);

// Gives or takes the station's address without a join, so tests of what runs over the
// network needn't run one. The link listener hears it as a real change.
void net_set_address_for_test(bool has);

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
