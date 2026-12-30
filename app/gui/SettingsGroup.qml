import QtQuick 2.9
import QtQuick.Controls 2.2

// Titled card with SettingsItems, shown in one section or when the search finds something in it
Rectangle {
    id: group

    property string section
    property string title
    property bool selected: false
    default property alias items: content.data

    width: parent ? parent.width : 0
    height: visible ? content.height + titleLabel.height + 34 : 0
    radius: 8
    color: "#3a3a3a"
    visible: selected

    function search(query) {
        var found = false
        var titleWords = title.toLowerCase().normalize("NFD").replace(/[\u0300-\u036f]/g, "")
        var titleMatches = query !== "" && query.split(" ").every(function(word) { return titleWords.indexOf(word) >= 0 })
        for (var i = 0; i < content.children.length; i++) {
            var item = content.children[i]
            if (item.matches) {
                item.matched = query === "" || titleMatches || item.matches(query)
                found = found || (item.matched && item.available)
            }
        }
        return found
    }

    Label {
        id: titleLabel
        x: 16
        y: 12
        width: parent.width - 32
        text: group.title
        color: "#7ec8ff"
        font.pointSize: 13
        font.bold: true
        wrapMode: Text.Wrap
    }

    Column {
        id: content
        x: 16
        width: parent.width - 32
        anchors.top: titleLabel.bottom
        anchors.topMargin: 10
        spacing: 10
    }
}
