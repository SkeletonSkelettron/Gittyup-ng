import QtQuick
import QtQuick.Layouts
import Gittyup
import "SettingsSearch.js" as Search

// A labeled setting. The controls are laid out in a column on the right.
RowLayout {
    id: root

    property string label
    property string hint
    // More words that find the setting, like the options of a combo box.
    property string keywords
    // Set this instead of 'visible', which depends on the search as well.
    property bool available: true

    property bool matches: true
    property var searchWords: []

    default property alias content: controls.data

    // Hide the setting unless its texts, together with the titles above it,
    // have all the words. Returns the number of settings that are shown.
    function search(words, titles) {
        searchWords = words
        matches = Search.matches([titles, label, hint, keywords, controlTexts(controls)].join(" "), words)
        return available && matches ? 1 : 0
    }

    // The texts of the controls, without what was typed or chosen in them.
    function controlTexts(item) {
        let texts = ""
        for (let i = 0; i < item.children.length; ++i) {
            const child = item.children[i]
            if (child instanceof TextField || child instanceof ComboBox || child instanceof SpinBox)
                continue

            if (child instanceof CheckBox)
                child.searchWords = searchWords

            texts += " " + (typeof child.text === "string" ? child.text.replace(/<[^>]*>/g, "")
                                                           : controlTexts(child))
        }
        return texts
    }

    visible: available && matches
    Layout.fillWidth: true
    spacing: 16

    // Marks the words of the search.
    component SearchedText: Text {
        property string plain

        Layout.fillWidth: true
        textFormat: root.searchWords.length ? Text.StyledText : Text.PlainText
        text: root.searchWords.length ? Search.marked(plain, root.searchWords, Theme.accent) : plain
        wrapMode: Text.Wrap
    }

    ColumnLayout {
        Layout.preferredWidth: 190
        Layout.maximumWidth: 190
        Layout.alignment: Qt.AlignTop
        Layout.topMargin: 7
        spacing: 2

        SearchedText {
            plain: root.label
            color: Theme.text
            font.pixelSize: 13
        }

        SearchedText {
            visible: root.hint !== ""
            plain: root.hint
            color: Theme.textMuted
            font.pixelSize: 11
        }
    }

    ColumnLayout {
        id: controls

        Layout.fillWidth: true
        Layout.alignment: Qt.AlignTop
        spacing: 10
    }
}
