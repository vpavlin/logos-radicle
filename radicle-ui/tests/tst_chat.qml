import QtQuick
import QtTest
import "../src/qml" as Ui

/*
 * The maintainers chat panel (ChatTab.qml) against a fake core.
 *
 * The fake is input-dependent where it matters: chatState returns the state
 * set for the rid ASKED FOR, and the message list grows with each send, so
 * "the panel re-polled after a send" and "it showed another repo's state" are
 * both distinguishable from their opposites.
 */
Item {
    id: root
    width: 900
    height: 600

    property var calls: []
    property var states: ({})
    property var sent: []
    property bool failSend: false
    property string publishError: ""

    function invoke(method, args, cb) {
        calls.push(method + ":" + args.join(","));
        if (method === "chatState") {
            var s = states[args[0]];
            if (!s) { cb({ error: "no such repo" }); return; }
            var copy = JSON.parse(JSON.stringify(s));
            copy.messages = (copy.messages || []).concat(sent.map(function (t) {
                return { fromSelf: true, content: t, timestampMs: 1, delivered: true };
            }));
            cb(copy);
            return;
        }
        if (method === "chatSend") {
            if (failSend) { cb({ error: "network down" }); return; }
            sent.push(args[1]);
            cb({ sent: true });
            return;
        }
        if (method === "chatPublishAddress") {
            if (publishError !== "") { cb({ error: publishError }); return; }
            states[args[0]] = { state: "ready", members: [], messages: [] };
            cb({ revision: "r1" });
            return;
        }
        if (method === "chatAcceptRevision") {
            cb({ accepted: true });
            return;
        }
        cb({ error: "unknown " + method });
    }

    Ui.ChatTab {
        id: tab
        anchors.fill: parent
        pollInterval: 1000000   // polls driven by hand
        invoke: root.invoke
    }

    TestCase {
        name: "ChatTab"
        when: windowShown

        function init() {
            root.calls = [];
            root.sent = [];
            root.failSend = false;
            root.publishError = "";
            root.states = {
                "rad:A": { state: "ready", members: [
                               { did: "did:key:z6MkA", chat: "a", self: true, inGroup: true, pending: false },
                               { did: "did:key:z6MkB", chat: "b", self: false, inGroup: false, pending: true }],
                           delegatesWithoutAddress: ["did:key:z6MkC"],
                           messages: [{ fromSelf: false, content: "<b>hi</b>", senderDid: "did:key:z6MkB",
                                        timestampMs: 1, delivered: true }],
                           pendingRevisions: [] },
                "rad:B": { state: "needAddress", canPublish: true, members: [], messages: [] }
            };
            tab.active = false;
            tab.rid = "";
            tab.reset();
        }

        function test_every_state_has_a_banner_and_only_ready_is_silent() {
            var names = ["unavailable", "notDelegate", "offline", "needAddress", "creating",
                         "waitingInvite", "reinviteNeeded", "inviting"];
            for (var i = 0; i < names.length; ++i)
                verify(tab.banner({ state: names[i] }).length > 0, names[i]);
            compare(tab.banner({ state: "ready" }), "");
            verify(tab.banner({ state: "reinviteNeeded" }).indexOf("re-invite needed") >= 0);
            verify(tab.banner({ state: "needAddress" }).indexOf("Set your chat address") === 0);
            verify(tab.banner({ state: "unavailable", reason: "Explore" }).indexOf("Explore") >= 0);
        }

        function test_polls_only_while_active_and_for_its_own_rid() {
            tab.rid = "rad:A";
            compare(root.calls.length, 0, "inactive: no poll");
            tab.active = true;
            compare(root.calls[0], "chatState:rad:A");
            compare(tab.stateName, "ready");
            compare(tab.memberCount, 2);
            compare(tab.messageCount, 1);
            tab.rid = "rad:B";
            compare(tab.stateName, "needAddress");
            compare(tab.messageCount, 0);
        }

        function test_a_core_refusal_reads_as_unavailable() {
            tab.rid = "rad:missing";
            tab.active = true;
            compare(tab.stateName, "unavailable");
            verify(tab.bannerText.indexOf("no such repo") >= 0);
        }

        function test_publish_then_repoll() {
            tab.rid = "rad:B";
            tab.active = true;
            var button = findChild(tab, "chatPublishButton");
            verify(button);
            tryVerify(function () { return button.width > 0 && button.parent.visible; });
            // The card lays out its wrapped text first; click once it has
            // settled, or the click can land where the button used to be.
            waitForRendering(tab);
            mouseClick(button);
            verify(root.calls.indexOf("chatPublishAddress:rad:B") >= 0);
            compare(tab.stateName, "ready", "re-polled after publishing");
        }

        function test_a_failed_publish_is_shown() {
            root.publishError = "you are not a delegate";
            tab.rid = "rad:B";
            tab.active = true;
            tab.publishAddress();
            compare(tab.actionError, "you are not a delegate");
            compare(tab.stateName, "needAddress");
        }

        function test_send_clears_the_draft_and_the_message_shows() {
            tab.rid = "rad:A";
            tab.active = true;
            tab.draftText = "hello maintainers";
            verify(tab.canSend);
            var sendButton = findChild(tab, "chatSendButton");
            tryVerify(function () { return sendButton.width > 0; });
            mouseClick(findChild(tab, "chatSendButton"));
            compare(root.sent, ["hello maintainers"]);
            compare(tab.draftText, "");
            compare(tab.messageCount, 2, "re-polled after sending");
        }

        function test_a_failed_send_keeps_the_draft() {
            root.failSend = true;
            tab.rid = "rad:A";
            tab.active = true;
            tab.draftText = "keep me";
            tab.send();
            compare(tab.draftText, "keep me");
            compare(tab.actionError, "network down");
        }

        function test_no_send_outside_ready_or_inviting() {
            root.states["rad:A"].state = "reinviteNeeded";
            tab.rid = "rad:A";
            tab.active = true;
            tab.draftText = "x";
            verify(!tab.canSend);
            tab.send();
            compare(root.sent.length, 0);
        }

        function test_accept_offered_only_for_others_chat_only_revisions() {
            root.states["rad:A"].pendingRevisions = [
                { revision: "r-mine", title: "chat", mine: true, chatOnly: true,
                  acceptedByMe: true, accepted: 1, needed: 2 },
                { revision: "r-other", title: "chat", mine: false, chatOnly: true,
                  acceptedByMe: false, accepted: 1, needed: 2 },
                { revision: "r-big", title: "delegates", mine: false, chatOnly: false,
                  acceptedByMe: false, accepted: 1, needed: 2 }];
            tab.rid = "rad:A";
            tab.active = true;
            wait(0);
            var rep = findChild(tab, "chatPendingRevisions");
            verify(rep);
            compare(rep.count, 3);
            var shown = 0, target = -1;
            for (var i = 0; i < rep.count; ++i)
                if (rep.itemAt(i).acceptable) { shown++; target = i; }
            compare(shown, 1);
            compare(rep.itemAt(target).modelData.revision, "r-other");
            tab.acceptRevision(rep.itemAt(target).modelData.revision);
            verify(root.calls.indexOf("chatAcceptRevision:rad:A,r-other") >= 0);
        }

        function test_enter_sends_and_shift_enter_adds_a_line() {
            tab.rid = "rad:A";
            tab.active = true;
            var draft = findChild(tab, "chatDraft");
            verify(draft);
            draft.forceActiveFocus();
            tab.draftText = "first line";
            draft.cursorPosition = draft.length;
            keyClick(Qt.Key_Return, Qt.ShiftModifier);
            compare(root.sent.length, 0, "Shift+Enter does not send");
            verify(tab.draftText.indexOf("\n") > 0, "Shift+Enter adds a line");
            keyClick(Qt.Key_Return);
            compare(root.sent.length, 1, "Enter sends");
            compare(tab.draftText, "");
        }

        function test_names_prefer_aliases_over_key_ids() {
            tab.aliases = { "did:key:z6MkwVDfCg9LbbY6xjH3EZk8YSFQZujV5Y4y1ZWeER9tDiN3": "franck" };
            compare(tab.nameOf("did:key:z6MkwVDfCg9LbbY6xjH3EZk8YSFQZujV5Y4y1ZWeER9tDiN3"), "franck");
            // No alias: the shared did:key: prefix is dropped, both ends kept.
            compare(tab.nameOf("did:key:z6MkvDqGT54cXesYGvABpF1UapVNwjCqRcafi4Px6Thv5T3Z"), "z6Mkv…hv5T3Z");
            tab.aliases = ({});
        }

        function test_core_aliases_fill_in_for_local_mode() {
            var a = "did:key:z6MkwVDfCg9LbbY6xjH3EZk8YSFQZujV5Y4y1ZWeER9tDiN3";
            var b = "did:key:z6MkvDqGT54cXesYGvABpF1UapVNwjCqRcafi4Px6Thv5T3Z";
            var saved = tab.st;
            tab.aliases = ({});
            tab.st = { aliases: { [a]: "franck", [b]: "vpavlin" } };
            compare(tab.nameOf(a), "franck", "the core's alias is used when the view has none");
            tab.aliases = { [b]: "vaclav" };
            compare(tab.nameOf(b), "vaclav", "the view's alias wins over the core's");
            tab.aliases = ({});
            tab.st = saved;
        }

        function test_a_failed_send_says_what_failed() {
            root.failSend = true;
            tab.rid = "rad:A";
            tab.active = true;
            tab.draftText = "keep me";
            tab.send();
            verify(tab.errorText().indexOf("Couldn't send") === 0);
        }

        function test_every_waiting_state_has_a_heading() {
            var names = ["unavailable", "notDelegate", "offline", "needAddress", "creating",
                         "waitingInvite", "reinviteNeeded", "inviting"];
            for (var i = 0; i < names.length; ++i)
                verify(tab.bannerTitle({ state: names[i] }).length > 0, names[i]);
        }
    }
}
