#include "maintainers_chat.h"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <set>

namespace radicle::chat {

using nlohmann::json;

namespace {

json parseOr(const std::string& s)
{
    json j = json::parse(s, nullptr, false);
    return j.is_discarded() ? json::object() : j;
}

std::string str(const json& j, const char* key)
{
    auto it = j.find(key);
    return (it != j.end() && it->is_string()) ? it->get<std::string>() : std::string();
}

std::string err(const std::string& msg)
{
    return json{{"error", msg}}.dump();
}

} // namespace

MaintainersChat::MaintainersChat(ChatPort& chat, RecordPort record,
                                 std::function<int64_t()> now, std::string seenPath)
    : m_chat(chat)
    , m_record(std::move(record))
    , m_now(std::move(now))
    , m_seenPath(std::move(seenPath))
{
    loadSeen();
}

void MaintainersChat::loadSeen()
{
    if (m_seenPath.empty())
        return;
    std::ifstream in(m_seenPath);
    if (!in)
        return;
    json j = json::parse(in, nullptr, false);
    if (j.is_object())
        m_seen = j;
}

void MaintainersChat::saveSeen()
{
    if (m_seenPath.empty())
        return;
    const std::string tmp = m_seenPath + ".tmp";
    {
        std::ofstream out(tmp, std::ios::trunc);
        if (!out)
            return;
        out << m_seen.dump();
    }
    std::rename(tmp.c_str(), m_seenPath.c_str());
}

bool MaintainersChat::ensureInit()
{
    if (!m_chat.reachable())
        return false;
    if (m_initDone)
        return true;
    // init() while already initialised (by the Chat app, sharing this
    // installation) succeeds and ignores the preset; it is called anyway
    // because the Chat app may never have been opened. A refusal — the first
    // calls after load can be — is retried on the next pass, not reported as
    // the screen's state.
    CallResult r = m_chat.init(m_preset);
    if (!r.ok) {
        m_lastError = "chat_module init: " + r.error;
        return false;
    }
    m_initDone = true;
    return true;
}

// Event handlers take only m_eventMutex, never m_mutex: a chat_module event
// can be dispatched while a synchronous call made under m_mutex is waiting on
// the same thread, and a handler that took m_mutex there would deadlock. The
// noted events are applied at the start of the next pass.
void MaintainersChat::onMembersChanged(const std::string& convoId)
{
    std::lock_guard<std::mutex> lock(m_eventMutex);
    m_membersChanged.push_back(convoId);
}

void MaintainersChat::onDeliveryState(const std::string& state)
{
    std::lock_guard<std::mutex> lock(m_eventMutex);
    if (state == "online")
        m_eventSawOnline = true;
}

void MaintainersChat::drainEvents()
{
    std::vector<std::string> changed;
    bool online = false;
    {
        std::lock_guard<std::mutex> lock(m_eventMutex);
        changed.swap(m_membersChanged);
        online = m_eventSawOnline;
    }
    for (const auto& c : changed)
        m_addsInFlight.erase(c);
    if (online)
        m_sawOnline = true;
}

std::string MaintainersChat::state(const std::string& rid, const SourceFacts& src)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    drainEvents();
    const int64_t now = m_now();

    json out = {{"rid", rid}};
    Facts f;
    f.localSource = src.localSource;
    f.canSign = src.canSign;

    // --- the identity document ---------------------------------------------
    json rec = json::object();
    if (src.localSource) {
        json seen = m_seen.contains(rid) ? m_seen[rid] : json::object();
        rec = parseOr(m_record.get(rid, now, seen.dump()));
        if (rec.contains("error")) {
            out["state"] = stateName(State::Unavailable);
            out["reason"] = str(rec, "error");
            return out.dump();
        }
    }
    const std::string self = str(rec, "self");
    f.isDelegate = rec.value("isDelegate", false);

    std::map<std::string, std::string> chatOf;  // did -> verified address
    std::map<std::string, std::string> didOf;   // address -> did
    json seenNow = m_seen.contains(rid) ? m_seen[rid] : json::object();
    bool seenChanged = false;
    for (const auto& m : rec.value("members", json::array())) {
        const std::string did = str(m, "did"), addr = str(m, "chat");
        const int64_t at = m.value("at", int64_t{0});
        chatOf[did] = addr;
        didOf[addr] = did;
        if (did == self)
            f.myPublished = addr;
        else
            f.wanted.push_back(addr);
        if (seenNow.value(did, int64_t{0}) < at) {
            seenNow[did] = at;
            seenChanged = true;
        }
    }
    if (rec.contains("group") && rec["group"].is_object()) {
        f.recordedConvo = str(rec["group"], "convoId");
        const int64_t at = rec["group"].value("at", int64_t{0});
        if (seenNow.value("group", int64_t{0}) < at) {
            seenNow["group"] = at;
            seenChanged = true;
        }
    }
    if (seenChanged) {
        m_seen[rid] = seenNow;
        saveSeen();
    }

    // A group we created that the record names now is recorded; one the
    // record does NOT name lost to another delegate's — the record decides,
    // and ours is simply never used again.
    if (auto it = m_created.find(rid); it != m_created.end() && !f.recordedConvo.empty())
        m_created.erase(it);
    f.createInFlight = m_created.count(rid) > 0;

    // --- chat_module ----------------------------------------------------------
    std::vector<Member> roster;
    f.chatAvailable = ensureInit();
    std::string delivery;
    if (f.chatAvailable) {
        delivery = m_chat.deliveryState();
        if (delivery == "online")
            m_sawOnline = true;
        f.networkUp = delivery == "online" || (delivery == "offline" && m_sawOnline);
        f.myAddress = m_chat.address();
        if (!f.recordedConvo.empty()) {
            for (const auto& c : m_chat.conversations()) {
                if (c.convoId == f.recordedConvo) {
                    f.held = true;
                    f.historyOnly = c.historyOnly;
                }
            }
            if (f.held && !f.historyOnly) {
                roster = m_chat.members(f.recordedConvo);
                for (const auto& r : roster) {
                    f.roster.push_back(r.address);
                    f.rosterHasPending = f.rosterHasPending || r.pending;
                }
            }
        }
        auto last = m_lastRefresh.find(f.recordedConvo);
        f.refreshDue = last == m_lastRefresh.end() || now - last->second >= kRefreshMs;
        auto inflight = m_addsInFlight.find(f.recordedConvo);
        if (inflight != m_addsInFlight.end()) {
            if (now - inflight->second < kAddTimeoutMs)
                f.addInFlight = true;
            else
                m_addsInFlight.erase(inflight);
        }
    }

    // --- decide, and act at most once ---------------------------------------
    Decision d = decide(f);
    // A create whose record write failed is retried as a record write: the
    // group already exists, and creating another is exactly what must not
    // happen.
    if (d.action == Action::CreateGroup || (d.state == State::Creating && f.createInFlight)) {
        std::string created = m_created.count(rid) ? m_created[rid] : std::string();
        if (created.empty()) {
            const std::string name = str(rec, "name");
            CallResult r = m_chat.createGroup(
                (name.empty() ? rid : name) + " maintainers",
                "Radicle repository " + rid);
            if (r.ok && !r.value.empty())
                m_created[rid] = created = r.value;
            else
                m_lastError = "create group: " + r.error;
        }
        if (!created.empty()) {
            json w = parseOr(m_record.recordGroup(rid, created, now));
            if (w.contains("error")) {
                const std::string e = str(w, "error");
                m_lastError = "record group: " + e;
                // Another delegate's group got there first: theirs is the one.
                if (e.find("already recorded") != std::string::npos)
                    m_created.erase(rid);
            } else {
                // Recorded (adopted, or pending other delegates' acceptance —
                // which the read path already counts). The next pass sees it.
                d.state = State::Creating;
            }
        }
    } else if (d.action == Action::AddMembers) {
        CallResult r = m_chat.addMembers(f.recordedConvo, d.add);
        // Whatever the outcome, the next refresh is an interval away: a
        // refused add is retried by the missing-member path, not every pass.
        m_lastRefresh[f.recordedConvo] = now;
        if (r.ok) {
            // A refresh that named only full members changes nothing and
            // raises no members_changed, so only a real invite is in flight.
            if (d.state != State::Ready)
                m_addsInFlight[f.recordedConvo] = now;
        } else {
            m_lastError = "invite: " + r.error;
            // "an earlier add is still to be applied" is an add of ours in
            // flight that this process did not see start (e.g. the Chat app's).
            if (r.error.find("still") != std::string::npos)
                m_addsInFlight[f.recordedConvo] = now;
        }
    }

    // --- what the view renders ----------------------------------------------
    out["state"] = stateName(d.state);
    out["reason"] = d.reason;
    out["convoId"] = f.recordedConvo;
    out["myAddress"] = f.myAddress;
    out["myPublished"] = f.myPublished;
    out["self"] = self;
    out["deliveryState"] = delivery;
    out["canPublish"] = f.localSource && f.canSign && f.isDelegate && !f.myAddress.empty()
                        && f.myPublished != f.myAddress;
    out["lastError"] = m_lastError;

    std::set<std::string> committed, pending;
    for (const auto& r : roster)
        (r.pending ? pending : committed).insert(r.address);
    json members = json::array();
    json without = json::array();
    for (const auto& did : rec.value("delegates", json::array())) {
        const std::string d2 = did.is_string() ? did.get<std::string>() : std::string();
        auto it = chatOf.find(d2);
        if (it == chatOf.end()) {
            without.push_back(d2);
            continue;
        }
        members.push_back({{"did", d2},
                           {"chat", it->second},
                           {"self", d2 == self},
                           {"inGroup", committed.count(it->second) > 0},
                           {"pending", pending.count(it->second) > 0}});
    }
    out["members"] = members;
    out["delegatesWithoutAddress"] = without;
    out["rejected"] = rec.value("rejected", json::array());
    out["pendingRevisions"] = rec.value("pending", json::array());
    // Display names only; keep just string values (the record is untrusted input).
    json aliases = json::object();
    if (auto a = rec.find("aliases"); a != rec.end() && a->is_object())
        for (auto it = a->begin(); it != a->end(); ++it)
            if (it.value().is_string()) aliases[it.key()] = it.value();
    out["aliases"] = aliases;

    json msgs = json::array();
    if (f.chatAvailable && f.held) {
        for (const auto& m : m_chat.messages(f.recordedConvo)) {
            auto who = didOf.find(m.sender);
            msgs.push_back({{"fromSelf", m.fromSelf},
                            {"content", m.content},
                            {"timestampMs", m.timestampMs},
                            {"sender", m.fromSelf ? f.myAddress : m.sender},
                            {"senderDid", m.fromSelf ? self
                                          : (who != didOf.end() ? who->second : "")},
                            {"delivered", m.delivered}});
        }
    }
    out["messages"] = msgs;
    m_convo[rid] = f.held && !f.historyOnly ? f.recordedConvo : std::string();
    return out.dump();
}

std::string MaintainersChat::publishAddress(const std::string& rid, const SourceFacts& src)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!src.localSource || !src.canSign)
        return err("publishing a chat address needs the Local source and an unlocked "
                   "Radicle key");
    if (!ensureInit())
        return err("Logos Chat is not available yet");
    const std::string addr = m_chat.address();
    if (addr.empty())
        return err("Logos Chat has no address yet; wait for it to come online");
    return m_record.publish(rid, addr, m_now());
}

std::string MaintainersChat::acceptRevision(const std::string& rid, const std::string& revision,
                                            const SourceFacts& src)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!src.localSource || !src.canSign)
        return err("accepting a revision needs the Local source and an unlocked Radicle key");
    return m_record.accept(rid, revision, m_now());
}

std::string MaintainersChat::send(const std::string& rid, const std::string& text)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_convo.find(rid);
    if (it == m_convo.end() || it->second.empty())
        return err("you can't send to this repository's group yet");
    if (text.find_first_not_of(" \t\r\n") == std::string::npos)
        return err("a message needs some text");
    CallResult r = m_chat.send(it->second, text);
    if (!r.ok)
        return err(r.error.empty() ? "send failed" : r.error);
    return json{{"sent", true}}.dump();
}

} // namespace radicle::chat
