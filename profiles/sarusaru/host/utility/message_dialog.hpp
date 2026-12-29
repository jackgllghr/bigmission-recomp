#pragma once

// sceUtilityMsgDialog: the system's message box, which this game opens for
// network errors. The box is not drawn over the game: the message goes to
// `shown`, for the shell to put on screen, and the dialog closes itself as if
// the player had dismissed it. Questions (yes/no) are not implemented; the
// game asks none, and one stops the game rather than being answered for the player.
#include "psprecomp/runtime.hpp"
#include "utility/dialog.hpp"

#include <cstdint>
#include <functional>
#include <string>

namespace sarusaru::utility {

struct Message {
    std::uint32_t error{};  // an error to report, or 0 when there is a text
    std::string text;
};

struct MessageDialog {
    DialogLifecycle dialog;
    std::function<void(const Message &)> shown;
};

void register_message_dialog(MessageDialog &messages, psprecomp::Runtime &runtime);

} // namespace sarusaru::utility
