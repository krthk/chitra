// qmllint disable import unresolved-type
import QtQuick
import Chitra

// In a file of its own, so that nothing of it loads before a GIF is opened.
GifPlayer {
    path: backend.viewerGifPath
}
