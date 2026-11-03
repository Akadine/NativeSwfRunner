#pragma once

#include <QStringList>

namespace nsr {

// Discovers user-provided SWFs without coupling the runner window to filesystem layout.
// A different front end can reuse this class or provide its own source of movie paths.
class SwfLibrary {
  public:
    SwfLibrary(QString currentDirectory, QString applicationDirectory);

    QStringList directories() const;
    QStringList files() const;

  private:
    QString currentDirectory;
    QString applicationDirectory;
};

} // namespace nsr
