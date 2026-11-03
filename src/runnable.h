#pragma once

#include <QByteArray>
#include <QString>

namespace nsr {

class RunnableManifest {
  public:
    QString swfPath;
    QByteArray swfSha256;
    QString target;
    QString compiler;

    void write(const QString &path) const;
    static RunnableManifest read(const QString &path);
    QString resolveSwf(const QString &manifestPath) const;
};

} // namespace nsr
