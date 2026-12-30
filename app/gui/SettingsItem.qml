import QtQuick 2.9

// One setting. The search shows it if its text matches.
Column {
    property bool available: true
    property bool matched: true
    property string keywords: ""

    width: parent ? parent.width : 0
    spacing: 5
    visible: available && matched

    function collectText(item) {
        var text = ""
        if (typeof item.text === "string") {
            text += " " + item.text
        }
        for (var i = 0; i < item.children.length; i++) {
            text += collectText(item.children[i])
        }
        return text
    }

    function matches(query) {
        var text = simplify(keywords + " " + collectText(this))
        return query.split(" ").every(function(word) { return text.indexOf(word) >= 0 })
    }

    // Lets "frequence" find "Fréquence"
    function simplify(text) {
        return text.toLowerCase().normalize("NFD").replace(/[\u0300-\u036f]/g, "")
    }
}
