import QtQuick
import QtQuick.Effects

Item {
    id: root

    property url source: "libreconnect_logo_1024.png"
    property real cornerRadius: width * 0.22
    property int sourcePixelWidth: Math.min(256, Math.max(96, Math.round(width * 2)))
    property int sourcePixelHeight: Math.min(256, Math.max(96, Math.round(height * 2)))

    Image {
        id: logoSource
        anchors.fill: parent
        source: root.source
        sourceSize.width: root.sourcePixelWidth
        sourceSize.height: root.sourcePixelHeight
        fillMode: Image.PreserveAspectFit
        smooth: true
        mipmap: true
        visible: false
        layer.enabled: true
    }

    Rectangle {
        id: logoMask
        anchors.fill: parent
        radius: root.cornerRadius
        color: "white"
        antialiasing: true
        visible: false
        layer.enabled: true
    }

    MultiEffect {
        anchors.fill: parent
        source: logoSource
        visible: logoSource.status === Image.Ready
        maskEnabled: true
        maskSource: logoMask
    }
}
