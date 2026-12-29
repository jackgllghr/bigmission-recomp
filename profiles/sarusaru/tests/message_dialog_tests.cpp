#include "utility/message_dialog.hpp"

#include <cstdlib>
#include <iostream>
#include <string_view>

namespace {
void require(bool condition, const char *message) {
    if (!condition) { std::cerr << "FAIL: " << message << '\n'; std::exit(1); }
}
constexpr std::uint32_t kParams = 0x08900000u, kInitStart = 0x2AD8E239u, kGetStatus = 0x9A1C91D7u,
                        kShutdownStart = 0x67AF3428u;
}

int main() {
    using namespace sarusaru::utility;
    psprecomp::Runtime runtime;
    MessageDialog messages;
    Message last;
    messages.shown = [&](const Message &message) { last = message; };
    register_message_dialog(messages, runtime);
    auto &cpu = runtime.cpu();
    auto &memory = runtime.memory();
    const auto call = [&](std::uint32_t nid) {
        cpu.set_gpr(4u, kParams);
        cpu.set_gpr(2u, 0xFFFFFFFFu);
        runtime.invoke_import("sceUtility", nid, cpu);
        return cpu.gpr[2];
    };
    require(call(kGetStatus) == 0u && call(kShutdownStart) == kErrorInvalidStatus, "a dialog was open at the start");

    // An error: reported, then the dialog closes by itself.
    memory.zero(kParams, 0x244u);
    memory.store32(kParams + 0x1Cu, 0xFFFFFFFFu);
    memory.store32(kParams + 0x38u, 0x80410B03u);
    require(call(kInitStart) == 0u && last.error == 0x80410B03u && last.text.empty(), "the error was not reported");
    require(memory.load32(kParams + 0x1Cu) == 0u, "the result was not written");
    for (const std::uint32_t status : {1u, 2u, 3u}) require(call(kGetStatus) == status, "status sequence");
    require(call(kShutdownStart) == 0u && call(kGetStatus) == 4u && call(kGetStatus) == 0u, "shutdown");

    // A text, ending at its terminator.
    constexpr std::string_view text = "Disconnected";
    memory.store32(kParams + 0x34u, 1u);
    memory.store32(kParams + 0x23Cu, 1u);
    for (std::size_t i = 0; i < text.size(); ++i)
        memory.store8(kParams + 0x3Cu + static_cast<std::uint32_t>(i), static_cast<std::uint8_t>(text[i]));
    require(call(kInitStart) == 0u && last.error == 0u && last.text == text, "the text was not reported");

    // A question is never answered for the player.
    require(!runtime.stopped(), "stopped too early");
    memory.store32(kParams + 0x23Cu, 0x10u);
    (void)call(kInitStart);
    require(runtime.stopped(), "a question was accepted");
    return 0;
}
