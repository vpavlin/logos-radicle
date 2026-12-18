// The ChatPort the unit-test build links in place of chat_port_logos.cpp: a
// chat_module that is never reachable, which is also what production looks
// like in a Basecamp without it. MaintainersChat's own tests use their fakes.
#include "chat_port.h"

namespace radicle::chat {

namespace {

class UnavailableChat : public ChatPort {
public:
    bool reachable() override { return false; }
    CallResult init(const std::string&) override { return {false, "", "unavailable"}; }
    std::string deliveryState() override { return {}; }
    std::string address() override { return {}; }
    std::vector<Conversation> conversations() override { return {}; }
    std::vector<Member> members(const std::string&) override { return {}; }
    std::vector<Message> messages(const std::string&) override { return {}; }
    CallResult createGroup(const std::string&, const std::string&) override
    {
        return {false, "", "unavailable"};
    }
    CallResult addMembers(const std::string&, const std::vector<std::string>&) override
    {
        return {false, "", "unavailable"};
    }
    CallResult send(const std::string&, const std::string&) override
    {
        return {false, "", "unavailable"};
    }
};

} // namespace

std::unique_ptr<ChatPort> makeChatPort(LogosModuleContext&, MaintainersChat**)
{
    return std::make_unique<UnavailableChat>();
}

} // namespace radicle::chat
