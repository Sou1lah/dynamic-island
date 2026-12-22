import QtQuick
import QtQuick.Controls as QQC

// Adds Spotify's song to Liked Songs, or takes it out. Before the first sign-in a click asks for it.
ControlButton {
    id: like

    // SpotifyLibrary, or null to leave the button out.
    property var likes: null
    property var player: null
    readonly property bool shown: likes !== null && likes.canLike && player !== null && player.identity === "Spotify"
    readonly property bool liked: shown && likes.connected && likes.liked
    signal signInRequested()

    visible: shown
    iconSize: 18
    iconName: liked ? "heart-filled" : "heart"
    iconColor: liked ? "#ff375f" : palette.placeholderText
    onClicked: likes.connected ? likes.toggle() : signInRequested()

    HoverHandler { id: over }
    QQC.ToolTip.visible: over.hovered
    QQC.ToolTip.delay: 400
    QQC.ToolTip.text: !shown ? "" : !likes.connected ? "Connect Spotify to like songs" : liked ? "Remove from Liked Songs" : "Add to Liked Songs"
}
