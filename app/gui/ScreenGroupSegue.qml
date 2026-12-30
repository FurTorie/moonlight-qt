import QtQuick 2.0
import QtQuick.Controls 2.2

import ScreenGroup 1.0
import SdlGamepadKeyNavigation 1.0

Item {
    property ScreenGroup group
    property var selected: []

    function started()
    {
        window.visible = false
    }

    function finished(error)
    {
        SdlGamepadKeyNavigation.enable()
        window.visible = true
        stackView.pop()

        if (error) {
            streamSegueErrorDialog.text = error
            streamSegueErrorDialog.quitAfter = false
            streamSegueErrorDialog.open()
        }

        group.destroy()
    }

    StackView.onDeactivating: {
        toolBar.visible = true
    }

    StackView.onActivated: {
        toolBar.visible = false
        SdlGamepadKeyNavigation.disable()

        group.started.connect(started)
        group.finished.connect(finished)
        group.start(selected)
    }

    Column {
        anchors.centerIn: parent
        spacing: 20

        Row {
            anchors.horizontalCenter: parent.horizontalCenter
            spacing: 5

            BusyIndicator {
                id: spinner
                running: visible
            }

            Label {
                height: spinner.height
                text: qsTr("Opening %n screen(s)...", "", selected.length)
                font.pointSize: 20
                verticalAlignment: Text.AlignVCenter
            }
        }

        Label {
            anchors.horizontalCenter: parent.horizontalCenter
            text: qsTr("Press %1 to switch between this computer and the host").arg("Ctrl+Alt+Shift+D")
            font.pointSize: 14
        }
    }
}
