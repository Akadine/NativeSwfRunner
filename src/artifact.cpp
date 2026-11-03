#include "artifact.h"

#include "runnable.h"
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>

namespace nsr {

GameArtifactManager::GameArtifactManager(QString root) : cacheRoot(std::move(root)) {
    if (cacheRoot.isEmpty())
        cacheRoot = QDir::temp().filePath("NativeSwfRunner/games");
}

static QString swfHash(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    return QString::fromLatin1(
        QCryptographicHash::hash(file.readAll(), QCryptographicHash::Sha256).toHex());
}

QString GameArtifactManager::artifactPath(const QString &swfPath) const {
    const auto hash = swfHash(swfPath);
    if (hash.isEmpty())
        return {};
    QDir dir(cacheRoot);
    return dir.filePath(hash + ".native");
}

QString GameArtifactManager::manifestPath(const QString &swfPath) const {
    const auto hash = swfHash(swfPath);
    if (hash.isEmpty())
        return {};
    QDir dir(cacheRoot);
    return dir.filePath(hash + ".nsr-run");
}

ArtifactInfo GameArtifactManager::inspect(const QString &swfPath) const {
    ArtifactInfo result{artifactPath(swfPath), manifestPath(swfPath)};
    result.exists = !result.executable.isEmpty() && QFileInfo::exists(result.executable);
    if (!QFileInfo::exists(result.manifest))
        return result;
    try {
        const auto manifest = RunnableManifest::read(result.manifest);
        QFile source(swfPath);
        if (!source.open(QIODevice::ReadOnly))
            return result;
        const auto hash = QCryptographicHash::hash(source.readAll(), QCryptographicHash::Sha256);
        result.current = manifest.swfSha256 == hash;
    } catch (...) {
        result.current = false;
    }
    return result;
}

QString GameArtifactManager::ensure(const QString &swfPath,
                                    const QString &builderExecutable) const {
    const auto target = artifactPath(swfPath);
    if (target.isEmpty())
        return {};
    QDir().mkpath(cacheRoot);
    const QFileInfo sourceInfo(builderExecutable), targetInfo(target);
    if (!targetInfo.exists() || targetInfo.lastModified() < sourceInfo.lastModified()) {
        if (targetInfo.exists())
            QFile::remove(target);
        if (!QFile::copy(builderExecutable, target))
            return {};
        QFile::setPermissions(target, QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                                          QFileDevice::ExeOwner | QFileDevice::ReadGroup |
                                          QFileDevice::ExeGroup | QFileDevice::ReadOther |
                                          QFileDevice::ExeOther);
    }
    return target;
}

} // namespace nsr
