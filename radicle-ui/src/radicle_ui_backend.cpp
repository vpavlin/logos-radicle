#include "radicle_ui_backend.h"

// Generated from metadata.json#dependencies — gives modules().radicle, a
// Qt-typed wrapper around the core module's API.
#include "logos_sdk.h"

// Every method below is a one-line forward to the core module. That is the
// whole point of this class: the view process holds no Radicle logic, so there
// is exactly one place (the core module) where endpoint shapes, SHA
// resolution and error handling are defined.

// --- source-neutral --------------------------------------------------------

QString RadicleUiBackend::getCapabilities()
{
    return modules().radicle.getCapabilities();
}

QString RadicleUiBackend::listKnownSeeds()
{
    return modules().radicle.listKnownSeeds();
}

QString RadicleUiBackend::setRemoteSeed(QString seedUrl)
{
    const QString result = modules().radicle.setRemoteSeed(seedUrl);
    // Switching seeds changes what the module can reach, so refresh the
    // auto-synced capabilities alongside it.
    setCapabilities(modules().radicle.getCapabilities());
    return result;
}

QString RadicleUiBackend::getSettings()
{
    return modules().radicle.getSettings();
}

QString RadicleUiBackend::setSetting(QString key, QString value)
{
    const QString result = modules().radicle.setSetting(key, value);
    // Unlike a comment or an issue, a settings write CAN change what the
    // module can do: switching mode repoints it at a different Radicle home
    // (or none), which moves localAvailable, canWriteLocal, the NID and the
    // resolved paths all at once. Refreshing here is what keeps the source
    // toggle and the identity display from showing the previous mode's
    // answers — the specific confusion this milestone exists to prevent.
    setCapabilities(modules().radicle.getCapabilities());
    return result;
}

QString RadicleUiBackend::getEmbeddedIdentity()
{
    // A plain read. Nothing changes, so nothing is refreshed.
    return modules().radicle.getEmbeddedIdentity();
}

QString RadicleUiBackend::createEmbeddedIdentity(QString alias, QString passphrase)
{
    const QString result = modules().radicle.createEmbeddedIdentity(alias, passphrase);
    // Refreshed for the same reason `setSetting` is, and it is not optional
    // here: in Embedded mode this call takes the module from "no identity" to
    // "an identity", which moves `localAvailable`, `canWriteLocal` and `nodeId`
    // together. Without the refresh the wizard would report success while every
    // screen bound to capabilities went on showing a module with no node —
    // reading, to a user, as a wizard that did nothing.
    setCapabilities(modules().radicle.getCapabilities());
    return result;
}

QString RadicleUiBackend::startNode(QString passphrase)
{
    const QString result = modules().radicle.startNode(passphrase);
    // A running node moves `localNodeRunning`, which is what a view reads to
    // say whether this machine can reach the network at all. Refreshed for the
    // same reason the two above are.
    //
    // Note the core module ALSO emits `localAvailabilityChanged` on a successful
    // start, so a view gets the new capabilities whether it is watching the
    // signal or reading this reply. That is deliberate rather than redundant:
    // the signal reaches screens that did not make the call, and this keeps the
    // auto-synced property correct for the one that did without it having to
    // wait for a round trip it already made.
    setCapabilities(modules().radicle.getCapabilities());
    return result;
}

QString RadicleUiBackend::stopNode()
{
    const QString result = modules().radicle.stopNode();
    setCapabilities(modules().radicle.getCapabilities());
    return result;
}

QString RadicleUiBackend::getNodeStatus()
{
    // A plain read, and the one a view polls while a node is starting or
    // stopping. Deliberately does NOT refresh capabilities: this is called
    // repeatedly, and doing a full capability probe — which stats a profile,
    // connects to a socket and spawns `git --version` — on every poll would make
    // watching a node start cost more than starting it.
    return modules().radicle.getNodeStatus();
}

QString RadicleUiBackend::getNodeConfig()
{
    // A plain read. Nothing changes, so nothing is refreshed.
    return modules().radicle.getNodeConfig();
}

QString RadicleUiBackend::setNodeConfig(QString changes)
{
    // **Deliberately does NOT refresh capabilities**, unlike every other write
    // forwarded from this file.
    //
    // A node-configuration change does not alter what the module can do: the
    // same home is resolved, the same identity is in force, the node is neither
    // more nor less available, and git is where it was. Refreshing would spawn
    // `git --version` and probe a socket to learn nothing.
    //
    // What it DOES change is whether the running node is up to date, and the
    // reply's `restartRequired` carries that — already in front of the caller,
    // without a second round trip.
    return modules().radicle.setNodeConfig(changes);
}

QString RadicleUiBackend::listSeeded()
{
    return modules().radicle.listSeeded();
}

QString RadicleUiBackend::seedRepo(QString rid, QString scope)
{
    // No refresh either, for the same reason: a seeding policy changes what the
    // node will replicate, not what this module can do. Nothing in
    // `getCapabilities()` reports seeding.
    return modules().radicle.seedRepo(rid, scope);
}

QString RadicleUiBackend::unseedRepo(QString rid)
{
    return modules().radicle.unseedRepo(rid);
}

// --- remote ----------------------------------------------------------------

QString RadicleUiBackend::remoteListRepos(QString query, int page, int perPage)
{
    return modules().radicle.remoteListRepos(query, page, perPage);
}

QString RadicleUiBackend::remoteGetRepo(QString rid)
{
    return modules().radicle.remoteGetRepo(rid);
}

QString RadicleUiBackend::remoteListBranches(QString rid)
{
    return modules().radicle.remoteListBranches(rid);
}

QString RadicleUiBackend::remoteGetTree(QString rid, QString sha, QString path)
{
    return modules().radicle.remoteGetTree(rid, sha, path);
}

QString RadicleUiBackend::remoteGetBlob(QString rid, QString sha, QString path)
{
    return modules().radicle.remoteGetBlob(rid, sha, path);
}

QString RadicleUiBackend::remoteGetReadme(QString rid, QString sha)
{
    return modules().radicle.remoteGetReadme(rid, sha);
}

QString RadicleUiBackend::remoteListCommits(QString rid, QString sha, int page, int perPage)
{
    return modules().radicle.remoteListCommits(rid, sha, page, perPage);
}

QString RadicleUiBackend::remoteGetCommit(QString rid, QString sha)
{
    return modules().radicle.remoteGetCommit(rid, sha);
}

QString RadicleUiBackend::remoteListIssues(QString rid, QString status, int page, int perPage)
{
    return modules().radicle.remoteListIssues(rid, status, page, perPage);
}

QString RadicleUiBackend::remoteGetIssue(QString rid, QString id)
{
    return modules().radicle.remoteGetIssue(rid, id);
}

QString RadicleUiBackend::remoteListPatches(QString rid, QString status, int page, int perPage)
{
    return modules().radicle.remoteListPatches(rid, status, page, perPage);
}

QString RadicleUiBackend::remoteGetPatch(QString rid, QString id)
{
    return modules().radicle.remoteGetPatch(rid, id);
}

// --- local -----------------------------------------------------------------

QString RadicleUiBackend::localListRepos(QString scope, int page, int perPage)
{
    return modules().radicle.localListRepos(scope, page, perPage);
}

QString RadicleUiBackend::localGetRepo(QString rid)
{
    return modules().radicle.localGetRepo(rid);
}

QString RadicleUiBackend::localListBranches(QString rid)
{
    return modules().radicle.localListBranches(rid);
}

QString RadicleUiBackend::localGetTree(QString rid, QString sha, QString path)
{
    return modules().radicle.localGetTree(rid, sha, path);
}

QString RadicleUiBackend::localGetBlob(QString rid, QString sha, QString path)
{
    return modules().radicle.localGetBlob(rid, sha, path);
}

QString RadicleUiBackend::localGetReadme(QString rid, QString sha)
{
    return modules().radicle.localGetReadme(rid, sha);
}

QString RadicleUiBackend::localListCommits(QString rid, QString sha, int page, int perPage)
{
    return modules().radicle.localListCommits(rid, sha, page, perPage);
}

QString RadicleUiBackend::localGetCommit(QString rid, QString sha)
{
    return modules().radicle.localGetCommit(rid, sha);
}

QString RadicleUiBackend::localListIssues(QString rid, QString status, int page, int perPage)
{
    return modules().radicle.localListIssues(rid, status, page, perPage);
}

QString RadicleUiBackend::localGetIssue(QString rid, QString id)
{
    return modules().radicle.localGetIssue(rid, id);
}

QString RadicleUiBackend::localListPatches(QString rid, QString status, int page, int perPage)
{
    return modules().radicle.localListPatches(rid, status, page, perPage);
}

QString RadicleUiBackend::localGetPatch(QString rid, QString id)
{
    return modules().radicle.localGetPatch(rid, id);
}

// --- local writes ----------------------------------------------------------

QString RadicleUiBackend::localCommentOnIssue(QString rid, QString id, QString body)
{
    // A plain forward, like every read. Deliberately does NOT refresh
    // capabilities afterwards, unlike setRemoteSeed: posting a comment does
    // not change whether this node can sign, and re-probing ssh-agent on every
    // comment would put a socket round-trip on the path of an action the user
    // is waiting on, to answer a question whose answer did not change.
    return modules().radicle.localCommentOnIssue(rid, id, body);
}

QString RadicleUiBackend::localCreateIssue(QString rid, QString title, QString description)
{
    return modules().radicle.localCreateIssue(rid, title, description);
}

// --- maintainers chat ------------------------------------------------------
// Plain forwards, like every read. The view polls chatState while the chat
// tab is visible; each poll is one pass of the core's reconcile loop.

QString RadicleUiBackend::chatState(QString rid)
{
    return modules().radicle.chatState(rid);
}

QString RadicleUiBackend::chatPublishAddress(QString rid)
{
    return modules().radicle.chatPublishAddress(rid);
}

QString RadicleUiBackend::chatAcceptRevision(QString rid, QString revision)
{
    return modules().radicle.chatAcceptRevision(rid, revision);
}

QString RadicleUiBackend::chatSend(QString rid, QString text)
{
    return modules().radicle.chatSend(rid, text);
}

// --- lifecycle -------------------------------------------------------------

void RadicleUiBackend::onContextReady()
{
    // Publish capabilities as soon as the core module is reachable so the view
    // knows on first paint whether to offer the local source at all, rather
    // than rendering a source picker and then correcting it.
    setCapabilities(modules().radicle.getCapabilities());
}
