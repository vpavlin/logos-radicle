#include <logos_test.h>

#include "node_config.h"
#include "radicle_impl.h"
#include "seed_client.h"

#include <nlohmann/json.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <sys/stat.h>
#include <system_error>
#include <utility>
#include <vector>

using namespace radicle;

// ---------------------------------------------------------------------------
// RadicleImpl — the module's actual public API surface.
//
// Before this file existed, radicle_impl.cpp was absent from MODULE_SOURCES
// here and no test file mentioned RadicleImpl at all: none of its 28 public
// methods had a single line of test coverage. The deeper reason it could not
// be tested is that its dependencies (a SeedClient and a LocalStore/
// LocalReader/LocalWriter trio) used to be function-local `static`s built once
// per process on first use — so even a test that constructed a RadicleImpl
// would be at the mercy of whichever earlier test had already touched the
// singletons and fixed their RAD_HOME. RadicleImpl now takes its dependencies
// through its constructor (defaulted for production callers), so every test
// below builds its own independent instance against its own scratch home.
// ---------------------------------------------------------------------------

namespace {

/// Points RAD_HOME at a scratch directory for the duration of a test. Mirrors
/// test_local_store.cpp's helper of the same name/shape exactly, so the two
/// files read the same at a glance.
struct ScopedRadHome {
    std::string dir;
    std::string previous;
    bool hadPrevious = false;

    explicit ScopedRadHome(const std::string& name)
    {
        const char* base = std::getenv("TMPDIR");
        dir = std::string(base ? base : "/tmp") + "/radicle-impl-test-" + name;
        ::mkdir(dir.c_str(), 0755);

        if (const char* old = std::getenv("RAD_HOME")) {
            previous = old;
            hadPrevious = true;
        }
        ::setenv("RAD_HOME", dir.c_str(), 1);
    }

    ~ScopedRadHome()
    {
        if (hadPrevious) ::setenv("RAD_HOME", previous.c_str(), 1);
        else             ::unsetenv("RAD_HOME");
    }

    void makeStorage() { ::mkdir((dir + "/storage").c_str(), 0755); }

    /// Empty the directory and lay down the four subdirectories
    /// `radicle::profile::Home::load` requires — a home the seeding store will
    /// open, with no identity in it.
    ///
    /// Emptied first because this directory is named per test and outlives it: a
    /// policy store left by the previous run would make a "seeds exactly one
    /// entry" assertion depend on what ran before.
    void makeFreshHome()
    {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
        ::mkdir(dir.c_str(), 0755);
        for (const char* sub : {"/storage", "/keys", "/node", "/cobs"})
            ::mkdir((dir + sub).c_str(), 0755);
    }

    void writeConfig(const std::string& contents) const
    {
        std::ofstream out(dir + "/config.json", std::ios::trunc);
        out << contents;
    }

    std::string readConfig() const
    {
        std::ifstream in(dir + "/config.json", std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
};

/// Points XDG_DATA_HOME at a scratch directory, so `settingsPathFromEnv()` —
/// and therefore the zero-argument `RadicleImpl()` production constructor —
/// resolves to a settings file this test owns.
///
/// Every other test here injects a SettingsStore through
/// setDependenciesForTest(), which is the right shape for almost everything.
/// It cannot reach one thing: `storeForSettings()` runs in the CONSTRUCTOR's
/// member init list, over the settings the constructor itself resolved. An
/// injected store replaces the LocalStore wholesale, so the constructor's
/// mode-to-store decision is exactly the code the injection paves over. A
/// settings file already on disk before construction is the only way to drive
/// it, and it is also the real-world shape of the bug: a file that was
/// hand-edited, or half-written by an older build.
struct ScopedXdgDataHome {
    std::string dir;
    std::string previous;
    bool hadPrevious = false;

    explicit ScopedXdgDataHome(const std::string& name)
    {
        const char* base = std::getenv("TMPDIR");
        dir = std::string(base ? base : "/tmp") + "/radicle-impl-xdg-" + name;
        ::mkdir(dir.c_str(), 0755);

        if (const char* old = std::getenv("XDG_DATA_HOME")) {
            previous = old;
            hadPrevious = true;
        }
        ::setenv("XDG_DATA_HOME", dir.c_str(), 1);
    }

    ~ScopedXdgDataHome()
    {
        // Remove the whole scratch data dir, not just the environment override.
        //
        // Needed since the embedded home lives under here: a test that creates
        // an identity leaves a real keystore behind, and the NEXT run of the
        // same test would find its home occupied and be refused — a suite that
        // passes once and then fails for ever, for a reason that looks nothing
        // like the change that caused it. The directories under TMPDIR are
        // named per test, so this removes only what this fixture made.
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);

        if (hadPrevious) ::setenv("XDG_DATA_HOME", previous.c_str(), 1);
        else             ::unsetenv("XDG_DATA_HOME");
    }

    /// Write `contents` to exactly where settingsPathFromEnv() will look.
    void writeSettings(const std::string& contents) const
    {
        ::mkdir((dir + "/radicle-module").c_str(), 0755);
        std::ofstream out(dir + "/radicle-module/settings.json", std::ios::trunc);
        out << contents;
    }
};

/// Unsets one environment variable for the duration of a test, and restores it.
///
/// The fixtures above all SET things, which is why the gap this closes survived:
/// every Embedded test used `ScopedXdgDataHome` and `ScopedRadHome` together, so
/// `embeddedHomeFromEnv()` was never empty and the fall-through it enables was
/// never driven. The one input combination that reaches the bug — no
/// `XDG_DATA_HOME`, no `HOME`, but a `RAD_HOME` — cannot be built out of
/// fixtures that only add variables.
struct ScopedUnsetEnv {
    std::string name;
    std::string previous;
    bool hadPrevious = false;

    explicit ScopedUnsetEnv(const char* variable)
        : name(variable)
    {
        if (const char* old = std::getenv(variable)) {
            previous = old;
            hadPrevious = true;
        }
        ::unsetenv(variable);
    }

    ~ScopedUnsetEnv()
    {
        if (hadPrevious) ::setenv(name.c_str(), previous.c_str(), 1);
    }
};

/// A scripted fake transport for SeedClient, matching test_seed_client.cpp's
/// FakeSeed. Kept local to this file (rather than shared) for the same reason
/// test_local_writer.cpp duplicates `take()`: each file owning its own fixture
/// keeps it legible without a shared-header dependency for four lines of code.
struct FakeSeed {
    std::vector<std::string> requested;
    std::map<std::string, std::string> replies;
    bool failEverything = false;
    /// The status a matched reply carries. Anything outside 2xx makes the
    /// reply a failure that still has its body, as a seed's own error is.
    int replyStatus = 200;

    SeedClient::Transport transport()
    {
        return [this](const std::string& url) {
            requested.push_back(url);
            HttpResponse res;
            if (failEverything) {
                res.error = "network unreachable";
                return res;
            }
            for (const auto& [fragment, body] : replies) {
                if (url.find(fragment) != std::string::npos) {
                    res.status = replyStatus;
                    res.ok = replyStatus >= 200 && replyStatus < 300;
                    if (!res.ok) res.error = "HTTP " + std::to_string(replyStatus);
                    res.body = body;
                    return res;
                }
            }
            res.status = 404;
            res.error = "HTTP 404";
            return res;
        };
    }
};

nlohmann::json parse(const std::string& s)
{
    auto j = nlohmann::json::parse(s, nullptr, false);
    LOGOS_ASSERT_FALSE(j.is_discarded());
    return j;
}

/// A SeedClient wired to a fake transport, built the same way in every test
/// that needs one.
SeedClient fakeSeedClient(FakeSeed& fake, const std::string& url = "https://example.test")
{
    SeedClient client(url);
    client.setTransport(fake.transport());
    return client;
}

} // namespace

/// The sole caller of RadicleImpl::setDependenciesForTest() (see
/// radicle_impl.h, `friend struct RadicleImplTestFactory`). RadicleImpl does
/// not grant a public, parameterized constructor for this because this
/// module has `"interface": "universal"` and no `.rep` file — its dispatch
/// table is derived by scanning radicle_impl.h's `public:` section, and a
/// public constructor that TAKES PARAMETERS (even all-defaulted ones, so it
/// is still callable with zero arguments) is a public identifier matching
/// the class name that the generator does not exclude from that scan (it
/// emitted `lidlImpl().RadicleImpl()` in generated_code/radicle_module_impl.cpp,
/// which does not compile). A genuinely parameterless public `RadicleImpl()`
/// is fine and is exactly what production keeps — see radicle_impl.h's
/// constructor and setDependenciesForTest() doc comments for the full
/// explanation, including why a second, private constructor overload does
/// not work either (production's own `generated_code/radicle_module_impl.cpp`
/// needs a genuinely public, genuinely zero-arg `RadicleImpl()`).
///
/// Deliberately NOT inside the anonymous namespace above: the `friend struct
/// RadicleImplTestFactory;` in radicle_impl.h is unqualified, so it names
/// `::RadicleImplTestFactory` — a type in an anonymous namespace here would
/// be a different, unrelated type of the same spelling, and the call below
/// would fail to compile as "private within this context" (found
/// empirically: that is exactly what happened before this was moved out).
struct RadicleImplTestFactory {
    static RadicleImpl make(radicle::SeedClient seed = radicle::SeedClient{},
                            radicle::LocalStore local = radicle::LocalStore{},
                            radicle::SettingsStore settings = radicle::SettingsStore{""})
    {
        RadicleImpl impl;
        impl.setDependenciesForTest(std::move(seed), std::move(local), std::move(settings));
        return impl;
    }
};

namespace {

/// Short alias used at every construction site below.
///
/// The settings store defaults to an EMPTY path, which means "defaults, and
/// refuse to write". That is deliberate: a test that has not asked for
/// settings must not read or write the developer's real XDG data directory,
/// and an empty path makes that impossible by construction rather than by
/// every test remembering to override it. Tests that do exercise settings pass
/// a scratch path explicitly.
RadicleImpl makeRadicleImpl(radicle::SeedClient seed = radicle::SeedClient{},
                            radicle::LocalStore local = radicle::LocalStore{},
                            radicle::SettingsStore settings = radicle::SettingsStore{""})
{
    return RadicleImplTestFactory::make(std::move(seed), std::move(local),
                                        std::move(settings));
}

/// A scratch settings file for the tests that do exercise settings.
std::string scratchSettingsPath(const std::string& name)
{
    const char* base = std::getenv("TMPDIR");
    const std::string dir =
        std::string(base ? base : "/tmp") + "/radicle-impl-settings-" + name;
    ::mkdir(dir.c_str(), 0755);
    return dir + "/settings.json";
}

/// `scratchSettingsPath`, with any file a previous run left there removed.
///
/// The directory is named per test and nothing cleans it, so a test that
/// writes a seed and later asserts what a fresh instance adopts would, on a
/// second local run, also pass against an implementation that wrote nothing:
/// the first run's file would still be carrying the value. Callers assert the
/// file is absent before relying on it.
std::string freshSettingsPath(const std::string& name)
{
    const auto path = scratchSettingsPath(name);
    std::error_code ec;
    std::filesystem::remove(path, ec);
    return path;
}

/// A settings file at a fresh path carrying `seed` as `remoteSeed`, written
/// through the store itself rather than by hand so the file is the shape the
/// module writes.
std::string settingsCarryingSeed(const std::string& name, const std::string& seed)
{
    const auto path = freshSettingsPath(name);
    SettingsStore{path}.set(SettingsStore::kKeyRemoteSeed, seed);
    return path;
}

/// A settings file at a fresh path holding exactly `contents`, written by hand
/// rather than through the store: the tests that use it start from a file this
/// module would never write, one a newer build or a hand edit leaves.
std::string settingsHolding(const std::string& name, const std::string& contents)
{
    const auto path = freshSettingsPath(name);
    std::ofstream(path, std::ios::trunc) << contents;
    return path;
}

/// The settings file at `path` as JSON, parsed here rather than asked of the
/// store, so an assertion about the file does not take the module's word for
/// what it wrote. A file that does not parse is a discarded value, which equals
/// no object an assertion names.
nlohmann::json settingsOnDisk(const std::string& path)
{
    std::ifstream in(path);
    return nlohmann::json::parse(in, nullptr, false);
}

/// The `/api/v1` index a seed answers its probe with.
constexpr const char* kSeedIndex = R"({"apiVersion":"6.2.0","nid":"z6MkNew"})";

} // namespace

// ---------------------------------------------------------------------------
// localUnavailable() — the "no local node at all" error, and that it is
// distinguishable from a deeper, Rust-side failure once a profile exists.
// ---------------------------------------------------------------------------

/// This is the exact shape a view branches on: an {"error":...} object naming
/// the missing home, with no "items" key that could be misread as "zero
/// repositories" (a different, legitimate state the UI renders differently).
LOGOS_TEST(local_unavailable_names_the_missing_profile_and_has_no_items_key)
{
    ScopedRadHome home("unavailable");
    // No makeStorage(): this is the "no profile at all" case.

    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{});
    const auto out = parse(impl.localGetRepo("rad:z3gqcJUoA1n9HaHKufZs5FCSGazv5"));

    LOGOS_ASSERT_TRUE(out.contains("error"));
    LOGOS_ASSERT_FALSE(out.contains("items"));
    const std::string message = out["error"].get<std::string>();
    // The message a user sees has to say where we looked, and has to be the
    // "no profile" wording, not a generic failure.
    LOGOS_ASSERT_CONTAINS(message, home.dir);
    LOGOS_ASSERT_CONTAINS(message, "rad auth");
}

/// Every local* method must return exactly this shape when there is no
/// profile — the guard prologue is repeated deliberately (see CLAUDE.md) but
/// must behave identically at each of the twelve call sites.
LOGOS_TEST(every_local_method_reports_the_same_unavailable_error_when_no_profile_exists)
{
    ScopedRadHome home("unavailable-all");

    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{});
    const std::string rid = "rad:z3gqcJUoA1n9HaHKufZs5FCSGazv5";

    const std::vector<std::string> bodies = {
        impl.localListRepos("all", 0, 10),
        impl.localGetRepo(rid),
        impl.localListBranches(rid),
        impl.localGetTree(rid, "", ""),
        impl.localGetBlob(rid, "", "README.md"),
        impl.localGetReadme(rid, ""),
        impl.localListCommits(rid, "", 0, 10),
        impl.localGetCommit(rid, ""),
        impl.localListIssues(rid, "", 0, 10),
        impl.localGetIssue(rid, "abc"),
        impl.localListPatches(rid, "", 0, 10),
        impl.localGetPatch(rid, "abc"),
        impl.localCommentOnIssue(rid, "abc", "hello"),
        impl.localCreateIssue(rid, "title", "description"),
    };

    for (const auto& body : bodies) {
        const auto j = parse(body);
        LOGOS_ASSERT_TRUE(j.contains("error"));
        LOGOS_ASSERT_CONTAINS(j["error"].get<std::string>(), "rad auth");
    }
}

/// The distinction this milestone is built to preserve: once a profile
/// EXISTS (storage/ is present, so LocalStore::available() is true), a
/// request that fails deeper in the stack — here, because the scratch
/// profile has no keys/repos for the Rust backend to find anything in —
/// must NOT come back with the "no profile, run rad auth" wording.
/// localUnavailable() must only fire on the outer guard, never re-appear as a
/// generic catch-all once that guard has passed.
LOGOS_TEST(a_deeper_backend_failure_is_not_reported_as_localUnavailable)
{
    ScopedRadHome home("has-profile-no-key");
    home.makeStorage();   // a profile exists...

    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{});
    const auto out = parse(impl.localGetRepo("rad:z3gqcJUoA1n9HaHKufZs5FCSGazv5"));

    LOGOS_ASSERT_TRUE(out.contains("error"));
    const std::string message = out["error"].get<std::string>();
    // ...so the "no profile" wording must not appear: whatever the Rust layer
    // says instead (e.g. no key found, repo not found), it is a different
    // sentence prompting a different fix than "run rad auth".
    LOGOS_ASSERT_TRUE(message.find("rad auth") == std::string::npos);

    // Asserting only what the message is NOT is input-independent: a wrong
    // home (RadicleImpl's LocalReader pointed somewhere other than
    // LocalStore's own home()) also fails deeper than the "no profile" guard
    // and also omits "rad auth" — so that assertion alone cannot tell "read
    // the scratch home this test built" from "read some other, wrong
    // directory entirely". Pin what the message IS instead: with only
    // storage/ present and no keys/, the Rust backend's open_storage() (see
    // radicle/rust-ffi/src/local.rs) fails at the key lookup and names the
    // exact keys/ directory it looked in. That directory is derived from
    // *this test's* ScopedRadHome, so the message can only contain it if
    // RadicleImpl actually built its LocalReader from m_local.home() as
    // radicle_impl.cpp:43-44 claims — not from a different, hardcoded path.
    // A mutation that severs that wiring (e.g. hardcoding LocalReader's home
    // to some other directory) makes this fail: the message would instead
    // name that other directory, or report a different failure altogether
    // (a missing storage/ there would trip a different Storage::open error,
    // not a missing-key one), never home.dir + "/keys".
    LOGOS_ASSERT_CONTAINS(message, home.dir + "/keys");
    LOGOS_ASSERT_CONTAINS(message, "no Radicle key found");
}

// ---------------------------------------------------------------------------
// localListBranches — the only local* method with real logic of its own.
// ---------------------------------------------------------------------------

/// The end-to-end wiring check: that RadicleImpl::localListBranches really
/// reaches the Rust backend through the real LocalReader, and passes its
/// failures through.
///
/// This used to assert the derivation went through `branchesFromRawJson` over
/// `getRepo`'s document. It no longer does — that path reported exactly one
/// branch per repository, because `refs.refs` holds the canonical
/// delegate-consensus ref while real branches live under
/// `refs/namespaces/<nid>/`, so the local path now calls a dedicated backend
/// entry point (`local::list_branches`).
///
/// The property under test survives the change, which is why the test does:
/// on a repo the scratch profile does not have, the backend's own
/// {"error":...} must propagate rather than becoming an empty branch list
/// (which would render as "this repo has no branches" — a different, wrong
/// answer). The mechanism moved; the contract did not.
LOGOS_TEST(local_list_branches_propagates_a_backend_failure_rather_than_reporting_no_branches)
{
    ScopedRadHome home("branches-empty-profile");
    home.makeStorage();

    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{});
    // A repo that does not exist in this empty scratch profile: the backend
    // returns an {"error":...} object, which localListBranches must pass
    // straight through rather than turning into an empty branch list.
    const auto out = parse(impl.localListBranches("rad:z3gqcJUoA1n9HaHKufZs5FCSGazv5"));

    LOGOS_ASSERT_TRUE(out.contains("error"));
    LOGOS_ASSERT_FALSE(out.contains("items"));
}

// ---------------------------------------------------------------------------
// getCapabilities() — the method a UI calls first.
// ---------------------------------------------------------------------------

LOGOS_TEST(get_capabilities_reports_local_unavailable_and_remote_seed_info_with_no_profile)
{
    ScopedRadHome home("caps-no-profile");

    FakeSeed fake;
    auto impl = makeRadicleImpl(fakeSeedClient(fake, "https://seed.example.test"), LocalStore{});
    const auto caps = parse(impl.getCapabilities());

    LOGOS_ASSERT_FALSE(caps["localAvailable"].get<bool>());
    LOGOS_ASSERT_FALSE(caps["localNodeRunning"].get<bool>());
    LOGOS_ASSERT_FALSE(caps["canWriteLocal"].get<bool>());
    // canWrite is false because there is no local profile, so the reason must
    // be the SAME "no profile" wording localUnavailable() would give — this
    // is the `writeReason = local().unavailableReason()` seam before the
    // `if (localAvailable)` probe ever runs.
    LOGOS_ASSERT_CONTAINS(caps["writeUnavailableReason"].get<std::string>(), "rad auth");
    LOGOS_ASSERT_EQ(caps["remoteSeed"].get<std::string>(), std::string("https://seed.example.test"));
    LOGOS_ASSERT_TRUE(caps["nodeId"].get<std::string>().empty());
}

/// With no profile at all, localNodeRunning must be false.
///
/// Honest limitation, found by mutation-testing this exact line: removing
/// the `localAvailable &&` conjunction in getCapabilities() (leaving bare
/// `m_local.nodeRunning()`) does NOT make this test fail, because
/// LocalStore::nodeRunning() already has its own internal
/// `if (!m_available) return false;` guard (local_store.cpp) — so the
/// conjunction here is defense in depth against a future LocalStore that
/// drops that internal guard, not independently observable through the real
/// LocalStore today. Testing the conjunction itself would need a fake
/// LocalStore (it has no virtual/injectable seam, unlike SeedClient), which
/// is more surgery than this fix's "minimum change" scope covers. Recorded
/// here rather than silently passing this off as coverage it is not.
LOGOS_TEST(get_capabilities_reports_localNodeRunning_false_when_no_profile_regardless_of_socket)
{
    ScopedRadHome home("caps-node-running-guard");
    // No makeStorage(): available() is false.
    FakeSeed fake;
    auto impl = makeRadicleImpl(fakeSeedClient(fake), LocalStore{});
    const auto caps = parse(impl.getCapabilities());

    LOGOS_ASSERT_FALSE(caps["localAvailable"].get<bool>());
    LOGOS_ASSERT_FALSE(caps["localNodeRunning"].get<bool>());
}

LOGOS_TEST(get_capabilities_reflects_the_seed_clients_reachability_and_version)
{
    ScopedRadHome home("caps-seed-state");

    FakeSeed fake;
    fake.replies["/api/v1"] = R"({"apiVersion":"6.2.0","nid":"z6MkTest"})";
    SeedClient seed = fakeSeedClient(fake, "https://seed.example.test");
    // Probe once, as setRemoteSeed() would, so reachable()/apiVersion() have
    // real values to report.
    seed.probe();

    auto impl = makeRadicleImpl(std::move(seed), LocalStore{});
    const auto caps = parse(impl.getCapabilities());

    LOGOS_ASSERT_TRUE(caps["remoteReachable"].get<bool>());
    LOGOS_ASSERT_EQ(caps["remoteApiVersion"].get<std::string>(), std::string("6.2.0"));
}

// ---------------------------------------------------------------------------
// setRemoteSeed — a seed it accepts is stored and survives a restart; a seed
// it refuses changes neither the seed in force nor the stored one.
//
// Every test here gives the module a settings path. Without one the store
// refuses every write, and a seed that cannot be stored is now refused, so the
// empty-path default `makeRadicleImpl` uses would turn every acceptance into a
// refusal. The one test that wants that refusal asks for it by name.
//
// A "restart" is a second `makeRadicleImpl` over the same settings file, with
// a default SeedClient: whatever seed it reports can only have come from the
// file, by the adoption "Settings survive a restart" requires.
// ---------------------------------------------------------------------------

LOGOS_TEST(set_remote_seed_adopts_the_new_seed_on_a_successful_probe)
{
    FakeSeed fake;
    fake.replies["/api/v1"] = kSeedIndex;
    auto impl = makeRadicleImpl(fakeSeedClient(fake, "https://old.example.test"), LocalStore{},
                                SettingsStore{freshSettingsPath("seed-adopt")});

    const auto out = parse(impl.setRemoteSeed("https://example.test"));
    LOGOS_ASSERT_FALSE(out.contains("error"));
    LOGOS_ASSERT_EQ(out["seed"].get<std::string>(), std::string("https://example.test"));

    // The change stuck: getCapabilities() now reports the new seed.
    const auto caps = parse(impl.getCapabilities());
    LOGOS_ASSERT_EQ(caps["remoteSeed"].get<std::string>(), std::string("https://example.test"));
}

LOGOS_TEST(a_seed_chosen_through_set_remote_seed_is_in_force_after_a_restart)
{
    // The bug as a user meets it: pick a seed, restart, and the picker is back
    // on the default. The URL is not the default seed, so a module that wrote
    // nothing reports `seed.radicle.xyz` here rather than passing.
    const auto path = freshSettingsPath("seed-chosen-restart");
    std::error_code ec;
    LOGOS_ASSERT_FALSE(std::filesystem::exists(path, ec));

    {
        FakeSeed fake;
        fake.replies["/api/v1"] = kSeedIndex;
        auto impl = makeRadicleImpl(fakeSeedClient(fake), LocalStore{}, SettingsStore{path});
        LOGOS_ASSERT_FALSE(parse(impl.setRemoteSeed("https://chosen.example.test"))
                               .contains("error"));
    }

    auto restarted = makeRadicleImpl(SeedClient{}, LocalStore{}, SettingsStore{path});
    LOGOS_ASSERT_EQ(parse(restarted.getCapabilities())["remoteSeed"].get<std::string>(),
                    std::string("https://chosen.example.test"));
}

LOGOS_TEST(a_chosen_seed_is_stored_before_set_remote_seed_returns)
{
    FakeSeed fake;
    fake.replies["/api/v1"] = kSeedIndex;
    auto impl = makeRadicleImpl(fakeSeedClient(fake), LocalStore{},
                                SettingsStore{freshSettingsPath("seed-stored-before-reply")});

    const auto out = parse(impl.setRemoteSeed("https://chosen.example.test"));
    LOGOS_ASSERT_FALSE(out.contains("error"));
    LOGOS_ASSERT_EQ(parse(impl.getSettings())["remoteSeed"].get<std::string>(),
                    std::string("https://chosen.example.test"));
}

LOGOS_TEST(the_later_of_two_accepted_seeds_is_the_one_stored)
{
    // Two different URLs, so a store that kept the first write, or appended
    // rather than replaced, is told apart from one that kept the second.
    const auto path = freshSettingsPath("seed-later-of-two");
    // A file left by an earlier run would carry a value from it; the restart
    // below must be reading only what this test wrote.
    std::error_code ec;
    LOGOS_ASSERT_FALSE(std::filesystem::exists(path, ec));
    {
        FakeSeed fake;
        fake.replies["/api/v1"] = kSeedIndex;
        auto impl = makeRadicleImpl(fakeSeedClient(fake), LocalStore{}, SettingsStore{path});
        LOGOS_ASSERT_FALSE(parse(impl.setRemoteSeed("https://first.example.test"))
                               .contains("error"));
        LOGOS_ASSERT_FALSE(parse(impl.setRemoteSeed("https://second.example.test"))
                               .contains("error"));
    }

    auto restarted = makeRadicleImpl(SeedClient{}, LocalStore{}, SettingsStore{path});
    LOGOS_ASSERT_EQ(parse(restarted.getCapabilities())["remoteSeed"].get<std::string>(),
                    std::string("https://second.example.test"));
}

/// "A seed stored by setRemoteSeed keeps the file's other members": the seed
/// picker is the everyday control that made a whole-file rewrite reachable,
/// so its write is pinned here as well as `setSetting`'s in the store tests.
/// Fails against a `set()` that saves the normalised view: the file would say
/// `explore`, lose `futureKey`, and gain three empty defaults.
LOGOS_TEST(a_seed_stored_by_set_remote_seed_keeps_the_files_other_members)
{
    const auto path = settingsHolding(
        "seed-keeps-members",
        R"({"mode":"turbo","remoteSeed":"https://kept.example.test","futureKey":"x"})");

    FakeSeed fake;
    fake.replies["/api/v1"] = kSeedIndex;
    auto impl = makeRadicleImpl(fakeSeedClient(fake), LocalStore{}, SettingsStore{path});

    LOGOS_ASSERT_FALSE(parse(impl.setRemoteSeed("https://chosen.example.test")).contains("error"));

    LOGOS_ASSERT_EQ(settingsOnDisk(path), nlohmann::json::parse(
        R"({"mode":"turbo","remoteSeed":"https://chosen.example.test","futureKey":"x"})"));
}

/// "An accepted seed is reported as its normalised URL": exactly one
/// `remoteSeedChanged`, carrying the seed now in force. It is also the control
/// for every "no event" assertion below: those pass trivially if the test
/// build's event forwarder records nothing, and this is the test that would
/// then go red.
LOGOS_TEST(an_accepted_seed_emits_one_remote_seed_changed_naming_it)
{
    logos_test::EventCapture events;
    FakeSeed fake;
    fake.replies["/api/v1"] = kSeedIndex;
    auto impl = makeRadicleImpl(fakeSeedClient(fake), LocalStore{},
                                SettingsStore{freshSettingsPath("seed-accepted-event")});

    LOGOS_ASSERT_FALSE(parse(impl.setRemoteSeed("https://chosen.example.test")).contains("error"));

    const auto emitted = events.all("remoteSeedChanged");
    LOGOS_ASSERT_EQ(emitted.size(), size_t(1));
    LOGOS_ASSERT_EQ(emitted[0].data, std::string("https://chosen.example.test"));
}

/// A typo'd URL becomes neither the seed in force nor the seed the next start
/// adopts.
LOGOS_TEST(a_failed_probe_stores_nothing_and_keeps_the_seed_in_force)
{
    logos_test::EventCapture events;
    const auto path = settingsCarryingSeed("seed-failed-probe", "https://kept.example.test");

    FakeSeed fake;
    fake.failEverything = true;
    {
        auto impl = makeRadicleImpl(fakeSeedClient(fake), LocalStore{}, SettingsStore{path});

        const auto out = parse(impl.setRemoteSeed("https://unreachable.example.test"));
        LOGOS_ASSERT_TRUE(out.contains("error"));
        LOGOS_ASSERT_EQ(parse(impl.getCapabilities())["remoteSeed"].get<std::string>(),
                        std::string("https://kept.example.test"));
        LOGOS_ASSERT_EQ(parse(impl.getSettings())["remoteSeed"].get<std::string>(),
                        std::string("https://kept.example.test"));
    }
    // The probe really was attempted against the new seed, so the refusal
    // above is the probe's and not a shape check's.
    LOGOS_ASSERT_FALSE(fake.requested.empty());
    LOGOS_ASSERT_CONTAINS(fake.requested.back(), std::string("unreachable.example.test"));

    auto restarted = makeRadicleImpl(SeedClient{}, LocalStore{}, SettingsStore{path});
    LOGOS_ASSERT_EQ(parse(restarted.getCapabilities())["remoteSeed"].get<std::string>(),
                    std::string("https://kept.example.test"));

    LOGOS_ASSERT_TRUE(events.all("remoteSeedChanged").empty());
}

LOGOS_TEST(a_seed_that_answers_but_cannot_be_stored_is_refused)
{
    // An empty settings path refuses every write — the "A store with no path
    // reports defaults and refuses to write" scenario. Adopting the seed for
    // the session anyway would lose it silently at the next start.
    logos_test::EventCapture events;
    FakeSeed fake;
    fake.replies["/api/v1"] = kSeedIndex;
    // The seed in force has answered its own probe, so what the refusal must
    // leave alone includes `remoteReachable` and `remoteApiVersion`.
    SeedClient inForce = fakeSeedClient(fake, "https://good.example.test");
    inForce.probe();
    auto impl = makeRadicleImpl(std::move(inForce), LocalStore{}, SettingsStore{""});

    const auto out = parse(impl.setRemoteSeed("https://answers.example.test"));
    LOGOS_ASSERT_TRUE(out.contains("error"));
    // The seed did answer: the refusal is the store's, not the probe's. (The
    // in-force probe above is also in `requested`, so name the last request.)
    LOGOS_ASSERT_CONTAINS(fake.requested.back(), std::string("answers.example.test"));

    const auto caps = parse(impl.getCapabilities());
    LOGOS_ASSERT_EQ(caps["remoteSeed"].get<std::string>(), std::string("https://good.example.test"));
    LOGOS_ASSERT_TRUE(caps["remoteReachable"].get<bool>());
    LOGOS_ASSERT_EQ(caps["remoteApiVersion"].get<std::string>(), std::string("6.2.0"));
    LOGOS_ASSERT_TRUE(events.all("remoteSeedChanged").empty());
}

/// The same refusal for a store that HAS a path and fails to write it, which
/// is the other way `set` can fail: the empty path above returns before any
/// file is touched, so it alone would not show that a real write failure
/// reaches the same refusal.
LOGOS_TEST(a_seed_that_answers_but_whose_settings_file_cannot_be_written_is_refused)
{
    // The settings file's parent is a regular file, so the directory cannot be
    // made and the file cannot be opened, whoever runs the test.
    const auto blocker = scratchSettingsPath("seed-unwritable") + ".blocker";
    { std::ofstream(blocker) << "not a directory\n"; }
    const auto path = blocker + "/settings.json";

    logos_test::EventCapture events;
    FakeSeed fake;
    fake.replies["/api/v1"] = kSeedIndex;
    SeedClient inForce = fakeSeedClient(fake, "https://good.example.test");
    inForce.probe();
    auto impl = makeRadicleImpl(std::move(inForce), LocalStore{}, SettingsStore{path});

    const auto out = parse(impl.setRemoteSeed("https://answers.example.test"));
    LOGOS_ASSERT_TRUE(out.contains("error"));
    LOGOS_ASSERT_CONTAINS(fake.requested.back(), std::string("answers.example.test"));
    const auto caps = parse(impl.getCapabilities());
    LOGOS_ASSERT_EQ(caps["remoteSeed"].get<std::string>(), std::string("https://good.example.test"));
    LOGOS_ASSERT_TRUE(caps["remoteReachable"].get<bool>());
    LOGOS_ASSERT_EQ(caps["remoteApiVersion"].get<std::string>(), std::string("6.2.0"));
    LOGOS_ASSERT_TRUE(events.all("remoteSeedChanged").empty());
}

LOGOS_TEST(a_url_with_no_scheme_is_refused_even_when_the_seed_would_answer)
{
    // The empty fragment matches every URL, so every request this fake sees
    // succeeds: a refusal here cannot be a failed probe.
    logos_test::EventCapture events;
    const auto path = settingsCarryingSeed("seed-no-scheme", "https://kept.example.test");
    FakeSeed fake;
    fake.replies[""] = kSeedIndex;
    auto impl = makeRadicleImpl(fakeSeedClient(fake), LocalStore{}, SettingsStore{path});

    const auto out = parse(impl.setRemoteSeed("seed.example.test"));
    LOGOS_ASSERT_TRUE(out.contains("error"));
    LOGOS_ASSERT_EQ(parse(impl.getCapabilities())["remoteSeed"].get<std::string>(),
                    std::string("https://kept.example.test"));
    LOGOS_ASSERT_EQ(parse(impl.getSettings())["remoteSeed"].get<std::string>(),
                    std::string("https://kept.example.test"));
    LOGOS_ASSERT_TRUE(events.all("remoteSeedChanged").empty());
}

/// "A malformed seed URL is refused before any request": the shape is checked
/// first, so a malformed URL costs no network round trip and the caller sees
/// the shape's reason rather than whatever the transport makes of it.
LOGOS_TEST(a_url_with_no_scheme_is_refused_before_any_request_and_says_why)
{
    FakeSeed fake;
    fake.replies[""] = kSeedIndex;
    auto impl = makeRadicleImpl(fakeSeedClient(fake), LocalStore{},
                                SettingsStore{freshSettingsPath("seed-no-scheme-no-request")});

    const auto out = parse(impl.setRemoteSeed("seed.example.test"));
    LOGOS_ASSERT_TRUE(out.contains("error"));
    LOGOS_ASSERT_CONTAINS(out["error"].get<std::string>(), std::string("http://"));
    LOGOS_ASSERT_CONTAINS(out["error"].get<std::string>(), std::string("https://"));
    LOGOS_ASSERT_TRUE(fake.requested.empty());
}

/// The shape rule asked of the URL as it would be STORED, not only as typed:
/// `https://` passes the rule as typed, and normalises to `https:`, which does
/// not. Checking only the typed form spends a request on it and then reports
/// the store's refusal as though the seed had answered.
LOGOS_TEST(a_scheme_with_no_host_is_refused_before_any_request)
{
    for (const std::string url : {"https://", "http://"}) {
        logos_test::EventCapture events;
        const auto path = settingsCarryingSeed("seed-scheme-no-host", "https://kept.example.test");
        FakeSeed fake;
        fake.replies[""] = kSeedIndex;   // every request would succeed
        auto impl = makeRadicleImpl(fakeSeedClient(fake), LocalStore{}, SettingsStore{path});

        const auto out = parse(impl.setRemoteSeed(url));
        LOGOS_ASSERT_TRUE(out.contains("error"));
        LOGOS_ASSERT_CONTAINS(out["error"].get<std::string>(), std::string("http://"));
        LOGOS_ASSERT_CONTAINS(out["error"].get<std::string>(), std::string("https://"));
        LOGOS_ASSERT_TRUE(fake.requested.empty());
        LOGOS_ASSERT_EQ(parse(impl.getSettings())["remoteSeed"].get<std::string>(),
                        std::string("https://kept.example.test"));
        LOGOS_ASSERT_TRUE(events.all("remoteSeedChanged").empty());
    }
}

LOGOS_TEST(an_empty_url_is_refused_and_leaves_the_stored_seed_alone)
{
    // The empty fragment matches every URL, so an implementation that let an
    // empty URL through to the probe would see it answer and store it: the
    // refusal below can only be the empty-URL check's.
    logos_test::EventCapture events;
    const auto path = settingsCarryingSeed("seed-empty-url", "https://kept.example.test");
    FakeSeed fake;
    fake.replies[""] = kSeedIndex;
    auto impl = makeRadicleImpl(fakeSeedClient(fake), LocalStore{}, SettingsStore{path});

    const auto out = parse(impl.setRemoteSeed(""));
    LOGOS_ASSERT_TRUE(out.contains("error"));
    LOGOS_ASSERT_EQ(parse(impl.getCapabilities())["remoteSeed"].get<std::string>(),
                    std::string("https://kept.example.test"));
    LOGOS_ASSERT_EQ(parse(impl.getSettings())["remoteSeed"].get<std::string>(),
                    std::string("https://kept.example.test"));
    LOGOS_ASSERT_TRUE(events.all("remoteSeedChanged").empty());

    auto restarted = makeRadicleImpl(SeedClient{}, LocalStore{}, SettingsStore{path});
    LOGOS_ASSERT_EQ(parse(restarted.getCapabilities())["remoteSeed"].get<std::string>(),
                    std::string("https://kept.example.test"));
}

/// "A URL `setSetting` would refuse MUST be refused whether or not that seed
/// would answer a probe", for more shapes than the one missing scheme. Each
/// row is hardcoded, and the loop first asks `setSetting` — the rule the spec
/// names — whether it refuses the row too, so a row that is in fact a valid
/// seed cannot sit in this table and make the test vacuous.
///
/// The slash-only rows are the ones only the check of the URL AS GIVEN
/// refuses: `/` and `///` normalise to the empty string, which the shape rule
/// accepts (through `setSetting` it means "clear"), so a check of the
/// normalised form alone would probe `/api/v1`, see it answer here, and store
/// an empty seed.
LOGOS_TEST(every_url_set_setting_refuses_is_refused_by_set_remote_seed_though_it_would_answer)
{
    const std::vector<std::string> malformed = {
        "ftp://seed.example.test",
        "//seed.example.test",
        " https://seed.example.test",
        "https:/seed.example.test",
        "https:seed.example.test",
        "HTTPS://seed.example.test",
        "/",
        "///",
    };

    for (const auto& url : malformed) {
        // Controls: the rule `setSetting` applies refuses this row, and its
        // reason is what `setRemoteSeed` must carry.
        std::string reason;
        {
            auto control = makeRadicleImpl(SeedClient{}, LocalStore{},
                                           SettingsStore{freshSettingsPath("seed-malformed-control")});
            const auto refused = parse(control.setSetting("remoteSeed", url));
            LOGOS_ASSERT_TRUE(refused.contains("error"));
            reason = refused["error"].get<std::string>();
        }

        logos_test::EventCapture events;
        const auto path = settingsCarryingSeed("seed-malformed", "https://kept.example.test");
        FakeSeed fake;
        fake.replies[""] = kSeedIndex;   // every request would succeed
        auto impl = makeRadicleImpl(fakeSeedClient(fake), LocalStore{}, SettingsStore{path});

        const auto out = parse(impl.setRemoteSeed(url));
        LOGOS_ASSERT_TRUE(out.contains("error"));
        LOGOS_ASSERT_CONTAINS(out["error"].get<std::string>(), reason);
        LOGOS_ASSERT_TRUE(fake.requested.empty());
        LOGOS_ASSERT_EQ(parse(impl.getCapabilities())["remoteSeed"].get<std::string>(),
                        std::string("https://kept.example.test"));
        LOGOS_ASSERT_EQ(parse(impl.getSettings())["remoteSeed"].get<std::string>(),
                        std::string("https://kept.example.test"));
        LOGOS_ASSERT_TRUE(events.all("remoteSeedChanged").empty());
    }
}

/// "A seed setRemoteSeed refuses changes nothing" covers what the module last
/// learned about the seed in force: it stays reachable, with its API version,
/// after a different seed fails its probe. `SeedClient::setSeedUrl` clears
/// both, so an implementation that switched the client in force and set the
/// old URL back on failure would make a working seed read as unreachable.
LOGOS_TEST(a_failed_probe_leaves_the_seed_in_force_reachable)
{
    FakeSeed fake;
    fake.replies["good.example.test/api/v1"] = kSeedIndex;
    SeedClient seed = fakeSeedClient(fake, "https://good.example.test");
    seed.probe();
    auto impl = makeRadicleImpl(std::move(seed), LocalStore{},
                                SettingsStore{freshSettingsPath("seed-failed-keeps-reachable")});
    LOGOS_ASSERT_TRUE(parse(impl.getCapabilities())["remoteReachable"].get<bool>());

    LOGOS_ASSERT_TRUE(parse(impl.setRemoteSeed("https://unreachable.example.test"))
                          .contains("error"));
    // The refusal was the probe's: a request really went to the new seed, and
    // it is the 404 this fake gives it (no reply is keyed to that host).
    LOGOS_ASSERT_CONTAINS(fake.requested.back(), std::string("unreachable.example.test"));

    const auto caps = parse(impl.getCapabilities());
    LOGOS_ASSERT_EQ(caps["remoteSeed"].get<std::string>(), std::string("https://good.example.test"));
    LOGOS_ASSERT_TRUE(caps["remoteReachable"].get<bool>());
    LOGOS_ASSERT_EQ(caps["remoteApiVersion"].get<std::string>(), std::string("6.2.0"));
}

/// "A trailing slash is removed wherever the seed is reported": the reply,
/// the seed in force and the stored seed all carry the normalised URL.
LOGOS_TEST(the_stored_seed_is_the_url_in_force_without_a_trailing_slash)
{
    FakeSeed fake;
    fake.replies["/api/v1"] = kSeedIndex;
    auto impl = makeRadicleImpl(fakeSeedClient(fake), LocalStore{},
                                SettingsStore{freshSettingsPath("seed-trailing-slash")});

    const auto out = parse(impl.setRemoteSeed("https://chosen.example.test/"));
    LOGOS_ASSERT_FALSE(out.contains("error"));
    LOGOS_ASSERT_EQ(out["seed"].get<std::string>(), std::string("https://chosen.example.test"));
    LOGOS_ASSERT_EQ(parse(impl.getCapabilities())["remoteSeed"].get<std::string>(),
                    std::string("https://chosen.example.test"));
    LOGOS_ASSERT_EQ(parse(impl.getSettings())["remoteSeed"].get<std::string>(),
                    std::string("https://chosen.example.test"));
}

/// "A seed answers its probe only with a Radicle seed index": the probe is one
/// GET of `<normalised URL>/api/v1`, and the normalised URL has EVERY trailing
/// `/` removed, not just one. Two slashes, so a normaliser that strips a single
/// one still leaves a `//` in the request and in everything reported. The
/// expected strings are written out, not built from the implementation's.
LOGOS_TEST(the_probe_is_one_get_of_the_normalised_url_with_every_trailing_slash_removed)
{
    logos_test::EventCapture events;
    FakeSeed fake;
    fake.replies["/api/v1"] = kSeedIndex;
    auto impl = makeRadicleImpl(fakeSeedClient(fake), LocalStore{},
                                SettingsStore{freshSettingsPath("seed-two-slashes")});

    const auto out = parse(impl.setRemoteSeed("https://chosen.example.test//"));
    LOGOS_ASSERT_FALSE(out.contains("error"));

    LOGOS_ASSERT_EQ(fake.requested.size(), size_t(1));
    LOGOS_ASSERT_EQ(fake.requested[0], std::string("https://chosen.example.test/api/v1"));
    LOGOS_ASSERT_EQ(out["seed"].get<std::string>(), std::string("https://chosen.example.test"));
    LOGOS_ASSERT_EQ(parse(impl.getCapabilities())["remoteSeed"].get<std::string>(),
                    std::string("https://chosen.example.test"));
    LOGOS_ASSERT_EQ(parse(impl.getSettings())["remoteSeed"].get<std::string>(),
                    std::string("https://chosen.example.test"));

    // The event names the normalised URL too, not the one as typed.
    const auto emitted = events.all("remoteSeedChanged");
    LOGOS_ASSERT_EQ(emitted.size(), size_t(1));
    LOGOS_ASSERT_EQ(emitted[0].data, std::string("https://chosen.example.test"));
}

/// "The reply carries what the probe learned". Values distinct from
/// `kSeedIndex`'s, so a reply that came from anywhere but this probe differs.
LOGOS_TEST(the_reply_carries_the_api_version_the_probe_learned)
{
    FakeSeed fake;
    fake.replies["/api/v1"] = R"({"apiVersion":"7.1.4","nid":"z6MkChosen"})";
    auto impl = makeRadicleImpl(fakeSeedClient(fake), LocalStore{},
                                SettingsStore{freshSettingsPath("seed-reply-api-version")});

    const auto out = parse(impl.setRemoteSeed("https://chosen.example.test"));
    LOGOS_ASSERT_FALSE(out.contains("error"));
    LOGOS_ASSERT_EQ(out["apiVersion"].get<std::string>(), std::string("7.1.4"));
}

/// A separate test from the one above so that a reply wrong in one field does
/// not hide the other being wrong too.
LOGOS_TEST(the_reply_carries_the_nid_the_probe_learned)
{
    FakeSeed fake;
    fake.replies["/api/v1"] = R"({"apiVersion":"7.1.4","nid":"z6MkChosen"})";
    auto impl = makeRadicleImpl(fakeSeedClient(fake), LocalStore{},
                                SettingsStore{freshSettingsPath("seed-reply-nid")});

    const auto out = parse(impl.setRemoteSeed("https://chosen.example.test"));
    LOGOS_ASSERT_FALSE(out.contains("error"));
    LOGOS_ASSERT_EQ(out["nid"].get<std::string>(), std::string("z6MkChosen"));
}

LOGOS_TEST(a_nid_that_is_absent_or_not_a_string_is_reported_empty)
{
    for (const std::string body : {R"({"apiVersion":"6.2.0"})",
                                   R"({"apiVersion":"6.2.0","nid":5})"}) {
        FakeSeed fake;
        fake.replies["/api/v1"] = body;
        auto impl = makeRadicleImpl(fakeSeedClient(fake), LocalStore{},
                                    SettingsStore{freshSettingsPath("seed-nid-not-string")});

        const auto out = parse(impl.setRemoteSeed("https://chosen.example.test"));
        LOGOS_ASSERT_FALSE(out.contains("error"));
        LOGOS_ASSERT_EQ(out["nid"].get<std::string>(), std::string(""));
        // Control: the reply is the acceptance, not something that merely
        // lacks an `error` key.
        LOGOS_ASSERT_EQ(out["seed"].get<std::string>(), std::string("https://chosen.example.test"));
    }
}

/// "A seed answers its probe only with a Radicle seed index": a 2xx reply
/// that is not a JSON object carrying a string `apiVersion` is a failed probe,
/// and the call replies `{"error":"..."}` for every one of these bodies rather
/// than throwing. A mistyped URL that lands on some other JSON API answers 200
/// with exactly these shapes.
LOGOS_TEST(a_success_that_is_not_a_seed_index_is_a_failed_probe)
{
    for (const std::string body : {"[]", "null", R"("ok")", "42", "{}",
                                   R"({"apiVersion":6})", "not json"}) {
        logos_test::EventCapture events;
        const auto path = settingsCarryingSeed("seed-not-an-index", "https://kept.example.test");
        FakeSeed fake;
        fake.replies["/api/v1"] = body;
        auto impl = makeRadicleImpl(fakeSeedClient(fake, "https://kept.example.test"),
                                    LocalStore{}, SettingsStore{path});

        const auto out = parse(impl.setRemoteSeed("https://other.example.test"));
        LOGOS_ASSERT_TRUE(out.contains("error"));
        // The refusal is the probe's: the request reached the new seed.
        LOGOS_ASSERT_CONTAINS(fake.requested.back(), std::string("other.example.test"));
        LOGOS_ASSERT_EQ(parse(impl.getCapabilities())["remoteSeed"].get<std::string>(),
                        std::string("https://kept.example.test"));
        LOGOS_ASSERT_EQ(parse(impl.getSettings())["remoteSeed"].get<std::string>(),
                        std::string("https://kept.example.test"));
        LOGOS_ASSERT_TRUE(events.all("remoteSeedChanged").empty());
    }
}

/// "A success carrying an error member is a failed probe": an `error` member
/// in a 2xx body refuses the seed whatever else the body holds, a string
/// `apiVersion` included. The reply is the module's own failure shape, a
/// non-empty string `error` and nothing else, never the seed's body relayed:
/// a relayed `"error":null`, `""` or `false` reads as success to a view that
/// tests `doc.error`.
LOGOS_TEST(a_success_carrying_an_error_member_is_a_failed_probe)
{
    for (const std::string body : {R"({"apiVersion":"6.2.0","error":"x"})",
                                   R"({"apiVersion":"6.2.0","error":null})",
                                   R"({"apiVersion":"6.2.0","error":""})",
                                   R"({"error":false})", R"({"error":5})"}) {
        logos_test::EventCapture events;
        const auto path = settingsCarryingSeed("seed-error-member", "https://kept.example.test");
        FakeSeed fake;
        fake.replies["/api/v1"] = body;
        auto impl = makeRadicleImpl(fakeSeedClient(fake, "https://kept.example.test"),
                                    LocalStore{}, SettingsStore{path});

        const auto out = parse(impl.setRemoteSeed("https://other.example.test"));
        LOGOS_ASSERT_TRUE(out.contains("error"));
        LOGOS_ASSERT_TRUE(out["error"].is_string());
        LOGOS_ASSERT_FALSE(out["error"].get<std::string>().empty());
        LOGOS_ASSERT_EQ(out.size(), size_t(1));
        LOGOS_ASSERT_CONTAINS(fake.requested.back(), std::string("other.example.test"));
        LOGOS_ASSERT_EQ(parse(impl.getCapabilities())["remoteSeed"].get<std::string>(),
                        std::string("https://kept.example.test"));
        LOGOS_ASSERT_EQ(parse(impl.getSettings())["remoteSeed"].get<std::string>(),
                        std::string("https://kept.example.test"));
        LOGOS_ASSERT_TRUE(events.all("remoteSeedChanged").empty());
    }
}

/// "A failure status is a failed probe whatever its body": including a body
/// that is itself a seed index, a seed error whose `error` is not a string,
/// which the reply must survive rather than throw on, and one whose `error`
/// is empty, which must not become an empty refusal.
LOGOS_TEST(a_failure_status_is_a_failed_probe_whatever_its_body)
{
    for (const std::string body : {R"({"apiVersion":"6.2.0"})", R"({"error":5})",
                                   R"({"error":""})"}) {
        logos_test::EventCapture events;
        const auto path = settingsCarryingSeed("seed-failure-status", "https://kept.example.test");
        FakeSeed fake;
        fake.replyStatus = 500;
        fake.replies["/api/v1"] = body;
        auto impl = makeRadicleImpl(fakeSeedClient(fake, "https://kept.example.test"),
                                    LocalStore{}, SettingsStore{path});

        const auto out = parse(impl.setRemoteSeed("https://other.example.test"));
        LOGOS_ASSERT_TRUE(out.contains("error"));
        LOGOS_ASSERT_TRUE(out["error"].is_string());
        LOGOS_ASSERT_FALSE(out["error"].get<std::string>().empty());
        LOGOS_ASSERT_EQ(out.size(), size_t(1));
        LOGOS_ASSERT_CONTAINS(fake.requested.back(), std::string("other.example.test"));
        LOGOS_ASSERT_EQ(parse(impl.getCapabilities())["remoteSeed"].get<std::string>(),
                        std::string("https://kept.example.test"));
        LOGOS_ASSERT_EQ(parse(impl.getSettings())["remoteSeed"].get<std::string>(),
                        std::string("https://kept.example.test"));
        LOGOS_ASSERT_TRUE(events.all("remoteSeedChanged").empty());
    }
}

/// "A seed answers its probe only with a Radicle seed index" says a 2xx status,
/// not a 200: every other success status answers when the body is an index.
/// The status 200 is the only success the tests above drive, so an
/// implementation that tested `status == 200` would refuse these.
LOGOS_TEST(a_2xx_status_other_than_200_answers_the_probe)
{
    for (const int status : {201, 202, 299}) {
        logos_test::EventCapture events;
        const auto path = settingsCarryingSeed("seed-2xx-status", "https://kept.example.test");
        FakeSeed fake;
        fake.replyStatus = status;
        fake.replies["/api/v1"] = kSeedIndex;
        auto impl = makeRadicleImpl(fakeSeedClient(fake, "https://kept.example.test"),
                                    LocalStore{}, SettingsStore{path});

        const auto out = parse(impl.setRemoteSeed("https://other.example.test"));
        LOGOS_ASSERT_FALSE(out.contains("error"));
        LOGOS_ASSERT_EQ(out["seed"].get<std::string>(), std::string("https://other.example.test"));
        LOGOS_ASSERT_EQ(parse(impl.getSettings())["remoteSeed"].get<std::string>(),
                        std::string("https://other.example.test"));
        LOGOS_ASSERT_EQ(events.all("remoteSeedChanged").size(), size_t(1));
    }
}

/// The other side of the same definition: "another status" is a failed probe,
/// so a redirect is refused even when the body it carries is a seed index. A
/// check of `status < 400` would accept these. The control is the test above,
/// which shows this very body answering at a 2xx status.
LOGOS_TEST(a_3xx_status_is_a_failed_probe_even_with_a_seed_index_body)
{
    for (const int status : {301, 302, 304}) {
        logos_test::EventCapture events;
        const auto path = settingsCarryingSeed("seed-3xx-status", "https://kept.example.test");
        FakeSeed fake;
        fake.replyStatus = status;
        fake.replies["/api/v1"] = kSeedIndex;
        auto impl = makeRadicleImpl(fakeSeedClient(fake, "https://kept.example.test"),
                                    LocalStore{}, SettingsStore{path});

        const auto out = parse(impl.setRemoteSeed("https://other.example.test"));
        LOGOS_ASSERT_TRUE(out.contains("error"));
        LOGOS_ASSERT_TRUE(out["error"].is_string());
        LOGOS_ASSERT_FALSE(out["error"].get<std::string>().empty());
        LOGOS_ASSERT_EQ(out.size(), size_t(1));
        LOGOS_ASSERT_CONTAINS(fake.requested.back(), std::string("other.example.test"));
        LOGOS_ASSERT_EQ(parse(impl.getCapabilities())["remoteSeed"].get<std::string>(),
                        std::string("https://kept.example.test"));
        LOGOS_ASSERT_EQ(parse(impl.getSettings())["remoteSeed"].get<std::string>(),
                        std::string("https://kept.example.test"));
        LOGOS_ASSERT_TRUE(events.all("remoteSeedChanged").empty());
    }
}

// ---------------------------------------------------------------------------
// "A seed URL carrying credentials is refused": by `setSetting`, and so by
// `setRemoteSeed` before any request. The secret is one string, `s3cr3t`, so
// "not echoed" is one search.
// ---------------------------------------------------------------------------

/// The third row puts an `@` in the path as well, so a rule that looked for
/// the LAST `@` in the whole URL, rather than for one in the authority, still
/// has to refuse it for the right reason and not echo the userinfo.
LOGOS_TEST(a_seed_url_with_credentials_is_refused_and_its_secret_not_echoed)
{
    const auto path = settingsCarryingSeed("seed-credentials", "https://kept.example.test");
    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{}, SettingsStore{path});

    for (const std::string url : {"https://user:s3cr3t@seed.example.test",
                                  "https://s3cr3t@seed.example.test",
                                  "https://user:s3cr3t@seed.example.test/a@b"}) {
        const auto out = parse(impl.setSetting("remoteSeed", url));
        LOGOS_ASSERT_TRUE(out.contains("error"));
        LOGOS_ASSERT_TRUE(out["error"].get<std::string>().find("s3cr3t") == std::string::npos);
        LOGOS_ASSERT_EQ(parse(impl.getSettings())["remoteSeed"].get<std::string>(),
                        std::string("https://kept.example.test"));
    }
}

/// The authority ends at the first `/`, `?` or `#` after `://`, so an `@`
/// after any of them is not userinfo. One row per terminator; each is also
/// the control that the rule above is on the authority and not on the URL.
LOGOS_TEST(an_at_after_the_host_is_not_a_credential)
{
    for (const std::string url : {"https://seed.example.test/a@b",
                                  "https://seed.example.test?u=a@b",
                                  "https://seed.example.test#a@b"}) {
        auto impl = makeRadicleImpl(SeedClient{}, LocalStore{},
                                    SettingsStore{freshSettingsPath("seed-at-after-host")});
        const auto out = parse(impl.setSetting("remoteSeed", url));
        LOGOS_ASSERT_FALSE(out.contains("error"));
        LOGOS_ASSERT_EQ(parse(impl.getSettings())["remoteSeed"].get<std::string>(), url);
    }
}

LOGOS_TEST(set_remote_seed_sends_no_request_for_a_url_with_credentials)
{
    logos_test::EventCapture events;
    const auto path = settingsCarryingSeed("seed-credentials-no-request",
                                           "https://kept.example.test");
    FakeSeed fake;
    fake.replies[""] = kSeedIndex;   // every request would succeed
    auto impl = makeRadicleImpl(fakeSeedClient(fake, "https://kept.example.test"), LocalStore{},
                                SettingsStore{path});

    const auto out = parse(impl.setRemoteSeed("https://user:s3cr3t@seed.example.test"));
    LOGOS_ASSERT_TRUE(out.contains("error"));
    LOGOS_ASSERT_TRUE(out["error"].get<std::string>().find("s3cr3t") == std::string::npos);
    LOGOS_ASSERT_TRUE(fake.requested.empty());
    LOGOS_ASSERT_EQ(parse(impl.getSettings())["remoteSeed"].get<std::string>(),
                    std::string("https://kept.example.test"));
    LOGOS_ASSERT_EQ(parse(impl.getCapabilities())["remoteSeed"].get<std::string>(),
                    std::string("https://kept.example.test"));
    LOGOS_ASSERT_TRUE(events.all("remoteSeedChanged").empty());
}

// ---------------------------------------------------------------------------
// listKnownSeeds — the built-ins only, deliberately NOT including
// preferredSeeds from a local profile's config.json.
// ---------------------------------------------------------------------------

/// Documents a real shipped bug that would silently return if `preferredSeeds`
/// were ever merged back in: those are peer-to-peer addresses (port 8776),
/// not the HTTPS JSON API this module proxies to, and offering them in the
/// picker showed the previous seed's data under the wrong name.
LOGOS_TEST(list_known_seeds_returns_only_builtins_even_with_a_local_profile_config)
{
    ScopedRadHome home("known-seeds");
    home.makeStorage();
    std::ofstream cfg(home.dir + "/config.json");
    cfg << R"({"preferredSeeds":["z6MkrLMM@my-own-seed.example.test:8776"]})";
    cfg.close();

    // Sanity check: the profile really does have a preferred seed to omit.
    LocalStore store;
    LOGOS_ASSERT_FALSE(store.preferredSeedUrls().empty());

    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{});
    const auto out = parse(impl.listKnownSeeds());

    LOGOS_ASSERT_TRUE(out.contains("items"));
    for (const auto& item : out["items"]) {
        LOGOS_ASSERT_EQ(item["source"].get<std::string>(), std::string("builtin"));
        const std::string url = item["url"].get<std::string>();
        LOGOS_ASSERT_TRUE(url.find("my-own-seed.example.test") == std::string::npos);
    }
    // Exactly the three known built-ins, no more.
    LOGOS_ASSERT_EQ(out["items"].size(), size_t(3));
}

LOGOS_TEST(list_known_seeds_is_the_same_regardless_of_local_profile_availability)
{
    // With no profile at all, the answer must be identical: listKnownSeeds()
    // is source-neutral and must not depend on local availability either.
    ScopedRadHome home("known-seeds-no-profile");

    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{});
    const auto out = parse(impl.listKnownSeeds());
    LOGOS_ASSERT_EQ(out["items"].size(), size_t(3));
}

// ---------------------------------------------------------------------------
// Settings, and the capability fields that report which node is in use.
// ---------------------------------------------------------------------------

LOGOS_TEST(get_settings_reports_defaults_when_nothing_has_been_persisted)
{
    ScopedRadHome home("settings-defaults");
    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{},
                                SettingsStore{scratchSettingsPath("defaults")});

    // `explore` — the first-run default, because a fresh install may have no
    // Radicle home and `local` there can show nothing at all. See
    // SettingsStore::normalised() for the whole argument.
    const auto out = parse(impl.getSettings());
    LOGOS_ASSERT_EQ(out["mode"].get<std::string>(), std::string("explore"));
    LOGOS_ASSERT_TRUE(out["gitPath"].get<std::string>().empty());
}

LOGOS_TEST(get_settings_reports_exactly_five_keys_before_and_after_every_write)
{
    // "getSettings reports the five keys and no other", for BOTH halves of the
    // scenario: against a file that has never been written, and again after
    // `setSetting` has accepted a value for each key. `contains()` on the five
    // names cannot see a sixth key; the count can, which is the gap issue #64
    // records.
    //
    // The reply to every write is counted as well as the read that follows it,
    // because `setSetting` returns the whole object and a caller re-renders
    // from that reply alone.
    //
    // The scratch file is REMOVED first. `scratchSettingsPath` names a fixed
    // directory under TMPDIR that nothing cleans, and this test writes all five
    // keys into it, so on a second local run the opening read below would be of
    // a file that already holds `mode:"local"`, a home and a seed — not of one
    // that has never been written, which is the half of the scenario it claims.
    // The existence check after the removal makes a removal that did not take
    // fail here, rather than quietly weaken the first read.
    ScopedRadHome home("settings-five-keys");
    const auto settingsPath = scratchSettingsPath("five-keys");
    std::error_code removeEc;
    std::filesystem::remove(settingsPath, removeEc);
    LOGOS_ASSERT_FALSE(std::filesystem::exists(settingsPath, removeEc));
    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{},
                                SettingsStore{settingsPath});

    LOGOS_ASSERT_EQ(parse(impl.getSettings()).size(), size_t(5));

    // One accepted value per key. `gitPath` is the empty string, which means
    // "find it on PATH" and is accepted everywhere; a real path would make this
    // test depend on where git is installed.
    const std::vector<std::pair<std::string, std::string>> writes = {
        {"mode",       "local"},
        {"radHome",    home.dir},
        {"radSocket",  "/run/user/1000/rad.sock"},
        {"gitPath",    ""},
        {"remoteSeed", "https://seed.example.test"},
    };
    for (const auto& write : writes) {
        const auto reply = parse(impl.setSetting(write.first, write.second));
        LOGOS_ASSERT_FALSE(reply.contains("error"));
        LOGOS_ASSERT_EQ(reply.size(), size_t(5));
        LOGOS_ASSERT_EQ(parse(impl.getSettings()).size(), size_t(5));
    }
}

LOGOS_TEST(a_seed_that_cannot_be_reached_is_accepted_by_a_settings_write)
{
    // "A seed URL is checked for its shape only." `.invalid` is reserved by RFC
    // 2606 and never resolves, so a settings write that went to the network to
    // ask whether the seed answers would be refused here — and the unit-test
    // sandbox has no network at all, so the refusal would not depend on DNS.
    //
    // Asserted on the reply AND on a later read, because a reply that said
    // "ok" and dropped the value would pass the first alone.
    ScopedRadHome home("settings-unreachable-seed");
    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{},
                                SettingsStore{scratchSettingsPath("unreachable-seed")});

    const auto written = parse(impl.setSetting("remoteSeed", "https://seed.invalid"));
    LOGOS_ASSERT_FALSE(written.contains("error"));

    LOGOS_ASSERT_EQ(parse(impl.getSettings())["remoteSeed"].get<std::string>(),
                    std::string("https://seed.invalid"));
}

LOGOS_TEST(a_setting_written_through_the_module_is_readable_through_it)
{
    ScopedRadHome home("settings-roundtrip");
    const auto path = scratchSettingsPath("roundtrip");
    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{}, SettingsStore{path});

    // A NON-default mode, so this proves the value made the round trip rather
    // than the read simply falling back to the default. Writing `explore` would
    // read back correctly even if the write had been dropped entirely.
    const auto written = parse(impl.setSetting("mode", "local"));
    LOGOS_ASSERT_FALSE(written.contains("error"));

    const auto read = parse(impl.getSettings());
    LOGOS_ASSERT_EQ(read["mode"].get<std::string>(), std::string("local"));
}

/// "A settings write replies with the settings as read, not the file as
/// stored", across the module boundary: the reply a view re-renders from is
/// what `getSettings` then reports, while the file keeps the members this
/// build cannot interpret.
LOGOS_TEST(a_settings_write_replies_with_what_get_settings_reports_not_the_file)
{
    ScopedRadHome home("settings-reply-normalised");
    const auto path = settingsHolding(
        "reply-normalised",
        R"({"mode":"turbo","remoteSeed":"https://a.example","futureKey":"x"})");
    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{}, SettingsStore{path});

    const auto reply = parse(impl.setSetting("radHome", "/home/u/.radicle"));

    LOGOS_ASSERT_FALSE(reply.contains("error"));
    LOGOS_ASSERT_EQ(reply.size(), size_t(5));
    LOGOS_ASSERT_FALSE(reply.contains("futureKey"));
    LOGOS_ASSERT_EQ(reply["mode"].get<std::string>(), std::string("explore"));
    LOGOS_ASSERT_EQ(reply["remoteSeed"].get<std::string>(), std::string("https://a.example"));
    LOGOS_ASSERT_EQ(reply["radHome"].get<std::string>(), std::string("/home/u/.radicle"));
    LOGOS_ASSERT_EQ(reply, parse(impl.getSettings()));

    const auto disk = settingsOnDisk(path);
    LOGOS_ASSERT_EQ(disk["mode"].get<std::string>(), std::string("turbo"));
    LOGOS_ASSERT_EQ(disk["futureKey"].get<std::string>(), std::string("x"));
}

LOGOS_TEST(set_setting_refuses_an_unknown_key_through_the_module_boundary)
{
    ScopedRadHome home("settings-unknown");
    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{},
                                SettingsStore{scratchSettingsPath("unknown")});

    const auto out = parse(impl.setSetting("nonsense", "x"));
    // The module's one failure shape, same as every other method.
    LOGOS_ASSERT_TRUE(out.contains("error"));
}

LOGOS_TEST(set_setting_refuses_a_git_path_that_does_not_exist_and_names_it)
{
    // The negative case that makes the setting meaningful at this layer too:
    // a module that accepted any string would pass a happy-path test.
    ScopedRadHome home("settings-bad-git");
    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{},
                                SettingsStore{scratchSettingsPath("bad-git")});

    const auto out = parse(impl.setSetting("gitPath", "/definitely/not/here/git"));
    LOGOS_ASSERT_TRUE(out.contains("error"));
    LOGOS_ASSERT_CONTAINS(out["error"].get<std::string>(),
                          std::string("/definitely/not/here/git"));
}

LOGOS_TEST(capabilities_report_the_active_mode_and_that_every_mode_can_start)
{
    // This test used to assert the opposite for Embedded — not startable, with
    // a reason naming a later milestone — and it FAILED when Embedded gained a
    // home, which is exactly what it was for. It is kept rather than deleted
    // because the property it pins is unchanged: capabilities must report the
    // mode actually in force and whether THAT mode can start, per mode.
    //
    // The `modeUnavailableReason` assertion is the part that carries the
    // change. It must be empty for a startable mode: it is what `SourceToggle`
    // and `ModePicker` render as a caveat, so a leftover sentence would put
    // "this build cannot start the selected mode" under a mode that now can.
    ScopedRadHome home("caps-mode");
    ScopedXdgDataHome xdg("caps-mode");
    const auto path = scratchSettingsPath("caps-mode");
    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{}, SettingsStore{path});

    for (const char* mode : {"explore", "local", "embedded"}) {
        impl.setSetting("mode", mode);
        const auto caps = parse(impl.getCapabilities());
        LOGOS_ASSERT_EQ(caps["mode"].get<std::string>(), std::string(mode));
        LOGOS_ASSERT_TRUE(caps["modeStartable"].get<bool>());
        LOGOS_ASSERT_TRUE(caps["modeUnavailableReason"].get<std::string>().empty());
    }

    // Input-dependent, and the reason this is not vacuous: a `modeStartable`
    // stuck at true would satisfy the loop above. A mode this build cannot
    // interpret must still report false, with a sentence.
    //
    // Driven through a settings FILE rather than `setSetting`, because
    // `setSetting` validates and would refuse — which is the point: the only
    // way an unknown mode reaches capabilities is off disk.
    xdg.writeSettings("{\"mode\":\"turbo\"}");
    RadicleImpl fromDisk;
    const auto caps = parse(fromDisk.getCapabilities());
    // `load()` sanitises an unknown mode to explore, so what capabilities
    // report is a startable mode — which is itself the property under test:
    // there is no reachable state in which `mode` names something unstartable.
    LOGOS_ASSERT_EQ(caps["mode"].get<std::string>(), std::string("explore"));
    LOGOS_ASSERT_TRUE(caps["modeStartable"].get<bool>());
    LOGOS_ASSERT_FALSE(SettingsStore::modeIsStartable("turbo"));
}

LOGOS_TEST(capabilities_report_which_modes_are_startable_not_just_the_current_one)
{
    // The honesty guarantee the mode picker depends on. `modeStartable` answers
    // a question about the CURRENT mode; a picker offering three rows needs the
    // answer for all three, and deriving one from the other is not possible:
    // in `local` mode (the default, and where a first-time user always is)
    // `modeStartable` is true, which says nothing at all about Embedded.
    //
    // Before this field existed the UI derived the set from that boolean, so in
    // the default state the Embedded row carried no caveat — the user selected
    // it, it persisted, and only THEN did a warning appear. That is exactly the
    // "control that silently does nothing" the design refuses to ship.
    //
    // Asserted in the DEFAULT (`local`) state on purpose: the buggy derivation
    // was correct in every other state, so a test that first switched to
    // embedded would have passed against it.
    //
    // Embedded is now IN the set, and this test failed when it joined — which
    // is what it was written to do. The field it pins is unchanged and still
    // needed: `modeStartable` is one boolean about one mode, and a picker
    // drawing three rows cannot derive three answers from it. That stays true
    // whether the set is two entries or three, and it is what a fourth mode
    // would rely on.
    ScopedRadHome home("caps-startable-set");
    ScopedXdgDataHome xdg("caps-startable-set");
    const auto path = scratchSettingsPath("caps-startable-set");
    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{}, SettingsStore{path});

    impl.setSetting("mode", "local");
    const auto caps = parse(impl.getCapabilities());

    LOGOS_ASSERT_EQ(caps["mode"].get<std::string>(), std::string("local"));
    LOGOS_ASSERT_TRUE(caps["modeStartable"].get<bool>());

    LOGOS_ASSERT_TRUE(caps.contains("startableModes"));
    LOGOS_ASSERT_TRUE(caps["startableModes"].is_array());

    const auto startable = caps["startableModes"];
    const auto has = [&startable](const char* mode) {
        for (const auto& m : startable)
            if (m.is_string() && m.get<std::string>() == mode) return true;
        return false;
    };

    LOGOS_ASSERT_TRUE(has("local"));
    LOGOS_ASSERT_TRUE(has("explore"));
    LOGOS_ASSERT_TRUE(has("embedded"));

    // The set is reported, not invented: it must agree exactly with the store's
    // own answer, element for element. This is what keeps the field a view of
    // `startableModes()` rather than a second list `getCapabilities` maintains
    // — the drift that would let the UI and the module disagree about which
    // modes work, with nothing failing.
    LOGOS_ASSERT_EQ(startable.size(), SettingsStore::startableModes().size());
    for (const auto& m : SettingsStore::startableModes())
        LOGOS_ASSERT_TRUE(has(m.c_str()));

    // And it contains nothing else — an unknown mode must not appear, or the
    // agreement above could be satisfied by a superset.
    LOGOS_ASSERT_FALSE(has("turbo"));
}

LOGOS_TEST(the_startable_set_does_not_change_with_the_selected_mode)
{
    // Input-dependent in the direction that matters: the set is a fact about
    // the BUILD, so selecting the unstartable mode must not make it startable
    // and must not drop a mode that still is. A capabilities call that returned
    // "everything except the current mode when the current mode is bad" would
    // pass the test above and fail here.
    ScopedRadHome home("caps-startable-stable");
    const auto path = scratchSettingsPath("caps-startable-stable");
    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{}, SettingsStore{path});

    impl.setSetting("mode", "local");
    const auto inLocal = parse(impl.getCapabilities())["startableModes"];

    impl.setSetting("mode", "embedded");
    const auto inEmbedded = parse(impl.getCapabilities())["startableModes"];

    // Asserted non-empty first, or this whole test passes vacuously against a
    // build with no `startableModes` at all: two absent values compare equal.
    LOGOS_ASSERT_TRUE(inLocal.is_array());
    LOGOS_ASSERT_FALSE(inLocal.empty());
    LOGOS_ASSERT_EQ(inLocal.dump(), inEmbedded.dump());
}

LOGOS_TEST(embedded_mode_does_not_alias_the_existing_local_profile)
{
    // The identity-confusion failure this whole milestone exists to prevent,
    // arriving through the mode picker itself.
    //
    // Embedded promises "a SEPARATE identity from any node you already run".
    // `storeForSettings` once special-cased only `explore`, so embedded fell
    // through to the same env resolution as `local` — a user who selected it
    // got their EXISTING node's DID in the chrome, their existing repositories,
    // and writes enabled against them, all under a segment reading "Embedded".
    //
    // Embedded now resolves a home of its OWN, from the XDG data dir alone. So
    // the assertion is no longer "no home" — it is the stronger and more
    // durable "a DIFFERENT home, and specifically not the one RAD_HOME names".
    // The weaker version would pass against a resolver that returned empty for
    // every mode, which is exactly what it used to be asserting.
    ScopedRadHome home("caps-embedded-own-home");
    home.makeStorage();
    ScopedXdgDataHome xdg("embedded-own-home");

    const auto path = scratchSettingsPath("embedded-own-home");
    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{}, SettingsStore{path});

    // `local` first, to prove the profile IS visible from this environment —
    // without this the assertions below would pass against a module that could
    // never see any profile at all.
    impl.setSetting("mode", "local");
    const auto usingLocal = parse(impl.getCapabilities());
    LOGOS_ASSERT_EQ(usingLocal["radHome"].get<std::string>(), home.dir);
    LOGOS_ASSERT_TRUE(usingLocal["localAvailable"].get<bool>());

    impl.setSetting("mode", "embedded");
    const auto caps = parse(impl.getCapabilities());

    LOGOS_ASSERT_EQ(caps["mode"].get<std::string>(), std::string("embedded"));

    // A home of its own, under this Basecamp profile's data dir.
    const std::string embeddedHome = caps["radHome"].get<std::string>();
    LOGOS_ASSERT_FALSE(embeddedHome.empty());
    LOGOS_ASSERT_CONTAINS(embeddedHome, xdg.dir);
    LOGOS_ASSERT_EQ(embeddedHome, embeddedHomeFor(xdg.dir, ""));

    // And emphatically NOT the user's. This is the assertion that carries the
    // mode: RAD_HOME names a real, readable profile in this test, and Embedded
    // must not be pointed at it.
    LOGOS_ASSERT_TRUE(embeddedHome != home.dir);
    LOGOS_ASSERT_FALSE(caps["localAvailable"].get<bool>());
    LOGOS_ASSERT_FALSE(caps["canWriteLocal"].get<bool>());
}

LOGOS_TEST(embedded_with_no_resolvable_home_is_inert_rather_than_aliasing_rad_home)
{
    // **The aliasing bug, reached through the one input combination every other
    // Embedded test here structurally cannot drive.**
    //
    // `embeddedHomeFor()` returns "" when neither XDG_DATA_HOME nor HOME is set
    // — correct, and pinned in test_settings_store.cpp. But an empty
    // `configuredHome` is precisely what `resolveHome()` reads as "not
    // configured", so it falls through to RAD_HOME. Passing that empty string
    // into `resolvePathsFromEnv()` therefore pointed Embedded at the user's own
    // profile: the exact failure this mode exists to prevent, arriving through
    // a composition where each half is individually correct.
    //
    // Every other Embedded test uses ScopedXdgDataHome AND ScopedRadHome
    // together, so `embeddedHomeFromEnv()` is never empty in them and the
    // fall-through is unreachable. That is why the bug survived: not a missing
    // assertion, a missing INPUT.
    //
    // RAD_HOME is set to a real, readable profile, so a fall-through would
    // produce `localAvailable: true` and a populated home — loudly wrong rather
    // than subtly so.
    ScopedRadHome home("embedded-no-xdg");
    home.makeStorage();
    ScopedUnsetEnv noXdg("XDG_DATA_HOME");
    ScopedUnsetEnv noHome("HOME");

    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{},
                                SettingsStore{scratchSettingsPath("embedded-no-xdg")});

    // `local` first, and asserted, so this test cannot pass against a module
    // that never resolves any home at all. Without it every assertion below is
    // satisfied by a build where all three modes are inert.
    impl.setSetting("mode", "local");
    LOGOS_ASSERT_EQ(parse(impl.getCapabilities())["radHome"].get<std::string>(), home.dir);

    // setSetting rebuilds the store through storeForSettings(), which is the
    // function under test.
    impl.setSetting("mode", "embedded");
    const auto caps = parse(impl.getCapabilities());

    LOGOS_ASSERT_EQ(caps["mode"].get<std::string>(), std::string("embedded"));

    // THE assertion. Not merely "empty" — specifically not RAD_HOME's value,
    // which is what the fall-through produces. Both are checked because they
    // fail differently: a home that is empty is inert, and a home that is
    // someone else's is the aliasing bug.
    LOGOS_ASSERT_TRUE(caps["radHome"].get<std::string>() != home.dir);
    LOGOS_ASSERT_TRUE(caps["radHome"].get<std::string>().empty());
    LOGOS_ASSERT_FALSE(caps["localAvailable"].get<bool>());
    LOGOS_ASSERT_FALSE(caps["canWriteLocal"].get<bool>());

    // And it says why, rather than going blank. The message must not be the
    // dangling "...Radicle home at " that concatenating an empty home produced.
    const std::string reason = caps["writeUnavailableReason"].get<std::string>();
    LOGOS_ASSERT_FALSE(reason.empty());
    LOGOS_ASSERT_CONTAINS(reason, std::string("XDG_DATA_HOME"));
    LOGOS_ASSERT_TRUE(reason.find("home at  ") == std::string::npos);
}

LOGOS_TEST(the_embedded_identity_methods_refuse_when_no_home_can_be_resolved)
{
    // The same emptiness through the two methods that already guarded it. Kept
    // beside the test above so the three paths that must agree are read
    // together — `storeForSettings()` was the odd one out, and a future edit
    // that re-introduced the gap in any one of them fails here.
    ScopedRadHome home("embedded-methods-no-xdg");
    home.makeStorage();
    ScopedUnsetEnv noXdg("XDG_DATA_HOME");
    ScopedUnsetEnv noHome("HOME");

    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{},
                                SettingsStore{scratchSettingsPath("embedded-methods")});

    // The read reports a problem rather than an error: the question was
    // answered, and the answer is that there is nowhere to put an identity.
    const auto probe = parse(impl.getEmbeddedIdentity());
    LOGOS_ASSERT_TRUE(probe["home"].get<std::string>().empty());
    LOGOS_ASSERT_FALSE(probe["exists"].get<bool>());
    LOGOS_ASSERT_FALSE(probe["encrypted"].get<bool>());
    LOGOS_ASSERT_FALSE(probe["problem"].get<std::string>().empty());

    // The write refuses outright, and creates nothing anywhere — least of all
    // in the profile RAD_HOME names.
    const auto created = parse(impl.createEmbeddedIdentity("tester", ""));
    LOGOS_ASSERT_TRUE(created.contains("error"));

    struct stat st{};
    LOGOS_ASSERT_TRUE(::stat((home.dir + "/keys").c_str(), &st) != 0);
}

LOGOS_TEST(embedded_with_no_identity_yet_does_not_tell_the_user_to_run_rad_auth)
{
    // A user chooses Embedded precisely because they do not have `rad`. Telling
    // them to install it and run `rad auth` is advice for the mode they did not
    // pick, and it arrives at the one moment they are most likely to believe
    // the module is broken.
    //
    // The assertion is on both halves — the wrong advice is absent AND the
    // right explanation is present — because a reason that went empty would
    // satisfy the first alone, and an empty reason is the "blank pane" failure
    // this repo has shipped before.
    ScopedRadHome home("caps-embedded-reason");
    home.makeStorage();
    ScopedXdgDataHome xdg("embedded-reason");

    const auto path = scratchSettingsPath("embedded-reason");
    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{}, SettingsStore{path});

    // Local first, and asserted, because the `rad auth` advice must SURVIVE
    // there. Without this the test passes against a build that deleted the
    // sentence outright, which would strand every user who really does need it.
    impl.setSetting("mode", "local");
    // A home with storage but no key: available, so the reason comes from the
    // write probe rather than from the absent-profile path. Use a home with no
    // storage instead to reach the sentence under test.
    const auto localCaps = parse(impl.getCapabilities());
    LOGOS_ASSERT_TRUE(localCaps["localAvailable"].get<bool>());

    impl.setSetting("mode", "embedded");
    const auto caps = parse(impl.getCapabilities());
    const std::string reason = caps["writeUnavailableReason"].get<std::string>();

    LOGOS_ASSERT_FALSE(reason.empty());
    LOGOS_ASSERT_TRUE(reason.find("rad auth") == std::string::npos);
    // It names the home, so a user can see WHERE the identity would go, and
    // states the consequence the whole mode turns on.
    LOGOS_ASSERT_CONTAINS(reason, caps["radHome"].get<std::string>());
    LOGOS_ASSERT_CONTAINS(reason, std::string("separate identity"));
}

LOGOS_TEST(the_rad_auth_advice_survives_for_a_local_home_with_no_profile)
{
    // The other direction of the test above, as its own case because it needs a
    // different environment: `local` pointed at a home with NO storage is
    // exactly the user who should be told to install Radicle. A change that
    // replaced the default wording everywhere would pass the embedded test and
    // fail here.
    ScopedRadHome home("caps-local-no-profile-advice");
    // Deliberately no makeStorage().
    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{},
                                SettingsStore{scratchSettingsPath("local-advice")});

    impl.setSetting("mode", "local");
    const auto caps = parse(impl.getCapabilities());

    LOGOS_ASSERT_FALSE(caps["localAvailable"].get<bool>());
    LOGOS_ASSERT_CONTAINS(caps["writeUnavailableReason"].get<std::string>(),
                          std::string("rad auth"));
}

// ---------------------------------------------------------------------------
// The embedded identity: reading what is there, and creating it.
// ---------------------------------------------------------------------------

LOGOS_TEST(the_embedded_identity_reports_the_home_and_that_nothing_is_there_yet)
{
    ScopedRadHome home("embedded-identity-empty");
    home.makeStorage();                 // a REAL profile in the environment...
    ScopedXdgDataHome xdg("embedded-identity-empty");

    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{},
                                SettingsStore{scratchSettingsPath("emb-id-empty")});

    const auto out = parse(impl.getEmbeddedIdentity());

    LOGOS_ASSERT_EQ(out["home"].get<std::string>(), embeddedHomeFor(xdg.dir, ""));
    // ...which must NOT be reported as the embedded one. This is the assertion
    // that makes the reply about the embedded home rather than about whatever
    // profile happens to be reachable.
    LOGOS_ASSERT_TRUE(out["home"].get<std::string>() != home.dir);
    LOGOS_ASSERT_FALSE(out["exists"].get<bool>());
    LOGOS_ASSERT_TRUE(out["nodeId"].get<std::string>().empty());
    // False because there is no key to describe, and with no `problem` — the
    // home resolved and every question was answered. An `encrypted:false`
    // carrying a problem would be a key that could not be read, which is a
    // different state and must not be reachable from an empty home.
    LOGOS_ASSERT_FALSE(out["encrypted"].get<bool>());
    LOGOS_ASSERT_TRUE(out["problem"].get<std::string>().empty());
}

LOGOS_TEST(the_reported_encryption_is_observed_from_the_key_not_echoed_from_a_call)
{
    // The field a LATER session reads. Both directions, against two separate
    // homes, each read back through a FRESH `RadicleImpl` that never saw the
    // creating reply — so a module echoing what it was told has nothing to echo
    // and an implementation hardcoding either answer fails one leg.
    ScopedRadHome home("embedded-encrypted-probe");

    ScopedXdgDataHome plain("embedded-enc-plain");
    {
        auto creating = makeRadicleImpl(SeedClient{}, LocalStore{},
                                        SettingsStore{scratchSettingsPath("emb-enc-plain-a")});
        LOGOS_ASSERT_TRUE(parse(creating.createEmbeddedIdentity("tester", ""))["created"]
                              .get<bool>());
    }
    {
        auto reading = makeRadicleImpl(SeedClient{}, LocalStore{},
                                       SettingsStore{scratchSettingsPath("emb-enc-plain-b")});
        const auto out = parse(reading.getEmbeddedIdentity());
        LOGOS_ASSERT_TRUE(out["exists"].get<bool>());
        LOGOS_ASSERT_FALSE(out["encrypted"].get<bool>());
        LOGOS_ASSERT_TRUE(out["problem"].get<std::string>().empty());
    }

    ScopedXdgDataHome sealed("embedded-enc-sealed");
    {
        auto creating = makeRadicleImpl(SeedClient{}, LocalStore{},
                                        SettingsStore{scratchSettingsPath("emb-enc-sealed-a")});
        LOGOS_ASSERT_TRUE(
            parse(creating.createEmbeddedIdentity("tester", "correct horse battery"))["created"]
                .get<bool>());
    }
    {
        auto reading = makeRadicleImpl(SeedClient{}, LocalStore{},
                                       SettingsStore{scratchSettingsPath("emb-enc-sealed-b")});
        const auto out = parse(reading.getEmbeddedIdentity());
        LOGOS_ASSERT_TRUE(out["exists"].get<bool>());
        LOGOS_ASSERT_TRUE(out["encrypted"].get<bool>());
        // No passphrase was supplied to this instance and no agent holds the
        // key, so a `problem` here would mean the probe needed a secret it does
        // not have — which is the property that makes the field askable at all.
        LOGOS_ASSERT_TRUE(out["problem"].get<std::string>().empty());
    }
}

LOGOS_TEST(reporting_the_embedded_identity_leaves_every_key_file_as_it_was)
{
    // "Reporting encryption leaves the key untouched", asked of the whole read
    // through the module rather than of the Rust probe alone. The scenario's
    // words are: every file under the home's `keys` directory is byte-for-byte
    // what it was before the call, and the reply reports `encrypted:true`.
    //
    // The sealed identity is created through the module and read back through
    // it, with a snapshot of every file in between. A snapshot of the private
    // key alone would miss a read that rewrote the public half or left a stray
    // file beside the pair, so names and bytes are both compared.
    ScopedRadHome home("embedded-report-immutable");
    ScopedXdgDataHome xdg("embedded-report-immutable");

    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{},
                                SettingsStore{scratchSettingsPath("emb-immutable")});
    LOGOS_ASSERT_TRUE(
        parse(impl.createEmbeddedIdentity("tester", "correct horse battery"))["created"]
            .get<bool>());

    const std::string keys = embeddedHomeFor(xdg.dir, "") + "/keys";
    auto snapshot = [&keys]() {
        std::map<std::string, std::string> files;
        for (const auto& entry : std::filesystem::directory_iterator(keys)) {
            std::ifstream in(entry.path(), std::ios::binary);
            files[entry.path().filename().string()] =
                std::string(std::istreambuf_iterator<char>(in),
                            std::istreambuf_iterator<char>());
        }
        return files;
    };

    const auto before = snapshot();
    // Both halves of the key are there to be compared. Without this, two empty
    // maps would compare equal for a home whose keys directory never filled.
    LOGOS_ASSERT_TRUE(before.count("radicle") == 1);
    LOGOS_ASSERT_TRUE(before.count("radicle.pub") == 1);

    const auto out = parse(impl.getEmbeddedIdentity());
    LOGOS_ASSERT_TRUE(out["exists"].get<bool>());
    LOGOS_ASSERT_TRUE(out["encrypted"].get<bool>());

    LOGOS_ASSERT_TRUE(snapshot() == before);
}

LOGOS_TEST(an_unreadable_embedded_key_carries_a_problem_through_the_module)
{
    // The module's own composition of the answer, which the Rust probe's test
    // cannot see: `getEmbeddedIdentity()` must forward the probe's `problem`
    // alongside `encrypted:false`, or an unreadable key reads as an
    // unencrypted one — and a surface starts the node with an empty
    // passphrase against a key it could not open.
    //
    // The two legs are the SAME home, so the only thing that moves is whether
    // the private key can be read: a reply stuck on `problem:""`, or stuck on a
    // non-empty one, fails one of them.
    ScopedRadHome home("embedded-key-unreadable");
    ScopedXdgDataHome xdg("embedded-key-unreadable");

    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{},
                                SettingsStore{scratchSettingsPath("emb-unreadable")});
    LOGOS_ASSERT_TRUE(parse(impl.createEmbeddedIdentity("tester", ""))["created"].get<bool>());

    const auto readable = parse(impl.getEmbeddedIdentity());
    LOGOS_ASSERT_TRUE(readable["exists"].get<bool>());
    LOGOS_ASSERT_FALSE(readable["encrypted"].get<bool>());
    LOGOS_ASSERT_TRUE(readable["problem"].get<std::string>().empty());

    // A directory where the private key was: `exists` (which looks at the public
    // key and `config.json`) is unaffected, and the key cannot be read.
    const std::string key = embeddedHomeFor(xdg.dir, "") + "/keys/radicle";
    std::error_code ec;
    std::filesystem::remove(key, ec);
    LOGOS_ASSERT_TRUE(!ec);
    std::filesystem::create_directory(key, ec);
    LOGOS_ASSERT_TRUE(!ec);

    const auto unreadable = parse(impl.getEmbeddedIdentity());
    LOGOS_ASSERT_TRUE(unreadable["exists"].get<bool>());
    LOGOS_ASSERT_FALSE(unreadable["encrypted"].get<bool>());
    LOGOS_ASSERT_FALSE(unreadable["problem"].get<std::string>().empty());
    LOGOS_ASSERT_FALSE(unreadable.contains("error"));
}

LOGOS_TEST(no_data_directory_still_reports_every_field_and_no_error)
{
    // `the_embedded_identity_methods_refuse_when_no_home_can_be_resolved` reads
    // four of the five fields; this reads the fifth and, as the scenario states
    // it, that all five are PRESENT. `operator[]` on a parsed object adds a
    // missing key as null, so a reply that dropped a field is only seen by
    // `contains`.
    ScopedRadHome home("embedded-no-data-fields");
    home.makeStorage();
    ScopedUnsetEnv noXdg("XDG_DATA_HOME");
    ScopedUnsetEnv noHome("HOME");

    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{},
                                SettingsStore{scratchSettingsPath("emb-no-data-fields")});

    const auto out = parse(impl.getEmbeddedIdentity());
    for (const char* field : {"home", "exists", "nodeId", "encrypted", "problem"})
        LOGOS_ASSERT_TRUE(out.contains(field));
    LOGOS_ASSERT_FALSE(out.contains("error"));
    LOGOS_ASSERT_TRUE(out["nodeId"].get<std::string>().empty());
}

LOGOS_TEST(creating_the_embedded_identity_makes_one_the_module_can_then_report)
{
    // The whole round trip: create, and see the same identity come back through
    // the read path. Asserting the node id MATCHES is what distinguishes a real
    // creation from a reply invented and never written.
    ScopedRadHome home("embedded-identity-create");
    ScopedXdgDataHome xdg("embedded-identity-create");

    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{},
                                SettingsStore{scratchSettingsPath("emb-id-create")});

    LOGOS_ASSERT_FALSE(parse(impl.getEmbeddedIdentity())["exists"].get<bool>());

    const auto created = parse(impl.createEmbeddedIdentity("tester", ""));
    LOGOS_ASSERT_FALSE(created.contains("error"));
    LOGOS_ASSERT_TRUE(created["created"].get<bool>());
    const std::string nid = created["nodeId"].get<std::string>();
    LOGOS_ASSERT_FALSE(nid.empty());
    LOGOS_ASSERT_EQ(created["home"].get<std::string>(), embeddedHomeFor(xdg.dir, ""));

    const auto after = parse(impl.getEmbeddedIdentity());
    LOGOS_ASSERT_TRUE(after["exists"].get<bool>());
    // The SAME identity, not merely some identity: a read path pointed at a
    // different home would report `exists:false`, and one that invented an id
    // would report a different string.
    LOGOS_ASSERT_EQ(after["nodeId"].get<std::string>(), nid);
}

LOGOS_TEST(creating_an_embedded_identity_never_touches_the_users_own_home)
{
    // The irreversible failure, and the only one worth a test of its own: a
    // creation that resolved the user's `~/.radicle` would refuse (their
    // keystore exists) or, worse, overwrite it.
    //
    // RAD_HOME points at a scratch home with no profile — so if creation read
    // it, a profile would appear THERE and the assertion below would catch it.
    // That is the input-dependent form: the two homes are different and only
    // one of them may gain a key.
    ScopedRadHome home("embedded-create-isolation");
    ScopedXdgDataHome xdg("embedded-create-isolation");

    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{},
                                SettingsStore{scratchSettingsPath("emb-iso")});

    const auto created = parse(impl.createEmbeddedIdentity("tester", ""));
    LOGOS_ASSERT_TRUE(created["created"].get<bool>());

    struct stat st{};
    LOGOS_ASSERT_TRUE(::stat((home.dir + "/keys").c_str(), &st) != 0);
    LOGOS_ASSERT_TRUE(::stat((home.dir + "/config.json").c_str(), &st) != 0);
    // And the key really did land in the embedded home, or the assertion above
    // is satisfied just as well by a creation that failed entirely.
    LOGOS_ASSERT_TRUE(
        ::stat((embeddedHomeFor(xdg.dir, "") + "/keys/radicle.pub").c_str(), &st) == 0);
}

LOGOS_TEST(a_second_embedded_identity_is_refused_and_names_the_consequence)
{
    // No force, ever: the signing key IS the identity. The refusal is asserted
    // on its WORDING because the `radicle` crate refuses a second init too, so
    // "it errored" is equally true with this module's guard deleted.
    ScopedRadHome home("embedded-create-twice");
    ScopedXdgDataHome xdg("embedded-create-twice");

    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{},
                                SettingsStore{scratchSettingsPath("emb-twice")});

    const auto first = parse(impl.createEmbeddedIdentity("tester", ""));
    const std::string original = first["nodeId"].get<std::string>();
    LOGOS_ASSERT_FALSE(original.empty());

    const auto second = parse(impl.createEmbeddedIdentity("someone-else", ""));
    LOGOS_ASSERT_TRUE(second.contains("error"));
    LOGOS_ASSERT_CONTAINS(second["error"].get<std::string>(),
                          std::string("would overwrite its signing key"));

    // The identity on disk is untouched — which is what the refusal is FOR. A
    // guard that errored after rewriting the keystore passes the check above.
    LOGOS_ASSERT_EQ(parse(impl.getEmbeddedIdentity())["nodeId"].get<std::string>(),
                    original);
}

LOGOS_TEST(the_passphrase_reaches_the_backend_and_the_outcome_is_reported)
{
    // The wizard's passphrase must actually arrive. A module that dropped the
    // argument would create an unencrypted key and report `encrypted:false`,
    // which is why both directions are asserted against two separate homes:
    // one answer for every input proves nothing.
    ScopedRadHome home("embedded-passphrase");

    ScopedXdgDataHome plain("embedded-pass-plain");
    {
        auto impl = makeRadicleImpl(SeedClient{}, LocalStore{},
                                    SettingsStore{scratchSettingsPath("emb-plain")});
        const auto out = parse(impl.createEmbeddedIdentity("tester", ""));
        LOGOS_ASSERT_FALSE(out["encrypted"].get<bool>());
    }

    ScopedXdgDataHome sealed("embedded-pass-sealed");
    {
        auto impl = makeRadicleImpl(SeedClient{}, LocalStore{},
                                    SettingsStore{scratchSettingsPath("emb-sealed")});
        const auto out =
            parse(impl.createEmbeddedIdentity("tester", "correct horse battery"));
        LOGOS_ASSERT_TRUE(out["encrypted"].get<bool>());
    }
}

LOGOS_TEST(creating_the_identity_in_embedded_mode_makes_the_node_readable_at_once)
{
    // Without the rebuild in createEmbeddedIdentity, this instance's
    // LocalReader still points at the home as it was — no profile — and the
    // user sees the wizard succeed while the app goes on saying there is no
    // identity, until a restart. The failure is silent and reads as "creating
    // the identity did nothing".
    ScopedRadHome home("embedded-live-rebuild");
    ScopedXdgDataHome xdg("embedded-live-rebuild");

    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{},
                                SettingsStore{scratchSettingsPath("emb-live")});
    impl.setSetting("mode", "embedded");

    LOGOS_ASSERT_FALSE(parse(impl.getCapabilities())["localAvailable"].get<bool>());

    const auto created = parse(impl.createEmbeddedIdentity("tester", ""));
    LOGOS_ASSERT_TRUE(created["created"].get<bool>());

    const auto caps = parse(impl.getCapabilities());
    LOGOS_ASSERT_TRUE(caps["localAvailable"].get<bool>());
    // The identity the module now reports is the one just created, read back
    // through the capabilities path rather than echoed from the creation reply.
    LOGOS_ASSERT_EQ(caps["nodeId"].get<std::string>(),
                    created["nodeId"].get<std::string>());
}

LOGOS_TEST(creating_the_identity_does_not_repoint_a_module_that_is_in_local_mode)
{
    // The other side of the rebuild: it must be conditional. Creating an
    // embedded identity is a legitimate thing to do while browsing your own
    // node — setting it up for later — and it must not silently swap which node
    // the app is reading.
    ScopedRadHome home("embedded-create-from-local");
    home.makeStorage();
    ScopedXdgDataHome xdg("embedded-create-from-local");

    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{},
                                SettingsStore{scratchSettingsPath("emb-from-local")});
    impl.setSetting("mode", "local");
    LOGOS_ASSERT_EQ(parse(impl.getCapabilities())["radHome"].get<std::string>(), home.dir);

    LOGOS_ASSERT_TRUE(parse(impl.createEmbeddedIdentity("tester", ""))["created"].get<bool>());

    const auto caps = parse(impl.getCapabilities());
    // Still Local, still the user's home. And the mode is unchanged: creating
    // an identity is not choosing a mode.
    LOGOS_ASSERT_EQ(caps["mode"].get<std::string>(), std::string("local"));
    LOGOS_ASSERT_EQ(caps["radHome"].get<std::string>(), home.dir);

    // But the identity really was created — otherwise this test passes against
    // a build where createEmbeddedIdentity does nothing at all.
    LOGOS_ASSERT_TRUE(parse(impl.getEmbeddedIdentity())["exists"].get<bool>());
}

LOGOS_TEST(a_persisted_mode_this_build_does_not_know_does_not_alias_the_local_profile)
{
    // The same identity confusion as the test above, arriving through the one
    // door that test cannot reach: a settings FILE naming a mode this build has
    // never heard of.
    //
    // `set()` validates the mode; `load()` did not, so a hand-edited file, a
    // half-written one, or a file written by a newer build was read back
    // verbatim. `storeForSettings()` then named only `explore` and `embedded`
    // and let everything else fall through to the environment — so an unknown
    // mode inherited Local's behaviour exactly, and the module reported the
    // attached profile's home, `localAvailable: true` and full read access
    // under a mode the UI has no segment for.
    //
    // Both halves are asserted through the production constructor, because both
    // halves live there: the file is read by `settingsPathFromEnv()` and the
    // store is built in the member init list.
    ScopedRadHome home("caps-unknown-mode");
    home.makeStorage();
    ScopedXdgDataHome xdg("unknown-mode");

    // `local` FIRST, from an equally real settings file, to prove this
    // environment's profile IS visible. Without it every assertion below passes
    // just as happily against a module that can never see any profile at all —
    // the "a fixture that answers the same for every input" failure.
    xdg.writeSettings("{\"mode\":\"local\"}");
    {
        RadicleImpl usingLocal;
        const auto caps = parse(usingLocal.getCapabilities());
        LOGOS_ASSERT_EQ(caps["mode"].get<std::string>(), std::string("local"));
        LOGOS_ASSERT_EQ(caps["radHome"].get<std::string>(), home.dir);
        LOGOS_ASSERT_TRUE(caps["localAvailable"].get<bool>());
    }

    xdg.writeSettings("{\"mode\":\"turbo\"}");
    RadicleImpl impl;
    const auto caps = parse(impl.getCapabilities());

    // The unknown value never reaches a consumer. It resolves to Explore — the
    // one mode that touches no local profile — rather than to the `local`
    // default, because a file this build cannot interpret is no basis for
    // claiming a node identity. See SettingsStore::normalised().
    LOGOS_ASSERT_EQ(caps["mode"].get<std::string>(), std::string("explore"));
    // And no profile leaks through, which is the property that matters: home,
    // availability and write access are all as if no node existed.
    LOGOS_ASSERT_TRUE(caps["radHome"].get<std::string>().empty());
    LOGOS_ASSERT_FALSE(caps["localAvailable"].get<bool>());
    LOGOS_ASSERT_FALSE(caps["canWriteLocal"].get<bool>());
}

LOGOS_TEST(capabilities_report_the_resolved_home_and_socket)
{
    ScopedRadHome home("caps-paths");
    home.makeStorage();
    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{},
                                SettingsStore{scratchSettingsPath("caps-paths")});

    const auto caps = parse(impl.getCapabilities());
    // The home actually in use, so a user can see WHICH node they are reading
    // rather than inferring it from whether their repos showed up.
    LOGOS_ASSERT_EQ(caps["radHome"].get<std::string>(), home.dir);
    LOGOS_ASSERT_TRUE(caps.contains("radSocket"));
    LOGOS_ASSERT_TRUE(caps.contains("pathsProblem"));
}

LOGOS_TEST(explore_mode_reports_no_local_home_at_all)
{
    // Explore is not "`local` with the local bits hidden": the user has said
    // they do not want this module touching a local profile, so it must not
    // report one even when a perfectly good profile exists in the environment.
    ScopedRadHome home("caps-explore");
    home.makeStorage();

    const auto path = scratchSettingsPath("explore");
    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{}, SettingsStore{path});

    // `local` first, to prove the profile IS visible — otherwise the assertion
    // below would pass against a module that never sees any profile.
    impl.setSetting("mode", "local");
    LOGOS_ASSERT_EQ(parse(impl.getCapabilities())["radHome"].get<std::string>(), home.dir);

    impl.setSetting("mode", "explore");
    const auto caps = parse(impl.getCapabilities());
    LOGOS_ASSERT_TRUE(caps["radHome"].get<std::string>().empty());
    LOGOS_ASSERT_FALSE(caps["localAvailable"].get<bool>());
}

LOGOS_TEST(capabilities_report_the_git_preflight)
{
    ScopedRadHome home("caps-git");
    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{},
                                SettingsStore{scratchSettingsPath("caps-git")});

    const auto caps = parse(impl.getCapabilities());
    // Present regardless of the answer: a view has to be able to say "no git,
    // so no writes" rather than showing a write button that cannot work.
    LOGOS_ASSERT_TRUE(caps.contains("gitFound"));
    LOGOS_ASSERT_TRUE(caps.contains("gitPath"));
    LOGOS_ASSERT_TRUE(caps.contains("gitVersion"));
    LOGOS_ASSERT_TRUE(caps.contains("gitConfigured"));

    // With no configured path, any git found was auto-detected — so the flag
    // that distinguishes the two must say so.
    LOGOS_ASSERT_FALSE(caps["gitConfigured"].get<bool>());

    // `gitProblem` MUST be empty exactly when `gitFound` is true. Asserting the
    // positive direction here is what stops the four keys' presence standing in
    // for their values: a build reporting a problem alongside a working git
    // would otherwise pass.
    if (caps["gitFound"].get<bool>())
        LOGOS_ASSERT_TRUE(caps["gitProblem"].get<std::string>().empty());
}

LOGOS_TEST(a_refused_configured_git_path_is_still_reported_as_configured)
{
    // **The negative half of "configured" vs "detected", which nothing asserted.**
    //
    // The spec requires a refused configured path to report `gitConfigured`
    // true, `gitFound` false and a non-empty `gitProblem` — the three together
    // are what let a view say "the git you chose is not working" rather than the
    // much less useful "no git found", which would send a user looking for a
    // problem in their PATH when the problem is their own setting.
    //
    // Written straight into the settings file rather than through `setSetting`,
    // which validates by running the path and would refuse it. That refusal is
    // the right behaviour and is covered by
    // `set_setting_refuses_a_git_path_that_does_not_exist_and_names_it`; what is
    // under test here is the state that refusal cannot prevent — a path that
    // validated when it was set and has since been removed, renamed or upgraded
    // away. `SettingsStore::load()` does not re-validate `gitPath`, so this is
    // reachable in the ordinary course of things rather than only by hand.
    ScopedRadHome home("caps-git-bad");
    const auto path = scratchSettingsPath("caps-git-bad");
    {
        std::ofstream out(path, std::ios::trunc);
        out << nlohmann::json{
            {"mode", "explore"},
            {"radHome", ""},
            {"radSocket", ""},
            {"gitPath", "/definitely/not/here/git"},
            {"remoteSeed", ""},
        }.dump();
    }

    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{}, SettingsStore{path});
    const auto caps = parse(impl.getCapabilities());

    LOGOS_ASSERT_TRUE(caps["gitConfigured"].get<bool>());
    LOGOS_ASSERT_FALSE(caps["gitFound"].get<bool>());
    // Non-empty, and naming the path — a reason that does not say which path
    // failed leaves the user no action to take.
    LOGOS_ASSERT_FALSE(caps["gitProblem"].get<std::string>().empty());
    LOGOS_ASSERT_CONTAINS(caps["gitProblem"].get<std::string>(),
                          std::string("/definitely/not/here/git"));
}

LOGOS_TEST(a_persisted_seed_is_adopted_when_the_module_starts)
{
    // The cheapest proof the settings store works. This is the half of "a
    // chosen seed survives a restart" that reads the file; the half that
    // writes it is setRemoteSeed's, tested with the setRemoteSeed tests above.
    ScopedRadHome home("seed-persist");
    const auto path = scratchSettingsPath("seed-persist");

    {
        SettingsStore settings{path};
        settings.set(SettingsStore::kKeyRemoteSeed, "https://persisted.example.test");
    }

    // A fresh RadicleImpl over the same settings file — which is what a
    // restart is, at this layer. Nothing below writes the seed: adoption is
    // what is under test, so the test must not perform it.
    //
    // This test used to call setSetting() with the very value it then asserted,
    // because setDependenciesForTest replaced the seed client after the
    // constructor had adopted. It therefore passed with the adoption deleted
    // outright — which is the one thing a regression test must never do. The
    // fix was in the code, not here: adoption is now a named method both the
    // constructor and the injection run, so this asserts the real path.
    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{}, SettingsStore{path});

    const auto caps = parse(impl.getCapabilities());
    LOGOS_ASSERT_EQ(caps["remoteSeed"].get<std::string>(),
                    std::string("https://persisted.example.test"));
}

LOGOS_TEST(a_seed_is_adopted_from_the_settings_it_was_given_not_from_a_fixed_default)
{
    // Input-dependent, which is what makes the test above mean something: two
    // settings files carrying two different seeds must produce two differently
    // configured modules. An adoption step that hardcoded a URL, or one that
    // read the wrong store, passes the single-value test and fails this.
    ScopedRadHome home("seed-persist-two");

    const auto pathA = scratchSettingsPath("seed-persist-a");
    const auto pathB = scratchSettingsPath("seed-persist-b");
    {
        SettingsStore a{pathA};
        a.set(SettingsStore::kKeyRemoteSeed, "https://alpha.example.test");
        SettingsStore b{pathB};
        b.set(SettingsStore::kKeyRemoteSeed, "https://beta.example.test");
    }

    auto implA = makeRadicleImpl(SeedClient{}, LocalStore{}, SettingsStore{pathA});
    auto implB = makeRadicleImpl(SeedClient{}, LocalStore{}, SettingsStore{pathB});

    LOGOS_ASSERT_EQ(parse(implA.getCapabilities())["remoteSeed"].get<std::string>(),
                    std::string("https://alpha.example.test"));
    LOGOS_ASSERT_EQ(parse(implB.getCapabilities())["remoteSeed"].get<std::string>(),
                    std::string("https://beta.example.test"));
}

// ===========================================================================
// The node.
//
// What this layer owns is the GATING — which modes may start a node, and what
// is refused before the backend is reached. Whether a node actually starts,
// binds and stops is `rust-ffi/tests/node_lifecycle.rs`, which can stand up a
// real runtime; standing one up here would make the C++ unit tests slow, need a
// socket path short enough to bind, and prove something the layer below already
// proves.
//
// Every test below therefore drives a path that returns BEFORE
// `EmbeddedNode::start` is called. That is a deliberate boundary, not a gap:
// each one asserts a decision this file makes.
// ===========================================================================

LOGOS_TEST(starting_a_node_in_local_mode_is_refused_because_that_node_is_the_users)
{
    // The refusal that matters most, and it is not about tidiness: `local` names
    // a node the user runs themselves, very possibly right now. Starting a
    // second one against that home puts two nodes on one git storage, which is
    // the corruption hazard the whole isolation model exists to prevent.
    ScopedRadHome home("node-start-local");
    home.makeStorage();
    ScopedXdgDataHome xdg("node-start-local");

    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{},
                                SettingsStore{scratchSettingsPath("node-start-local")});
    impl.setSetting("mode", "local");

    // The profile IS readable in this environment — without asserting that,
    // every assertion below would also pass against a module that could not see
    // any profile at all and refused for an unrelated reason.
    LOGOS_ASSERT_TRUE(parse(impl.getCapabilities())["localAvailable"].get<bool>());

    const auto reply = parse(impl.startNode(""));
    LOGOS_ASSERT_TRUE(reply.contains("error"));

    // The message must name the mode and point at the one that does run a node.
    // A bare "not supported" leaves a user with a control that failed and no
    // idea what to do instead.
    const std::string error = reply["error"].get<std::string>();
    LOGOS_ASSERT_CONTAINS(error, std::string("local"));
    LOGOS_ASSERT_CONTAINS(error, std::string("embedded"));
}

LOGOS_TEST(starting_a_node_in_explore_mode_is_refused_for_a_different_reason)
{
    // Distinct from the case above, and the distinction is the point: `explore`
    // has no home at all — that is its definition — so there is nothing to start
    // a node in. `local` has a home and a node that is not ours.
    //
    // Two refusals with two reasons rather than one generic "wrong mode",
    // because the user's next action differs: one is "your node is already
    // yours to run", the other is "pick a mode that has a node".
    ScopedRadHome home("node-start-explore");
    home.makeStorage();
    ScopedXdgDataHome xdg("node-start-explore");

    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{},
                                SettingsStore{scratchSettingsPath("node-start-explore")});
    impl.setSetting("mode", "explore");

    const auto reply = parse(impl.startNode(""));
    LOGOS_ASSERT_TRUE(reply.contains("error"));

    const std::string error = reply["error"].get<std::string>();
    LOGOS_ASSERT_CONTAINS(error, std::string("explore"));
    LOGOS_ASSERT_CONTAINS(error, std::string("embedded"));

    // And it is NOT the local-mode sentence. Without this the two refusals could
    // collapse into one message and both tests above would still pass — the
    // same-answer-for-every-input trap, arriving through error text.
    LOGOS_ASSERT_TRUE(error.find("you run yourself") == std::string::npos);
}

LOGOS_TEST(starting_a_node_with_no_embedded_identity_says_so_in_the_modes_own_words)
{
    // The ordinary first state of Embedded: a home resolved, nothing in it yet.
    // This is not a misconfiguration and must not read as one — in particular it
    // must not say "run `rad auth`", which is advice for the mode whose whole
    // premise is that the user never does.
    //
    // `NodePaths::absentProfileReason` carries that sentence, and this asserts
    // the node path reuses it rather than inventing a second, worse one.
    ScopedRadHome home("node-start-no-identity");
    home.makeStorage();
    ScopedXdgDataHome xdg("node-start-no-identity");

    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{},
                                SettingsStore{scratchSettingsPath("node-start-no-id")});
    impl.setSetting("mode", "embedded");

    const auto reply = parse(impl.startNode(""));
    LOGOS_ASSERT_TRUE(reply.contains("error"));

    const std::string error = reply["error"].get<std::string>();
    LOGOS_ASSERT_CONTAINS(error, std::string("no embedded identity yet"));
    // The sentence that must never appear here.
    LOGOS_ASSERT_TRUE(error.find("rad auth") == std::string::npos);

    // And RAD_HOME's real, readable profile was not reached. A start that fell
    // through to the environment would have found a perfectly good profile
    // there — which is the aliasing failure, arriving through the node path.
    LOGOS_ASSERT_TRUE(error.find(home.dir) == std::string::npos);
}

LOGOS_TEST(stopping_and_status_answer_in_every_mode_including_ones_that_cannot_start)
{
    // **Deliberately NOT gated on the mode, unlike `startNode`**, and this is
    // what pins that asymmetry.
    //
    // A node that is running has to be stoppable whatever the settings now say.
    // A user who starts an embedded node and then switches to Local would
    // otherwise hold a running node with no control that can reach it — a mode
    // switch as a way to strand a daemon. Status is ungated for the same reason
    // plus one of its own: it is the call a view polls, and one that refused
    // outside Embedded would leave a UI unable to explain a node it can see.
    ScopedRadHome home("node-stop-any-mode");
    home.makeStorage();
    ScopedXdgDataHome xdg("node-stop-any-mode");

    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{},
                                SettingsStore{scratchSettingsPath("node-stop-any")});

    for (const char* mode : {"explore", "local", "embedded"}) {
        impl.setSetting("mode", mode);

        // Nothing is running in this test process, so the answer is
        // `stopped:false` with a reason — an ANSWER, not an error. A caller that
        // asked for the node to be stopped has got what it asked for, and making
        // that a failure means every shutdown path special-cases the normal one.
        const auto stopped = parse(impl.stopNode());
        LOGOS_ASSERT_FALSE(stopped.contains("error"));
        LOGOS_ASSERT_FALSE(stopped["stopped"].get<bool>());

        // Status always reports BOTH halves. A view reading only `running` would
        // be blind to a node that died internally, which is the failure the two
        // fields exist to separate.
        const auto status = parse(impl.getNodeStatus());
        LOGOS_ASSERT_FALSE(status.contains("error"));
        LOGOS_ASSERT_FALSE(status["running"].get<bool>());
        LOGOS_ASSERT_FALSE(status["serving"].get<bool>());
    }
}

LOGOS_TEST(a_too_long_socket_is_reported_before_a_start_is_attempted)
{
    // The 108-byte `sun_path` cap, named in full rather than discovered.
    //
    // This is the failure Phase 0 measured and the one whose native error costs
    // an afternoon: the kernel says "path must be shorter than SUN_LEN", naming
    // neither the path, nor its length, nor the limit. `pathsProblem` names all
    // three, and the node path must surface it BEFORE attempting a start —
    // otherwise the useful message is replaced by the useless one.
    ScopedRadHome home("node-long-socket");
    home.makeStorage();
    ScopedXdgDataHome xdg("node-long-socket");

    const auto path = scratchSettingsPath("node-long-socket");
    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{}, SettingsStore{path});
    impl.setSetting("mode", "embedded");

    // Written straight into the settings file rather than through `setSetting`,
    // which validates the length and would refuse it. That refusal is the right
    // behaviour and is covered in test_settings_store.cpp; what is under test
    // here is the SECOND line of defence — a socket that arrived some other way
    // (a hand-edited file, or the environment, which the store never sees).
    {
        std::ofstream out(path, std::ios::trunc);
        out << nlohmann::json{
            {"mode", "embedded"},
            {"radHome", ""},
            {"radSocket", "/tmp/" + std::string(120, 'x') + ".sock"},
            {"gitPath", ""},
            {"remoteSeed", ""},
        }.dump();
    }

    // Rebuilt so the store re-reads the file above — and then `setSetting` is
    // called, because construction alone is not enough here.
    //
    // `setDependenciesForTest` REPLACES `m_local` with the store it is handed,
    // which is the environment-resolved default. Only `setSetting` on a
    // home-affecting key runs `storeForSettings()`, which is what applies the
    // mode and the socket from the file. Without this the impl sits on
    // RAD_HOME's profile and the assertions below fail against a message about
    // a completely different home — which is exactly how the first draft of this
    // test failed, and is worth recording because every other Embedded test in
    // this file happens to call `setSetting` for its own reasons and so never
    // meets it.
    //
    // Re-setting `mode` to the value already in the file is the smallest way to
    // trigger that rebuild.
    auto reloaded = makeRadicleImpl(SeedClient{}, LocalStore{}, SettingsStore{path});
    reloaded.setSetting("mode", "embedded");
    const auto reply = parse(reloaded.startNode(""));

    LOGOS_ASSERT_TRUE(reply.contains("error"));
    const std::string error = reply["error"].get<std::string>();

    // All three facts, because a user cannot act on "too long" without knowing
    // which path, by how much, and against what limit.
    LOGOS_ASSERT_CONTAINS(error, std::string("too long"));
    LOGOS_ASSERT_CONTAINS(error, std::string(".sock"));   // the path
    LOGOS_ASSERT_CONTAINS(error, std::string("130"));     // its actual length
    // The limit as a user experiences it: 107 usable bytes, the message spelling
    // out that the 108th is the NUL. Asserted as 107 rather than 108
    // deliberately — the first draft asserted "108" and failed here, which is the
    // check doing its job: `kSunPathMax` is the capacity INCLUDING the
    // terminator, and reporting that raw number would overstate what fits by
    // one. A user shortening a path to exactly 108 bytes on our advice would hit
    // the same error again.
    LOGOS_ASSERT_CONTAINS(error, std::string("107"));

    // And it never reached the backend. The Rust side's message for a home with
    // no key is a perfectly good sentence about a different problem, and letting
    // it win here would replace the one message that names the cap with one that
    // does not — the exact substitution this ordering exists to prevent.
    LOGOS_ASSERT_TRUE(error.find("no signing key") == std::string::npos);
}

// ===========================================================================
// The node's own configuration, and its seeding policies.
//
// Same boundary as the node block above: this file owns the GATING — which
// modes may read and which may write — and `rust-ffi/tests/node_config.rs` and
// `node_seeding.rs` own what the two stores actually do. Almost every test here
// drives a path that returns before the backend is reached; the two `local`
// read/write tests are the exception on purpose, standing up a real
// `config.json` and policy store so the read half can be shown to reach it.
//
// The one thing this layer decides that the layer below cannot is the
// **read/write asymmetry in `local`**: reading the user's own node's
// configuration is useful, writing it is not this module's business. Nothing in
// the Rust side knows which mode is in force, so nothing there could enforce it.
// ===========================================================================

LOGOS_TEST(the_node_configuration_is_readable_in_local_mode_but_not_writable)
{
    // The asymmetry, in one test, because each half is only meaningful against
    // the other: a module that refused both would pass an "it refuses writes"
    // test, and one that allowed both would pass an "it allows reads" test.
    //
    // The fixture follows the spec's scenario: `local` resolves RAD_HOME, which
    // holds a real `config.json` with values chosen so nothing else could
    // produce them; the home `embedded` would resolve (under XDG_DATA_HOME) is
    // left empty. So a read that is refused, that answers a constant or a set of
    // defaults, or that goes to the embedded home, each fails below — the last
    // because the embedded home has no `config.json` to read.
    //
    // The `connect` entry is a COMPLETE node id, where the spec's scenario text
    // abbreviates it to `z6MkrLMM@…`. The abbreviation is not a parseable
    // address, and the difference is load-bearing here: a write to a file the
    // crate cannot load is refused by validation, so with the abbreviated value a
    // gate that wrongly let the write through would still leave the file
    // untouched, and the "unchanged" assertion below could not fail.
    const std::string connect =
        "z6MkrLMMsiPWUcNPHcRajuMi9mDfYckSoJyPwwnknocNYPm7@seed.example.test:8776";
    ScopedRadHome home("nodeconfig-local");
    home.makeFreshHome();
    home.writeConfig(R"({"node":{"alias":"local-node-alias","connect":[")" + connect + R"("]}})");
    ScopedXdgDataHome xdg("nodeconfig-local");

    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{},
                                SettingsStore{scratchSettingsPath("nodeconfig-local")});
    impl.setSetting("mode", "local");

    // The control: the profile IS readable here, so a refusal below cannot be
    // passing for an unrelated reason.
    LOGOS_ASSERT_TRUE(parse(impl.getCapabilities())["localAvailable"].get<bool>());

    const auto read = parse(impl.getNodeConfig());
    LOGOS_ASSERT_FALSE(read.contains("error"));
    LOGOS_ASSERT_TRUE(read["alias"] == nlohmann::json("local-node-alias"));
    LOGOS_ASSERT_TRUE(read["connect"] == nlohmann::json::array({connect}));

    // The WRITE is refused, by the mode, naming it and the alternative — and by
    // the MODE rather than by the backend, which would name this home's path.
    const std::string before = home.readConfig();
    LOGOS_ASSERT_TRUE(!before.empty());
    const auto written = parse(impl.setNodeConfig(R"({"alias":"renamed"})"));
    LOGOS_ASSERT_TRUE(written.contains("error"));
    const std::string error = written["error"].get<std::string>();
    LOGOS_ASSERT_CONTAINS(error, std::string("local"));
    LOGOS_ASSERT_CONTAINS(error, std::string("embedded"));
    LOGOS_ASSERT_CONTAINS(error, std::string("you run yourself"));

    // "Refused" has to mean "nothing was written": a gate that wrote and then
    // reported an error would pass every assertion above.
    LOGOS_ASSERT_TRUE(home.readConfig() == before);
    const auto reread = parse(impl.getNodeConfig());
    LOGOS_ASSERT_FALSE(reread.contains("error"));
    LOGOS_ASSERT_TRUE(reread["alias"] == nlohmann::json("local-node-alias"));
}

LOGOS_TEST(seeding_is_listable_in_local_mode_but_not_changeable)
{
    // The same asymmetry for the other store, asserted separately because the
    // two go through different backends and a gate applied to one is not a gate
    // applied to the other.
    //
    // The fixture follows the spec's scenario. The policy is laid down BEFORE the
    // mode is `local`, through `NodeConfig` against the home path directly —
    // inside `local` the gate refuses the very writes that would create it. The
    // home `embedded` would resolve (under XDG_DATA_HOME) holds no policy store,
    // so a read sent to the wrong home errors instead of answering.
    constexpr const char* kSeeded = "rad:z3gqcJUoA1n9HaHKufZs5FCSGazv5";
    constexpr const char* kOther = "rad:z2rHiZ6dDxcRSeYB1nT3FMc4qFcDR";

    ScopedRadHome home("seeding-local");
    home.makeFreshHome();
    ScopedXdgDataHome xdg("seeding-local");

    const auto laid = parse(radicle::NodeConfig(home.dir).seed(kSeeded, "followed"));
    LOGOS_ASSERT_FALSE(laid.contains("error"));

    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{},
                                SettingsStore{scratchSettingsPath("seeding-local")});
    impl.setSetting("mode", "local");

    LOGOS_ASSERT_TRUE(parse(impl.getCapabilities())["localAvailable"].get<bool>());

    // Exactly the one entry the fixture seeded, with the scope the fixture chose
    // — `followed`, not the `all` a defaulting implementation would produce.
    const auto expected = nlohmann::json::array({{{"rid", kSeeded}, {"scope", "followed"}}});
    const auto listed = parse(impl.listSeeded());
    LOGOS_ASSERT_FALSE(listed.contains("error"));
    LOGOS_ASSERT_TRUE(listed["items"] == expected);

    // Both writes are refused by the MODE — the phrase below belongs to the mode
    // refusal and to no backend error — and neither names this home's path.
    for (const auto& reply : {parse(impl.seedRepo(kOther, "all")),
                              parse(impl.unseedRepo(kSeeded))}) {
        LOGOS_ASSERT_TRUE(reply.contains("error"));
        const std::string error = reply["error"].get<std::string>();
        LOGOS_ASSERT_CONTAINS(error, std::string("local"));
        LOGOS_ASSERT_CONTAINS(error, std::string("embedded"));
        LOGOS_ASSERT_CONTAINS(error, std::string("you run yourself"));
        LOGOS_ASSERT_TRUE(error.find(home.dir) == std::string::npos);
    }

    // "Refused" means nothing changed: still the one entry, so neither the
    // refused seed added `kOther` nor the refused unseed removed `kSeeded`.
    const auto after = parse(impl.listSeeded());
    LOGOS_ASSERT_FALSE(after.contains("error"));
    LOGOS_ASSERT_TRUE(after["items"] == expected);
}

LOGOS_TEST(explore_mode_refuses_every_node_configuration_and_seeding_call)
{
    // `explore` resolves no home at all, so there is no file to read and no
    // policy store to open — both halves are refused, unlike `local`.
    //
    // The refusal must NOT be the local-mode sentence: that would tell a user
    // their own node is in the way when they have not selected a node at all.
    // Without this negative assertion the two refusals could collapse into one
    // message and every positive assertion here would still pass.
    ScopedRadHome home("nodeconfig-explore");
    home.makeStorage();
    ScopedXdgDataHome xdg("nodeconfig-explore");

    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{},
                                SettingsStore{scratchSettingsPath("nodeconfig-explore")});
    impl.setSetting("mode", "explore");

    for (const auto& reply : {parse(impl.getNodeConfig()),
                              parse(impl.setNodeConfig(R"({"alias":"x"})")),
                              parse(impl.listSeeded()),
                              parse(impl.seedRepo("rad:z2G42jiTsL6fXYCn9y4bbJBG7QqKn", "all")),
                              parse(impl.unseedRepo("rad:z2G42jiTsL6fXYCn9y4bbJBG7QqKn"))}) {
        LOGOS_ASSERT_TRUE(reply.contains("error"));
        const std::string error = reply["error"].get<std::string>();
        LOGOS_ASSERT_CONTAINS(error, std::string("explore"));
        LOGOS_ASSERT_TRUE(error.find("you run yourself") == std::string::npos);
    }
}

LOGOS_TEST(embedded_mode_reaches_the_backend_rather_than_being_refused_by_the_gate)
{
    // The positive half of the gate, and the only thing that separates a working
    // gate from one that refuses everything: in `embedded` all five calls get
    // past the mode check and fail — if they fail — for the backend's own
    // reasons, in the backend's own words.
    //
    // The scratch embedded home has no identity, so `config.json` is absent and
    // the policy store cannot be opened. Both of those are the layer below
    // speaking, which is exactly what this asserts.
    ScopedRadHome home("nodeconfig-embedded");
    home.makeStorage();
    ScopedXdgDataHome xdg("nodeconfig-embedded");

    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{},
                                SettingsStore{scratchSettingsPath("nodeconfig-embedded")});
    impl.setSetting("mode", "embedded");

    for (const auto& reply : {parse(impl.getNodeConfig()),
                              parse(impl.setNodeConfig(R"({"alias":"x"})")),
                              parse(impl.listSeeded()),
                              parse(impl.seedRepo("rad:z2G42jiTsL6fXYCn9y4bbJBG7QqKn", "all")),
                              parse(impl.unseedRepo("rad:z2G42jiTsL6fXYCn9y4bbJBG7QqKn"))}) {
        // Whatever the outcome, it must not be a mode refusal. Both mode
        // messages name a mode and offer another; neither sentence below belongs
        // to any backend error.
        if (reply.contains("error")) {
            const std::string error = reply["error"].get<std::string>();
            LOGOS_ASSERT_TRUE(error.find("you run yourself") == std::string::npos);
            LOGOS_ASSERT_TRUE(error.find("browses a seed") == std::string::npos);
        }
    }
}

LOGOS_TEST(embedded_mode_reads_and_writes_its_own_home_and_leaves_the_local_one_alone)
{
    // The scenario the "reaches the backend" test above cannot reach: an embedded
    // home that HAS an identity, so a write succeeds and lands somewhere that can
    // be inspected.
    //
    // The two homes are made to differ in everything a read or write could
    // return — alias, seeded RID — so each assertion says which home answered. The
    // local home (RAD_HOME) holds a config and a policy; the embedded one is
    // created fresh and holds neither of those values.
    constexpr const char* kLocalPolicy = "rad:z3gqcJUoA1n9HaHKufZs5FCSGazv5";
    constexpr const char* kEmbeddedPolicy = "rad:z2rHiZ6dDxcRSeYB1nT3FMc4qFcDR";

    ScopedRadHome home("nodeconfig-embedded-own");
    home.makeFreshHome();
    home.writeConfig(R"({"node":{"alias":"local-node-alias"}})");
    LOGOS_ASSERT_FALSE(
        parse(radicle::NodeConfig(home.dir).seed(kLocalPolicy, "followed")).contains("error"));
    const std::string localConfigBefore = home.readConfig();
    const auto localPoliciesBefore = parse(radicle::NodeConfig(home.dir).listSeeded());
    LOGOS_ASSERT_FALSE(localPoliciesBefore.contains("error"));

    ScopedXdgDataHome xdg("nodeconfig-embedded-own");
    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{},
                                SettingsStore{scratchSettingsPath("nodeconfig-embedded-own")});
    impl.setSetting("mode", "embedded");
    LOGOS_ASSERT_TRUE(parse(impl.createEmbeddedIdentity("tester", ""))["created"].get<bool>());

    const auto written = parse(impl.setNodeConfig(R"({"alias":"embedded-renamed"})"));
    // Compared as a string rather than as `contains("error")`, so that a failure
    // prints the error it carries instead of a bare "assertion failed", which
    // cannot tell the sandbox's too-long socket path from a real defect.
    LOGOS_ASSERT_EQ(written.value("error", std::string{}), std::string{});
    LOGOS_ASSERT_TRUE(written["alias"] == nlohmann::json("embedded-renamed"));

    // The file under the EMBEDDED home carries the new alias.
    std::ifstream embeddedFile(embeddedHomeFor(xdg.dir, "") + "/config.json");
    const std::string embeddedConfig((std::istreambuf_iterator<char>(embeddedFile)),
                                     std::istreambuf_iterator<char>());
    LOGOS_ASSERT_CONTAINS(embeddedConfig, std::string("embedded-renamed"));

    // And a read comes from that home too — not the local one's `local-node-alias`.
    LOGOS_ASSERT_TRUE(parse(impl.getNodeConfig())["alias"] == nlohmann::json("embedded-renamed"));

    // Seeding the same way: the embedded node lists exactly what it seeded and
    // nothing from the local home's store.
    LOGOS_ASSERT_FALSE(parse(impl.seedRepo(kEmbeddedPolicy, "all")).contains("error"));
    LOGOS_ASSERT_TRUE(parse(impl.listSeeded())["items"]
                      == nlohmann::json::array({{{"rid", kEmbeddedPolicy}, {"scope", "all"}}}));

    // Nothing under the local home changed: the config byte for byte, and its
    // policy store still the one entry it started with.
    LOGOS_ASSERT_TRUE(home.readConfig() == localConfigBefore);
    LOGOS_ASSERT_TRUE(parse(radicle::NodeConfig(home.dir).listSeeded()) == localPoliciesBefore);
}

LOGOS_TEST(a_node_configuration_key_is_not_a_module_setting)
{
    // The two surfaces stay apart, asserted from both directions.
    //
    // `getSettings` must not grow a node key, and `setSetting` must refuse one —
    // otherwise a panel would have two places to write `listen` and no way to
    // know which one the node reads.
    ScopedXdgDataHome xdg("settings-not-node-config");

    auto impl = makeRadicleImpl(SeedClient{}, LocalStore{},
                                SettingsStore{scratchSettingsPath("settings-not-node-config")});

    const auto settings = parse(impl.getSettings());
    LOGOS_ASSERT_TRUE(settings.contains("mode"));
    LOGOS_ASSERT_TRUE(settings.contains("radHome"));
    LOGOS_ASSERT_TRUE(settings.contains("radSocket"));
    LOGOS_ASSERT_TRUE(settings.contains("gitPath"));
    LOGOS_ASSERT_TRUE(settings.contains("remoteSeed"));
    // Exactly five, so a node key added later fails here rather than quietly
    // giving the panel a second place to look.
    LOGOS_ASSERT_TRUE(settings.size() == 5);

    for (const char* key : {"listen", "alias", "connect", "peers", "externalAddresses"}) {
        const auto reply = parse(impl.setSetting(key, "anything"));
        LOGOS_ASSERT_TRUE(reply.contains("error"));
        LOGOS_ASSERT_CONTAINS(reply["error"].get<std::string>(), std::string(key));
    }
}

// Maintainers chat through the module's own API. Explore (the default) has no
// identity document to read or sign, and the unit-test build links a
// chat_module that is never reachable; either way the panel gets a state to
// render, never an error object.
LOGOS_TEST(chat_state_in_explore_is_unavailable_not_an_error)
{
    auto impl = makeRadicleImpl();
    const auto j = nlohmann::json::parse(impl.chatState("rad:z3gqcJUoA1n9HaHKufZs5FCSGazv5"));
    LOGOS_ASSERT_FALSE(j.contains("error"));
    LOGOS_ASSERT_EQ(j.value("state", ""), std::string("unavailable"));
    LOGOS_ASSERT_FALSE(j.value("reason", "").empty());
    const auto pub = nlohmann::json::parse(
        impl.chatPublishAddress("rad:z3gqcJUoA1n9HaHKufZs5FCSGazv5"));
    LOGOS_ASSERT_TRUE(pub.contains("error"));
    const auto sent = nlohmann::json::parse(
        impl.chatSend("rad:z3gqcJUoA1n9HaHKufZs5FCSGazv5", "hi"));
    LOGOS_ASSERT_TRUE(sent.contains("error"));
}
