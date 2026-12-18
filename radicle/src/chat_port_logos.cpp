// The production ChatPort: `modules().chat_module`, the caller the code
// generator emits from chat_module's LIDL (std types under
// `interface: universal`, not the Qt types the consumer guide shows).
//
// Plugin build only — see chat_port.h.
#include "chat_port.h"

#include "logos_module_context.h"
#include "logos_sdk.h"

namespace radicle::chat {

namespace {

/// Short timeouts for reads the view's poll waits on; the runtime default is
/// far longer, and a chat_module that is busy should cost one stale frame, not
/// a frozen panel.
constexpr int kReadTimeoutMs = 5000;
constexpr int kWriteTimeoutMs = 15000;

CallResult fromResult(const StdLogosResult& r, const logos::CallError& e)
{
    if (!e.ok())
        return {false, "", e.message.empty() ? e.code : e.message};
    CallResult out;
    out.ok = r.success;
    out.error = r.error;
    if (r.value.is_string())
        out.value = r.value.get<std::string>();
    else if (!r.value.is_null())
        out.value = r.value.dump();
    return out;
}

class LogosChat : public ChatPort {
public:
    LogosChat(LogosModuleContext& ctx, MaintainersChat** events)
        : m_ctx(ctx), m_events(events) {}

    bool reachable() override
    {
        logos::CallError e;
        const bool ok = chat().health(&e, kReadTimeoutMs) && e.ok();
        if (ok && !m_subscribed)
            subscribe();
        return ok;
    }

    CallResult init(const std::string& preset) override
    {
        ChatModule::ChatConfig cfg;
        if (!preset.empty())
            cfg.delivery_preset = preset;
        logos::CallError e;
        auto r = chat().init(cfg, &e, kWriteTimeoutMs);
        return fromResult(r, e);
    }

    std::string deliveryState() override
    {
        logos::CallError e;
        auto s = chat().status(&e, kReadTimeoutMs);
        return e.ok() ? s.delivery_state : std::string();
    }

    std::string address() override
    {
        logos::CallError e;
        auto a = chat().get_address(&e, kReadTimeoutMs);
        return e.ok() ? a : std::string();
    }

    std::vector<Conversation> conversations() override
    {
        logos::CallError e;
        std::vector<Conversation> out;
        for (const auto& c : chat().list_conversations(&e, kReadTimeoutMs))
            out.push_back({c.convo_id, c.history_only});
        return out;
    }

    std::vector<Member> members(const std::string& convo) override
    {
        logos::CallError e;
        std::vector<Member> out;
        for (const auto& m : chat().list_group_members(convo, &e, kReadTimeoutMs))
            out.push_back({m.address, m.pending});
        return out;
    }

    std::vector<Message> messages(const std::string& convo) override
    {
        logos::CallError e;
        std::vector<Message> out;
        for (const auto& m : chat().get_messages(convo, &e, kReadTimeoutMs))
            out.push_back({m.from_self, m.content, m.timestamp_ms,
                           m.sender.value_or(std::string()), m.delivered});
        return out;
    }

    CallResult createGroup(const std::string& name, const std::string& desc) override
    {
        logos::CallError e;
        return fromResult(chat().create_group_conversation(name, desc, &e, kWriteTimeoutMs), e);
    }

    CallResult addMembers(const std::string& convo,
                          const std::vector<std::string>& addresses) override
    {
        logos::CallError e;
        return fromResult(chat().add_group_members(convo, addresses, &e, kWriteTimeoutMs), e);
    }

    CallResult send(const std::string& convo, const std::string& text) override
    {
        logos::CallError e;
        return fromResult(chat().send_message(convo, text, &e, kWriteTimeoutMs), e);
    }

private:
    ChatModule& chat() { return m_ctx.modules().chat_module; }

    /// Subscribed on first contact rather than in onContextReady(): the host
    /// refuses a module's calls made from there (its token is not registered
    /// yet), and chat_module may not be loaded at that point anyway.
    void subscribe()
    {
        MaintainersChat** events = m_events;
        const bool a = chat().onMembers_changed([events](const std::string& convo) {
            if (*events)
                (*events)->onMembersChanged(convo);
        });
        const bool b = chat().onDelivery_state_changed(
            [events](const std::string& state, const std::string&, bool) {
                if (*events)
                    (*events)->onDeliveryState(state);
            });
        // A failed subscription is retried on the next contact; the loop
        // itself does not depend on events (it re-reads every pass), they only
        // make "inviting" end promptly.
        m_subscribed = a && b;
    }

    LogosModuleContext& m_ctx;
    MaintainersChat** m_events;
    bool m_subscribed = false;
};

} // namespace

std::unique_ptr<ChatPort> makeChatPort(LogosModuleContext& ctx, MaintainersChat** events)
{
    return std::make_unique<LogosChat>(ctx, events);
}

} // namespace radicle::chat
