#include "utility/message_dialog.hpp"

#include "psprecomp/common.hpp"

#include <iostream>

namespace sarusaru::utility {
namespace {
namespace param {
constexpr std::uint32_t kMode = 0x34u;     // 0 = error, 1 = text
constexpr std::uint32_t kError = 0x38u;
constexpr std::uint32_t kText = 0x3Cu;     // UTF-8
constexpr std::uint32_t kTextSize = 512u;
constexpr std::uint32_t kOptions = 0x23Cu;
constexpr std::uint32_t kSize = 0x244u;
} // namespace param
constexpr std::uint32_t kModeError = 0u;
constexpr std::uint32_t kOptionYesNo = 0x10u;
constexpr std::uint32_t kInvalidPointer = 0x80000103u;
}

void register_message_dialog(MessageDialog &messages, psprecomp::Runtime &runtime) {
    runtime.register_hle("sceUtility", 0x2AD8E239u,  // sceUtilityMsgDialogInitStart
        [&messages](psprecomp::Runtime &rt, psprecomp::AllegrexContext &ctx) {
            const std::uint32_t params = ctx.gpr[4];
            auto &memory = rt.memory();
            if (!memory.contains(params, param::kSize)) { ctx.set_gpr(2u, kInvalidPointer); return; }
            Message message;
            if (memory.load32(params + param::kMode) == kModeError) {
                message.error = memory.load32(params + param::kError);
            } else {
                if ((memory.load32(params + param::kOptions) & kOptionYesNo) != 0u) {
                    rt.stop("The game asked a yes/no question in a system dialog, which is not implemented");
                    return;
                }
                for (std::uint32_t i = 0; i < param::kTextSize; ++i) {
                    const char c = static_cast<char>(memory.load8(params + param::kText + i));
                    if (c == '\0') break;
                    message.text += c;
                }
            }
            std::cerr << "[message] " << (message.text.empty() ? "error " + psprecomp::hex32(message.error) : message.text) << '\n';
            memory.store32(params + dialog_common::kResultOffset, 0u);
            if (messages.shown) messages.shown(message);
            messages.dialog.start();
            ctx.set_gpr(2u, 0u);
        });
    runtime.register_hle("sceUtility", 0x95FC253Bu,  // sceUtilityMsgDialogUpdate
        [&messages](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            (void)messages.dialog.poll();
            ctx.set_gpr(2u, 0u);
        });
    runtime.register_hle("sceUtility", 0x9A1C91D7u,  // sceUtilityMsgDialogGetStatus
        [&messages](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) { ctx.set_gpr(2u, messages.dialog.poll()); });
    runtime.register_hle("sceUtility", 0x67AF3428u,  // sceUtilityMsgDialogShutdownStart
        [&messages](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            if (!messages.dialog.active()) { ctx.set_gpr(2u, kErrorInvalidStatus); return; }
            (void)messages.dialog.shutdown();
            ctx.set_gpr(2u, 0u);
        });
    runtime.register_hle("sceUtility", 0x4928BD96u,  // sceUtilityMsgDialogAbort
        [&messages](psprecomp::Runtime &, psprecomp::AllegrexContext &ctx) {
            // It closes itself within a few polls anyway.
            ctx.set_gpr(2u, messages.dialog.active() ? 0u : kErrorInvalidStatus);
        });
}

} // namespace sarusaru::utility
