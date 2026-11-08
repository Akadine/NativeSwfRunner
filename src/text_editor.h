#pragma once
#include <QString>
#include <QJsonObject>

namespace nsr {
class TextEditor {
  public:
    explicit TextEditor(QString value = {});
    bool handleKey(int key, int modifiers = 0);
    bool insertText(const QString &value);
    QString takeSubmission();
    const QString &value() const { return text; }
    int cursor() const { return cursorPosition; }
    bool insertMode() const { return overwrite; }
    bool hasSelection() const { return selectionAnchor != cursorPosition; }
    void setValue(QString value);
    void setSubmitOnEnter(bool value) { submitOnEnter = value; }
    void setMaxLength(int value) { maxLength = value; setValue(text); }
    QJsonObject state() const;
    void restoreState(const QJsonObject &state);

  private:
    QString text;
    int cursorPosition = 0;
    bool overwrite = false;
    bool submitOnEnter = true;
    int maxLength = -1;
    int selectionAnchor = 0;
    QString submission;
};
} // namespace nsr
