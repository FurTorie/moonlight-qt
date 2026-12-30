import QtQuick 2.9
import QtQuick.Controls 2.2

// One of several exclusive choices
AbstractButton {
    id: choice

    property bool selected: false

    leftPadding: 16
    rightPadding: 16
    topPadding: 9
    bottomPadding: 9
    hoverEnabled: true
    Keys.onReturnPressed: clicked()
    Keys.onEnterPressed: clicked()

    contentItem: Label {
        text: choice.text
        font.pointSize: 11
        color: choice.selected ? "#10202c" : "white"
        horizontalAlignment: Text.AlignHCenter
    }

    background: Rectangle {
        radius: 6
        color: choice.selected ? "#7ec8ff" : choice.hovered ? "#5a5a5a" : "#4a4a4a"
        border.width: choice.visualFocus ? 2 : 0
        border.color: "white"
    }
}
