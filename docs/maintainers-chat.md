# Maintainers chat

A repository's delegates chat in one Logos Chat group from inside the app.
Read this before touching `radicle/rust-ffi/src/chatdoc.rs`,
`radicle/src/chat_reconcile.*`, `radicle/src/maintainers_chat.*`,
`radicle/src/chat_port*` or `radicle-ui/src/qml/ChatTab.qml`.

This is the first iteration. Its scope is one group per repository, whose
members are the delegates. Nothing else is in it (see "Out of scope").

## The pieces

| Layer | File | Job |
|---|---|---|
| Rust FFI | `rust-ffi/src/chatdoc.rs` | Read, verify and write the chat record in the identity document. Sign statements with the node key. |
| C++ core | `chat_reconcile.{h,cpp}` | `decide(Facts) -> {State, Action}`. Pure: it does no I/O. |
| C++ core | `maintainers_chat.{h,cpp}` | Orchestrator. Collects the facts, runs the action, and builds the JSON the view shows. |
| C++ core | `chat_port.h`, `chat_port_logos.cpp` | The only code that touches `chat_module`, through the generated `ChatModule` caller. Plugin build only. |
| C++ core | `chat_port_unavailable.cpp` | Test-build stand-in. Chat is never reachable. |
| QML | `ChatTab.qml` | The "Chat" tab. Polls `chatState` while visible and renders it. |

The module API is `chatState(rid)`, `chatPublishAddress(rid)`,
`chatAcceptRevision(rid, revision)` and `chatSend(rid, text)`. See
`radicle/src/radicle_impl.h` for the reply shapes.

## The record: `xyz.logos.chat` in the identity document

The record lives in the identity document's payload map, under the payload id
`xyz.logos.chat`. It is not a file in the tree. Every delegate already
replicates the identity document, and Radicle already decides who a delegate
is, so the record cannot drift from the delegate list it describes. The payload
id is a reverse-domain `TypeName`, as Radicle requires. The `xyz.logos`
namespace keeps it clear of `xyz.radicle.*`.

```json
"xyz.logos.chat": {
  "v": 1,
  "addresses": {
    "did:key:z6Mk…": { "chat": "<chat_module address>", "at": 1766000000000, "sig": "<hex>" }
  },
  "group": { "convo_id": "<id>", "by": "did:key:z6Mk…", "at": 1766000000000, "sig": "<hex>" }
}
```

### Signatures

The identity document carries several authors' entries. A revision is signed
by whoever proposed it, not by the owner of each entry. So every entry carries
its own ed25519 signature, made by that delegate's Radicle key (`did:key`).
The signed bytes are a canonical JSON statement with keys sorted and no
whitespace, built by hand so that two implementations cannot serialise it
differently:

```
address: {"at":N,"chat":"…","did":"…","for":"<rid>","type":"xyz.logos.chat.address","v":1}
group:   {"at":N,"by":"…","convo_id":"…","for":"<rid>","type":"xyz.logos.chat.group","v":1}
```

`for` binds the statement to one repository, so an entry copied from another
repository's record fails. `type` separates the two statements, so an address
signature cannot be replayed as a group signature.

### What the reader refuses

`verify_payload` judges each entry on its own. A bad entry is listed in
`rejected` with a reason, and the good entries next to it still count.
An entry is refused when:

- its DID is not a current delegate (the group's `by` included);
- its signature does not verify (this covers tampering, a wrong key, a wrong
  `rid` and a replayed `type`);
- a field is missing, empty, longer than 512 bytes, or contains a control
  character;
- its `at` is more than 10 minutes in the future;
- it is stale, meaning its `at` is older than the newest entry this
  installation has already accepted for that DID. The high-water marks persist
  per repository in `chat-seen.json`, beside the settings file. This stops an
  old revision from rolling an address back;
- the payload's `v` is not 1.

Tests: `rust-ffi/tests/chat_payload.rs`. The forged, stale, foreign,
non-delegate and wrong-version cases are one table.

### Writes, and why pending revisions are read too

Any change to the identity document is a new identity revision. A revision is
adopted only once a **majority** of delegates accept it (`doc.majority()`, not
`threshold`). With two delegates, A cannot adopt their own address alone. This
shapes the design:

- **Reads merge the current document with every active revision.** Each entry
  is signed by its owner, so an entry in a pending revision is just as
  trustworthy as an adopted one. For each DID, the newest valid entry wins.
  The current group wins over a pending one; between pending groups, the one
  with the smallest `(at, convo_id)` wins. B therefore sees A's address as
  soon as A's revision has replicated, without waiting for adoption.
- **Writes merge, redact, then propose.** `publish_address` and `record_group`
  start from that merged view. They redact the writer's own active sibling
  revision on the same parent, then propose. Without the redaction Radicle
  refuses the new revision (`SiblingAccepted`), because a delegate's own
  proposal counts as their acceptance. Republishing an unchanged address
  writes nothing.
- **Accepting is offered for chat-only revisions.** `accept_revision` checks
  that the revision changes nothing but `xyz.logos.chat` (same delegates,
  threshold, visibility and other payloads) and that all its entries verify.
  If the target carries the accepter's own entry, the accepter's sibling is
  redacted first. Otherwise the accept is refused, because accepting would
  drop the accepter's newer entry. The view shows an "Accept" button only for
  another delegate's chat-only revision that the user has not yet accepted.
- `record_group` refuses to replace a recorded group unless `replace` is
  passed. The reconcile loop never passes it: a lost create race defers to the
  group already recorded.

Only the Local source can do any of this. In Explore (seed over HTTP) the
state is `unavailable`, and nothing calls `chat_module` writes.

## The reconcile loop

`chatState(rid)` is one pass:

1. Drain the `members_changed` and `delivery_state_changed` events.
2. Read the record through the FFI.
3. Initialise chat on first use. A refused `init` is retried on the next pass.
4. Gather the facts from chat: address, delivery state, conversations,
   roster.
5. Run `decide()`.
6. Perform the action.
7. Return the panel's state.

The view polls every 3 s while the tab is visible. **So the group is kept in
step only while some delegate has the tab open.** No background timer runs in
the core.

`decide()` checks, in order:

| # | Condition | State | Action |
|---|---|---|---|
| 1 | `chat_module` unreachable | `unavailable` | — |
| 2 | not the Local source | `unavailable` | — |
| 3 | not a delegate | `notDelegate` | — |
| 4 | delivery not up, or no chat address yet | `offline` | — |
| 5 | my published address ≠ my live address | `needAddress` (view offers "Publish my chat address") | — |
| 6 | no group recorded | `creating` | `CreateGroup` once, then record it. Needs a signing key, else `unavailable` |
| 7 | group recorded but not held here | `waitingInvite` | — |
| 8 | held, but `history_only` | `reinviteNeeded` (sending disabled) | — |
| 9 | wanted addresses missing from the roster | `inviting` | `AddMembers(missing)`, unless an add is in flight or the roster has a pending add |
| 10 | roster has pending members | `inviting` | — |
| 11 | otherwise | `ready` | every 10 min (and on the first pass): `AddMembers(all wanted)` |

Tests: `radicle/tests/test_chat_reconcile.cpp`. One table covers every row
above. The orchestrator tests run on fakes: A creates and records while B
joins without creating; a failed record write is retried without a second
group; a lost race defers; a refused init is retried; a restarted
installation waits until it is re-invited.

### Why row 11 re-adds everyone

`list_group_members` returns one entry **per installation**, but the address it
shows is the **account** address. A member who reinstalls gets a new
installation under the same account address. That installation is
`history_only` until it is invited again. From the outside it looks exactly
like a full member, so "wanted − roster" never re-invites it. The fix is a
periodic re-add of every wanted address. The LIDL says an add naming only
current members "does nothing and succeeds". In libchat, a re-add resolves
installations per account, so it picks up the new one.

That second half comes from reading `group_add_participants`, and it was
confirmed in the live run below: a restarted installation was re-invited by the
other delegate's refresh. An add takes about 2 minutes to
apply, and only one pending add per installation is allowed. After issuing an
add, the loop treats it as in flight for 4 minutes. An "earlier add is still
pending" refusal counts as in flight too, which covers an add issued by
another app on the same installation.

### Events and threads

`chat_module` event callbacks can arrive on another thread, while a
synchronous call from `state()` is in progress. The callbacks never take the
main mutex. They set flags under a separate `m_eventMutex`, and the next pass
drains those flags. Taking the main mutex in a callback would deadlock against
the call that is waiting for the reply.

## Configuration

`RADICLE_CHAT_DELIVERY_PRESET` (environment) is passed to `chat_module`'s
`init` as `delivery_preset`. Leave it unset or empty for chat's default (the
`logos.test` fleet), or set it to `logos.dev` for an RLN-free test network. It
is an environment variable rather than a setting because it is for testing.

## Build

- `radicle/metadata.json` depends on `chat_module >= 0.4.1` and
  `delivery_module >= 0.4.0`. The flake pins
  `github:logos-co/logos-chat-module/v0.4.1` and takes `delivery_module` from
  chat's own input, so the two cannot skew.
- Installing requires delivery's RLN chain (`rln_module`, `rln_lez_module`,
  `membership_allocation_client_module`) even on `logos.dev`.
- The repository is still on `logos-module-builder` 0.3.0. For a `universal`
  core, 0.3.0 already generates a std-typed `ChatModule` caller
  (`StdLogosResult`, `logos::CallError*`, `timeout_ms`), so chat needed no
  builder bump. The upstream consumer guide uses builder 0.4.0 and the Qt
  `ui-qml-backend` template, which is a different, Qt-typed surface. Moving to
  0.4.x is the "stack bump" described in `CLAUDE.md` (scaffold, Basecamp pin,
  lgpm and builder move as one set). There is no scaffold release for
  Basecamp 0.4 yet. The builder 0.3.0 portable package loaded and ran beside
  `chat_module` 0.4.1 under `logosctl` 0.4.0 (see the live run below).
  Basecamp 0.4.2 itself was not tried. `chat_module` 0.4.1 itself is built
  with builder 0.3.1.

## Out of scope for this iteration

- **Contributors who are not delegates.** They get `notDelegate`. A
  contributor channel would need its own admission rule, because the
  delegate list gives none.
- **Other groups per repository** (per patch, per issue, release
  coordination).
- **Logos accounts.** The address is `chat_module`'s per-installation
  address, vouched for by the Radicle key. It is not linked to a Logos account
  identity.
- **Removing a member** when they stop being a delegate. `chat_module` 0.4.1
  has no remove call. The verifier stops counting a former delegate's entry,
  but they stay in the MLS group.
- **Reconciling in the background.** The loop runs only while a delegate has
  the Chat tab open.
- **Multiple installations per delegate.** A DID holds one address. If a
  delegate publishes from a second machine, that address replaces the first.

## The live two-instance run

The reconcile loop was run end to end once, on 2026-12-18. Two `logosctl`
0.4.0 sessions on one machine, each with its own `HOME` and `RAD_HOME`, used
`RADICLE_CHAT_DELIVERY_PRESET=logos.dev`. Both had the same packages installed:
`rln_lez_module` 6.3.0, `membership_allocation_client_module` 0.3.3,
`rln_module` 0.20.0, the released `delivery_module` 0.4.1 and `chat_module`
0.4.1, and this branch's portable `radicle` package. The two Radicle homes came
from `cargo test --test chat_payload -- --ignored live_fixture` with
`CHAT_LIVE_FIXTURE=<dir>`: one repository with A and B as delegates. There was
no Radicle node, so `git fetch` of the other delegate's
`refs/namespaces/<nid>/*` between the two storages stood in for replication.
Every call below is `logosctl call radicle <method> str:<rid> …`.

1. On A: `chatState` went `offline`, then `needAddress`. `chatPublishAddress`
   opened revision 1, which stayed pending because it needs 2 of 2 delegates.
   The next pass went `creating`, then `ready`. It created the group and
   recorded its `convo_id`, redacting A's own pending revision and replacing
   it with one that carries both the address and the group.
2. On B, after fetching A's namespace: `needAddress`. B already saw A's
   pending address and the group. `chatPublishAddress` moved B to
   `waitingInvite`. **B did not create a group.**
3. On A, after fetching B's namespace: `inviting`. A added B, and
   `chatAcceptRevision` adopted B's chat-only revision. A's own sibling
   revision was redacted.
4. About 2 min later, both were `ready` with the same `convo_id`. Messages
   went both ways, and each side attributed the other's message to the right
   DID.
5. B's daemon was restarted. B went to `reinviteNeeded` while A stayed
   `ready`. A's roster still listed B's account address, which is the reason
   for row 11. When A's 10-minute refresh came due, A went to `inviting`, and
   about 2 min later both were `ready`. B's message after the restart reached
   A.

## Not verified

- Basecamp itself: the view was component-tested and built, not driven in a
  running Basecamp. The live run above is headless.
- The `logos.test` fleet with RLN. The live run used `logos.dev`.
- A third delegate, a forged statement on the wire, and two delegates creating
  a group at the same moment. These are covered by unit tests only.
- Loading in Basecamp 0.4.2 (see Build). The builder 0.3.0 package did load
  and run in `logosctl` 0.4.0.
