#include "text_editor.h"
#include <algorithm>
namespace nsr {
TextEditor::TextEditor(QString value)
    : text(std::move(value)), cursorPosition(text.size()), selectionAnchor(cursorPosition) {}
void TextEditor::setValue(QString value) {
    text = std::move(value);
    cursorPosition = std::clamp(cursorPosition, 0, int(text.size()));
}
QJsonObject TextEditor::state() const {
    return {{"value", text}, {"cursor", cursorPosition}, {"insert", overwrite},
            {"submission", submission}, {"submitOnEnter", submitOnEnter}};
}
void TextEditor::restoreState(const QJsonObject &state) {
    if (state.value("value").isString())
        text = state.value("value").toString();
    cursorPosition = std::clamp(state.value("cursor").toInt(text.size()), 0, int(text.size()));
    selectionAnchor = cursorPosition;
    overwrite = state.value("insert").toBool(false);
    submission = state.value("submission").toString();
    submitOnEnter = state.value("submitOnEnter").toBool(true);
}
bool TextEditor::insertText(const QString &value) {
    if (value.isEmpty())
        return false;
    if (hasSelection()) {
        const auto begin = std::min(selectionAnchor, cursorPosition);
        text.remove(begin, std::abs(selectionAnchor - cursorPosition));
        cursorPosition = begin;
    }
    if (overwrite && cursorPosition < int(text.size()))
        text.replace(cursorPosition, std::min(value.size(), text.size() - cursorPosition), value);
    else
        text.insert(cursorPosition, value);
    cursorPosition += value.size();
    selectionAnchor = cursorPosition;
    return true;
}
bool TextEditor::handleKey(int key, int modifiers) {
    const auto length = int(text.size());
    const bool shift = modifiers & 0x02000000;
    const auto oldCursor = cursorPosition;
    if (key == 65 && (modifiers & 0x04000000)) {
        selectionAnchor = 0;
        cursorPosition = length;
    } else if (key == 37) cursorPosition = std::max(0, cursorPosition - 1);
    else if (key == 39) cursorPosition = std::min(length, cursorPosition + 1);
    else if (key == 36) cursorPosition = 0;
    else if (key == 35) cursorPosition = length;
    else if (key == 45) overwrite = !overwrite;
    else if (key == 8) {
        if (hasSelection()) {
            const auto begin = std::min(selectionAnchor, cursorPosition);
            text.remove(begin, std::abs(selectionAnchor - cursorPosition));
            cursorPosition = begin;
        } else if (cursorPosition > 0) { text.remove(cursorPosition - 1, 1); --cursorPosition; }
    } else if (key == 46) {
        if (hasSelection()) {
            const auto begin = std::min(selectionAnchor, cursorPosition);
            text.remove(begin, std::abs(selectionAnchor - cursorPosition));
            cursorPosition = begin;
        } else if (cursorPosition < int(text.size())) text.remove(cursorPosition, 1);
    } else if (key == 13 && !submitOnEnter) {
        text.insert(cursorPosition, '\n');
        ++cursorPosition;
    } else if (key == 13) {
        submission = text;
        text.clear();
        cursorPosition = 0;
    } else if (key == 32 || (key >= 33 && key <= 126)) {
        const QChar ch{ushort(key)};
        if (hasSelection()) {
            const auto begin = std::min(selectionAnchor, cursorPosition);
            text.remove(begin, std::abs(selectionAnchor - cursorPosition));
            cursorPosition = begin;
            text.insert(cursorPosition, ch);
        } else if (overwrite && cursorPosition < int(text.size())) text[cursorPosition] = ch;
        else text.insert(cursorPosition, ch);
        ++cursorPosition;
    } else return false;
    if (!shift && !(key == 65 && (modifiers & 0x04000000)))
        selectionAnchor = cursorPosition;
    else if (shift && oldCursor == selectionAnchor)
        selectionAnchor = oldCursor;
    return true;
}
QString TextEditor::takeSubmission() {
    auto result = std::move(submission);
    submission.clear();
    return result;
}
} // namespace nsr
