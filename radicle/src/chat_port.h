#pragma once

#include "maintainers_chat.h"

#include <memory>

class LogosModuleContext;

namespace radicle::chat {

/// The production ChatPort, over `modules().chat_module` and its events.
///
/// Defined in `chat_port_logos.cpp`, which is compiled ONLY into the plugin:
/// it includes the generated `logos_sdk.h`, which exists only in a build that
/// runs the code generator. The unit tests link `chat_port_unavailable.cpp`
/// instead, so `radicle_impl.cpp` builds in both without a branch.
///
/// `events` receives chat_module's push events; it must not call back into
/// chat_module (see `MaintainersChat::onMembersChanged`).
std::unique_ptr<ChatPort> makeChatPort(LogosModuleContext& ctx, MaintainersChat** events);

} // namespace radicle::chat
