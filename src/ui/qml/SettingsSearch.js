.pragma library

// The search of the settings: PreferencesPage passes the words to the
// sections and the rows, which look for them in their texts.

function words(text) {
    return text.toLowerCase().split(/\s+/).filter(word => word !== "")
}

// Whether the text has all the words.
function matches(text, words) {
    const lower = text.toLowerCase()
    return words.every(word => lower.indexOf(word) >= 0)
}

function escaped(text) {
    return text.replace(/&/g, "&amp;").replace(/</g, "&lt;").replace(/>/g, "&gt;")
}

// The text for Text.StyledText with the words in this color.
function marked(text, words, color) {
    // The longest word first, so that a word that it starts with doesn't win.
    const patterns = words.slice().sort((a, b) => b.length - a.length)
        .map(word => word.replace(/[.*+?^${}()|[\]\\]/g, "\\$&"))
    // The words are at the odd indexes.
    return text.split(new RegExp("(" + patterns.join("|") + ")", "i"))
        .map((part, index) => index % 2
             ? "<b><font color=\"" + color + "\">" + escaped(part) + "</font></b>"
             : escaped(part))
        .join("")
}
