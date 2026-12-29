import QtQuick
import QtQuick.Layouts
import Gittyup

// A group of settings with a title.
ColumnLayout {
    id: root

    property string title
    // Set this instead of 'visible', which depends on the search as well.
    property bool available: true

    property bool matches: true

    default property alias content: rows.data

    // Hide the settings that don't match, see SettingRow. Returns the number
    // of settings that are shown.
    function search(words, titles) {
        let count = 0
        for (let i = 0; i < rows.children.length; ++i) {
            const row = rows.children[i]
            if (row instanceof SettingRow)
                count += row.search(words, titles + " " + title)
        }

        matches = count > 0
        return available ? count : 0
    }

    visible: available && matches
    Layout.fillWidth: true
    spacing: 12

    Text {
        visible: root.title !== ""
        text: root.title
        color: Theme.textMuted
        font.pixelSize: 11
        font.weight: Font.DemiBold
        font.letterSpacing: 0.8
        font.capitalization: Font.AllUppercase
    }

    ColumnLayout {
        id: rows

        Layout.fillWidth: true
        spacing: 14
    }

    Rectangle {
        Layout.fillWidth: true
        Layout.topMargin: 6
        height: 1
        color: Theme.border
    }
}
