#pragma once

#include "chat_reconcile.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace radicle::chat {

/// The result of a status-bearing chat_module call (`result` in its LIDL).
struct CallResult {
    bool ok = false;
    std::string value;
    std::string error;
};

struct Conversation {
    std::string convoId;
    bool historyOnly = false;
};

struct Member {
    std::string address;
    bool pending = false;
};

struct Message {
    bool fromSelf = false;
    std::string content;
    int64_t timestampMs = 0;
    std::string sender;
    bool delivered = false;
};

/**
 * The calls this module makes on `chat_module` — the seam between the
 * reconcile logic and the generated `modules().chat_module` caller.
 *
 * The real implementation (`chat_port_logos.cpp`) exists only in the plugin
 * build, because only that build runs the code generator; the unit tests use a
 * fake. Every call here is a synchronous IPC round-trip in production, so none
 * of them may be made from inside a chat_module event callback (the skill's §2:
 * it stalls until the IPC timeout) — `MaintainersChat` only calls them from
 * `state()`/`send()`, which the view drives.
 */
class ChatPort {
public:
    virtual ~ChatPort() = default;
    /// chat_module is declared, loaded and answering. False before the host
    /// hands out its token (Basecamp 0.4.2 refuses the first calls) — the
    /// caller retries on the next pass rather than failing the screen.
    virtual bool reachable() = 0;
    /// `init(config)`. Succeeds and ignores `preset` when the Chat app (or an
    /// earlier call) already initialised it. Never followed by shutdown().
    virtual CallResult init(const std::string& preset) = 0;
    /// `status().delivery_state`.
    virtual std::string deliveryState() = 0;
    virtual std::string address() = 0;
    virtual std::vector<Conversation> conversations() = 0;
    virtual std::vector<Member> members(const std::string& convoId) = 0;
    virtual std::vector<Message> messages(const std::string& convoId) = 0;
    virtual CallResult createGroup(const std::string& name, const std::string& desc) = 0;
    virtual CallResult addMembers(const std::string& convoId,
                                  const std::vector<std::string>& addresses) = 0;
    virtual CallResult send(const std::string& convoId, const std::string& text) = 0;
};

/// The identity-document side: what `LocalReader`/`LocalWriter` do for chat.
/// Functions rather than a class so a test can stub each in a line.
struct RecordPort {
    std::function<std::string(const std::string& rid, int64_t nowMs,
                              const std::string& seenJson)> get;
    std::function<std::string(const std::string& rid, const std::string& chat,
                              int64_t nowMs)> publish;
    std::function<std::string(const std::string& rid, const std::string& convo,
                              int64_t nowMs)> recordGroup;
    std::function<std::string(const std::string& rid, const std::string& revision,
                              int64_t nowMs)> accept;
};

/// What the module knows about its own source, refreshed per call.
struct SourceFacts {
    bool localSource = false;
    bool canSign = false;
};

/**
 * One repository's maintainers group, kept in step with its delegates.
 *
 * Each `state(rid)` call is one pass of the skill's §3.2 loop: read the
 * verified record, read chat_module, `decide()`, perform at most one action,
 * and return what the view renders. The view polls it while the chat panel is
 * open, so the loop runs exactly when someone is looking — which is also when
 * the skill says to run it ("when the app opens a space").
 *
 * State that must outlive a pass lives here, keyed by rid: an add in flight
 * (one per installation; bounded by a timeout because an add that loses to a
 * concurrent commit is dropped with no event of its own), a group created but
 * not yet recorded (so a failed record write is retried, never a second
 * group created), and the high-water marks that refuse rolled-back statements.
 */
class MaintainersChat {
public:
    MaintainersChat(ChatPort& chat, RecordPort record, std::function<int64_t()> now,
                    std::string seenPath);

    /// The preset `init` asks for when this module is the first to init chat.
    void setPreset(std::string preset) { m_preset = std::move(preset); }

    /// One reconcile pass for `rid`, and the panel's state as JSON.
    ///
    /// -> {"rid","state","reason","convoId","myAddress","myPublished",
    ///     "deliveryState","canPublish":bool,
    ///     "members":[{"did","chat","self","inGroup","pending"}],
    ///     "delegatesWithoutAddress":["did"],"rejected":[{"what","reason"}],
    ///     "pendingRevisions":[…],"messages":[{"fromSelf","content","timestampMs",
    ///     "sender","senderDid","delivered"}],"lastError"}
    std::string state(const std::string& rid, const SourceFacts& src);

    /// Publish this installation's chat address to `rid`'s identity document.
    std::string publishAddress(const std::string& rid, const SourceFacts& src);

    /// Accept another delegate's pending chat-only revision.
    std::string acceptRevision(const std::string& rid, const std::string& revision,
                               const SourceFacts& src);

    /// Send `text` to `rid`'s recorded group. Plain text; chat carries text only.
    std::string send(const std::string& rid, const std::string& text);

    // --- chat_module events: note them, never call back into chat here ------
    void onMembersChanged(const std::string& convoId);
    void onDeliveryState(const std::string& state);

    /// How long an add may stay unconfirmed before it is retried (the add is
    /// applied about two minutes after it is made).
    static constexpr int64_t kAddTimeoutMs = 4 * 60 * 1000;
    /// How often a live member re-adds everyone (see `Facts::refreshDue`):
    /// the first pass after the panel opens, then at this interval.
    static constexpr int64_t kRefreshMs = 10 * 60 * 1000;

private:
    bool ensureInit();
    void drainEvents();
    void loadSeen();
    void saveSeen();

    ChatPort& m_chat;
    RecordPort m_record;
    std::function<int64_t()> m_now;
    std::string m_seenPath;
    std::string m_preset;

    std::mutex m_mutex;
    bool m_initDone = false;
    bool m_sawOnline = false;

    std::mutex m_eventMutex;  // see onMembersChanged
    std::vector<std::string> m_membersChanged;
    bool m_eventSawOnline = false;

    std::string m_lastError;
    /// convoId -> when our add was accepted.
    std::map<std::string, int64_t> m_addsInFlight;
    /// convoId -> when every wanted address was last (re-)added.
    std::map<std::string, int64_t> m_lastRefresh;
    /// rid -> a group we created whose id is not yet in the record.
    std::map<std::string, std::string> m_created;
    /// rid -> the recorded group, when this installation is live in it.
    std::map<std::string, std::string> m_convo;
    /// rid -> {"<did>"|"group": at}.
    nlohmann::json m_seen = nlohmann::json::object();
};

} // namespace radicle::chat
