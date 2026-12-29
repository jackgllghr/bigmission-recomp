#include "net/adhoc.hpp"
#include "net/wlan.hpp"

#include <cstdlib>
#include <iostream>

namespace {
void require(bool condition, const char *message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        std::exit(1);
    }
}
}

int main() {
    psprecomp::Runtime runtime;
    sarusaru::net::register_wlan(runtime);
    auto &cpu = runtime.cpu();

    cpu.set_gpr(2u, 0xFFFFFFFFu);
    runtime.invoke_import("sceWlanDrv", 0xD7763699u, cpu);
    require(!runtime.stopped(), "the WLAN switch import stopped the game");
    require(cpu.gpr[2] == 0u, "the WLAN switch is not reported as off");

    constexpr std::uint32_t kAddress = 0x08900000u;
    runtime.memory().store16(kAddress + 6u, 0xBEEFu);
    cpu.set_gpr(4u, kAddress);
    cpu.set_gpr(2u, 0xFFFFFFFFu);
    runtime.invoke_import("sceWlanDrv", 0x0C622081u, cpu);
    require(!runtime.stopped() && cpu.gpr[2] == 0u, "the MAC address import failed");
    for (std::uint32_t i = 0; i < 6u; ++i)
        require(runtime.memory().load8(kAddress + i) == sarusaru::net::kMacAddress[i], "wrong MAC address");
    require(runtime.memory().load16(kAddress + 6u) == 0xBEEFu, "the MAC address overran its six bytes");

    cpu.set_gpr(4u, 0u);
    runtime.invoke_import("sceWlanDrv", 0x0C622081u, cpu);
    require(!runtime.stopped() && static_cast<std::int32_t>(cpu.gpr[2]) < 0, "a null MAC address buffer was accepted");

    // Ad-hoc: the libraries start, stay disconnected and find nobody.
    sarusaru::kernel::EarlyKernel kernel;
    kernel.install(runtime, 0x08804000u, 0x0A000000u);
    cpu.pc = 0x08804000u;
    kernel.begin_main_thread(cpu, "main", 0x20u);
    sarusaru::net::Adhocctl adhocctl;
    sarusaru::net::register_adhoc(adhocctl, kernel, runtime);
    const auto call = [&](const char *library, std::uint32_t nid, std::uint32_t argument) {
        cpu.set_gpr(4u, argument);
        cpu.set_gpr(2u, 0xFFFFFFFFu);
        runtime.invoke_import(library, nid, cpu);
        require(!runtime.stopped(), "an ad-hoc import stopped the game");
        return cpu.gpr[2];
    };
    require(call("sceNet", 0x39AF39A6u, 0x40000u) == 0u && call("sceNetAdhoc", 0xE1D621D7u, 0u) == 0u &&
                call("sceNetAdhocctl", 0xE26F226Eu, 0u) == 0u, "the network libraries did not start");
    runtime.memory().store32(kAddress, 0xFFFFFFFFu);
    require(call("sceNetAdhocctl", 0x75ECD386u, kAddress) == 0u && runtime.memory().load32(kAddress) == 0u,
            "the console is not disconnected");
    runtime.memory().store32(kAddress, 0x100u);
    require(call("sceNetAdhocctl", 0x81AEE1BEu, kAddress) == 0u && runtime.memory().load32(kAddress) == 0u,
            "a scan found something");
    require(static_cast<std::int32_t>(call("sceNetAdhocctl", 0x75ECD386u, 0u)) < 0, "a null state pointer was accepted");

    // Connecting and scanning fail through the handler, handler(event, error,
    // argument); disconnecting is confirmed the same way.
    constexpr std::uint32_t kHandler = 0x08806000u, kReturn = 0x08804100u;
    require(static_cast<std::int32_t>(call("sceNetAdhocctl", 0x20B317A0u, 0u)) < 0, "a null handler was accepted");
    cpu.set_gpr(5u, 0x55u);
    const auto id = call("sceNetAdhocctl", 0x20B317A0u, kHandler);
    require(id == 0u, "the handler was refused");
    for (const std::uint32_t nid : {0x0AD043EDu, 0x08FFF7A0u, 0x34401D65u}) {
        const bool disconnect = nid == 0x34401D65u;
        cpu.pc = 0x08A00000u;
        cpu.set_gpr(31u, kReturn);
        runtime.invoke_import("sceNetAdhocctl", nid, cpu);
        require(kernel.in_interrupt() && cpu.pc == kHandler &&
                    cpu.gpr[4] == (disconnect ? sarusaru::net::kAdhocctlEventDisconnect : sarusaru::net::kAdhocctlEventError) &&
                    cpu.gpr[5] == (disconnect ? 0u : sarusaru::net::kAdhocctlWlanSwitchOff) && cpu.gpr[6] == 0x55u,
                "the handler was not told what happened");
        kernel.guest_call_returned(cpu);
        require(!kernel.in_interrupt() && cpu.pc == kReturn && cpu.gpr[2] == 0u, "the call did not return");
    }
    require(call("sceNetAdhocctl", 0x6402490Bu, id) == 0u &&
                call("sceNetAdhocctl", 0x6402490Bu, id) == sarusaru::net::kAdhocctlIdNotFound, "handler removal");
    return 0;
}
