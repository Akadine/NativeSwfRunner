#include "text_editor.h"
#include <algorithm>
namespace nsr {
TextEditor::TextEditor(QString value) : text(std::move(value)), cursorPosition(text.size()) {}
void TextEditor::setValue(QString value) {
    text = std::move(value);
    cursorPosition = std::clamp(cursorPosition, 0, int(text.size()));
}
bool TextEditor::handleKey(int key) {
    const auto length = int(text.size());
    if (key == 37) cursorPosition = std::max(0, cursorPosition - 1);
    else if (key == 39) cursorPosition = std::min(length, cursorPosition + 1);
    else if (key == 36) cursorPosition = 0;
    else if (key == 35) cursorPosition = length;
    else if (key == 45) overwrite = !overwrite;
    else if (key == 8) {
        if (cursorPosition > 0) { text.remove(cursorPosition - 1, 1); --cursorPosition; }
    } else if (key == 46) {
        if (cursorPosition < int(text.size())) text.remove(cursorPosition, 1);
    } else if (key == 13) {
        submission = text;
        text.clear();
        cursorPosition = 0;
    } else if (key == 32 || (key >= 33 && key <= 126)) {
        const QChar ch{ushort(key)};
        if (overwrite && cursorPosition < int(text.size())) text[cursorPosition] = ch;
        else text.insert(cursorPosition, ch);
        ++cursorPosition;
    } else return false;
    return true;
}
QString TextEditor::takeSubmission() {
    auto result = std::move(submission);
    submission.clear();
    return result;
}
} // namespace nsr
