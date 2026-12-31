import QtQuick 2.0
import QtQuick.Controls 2.2

// First page of a Moonlight started by ScreenGroup, which shows the progress and the errors
Item {
    function onSessionCreated(appName, session) {
        var component = Qt.createComponent("StreamSegue.qml")
        stackView.push(component.createObject(stackView, {
            "appName": appName,
            "session": session,
            "quitAfter": true
        }))
    }

    property bool executed: false

    StackView.onActivated: {
        if (!executed) {
            executed = true
            toolBar.visible = false
            launcher.sessionCreated.connect(onSessionCreated)
            launcher.execute()
        }
    }
}
