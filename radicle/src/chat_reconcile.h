#pragma once

#include <string>
#include <vector>

namespace radicle::chat {

/**
 * What the reconcile loop knows about one repository's maintainers chat at a
 * given moment. Gathered by `MaintainersChat` from three places — the
 * repository's identity document (`xyz.logos.chat`, already verified), the
 * module's own capabilities, and `chat_module` — and handed to `decide()`,
 * which is a pure function so the loop's every branch is a table row in a test.
 *
 * The loop follows the logos-chat skill's §3.2. See
 * `docs/maintainers-chat.md` for the reasoning behind each state.
 */
struct Facts {
    // --- this module --------------------------------------------------------
    /// chat_module answered and `init()` was accepted. False when the module
    /// is not installed, not reachable yet, or refused init.
    bool chatAvailable = false;
    /// The source is Local (the user's own Radicle home), the only one with a
    /// signing key and an identity document this client can write.
    bool localSource = false;
    /// The Radicle key can sign right now (`canWriteLocal`).
    bool canSign = false;

    // --- the identity document ---------------------------------------------
    /// This node's DID is one of the repository's current delegates.
    bool isDelegate = false;
    /// The chat address the document carries for this delegate, verified. ""
    /// when there is none (or it did not verify).
    std::string myPublished;
    /// The recorded maintainers group, verified. "" when none.
    std::string recordedConvo;
    /// Verified chat addresses of the OTHER delegates — the invite list.
    std::vector<std::string> wanted;

    // --- chat_module --------------------------------------------------------
    /// The delivery node is usable: "online", or "offline" after having been
    /// online this session (delivery reports Disconnected for a few seconds
    /// after a start, and calls still work then).
    bool networkUp = false;
    /// `get_address()` — this account's chat address. "" before init.
    std::string myAddress;
    /// The recorded group appears in `list_conversations()`.
    bool held = false;
    /// ... and reads back `history_only` (a previous installation's).
    bool historyOnly = false;
    /// `list_group_members()` addresses, committed and pending alike.
    std::vector<std::string> roster;
    /// Any roster entry is `pending` — only invites THIS installation sent are
    /// reported, so this is "an add of ours has not been applied yet".
    bool rosterHasPending = false;
    /// An add of ours was accepted and no `members_changed` has followed it
    /// yet (bounded by the caller with a timeout, since an add that lost to a
    /// concurrent commit is dropped without an event of its own).
    bool addInFlight = false;
    /// A group of ours was created and its id is being written to the
    /// identity document.
    bool createInFlight = false;
    /// Time to re-add every wanted address even though the roster lists it.
    /// The roster names accounts, but membership is per installation: a
    /// maintainer whose app restarted is listed under the same address while
    /// their new installation is outside the group (history_only on their
    /// side). An add of an address invites every installation its account
    /// endorses, and is a no-op for one that is fully in — so a periodic
    /// re-add is how a live member re-invites a restarted one.
    bool refreshDue = false;
};

/// What the view shows. One value per screen the chat panel has.
enum class State {
    Unavailable,     ///< chat_module missing, Explore source, or key locked
    NotDelegate,     ///< this node is not a delegate of the repository
    Offline,         ///< the delivery node is not up (yet)
    NeedAddress,     ///< "set your chat address": publish it to the document
    Creating,        ///< no group recorded; creating and recording one
    WaitingInvite,   ///< a group is recorded and we have not been invited
    ReinviteNeeded,  ///< held but history_only: can't send until re-invited
    Inviting,        ///< an add is in flight (about two minutes)
    Ready,           ///< live and nobody missing
};

enum class Action {
    None,
    CreateGroup,     ///< create_group_conversation, then record its id
    AddMembers,      ///< add_group_members(recordedConvo, add) — one batched call
};

struct Decision {
    State state = State::Unavailable;
    Action action = Action::None;
    /// For AddMembers: every missing address, in one call (chat allows one
    /// pending add per installation, and a second add fails until it lands).
    std::vector<std::string> add;
    /// One sentence for the view, naming the fix where there is one.
    std::string reason;
};

/// The reconcile decision. Pure: same facts, same answer, no I/O.
Decision decide(const Facts& f);

/// The stable string the JSON contract and the view use for a state.
const char* stateName(State s);

} // namespace radicle::chat
