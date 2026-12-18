import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import "Theme.js" as Theme

/*
 * The maintainers chat: one Logos Chat (MLS) group per repository, whose
 * members are the repository's delegates. Design: docs/maintainers-chat.md.
 *
 * The view holds no chat logic. It polls `chatState(rid)` while visible, and
 * each poll is ALSO one pass of the core's reconcile loop: it creates the
 * group, invites delegates who have published an address, and re-invites
 * restarted installations. Polling only while visible therefore means the
 * group is kept in step only while someone is looking at it, which is the
 * first iteration's deliberate scope.
 *
 * `invoke(method, args, cb)` is injected (RepoView passes Main.qml's
 * callSettings), so the tests drive the real panel against a fake core. `cb`
 * receives either the decoded reply or `{ error }`; a refusal is information
 * here, not something to hide.
 */
Item {
    id: chat

    property string rid: ""
    /// True while the Chat tab is on screen. Polling runs only then.
    property bool active: false
    /// function (method, args, cb) — see the header comment.
    property var invoke: null
    /// Poll period. A property so a test can shorten it.
    property int pollInterval: 3000

    /// The last reply from chatState, or null before the first one.
    property var st: null
    /// True while a chatState call is out; the timer never stacks a second.
    property bool polling: false
    /// Set by an action (publish, accept, send) that failed. Cleared by the next.
    property string actionError: ""
    property bool publishing: false
    property bool sending: false
    property string acceptingRevision: ""

    readonly property string stateName: st ? (st.state || "") : ""
    /// Sending is possible once the group is held and not history-only; the
    /// core says so through the state name.
    readonly property bool canSend: (stateName === "ready" || stateName === "inviting")
                                    && !sending && draft.text.trim().length > 0
    readonly property int messageCount: st && st.messages ? st.messages.length : 0
    readonly property int memberCount: st && st.members ? st.members.length : 0
    readonly property string bannerText: banner(st)
    property alias draftText: draft.text

    /// What the panel says above the conversation, for each state the core can
    /// be in. Pure, so the test can walk every state.
    function banner(s) {
        if (!s) return "Loading the maintainers chat…";
        switch (s.state) {
        case "unavailable":
            return "Chat unavailable — " + (s.reason || "Logos Chat is not reachable");
        case "notDelegate":
            return "The maintainers chat is for this repository's delegates. "
                 + "You are not one, so there is nothing to join.";
        case "offline":
            return "Logos Delivery is offline — waiting for the node to connect.";
        case "needAddress":
            return s.myPublished
                ? "Your published chat address is out of date. Publish this installation's address so the others can invite it."
                : "Set your chat address: publish it to the repository so the other delegates can invite you.";
        case "creating":
            return "Creating the maintainers group…";
        case "waitingInvite":
            return "Waiting to be invited. Another delegate's app adds you the next time it is open; adds take about two minutes to apply.";
        case "reinviteNeeded":
            return "Can't send: re-invite needed. This installation lost its place in the group (it was restarted or reinstalled); another delegate's app re-invites it.";
        case "inviting":
            return "Inviting delegates… new members are added about two minutes after the invite.";
        case "ready":
            return "";
        }
        return s.reason || "";
    }

    function reset() {
        st = null;
        polling = false;
        actionError = "";
        publishing = false;
        sending = false;
        acceptingRevision = "";
        draft.text = "";
    }

    onRidChanged: { reset(); if (active) poll(); }
    onActiveChanged: if (active) poll()

    function poll() {
        if (!invoke || rid === "" || polling) return;
        polling = true;
        var want = rid;
        invoke("chatState", [rid], function (data) {
            if (chat.rid !== want) return;
            chat.polling = false;
            chat.st = data && data.error !== undefined
                      ? { state: "unavailable", reason: data.error } : data;
        });
    }

    function publishAddress() {
        if (!invoke || publishing) return;
        publishing = true;
        actionError = "";
        var want = rid;
        invoke("chatPublishAddress", [rid], function (data) {
            if (chat.rid !== want) return;
            chat.publishing = false;
            if (data && data.error !== undefined) chat.actionError = data.error;
            chat.poll();
        });
    }

    function acceptRevision(revision) {
        if (!invoke || acceptingRevision !== "") return;
        acceptingRevision = revision;
        actionError = "";
        var want = rid;
        invoke("chatAcceptRevision", [rid, revision], function (data) {
            if (chat.rid !== want) return;
            chat.acceptingRevision = "";
            if (data && data.error !== undefined) chat.actionError = data.error;
            chat.poll();
        });
    }

    function send() {
        if (!invoke || !canSend) return;
        sending = true;
        actionError = "";
        var want = rid;
        var text = draft.text;
        invoke("chatSend", [rid, text], function (data) {
            if (chat.rid !== want) return;
            chat.sending = false;
            // The draft survives a failed send, as a comment's does.
            if (data && data.error !== undefined) chat.actionError = data.error;
            else draft.text = "";
            chat.poll();
        });
    }

    function shortId(s) {
        if (!s) return "";
        return s.length > 20 ? s.substr(0, 12) + "…" + s.substr(s.length - 6) : s;
    }

    function timeOf(ms) {
        return ms ? Qt.formatDateTime(new Date(ms), "yyyy-MM-dd hh:mm") : "";
    }

    Timer {
        interval: chat.pollInterval
        repeat: true
        running: chat.active && chat.rid !== ""
        onTriggered: chat.poll()
    }

    RowLayout {
        anchors.fill: parent
        anchors.margins: Theme.gap
        spacing: Theme.gap

        // ---- conversation ----
        ColumnLayout {
            Layout.fillWidth: true
            Layout.fillHeight: true
            spacing: Theme.gapSm

            Rectangle {
                objectName: "chatBanner"
                visible: chat.bannerText !== ""
                Layout.fillWidth: true
                Layout.preferredHeight: bannerCol.implicitHeight + Theme.gap
                radius: Theme.radius
                color: Theme.surfaceAlt
                border.width: 1
                border.color: chat.stateName === "reinviteNeeded" || chat.stateName === "unavailable"
                              ? Theme.bad
                              : chat.stateName === "needAddress" || chat.stateName === "offline"
                                ? Theme.warn : Theme.border

                ColumnLayout {
                    id: bannerCol
                    anchors.fill: parent
                    anchors.margins: Theme.gapSm
                    spacing: Theme.gapSm

                    Text {
                        objectName: "chatBannerText"
                        text: chat.bannerText
                        textFormat: Text.PlainText
                        color: Theme.text
                        font.pixelSize: Theme.fontMd
                        wrapMode: Text.Wrap
                        Layout.fillWidth: true
                    }

                    Rectangle {
                        visible: chat.stateName === "needAddress" && !!(chat.st && chat.st.canPublish)
                        Layout.preferredWidth: 200
                        Layout.preferredHeight: 28
                        radius: Theme.radius
                        color: publishMouse.containsMouse ? Theme.accent : Theme.accentSoft
                        Text {
                            anchors.centerIn: parent
                            text: chat.publishing ? "Publishing…" : "Publish my chat address"
                            color: Theme.textOnAccent
                            font.pixelSize: Theme.fontMd
                            font.bold: true
                        }
                        MouseArea {
                            id: publishMouse
                            objectName: "chatPublishButton"
                            anchors.fill: parent
                            hoverEnabled: true
                            enabled: !chat.publishing
                            cursorShape: Qt.PointingHandCursor
                            onClicked: chat.publishAddress()
                        }
                    }
                }
            }

            Text {
                objectName: "chatActionError"
                visible: chat.actionError !== "" || !!(chat.st && chat.st.lastError)
                text: chat.actionError !== "" ? chat.actionError
                                              : (chat.st ? (chat.st.lastError || "") : "")
                textFormat: Text.PlainText
                color: Theme.bad
                font.pixelSize: Theme.fontSm
                wrapMode: Text.Wrap
                Layout.fillWidth: true
            }

            ListView {
                id: messages
                objectName: "chatMessages"
                Layout.fillWidth: true
                Layout.fillHeight: true
                clip: true
                spacing: Theme.gapSm
                model: chat.st && chat.st.messages ? chat.st.messages : []
                onCountChanged: positionViewAtEnd()

                delegate: Column {
                    required property var modelData
                    width: ListView.view.width
                    spacing: 2

                    Text {
                        text: (modelData.fromSelf ? "you"
                               : chat.shortId(modelData.senderDid || modelData.sender || "unknown"))
                              + "  ·  " + chat.timeOf(modelData.timestampMs)
                              + (modelData.fromSelf && !modelData.delivered ? "  ·  sending" : "")
                        textFormat: Text.PlainText
                        color: Theme.textFaint
                        font.pixelSize: Theme.fontXs
                        font.family: Theme.mono
                    }
                    Text {
                        width: parent.width
                        // PlainText: a message is another person's input.
                        text: modelData.content
                        textFormat: Text.PlainText
                        color: Theme.text
                        font.pixelSize: Theme.fontMd
                        wrapMode: Text.Wrap
                    }
                }
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: Theme.gapSm
                visible: chat.stateName === "ready" || chat.stateName === "inviting"

                Rectangle {
                    Layout.fillWidth: true
                    Layout.preferredHeight: 56
                    color: Theme.surfaceAlt
                    border.color: draft.activeFocus ? Theme.accent : Theme.border
                    border.width: 1
                    radius: Theme.radius

                    ScrollView {
                        anchors.fill: parent
                        anchors.margins: Theme.gapSm
                        clip: true
                        TextArea {
                            id: draft
                            objectName: "chatDraft"
                            enabled: !chat.sending
                            placeholderText: "Message the maintainers"
                            color: Theme.text
                            placeholderTextColor: Theme.textFaint
                            font.pixelSize: Theme.fontMd
                            wrapMode: TextArea.Wrap
                            background: null
                            selectByMouse: true
                        }
                    }
                }

                Rectangle {
                    Layout.preferredWidth: 80
                    Layout.preferredHeight: 28
                    radius: Theme.radius
                    color: chat.canSend
                           ? (sendMouse.containsMouse ? Theme.accent : Theme.accentSoft)
                           : Theme.raised
                    Text {
                        anchors.centerIn: parent
                        text: chat.sending ? "Sending…" : "Send"
                        color: chat.canSend ? Theme.textOnAccent : Theme.textFaint
                        font.pixelSize: Theme.fontMd
                        font.bold: chat.canSend
                    }
                    MouseArea {
                        id: sendMouse
                        objectName: "chatSendButton"
                        anchors.fill: parent
                        hoverEnabled: true
                        enabled: chat.canSend
                        cursorShape: chat.canSend ? Qt.PointingHandCursor : Qt.ArrowCursor
                        onClicked: chat.send()
                    }
                }
            }
        }

        // ---- members & pending revisions ----
        Rectangle {
            Layout.preferredWidth: 260
            Layout.fillHeight: true
            color: Theme.surface
            radius: Theme.radius
            border.color: Theme.border
            border.width: 1

            Flickable {
                anchors.fill: parent
                anchors.margins: Theme.gapSm
                contentHeight: side.implicitHeight
                clip: true

                ColumnLayout {
                    id: side
                    width: parent.width
                    spacing: Theme.gapSm

                    Text {
                        text: "Delegates"
                        color: Theme.text
                        font.pixelSize: Theme.fontMd
                        font.bold: true
                    }

                    Repeater {
                        objectName: "chatMembers"
                        model: chat.st && chat.st.members ? chat.st.members : []
                        delegate: RowLayout {
                            required property var modelData
                            Layout.fillWidth: true
                            spacing: Theme.gapSm
                            Rectangle {
                                width: 8; height: 8; radius: 4
                                color: modelData.inGroup ? Theme.good
                                     : modelData.pending ? Theme.warn : Theme.textFaint
                            }
                            Text {
                                Layout.fillWidth: true
                                text: chat.shortId(modelData.did) + (modelData.self ? " (you)" : "")
                                      + (modelData.inGroup ? "" : modelData.pending ? " — joining"
                                                                                    : " — not in the group yet")
                                textFormat: Text.PlainText
                                color: Theme.textDim
                                font.pixelSize: Theme.fontSm
                                font.family: Theme.mono
                                elide: Text.ElideRight
                            }
                        }
                    }

                    Repeater {
                        model: chat.st && chat.st.delegatesWithoutAddress
                               ? chat.st.delegatesWithoutAddress : []
                        delegate: Text {
                            required property var modelData
                            Layout.fillWidth: true
                            text: chat.shortId(modelData) + " — no chat address"
                            textFormat: Text.PlainText
                            color: Theme.textFaint
                            font.pixelSize: Theme.fontSm
                            font.family: Theme.mono
                            elide: Text.ElideRight
                        }
                    }

                    Text {
                        visible: !!(chat.st && chat.st.pendingRevisions
                                    && chat.st.pendingRevisions.length > 0)
                        text: "Pending identity revisions"
                        color: Theme.text
                        font.pixelSize: Theme.fontMd
                        font.bold: true
                        Layout.topMargin: Theme.gapSm
                    }

                    Repeater {
                        objectName: "chatPendingRevisions"
                        model: chat.st && chat.st.pendingRevisions ? chat.st.pendingRevisions : []
                        delegate: ColumnLayout {
                            required property var modelData
                            readonly property bool acceptable: modelData.chatOnly && !modelData.mine
                                                               && !modelData.acceptedByMe
                            Layout.fillWidth: true
                            spacing: 2
                            Text {
                                Layout.fillWidth: true
                                text: (modelData.title || "revision") + " — "
                                      + modelData.accepted + "/" + modelData.needed + " accepted"
                                      + (modelData.mine ? " (yours)" : "")
                                textFormat: Text.PlainText
                                color: Theme.textDim
                                font.pixelSize: Theme.fontSm
                                wrapMode: Text.Wrap
                            }
                            Rectangle {
                                visible: parent.acceptable
                                Layout.preferredWidth: 90
                                Layout.preferredHeight: 24
                                radius: Theme.radius
                                color: acceptMouse.containsMouse ? Theme.accent : Theme.accentSoft
                                Text {
                                    anchors.centerIn: parent
                                    text: chat.acceptingRevision === modelData.revision
                                          ? "Accepting…" : "Accept"
                                    color: Theme.textOnAccent
                                    font.pixelSize: Theme.fontSm
                                    font.bold: true
                                }
                                MouseArea {
                                    id: acceptMouse
                                    objectName: "chatAcceptButton"
                                    anchors.fill: parent
                                    hoverEnabled: true
                                    cursorShape: Qt.PointingHandCursor
                                    onClicked: chat.acceptRevision(modelData.revision)
                                }
                            }
                        }
                    }

                    Text {
                        visible: !!(chat.st && chat.st.rejected && chat.st.rejected.length > 0)
                        Layout.fillWidth: true
                        text: chat.st && chat.st.rejected
                              ? chat.st.rejected.length + " chat record entr"
                                + (chat.st.rejected.length === 1 ? "y" : "ies")
                                + " ignored (bad signature, stale or not a delegate)"
                              : ""
                        textFormat: Text.PlainText
                        color: Theme.warn
                        font.pixelSize: Theme.fontXs
                        wrapMode: Text.Wrap
                    }
                }
            }
        }
    }
}
