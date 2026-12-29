#pragma once

// The PSP's wireless hardware, as the game sees it: fitted but switched off.
// The game checks the switch as it opens its minigames, before any networking;
// "off" is what a PSP with its WLAN switch off reports, so the game takes its
// own path for that. Ad-hoc play itself is not modeled.
#include "psprecomp/runtime.hpp"

#include <array>
#include <cstdint>

namespace sarusaru::net {

// Locally administered, so it can never be a real device's.
inline constexpr std::array<std::uint8_t, 6> kMacAddress{0x02u, 0x53u, 0x41u, 0x52u, 0x55u, 0x01u};

void register_wlan(psprecomp::Runtime &runtime);

} // namespace sarusaru::net
