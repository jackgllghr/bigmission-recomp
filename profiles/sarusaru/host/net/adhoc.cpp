#include "net/adhoc.hpp"

namespace sarusaru::net {
namespace {

using psprecomp::AllegrexContext;
using psprecomp::Runtime;

constexpr std::uint32_t kInvalidPointer = 0x80000103u;  // SCE_ERROR_INVALID_POINTER

// Returns `value` whatever the arguments.
auto answer(std::uint32_t value) {
    return [value](Runtime &, AllegrexContext &ctx) { ctx.set_gpr(2u, value); };
}

// Writes `value` where the first argument points and succeeds.
auto report(std::uint32_t value) {
    return [value](Runtime &rt, AllegrexContext &ctx) {
        if (!rt.memory().contains(ctx.gpr[4], 4u)) { ctx.set_gpr(2u, kInvalidPointer); return; }
        rt.memory().store32(ctx.gpr[4], value);
        ctx.set_gpr(2u, 0u);
    };
}

} // namespace

std::uint32_t Adhocctl::add_handler(std::uint32_t function, std::uint32_t argument, std::uint32_t gp) {
    if (function == 0u) return kAdhocctlInvalidArgument;
    for (std::size_t id = 0; id < handlers_.size(); ++id)
        if (!handlers_[id]) {
            handlers_[id] = Handler{function, argument, gp};
            return static_cast<std::uint32_t>(id);
        }
    return kAdhocctlTooManyHandlers;
}

std::uint32_t Adhocctl::remove_handler(std::uint32_t id) {
    if (id >= handlers_.size() || !handlers_[id]) return kAdhocctlIdNotFound;
    handlers_[id].reset();
    return 0u;
}

void Adhocctl::notify(kernel::EarlyKernel &kernel, std::uint32_t event, std::uint32_t error) const {
    for (const auto &handler : handlers_)
        if (handler)
            kernel.queue_interrupt({handler->function, {event, error, handler->argument, 0u}, handler->gp, "ad-hoc handler", {}});
}

void register_adhoc(Adhocctl &adhocctl, kernel::EarlyKernel &kernel, Runtime &runtime) {
    runtime.register_hle("sceNet", 0x39AF39A6u, answer(0u));  // sceNetInit
    runtime.register_hle("sceNet", 0x281928A9u, answer(0u));  // sceNetTerm
    runtime.register_hle("sceNet", 0xCC393E48u,  // sceNetGetMallocStat({pool, maximum used, free})
        [](Runtime &rt, AllegrexContext &ctx) {
            // The pool this game gives sceNetInit, never used.
            constexpr std::uint32_t kPool = 0x40000u;
            const std::uint32_t address = ctx.gpr[4];
            if (!rt.memory().contains(address, 12u)) { ctx.set_gpr(2u, kInvalidPointer); return; }
            rt.memory().store32(address, kPool);
            rt.memory().store32(address + 4u, 0u);
            rt.memory().store32(address + 8u, kPool);
            ctx.set_gpr(2u, 0u);
        });

    runtime.register_hle("sceNetAdhoc", 0xE1D621D7u, answer(0u));  // sceNetAdhocInit
    runtime.register_hle("sceNetAdhoc", 0xA62C6F57u, answer(0u));  // sceNetAdhocTerm
    runtime.register_hle("sceNetAdhoc", 0x6F92741Bu, answer(kAdhocInvalidSocketId));  // sceNetAdhocPdpCreate
    runtime.register_hle("sceNetAdhoc", 0x7F27BB5Eu, answer(kAdhocInvalidSocketId));  // sceNetAdhocPdpDelete
    runtime.register_hle("sceNetAdhoc", 0xABED3790u, answer(kAdhocInvalidSocketId));  // sceNetAdhocPdpSend
    runtime.register_hle("sceNetAdhoc", 0xDFE53E03u, answer(kAdhocInvalidSocketId));  // sceNetAdhocPdpRecv

    runtime.register_hle("sceNetAdhocctl", 0xE26F226Eu, answer(0u));  // sceNetAdhocctlInit
    runtime.register_hle("sceNetAdhocctl", 0x9D689E13u,  // sceNetAdhocctlTerm
        [&adhocctl](Runtime &, AllegrexContext &ctx) { adhocctl.clear(); ctx.set_gpr(2u, 0u); });
    runtime.register_hle("sceNetAdhocctl", 0x20B317A0u,  // sceNetAdhocctlAddHandler
        [&adhocctl](Runtime &, AllegrexContext &ctx) {
            ctx.set_gpr(2u, adhocctl.add_handler(ctx.gpr[4], ctx.gpr[5], ctx.gpr[28]));
        });
    runtime.register_hle("sceNetAdhocctl", 0x6402490Bu,  // sceNetAdhocctlDelHandler
        [&adhocctl](Runtime &, AllegrexContext &ctx) { ctx.set_gpr(2u, adhocctl.remove_handler(ctx.gpr[4])); });
    runtime.register_hle("sceNetAdhocctl", 0x75ECD386u, report(kAdhocctlDisconnected));  // sceNetAdhocctlGetState
    const auto notify = [&adhocctl, &kernel](std::uint32_t event, std::uint32_t error) {
        return [&adhocctl, &kernel, event, error](Runtime &, AllegrexContext &ctx) {
            adhocctl.notify(kernel, event, error);
            kernel.return_with_preemption(ctx, 0u);
        };
    };
    const auto refuse = notify(kAdhocctlEventError, kAdhocctlWlanSwitchOff);
    runtime.register_hle("sceNetAdhocctl", 0x0AD043EDu, refuse);  // sceNetAdhocctlConnect
    runtime.register_hle("sceNetAdhocctl", 0x08FFF7A0u, refuse);  // sceNetAdhocctlScan
    runtime.register_hle("sceNetAdhocctl", 0x34401D65u, notify(kAdhocctlEventDisconnect, 0u));  // sceNetAdhocctlDisconnect
    // Both take the buffer's size and return the bytes there are: none.
    runtime.register_hle("sceNetAdhocctl", 0x81AEE1BEu, report(0u));  // sceNetAdhocctlGetScanInfo
    runtime.register_hle("sceNetAdhocctl", 0xE162CB14u, report(0u));  // sceNetAdhocctlGetPeerList

    runtime.register_hle("sceNetAdhocMatching", 0x2A2A1E07u, answer(0u));  // sceNetAdhocMatchingInit
    runtime.register_hle("sceNetAdhocMatching", 0x7945ECDAu, answer(0u));  // sceNetAdhocMatchingTerm
}

} // namespace sarusaru::net
