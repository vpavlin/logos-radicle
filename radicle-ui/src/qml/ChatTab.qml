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
 * first iteration's deliberate scope — and why the waiting copy below says
 * "when they next open this Chat tab" rather than promising a time.
 *
 * `invoke(method, args, cb)` is injected (RepoView passes Main.qml's
 * callSettings), so the tests drive the real panel against a fake core. `cb`
 * receives either the decoded reply or `{ error }`; a refusal is information
 * here, not something to hide.
 *
 * Layout: a state card (only when not ready), the conversation grouped by
 * sender, the composer (Enter sends), and a side panel with what needs the
 * user first (approvals), then the delegates with a readable status each.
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
    /// Optional `{ "did:key:…": "alias" }`. RepoView can fill it from the
    /// repository's delegates (the seed API returns `{id, alias}`), or the
    /// core can add `alias` to each member; either way names beat key ids.
    property var aliases: ({})

    /// The last reply from chatState, or null before the first one.
    property var st: null
    /// True while a chatState call is out; the timer never stacks a second.
    property bool polling: false
    /// Set by an action (publish, accept, send) that failed. Cleared by the next.
    property string actionError: ""
    /// Which action set actionError, so the message can say what failed.
    property string failedAction: ""
    property bool publishing: false
    property bool sending: false
    property string acceptingRevision: ""

    readonly property string stateName: st ? (st.state || "") : ""
    /// The composer is shown once the group is held and not history-only.
    readonly property bool chatOpen: stateName === "ready" || stateName === "inviting"
    readonly property bool canSend: chatOpen && !sending && draft.text.trim().length > 0
    readonly property int messageCount: st && st.messages ? st.messages.length : 0
    readonly property int memberCount: st && st.members ? st.members.length : 0
    readonly property string bannerText: banner(st)
    readonly property string bannerHeading: bannerTitle(st)
    readonly property var pendingList: st && st.pendingRevisions ? st.pendingRevisions : []
    readonly property int approvalsForMe: {
        var n = 0;
        for (var i = 0; i < pendingList.length; ++i)
            if (isAcceptable(pendingList[i])) n++;
        return n;
    }
    property alias draftText: draft.text

    /// What the panel says above the conversation, for each state the core can
    /// be in. Pure, so the test can walk every state. The heading is
    /// bannerTitle(); this is the sentence under it.
    function banner(s) {
        if (!s) return "Loading the maintainers chat…";
        switch (s.state) {
        case "unavailable":
            return "Logos Chat is not reachable from here: " + (s.reason || "no reason given")
                 + ". Check that the chat and delivery modules are installed and running.";
        case "notDelegate":
            return "The maintainers chat is for this repository's delegates. "
                 + "You are not one, so there is nothing to join.";
        case "offline":
            return "Logos Delivery is offline. The chat connects as soon as the node does; nothing is lost meanwhile.";
        case "needAddress":
            return s.myPublished
                ? "Set your chat address again: the published one belongs to an older installation, so the others can't invite this one."
                : "Set your chat address: publish it to the repository so the other delegates can invite you.";
        case "creating":
            return "Creating the maintainers group for this repository…";
        case "waitingInvite":
            return "You're set up. Another delegate's app adds you when they next open this repository's Chat tab, "
                 + "and the add takes about two minutes to arrive. Nothing else is needed from you.";
        case "reinviteNeeded":
            return "Can't send: re-invite needed. This installation lost its place in the group (it was restarted or "
                 + "reinstalled); another delegate's app re-invites it when they next open this Chat tab.";
        case "inviting":
            return "Adding delegates. New members can read along about two minutes after the invite.";
        case "ready":
            return "";
        }
        return s.reason || "";
    }

    /// The short heading over banner(), same states.
    function bannerTitle(s) {
        if (!s) return "Loading";
        switch (s.state) {
        case "unavailable":    return "Chat unavailable";
        case "notDelegate":    return "Only for delegates";
        case "offline":        return "Offline";
        case "needAddress":    return "Join the maintainers chat";
        case "creating":       return "Creating the group";
        case "waitingInvite":  return "Waiting for an invite";
        case "reinviteNeeded": return "Re-invite needed";
        case "inviting":       return "Adding delegates";
        }
        return "";
    }

    /// Colour of the state card's edge and dot: red = needs fixing,
    /// amber = needs you, accent = in progress (breathes), border = info.
    function bannerTone(s) {
        if (!s) return "busy";
        switch (s.state) {
        case "unavailable":
        case "reinviteNeeded": return "bad";
        case "needAddress":    return "warn";
        case "offline":
        case "creating":
        case "waitingInvite":
        case "inviting":       return "busy";
        }
        return "info";
    }

    function isAcceptable(r) {
        return !!r && r.chatOnly && !r.mine && !r.acceptedByMe;
    }

    function reset() {
        st = null;
        polling = false;
        actionError = "";
        failedAction = "";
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
            if (data && data.error !== undefined) { chat.actionError = data.error; chat.failedAction = "publish"; }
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
            if (data && data.error !== undefined) { chat.actionError = data.error; chat.failedAction = "approve"; }
            chat.poll();
        });
    }

    function send() {
        if (!invoke || !canSend) return;
        sending = true;
        actionError = "";
        var want = rid;
        var text = draft.text.trim();
        invoke("chatSend", [rid, text], function (data) {
            if (chat.rid !== want) return;
            chat.sending = false;
            // The draft survives a failed send, as a comment's does.
            if (data && data.error !== undefined) { chat.actionError = data.error; chat.failedAction = "send"; }
            else draft.text = "";
            chat.poll();
            draft.forceActiveFocus();
        });
    }

    /// "did:key:z6MkwVDf…9tDiN3" -> "z6Mkw…9tDiN3": the prefix is the same for
    /// everyone, so it is the part NOT worth the space.
    function shortId(s) {
        if (!s) return "";
        var body = String(s).replace(/^did:key:/, "");
        return body.length > 14 ? body.substr(0, 5) + "…" + body.substr(body.length - 6) : body;
    }

    /// Alias when known, else the short key id.
    function nameOf(did) {
        if (!did) return "unknown";
        var a = aliasOf(did);
        return a ? a : shortId(did);
    }

    /// The view's `aliases` (seed API) first, then the core's (local node db).
    function aliasOf(did) {
        if (!did) return "";
        var a = aliases ? aliases[did] : undefined;
        if (!a && st && st.aliases) a = st.aliases[did];
        return a ? String(a) : "";
    }

    function hasAlias(did) {
        return aliasOf(did) !== "";
    }

    function senderOf(m) {
        return m ? (m.fromSelf ? "self" : (m.senderDid || m.sender || "unknown")) : "";
    }

    function timeOf(ms) {
        return ms ? Qt.formatDateTime(new Date(ms), "hh:mm") : "";
    }

    function dayOf(ms) {
        if (!ms) return "";
        var d = new Date(ms), now = new Date();
        var start = function (x) { return new Date(x.getFullYear(), x.getMonth(), x.getDate()).getTime(); };
        var diff = Math.round((start(now) - start(d)) / 86400000);
        if (diff === 0) return "Today";
        if (diff === 1) return "Yesterday";
        return Qt.formatDate(d, "d MMMM yyyy");
    }

    function errorText() {
        var e = actionError !== "" ? actionError : (st ? (st.lastError || "") : "");
        if (e === "") return "";
        if (actionError === "") return e;
        switch (failedAction) {
        case "send":    return "Couldn't send: " + e + ". Your message is kept; press Enter to try again.";
        case "publish": return "Couldn't publish your chat address: " + e + ".";
        case "approve": return "Couldn't approve: " + e + ".";
        }
        return e;
    }

    function tint(id) {
        var s = String(id || "");
        var h = 0;
        for (var i = 0; i < s.length; i++)
            h = (h * 31 + s.charCodeAt(i)) % 360;
        return Qt.hsla(h / 360, 0.45, 0.55, 1.0);
    }

    Timer {
        interval: chat.pollInterval
        repeat: true
        running: chat.active && chat.rid !== ""
        onTriggered: chat.poll()
    }

    /// A filled accent button. Light label on the accent: the dark
    /// `textOnAccent` on `accentSoft` measured about 3:1 and read as disabled.
    component ActionButton: Rectangle {
        id: btn
        property string label: ""
        property bool enabledLook: true
        signal clicked()
        implicitWidth: Math.max(88, lbl.implicitWidth + 2 * Theme.gapLg)
        implicitHeight: 32
        radius: Theme.radius
        color: area.containsMouse && btn.enabledLook ? Theme.accent : Theme.accentSoft
        opacity: btn.enabledLook ? 1.0 : 0.45
        Behavior on color { ColorAnimation { duration: Theme.animFast } }
        Text {
            id: lbl
            anchors.centerIn: parent
            text: btn.label
            color: Theme.text
            font.pixelSize: Theme.fontMd
            font.bold: true
        }
        MouseArea {
            id: area
            anchors.fill: parent
            hoverEnabled: true
            cursorShape: btn.enabledLook ? Qt.PointingHandCursor : Qt.ArrowCursor
            onClicked: if (btn.enabledLook) btn.clicked()
        }
    }

    /// A square initial, tinted per key — the app's Avatar, at chat size.
    component Initial: Rectangle {
        property string seed: ""
        property string name: ""
        property int size: 28
        implicitWidth: size
        implicitHeight: size
        radius: Theme.radiusSm
        color: chat.tint(seed)
        Text {
            anchors.centerIn: parent
            text: (parent.name || "?").replace(/^z6Mk/, "").charAt(0).toUpperCase()
            color: Theme.textOnAccent
            font.pixelSize: Math.round(parent.size * 0.45)
            font.bold: true
        }
    }

    /// One delegate in the side panel: initial, name, and a status line that
    /// wraps instead of eliding — "— not in the …" told nobody anything.
    component MemberRow: RowLayout {
        id: row
        property string did: ""
        property bool isSelf: false
        property string status: ""
        property color dot: Theme.textFaint
        Layout.fillWidth: true
        spacing: Theme.gapSm
        Initial { seed: row.did; name: chat.nameOf(row.did); size: 24; Layout.alignment: Qt.AlignTop }
        ColumnLayout {
            Layout.fillWidth: true
            spacing: 0
            Text {
                Layout.fillWidth: true
                text: chat.nameOf(row.did) + (row.isSelf ? "  (you)" : "")
                textFormat: Text.PlainText
                color: Theme.text
                font.pixelSize: Theme.fontMd
                font.family: chat.hasAlias(row.did) ? Qt.application.font.family : Theme.mono
                elide: Text.ElideMiddle
            }
            RowLayout {
                spacing: Theme.gapXs
                Rectangle { width: 6; height: 6; radius: 3; color: row.dot }
                Text {
                    Layout.fillWidth: true
                    text: row.status
                    textFormat: Text.PlainText
                    color: Theme.textDim
                    font.pixelSize: Theme.fontSm
                    wrapMode: Text.Wrap
                }
            }
        }
    }

    RowLayout {
        anchors.fill: parent
        anchors.margins: Theme.gapLg
        spacing: Theme.gapLg

        // ---- conversation ----
        ColumnLayout {
            Layout.fillWidth: true
            Layout.fillHeight: true
            spacing: Theme.gapSm

            // State card: heading, one sentence, and the one action if any.
            Rectangle {
                id: bannerCard
                objectName: "chatBanner"
                readonly property string tone: chat.bannerTone(chat.st)
                readonly property color toneColor: tone === "bad" ? Theme.bad
                                                 : tone === "warn" ? Theme.warn
                                                 : tone === "busy" ? Theme.accent : Theme.textFaint
                visible: chat.bannerText !== ""
                Layout.fillWidth: true
                Layout.maximumWidth: 720
                Layout.preferredHeight: bannerCol.implicitHeight + 2 * Theme.gapLg
                radius: Theme.radius
                color: Theme.surfaceAlt
                border.width: 1
                border.color: tone === "bad" || tone === "warn" ? toneColor : Theme.border

                // Coloured edge, so the state reads before the words do.
                Rectangle {
                    width: 3
                    anchors { left: parent.left; top: parent.top; bottom: parent.bottom; margins: 1 }
                    radius: 1
                    color: bannerCard.toneColor
                }

                ColumnLayout {
                    id: bannerCol
                    anchors { left: parent.left; right: parent.right; top: parent.top
                              leftMargin: Theme.gapLg + 4; rightMargin: Theme.gapLg; topMargin: Theme.gapLg }
                    spacing: Theme.gapSm

                    RowLayout {
                        spacing: Theme.gapSm
                        // Breathes while something is under way, instead of a spinner.
                        Rectangle {
                            width: 8; height: 8; radius: 4
                            color: bannerCard.toneColor
                            SequentialAnimation on opacity {
                                running: bannerCard.visible && bannerCard.tone === "busy"
                                loops: Animation.Infinite
                                NumberAnimation { to: 0.3; duration: 650; easing.type: Easing.InOutQuad }
                                NumberAnimation { to: 1.0; duration: 650; easing.type: Easing.InOutQuad }
                            }
                        }
                        Text {
                            objectName: "chatBannerTitle"
                            text: chat.bannerHeading
                            textFormat: Text.PlainText
                            color: Theme.text
                            font.pixelSize: Theme.fontLg
                            font.bold: true
                        }
                    }

                    Text {
                        objectName: "chatBannerText"
                        text: chat.bannerText
                        textFormat: Text.PlainText
                        color: Theme.textDim
                        font.pixelSize: Theme.fontMd
                        lineHeight: 1.25
                        wrapMode: Text.Wrap
                        Layout.fillWidth: true
                    }

                    ActionButton {
                        objectName: "chatPublishButton"
                        visible: chat.stateName === "needAddress" && !!(chat.st && chat.st.canPublish)
                        label: chat.publishing ? "Publishing…" : "Publish my chat address"
                        enabledLook: !chat.publishing
                        onClicked: chat.publishAddress()
                        Layout.topMargin: Theme.gapXs
                    }
                }
            }

            Text {
                objectName: "chatActionError"
                visible: text !== ""
                text: chat.errorText()
                textFormat: Text.PlainText
                color: Theme.bad
                font.pixelSize: Theme.fontSm
                wrapMode: Text.Wrap
                Layout.fillWidth: true
            }

            Item {
                Layout.fillWidth: true
                Layout.fillHeight: true

            ListView {
                id: messages
                objectName: "chatMessages"
                anchors.fill: parent
                clip: true
                spacing: 0
                model: chat.st && chat.st.messages ? chat.st.messages : []
                onCountChanged: positionViewAtEnd()

                delegate: Column {
                    id: msg
                    required property var modelData
                    required property int index
                    readonly property var prev: index > 0 ? ListView.view.model[index - 1] : null
                    readonly property string who: chat.senderOf(modelData)
                    readonly property bool newDay: !prev || chat.dayOf(prev.timestampMs) !== chat.dayOf(modelData.timestampMs)
                    // A new header when the sender changes, the day changes, or
                    // five minutes pass: one avatar per burst, not per line.
                    readonly property bool head: newDay || chat.senderOf(prev) !== who
                                                 || (modelData.timestampMs - prev.timestampMs) > 5 * 60000
                    readonly property string did: modelData.fromSelf ? (chat.st && chat.st.self ? chat.st.self : "self")
                                                                     : (modelData.senderDid || modelData.sender || "")
                    width: ListView.view.width
                    topPadding: head && index > 0 ? Theme.gap : 2
                    spacing: Theme.gapXs

                    // Day separator.
                    Item {
                        visible: msg.newDay && !!msg.modelData.timestampMs
                        width: parent.width
                        height: visible ? 28 : 0
                        Rectangle { anchors.verticalCenter: parent.verticalCenter; width: parent.width; height: 1; color: Theme.border }
                        Rectangle {
                            anchors.centerIn: parent
                            width: dayLabel.implicitWidth + 2 * Theme.gapSm
                            height: dayLabel.implicitHeight + 4
                            color: Theme.bg
                            Text {
                                id: dayLabel
                                anchors.centerIn: parent
                                text: chat.dayOf(msg.modelData.timestampMs)
                                color: Theme.textFaint
                                font.pixelSize: Theme.fontSm
                            }
                        }
                    }

                    Row {
                        spacing: Theme.gapSm
                        width: parent.width

                        Item {
                            width: 28
                            height: msg.head ? 28 : 1
                            Initial {
                                visible: msg.head
                                seed: msg.did
                                name: chat.nameOf(msg.did)
                            }
                        }

                        Column {
                            width: parent.width - 28 - Theme.gapSm
                            spacing: 2

                            Row {
                                visible: msg.head
                                spacing: Theme.gapSm
                                Text {
                                    text: msg.modelData.fromSelf ? "You" : chat.nameOf(msg.did)
                                    textFormat: Text.PlainText
                                    color: Theme.text
                                    font.pixelSize: Theme.fontMd
                                    font.bold: true
                                    font.family: msg.modelData.fromSelf || chat.hasAlias(msg.did)
                                                 ? Qt.application.font.family : Theme.mono
                                }
                                Text {
                                    topPadding: 1
                                    text: chat.timeOf(msg.modelData.timestampMs)
                                    color: Theme.textFaint
                                    font.pixelSize: Theme.fontSm
                                }
                            }

                            Text {
                                width: parent.width
                                // PlainText: a message is another person's input.
                                text: msg.modelData.content
                                textFormat: Text.PlainText
                                color: Theme.text
                                opacity: msg.modelData.fromSelf && !msg.modelData.delivered ? 0.6 : 1.0
                                font.pixelSize: Theme.fontLg
                                lineHeight: 1.2
                                wrapMode: Text.Wrap
                            }

                            Text {
                                visible: msg.modelData.fromSelf && !msg.modelData.delivered
                                text: "Sending…"
                                color: Theme.textFaint
                                font.pixelSize: Theme.fontXs
                            }
                        }
                    }
                }
            }

                // Nothing said yet: say what this room is, not just blank.
                Column {
                    anchors.centerIn: parent
                    width: Math.min(messages.width - 2 * Theme.gapLg, 360)
                    spacing: Theme.gapXs
                    visible: messages.count === 0 && chat.chatOpen
                    Text {
                        width: parent.width
                        horizontalAlignment: Text.AlignHCenter
                        text: "No messages yet"
                        color: Theme.text
                        font.pixelSize: Theme.fontLg
                        font.bold: true
                    }
                    Text {
                        width: parent.width
                        horizontalAlignment: Text.AlignHCenter
                        wrapMode: Text.Wrap
                        text: "Only this repository's delegates are in this chat. Say hello, or agree on the next release."
                        color: Theme.textDim
                        font.pixelSize: Theme.fontMd
                    }
                }

            }

            // Composer: Enter sends, Shift+Enter is a new line; grows to ~5 lines.
            RowLayout {
                Layout.fillWidth: true
                spacing: Theme.gapSm
                visible: chat.chatOpen

                Rectangle {
                    Layout.fillWidth: true
                    Layout.preferredHeight: Math.min(120, Math.max(44, draft.implicitHeight + 2 * Theme.gapSm))
                    color: Theme.surfaceAlt
                    border.color: draft.activeFocus ? Theme.accent : Theme.border
                    border.width: 1
                    radius: Theme.radius

                    ScrollView {
                        anchors.fill: parent
                        anchors.leftMargin: Theme.gap
                        anchors.rightMargin: Theme.gap
                        anchors.topMargin: Theme.gapXs
                        anchors.bottomMargin: Theme.gapXs
                        clip: true
                        TextArea {
                            id: draft
                            objectName: "chatDraft"
                            enabled: !chat.sending
                            placeholderText: "Message the maintainers (Enter sends)"
                            color: Theme.text
                            placeholderTextColor: Theme.textFaint
                            font.pixelSize: Theme.fontLg
                            wrapMode: TextArea.Wrap
                            background: null
                            selectByMouse: true
                            Keys.onPressed: function (event) {
                                if ((event.key === Qt.Key_Return || event.key === Qt.Key_Enter)
                                        && !(event.modifiers & Qt.ShiftModifier)) {
                                    event.accepted = true;
                                    chat.send();
                                }
                            }
                        }
                    }
                }

                // Always the accent colour while the chat is open, so it never
                // reads as broken; dimmed only while there is nothing to send.
                ActionButton {
                    objectName: "chatSendButton"
                    Layout.alignment: Qt.AlignBottom
                    Layout.preferredHeight: 44
                    label: chat.sending ? "Sending…" : "Send"
                    enabledLook: chat.canSend
                    onClicked: chat.send()
                }
            }
        }

        // ---- approvals first (they need the user), then the delegates ----
        Rectangle {
            Layout.preferredWidth: chat.width < 760 ? 220 : 280
            Layout.fillHeight: true
            color: Theme.surface
            radius: Theme.radius
            border.color: Theme.border
            border.width: 1

            Flickable {
                anchors.fill: parent
                anchors.margins: Theme.gap
                contentHeight: side.implicitHeight
                clip: true

                ColumnLayout {
                    id: side
                    width: parent.width
                    spacing: Theme.gapSm

                    // -- Pending identity revisions, in words a delegate can act on --
                    ColumnLayout {
                        visible: chat.pendingList.length > 0
                        Layout.fillWidth: true
                        Layout.bottomMargin: Theme.gap
                        spacing: Theme.gapSm

                        RowLayout {
                            Layout.fillWidth: true
                            Text {
                                Layout.fillWidth: true
                                text: chat.approvalsForMe > 0 ? "Needs your approval" : "Waiting for approval"
                                color: Theme.text
                                font.pixelSize: Theme.fontMd
                                font.bold: true
                            }
                            Rectangle {
                                visible: chat.approvalsForMe > 0
                                implicitWidth: countLbl.implicitWidth + 12
                                implicitHeight: 18
                                radius: 9
                                color: Theme.surface
                                border.color: Theme.warn
                                Text { id: countLbl; anchors.centerIn: parent; text: chat.approvalsForMe
                                       color: Theme.warn; font.pixelSize: Theme.fontXs; font.bold: true }
                            }
                        }

                        Text {
                            Layout.fillWidth: true
                            wrapMode: Text.Wrap
                            text: "Radicle keeps who maintains this repository, and their chat addresses, in a signed "
                                + "record that changes once most delegates approve. The chat already works before "
                                + "that; approving makes the change part of the repository. Only chat-address changes "
                                + "can be approved here."
                            color: Theme.textFaint
                            font.pixelSize: Theme.fontSm
                        }

                        Repeater {
                            objectName: "chatPendingRevisions"
                            model: chat.pendingList
                            delegate: Rectangle {
                                id: rev
                                required property var modelData
                                readonly property bool acceptable: chat.isAcceptable(modelData)
                                Layout.fillWidth: true
                                implicitHeight: revCol.implicitHeight + 2 * Theme.gapSm
                                radius: Theme.radiusSm
                                color: Theme.surfaceAlt
                                border.color: acceptable ? Theme.warn : Theme.border

                                ColumnLayout {
                                    id: revCol
                                    anchors { left: parent.left; right: parent.right; top: parent.top; margins: Theme.gapSm }
                                    spacing: Theme.gapXs
                                    Text {
                                        Layout.fillWidth: true
                                        text: rev.modelData.title || "Change to the delegate record"
                                        textFormat: Text.PlainText
                                        color: Theme.text
                                        font.pixelSize: Theme.fontMd
                                        wrapMode: Text.Wrap
                                    }
                                    Text {
                                        Layout.fillWidth: true
                                        text: rev.modelData.accepted + " of " + rev.modelData.needed + " approvals"
                                              + (rev.modelData.mine ? "  ·  you proposed it; another delegate approves it"
                                                 : !rev.modelData.chatOnly ? "  ·  changes more than chat addresses, so review it with rad id"
                                                 : rev.modelData.acceptedByMe ? "  ·  you approved it" : "")
                                        textFormat: Text.PlainText
                                        color: Theme.textDim
                                        font.pixelSize: Theme.fontSm
                                        wrapMode: Text.Wrap
                                    }
                                    ActionButton {
                                        objectName: "chatAcceptButton"
                                        visible: rev.acceptable
                                        Layout.topMargin: 2
                                        implicitHeight: 28
                                        label: chat.acceptingRevision === rev.modelData.revision ? "Approving…" : "Approve"
                                        enabledLook: chat.acceptingRevision === ""
                                        onClicked: chat.acceptRevision(rev.modelData.revision)
                                    }
                                }
                            }
                        }
                    }

                    // -- Delegates --
                    RowLayout {
                        Layout.fillWidth: true
                        Text {
                            Layout.fillWidth: true
                            text: "Delegates"
                            color: Theme.text
                            font.pixelSize: Theme.fontMd
                            font.bold: true
                        }
                        Text {
                            text: chat.memberCount + (chat.st && chat.st.delegatesWithoutAddress
                                                      ? chat.st.delegatesWithoutAddress.length : 0)
                            color: Theme.textFaint
                            font.pixelSize: Theme.fontSm
                        }
                    }

                    Repeater {
                        objectName: "chatMembers"
                        model: chat.st && chat.st.members ? chat.st.members : []
                        delegate: MemberRow {
                            required property var modelData
                            did: modelData.did
                            isSelf: !!modelData.self
                            status: modelData.inGroup ? "In the chat"
                                  : modelData.pending ? "Joining, about two minutes"
                                  : "Not in the chat yet; added when another delegate opens this tab"
                            dot: modelData.inGroup ? Theme.good : modelData.pending ? Theme.warn : Theme.textFaint
                        }
                    }

                    Repeater {
                        model: chat.st && chat.st.delegatesWithoutAddress
                               ? chat.st.delegatesWithoutAddress : []
                        delegate: MemberRow {
                            required property var modelData
                            did: modelData
                            status: "Hasn't set a chat address yet"
                            dot: Theme.textFaint
                        }
                    }

                    Text {
                        visible: chat.memberCount === 0
                                 && !(chat.st && chat.st.delegatesWithoutAddress && chat.st.delegatesWithoutAddress.length)
                        Layout.fillWidth: true
                        text: "Delegates show here once they set a chat address."
                        color: Theme.textFaint
                        font.pixelSize: Theme.fontSm
                        wrapMode: Text.Wrap
                    }

                    Text {
                        visible: !!(chat.st && chat.st.rejected && chat.st.rejected.length > 0)
                        Layout.fillWidth: true
                        Layout.topMargin: Theme.gapSm
                        text: chat.st && chat.st.rejected
                              ? chat.st.rejected.length + " chat record entr"
                                + (chat.st.rejected.length === 1 ? "y" : "ies")
                                + " ignored: bad signature, out of date, or not from a delegate."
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
