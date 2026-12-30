import QtQuick 2.9
import QtQuick.Controls 2.2

import StreamingPreferences 1.0
import StatsPreview 1.0

// Shows one screen with the performance overlay, and lets the user choose its corner
Column {
    id: picker

    property var screenInfo
    property bool severalScreens: false
    property int position: StreamingPreferences.statsPosition(screenInfo.name)

    function choose(newPosition) {
        StreamingPreferences.setStatsPosition(screenInfo.name, newPosition)
        position = newPosition
    }

    spacing: 6

    CheckBox {
        text: severalScreens ? qsTr("Show on %1").arg(screenInfo.label) : qsTr("Show on this screen")
        font.pointSize: 11
        checked: picker.position !== StreamingPreferences.SP_HIDDEN
        onToggled: picker.choose(checked ? StreamingPreferences.SP_TOP_LEFT : StreamingPreferences.SP_HIDDEN)
    }

    Rectangle {
        width: picker.width
        height: width * screenInfo.height / Math.max(screenInfo.width, 1)
        radius: 4
        clip: true
        border.color: "#606060"
        gradient: Gradient {
            GradientStop { position: 0.0; color: "#5b7fa6" }
            GradientStop { position: 0.55; color: "#b98a62" }
            GradientStop { position: 1.0; color: "#3c4a35" }
        }

        StatsPreview {
            anchors.fill: parent
            position: picker.position
            severalScreens: picker.severalScreens
            screenWidth: screenInfo.width
        }

        Grid {
            anchors.fill: parent
            columns: 3

            Repeater {
                model: 6

                AbstractButton {
                    id: cell
                    readonly property bool current: picker.position === index
                    width: parent.width / 3
                    height: parent.height / 2
                    onClicked: picker.choose(index)

                    Accessible.name: [qsTr("Top left"), qsTr("Top"), qsTr("Top right"),
                                      qsTr("Bottom left"), qsTr("Bottom"), qsTr("Bottom right")][index]

                    background: Rectangle {
                        color: cell.hovered && !cell.current ? "#30ffffff" : "transparent"
                        border.width: cell.current || cell.visualFocus ? 2 : 0
                        border.color: cell.visualFocus ? "white" : "#7ec8ff"
                    }
                }
            }
        }
    }
}
