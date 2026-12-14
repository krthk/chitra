import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtMultimedia

// Lazy-loaded via Loader in Main.qml so QtMultimedia and FFmpeg have zero startup/idle cost.
Item {
    id: root
    objectName: "videoPlayerView"

    property url mediaSource: ""
    property bool livePhotoMode: false
    property bool autoPlay: true
    property bool muted: false
    property color surfaceColor: "#CC141414"
    property color foregroundColor: "#FFFFFF"
    property color accentColor: "#4DA3FF"
    property color accentForegroundColor: "#000000"
    property color mutedColor: "#B0B0B0"
    property color borderColor: "#44FFFFFF"
    property int cornerRadius: 8

    readonly property bool playing: player.playbackState === MediaPlayer.PlayingState
    readonly property bool paused: player.playbackState === MediaPlayer.PausedState
    readonly property bool hasError: player.error !== MediaPlayer.NoError
    readonly property string playbackError: player.errorString
    readonly property bool frameReady: player.hasVideo && (
        player.mediaStatus === MediaPlayer.LoadedMedia
        || player.mediaStatus === MediaPlayer.BufferedMedia
        || player.mediaStatus === MediaPlayer.BufferingMedia
        || player.mediaStatus === MediaPlayer.EndOfMedia
    )
    // True once a decoded frame can cover the still underneath (sourceRect is empty until then).
    readonly property bool showingFrame: frameReady && !hasError && videoOut.sourceRect.width > 0
    readonly property int positionMs: player.position
    readonly property int durationMs: player.duration
    readonly property bool shouldLoop: !root.livePhotoMode && player.duration > 0 && player.duration <= 15000

    signal livePlaybackFinished()
    signal livePlaybackFailed(string message)
    signal muteRequested(bool muted)
    signal playbackFailed()
    property bool showBuffering: false
    readonly property bool buffering: !root.hasError && root.mediaSource.toString() !== ""
        && (player.mediaStatus === MediaPlayer.LoadingMedia
            || player.mediaStatus === MediaPlayer.StalledMedia
            || (player.mediaStatus === MediaPlayer.BufferingMedia && !root.paused))
    onBufferingChanged: if (!buffering) showBuffering = false
    onVisibleChanged: if (!visible) showBuffering = false

    Timer {
        interval: 500
        running: root.buffering && root.visible
        onTriggered: root.showBuffering = true
    }

    Rectangle {
        objectName: "videoBufferingStatus"
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.bottom: parent.bottom
        anchors.bottomMargin: 76
        width: bufferingRow.implicitWidth + 24
        height: 36
        radius: Math.min(8, root.cornerRadius)
        color: root.surfaceColor
        visible: root.showBuffering && !root.livePhotoMode
        z: 2
        RowLayout {
            id: bufferingRow
            anchors.centerIn: parent
            spacing: 8
            BusyIndicator { implicitWidth: 18; implicitHeight: 18; running: parent.parent.visible }
            Label { text: qsTr("Buffering…"); color: root.foregroundColor; font.pixelSize: 13 }
        }
    }

    function formatTime(ms) {
        const totalSec = Math.max(0, Math.floor((ms || 0) / 1000))
        const hours = Math.floor(totalSec / 3600)
        const mins = Math.floor((totalSec % 3600) / 60)
        const secs = totalSec % 60
        const pad = function(n) { return n < 10 ? "0" + n : "" + n }
        if (hours > 0)
            return hours + ":" + pad(mins) + ":" + pad(secs)
        return mins + ":" + pad(secs)
    }

    function togglePlayPause() {
        if (player.playbackState === MediaPlayer.PlayingState) {
            player.pause()
        } else {
            if (player.mediaStatus === MediaPlayer.EndOfMedia
                    || (player.duration > 0 && player.position >= player.duration)) {
                player.position = 0
            }
            player.play()
        }
    }

    function seekBy(deltaMs) {
        if (!player.seekable || player.duration <= 0)
            return
        const target = Math.max(0, Math.min(player.duration, player.position + deltaMs))
        player.position = target
    }

    function stepFrame(direction) {
        if (!player.seekable || player.duration <= 0)
            return
        if (player.playbackState === MediaPlayer.PlayingState)
            player.pause()
        const stepMs = 34
        const target = Math.max(0, Math.min(player.duration, player.position + (direction >= 0 ? stepMs : -stepMs)))
        player.position = target
    }

    function toggleMute() {
        root.muteRequested(!root.muted)
    }

    function stopPlayback() {
        player.stop()
        player.source = ""
    }

    Component.onCompleted: {
        if (player.source.toString() !== "" && root.autoPlay && player.playbackState !== MediaPlayer.PlayingState)
            player.play()
    }

    Component.onDestruction: {
        player.stop()
        player.source = ""
    }

    AudioOutput {
        id: audioOut
        muted: root.muted
    }

    MediaPlayer {
        id: player
        objectName: "mediaPlayer"
        source: root.mediaSource
        videoOutput: videoOut
        audioOutput: audioOut
        loops: root.shouldLoop ? MediaPlayer.Infinite : 1

        onSourceChanged: {
            seekSlider.value = 0
            if (source.toString() !== "" && root.autoPlay)
                play()
        }

        onPositionChanged: function(pos) {
            if (!seekSlider.pressed)
                seekSlider.value = pos
        }

        onMediaStatusChanged: {
            if (root.livePhotoMode && mediaStatus === MediaPlayer.EndOfMedia)
                root.livePlaybackFinished()
        }

        onErrorOccurred: function(_error, errorString) {
            if (root.livePhotoMode) {
                root.livePlaybackFailed(errorString)
                root.livePlaybackFinished()
            } else {
                root.playbackFailed()
            }
        }
    }

    VideoOutput {
        id: videoOut
        objectName: "videoOutput"
        anchors.fill: parent
        fillMode: VideoOutput.PreserveAspectFit
        visible: root.frameReady && !root.hasError
        // endOfStreamPolicy requires Qt 6.9+; set dynamically so Qt 6.4-6.8 still loads video.
        Component.onCompleted: {
            if ("endOfStreamPolicy" in videoOut && VideoOutput.KeepLastFrame !== undefined)
                videoOut.endOfStreamPolicy = VideoOutput.KeepLastFrame
        }
    }

    // Click on the video surface toggles play/pause (disabled in Live Photo mode so press-and-hold works).
    MouseArea {
        objectName: "videoClickSurface"
        anchors.fill: parent
        enabled: !root.livePhotoMode && !root.hasError
        onClicked: root.togglePlayPause()
    }

    // Playback error overlay (only for regular videos; Live Photo errors fall back to still + banner).
    Rectangle {
        id: errorBanner
        objectName: "videoPlaybackError"
        visible: !root.livePhotoMode && root.hasError
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.bottom: parent.bottom
        anchors.bottomMargin: 20
        width: Math.min(parent.width - 48, errLabel.implicitWidth + 28)
        height: errLabel.implicitHeight + 18
        radius: Math.max(6, Math.min(10, root.cornerRadius))
        color: root.surfaceColor
        border.color: root.borderColor
        border.width: 1

        Label {
            id: errLabel
            anchors.centerIn: parent
            width: Math.min(implicitWidth, root.width - 76)
            wrapMode: Text.Wrap
            horizontalAlignment: Text.AlignHCenter
            font.pixelSize: 13
            color: root.foregroundColor
            textFormat: Text.PlainText
            text: root.playbackError !== ""
                  ? qsTr("Playback error: %1").arg(root.playbackError)
                  : qsTr("Could not play this video.")
        }
    }

    // Floating video control bar (hidden in Live Photo mode).
    Rectangle {
        id: controlsBar
        objectName: "videoControlsBar"
        visible: !root.livePhotoMode && !root.hasError
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.bottom: parent.bottom
        anchors.bottomMargin: 16
        width: Math.min(parent.width - 32, 620)
        height: 46
        radius: Math.max(8, Math.min(14, root.cornerRadius + 4))
        color: root.surfaceColor
        opacity: 0.94
        border.color: root.borderColor
        border.width: 1
        LayoutMirroring.enabled: false

        RowLayout {
            anchors.fill: parent
            anchors.leftMargin: 10
            anchors.rightMargin: 12
            spacing: 8

            Button {
                id: playPauseBtn
                objectName: "videoPlayPauseButton"
                implicitWidth: 34
                implicitHeight: 30
                leftPadding: 0
                rightPadding: 0
                topPadding: 0
                bottomPadding: 0
                focusPolicy: Qt.NoFocus
                Accessible.role: Accessible.Button
                Accessible.name: root.playing ? qsTr("Pause") : qsTr("Play")
                onClicked: root.togglePlayPause()
                background: Rectangle {
                    radius: Math.min(6, root.cornerRadius)
                    color: playPauseBtn.down ? root.accentColor : "transparent"
                    border.color: playPauseBtn.hovered ? root.borderColor : "transparent"
                    border.width: 1
                }
                contentItem: Label {
                    text: root.playing ? "❚❚" : "▶"
                    font.pixelSize: 12
                    color: playPauseBtn.down ? root.accentForegroundColor : root.foregroundColor
                    horizontalAlignment: Text.AlignHCenter
                    verticalAlignment: Text.AlignVCenter
                }
            }

            Label {
                objectName: "videoPositionLabel"
                text: root.formatTime(seekSlider.pressed ? seekSlider.value : player.position)
                font.pixelSize: 12
                font.family: "monospace"
                color: root.foregroundColor
                Layout.minimumWidth: 38
                horizontalAlignment: Text.AlignRight
            }

            Slider {
                id: seekSlider
                objectName: "videoSeekSlider"
                Layout.fillWidth: true
                from: 0
                to: Math.max(1, player.duration)
                enabled: player.seekable && player.duration > 0
                focusPolicy: Qt.NoFocus
                Accessible.role: Accessible.Slider
                Accessible.name: qsTr("Seek position")
                onMoved: player.position = Math.round(value)
            }

            Label {
                objectName: "videoDurationLabel"
                text: root.formatTime(player.duration)
                font.pixelSize: 12
                font.family: "monospace"
                color: root.mutedColor
                Layout.minimumWidth: 38
            }

            Button {
                id: muteBtn
                objectName: "videoMuteButton"
                implicitWidth: Math.max(52, muteLbl.implicitWidth + 20)
                implicitHeight: 30
                leftPadding: 10
                rightPadding: 10
                topPadding: 0
                bottomPadding: 0
                focusPolicy: Qt.NoFocus
                Accessible.role: Accessible.Button
                Accessible.name: root.muted ? qsTr("Unmute") : qsTr("Mute")
                onClicked: root.toggleMute()
                background: Rectangle {
                    radius: Math.min(6, root.cornerRadius)
                    color: root.muted ? root.accentColor : "transparent"
                    border.color: muteBtn.hovered || root.muted ? root.borderColor : "transparent"
                    border.width: 1
                }
                contentItem: Label {
                    id: muteLbl
                    text: root.muted ? qsTr("Muted") : qsTr("Mute")
                    font.pixelSize: 12
                    font.bold: root.muted
                    color: root.muted ? root.accentForegroundColor : root.foregroundColor
                    horizontalAlignment: Text.AlignHCenter
                    verticalAlignment: Text.AlignVCenter
                }
            }
        }
    }
}
