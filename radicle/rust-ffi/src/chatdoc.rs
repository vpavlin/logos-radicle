//! The `xyz.logos.chat` payload of a repository's identity document: which
//! Logos Chat address each delegate answers on, and which chat group is the
//! maintainers' group.
//!
//! See `docs/maintainers-chat.md` for the design. In short:
//!
//! ```json
//! "xyz.logos.chat": {
//!   "v": 1,
//!   "addresses": {
//!     "did:key:z6Mk…": { "chat": "<chat address>", "at": 1734500000000, "sig": "<hex>" }
//!   },
//!   "group": { "convo_id": "<id>", "by": "did:key:z6Mk…", "at": 1734500000000, "sig": "<hex>" }
//! }
//! ```
//!
//! The identity document is already signed by the delegates who accepted the
//! revision, but that signature covers the *document*, not who wrote which
//! entry — and with a threshold above one, a delegate's acceptance of a
//! revision would otherwise vouch for another delegate's address. So every
//! entry carries its own ed25519 signature, by the delegate's Radicle key, over
//! a canonical statement that names the repository (`for`), the delegate
//! (`did`), the value and a time (`at`, milliseconds). A client trusts an
//! entry only when the signature verifies against the named key **and** that
//! key is a current delegate.
//!
//! Two halves, kept apart on purpose:
//!
//! - `verify_payload` is pure: JSON and a delegate list in, a verdict out. It is
//!   what the unit tests pin (forged, stale, foreign, non-delegate).
//! - `get_chat_record` / `publish_address` / `record_group` touch storage. The
//!   writes go through `Identity::update`, the same path `rad id update` uses,
//!   so they need a signer and are Local-source only.

use std::collections::BTreeMap;
use std::str::FromStr;

use radicle::cob::identity::Identity;
use radicle::crypto::signature::Verifier as _;
use radicle::identity::doc::{Payload, PayloadId};
use radicle::identity::Did;
use radicle::storage::{ReadStorage as _, WriteRepository as _};
use serde_json::{json, Map, Value};

use crate::local::{error, open_storage, parse_rid};

/// The payload id. Reverse-domain like Radicle's own `xyz.radicle.project`;
/// `logos.xyz`-style ownership is not claimed, only a namespace that cannot
/// collide with Radicle's.
pub const PAYLOAD_ID: &str = "xyz.logos.chat";

/// The one payload version this code reads and writes.
pub const VERSION: u64 = 1;

/// Statement type tags, inside the signed bytes, so an address statement can
/// never be replayed as a group record or the other way round.
const TYPE_ADDRESS: &str = "xyz.logos.chat.address";
const TYPE_GROUP: &str = "xyz.logos.chat.group";

/// How far in the future an `at` may be before it is refused. A statement
/// dated far ahead would win every "newest" comparison for as long as it stays
/// in the future, so clock skew is tolerated and no more.
pub const MAX_FUTURE_SKEW_MS: i64 = 10 * 60 * 1000;

/// Longest chat address or convo id accepted. chat_module's addresses and ids
/// are far shorter; the cap only stops a payload from carrying a novel.
const MAX_VALUE_LEN: usize = 512;

/// The exact bytes a delegate signs for an address statement.
///
/// Built by hand rather than through `serde_json::Value`, because the key order
/// is the signature: serde_json's map order depends on whether some crate in
/// the graph enabled `preserve_order`, which is not this crate's to decide.
/// Keys are in byte order; strings go through serde_json for escaping.
pub fn address_statement(rid: &str, did: &str, chat: &str, at: i64) -> String {
    format!(
        "{{\"at\":{at},\"chat\":{},\"did\":{},\"for\":{},\"type\":{},\"v\":{VERSION}}}",
        jstr(chat),
        jstr(did),
        jstr(rid),
        jstr(TYPE_ADDRESS),
    )
}

/// The exact bytes a delegate signs for a group record.
pub fn group_statement(rid: &str, by: &str, convo_id: &str, at: i64) -> String {
    format!(
        "{{\"at\":{at},\"by\":{},\"convo_id\":{},\"for\":{},\"type\":{},\"v\":{VERSION}}}",
        jstr(by),
        jstr(convo_id),
        jstr(rid),
        jstr(TYPE_GROUP),
    )
}

fn jstr(s: &str) -> String {
    serde_json::to_string(s).unwrap_or_else(|_| "\"\"".to_string())
}

pub fn to_hex(bytes: &[u8]) -> String {
    bytes.iter().map(|b| format!("{b:02x}")).collect()
}

fn from_hex(s: &str) -> Option<Vec<u8>> {
    if !s.len().is_multiple_of(2) || !s.bytes().all(|b| b.is_ascii_hexdigit()) {
        return None;
    }
    (0..s.len())
        .step_by(2)
        .map(|i| u8::from_str_radix(&s[i..i + 2], 16).ok())
        .collect()
}

/// Whether `sig_hex` is `did`'s ed25519 signature over `msg`.
fn signature_ok(did: &Did, msg: &str, sig_hex: &str) -> bool {
    let Some(bytes) = from_hex(sig_hex) else {
        return false;
    };
    let Ok(sig) = radicle::crypto::Signature::from_slice(&bytes) else {
        return false;
    };
    let Ok(key) = radicle::crypto::VerifyingKey::try_from(did.as_key()) else {
        return false;
    };
    key.verify(msg.as_bytes(), &sig).is_ok()
}

/// Sign `msg` with any Radicle signer (a plaintext key, a decrypted one, or
/// ssh-agent) and return the signature as hex.
pub fn sign_hex<S: radicle::crypto::Signer>(signer: &S, msg: &str) -> Result<String, String> {
    let sig: radicle::crypto::Signature = signer
        .try_sign(msg.as_bytes())
        .map_err(|e| format!("could not sign the statement: {e}"))?;
    Ok(to_hex(&sig.to_bytes()))
}

/// A value a peer wrote that we are about to treat as a chat address or id:
/// non-empty, bounded, and free of control characters (it is shown on screen
/// and handed to chat_module).
fn clean_value(v: Option<&Value>) -> Option<String> {
    let s = v?.as_str()?;
    if s.is_empty() || s.len() > MAX_VALUE_LEN || s.chars().any(|c| c.is_control()) {
        return None;
    }
    Some(s.to_string())
}

/// What `verify_payload` concluded. `members` and `group` are the only parts a
/// caller may act on; `rejected` is for showing *why* a delegate's entry was
/// ignored, never for acting on it.
#[derive(Debug, Default, Clone, PartialEq)]
pub struct Verdict {
    /// One per delegate whose address statement verified, keyed by DID.
    pub members: BTreeMap<String, (String, i64)>,
    /// The recorded group: (convo_id, by, at).
    pub group: Option<(String, String, i64)>,
    /// (what, reason): `what` is a DID, `"group"` or `"payload"`.
    pub rejected: Vec<(String, String)>,
    /// The stored entry behind each of `members`, signature included, so a
    /// write can carry a verified entry forward unchanged.
    pub raw_members: BTreeMap<String, Value>,
    /// The stored entry behind `group`.
    pub raw_group: Option<Value>,
}

impl Verdict {
    pub fn to_json(&self) -> Value {
        json!({
            "members": self.members.iter().map(|(did, (chat, at))| json!({
                "did": did, "chat": chat, "at": at,
            })).collect::<Vec<_>>(),
            "group": self.group.as_ref().map(|(c, by, at)| json!({
                "convoId": c, "by": by, "at": at,
            })),
            "rejected": self.rejected.iter().map(|(what, why)| json!({
                "what": what, "reason": why,
            })).collect::<Vec<_>>(),
        })
    }
}

/// Check every entry of an `xyz.logos.chat` payload.
///
/// - `payload`: the payload as stored, `None` when the document has none.
/// - `rid`: the repository the document belongs to. A statement signed for
///   another repository is refused, so one cannot be copied across.
/// - `delegates`: the document's *current* delegates. An entry by anyone else
///   — including a former delegate — is refused.
/// - `now_ms`: the caller's clock, for the future-skew check.
/// - `seen`: the newest `at` this client has already accepted, per DID and
///   under `"group"` for the group record. An entry older than that is a
///   rollback (a stale document replayed, or a revision reverted to an old
///   address) and is refused; the caller persists the high-water marks.
pub fn verify_payload(
    payload: Option<&Value>,
    rid: &str,
    delegates: &[Did],
    now_ms: i64,
    seen: &BTreeMap<String, i64>,
) -> Verdict {
    let mut out = Verdict::default();
    let Some(payload) = payload else {
        return out;
    };
    let Some(obj) = payload.as_object() else {
        out.rejected
            .push(("payload".into(), "the payload is not a JSON object".into()));
        return out;
    };
    match obj.get("v").and_then(Value::as_u64) {
        Some(VERSION) => {}
        other => {
            out.rejected.push((
                "payload".into(),
                format!("unsupported payload version {other:?}; this build reads v{VERSION}"),
            ));
            return out;
        }
    }

    let is_delegate = |did: &Did| delegates.iter().any(|d| d == did);
    let freshness = |key: &str, at: i64| -> Result<(), String> {
        if at > now_ms.saturating_add(MAX_FUTURE_SKEW_MS) {
            return Err("dated in the future".into());
        }
        if let Some(&high) = seen.get(key) {
            if at < high {
                return Err(format!(
                    "stale: older ({at}) than a statement already accepted ({high})"
                ));
            }
        }
        Ok(())
    };

    if let Some(addresses) = obj.get("addresses").and_then(Value::as_object) {
        for (key, entry) in addresses {
            let did = match Did::from_str(key) {
                Ok(d) => d,
                Err(_) => {
                    out.rejected.push((key.clone(), "not a did:key".into()));
                    continue;
                }
            };
            if !is_delegate(&did) {
                out.rejected
                    .push((key.clone(), "not a delegate of this repository".into()));
                continue;
            }
            let (Some(chat), Some(at), Some(sig)) = (
                clean_value(entry.get("chat")),
                entry.get("at").and_then(Value::as_i64),
                entry.get("sig").and_then(Value::as_str),
            ) else {
                out.rejected
                    .push((key.clone(), "malformed entry (chat, at, sig)".into()));
                continue;
            };
            let msg = address_statement(rid, key, &chat, at);
            if !signature_ok(&did, &msg, sig) {
                out.rejected.push((
                    key.clone(),
                    "signature does not verify for this key and repository".into(),
                ));
                continue;
            }
            if let Err(why) = freshness(key, at) {
                out.rejected.push((key.clone(), why));
                continue;
            }
            out.members.insert(key.clone(), (chat, at));
            out.raw_members.insert(key.clone(), entry.clone());
        }
    }

    if let Some(group) = obj.get("group").filter(|g| !g.is_null()) {
        let verdict = (|| -> Result<(String, String, i64), String> {
            let by = group
                .get("by")
                .and_then(Value::as_str)
                .ok_or("missing `by`")?;
            let did = Did::from_str(by).map_err(|_| "`by` is not a did:key".to_string())?;
            if !is_delegate(&did) {
                return Err("recorded by someone who is not a delegate".into());
            }
            let convo = clean_value(group.get("convo_id")).ok_or("missing `convo_id`")?;
            let at = group
                .get("at")
                .and_then(Value::as_i64)
                .ok_or("missing `at`")?;
            let sig = group
                .get("sig")
                .and_then(Value::as_str)
                .ok_or("missing `sig`")?;
            if !signature_ok(&did, &group_statement(rid, by, &convo, at), sig) {
                return Err("signature does not verify for this key and repository".into());
            }
            freshness("group", at)?;
            Ok((convo, by.to_string(), at))
        })();
        match verdict {
            Ok(g) => {
                out.group = Some(g);
                out.raw_group = Some(group.clone());
            }
            Err(why) => out.rejected.push(("group".into(), why)),
        }
    }

    out
}

/// Combine the verdict on the current document with the verdicts on revisions
/// still waiting for acceptance.
///
/// An identity revision needs a **majority of delegates** to accept it (not the
/// document's `threshold`, which is for canonical refs), so with two or more
/// delegates a published address sits in an active revision until someone else
/// accepts it. The entries themselves do not need that consensus to be
/// trusted: each is signed by the delegate it names, which is the point of
/// signing them. So pending entries count, under the same verification.
///
/// - members: per delegate, the newest verified entry wins;
/// - group: the current document's, if it has a verified one; otherwise the
///   pending candidate with the smallest `(at, convo_id)`, so every client
///   holding the same revisions picks the same group;
/// - rejected: kept, except for a delegate (or the group) that ends up with a
///   valid entry anyway — an older entry superseded by a newer one is noise.
pub fn merge_verdicts(current: Verdict, pending: Vec<Verdict>) -> Verdict {
    let mut out = current;
    let current_group = out.group.is_some();
    for v in pending {
        for (did, (chat, at)) in v.members {
            let newer = out.members.get(&did).is_none_or(|(_, have)| at > *have);
            if newer {
                if let Some(raw) = v.raw_members.get(&did) {
                    out.raw_members.insert(did.clone(), raw.clone());
                }
                out.members.insert(did, (chat, at));
            }
        }
        if !current_group {
            if let Some(g) = v.group {
                let better = out
                    .group
                    .as_ref()
                    .is_none_or(|have| (g.2, &g.0) < (have.2, &have.0));
                if better {
                    out.raw_group = v.raw_group.clone();
                    out.group = Some(g);
                }
            }
        }
        out.rejected.extend(v.rejected);
    }
    let (members, group) = (&out.members, out.group.is_some());
    out.rejected
        .retain(|(what, _)| !(members.contains_key(what) || (what == "group" && group)));
    out.rejected.sort();
    out.rejected.dedup();
    out
}

/// A payload holding exactly the verified entries of `v`, for building the
/// next revision on: entries that did not verify are not carried forward.
fn payload_from(v: &Verdict, current: Option<&Value>) -> Value {
    let mut obj = match current {
        Some(Value::Object(o)) => o.clone(),
        _ => Map::new(),
    };
    obj.insert("v".into(), json!(VERSION));
    obj.insert(
        "addresses".into(),
        Value::Object(v.raw_members.clone().into_iter().collect()),
    );
    match &v.raw_group {
        Some(g) => obj.insert("group".into(), g.clone()),
        None => obj.remove("group"),
    };
    Value::Object(obj)
}

fn payload_id() -> PayloadId {
    PayloadId::from_str(PAYLOAD_ID).expect("PAYLOAD_ID is a valid type name")
}

fn parse_seen(seen_json: &str) -> BTreeMap<String, i64> {
    serde_json::from_str::<BTreeMap<String, Value>>(seen_json)
        .unwrap_or_default()
        .into_iter()
        .filter_map(|(k, v)| v.as_i64().map(|n| (k, n)))
        .collect()
}

/// The identity's current document plus its still-active revisions, verified
/// and merged (see `merge_verdicts`), and a summary of each active revision.
struct Record {
    doc: radicle::identity::doc::Doc,
    delegates: Vec<Did>,
    verdict: Verdict,
    pending: Vec<Value>,
}

fn chat_payload_of(doc: &radicle::identity::doc::Doc) -> Option<Value> {
    doc.payload().get(&payload_id()).map(|p| (**p).clone())
}

/// Whether `rev` changes nothing but the `xyz.logos.chat` payload relative to
/// its parent — the only kind of revision this app offers to accept.
fn chat_only(identity: &Identity, rev: &radicle::cob::identity::Revision) -> bool {
    let Some(parent) = rev.parent.and_then(|p| identity.revision(&p)) else {
        return false;
    };
    let strip = |d: &radicle::identity::doc::Doc| {
        let mut raw = d.clone().edit();
        raw.payload.remove(&payload_id());
        (raw.payload, raw.delegates, raw.threshold, raw.visibility)
    };
    strip(&rev.doc) == strip(&parent.doc)
}

fn read_record(
    identity: &Identity,
    rid: &str,
    me: Option<Did>,
    now_ms: i64,
    seen: &BTreeMap<String, i64>,
) -> Record {
    let doc = identity.doc().clone();
    let delegates: Vec<Did> = doc.delegates().iter().copied().collect();
    let current = verify_payload(
        chat_payload_of(&doc).as_ref(),
        rid,
        &delegates,
        now_ms,
        seen,
    );
    let mut verdicts = Vec::new();
    let mut pending = Vec::new();
    for rev in identity.revisions().filter(|r| r.is_active()) {
        verdicts.push(verify_payload(
            chat_payload_of(&rev.doc).as_ref(),
            rid,
            &delegates,
            now_ms,
            seen,
        ));
        let author = *rev.author.id();
        pending.push(json!({
            "revision": rev.id.to_string(),
            "title": rev.title.to_string(),
            "author": author.to_string(),
            "mine": me == Some(author),
            "chatOnly": chat_only(identity, rev),
            "acceptedByMe": me.is_some_and(|m| rev.accepted().any(|d| d == m)),
            "accepted": rev.accepted().count(),
            "needed": doc.majority(),
        }));
    }
    Record {
        doc,
        delegates,
        verdict: merge_verdicts(current, verdicts),
        pending,
    }
}

/// The repository's chat record as this client may act on it.
///
/// -> `{"rid","name","delegates":["did:key:…"],"majority":n,"self":"did:key:…"|"",
///      "isDelegate":bool,"members":[{"did","chat","at"}],"aliases":{"did:key:…":"name"},
///      "group":{"convoId","by","at"}|null,"rejected":[{"what","reason"}],
///      "pending":[{"revision","title","author","mine","chatOnly",
///                  "acceptedByMe","accepted","needed"}]}`
///
/// Members and group include entries from revisions still waiting for other
/// delegates to accept them; see `merge_verdicts` for why that is safe.
pub fn get_chat_record(home: &str, rid: &str, now_ms: i64, seen_json: &str) -> String {
    match get_chat_record_inner(home, rid, now_ms, seen_json) {
        Ok(v) => v.to_string(),
        Err(e) => error(e),
    }
}

fn get_chat_record_inner(
    home: &str,
    rid: &str,
    now_ms: i64,
    seen_json: &str,
) -> Result<Value, String> {
    let storage = open_storage(home)?;
    let id = parse_rid(rid)?;
    let repo = storage
        .repository(id)
        .map_err(|e| format!("repository {rid} not found in local storage: {e}"))?;
    // The identity COB, not `rad/id`: the COB folds in every delegate's
    // revisions present in storage, while `rad/id` moves only when this node
    // (or its daemon, after a fetch) sets it.
    let identity =
        Identity::load(&repo).map_err(|e| format!("could not read the identity of {rid}: {e}"))?;
    let me = crate::local::local_node_id(home).map(Did::from);
    let rec = read_record(&identity, rid, me, now_ms, &parse_seen(seen_json));

    let mut out = rec.verdict.to_json();
    let o = out.as_object_mut().expect("to_json builds an object");
    o.insert("rid".into(), json!(rid));
    o.insert(
        "name".into(),
        json!(rec
            .doc
            .project()
            .map(|p| p.name().to_string())
            .unwrap_or_default()),
    );
    o.insert(
        "delegates".into(),
        json!(rec
            .delegates
            .iter()
            .map(|d| d.to_string())
            .collect::<Vec<_>>()),
    );
    o.insert("majority".into(), json!(rec.doc.majority()));
    o.insert(
        "self".into(),
        json!(me.map(|d| d.to_string()).unwrap_or_default()),
    );
    o.insert(
        "isDelegate".into(),
        json!(me.is_some_and(|d| rec.delegates.contains(&d))),
    );
    o.insert("pending".into(), Value::Array(rec.pending));
    o.insert(
        "aliases".into(),
        Value::Object(delegate_aliases(home, &rec.delegates, me)),
    );
    Ok(out)
}

/// `{"did:key:…": "alias"}` for the delegates this node knows a name for.
///
/// Names are display only, never identity: the chat roster is keyed by DID.
/// Our own alias comes from `config.json`; others' from what this node has
/// seen, the same order `Profile::aliases()` uses: `policies.db` (a name the
/// user gave when following) and then `node.db` (names nodes announce).
/// Every source is optional; a missing or unreadable one just yields no name.
fn delegate_aliases(home: &str, delegates: &[Did], me: Option<Did>) -> Map<String, Value> {
    use radicle::node::AliasStore as _;
    let mut out = Map::new();
    if home.is_empty() {
        return out;
    }
    let root = std::path::Path::new(home);
    let node_dir = root.join("node");
    let policies =
        radicle::node::policy::store::Store::reader(node_dir.join(radicle::node::POLICIES_DB_FILE))
            .ok();
    let db_path = node_dir.join(radicle::node::NODE_DB_FILE);
    let db = if db_path.exists() {
        radicle::node::Database::reader(db_path, Default::default()).ok()
    } else {
        None
    };
    let own = radicle::profile::Config::load(&root.join("config.json"))
        .ok()
        .map(|c| c.alias().to_string());
    for did in delegates {
        let name = if Some(*did) == me {
            own.clone()
        } else {
            None
        }
        .or_else(|| policies.as_ref().and_then(|p| p.alias(did)).map(|a| a.to_string()))
        .or_else(|| db.as_ref().and_then(|d| d.alias(did)).map(|a| a.to_string()));
        if let Some(n) = name.filter(|n| !n.trim().is_empty()) {
            out.insert(did.to_string(), Value::String(n));
        }
    }
    out
}

/// Publish this node's chat address for `rid`, signed by its Radicle key, as a
/// new identity revision.
///
/// -> `{"revision":"<id>","adopted":bool,"announced":bool[,"announceError"]}`,
///    or `{"unchanged":true}` when that address is already there.
///
/// `adopted:false` is the ordinary case with two or more delegates: the
/// revision waits for a majority to accept it, while the signed entry already
/// counts for every client that has fetched it.
pub fn publish_address(home: &str, socket: &str, rid: &str, chat: &str, now_ms: i64) -> String {
    let chat = chat.trim();
    if clean_value(Some(&json!(chat))).is_none() {
        return error("a chat address must be a non-empty single line");
    }
    update_payload(
        home,
        socket,
        rid,
        now_ms,
        "Publish Logos Chat address",
        |v, me, signer| {
            if v.members.get(me).is_some_and(|(have, _)| have == chat) {
                return Ok(false);
            }
            let entry = {
                let sig = sign_hex(signer, &address_statement(rid, me, chat, now_ms))?;
                json!({ "chat": chat, "at": now_ms, "sig": sig })
            };
            v.members.insert(me.to_string(), (chat.to_string(), now_ms));
            v.raw_members.insert(me.to_string(), entry);
            Ok(true)
        },
    )
}

/// Record `convo_id` as this repository's maintainers group.
///
/// Refuses to replace a group that is already recorded (current or pending)
/// unless `replace` is set: the record is what every client joins, and
/// overwriting it silently is how two groups would come to exist.
pub fn record_group(
    home: &str,
    socket: &str,
    rid: &str,
    convo_id: &str,
    now_ms: i64,
    replace: bool,
) -> String {
    let convo_id = convo_id.trim();
    if clean_value(Some(&json!(convo_id))).is_none() {
        return error("a convo id must be a non-empty single line");
    }
    update_payload(
        home,
        socket,
        rid,
        now_ms,
        "Record Logos Chat maintainers group",
        |v, me, signer| {
            if let Some((existing, _, _)) = &v.group {
                if existing == convo_id {
                    return Ok(false);
                }
                if !replace {
                    return Err(format!(
                        "a maintainers group is already recorded ({existing}); join it instead"
                    ));
                }
            }
            let sig = sign_hex(signer, &group_statement(rid, me, convo_id, now_ms))?;
            v.group = Some((convo_id.to_string(), me.to_string(), now_ms));
            v.raw_group = Some(json!({ "convo_id": convo_id, "by": me, "at": now_ms, "sig": sig }));
            Ok(true)
        },
    )
}

/// Accept another delegate's pending revision — only one that changes nothing
/// but the chat payload, and only when every chat entry in it verifies.
///
/// -> `{"revision","adopted":bool,"announced":bool[,"announceError"]}`
pub fn accept_revision(home: &str, socket: &str, rid: &str, revision: &str, now_ms: i64) -> String {
    let inner = || -> Result<Value, String> {
        let storage = open_storage(home)?;
        let id = parse_rid(rid)?;
        let repo = storage
            .repository(id)
            .map_err(|e| format!("repository {rid} not found in local storage: {e}"))?;
        let signer = crate::cobwrite::signer(home)?;
        let rev_id = radicle::git::Oid::from_str(revision)
            .map_err(|e| format!("invalid revision id '{revision}': {e}"))?;
        let mut identity = Identity::load_mut(&repo, &signer)
            .map_err(|e| format!("could not open the identity of {rid}: {e}"))?;
        let rev = identity
            .revision(&rev_id)
            .ok_or_else(|| format!("no revision {revision} in {rid}"))?
            .clone();
        if !rev.is_active() {
            return Err(format!(
                "revision {revision} is no longer waiting for acceptance"
            ));
        }
        if !chat_only(&identity, &rev) {
            return Err(format!(
                "revision {revision} changes more than the chat record; review it with `rad id show {revision}`"
            ));
        }
        let delegates: Vec<Did> = identity.doc().delegates().iter().copied().collect();
        let v = verify_payload(
            chat_payload_of(&rev.doc).as_ref(),
            rid,
            &delegates,
            now_ms,
            &BTreeMap::new(),
        );
        if let Some((what, why)) = v.rejected.first() {
            return Err(format!(
                "not accepting {revision}: its entry for {what} fails ({why})"
            ));
        }
        // A delegate cannot accept a sibling of a revision they already
        // accepted — their own pending proposal counts. When the revision
        // being accepted already carries this delegate's chat entry (it was
        // built on the merged record, as `update_payload` builds them), the
        // own proposal adds nothing, so it is withdrawn rather than left to
        // deadlock the two.
        let me = Did::from(*radicle::crypto::Signer::public_key(&signer));
        let mine: Vec<_> = identity
            .revisions()
            .filter(|r| {
                r.is_active() && r.id != rev_id && r.parent == rev.parent && *r.author.id() == me
            })
            .map(|r| (r.id, chat_payload_of(&r.doc)))
            .collect();
        for (own, own_payload) in mine {
            let own_entry = verify_payload(
                own_payload.as_ref(),
                rid,
                &delegates,
                now_ms,
                &BTreeMap::new(),
            )
            .members
            .remove(&me.to_string());
            let carried =
                own_entry.is_none() || v.members.get(&me.to_string()) == own_entry.as_ref();
            if carried {
                identity
                    .redact(own)
                    .map_err(|e| format!("could not withdraw your pending revision {own}: {e}"))?;
            }
        }
        identity.accept(&rev_id).map_err(|e| match e {
            radicle::cob::identity::Error::Apply(
                radicle::cob::identity::ApplyError::SiblingAccepted { revision: mine },
            ) => format!(
                "you already have a pending identity revision ({mine}) on the same document; \
                 it and {revision} cannot both be accepted by you"
            ),
            e => format!("could not accept {revision}: {e}"),
        })?;
        let adopted = identity.current().id == rev_id;
        if adopted {
            repo.set_identity_head().map_err(|e| {
                format!("revision {revision} adopted, but rad/id did not move: {e}")
            })?;
        }
        Ok(json!({ "revision": revision, "adopted": adopted }))
    };
    finish_write(home, socket, rid, inner())
}

/// Propose the next revision: the merged, verified chat record (current
/// document plus pending revisions) with `edit` applied.
///
/// This node's own still-active revisions on the same parent are redacted
/// first. Radicle refuses a delegate's second proposal while their first is
/// pending (`SiblingAccepted`), and the new one carries every entry the old
/// one had, because it is built on the merged record.
fn update_payload(
    home: &str,
    socket: &str,
    rid: &str,
    now_ms: i64,
    title: &str,
    edit: impl FnOnce(&mut Verdict, &str, &radicle::profile::Signer) -> Result<bool, String>,
) -> String {
    let inner = || -> Result<Value, String> {
        let storage = open_storage(home)?;
        let id = parse_rid(rid)?;
        let repo = storage
            .repository(id)
            .map_err(|e| format!("repository {rid} not found in local storage: {e}"))?;
        let signer = crate::cobwrite::signer(home)?;
        let me = Did::from(*radicle::crypto::Signer::public_key(&signer));

        let mut identity = Identity::load_mut(&repo, &signer)
            .map_err(|e| format!("could not open the identity of {rid}: {e}"))?;
        if !identity.doc().is_delegate(&me) {
            return Err(format!(
                "only a delegate of {rid} can change its chat record, and {me} is not one"
            ));
        }
        let rec = read_record(&identity, rid, Some(me), now_ms, &BTreeMap::new());
        let mut verdict = rec.verdict;
        if !edit(&mut verdict, &me.to_string(), &signer)? {
            return Ok(json!({ "unchanged": true }));
        }
        let next = payload_from(&verdict, chat_payload_of(&rec.doc).as_ref());
        let doc = rec
            .doc
            .clone()
            .with_edits(|raw| {
                raw.payload.insert(payload_id(), Payload::from(next));
            })
            .map_err(|e| format!("the edited identity document is invalid: {e}"))?;

        let current = identity.current().id;
        let mine: Vec<_> = identity
            .revisions()
            .filter(|r| r.is_active() && r.parent == Some(current) && *r.author.id() == me)
            .map(|r| r.id)
            .collect();
        for r in mine {
            identity.redact(r).map_err(|e| {
                format!("could not withdraw your earlier pending revision {r}: {e}")
            })?;
        }

        let title = radicle::cob::Title::new(title).map_err(|e| e.to_string())?;
        let revision = identity
            .update(title, "", &doc)
            .map_err(|e| format!("could not propose the identity revision: {e}"))?;
        let adopted = identity.current().id == revision;
        if adopted {
            // `rad/id` is what `rad` and the seed API resolve the document
            // through; the COB moving alone leaves it behind.
            repo.set_identity_head().map_err(|e| {
                format!("revision {revision} adopted, but rad/id did not move: {e}")
            })?;
        }
        Ok(json!({ "revision": revision.to_string(), "adopted": adopted }))
    };
    finish_write(home, socket, rid, inner())
}

/// Announce a write that landed, or turn its failure into the error shape.
fn finish_write(home: &str, socket: &str, rid: &str, r: Result<Value, String>) -> String {
    match r {
        Ok(v) if v.get("unchanged").is_some() => v.to_string(),
        Ok(mut v) => {
            let announce_error = crate::cobwrite::announce(home, socket, rid);
            let o = v.as_object_mut().expect("writes build an object");
            o.insert("announced".into(), json!(announce_error.is_none()));
            if let Some(e) = announce_error {
                o.insert("announceError".into(), json!(e));
            }
            v.to_string()
        }
        Err(e) => error(e),
    }
}
