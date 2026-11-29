import QtQuick
import org.kde.plasma.plasmoid

WallpaperItem {
    id: wallpaper
    loading: picture.status !== Image.Ready
    Image {
        id: picture
        anchors.fill: parent
        source: "file:///usr/share/wallpapers/Next/contents/images/1920x1080.png"
        fillMode: Image.PreserveAspectCrop
        asynchronous: false
        cache: true
        onStatusChanged: console.log("HBOS_BREEZE_NEXT status=" + status + " size=" + implicitWidth + "x" + implicitHeight + " source=" + source)
    }
}
