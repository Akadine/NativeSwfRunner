#pragma once
#include <QString>

namespace nsr {
class TextEditor {
  public:
    explicit TextEditor(QString value = {});
    bool handleKey(int key);
    QString takeSubmission();
    const QString &value() const { return text; }
    int cursor() const { return cursorPosition; }
    bool insertMode() const { return overwrite; }
    void setValue(QString value);

  private:
    QString text;
    int cursorPosition = 0;
    bool overwrite = false;
    QString submission;
};
} // namespace nsr
