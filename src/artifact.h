#pragma once

#include "runnable.h"
#include <QString>

namespace nsr {

struct ArtifactInfo {
    QString executable;
    QString manifest;
    bool exists = false;
    bool current = false;
};

class GameArtifactManager {
  public:
    explicit GameArtifactManager(QString cacheRoot = {});
    ArtifactInfo inspect(const QString &swfPath) const;
    QString ensure(const QString &swfPath, const QString &builderExecutable) const;
    QString artifactPath(const QString &swfPath) const;
    QString manifestPath(const QString &swfPath) const;

  private:
    QString cacheRoot;
};

} // namespace nsr
