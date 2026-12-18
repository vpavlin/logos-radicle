#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include "local_reader.h"
#include "local_store.h"
#include "local_writer.h"
#include "logos_module_context.h"
#include "maintainers_chat.h"
#include "node_config.h"
#include "seed_client.h"
#include "settings_store.h"

/**
 * @brief Radicle core module — all Radicle business logic lives here.
 *
 * This module owns every network call, every JSON parse, SHA resolution and
 * caching. UI modules are thin views: they call these methods and render the
 * JSON that comes back. Nothing Radicle-specific belongs in a UI plugin.
 * (Basecamp sandboxes QML anyway — no HTTP and no file access from the view.)
 *
 * ---------------------------------------------------------------------------
 * TWO SOURCES, NAMED APART ON PURPOSE
 * ---------------------------------------------------------------------------
 * Radicle data can come from two fundamentally different places. They have
 * different reachability, different privacy and different write semantics, so
 * this API never hides which one you are talking to:
 *
 *   remote*  — PROXY to a public seed node over HTTPS (radicle-httpd
 *              `/api/v1`). Needs no local `rad` install and no local node.
 *              Sees only PUBLIC repos the seed replicates. Strictly
 *              READ-ONLY: the seed API rejects writes (HTTP 405).
 *              Requires network. This is the "browse anything" path.
 *
 *   local*   — the LOCAL node's own storage (~/.radicle), read in-process.
 *              Works offline. Sees your PRIVATE repos. Can sign and write.
 *              Returns an error if no local node/profile is present.
 *
 * Anything with neither prefix is source-neutral: capability probes and
 * configuration that describe the module itself.
 *
 * A caller picks the source explicitly. `remoteListRepos` and `localListRepos`
 * are different questions with different answers — merging them behind one
 * "listRepos" would hide exactly the distinction users care about.
 *
 * ---------------------------------------------------------------------------
 * CONVENTIONS
 * ---------------------------------------------------------------------------
 * - Every method returns a JSON string. Success shapes are documented per
 *   method; failure is always `{"error":"<message>"}`. Callers check for the
 *   `error` key. Returning JSON (not typed structs) keeps the QtRO/QML
 *   boundary simple and keeps the radicle crate's churn behind this wall.
 * - The JSON SHAPES ARE THE CONTRACT AND ARE SOURCE-INDEPENDENT: a repo from
 *   `remoteGetRepo` and one from `localGetRepo` deserialize identically, so a
 *   view can render either without branching. Only reachability differs.
 * - `sha` arguments accept a branch name, a short SHA or a full 40-char SHA;
 *   the module resolves them. (The seed API itself demands a full 40-char SHA
 *   and 400s on anything shorter — that normalization is our job, not the
 *   caller's.)
 * - Paginated calls take `page` (0-based) and `perPage`, and return
 *   `{"items":[...],"page":N,"hasMore":bool}`.
 *
 * Module code is Qt-free: std::string in, std::string out.
 */
class RadicleImpl : public LogosModuleContext
{
public:
    /**
     * Default-constructs the production dependencies: a `SeedClient` pointed
     * at the built-in default seed, and a `LocalStore`/`LocalReader`/
     * `LocalWriter` trio resolved from RAD_HOME/HOME. The module
     * registration machinery default-constructs a `RadicleImpl` with no
     * arguments, and `generated_code/radicle_module_impl.cpp`'s `lidlImpl()`
     * does too (`static RadicleImpl impl;`), so this constructor must stay
     * both public and genuinely callable with zero arguments.
     *
     * Deliberately NOT parameterized for dependency injection — see
     * `setDependenciesForTest()` in the `private:` section below for why:
     * this module has `"interface": "universal"` and no `.rep` file, so its
     * dispatch table is derived by scanning this header's `public:` section,
     * and a public constructor that TAKES PARAMETERS (even all-defaulted
     * ones, so it is still callable with zero arguments) reads to that scan
     * as a zero-arg RPC method named `RadicleImpl`, which the generator does
     * not compile correctly. A genuinely parameterless `RadicleImpl()`, like
     * this one, is NOT scanned as a candidate method — verified empirically
     * by building `nix build '.#lgx'` with exactly this shape. Keeping this
     * constructor to exactly the zero-parameter production shape, with no
     * second, parameterized overload, is what keeps it out of that trap
     * while still satisfying `lidlImpl()`'s own default construction.
     */
    RadicleImpl();

    // ======================================================================
    // Capability & configuration  (source-neutral)
    // ======================================================================

    /**
     * What this module can currently do. Call this first; a UI uses it to
     * decide which sources to offer and whether to show write affordances.
     *
     * -> {"localAvailable":bool,   // a local profile/storage was found
     *     "localNodeRunning":bool, // the node daemon answers its control socket
     *     "canWriteLocal":bool,    // local writes possible (implies a signer)
     *     "writeUnavailableReason":"...", // why not, "" when canWriteLocal
     *     "remoteSeed":"<url>",    // seed currently proxied to
     *     "remoteReachable":bool,  // last remote call succeeded
     *     "remoteApiVersion":"6.2.0",
     *     "nodeId":"did:key:z6Mk...", // local NID, empty when unavailable
     *
     *     // --- which node, and whether this build can run it --------------
     *     "mode":"explore"|"local"|"embedded",
     *     "modeStartable":bool,    // can the CURRENT mode start at all?
     *     "startableModes":["explore","local","embedded"], // which modes can
     *     "modeUnavailableReason":"...", // "" when modeStartable
     *     "radHome":"<path>",      // the home actually resolved
     *     "radSocket":"<path>",    // the control socket actually resolved
     *     "pathsProblem":"...",    // e.g. the socket is over the 108-byte cap
     *
     *     // --- the git preflight -------------------------------------------
     *     "gitFound":bool,
     *     "gitPath":"/usr/bin/git",       // resolved absolute path
     *     "gitVersion":"git version 2.55.0",
     *     "gitConfigured":bool,           // an explicit path, vs auto-detected
     *     "gitProblem":"..."}             // "" when gitFound
     *
     * `canWriteLocal` is a real probe for a usable signing key, not a build
     * flag. It is false — with a reason naming the fix — when the node's key
     * is encrypted and neither RAD_PASSPHRASE nor ssh-agent can supply it.
     * A view MUST gate every write affordance on it rather than on
     * `localAvailable`: offering a compose box that cannot be submitted loses
     * whatever the user typed into it.
     *
     * **A picker MUST consume `startableModes` rather than deriving a set from
     * `modeStartable`.** The two answer different questions: the boolean is
     * about the mode in force, the array is about the build. In `local` — the
     * default state, and where every first-time user is — the boolean is true,
     * from which nothing follows about `embedded`. A UI that derived the set
     * from it therefore offered Embedded with no caveat, and the user
     * discovered it could not run only after selecting it and having that
     * persisted. Neither field is redundant; a view generally needs both.
     *
     * **A mode never aliases another mode's home.** `mode:"embedded"` reports
     * Basecamp's OWN home (`embeddedHomeFor()`), and `mode:"explore"` reports
     * none at all — neither falls through to whatever `local` would have
     * resolved from the environment. Reporting the existing profile's home
     * under a segment reading "Embedded" would be the identity confusion this
     * whole design exists to prevent, and it is a bug this module has shipped;
     * see `storeForSettings` in radicle_impl.cpp.
     *
     * In Embedded, `localAvailable:false` with a non-empty `radHome` is the
     * ordinary state before an identity has been created — not a
     * misconfiguration. `writeUnavailableReason` says so in words that fit the
     * mode, and `createEmbeddedIdentity` is the fix rather than `rad auth`.
     *
     * **A view MUST always show `mode` and `nodeId`.** The failure this design
     * is most exposed to is a user believing they are operating as their
     * existing DID when they are operating as a different one — at which point
     * their repositories are "missing" for a reason nothing on screen explains.
     * `nodeId` is read from the public half of the keystore, so it is present
     * even when the key is locked and `canWriteLocal` is false.
     *
     * `gitFound` is not cosmetic. Radicle spawns `git` to read and write
     * repository storage — six separate bare-name spawn sites across the crate
     * and the node — so no git means no writes, and it is the most likely
     * "works on my machine" failure in a sandboxed bundle.
     */
    std::string getCapabilities();

    /**
     * Every persisted module setting, with defaults filled in.
     *
     * -> {"mode":"explore"|"local"|"embedded",
     *     "radHome":"...",     // "" means resolve from RAD_HOME/HOME
     *     "radSocket":"...",   // "" means $XDG_RUNTIME_DIR, else under the home
     *     "gitPath":"...",     // "" means find git on PATH
     *     "remoteSeed":"..."}  // "" means the built-in default seed
     *
     * Source-neutral: these describe the module, not either data source.
     *
     * **`mode` is always one of the three named above**, whatever is actually
     * on disk. `setSetting` validates, so this module never writes anything
     * else — but the file is under the user's own data directory, and a hand
     * edit, a torn write or a newer build can leave a value this build does not
     * know. Such a value reads back as `explore`, the one mode that touches no
     * local profile, rather than being passed through: a caller must never have
     * to defend against a mode it has no UI for, and interpreting an
     * uninterpretable file as "read the user's node" is the identity confusion
     * this design exists to prevent. See `SettingsStore::normalised()`.
     */
    std::string getSettings();

    /**
     * Persist one setting, validating it first.
     *
     * -> the full settings object (as `getSettings`), or `{"error":"..."}`.
     * Returning everything means a caller re-renders from one reply rather
     * than holding a stale view of the keys it did not just change.
     *
     * **Validation happens on write, not on use.** A git path is checked by
     * running its `--version`; a socket path is checked against the 108-byte
     * `sun_path` cap; a mode must be one of the three known ones; a seed URL
     * must start with `http://` or `https://` and carry no `user:password@`,
     * and is otherwise stored as given (`setRemoteSeed` says how its own write
     * of the same key differs). Refusing
     * here — while the user is still looking at the field they typed into —
     * is the whole point: discovering a bad git path at the moment someone
     * pushes their first patch is the deferred-failure shape this module
     * keeps being bitten by.
     *
     * **`gitPath` takes effect on restart, not immediately.** Radicle resolves
     * `git` by bare name from six spawn sites, two of which clear the
     * environment down to `PATH`, so the only channel that reaches all of them
     * is this process's own `PATH` — a process-global write that is only safe
     * before any thread starts. The setting is therefore stored and validated
     * now and applied at the next module init. A UI must say so rather than
     * implying the change is live.
     */
    std::string setSetting(const std::string& key, const std::string& value);

    /**
     * Point the remote proxy at a different seed (e.g.
     * "https://seed.radicle.xyz"), and store it as the `remoteSeed` setting so
     * the next start adopts it. Affects only `remote*` calls.
     * -> {"seed":"<url>","apiVersion":"6.2.0","nid":"z6Mk..."}
     *
     * `seed` is the URL with its trailing slashes removed, which is also what
     * is stored, put in force and carried by the one `remoteSeedChanged`.
     * `nid` is "" when the seed's index carries none, or one that is not a
     * string.
     *
     * The seed must pass, in order: non-empty; the shape `setSetting` checks
     * (`http://` or `https://`, and no `user:password@` in the authority), of
     * the URL as given and as it will be stored, before any request is made; a
     * probe of `/api/v1` answered with 2xx and a JSON object carrying a string
     * `apiVersion` and no `error` member; and the settings write. Any failure
     * is `{"error":"..."}` with a non-empty message and no other member, never
     * the seed's own body, and changes nothing — not the seed in force or what
     * was learned about it, not the stored seed, and no `remoteSeedChanged` is
     * emitted. A seed that answers but cannot be stored (a module with no
     * settings path, or a settings file that cannot be written) is refused
     * rather than adopted for the session only.
     *
     * `setSetting("remoteSeed", …)` is the other way into the same stored key,
     * and the difference is deliberate: it checks shape only and never touches
     * the network, where this proves the seed answers before storing it. They
     * also differ in what they store: this stores, adopts and announces the
     * URL with its trailing slashes removed, while `setSetting` stores and
     * announces the value as given and adopts it with the slashes removed, so
     * after a `setSetting` write ending in `/`, `getSettings().remoteSeed` and
     * `getCapabilities().remoteSeed` differ by that slash.
     */
    std::string setRemoteSeed(const std::string& seedUrl);

    /**
     * Seeds worth offering in a picker: the built-in public ones, plus
     * `preferredSeeds` from the local ~/.radicle/config.json when present.
     * -> {"items":[{"url":"...","alias":"...","source":"builtin"|"config"}]}
     */
    std::string listKnownSeeds();

    // ======================================================================
    // EMBEDDED IDENTITY — the `rad auth` half of the embedded node.
    //
    // Source-neutral in the sense the section above means it: these describe
    // and change the MODULE's own Radicle home, not either data source.
    //
    // Both are about a fixed path this module owns and derives itself. Neither
    // takes a home as an argument, and that is a safety property rather than a
    // convenience: a home parameter is a way for a caller to point identity
    // creation at the user's real `~/.radicle`, and there is no caller that
    // should ever want to. The embedded home is `embeddedHomeFor()`'s answer or
    // nothing.
    // ======================================================================

    /**
     * What Basecamp's own Radicle home holds, without creating anything.
     *
     * Answers the question a wizard must ask before it offers to do anything:
     * is there already an identity here, and if so which one. Asked separately
     * from creating one so the refusal is never the first thing a user hears —
     * `createEmbeddedIdentity` refuses an occupied home regardless, and this is
     * what lets the UI not need that refusal.
     *
     * -> {"home":"<path>",     // where the embedded home is, "" if unresolvable
     *     "exists":bool,       // a COMPLETE identity is already there
     *     "nodeId":"did:key:z6Mk...", // that identity, "" when exists is false
     *     "encrypted":bool,    // that identity's key is sealed, OBSERVED
     *     "problem":"..."}     // "" when every question above was answered
     *
     * `exists:false` is the ordinary state before the wizard runs, not an
     * error. **It is also false for a half-created home** — key material with no
     * finished profile, which a crashed `Profile::init` leaves behind — because
     * such a home is recoverable rather than occupied; `createEmbeddedIdentity`
     * reports that case distinctly and says what to remove.
     *
     * **`encrypted` is why a later session can offer to start this node.** The
     * node is handed an already-decrypted signing key when it is built, so a
     * passphrase must be supplied at start or not at all — and a surface
     * offering to start an existing node has to know which. Without this field
     * it must either prompt always, which is wrong for an unencrypted key, or
     * attempt a start and read the failure, which is a destructive probe rather
     * than a question. `createEmbeddedIdentity`'s `encrypted` cannot serve: it
     * is echoed from an argument and rides a reply no later session holds.
     *
     * It is **observed from the key on disk**, needs no passphrase, no
     * `RAD_PASSPHRASE` and no ssh-agent, and unseals nothing. It is false
     * whenever `exists` is false, because there is then no key to describe.
     *
     * **An unreadable key reports `encrypted:false` with a non-empty
     * `problem`**, and that pair is the whole point: `false` alone would be
     * indistinguishable from a plaintext key, and a caller would start the node
     * with an empty passphrase against a key it cannot read. `problem` is
     * therefore not only about an unresolvable home any more — it carries any
     * question this reply could not answer.
     */
    std::string getEmbeddedIdentity();

    /**
     * Create the embedded node's Radicle identity, the way `rad auth` does.
     *
     * This is the wizard's write, and the only method in this module that
     * brings an identity into existence. It creates into
     * `embeddedHomeFor()`'s path — Basecamp's own, per profile — and nowhere
     * else.
     *
     * -> {"created":true,"nodeId":"did:key:z6Mk...","home":"...","alias":"...",
     *     "encrypted":bool}
     * -> {"error":"..."}
     *
     * **The identity is deliberately a NEW one.** It is not, and cannot be,
     * the user's existing DID: their repositories are not in this storage,
     * their allow-listed DID is not this one, and a private repo reaches this
     * node only if a delegate runs `rad id update --allow <this DID>` and every
     * peer seeds it. That is the accepted model — a new machine joining their
     * network — and a UI **must state it rather than let the user discover it
     * as missing repositories**. `nodeId` comes back so the confirmation step
     * can show the DID the user needs to authorize elsewhere.
     *
     * **An empty `passphrase` means an unencrypted key on disk**, matching
     * `ssh-keygen` and the `radicle` crate's own `env::passphrase()`. That is a
     * real trade to state, not hide: an unencrypted key signs with no prompt, at
     * the cost of a secret sitting in plaintext. The reply reports `encrypted`,
     * **computed from the passphrase argument rather than observed from the key
     * written** — so it says what was asked for, not what landed on disk. A
     * caller that must know the key is really sealed reads
     * **`getEmbeddedIdentity().encrypted`**, which opens the key and reports
     * which kind of envelope it has. The `embedded-identity` spec names the
     * regression this field would not catch.
     *
     * That reply is the right one to ask because it always describes the
     * embedded home, whatever mode is in force, and answers this one question.
     * `getCapabilities().canWriteLocal` is NOT the substitute it was once
     * documented as: it probes the home of the **mode in force**, so it is
     * silent about the embedded home from any other mode, and it conflates an
     * encrypted key with a missing one, an unreadable one and an agent that is
     * simply not running — a caller cannot recover "encrypted" from it without
     * matching on prose.
     *
     * Reads never need the passphrase — only `keys/radicle.pub` is read — but
     * writes do, which is why `getCapabilities().canWriteLocal` is false for an
     * encrypted key with no agent holding it.
     * `getEmbeddedIdentity().encrypted` is the one read that opens the secret
     * half, and it parses the envelope rather than unlocking it.
     *
     * **An existing identity is refused, never overwritten**, and there is no
     * force. The signing key IS the identity; replacing it is unrecoverable and
     * makes every repository delegating to it unreachable. A half-created home
     * is reported as such — recoverable, with the path to remove — rather than
     * as an identity at risk, because saying a signing key is at stake when the
     * key is a stub from a failed run is both false and unactionable.
     *
     * Succeeds regardless of the mode in force, and repoints this instance's
     * local store when Embedded IS in force, so the new identity is readable
     * without a restart. It does not switch the mode: choosing a mode is the
     * user's, through `setSetting`, and doing it as a side effect of creating an
     * identity would move the whole UI underneath someone who only meant to set
     * an embedded node up for later.
     */
    std::string createEmbeddedIdentity(const std::string& alias,
                                       const std::string& passphrase);

    // ======================================================================
    // THE NODE — the daemon half of Embedded mode.
    //
    // These three are unlike every other method in this class: they leave
    // something RUNNING behind. Everything else answers a question or writes a
    // file and is finished; a started node is threads, a bound socket and open
    // databases that outlive the call, the reply, and usually the screen the
    // user was looking at.
    //
    // It runs IN THIS PROCESS — `radicle-node` linked as a library, not a
    // spawned binary. That decision was spiked rather than assumed; see
    // `docs/M3-phase0-findings.md` §3.
    //
    // **None of them takes a home or a socket**, for the same reason the
    // identity pair above takes no home: those paths are the module's to
    // resolve, and a caller-supplied one crossing the QtRO boundary would be a
    // way for a sandboxed view to point a node at the user's own `~/.radicle`.
    // `LocalStore` resolves them, exactly once, so the node, the read path's
    // `localNodeRunning` probe and a write's announce step cannot end up on
    // three different sockets — which they have, before.
    // ======================================================================

    /**
     * Start the embedded node.
     *
     * -> {"started":true,"home":"…","socket":"…","nodeId":"did:key:z6Mk…",
     *     "listening":[]}
     * -> {"error":"…"}
     *
     * **Only in Embedded mode.** Refused in `local` — that node is the user's,
     * and starting a second one against their home would put two nodes on one
     * git storage — and in `explore`, which has no home at all. The refusal
     * names the mode rather than failing obscurely.
     *
     * **An encrypted identity needs its passphrase here.** The node is handed a
     * decrypted signing key when it is constructed, so there is no later moment
     * at which one could be supplied. Phase 0 left this open as inference from
     * `radicle-node`'s `main.rs`; it is now measured. An empty `passphrase` is
     * correct — and the only correct value — for an identity created without
     * one, which is what `createEmbeddedIdentity("", …)` produces.
     *
     * **The node binds what `getNodeConfig`'s `listen` names, and by default
     * that is nothing.** An unconfigured node can fetch from peers and announce
     * to them, but peers **cannot fetch from it**. That is the right default for
     * a desktop behind NAT — no port, no firewall rule, and no way to collide
     * with a node the user already runs on 8776 — and it is a real limitation a
     * view must state rather than imply away.
     *
     * `listening` reports the addresses the node **actually bound**, not what
     * the configuration asked for. A view states what is true from that field; a
     * reply that echoed its input would read identically whether the
     * configuration was honoured or discarded, which is what this used to do.
     *
     * **Returns only once the control socket answers.** A spawned thread is not
     * a started node; reporting one would hand a view a success it then has to
     * discover was false.
     */
    std::string startNode(const std::string& passphrase);

    /**
     * Stop the embedded node.
     *
     * -> {"stopped":bool[,"reason":"…"]} or {"error":"…"}
     *
     * Stopping a node that is not running is an **answer**, not an error: the
     * caller has got what it asked for. An `{"error":…}` here means one WAS
     * running and did not stop cleanly, which is worth surfacing — it may still
     * hold its socket and storage, and the next start will say so.
     */
    std::string stopNode();

    /**
     * What the embedded node is doing.
     *
     * -> {"running":bool,"home":"…","socket":"…","serving":bool,"reason":"…"}
     *
     * **A view must read `serving`, not only `running`.** They answer different
     * questions: `running` is the module's own bookkeeping — a node was started
     * and its thread has not finished — while `serving` is a live probe of the
     * control socket. They agree in every ordinary state, and the two moments
     * they disagree are precisely the ones a user cannot otherwise account for:
     * during startup, and after the node has failed internally.
     *
     * That second case is not hypothetical. The Rust side's panic guard reaches
     * the FFI boundary, not the threads a running node spawns, and
     * `Runtime::run` panics rather than returning an error when its worker pool
     * or reactor fails. So a dead node leaves `running` true indefinitely, with
     * the whole `local*` read path still answering normally because reads never
     * touch the daemon. `serving` is the only field that notices.
     */
    std::string getNodeStatus();

    // ======================================================================
    // THE NODE'S OWN CONFIGURATION, and its seeding policies.
    //
    // Two stores, deliberately not one surface. `config.json` is read by the
    // node when it is CONSTRUCTED, so a change to it reaches a running node at
    // its next start and never before. `policies.db` is read as the node works,
    // so a seeding change takes effect at once. A view has to tell the user
    // which of those it just did, and one combined call whose halves answer
    // "when does this apply" differently would make that impossible to say.
    //
    // **This is not `getSettings`.** Those five keys describe the MODULE — which
    // node it points at, where git is — and live in the module's own
    // `settings.json`. These describe the NODE, and live in a file the node owns
    // and reads for itself. `setSetting` continues to refuse every key here.
    //
    // **None of them takes a home**, for the reason the node trio above does
    // not: the paths are the module's to resolve, and these WRITE, so a
    // caller-supplied home crossing the QtRO boundary would let a sandboxed view
    // rewrite the configuration and seeding policies of a node this module does
    // not own.
    //
    // **`local` is readable and not writable, and that asymmetry is the point.**
    // In that mode the home is the user's own: this module did not create the
    // node and does not run it. Showing a user what their node is set to is
    // useful; changing it behind their back is not. `explore` resolves no home,
    // so all five refuse there, naming the mode.
    // ======================================================================

    /**
     * The node's own configuration, as a panel renders it.
     *
     * -> {"alias":"…","listen":[…],"externalAddresses":[…],"connect":[…],
     *     "peers":"static"|"dynamic","inboundReachable":bool,
     *     "restartRequired":bool}
     * -> {"error":"…"}
     *
     * **Exactly the fields the `radicle` crate has**, spelled as `config.json`
     * spells them, so a value read here and one read from that file cannot
     * disagree about a name. Fields the crate has and no panel asks for —
     * `proxy`, `limits`, `workers`, `database` and the rest — are deliberately
     * absent: a setting nobody renders is a validation surface nobody exercises.
     *
     * **`inboundReachable` and `restartRequired` are derived, not stored**, and
     * `setNodeConfig` refuses both by name. `inboundReachable` is false exactly
     * when `listen` is empty. `restartRequired` is true exactly when a node is
     * running and `config.json` no longer says what that node was started with —
     * a comparison, not a flag, so a change that is undone clears it.
     *
     * **A home with no `config.json` is an error, not a set of defaults.**
     * Defaults presented as a configuration are indistinguishable on screen from
     * a real one, and a view would offer to edit a node that does not exist.
     */
    std::string getNodeConfig();

    /**
     * Change one or more node-configuration fields.
     *
     * `changes` is a JSON object naming a **subset** of the settable fields:
     * `alias`, `listen`, `externalAddresses`, `connect`, `peers`. Fields it does
     * not name are left as they were.
     *
     * -> the same object `getNodeConfig` returns, or {"error":"…"}
     *
     * **The reply is the whole configuration, not the fields that changed**, so
     * a view re-renders from what was stored rather than from what it submitted.
     *
     * **Everything is validated before the file is opened**, using the crate's
     * own parsers rather than rules restated here — so a value this module
     * accepts is one the node can load, and a refusal leaves `config.json`
     * byte-for-byte as it was. The two address fields take different spellings
     * and are not interchangeable: `connect` entries carry a node id
     * (`<nid>@<host>:<port>`), `externalAddresses` entries do not.
     *
     * **A key this build does not understand survives the write.** A newer
     * `rad` may have written fields this build has no name for, and changing an
     * alias must never be how a user loses them.
     *
     * **The change reaches the node at its next start.** A node reads its
     * configuration once, when it is constructed, so there is no later point at
     * which a running one could pick this up — which is why `restartRequired`
     * exists and why a view must say so rather than imply the change is live.
     */
    std::string setNodeConfig(const std::string& changes);

    /**
     * Every repository this node is seeding, with each entry's scope.
     *
     * -> {"items":[{"rid":"rad:…","scope":"all"|"followed"}]} or {"error":"…"}
     *
     * **A different question from `localListRepos("seeded")`**, which reports
     * what is in local STORAGE. A repository can be seeded by policy with
     * nothing yet replicated, and can sit in storage with no policy seeding it;
     * both are ordinary rather than faults. This reports policies and is never
     * derived from storage.
     *
     * **An unreadable policy store is an error, not an empty list.** "Nothing is
     * seeded" and "the policies could not be read" are different facts, and a
     * view acting on the first when the second is true would offer to seed a
     * repository that is already seeded.
     */
    std::string listSeeded();

    /**
     * Seed `rid`, with scope `all` or `followed`.
     *
     * -> {"rid":"rad:…","scope":"…"} or {"error":"…"}
     *
     * **This is the fix for the allow-is-not-enough footgun.** `rad init` plus
     * `rad id update --allow <DID>` does **not** replicate a private repository:
     * every node that is to hold it must also seed the RID, and a private one
     * needs scope `all`. Without both halves `rad sync` times out with "All
     * seeds timed out", which names neither cause nor fix. A view offering this
     * surface must state both halves.
     *
     * **The scope is not defaulted on the caller's behalf**, because the choice
     * decides whether a private repository replicates at all: `all` seeds every
     * remote, `followed` seeds only delegates and explicitly followed nodes.
     *
     * Seeding an already-seeded RID at a different scope replaces the scope
     * rather than adding a second entry.
     */
    std::string seedRepo(const std::string& rid, const std::string& scope);

    /**
     * Stop seeding `rid`.
     *
     * -> {"unseeded":bool} or {"error":"…"}
     *
     * Unseeding what is not seeded is an **answer**, not an error: the caller
     * has got what it asked for. The boolean is what lets a view say which of
     * the two happened.
     *
     * **Nothing is deleted from local storage.** A policy and a replicated copy
     * are different things, and removing a policy is reversible where deleting
     * storage is not.
     */
    std::string unseedRepo(const std::string& rid);

    // ======================================================================
    // REMOTE — proxied to a public seed over HTTPS.
    // No local node required. Public repos only. Read-only.
    // ======================================================================

    /**
     * Search/list repos the seed replicates. `query` may be empty for all.
     * -> {"items":[<repo>],"page":N,"hasMore":bool}
     */
    std::string remoteListRepos(const std::string& query, int64_t page, int64_t perPage);

    /**
     * One repo's metadata: name, description, defaultBranch, head SHA,
     * delegates, visibility, and issue/patch counts.
     * -> <repo>
     */
    std::string remoteGetRepo(const std::string& rid);

    /**
     * Branches (refs/heads/*), each with the commit it currently points at,
     * plus which one is the repo's default.
     * -> {"items":[{"name":"main","head":"<sha>"}],"default":"main"}
     */
    std::string remoteListBranches(const std::string& rid);

    /// Directory listing at `path` ("" = root) for `sha`.
    /// -> {"path":"...","entries":[{"name","path","kind":"tree"|"blob","oid"}]}
    std::string remoteGetTree(const std::string& rid, const std::string& sha,
                              const std::string& path);

    /// File contents. Binary files return `binary:true` and empty content.
    /// -> {"path":"...","name":"...","binary":bool,"content":"..."}
    std::string remoteGetBlob(const std::string& rid, const std::string& sha,
                              const std::string& path);

    /// Rendered-source README for `sha`, or an error if the repo has none.
    /// -> {"path":"...","content":"..."}
    std::string remoteGetReadme(const std::string& rid, const std::string& sha);

    /// Commit log from `sha` backwards. -> {"items":[<commit>],...}
    std::string remoteListCommits(const std::string& rid, const std::string& sha,
                                  int64_t page, int64_t perPage);

    /// A single commit with its diff. -> <commit> + {"diff":{...}}
    std::string remoteGetCommit(const std::string& rid, const std::string& sha);

    /// Issues. `status` is "open"|"closed"|"" (all). -> {"items":[<issue>],...}
    std::string remoteListIssues(const std::string& rid, const std::string& status,
                                 int64_t page, int64_t perPage);

    /// One issue including its full discussion thread. -> <issue>
    std::string remoteGetIssue(const std::string& rid, const std::string& id);

    /// Patches. `status` is "open"|"merged"|"archived"|"draft"|"".
    std::string remoteListPatches(const std::string& rid, const std::string& status,
                                  int64_t page, int64_t perPage);

    /// One patch including revisions and reviews. -> <patch>
    std::string remoteGetPatch(const std::string& rid, const std::string& id);

    // ======================================================================
    // LOCAL — the local node's storage. Offline-capable, sees private repos.
    // Every method errors with {"error":...} when no local profile exists.
    // Mirrors the remote surface above and returns the SAME JSON shapes, so a
    // view renders either source without branching.
    //
    // `localListBranches` is the one method that returns a strict SUPERSET
    // rather than an identical object — see its own comment. The shared keys
    // are unchanged, so the rule above still holds for any consumer that does
    // not opt into the extra ones.
    // ======================================================================

    /// Repos in local storage. `scope`: "all"|"delegate"|"private"|"seeded".
    std::string localListRepos(const std::string& scope, int64_t page, int64_t perPage);

    std::string localGetRepo(const std::string& rid);

    /**
     * Branches across every peer whose refs this node holds, the local node's
     * own first, then all others.
     *
     * The only `local*` method whose reply is a superset of its `remote*`
     * twin's rather than identical to it, because the two sources genuinely
     * differ: a seed reports one canonical `refs/heads/*` set, while local
     * storage keeps every peer's branches — this node's included — under
     * `refs/namespaces/<nid>/`. Deriving this from `getRepo`'s `refs.refs`
     * the way the remote path does reported exactly one branch per repo.
     *
     * -> {"items":[{"name","label","head","remote","isLocal"}],"default":"main"}
     *
     * `name` is what every other read is keyed on: bare (`main`) for a local
     * branch, so it resolves exactly as before, and `<nid>/<branch>` for a
     * peer's, so two peers' identically-named branches cannot collide.
     * `label` is the display form, with the node id abbreviated. `isLocal`
     * is what the picker groups on.
     */
    std::string localListBranches(const std::string& rid);

    std::string localGetTree(const std::string& rid, const std::string& sha,
                             const std::string& path);

    std::string localGetBlob(const std::string& rid, const std::string& sha,
                             const std::string& path);

    std::string localGetReadme(const std::string& rid, const std::string& sha);

    std::string localListCommits(const std::string& rid, const std::string& sha,
                                 int64_t page, int64_t perPage);

    std::string localGetCommit(const std::string& rid, const std::string& sha);

    std::string localListIssues(const std::string& rid, const std::string& status,
                                int64_t page, int64_t perPage);

    std::string localGetIssue(const std::string& rid, const std::string& id);

    std::string localListPatches(const std::string& rid, const std::string& status,
                                 int64_t page, int64_t perPage);

    std::string localGetPatch(const std::string& rid, const std::string& id);

    // ======================================================================
    // LOCAL WRITES — the only methods in this module that change state.
    //
    // Local-only by necessity, not by choice: the seed API rejects writes with
    // HTTP 405, so a `remote*` counterpart could only ever fail. The asymmetry
    // with the read surface above is the honest representation of that, and is
    // why this API names its source rather than hiding it.
    //
    // Each needs a signing key, so each can fail for a reason no read has —
    // see `getCapabilities().canWriteLocal`, which a view should check before
    // offering the action at all.
    // ======================================================================

    /**
     * Post a comment on an issue's discussion thread. The comment lands on the
     * thread root; there is no reply-to, because nothing renders nesting.
     *
     * -> {"id":"<entry id>",      // the new comment's entry
     *     "announced":bool,       // did the local node tell the network yet
     *     "announceError":"..."}  // present only when announced is false
     *
     * `announced:false` alongside an `id` is a SUCCESSFUL write that has not
     * been announced — an ordinary state, since the node announces on next
     * start. Do not present it as a failure, or the user will post twice.
     */
    std::string localCommentOnIssue(const std::string& rid, const std::string& id,
                                    const std::string& body);

    /**
     * Open a new issue. `description` becomes the issue's root comment — that
     * is how a Radicle issue is modelled, and why `localGetIssue` returns it
     * as `discussion[0].body` rather than as a field of its own.
     *
     * `title` must be a single line; a `\n` or `\r` is rejected rather than
     * trimmed, which is reachable by pasting into a one-line field.
     *
     * Labels and assignees are deliberately not parameters. Both exist in the
     * COB model, but assignment is by DID and needs a peer picker this module
     * does not have, and neither is rendered anywhere today.
     *
     * -> {"id":"<issue id>",     // pass straight to localGetIssue
     *     "announced":bool,
     *     "announceError":"..."} // present only when announced is false
     */
    std::string localCreateIssue(const std::string& rid, const std::string& title,
                                 const std::string& description);

    // ======================================================================
    // MAINTAINERS CHAT (Logos Chat, via chat_module)
    //
    // The delegates of a repository chat in one MLS group. Each delegate's
    // chat address and the group's convo id live in the repository's identity
    // document under `xyz.logos.chat`, each entry signed by the delegate's
    // Radicle key. Design: docs/maintainers-chat.md.
    //
    // Local source only: the identity document is read from, and written to,
    // the user's own Radicle home with its signing key. In Explore every call
    // answers state "unavailable" rather than an error, so a view can render
    // the panel's empty state without branching on the source.
    // ======================================================================

    /**
     * One pass of the reconcile loop for `rid`, and the chat panel's state.
     * The view polls this while the panel is open; each pass may create the
     * group (when none is recorded and this node is a delegate), record it,
     * or invite missing delegates - never more than one of those.
     *
     * -> {"rid","state":"unavailable"|"notDelegate"|"offline"|"needAddress"|
     *     "creating"|"waitingInvite"|"reinviteNeeded"|"inviting"|"ready",
     *     "reason","convoId","myAddress","myPublished","self","deliveryState",
     *     "canPublish":bool,"lastError",
     *     "members":[{"did","chat","self","inGroup","pending"}],
     *     "delegatesWithoutAddress":["did:key:..."],
     *     "rejected":[{"what","reason"}],
     *     "pendingRevisions":[{"revision","title","author","mine","chatOnly",
     *                          "acceptedByMe","accepted","needed"}],
     *     "messages":[{"fromSelf","content","timestampMs","sender","senderDid",
     *                  "delivered"}]}
     */
    std::string chatState(const std::string& rid);

    /**
     * Publish this installation's chat address to `rid`'s identity document,
     * signed by the local Radicle key, as an identity revision. With two or
     * more delegates the revision waits for a majority to accept it; the
     * signed entry already counts for every client that has fetched it.
     *
     * -> {"revision","adopted":bool,"announced":bool[,"announceError"]}
     *    | {"unchanged":true} | {"error"}
     */
    std::string chatPublishAddress(const std::string& rid);

    /**
     * Accept another delegate's pending identity revision - only one that
     * changes nothing but the chat record, with every entry verifying.
     * -> same shape as chatPublishAddress.
     */
    std::string chatAcceptRevision(const std::string& rid, const std::string& revision);

    /**
     * Send `text` (plain text) to `rid`'s maintainers group.
     * -> {"sent":true} | {"error"}
     */
    std::string chatSend(const std::string& rid, const std::string& text);

logos_events:
    /// The active remote seed changed (or was re-validated).
    void remoteSeedChanged(const std::string& seedUrl);

    /// Local node availability flipped. Views should re-read getCapabilities().
    void localAvailabilityChanged(const std::string& capabilitiesJson);

private:
    // A `friend class` needs no prior forward declaration of RadicleImpl or
    // of any function signature elsewhere in this file — unlike a `friend`
    // function, the name is simply injected here. That matters empirically,
    // not just stylistically: an earlier attempt at this fix forward-declared
    // a free test factory function returning `RadicleImpl` above the class,
    // and that second, separate textual `class RadicleImpl`-shaped mention
    // made the generator scan the wrong (empty) span and report "no public
    // methods found in class RadicleImpl" for the real class below. Keep
    // exactly one textual `class RadicleImpl` in this file — the definition
    // below — and give test-only code access via a `friend struct`/`friend
    // class` naming a type defined entirely in the test file, never via a
    // forward-declared free function.
    //
    // RadicleImplTestFactory (tests/test_radicle_impl.cpp) is the only
    // caller of setDependenciesForTest() below; every test goes through it
    // instead of touching a RadicleImpl's dependencies directly.
    friend struct RadicleImplTestFactory;

    /**
     * Rewires this already-constructed instance's dependencies: a `SeedClient`
     * and a `LocalStore`/`LocalReader`/`LocalWriter` trio built from
     * `local`'s resolved home. Test-only — see below for why this is not a
     * constructor.
     *
     * Before this method existed, PR #23 threaded these through an
     * `explicit RadicleImpl(SeedClient, LocalStore)` constructor (both
     * parameters defaulted, so the module-registration machinery's ordinary
     * `RadicleImpl()` still default-constructed the production instance
     * unchanged). That compiled and all 73 unit tests passed, because the
     * unit-test build compiles `radicle_impl.cpp` directly and never touches
     * `generated_code/`. It broke the real build: this module has
     * `"interface": "universal"` and no `.rep` file, so
     * `logos-cpp-generator`/`logos-qt-generator` derives the module's
     * dispatch table by scanning this header's `public:` section, and a
     * public, all-defaulted (so callable with zero arguments) `RadicleImpl(
     * ...)` reads to that scan like a zero-arg RPC method named
     * `RadicleImpl` — the generator does not exclude constructors from it.
     * It emitted `lidlImpl().RadicleImpl()` as a dispatch case in
     * `generated_code/radicle_module_impl.cpp`, which does not compile
     * (there is no such member function).
     *
     * Only `nix build '.#lgx'` exercises `generated_code/`, which is why the
     * unit tests missed this — see CLAUDE.md's note on cheap gates that
     * cannot see this class of bug.
     *
     * Making the constructor private instead (tried and reverted — verified
     * empirically, not assumed) does not work either: it breaks the
     * *production* path, not just the scan. `generated_code/
     * radicle_module_impl.cpp`'s `lidlImpl()` holds `static RadicleImpl
     * impl;` — a real, ordinary default construction the generated code
     * itself performs, in a free function outside this class, which a
     * private constructor makes inaccessible ("'RadicleImpl::RadicleImpl(...)'
     * is private within this context"). So the constructor must stay
     * genuinely public and genuinely zero-argument for `lidlImpl()` to keep
     * building it, and the injected-dependencies overload cannot exist as a
     * second, differently-shaped `RadicleImpl(...)` — the generator's
     * "public identifier named RadicleImpl" trigger does not care how many
     * parameters it takes or whether they are defaulted, only that it is a
     * public constructor.
     *
     * The fix keeps a public, genuinely zero-parameter `RadicleImpl()` (no
     * defaulted parameters at all — see below the private section for why
     * even that is empirically fine) to do the same construction work the
     * deleted two-parameter constructor did, and moves dependency injection
     * to this ordinary, differently-named private method instead. A private
     * method is not scanned into the dispatch table at all (it is not in
     * `public:`), so it carries no risk of colliding with the generator's
     * constructor heuristic.
     */
    void setDependenciesForTest(radicle::SeedClient seed, radicle::LocalStore local,
                                radicle::SettingsStore settings);

    /**
     * Adopt whatever the settings persist onto the freshly-built dependencies.
     *
     * Shared by the constructor and `setDependenciesForTest` so a test builds
     * the same instance a restart would, rather than a differently-configured
     * one that happens to be close.
     *
     * This exists because of a test that could not fail. `setDependenciesForTest`
     * replaces `m_seed` *after* the constructor already adopted the persisted
     * seed, so the injected client came back blank and the test compensated by
     * calling `setSetting("remoteSeed", ...)` itself — and then asserted the
     * value it had just written. Deleting the constructor's adoption entirely
     * left it green, which is the one property a regression test must not have.
     * Re-running adoption here means the assertion is about the adoption again.
     */
    void adoptPersistedSettings();

    /**
     * Rebuild every dependency that is derived from the resolved home.
     *
     * Two call sites repoint this instance at a different profile — a mode or
     * home setting changing, and an embedded identity being created — and each
     * one used to spell the rebuild out by hand. That is how the set came to be
     * got *almost* right: each copy listed the members that existed when it was
     * written, so adding a home-derived member meant remembering every place,
     * and the one that was forgotten would keep answering for the previous
     * profile with nothing failing.
     *
     * One method means one list, and a member added here is rebuilt at every
     * site for free.
     *
     * **`setDependenciesForTest` deliberately does not call this**, and that is
     * not an oversight: this method derives the store *from the settings*, which
     * would discard the store a test injected. The two differ in exactly which
     * store wins, so they stay separate — collapsing them would make an injected
     * store silently ignored.
     *
     * It also does NOT emit `localAvailabilityChanged`: whether a repoint is
     * worth announcing is the caller's question, and folding the event in would
     * give this two jobs.
     */
    void rebuildFromSettings();

    // Instance-scoped dependencies. These used to be function-local `static`s
    // in radicle_impl.cpp — built once per process on first use and never
    // rebuilt, which is what made this class untestable (see the constructor
    // doc comment above). Now every RadicleImpl owns its own.
    //
    // DECLARATION ORDER IS LOAD-BEARING and is not alphabetical or historical.
    // C++ initialises members in declaration order regardless of how the
    // constructor's init list is written, and there is a real dependency chain
    // here: the settings decide which Radicle home applies (that is what mode
    // selection *is*), the home decides what LocalStore points at, and
    // LocalReader/LocalWriter are built from that store's home and have no
    // default constructor. So settings must come first and the reader/writer
    // last. Reordering these will not fail obviously — it fails as a
    // "no matching function for call to LocalReader::LocalReader()" from a
    // constructor that looks correct.
    //
    // m_settings is instance-scoped for the same reason as the rest, and
    // additionally because two Basecamp profiles must not share one file —
    // see settings_store.h.
    radicle::SettingsStore m_settings;
    radicle::SeedClient m_seed;
    radicle::LocalStore m_local;
    radicle::LocalReader m_localReader;
    radicle::LocalWriter m_localWriter;
    // Built from the store's home like the two above, and rebuilt with them
    // whenever a setting repoints the module. It takes no socket: neither the
    // node's `config.json` nor its `policies.db` is reached through the control
    // socket — both are files under the home, edited with the node running or
    // stopped. See `node_config.h`.
    radicle::NodeConfig m_nodeConfig;

    // Maintainers chat. Declared after the stores because its record port
    // calls m_localReader/m_localWriter at call time (never captured by
    // value), so a settings change that rebuilds them is picked up at once.
    // m_chatEvents is what chat_module's event callbacks reach the reconcile
    // state through; see chat_port.h.
    radicle::chat::SourceFacts chatSource();
    radicle::chat::MaintainersChat& chat();
    radicle::chat::MaintainersChat* m_chatEvents = nullptr;
    std::unique_ptr<radicle::chat::ChatPort> m_chatPort;
    std::unique_ptr<radicle::chat::MaintainersChat> m_chat;
};
