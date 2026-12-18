// The maintainers-chat reconcile loop (logos-chat skill §3.2).
//
// Two layers:
//  - `decide()` is pure, so every branch of the loop is one row of a table:
//    the facts in, the state and action out.
//  - `MaintainersChat` with a fake chat_module and a fake identity document,
//    for the sequences a single row cannot show: A creates and records, B
//    joins without creating; a failed record write is retried without a
//    second group; a lost create race defers to the record; an add in flight
//    is not repeated.
//
// The fakes return input-dependent data (the roster depends on what was
// added, the record on what was written), so "did the second pass see the
// first pass's write" is an assertion about the code, not about the fake.

#include <logos_test.h>

#include "chat_reconcile.h"
#include "maintainers_chat.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <map>
#include <string>
#include <vector>

using namespace radicle::chat;
using nlohmann::json;

namespace {

/// Facts for a delegate who is online, has published this installation's
/// address, and holds the recorded group live with everyone in it. Each row
/// below changes what it is about from here.
Facts ready()
{
    Facts f;
    f.chatAvailable = true;
    f.localSource = true;
    f.canSign = true;
    f.isDelegate = true;
    f.networkUp = true;
    f.myAddress = "me";
    f.myPublished = "me";
    f.recordedConvo = "g1";
    f.held = true;
    f.wanted = {"bob", "carol"};
    f.roster = {"me", "bob", "carol"};
    return f;
}

struct Row {
    const char* name;
    Facts facts;
    State state;
    Action action;
    std::vector<std::string> add;
};

} // namespace

LOGOS_TEST(decide_covers_every_branch_of_the_reconcile_loop)
{
    std::vector<Row> rows;
    auto row = [&](const char* name, State s, Action a, std::vector<std::string> add,
                   auto edit) {
        Facts f = ready();
        edit(f);
        rows.push_back({name, f, s, a, std::move(add)});
    };

    row("chat_module missing", State::Unavailable, Action::None, {},
        [](Facts& f) { f.chatAvailable = false; });
    row("Explore source: no identity document to sign", State::Unavailable, Action::None, {},
        [](Facts& f) { f.localSource = false; });
    row("not a delegate", State::NotDelegate, Action::None, {},
        [](Facts& f) { f.isDelegate = false; });
    row("1. wait for online", State::Offline, Action::None, {},
        [](Facts& f) { f.networkUp = false; });
    row("no chat address yet (before init settles)", State::Offline, Action::None, {},
        [](Facts& f) { f.myAddress.clear(); });
    row("address not published, not in a group", State::NeedAddress, Action::None, {},
        [](Facts& f) { f.myPublished.clear(); f.held = false; });
    row("published address is another installation's", State::NeedAddress, Action::None, {},
        [](Facts& f) { f.myPublished = "old"; f.held = false; });
    row("unpublished but already live in the group: chatting is not blocked",
        State::Ready, Action::None, {},
        [](Facts& f) { f.myPublished.clear(); });
    row("nothing recorded: create (only a delegate gets here)", State::Creating,
        Action::CreateGroup, {},
        [](Facts& f) { f.recordedConvo.clear(); f.held = false; });
    row("nothing recorded, our create is being recorded: don't create again",
        State::Creating, Action::None, {},
        [](Facts& f) { f.recordedConvo.clear(); f.held = false; f.createInFlight = true; });
    row("nothing recorded, key locked: can't record, so don't create",
        State::Unavailable, Action::None, {},
        [](Facts& f) { f.recordedConvo.clear(); f.held = false; f.canSign = false; });
    row("recorded but not held: wait for the invite, NEVER create",
        State::WaitingInvite, Action::None, {},
        [](Facts& f) { f.held = false; f.roster.clear(); });
    row("held but history_only: wait for a re-invite", State::ReinviteNeeded,
        Action::None, {},
        [](Facts& f) { f.historyOnly = true; f.roster.clear(); });
    row("held and live, two missing: ONE batched add", State::Inviting,
        Action::AddMembers, {"bob", "carol"},
        [](Facts& f) { f.roster = {"me"}; });
    row("missing, but an add of ours is pending: don't add again", State::Inviting,
        Action::None, {},
        [](Facts& f) { f.roster = {"me", "bob"}; f.rosterHasPending = true; });
    row("missing, add accepted and not yet applied: don't add again", State::Inviting,
        Action::None, {},
        [](Facts& f) { f.roster = {"me"}; f.addInFlight = true; });
    row("a dropped add (no pending, timed out): retry what is missing",
        State::Inviting, Action::AddMembers, {"carol"},
        [](Facts& f) { f.roster = {"me", "bob"}; });
    row("my own address and duplicates are never invited", State::Inviting,
        Action::AddMembers, {"bob"},
        [](Facts& f) { f.roster = {"me", "carol"}; f.wanted = {"me", "bob", "bob", ""}; });
    row("everyone in, own add still pending", State::Inviting, Action::None, {},
        [](Facts& f) { f.rosterHasPending = true; });
    row("everyone in", State::Ready, Action::None, {}, [](Facts&) {});
    row("everyone in, refresh due: re-add all (re-invites a restarted member)",
        State::Ready, Action::AddMembers, {"bob", "carol"},
        [](Facts& f) { f.refreshDue = true; });
    row("refresh due but an add is in flight: wait", State::Ready, Action::None, {},
        [](Facts& f) { f.refreshDue = true; f.addInFlight = true; });
    row("members outside the wanted list (lost a role) stay: no removal",
        State::Ready, Action::None, {},
        [](Facts& f) { f.wanted = {"bob"}; });

    for (const auto& r : rows) {
        const Decision d = decide(r.facts);
        if (d.state != r.state || d.action != r.action || d.add != r.add) {
            std::string got = std::string(stateName(d.state)) + "/"
                              + std::to_string(static_cast<int>(d.action));
            for (const auto& a : d.add)
                got += " " + a;
            LOGOS_ASSERT_EQ(std::string(r.name) + " -> " + got,
                            std::string(r.name) + " -> expected "
                                + stateName(r.state) + "/"
                                + std::to_string(static_cast<int>(r.action)));
        }
        LOGOS_ASSERT_TRUE(r.state == State::Ready || !d.reason.empty());
    }
}

// ---------------------------------------------------------------------------
// MaintainersChat against fakes
// ---------------------------------------------------------------------------

namespace {

/// One shared "network": groups and who is in them, across fake installations.
struct FakeNet {
    int nextGroup = 1;
    std::map<std::string, std::vector<std::string>> groups;  // convo -> addresses
};

class FakeChat : public ChatPort {
public:
    FakeChat(FakeNet& net, std::string addr) : m_net(net), m_addr(std::move(addr)) {}

    bool reachable() override { return reachableNow; }
    CallResult init(const std::string&) override
    {
        ++inits;
        if (refuseInits > 0) {
            --refuseInits;
            return {false, "", "auth token not recognized"};
        }
        return {true, "", ""};
    }
    std::string deliveryState() override { return delivery; }
    std::string address() override { return m_addr; }
    std::vector<Conversation> conversations() override
    {
        std::vector<Conversation> out;
        for (const auto& [id, who] : m_net.groups)
            for (const auto& a : who)
                if (a == m_addr)
                    out.push_back({id, historyOnly});
        return out;
    }
    std::vector<Member> members(const std::string& c) override
    {
        std::vector<Member> out;
        for (const auto& a : m_net.groups[c])
            out.push_back({a, false});
        for (const auto& a : pendingAdds[c])
            out.push_back({a, true});
        return out;
    }
    std::vector<Message> messages(const std::string& c) override { return sent[c]; }
    CallResult createGroup(const std::string& name, const std::string&) override
    {
        ++creates;
        lastName = name;
        const std::string id = "g" + std::to_string(m_net.nextGroup++);
        m_net.groups[id] = {m_addr};
        return {true, id, ""};
    }
    CallResult addMembers(const std::string& c, const std::vector<std::string>& a) override
    {
        adds.push_back(a);
        std::vector<std::string> fresh;
        for (const auto& x : a)
            if (std::find(m_net.groups[c].begin(), m_net.groups[c].end(), x)
                == m_net.groups[c].end())
                fresh.push_back(x);
        if (fresh.empty())
            return {true, "", ""};  // only current members: does nothing
        if (!pendingAdds[c].empty())
            return {false, "", "an earlier add is still to be applied"};
        pendingAdds[c] = fresh;
        return {true, "", ""};
    }
    CallResult send(const std::string& c, const std::string& t) override
    {
        sent[c].push_back({true, t, 1, "", false});
        return {true, "", ""};
    }
    /// The two minutes pass: pending adds land.
    void applyAdds()
    {
        for (auto& [c, who] : pendingAdds) {
            for (const auto& a : who)
                m_net.groups[c].push_back(a);
            who.clear();
        }
    }

    bool reachableNow = true;
    int refuseInits = 0;
    int inits = 0;
    int creates = 0;
    bool historyOnly = false;
    std::string delivery = "online";
    std::string lastName;
    std::vector<std::vector<std::string>> adds;
    std::map<std::string, std::vector<std::string>> pendingAdds;
    std::map<std::string, std::vector<Message>> sent;

private:
    FakeNet& m_net;
    std::string m_addr;
};

/// One repository's identity document, shared by both delegates (as if every
/// write were fetched by the other at once). Verification is the Rust side's
/// job and tested there; this fake stores what was written.
struct FakeDoc {
    std::vector<std::string> delegates = {"did:a", "did:b"};
    std::map<std::string, std::string> addresses;  // did -> chat
    std::string group;
    int groupWrites = 0;
    bool failNextGroupWrite = false;

    RecordPort portFor(const std::string& self)
    {
        RecordPort p;
        p.get = [this, self](const std::string& rid, int64_t, const std::string&) {
            json members = json::array();
            for (const auto& [did, chat] : addresses)
                members.push_back({{"did", did}, {"chat", chat}, {"at", 1}});
            json g = group.empty()
                         ? json(nullptr)
                         : json{{"convoId", group}, {"by", "did:a"}, {"at", 1}};
            bool isDelegate = false;
            for (const auto& d : delegates)
                isDelegate = isDelegate || d == self;
            return json{{"rid", rid}, {"name", "heartwood"}, {"self", self},
                        {"delegates", delegates}, {"isDelegate", isDelegate},
                        {"members", members}, {"group", g},
                        {"rejected", json::array()}, {"pending", json::array()}}
                .dump();
        };
        p.publish = [this, self](const std::string&, const std::string& chat, int64_t) {
            addresses[self] = chat;
            return json{{"revision", "r"}, {"adopted", true}}.dump();
        };
        p.recordGroup = [this](const std::string&, const std::string& convo, int64_t) {
            if (failNextGroupWrite) {
                failNextGroupWrite = false;
                return json{{"error", "could not propose the identity revision"}}.dump();
            }
            if (!group.empty() && group != convo)
                return json{{"error", "a maintainers group is already recorded (" + group
                                          + "); join it instead"}}
                    .dump();
            group = convo;
            ++groupWrites;
            return json{{"revision", "r"}, {"adopted", true}}.dump();
        };
        p.accept = [](const std::string&, const std::string&, int64_t) {
            return json{{"adopted", true}}.dump();
        };
        return p;
    }
};

const SourceFacts kLocal{true, true};
const std::string kRid = "rad:z3gqcJUoA1n9HaHKufZs5FCSGazv5";

json pass(MaintainersChat& m) { return json::parse(m.state(kRid, kLocal)); }

int64_t fixedNow() { return 1'000'000; }

} // namespace

LOGOS_TEST(a_creates_and_records_and_b_joins_without_creating)
{
    FakeNet net;
    FakeDoc doc;
    FakeChat chatA(net, "addr-a"), chatB(net, "addr-b");
    MaintainersChat a(chatA, doc.portFor("did:a"), fixedNow, "");
    MaintainersChat b(chatB, doc.portFor("did:b"), fixedNow, "");

    LOGOS_ASSERT_EQ(pass(a)["state"].get<std::string>(), std::string("needAddress"));
    LOGOS_ASSERT_FALSE(json::parse(a.publishAddress(kRid, kLocal)).contains("error"));
    LOGOS_ASSERT_FALSE(json::parse(b.publishAddress(kRid, kLocal)).contains("error"));

    // A opens first: nothing recorded, so A creates and records.
    json sa = pass(a);
    LOGOS_ASSERT_EQ(chatA.creates, 1);
    LOGOS_ASSERT_EQ(doc.group, std::string("g1"));
    LOGOS_ASSERT_EQ(chatA.lastName, std::string("heartwood maintainers"));

    // B opens: the group is recorded and B does not hold it — B waits.
    json sb = pass(b);
    LOGOS_ASSERT_EQ(sb["state"].get<std::string>(), std::string("waitingInvite"));
    LOGOS_ASSERT_EQ(chatB.creates, 0);

    // A's next pass invites B, once.
    sa = pass(a);
    LOGOS_ASSERT_EQ(sa["state"].get<std::string>(), std::string("inviting"));
    LOGOS_ASSERT_EQ(chatA.adds.size(), size_t{1});
    LOGOS_ASSERT_TRUE(chatA.adds[0] == std::vector<std::string>{"addr-b"});
    pass(a);
    LOGOS_ASSERT_EQ(chatA.adds.size(), size_t{1});  // not repeated while in flight

    // Two minutes later the add lands; both are ready, nobody created twice.
    chatA.applyAdds();
    a.onMembersChanged("g1");
    LOGOS_ASSERT_EQ(pass(a)["state"].get<std::string>(), std::string("ready"));
    sb = pass(b);
    LOGOS_ASSERT_EQ(sb["state"].get<std::string>(), std::string("ready"));
    LOGOS_ASSERT_EQ(chatB.creates, 0);
    LOGOS_ASSERT_EQ(doc.groupWrites, 1);

    // The member list marks both as in the group.
    int inGroup = 0;
    for (const auto& m : sb["members"])
        inGroup += m["inGroup"].get<bool>() ? 1 : 0;
    LOGOS_ASSERT_EQ(inGroup, 2);

    // B can send now.
    LOGOS_ASSERT_FALSE(json::parse(b.send(kRid, "hi")).contains("error"));
}

LOGOS_TEST(a_failed_record_write_is_retried_without_a_second_group)
{
    FakeNet net;
    FakeDoc doc;
    doc.addresses["did:a"] = "addr-a";
    doc.failNextGroupWrite = true;
    FakeChat chatA(net, "addr-a");
    MaintainersChat a(chatA, doc.portFor("did:a"), fixedNow, "");

    pass(a);
    LOGOS_ASSERT_EQ(chatA.creates, 1);
    LOGOS_ASSERT_TRUE(doc.group.empty());
    pass(a);
    LOGOS_ASSERT_EQ(chatA.creates, 1);  // retried the record, not the create
    LOGOS_ASSERT_EQ(doc.group, std::string("g1"));
}

LOGOS_TEST(a_lost_create_race_defers_to_the_recorded_group)
{
    FakeNet net;
    FakeDoc doc;
    doc.addresses = {{"did:a", "addr-a"}, {"did:b", "addr-b"}};
    FakeChat chatA(net, "addr-a"), chatB(net, "addr-b");
    MaintainersChat a(chatA, doc.portFor("did:a"), fixedNow, "");
    // B "created" a group in the same instant and recorded it first.
    net.groups["gB"] = {"addr-b"};
    doc.group = "gB";
    // A's record shows gB, so A never creates.
    json sa = pass(a);
    LOGOS_ASSERT_EQ(sa["state"].get<std::string>(), std::string("waitingInvite"));
    LOGOS_ASSERT_EQ(chatA.creates, 0);
}

LOGOS_TEST(a_refused_first_init_is_retried_on_the_next_pass)
{
    FakeNet net;
    FakeDoc doc;
    FakeChat chatA(net, "addr-a");
    chatA.refuseInits = 1;
    MaintainersChat a(chatA, doc.portFor("did:a"), fixedNow, "");
    LOGOS_ASSERT_EQ(pass(a)["state"].get<std::string>(), std::string("unavailable"));
    LOGOS_ASSERT_EQ(pass(a)["state"].get<std::string>(), std::string("needAddress"));
    LOGOS_ASSERT_EQ(chatA.inits, 2);
    pass(a);
    LOGOS_ASSERT_EQ(chatA.inits, 2);  // never re-init once it succeeded
}

LOGOS_TEST(a_restarted_installation_waits_for_a_reinvite_and_others_reinvite_it)
{
    FakeNet net;
    FakeDoc doc;
    doc.addresses = {{"did:a", "addr-a"}, {"did:b", "addr-b"}};
    doc.group = "g1";
    net.groups["g1"] = {"addr-a", "addr-b"};  // the roster names B's account
    FakeChat chatA(net, "addr-a"), chatB(net, "addr-b");
    chatB.historyOnly = true;  // B restarted: a new installation
    MaintainersChat a(chatA, doc.portFor("did:a"), fixedNow, "");
    MaintainersChat b(chatB, doc.portFor("did:b"), fixedNow, "");

    LOGOS_ASSERT_EQ(pass(b)["state"].get<std::string>(), std::string("reinviteNeeded"));
    LOGOS_ASSERT_TRUE(json::parse(b.send(kRid, "x")).contains("error"));
    LOGOS_ASSERT_EQ(chatB.creates, 0);

    // A opens the panel: B's address is in the roster, so nothing is
    // "missing", but the first pass's refresh re-adds it — which is what
    // invites B's new installation.
    LOGOS_ASSERT_EQ(pass(a)["state"].get<std::string>(), std::string("ready"));
    LOGOS_ASSERT_EQ(chatA.adds.size(), size_t{1});
    LOGOS_ASSERT_TRUE(chatA.adds[0] == std::vector<std::string>{"addr-b"});
    // ...and not again on every poll.
    pass(a);
    LOGOS_ASSERT_EQ(chatA.adds.size(), size_t{1});
}

LOGOS_TEST(not_a_delegate_and_explore_never_touch_chat_writes)
{
    FakeNet net;
    FakeDoc doc;
    FakeChat chatC(net, "addr-c");
    MaintainersChat c(chatC, doc.portFor("did:c"), fixedNow, "");
    LOGOS_ASSERT_EQ(pass(c)["state"].get<std::string>(), std::string("notDelegate"));
    json explore = json::parse(c.state(kRid, SourceFacts{false, false}));
    LOGOS_ASSERT_EQ(explore["state"].get<std::string>(), std::string("unavailable"));
    LOGOS_ASSERT_EQ(chatC.creates, 0);
    LOGOS_ASSERT_TRUE(json::parse(c.publishAddress(kRid, SourceFacts{false, false}))
                          .contains("error"));
}
