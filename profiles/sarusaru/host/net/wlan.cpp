#include "net/wlan.hpp"

namespace sarusaru::net {
namespace {
constexpr std::uint32_t kInvalidPointer = 0x80000103u;  // SCE_ERROR_INVALID_POINTER
}

void register_wlan(psprecomp::Runtime &runtime) {
    runtime.register_hle("sceWlanDrv", 0xD7763699u,  // sceWlanGetSwitchState: 1 on, 0 off
        [](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2u, 0u); });
    runtime.register_hle("sceWlanDrv", 0x0C622081u,  // sceWlanGetEtherAddr(address)
        [](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t address = ctx.gpr[4];
            if (!rt.memory().contains(address, kMacAddress.size())) { ctx.set_gpr(2u, kInvalidPointer); return; }
            for (std::uint32_t i = 0; i < kMacAddress.size(); ++i) rt.memory().store8(address + i, kMacAddress[i]);
            ctx.set_gpr(2u, 0u);
        });
}

} // namespace sarusaru::net
