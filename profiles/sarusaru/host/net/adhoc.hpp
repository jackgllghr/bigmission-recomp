#pragma once

// Ad-hoc networking on a PSP whose WLAN switch is off (net/wlan.hpp). The
// libraries start and stop as usual and the console stays disconnected.
// Scanning and connecting are accepted, then fail through the handlers the
// game registered, with the error for the switch: this game ignores what those
// calls return and waits for the handler. Disconnecting is reported the same
// way, connected or not: the game waits for that too before it carries on.
// Both are inferred from the game's handler, not from a console. Nothing is sent anywhere. Only the calls
// this game makes are bound.
#include "kernel/early_kernel.hpp"
#include "psprecomp/runtime.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace sarusaru::save_state { struct SessionCodec; }

namespace sarusaru::net {

inline constexpr std::uint32_t kAdhocctlWlanSwitchOff = 0x80410B03u;
inline constexpr std::uint32_t kAdhocctlInvalidArgument = 0x80410B04u;
inline constexpr std::uint32_t kAdhocctlIdNotFound = 0x80410B06u;
inline constexpr std::uint32_t kAdhocctlTooManyHandlers = 0x80410B12u;
inline constexpr std::uint32_t kAdhocInvalidSocketId = 0x80410701u;
inline constexpr std::uint32_t kAdhocctlEventError = 0u;
inline constexpr std::uint32_t kAdhocctlEventDisconnect = 2u;
inline constexpr std::uint32_t kAdhocctlDisconnected = 0u;

// The connection handlers, called as handler(event, error, argument).
class Adhocctl {
    friend struct save_state::SessionCodec;
public:
    static constexpr std::size_t kMaxHandlers = 4u;

    // Returns the handler's ID or an error.
    [[nodiscard]] std::uint32_t add_handler(std::uint32_t function, std::uint32_t argument, std::uint32_t gp);
    [[nodiscard]] std::uint32_t remove_handler(std::uint32_t id);
    void clear() noexcept { handlers_ = {}; }
    // Queues every handler with the event; the caller must then let them run.
    void notify(kernel::EarlyKernel &kernel, std::uint32_t event, std::uint32_t error) const;

private:
    struct Handler {
        std::uint32_t function{};
        std::uint32_t argument{};
        std::uint32_t gp{};
    };
    std::array<std::optional<Handler>, kMaxHandlers> handlers_{};
};

void register_adhoc(Adhocctl &adhocctl, kernel::EarlyKernel &kernel, psprecomp::Runtime &runtime);

} // namespace sarusaru::net
