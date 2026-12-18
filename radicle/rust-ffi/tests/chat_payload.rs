//! The `xyz.logos.chat` identity-document payload: what a client accepts as a
//! delegate's chat address or as the maintainers' group, and what it refuses.
//!
//! Two layers:
//!
//! - `verify_payload` table cases, with keys made from fixed seeds and no
//!   storage at all. Every refusal case is built from a *valid* entry with one
//!   thing changed, so a case that passes for the wrong reason (say, because
//!   the base entry never verified) is caught by `a_valid_statement_verifies`.
//! - writes through a real profile and repository: publish, record, read back
//!   through `get_chat_record`, the same function the C++ side calls.

mod fixture;

use std::collections::BTreeMap;

use fixture::{init_profile, init_repo, parse};
use radicle::crypto::{Seed, SigningKey};
use radicle::identity::Did;
use radicle_local_ffi::chatdoc::{
    address_statement, group_statement, sign_hex, verify_payload, MAX_FUTURE_SKEW_MS,
};
use serde_json::{json, Value};

const RID: &str = "rad:z3gqcJUoA1n9HaHKufZs5FCSGazv5";
const OTHER_RID: &str = "rad:z4V1sjrXqjvFdnCUbxPFqd5p4DtH5";
const NOW: i64 = 1_766_000_000_000;

fn key(n: u8) -> (SigningKey, Did) {
    let sk = SigningKey::from_seed(Seed::new([n; 32]));
    let did = Did::from(*radicle::crypto::Signer::public_key(&sk));
    (sk, did)
}

fn address_entry(sk: &SigningKey, did: &Did, rid: &str, chat: &str, at: i64) -> Value {
    let sig = sign_hex(sk, &address_statement(rid, &did.to_string(), chat, at)).unwrap();
    json!({ "chat": chat, "at": at, "sig": sig })
}

fn group_entry(sk: &SigningKey, did: &Did, rid: &str, convo: &str, at: i64) -> Value {
    let sig = sign_hex(sk, &group_statement(rid, &did.to_string(), convo, at)).unwrap();
    json!({ "convo_id": convo, "by": did.to_string(), "at": at, "sig": sig })
}

fn payload(addresses: Vec<(&Did, Value)>, group: Option<Value>) -> Value {
    let mut a = serde_json::Map::new();
    for (did, entry) in addresses {
        a.insert(did.to_string(), entry);
    }
    let mut p = json!({ "v": 1, "addresses": a });
    if let Some(g) = group {
        p["group"] = g;
    }
    p
}

fn no_seen() -> BTreeMap<String, i64> {
    BTreeMap::new()
}

#[test]
fn a_valid_statement_verifies() {
    let (sk, alice) = key(1);
    let p = payload(
        vec![(&alice, address_entry(&sk, &alice, RID, "addr-alice", NOW))],
        Some(group_entry(&sk, &alice, RID, "convo-1", NOW)),
    );
    let v = verify_payload(Some(&p), RID, &[alice], NOW, &no_seen());
    assert!(v.rejected.is_empty(), "{:?}", v.rejected);
    assert_eq!(
        v.members.get(&alice.to_string()),
        Some(&("addr-alice".to_string(), NOW))
    );
    assert_eq!(
        v.group,
        Some(("convo-1".to_string(), alice.to_string(), NOW))
    );
}

/// One row: a payload built from valid parts with one thing wrong, and the
/// DID/"group"/"payload" that must be refused for it.
struct Case {
    name: &'static str,
    payload: Value,
    delegates: Vec<Did>,
    seen: BTreeMap<String, i64>,
    refused: &'static str, // "alice", "group" or "payload"
    reason_contains: &'static str,
}

#[test]
fn forged_stale_foreign_and_non_delegate_statements_are_refused() {
    let (alice_sk, alice) = key(1);
    let (bob_sk, bob) = key(2);
    let (mallory_sk, mallory) = key(3);
    let good = |at| address_entry(&alice_sk, &alice, RID, "addr-alice", at);

    let mut tampered = good(NOW);
    tampered["chat"] = json!("addr-mallory");

    let cases = vec![
        Case {
            name: "address changed after signing (forged)",
            payload: payload(vec![(&alice, tampered)], None),
            delegates: vec![alice],
            seen: no_seen(),
            refused: "alice",
            reason_contains: "signature",
        },
        Case {
            name: "signed by another key under alice's DID (forged)",
            payload: payload(
                vec![(&alice, {
                    let mut e = address_entry(&mallory_sk, &mallory, RID, "addr-alice", NOW);
                    // re-sign alice's statement text with mallory's key
                    e["sig"] = json!(sign_hex(
                        &mallory_sk,
                        &address_statement(RID, &alice.to_string(), "addr-alice", NOW)
                    )
                    .unwrap());
                    e
                })],
                None,
            ),
            delegates: vec![alice],
            seen: no_seen(),
            refused: "alice",
            reason_contains: "signature",
        },
        Case {
            name: "signature is not hex",
            payload: payload(
                vec![(&alice, {
                    let mut e = good(NOW);
                    e["sig"] = json!("zz");
                    e
                })],
                None,
            ),
            delegates: vec![alice],
            seen: no_seen(),
            refused: "alice",
            reason_contains: "signature",
        },
        Case {
            name: "statement signed for another repository (replayed)",
            payload: payload(
                vec![(
                    &alice,
                    address_entry(&alice_sk, &alice, OTHER_RID, "addr-alice", NOW),
                )],
                None,
            ),
            delegates: vec![alice],
            seen: no_seen(),
            refused: "alice",
            reason_contains: "signature",
        },
        Case {
            name: "valid signature, but not a delegate",
            payload: payload(
                vec![(
                    &mallory,
                    address_entry(&mallory_sk, &mallory, RID, "addr-m", NOW),
                )],
                None,
            ),
            delegates: vec![alice, bob],
            seen: no_seen(),
            refused: "mallory",
            reason_contains: "not a delegate",
        },
        Case {
            name: "older than the statement already accepted (stale / rollback)",
            payload: payload(vec![(&alice, good(NOW - 1))], None),
            delegates: vec![alice],
            seen: BTreeMap::from([(alice.to_string(), NOW)]),
            refused: "alice",
            reason_contains: "stale",
        },
        Case {
            name: "dated beyond the allowed clock skew",
            payload: payload(vec![(&alice, good(NOW + MAX_FUTURE_SKEW_MS + 1))], None),
            delegates: vec![alice],
            seen: no_seen(),
            refused: "alice",
            reason_contains: "future",
        },
        Case {
            name: "missing fields",
            payload: payload(vec![(&alice, json!({ "chat": "x" }))], None),
            delegates: vec![alice],
            seen: no_seen(),
            refused: "alice",
            reason_contains: "malformed",
        },
        Case {
            name: "control character in the address",
            payload: payload(
                vec![(&alice, address_entry(&alice_sk, &alice, RID, "a\nb", NOW))],
                None,
            ),
            delegates: vec![alice],
            seen: no_seen(),
            refused: "alice",
            reason_contains: "malformed",
        },
        Case {
            name: "group recorded by a non-delegate",
            payload: payload(
                vec![],
                Some(group_entry(&mallory_sk, &mallory, RID, "c", NOW)),
            ),
            delegates: vec![alice],
            seen: no_seen(),
            refused: "group",
            reason_contains: "not a delegate",
        },
        Case {
            name: "group id changed after signing (forged)",
            payload: payload(vec![], {
                let mut g = group_entry(&alice_sk, &alice, RID, "c-real", NOW);
                g["convo_id"] = json!("c-evil");
                Some(g)
            }),
            delegates: vec![alice],
            seen: no_seen(),
            refused: "group",
            reason_contains: "signature",
        },
        Case {
            name: "an address statement replayed as the group record",
            payload: payload(vec![], {
                // alice's signature over her *address* statement, dressed as a group
                let e = address_entry(&alice_sk, &alice, RID, "c", NOW);
                Some(json!({"convo_id":"c","by":alice.to_string(),"at":NOW,"sig":e["sig"]}))
            }),
            delegates: vec![alice],
            seen: no_seen(),
            refused: "group",
            reason_contains: "signature",
        },
        Case {
            name: "group record older than one already accepted",
            payload: payload(
                vec![],
                Some(group_entry(&alice_sk, &alice, RID, "c", NOW - 5)),
            ),
            delegates: vec![alice],
            seen: BTreeMap::from([("group".to_string(), NOW)]),
            refused: "group",
            reason_contains: "stale",
        },
        Case {
            name: "unknown payload version",
            payload: json!({ "v": 2, "addresses": {} }),
            delegates: vec![alice],
            seen: no_seen(),
            refused: "payload",
            reason_contains: "version",
        },
    ];

    let label = |who: &str| match who {
        "alice" => alice.to_string(),
        "mallory" => mallory.to_string(),
        other => other.to_string(),
    };
    for c in cases {
        let v = verify_payload(Some(&c.payload), RID, &c.delegates, NOW, &c.seen);
        let want = label(c.refused);
        let hit = v.rejected.iter().find(|(what, _)| *what == want);
        assert!(
            hit.is_some_and(|(_, why)| why.contains(c.reason_contains)),
            "{}: expected {want} refused with '{}', got {:?}",
            c.name,
            c.reason_contains,
            v.rejected
        );
        assert!(
            !v.members.contains_key(&want),
            "{}: a refused entry still reached members",
            c.name
        );
        if c.refused == "group" || c.refused == "payload" {
            assert!(v.group.is_none(), "{}: refused group still set", c.name);
        }
    }
    // bob is unused except as a second delegate; keep the binding honest.
    let _ = bob_sk;
}

#[test]
fn one_bad_entry_does_not_hide_the_good_ones() {
    let (alice_sk, alice) = key(1);
    let (bob_sk, bob) = key(2);
    let mut forged = address_entry(&bob_sk, &bob, RID, "addr-bob", NOW);
    forged["chat"] = json!("addr-evil");
    let p = payload(
        vec![
            (
                &alice,
                address_entry(&alice_sk, &alice, RID, "addr-alice", NOW),
            ),
            (&bob, forged),
        ],
        None,
    );
    let v = verify_payload(Some(&p), RID, &[alice, bob], NOW, &no_seen());
    assert_eq!(v.members.len(), 1);
    assert!(v.members.contains_key(&alice.to_string()));
    assert_eq!(v.rejected.len(), 1);
}

#[test]
fn a_newer_statement_than_the_high_water_mark_is_accepted() {
    let (sk, alice) = key(1);
    let p = payload(
        vec![(&alice, address_entry(&sk, &alice, RID, "new", NOW))],
        None,
    );
    let seen = BTreeMap::from([(alice.to_string(), NOW - 1000)]);
    let v = verify_payload(Some(&p), RID, &[alice], NOW, &seen);
    assert_eq!(v.members[&alice.to_string()].0, "new");
}

#[test]
fn no_payload_is_an_empty_verdict_not_an_error() {
    let (_, alice) = key(1);
    let v = verify_payload(None, RID, &[alice], NOW, &no_seen());
    assert!(v.members.is_empty() && v.group.is_none() && v.rejected.is_empty());
}

// ---------------------------------------------------------------------------
// Through storage: the write is a real identity revision, read back fresh.
// ---------------------------------------------------------------------------

const NO_NODE: &str = "";

#[test]
fn a_published_address_and_group_read_back_verified() {
    let f = init_profile("chat-publish");
    let (rid, _) = init_repo(&f, "chat-repo", "chat");
    let home = f.home();

    let before = parse(&radicle_local_ffi::chatdoc::get_chat_record(
        &home, &rid, NOW, "{}",
    ));
    assert_eq!(before["isDelegate"], json!(true), "{before}");
    assert_eq!(before["members"], json!([]));
    assert_eq!(before["group"], Value::Null);

    let r = parse(&radicle_local_ffi::chatdoc::publish_address(
        &home, NO_NODE, &rid, "addr-me", NOW,
    ));
    assert!(r.get("error").is_none(), "{r}");
    assert_eq!(
        r["adopted"],
        json!(true),
        "a sole delegate's revision is adopted: {r}"
    );
    assert_eq!(r["announced"], json!(false), "no node in the fixture: {r}");

    let g = parse(&radicle_local_ffi::chatdoc::record_group(
        &home,
        NO_NODE,
        &rid,
        "convo-xyz",
        NOW + 1,
        false,
    ));
    assert!(g.get("error").is_none(), "{g}");

    let after = parse(&radicle_local_ffi::chatdoc::get_chat_record(
        &home,
        &rid,
        NOW + 2,
        "{}",
    ));
    assert_eq!(after["rejected"], json!([]), "{after}");
    let me = after["self"].as_str().unwrap().to_string();
    assert_eq!(
        after["members"],
        json!([{ "did": me, "chat": "addr-me", "at": NOW }])
    );
    assert_eq!(after["group"]["convoId"], json!("convo-xyz"));
    assert_eq!(after["group"]["by"], json!(me));
    // Our own name comes from config.json, keyed by our DID.
    assert_eq!(after["aliases"][&me], json!("tester"), "{after}");

    // The project payload survived the edit untouched.
    let repo = parse(&radicle_local_ffi::local::get_repo(&home, &rid));
    assert_eq!(
        repo["payloads"]["xyz.radicle.project"]["data"]["name"],
        json!("chat-repo"),
        "{repo}"
    );
}

#[test]
fn republishing_the_same_address_writes_nothing() {
    let f = init_profile("chat-republish");
    let (rid, _) = init_repo(&f, "chat-repo2", "chat");
    let home = f.home();
    let first = parse(&radicle_local_ffi::chatdoc::publish_address(
        &home, NO_NODE, &rid, "addr", NOW,
    ));
    assert!(first.get("revision").is_some(), "{first}");
    let again = parse(&radicle_local_ffi::chatdoc::publish_address(
        &home,
        NO_NODE,
        &rid,
        "addr",
        NOW + 5,
    ));
    assert_eq!(again["unchanged"], json!(true), "{again}");
}

#[test]
fn a_recorded_group_is_not_replaced_without_asking() {
    let f = init_profile("chat-group-replace");
    let (rid, _) = init_repo(&f, "chat-repo3", "chat");
    let home = f.home();
    let ok = parse(&radicle_local_ffi::chatdoc::record_group(
        &home, NO_NODE, &rid, "first", NOW, false,
    ));
    assert!(ok.get("error").is_none(), "{ok}");

    let refused = parse(&radicle_local_ffi::chatdoc::record_group(
        &home,
        NO_NODE,
        &rid,
        "second",
        NOW + 1,
        false,
    ));
    assert!(
        refused["error"]
            .as_str()
            .unwrap_or("")
            .contains("already recorded"),
        "{refused}"
    );

    let replaced = parse(&radicle_local_ffi::chatdoc::record_group(
        &home,
        NO_NODE,
        &rid,
        "second",
        NOW + 2,
        true,
    ));
    assert!(replaced.get("error").is_none(), "{replaced}");
    let rec = parse(&radicle_local_ffi::chatdoc::get_chat_record(
        &home,
        &rid,
        NOW + 3,
        "{}",
    ));
    assert_eq!(rec["group"]["convoId"], json!("second"));
}

#[test]
fn an_empty_address_is_refused_before_anything_is_opened() {
    let r = parse(&radicle_local_ffi::chatdoc::publish_address(
        "/nonexistent-home",
        NO_NODE,
        RID,
        "  ",
        NOW,
    ));
    assert!(r["error"].as_str().unwrap().contains("non-empty"), "{r}");
}

// ---------------------------------------------------------------------------
// Two delegates, two homes: what each sees of the other's entry once the
// other's refs are in its storage (which is what a Radicle fetch does).
// ---------------------------------------------------------------------------

/// Copy one node's namespace of `rid` from `from`'s storage into `to`'s, the
/// part of a Radicle fetch these tests need, without a network.
fn fetch_namespace(from: &fixture::Fixture, to: &fixture::Fixture, rid: &str) {
    let id = radicle::identity::RepoId::from_urn(rid).unwrap();
    let src = from.profile.storage.path().join(id.canonical());
    let dst = git2::Repository::open_bare(to.profile.storage.path().join(id.canonical()))
        .expect("destination repo");
    let nid = from.profile.public_key;
    let spec = format!("+refs/namespaces/{nid}/*:refs/namespaces/{nid}/*");
    let mut remote = dst
        .remote_anonymous(&src.display().to_string())
        .expect("anonymous remote");
    remote
        .fetch(&[spec.as_str()], None, None)
        .expect("fetch namespace");
}

/// A repository in A's storage with A and B as delegates (threshold 1), and a
/// copy of it in B's storage.
fn two_delegates(name: &str) -> (fixture::Fixture, fixture::Fixture, String) {
    use radicle::cob::identity::Identity;
    let a = init_profile(&format!("{name}-a"));
    let b = fixture::init_profile_seeded(&format!("{name}-b"), [9u8; 32]);
    let (rid, _) = init_repo(&a, name, "two delegates");
    let id = radicle::identity::RepoId::from_urn(&rid).unwrap();
    {
        let repo = a.profile.storage.repository(id).unwrap();
        let signer = a.profile.signer().unwrap();
        let mut ident = Identity::load_mut(&repo, &signer).unwrap();
        let doc = ident
            .doc()
            .clone()
            .with_edits(|raw| raw.delegate(Did::from(b.profile.public_key)))
            .unwrap();
        ident
            .update("Add B".parse().unwrap(), "", &doc)
            .expect("add delegate");
        use radicle::storage::WriteRepository as _;
        repo.set_identity_head().unwrap();
    }
    let src = a.profile.storage.path().join(id.canonical());
    let dst = b.profile.storage.path().join(id.canonical());
    copy_dir(&src, &dst);
    (a, b, rid)
}

fn copy_dir(src: &std::path::Path, dst: &std::path::Path) {
    std::fs::create_dir_all(dst).unwrap();
    for e in std::fs::read_dir(src).unwrap() {
        let e = e.unwrap();
        let to = dst.join(e.file_name());
        if e.file_type().unwrap().is_dir() {
            copy_dir(&e.path(), &to);
        } else {
            std::fs::copy(e.path(), to).unwrap();
        }
    }
}

use radicle::storage::ReadStorage as _;

#[test]
fn each_delegate_sees_the_others_address_after_a_fetch() {
    let (a, b, rid) = two_delegates("chat-two");
    let (ha, hb) = (a.home(), b.home());
    let adid = Did::from(a.profile.public_key).to_string();
    let bdid = Did::from(b.profile.public_key).to_string();

    let rb = parse(&radicle_local_ffi::chatdoc::get_chat_record(
        &hb, &rid, NOW, "{}",
    ));
    assert_eq!(
        rb["isDelegate"],
        json!(true),
        "B is a delegate on its copy: {rb}"
    );
    assert_eq!(rb["majority"], json!(2), "{rb}");

    // With two delegates an identity revision needs both: B's stays pending.
    let pb = parse(&radicle_local_ffi::chatdoc::publish_address(
        &hb, NO_NODE, &rid, "addr-b", NOW,
    ));
    assert_eq!(pb["adopted"], json!(false), "{pb}");
    let b_rev = pb["revision"].as_str().unwrap().to_string();

    // Before A has B's refs, A cannot know.
    let ra = parse(&radicle_local_ffi::chatdoc::get_chat_record(
        &ha, &rid, NOW, "{}",
    ));
    assert_eq!(ra["members"], json!([]), "{ra}");

    // After a fetch, B's signed entry counts although the revision is pending.
    fetch_namespace(&b, &a, &rid);
    let ra = parse(&radicle_local_ffi::chatdoc::get_chat_record(
        &ha, &rid, NOW, "{}",
    ));
    assert_eq!(
        ra["members"],
        json!([{ "did": bdid, "chat": "addr-b", "at": NOW }]),
        "A reads B's signed address from the pending revision: {ra}"
    );
    let pending = ra["pending"].as_array().unwrap();
    assert_eq!(pending.len(), 1, "{ra}");
    assert_eq!(pending[0]["revision"], json!(b_rev));
    assert_eq!(pending[0]["chatOnly"], json!(true));
    assert_eq!(pending[0]["mine"], json!(false));

    // A publishes too: its revision carries B's entry forward, so B loses
    // nothing whichever of the two is accepted.
    let pa = parse(&radicle_local_ffi::chatdoc::publish_address(
        &ha,
        NO_NODE,
        &rid,
        "addr-a",
        NOW + 1,
    ));
    assert_eq!(pa["adopted"], json!(false), "{pa}");
    let a_rev = pa["revision"].as_str().unwrap().to_string();
    fetch_namespace(&a, &b, &rid);
    let rb = parse(&radicle_local_ffi::chatdoc::get_chat_record(
        &hb,
        &rid,
        NOW + 2,
        "{}",
    ));
    let chats: Vec<&str> = rb["members"]
        .as_array()
        .unwrap()
        .iter()
        .map(|m| m["chat"].as_str().unwrap())
        .collect();
    assert_eq!(chats.len(), 2, "{rb}");
    assert!(
        chats.contains(&"addr-a") && chats.contains(&"addr-b"),
        "{rb}"
    );

    // B accepts A's revision. B's own pending revision is its sibling, which
    // Radicle would refuse (SiblingAccepted); A's carries B's entry forward,
    // so B's is withdrawn and A's adopted with both addresses in it.
    let acc = parse(&radicle_local_ffi::chatdoc::accept_revision(
        &hb,
        NO_NODE,
        &rid,
        &a_rev,
        NOW + 3,
    ));
    assert_eq!(acc["adopted"], json!(true), "{acc}");
    let rb = parse(&radicle_local_ffi::chatdoc::get_chat_record(
        &hb,
        &rid,
        NOW + 4,
        "{}",
    ));
    assert_eq!(rb["pending"], json!([]), "{rb}");
    let got: BTreeMap<String, String> = rb["members"]
        .as_array()
        .unwrap()
        .iter()
        .map(|m| {
            (
                m["did"].as_str().unwrap().into(),
                m["chat"].as_str().unwrap().into(),
            )
        })
        .collect();
    assert_eq!(got.get(&adid).map(String::as_str), Some("addr-a"), "{rb}");
    assert_eq!(got.get(&bdid).map(String::as_str), Some("addr-b"), "{rb}");
}

#[test]
fn accepting_is_refused_when_the_revision_would_drop_my_own_pending_entry() {
    let (a, b, rid) = two_delegates("chat-sibling");
    let (ha, hb) = (a.home(), b.home());
    // Both publish before seeing each other: neither revision carries the
    // other's entry.
    let pa = parse(&radicle_local_ffi::chatdoc::publish_address(
        &ha, NO_NODE, &rid, "addr-a", NOW,
    ));
    let pb = parse(&radicle_local_ffi::chatdoc::publish_address(
        &hb, NO_NODE, &rid, "addr-b", NOW,
    ));
    assert!(pa.get("revision").is_some() && pb.get("revision").is_some());
    fetch_namespace(&b, &a, &rid);
    let r = parse(&radicle_local_ffi::chatdoc::accept_revision(
        &ha,
        NO_NODE,
        &rid,
        pb["revision"].as_str().unwrap(),
        NOW + 1,
    ));
    assert!(
        r["error"]
            .as_str()
            .unwrap_or("")
            .contains("pending identity revision"),
        "A's own entry would be lost, so A is told rather than its entry dropped: {r}"
    );
}

#[test]
fn a_delegate_accepts_a_chat_only_revision_and_it_is_adopted() {
    let (a, b, rid) = two_delegates("chat-accept");
    let (ha, hb) = (a.home(), b.home());
    let pb = parse(&radicle_local_ffi::chatdoc::publish_address(
        &hb, NO_NODE, &rid, "addr-b", NOW,
    ));
    fetch_namespace(&b, &a, &rid);
    let acc = parse(&radicle_local_ffi::chatdoc::accept_revision(
        &ha,
        NO_NODE,
        &rid,
        pb["revision"].as_str().unwrap(),
        NOW + 1,
    ));
    assert_eq!(acc["adopted"], json!(true), "{acc}");
    let ra = parse(&radicle_local_ffi::chatdoc::get_chat_record(
        &ha,
        &rid,
        NOW + 2,
        "{}",
    ));
    assert_eq!(ra["pending"], json!([]), "nothing left pending: {ra}");
    assert_eq!(ra["members"][0]["chat"], json!("addr-b"), "{ra}");
}

#[test]
fn a_revision_that_changes_more_than_the_chat_record_is_not_accepted() {
    use radicle::cob::identity::Identity;
    let (a, b, rid) = two_delegates("chat-not-only");
    let id = radicle::identity::RepoId::from_urn(&rid).unwrap();
    // B proposes a revision that also changes the threshold.
    let rev = {
        let repo = b.profile.storage.repository(id).unwrap();
        let signer = b.profile.signer().unwrap();
        let mut ident = Identity::load_mut(&repo, &signer).unwrap();
        let doc = ident
            .doc()
            .clone()
            .with_edits(|raw| raw.threshold = 2)
            .unwrap();
        ident.update("sneaky".parse().unwrap(), "", &doc).unwrap()
    };
    fetch_namespace(&b, &a, &rid);
    let r = parse(&radicle_local_ffi::chatdoc::accept_revision(
        &a.home(),
        NO_NODE,
        &rid,
        &rev.to_string(),
        NOW,
    ));
    assert!(
        r["error"]
            .as_str()
            .unwrap_or("")
            .contains("more than the chat record"),
        "{r}"
    );
}

/// Not a test: writes two Radicle homes (A and B, both delegates of one
/// repository) to `$CHAT_LIVE_FIXTURE/{a,b}` and the RID to
/// `$CHAT_LIVE_FIXTURE/rid`, for the headless two-instance chat run.
/// `cargo test --test chat_payload -- --ignored live_fixture`
#[test]
#[ignore]
fn live_fixture() {
    let Ok(out) = std::env::var("CHAT_LIVE_FIXTURE") else {
        return;
    };
    let out = std::path::PathBuf::from(out);
    let (a, b, rid) = two_delegates("chat-live");
    copy_dir(std::path::Path::new(&a.home()), &out.join("a"));
    copy_dir(std::path::Path::new(&b.home()), &out.join("b"));
    std::fs::write(out.join("rid"), &rid).unwrap();
    std::fs::write(
        out.join("dids"),
        format!(
            "{}\n{}\n",
            Did::from(a.profile.public_key),
            Did::from(b.profile.public_key)
        ),
    )
    .unwrap();
}
