import QtQuick
import QtQuick.Controls.Basic as Controls
import QtQuick.Layouts
import Gittyup
import "SettingsSearch.js" as Search

// Settings in sections, with a sidebar to switch between them. Each section
// has a 'title', an 'icon' and a 'description', and 'pages' holds the
// component of each section. The search shows the settings of all the sections
// that match, and they can be changed there.
Rectangle {
    id: root

    property string title
    property var sections: []
    property var pages: []
    property int current: 0
    // Sections that are left out of the sidebar.
    property var hiddenSections: []
    property string sideButtonText
    property string sideButtonIcon
    property string sideButtonTip

    // The words of the search, and how many settings of each section match.
    property var searchWords: []
    property var matchCounts: []
    readonly property bool searching: searchWords.length > 0
    readonly property int matchCount: matchCounts.reduce((sum, count) => sum + count, 0)

    function search(text) {
        // This creates the pages of the results.
        searchWords = Search.words(text)
        matchCounts = sections.map((section, index) => {
            const result = results.itemAt(index)
            return result ? result.search() : 0
        })
        flickable.contentY = 0
    }

    // Leaves the search as well.
    function showSection(index) {
        root.sectionSelected(index)
        if (root.searching)
            searchField.clear()
    }

    onCurrentChanged: {
        if (root.searching)
            searchField.clear()
    }

    // Called by QmlDialog once the dialog is shown. Nothing is edited yet.
    function focusInitialItem() {
        root.forceActiveFocus()
    }

    signal sectionSelected(int index)
    signal sideButtonClicked()
    signal closeRequested()

    implicitWidth: 880
    implicitHeight: 620
    color: Theme.panel
    focus: true

    Keys.onEscapePressed: root.closeRequested()
    Keys.onPressed: (event) => {
        if (event.matches(StandardKey.Find)) {
            searchField.focusInput()
            event.accepted = true
        }
    }

    RowLayout {
        anchors.fill: parent
        spacing: 0

        // Navigation.
        Rectangle {
            Layout.preferredWidth: 210
            Layout.fillHeight: true
            color: Theme.sidebar

            ColumnLayout {
                anchors.fill: parent
                anchors.margins: 12
                spacing: 2

                Text {
                    Layout.fillWidth: true
                    Layout.leftMargin: 8
                    Layout.topMargin: 6
                    Layout.bottomMargin: 12
                    text: root.title
                    elide: Text.ElideRight
                    color: Theme.text
                    font.pixelSize: 18
                    font.weight: Font.Bold
                }

                FilterField {
                    id: searchField

                    objectName: "settingsSearch"
                    Layout.fillWidth: true
                    Layout.bottomMargin: 10
                    placeholder: qsTr("Search settings")
                    onEdited: (text) => root.search(text)
                    // The next Escape closes the dialog.
                    onCleared: root.forceActiveFocus()
                }

                Repeater {
                    model: root.sections

                    delegate: Rectangle {
                        id: navItem

                        required property int index
                        required property var modelData

                        readonly property bool currentItem: !root.searching && root.current === index
                        readonly property int matchCount: root.searching ? root.matchCounts[index] ?? 0 : 0

                        Layout.fillWidth: true
                        visible: root.hiddenSections.indexOf(index) < 0
                        implicitHeight: 34
                        opacity: root.searching && matchCount === 0 ? 0.45 : 1
                        radius: 6
                        color: currentItem ? Qt.rgba(Theme.accent.r, Theme.accent.g, Theme.accent.b, 0.16)
                                           : navMouse.containsMouse ? Theme.hover : "transparent"

                        Rectangle {
                            visible: navItem.currentItem
                            anchors.left: parent.left
                            anchors.verticalCenter: parent.verticalCenter
                            width: 3
                            height: 16
                            radius: 1.5
                            color: Theme.accent
                        }

                        Row {
                            anchors.left: parent.left
                            anchors.leftMargin: 12
                            anchors.verticalCenter: parent.verticalCenter
                            spacing: 10

                            Icon {
                                anchors.verticalCenter: parent.verticalCenter
                                name: navItem.modelData.icon
                                size: 16
                                color: navItem.currentItem ? Theme.accent : Theme.textMuted
                            }

                            Text {
                                anchors.verticalCenter: parent.verticalCenter
                                text: navItem.modelData.title
                                color: navItem.currentItem ? Theme.text : Theme.textMuted
                                font.pixelSize: 13
                                font.weight: navItem.currentItem ? Font.DemiBold : Font.Normal
                            }
                        }

                        Text {
                            visible: navItem.matchCount > 0
                            anchors.right: parent.right
                            anchors.rightMargin: 12
                            anchors.verticalCenter: parent.verticalCenter
                            text: navItem.matchCount
                            color: Theme.accent
                            font.pixelSize: 11
                            font.weight: Font.DemiBold
                        }

                        MouseArea {
                            id: navMouse

                            anchors.fill: parent
                            hoverEnabled: true
                            cursorShape: Qt.PointingHandCursor
                            onClicked: root.showSection(navItem.index)
                        }
                    }
                }

                Item { Layout.fillHeight: true }

                PushButton {
                    Layout.fillWidth: true
                    visible: root.sideButtonText !== ""
                    icon: root.sideButtonIcon
                    text: root.sideButtonText
                    tip: root.sideButtonTip
                    onClicked: root.sideButtonClicked()
                }
            }
        }

        Rectangle {
            Layout.fillHeight: true
            width: 1
            color: Theme.border
        }

        // Content.
        ColumnLayout {
            Layout.fillWidth: true
            Layout.fillHeight: true
            spacing: 0

            ColumnLayout {
                Layout.fillWidth: true
                Layout.leftMargin: 28
                Layout.rightMargin: 28
                Layout.topMargin: 24
                Layout.bottomMargin: 12
                spacing: 4

                Text {
                    text: root.searching ? qsTr("Search results")
                          : root.sections.length ? root.sections[root.current].title : ""
                    color: Theme.text
                    font.pixelSize: 20
                    font.weight: Font.Bold
                }

                Text {
                    Layout.fillWidth: true
                    text: root.searching
                          ? (root.matchCount === 0 ? qsTr("No settings match.")
                             : root.matchCount === 1 ? qsTr("1 setting matches.")
                             : qsTr("%1 settings match.").arg(root.matchCount))
                          : root.sections.length ? root.sections[root.current].description : ""
                    wrapMode: Text.Wrap
                    color: Theme.textMuted
                    font.pixelSize: 12
                }
            }

            Flickable {
                id: flickable

                Layout.fillWidth: true
                Layout.fillHeight: true
                clip: true
                contentHeight: (root.searching ? resultsLayout.height : loader.height) + 32
                boundsBehavior: Flickable.StopAtBounds

                Controls.ScrollBar.vertical: ThinScrollBar {}

                Loader {
                    id: loader

                    x: 28
                    y: 8
                    width: flickable.width - 56
                    // Loaded again after a search, which may have changed the
                    // same settings.
                    active: !root.searching
                    sourceComponent: root.pages[root.current]
                    onLoaded: flickable.contentY = 0
                }

                ColumnLayout {
                    id: resultsLayout

                    x: 28
                    y: 8
                    width: flickable.width - 56
                    spacing: 24

                    Repeater {
                        id: results

                        model: root.searching ? root.sections.length : 0

                        delegate: ColumnLayout {
                            id: result

                            required property int index

                            readonly property var section: root.sections[index]

                            // Returns the number of settings that match.
                            function search() {
                                const page = pageLoader.item
                                if (!page)
                                    return 0
                                if (page.search)
                                    return page.search(root.searchWords, section.title)

                                let count = 0
                                let settings = false
                                for (let i = 0; i < page.children.length; ++i) {
                                    const child = page.children[i]
                                    if (child instanceof SettingSection) {
                                        settings = true
                                        count += child.search(root.searchWords, section.title)
                                    }
                                }

                                // A page like the remotes is a single list.
                                if (!settings)
                                    count = Search.matches(section.title + " " + section.description,
                                                           root.searchWords) ? 1 : 0
                                return count
                            }

                            Layout.fillWidth: true
                            visible: (root.matchCounts[index] ?? 0) > 0
                            spacing: 14

                            // Goes to the section.
                            Row {
                                spacing: 8

                                Icon {
                                    anchors.verticalCenter: parent.verticalCenter
                                    name: result.section.icon
                                    size: 16
                                    color: Theme.accent
                                }

                                Text {
                                    anchors.verticalCenter: parent.verticalCenter
                                    text: result.section.title
                                    color: headerMouse.containsMouse ? Theme.accent : Theme.text
                                    font.pixelSize: 15
                                    font.weight: Font.DemiBold

                                    MouseArea {
                                        id: headerMouse

                                        anchors.fill: parent
                                        hoverEnabled: true
                                        cursorShape: Qt.PointingHandCursor
                                        onClicked: root.showSection(result.index)
                                    }
                                }
                            }

                            Loader {
                                id: pageLoader

                                Layout.fillWidth: true
                                active: root.hiddenSections.indexOf(result.index) < 0
                                sourceComponent: root.pages[result.index]
                            }
                        }
                    }
                }
            }

            Rectangle {
                Layout.fillWidth: true
                height: 1
                color: Theme.border
            }

            RowLayout {
                Layout.fillWidth: true
                Layout.margins: 14
                Layout.leftMargin: 28
                Layout.rightMargin: 20

                Text {
                    Layout.fillWidth: true
                    text: qsTr("Changes are saved right away.")
                    color: Theme.textMuted
                    font.pixelSize: 12
                }

                PushButton {
                    implicitHeight: 32
                    minimumWidth: 88
                    primary: true
                    text: qsTr("Done")
                    onClicked: root.closeRequested()
                }
            }
        }
    }
}
