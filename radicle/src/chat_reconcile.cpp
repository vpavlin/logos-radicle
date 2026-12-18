#include "chat_reconcile.h"

#include <algorithm>
#include <set>

namespace radicle::chat {

const char* stateName(State s)
{
    switch (s) {
    case State::Unavailable:    return "unavailable";
    case State::NotDelegate:    return "notDelegate";
    case State::Offline:        return "offline";
    case State::NeedAddress:    return "needAddress";
    case State::Creating:       return "creating";
    case State::WaitingInvite:  return "waitingInvite";
    case State::ReinviteNeeded: return "reinviteNeeded";
    case State::Inviting:       return "inviting";
    case State::Ready:          return "ready";
    }
    return "unavailable";
}

namespace {

Decision say(State s, std::string reason)
{
    Decision d;
    d.state = s;
    d.reason = std::move(reason);
    return d;
}

} // namespace

Decision decide(const Facts& f)
{
    // Order matters: each check is a precondition of every one below it, so
    // the first that fails is the thing the user has to fix first.
    if (!f.chatAvailable)
        return say(State::Unavailable,
                   "Logos Chat (chat_module) is not available in this Basecamp.");
    if (!f.localSource)
        return say(State::Unavailable,
                   "Maintainers chat needs the Local source: it reads and signs "
                   "this repository's identity document with your Radicle key.");
    if (!f.isDelegate)
        return say(State::NotDelegate,
                   "Only the repository's delegates (maintainers) are in its chat.");
    if (!f.networkUp || f.myAddress.empty())
        return say(State::Offline, "Waiting for the Logos Delivery node to come online.");

    const bool live = f.held && !f.historyOnly;

    // Our address must be in the document for anyone to invite us. Once we
    // are live in the group it no longer gates chatting, so it is not shown
    // as a blocker then (a stale entry only stops a future re-invite).
    if (f.myPublished != f.myAddress && !live) {
        Decision d = say(State::NeedAddress,
                         f.myPublished.empty()
                             ? "Publish your chat address to this repository so the other "
                               "maintainers can invite you."
                             : "The chat address published for you is not this "
                               "installation's; publish it again.");
        if (!f.canSign)
            d.reason += " Your Radicle key is locked: run `rad auth` first.";
        return d;
    }

    if (f.recordedConvo.empty()) {
        if (f.createInFlight)
            return say(State::Creating, "Creating the maintainers group…");
        if (!f.canSign)
            return say(State::Unavailable,
                       "No maintainers group yet, and recording one needs your Radicle "
                       "key: run `rad auth`.");
        Decision d = say(State::Creating, "Creating the maintainers group…");
        d.action = Action::CreateGroup;
        return d;
    }

    // A group is recorded. Never create another one from here on: the record,
    // not a group name, says which group is the maintainers'.
    if (!f.held)
        return say(State::WaitingInvite,
                   "Waiting for another maintainer to invite you (adds take about two "
                   "minutes once they open the app).");
    if (f.historyOnly)
        return say(State::ReinviteNeeded,
                   "Can't send: this installation is new since the group was joined. "
                   "Another maintainer's app re-invites you when they open it.");

    const std::set<std::string> have(f.roster.begin(), f.roster.end());
    std::vector<std::string> missing;
    std::set<std::string> queued;
    for (const auto& a : f.wanted) {
        if (a.empty() || a == f.myAddress || have.count(a) || queued.count(a))
            continue;
        queued.insert(a);
        missing.push_back(a);
    }

    if (!missing.empty()) {
        if (f.addInFlight || f.rosterHasPending)
            return say(State::Inviting, "Inviting maintainers (about two minutes)…");
        Decision d = say(State::Inviting, "Inviting maintainers (about two minutes)…");
        d.action = Action::AddMembers;
        d.add = std::move(missing);
        return d;
    }
    if (f.rosterHasPending)
        return say(State::Inviting, "Inviting maintainers (about two minutes)…");
    Decision d = say(State::Ready, "");
    if (f.refreshDue && !f.addInFlight) {
        std::set<std::string> again;
        for (const auto& a : f.wanted)
            if (!a.empty() && a != f.myAddress && again.insert(a).second)
                d.add.push_back(a);
        if (!d.add.empty())
            d.action = Action::AddMembers;
    }
    return d;
}

} // namespace radicle::chat
