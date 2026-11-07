#pragma once

#include "runnable.h"
#include "abc.h"
#include <QJsonObject>
#include <QString>

namespace nsr {

struct ArtifactInfo {
    QString executable;
    QString manifest;
    QString codeManifest;
    bool exists = false;
    bool current = false;
    bool codeCurrent = false;
};

class GameArtifactManager {
  public:
    explicit GameArtifactManager(QString cacheRoot = {});
    ArtifactInfo inspect(const QString &swfPath) const;
    QString ensure(const QString &swfPath, const QString &builderExecutable) const;
    QString artifactPath(const QString &swfPath) const;
    QString manifestPath(const QString &swfPath) const;
    QString codeManifestPath(const QString &swfPath) const;
    void recordCompilation(const QString &swfPath, const CompileResult &result) const;
    void recordCompilation(const QString &swfPath, const CompileResult &result,
                           const std::vector<Abc> &files) const;
    QJsonObject readCompilationPlan(const QString &swfPath) const;

  private:
    QString cacheRoot;
};

} // namespace nsr
