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
    property real surfaceScale: 1.0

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
    onMediaSourceChanged: {
        showBuffering = false
        if (root.buffering && root.visible)
            bufferingTimer.restart()
        else
            bufferingTimer.stop()
    }

    Timer {
        id: bufferingTimer
        interval: 500
        repeat: false
        running: root.buffering && root.visible
        onTriggered: root.showBuffering = true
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
        objectName: "videoAudioOutput"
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

    // Floating video control bar (hidden in Live Photo mode).
    Rectangle {
        id: controlsBar
        objectName: "videoControlsBar"
        visible: !root.livePhotoMode && !root.hasError
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.bottom: parent.bottom
        anchors.bottomMargin: 16
        width: Math.min(parent.width - 32, Math.round(620 + (root.surfaceScale - 1.0) * 630))
        height: Math.round(46 + (root.surfaceScale - 1.0) * 18)
        readonly property bool compactMute: width < 360
        radius: Math.min(14, root.cornerRadius)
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
                topInset: 0
                bottomInset: 0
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
                implicitWidth: controlsBar.compactMute ? 32 : Math.max(52, muteLbl.implicitWidth + 20)
                implicitHeight: 30
                leftPadding: controlsBar.compactMute ? 0 : 10
                rightPadding: controlsBar.compactMute ? 0 : 10
                topPadding: 0
                bottomPadding: 0
                topInset: 0
                bottomInset: 0
                focusPolicy: Qt.NoFocus
                Accessible.role: Accessible.Button
                Accessible.name: root.muted ? qsTr("Unmute") : qsTr("Mute")
                ToolTip.visible: hovered && controlsBar.compactMute
                ToolTip.delay: 400
                ToolTip.text: Accessible.name + " (M)"
                onClicked: root.toggleMute()
                background: Rectangle {
                    radius: Math.min(6, root.cornerRadius)
                    color: root.muted ? root.accentColor : "transparent"
                    border.color: muteBtn.hovered || root.muted ? root.borderColor : "transparent"
                    border.width: 1
                }
                contentItem: Item {
                    id: muteContent
                    readonly property color iconColor: root.muted ? root.accentForegroundColor : root.foregroundColor
                    Label {
                        id: muteLbl
                        visible: !controlsBar.compactMute
                        anchors.centerIn: parent
                        text: root.muted ? qsTr("Muted") : qsTr("Mute")
                        font.pixelSize: 12
                        font.bold: root.muted
                        color: muteContent.iconColor
                        horizontalAlignment: Text.AlignHCenter
                        verticalAlignment: Text.AlignVCenter
                    }
                    Item {
                        objectName: "videoMuteIcon"
                        visible: controlsBar.compactMute
                        anchors.centerIn: parent
                        width: 16
                        height: 14
                        // Speaker body
                        Rectangle {
                            x: 1; y: 4
                            width: 4; height: 6; radius: 0.5
                            color: muteContent.iconColor
                        }
                        Rectangle {
                            x: 4; y: 2
                            width: 3; height: 10; radius: 1
                            color: muteContent.iconColor
                        }
                        // Sound waves (unmuted) or diagonal slash (muted)
                        Rectangle {
                            visible: !root.muted
                            x: 9; y: 4
                            width: 1.5; height: 6; radius: 0.75
                            color: muteContent.iconColor
                        }
                        Rectangle {
                            visible: !root.muted
                            x: 12; y: 2
                            width: 1.5; height: 10; radius: 0.75
                            color: muteContent.iconColor
                        }
                        Rectangle {
                            visible: root.muted
                            x: 8; y: 6.25
                            width: 7; height: 1.5; radius: 0.75
                            rotation: 45
                            color: muteContent.iconColor
                        }
                        Rectangle {
                            visible: root.muted
                            x: 8; y: 6.25
                            width: 7; height: 1.5; radius: 0.75
                            rotation: -45
                            color: muteContent.iconColor
                        }
                    }
                }
            }
        }
    }
}
