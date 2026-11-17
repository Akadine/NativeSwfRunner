#include "artifact.h"

#include "runnable.h"
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QSysInfo>

namespace nsr {

GameArtifactManager::GameArtifactManager(QString root) : cacheRoot(std::move(root)) {
    if (cacheRoot.isEmpty())
        cacheRoot = QDir::temp().filePath("NativeSwfRunner/games");
}

static QByteArray swfDigest(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    return QCryptographicHash::hash(file.readAll(), QCryptographicHash::Sha256);
}

static QString swfHash(const QString &path) {
    return QString::fromLatin1(swfDigest(path).toHex());
}

static QByteArray methodPlanDigest(const QJsonArray &methods) {
    QByteArray bytes;
    auto appendU32 = [&bytes](uint32_t value) {
        for (int i = 0; i < 4; ++i)
            bytes.append(char(value >> (i * 8)));
    };
    for (const auto &value : methods) {
        const auto object = value.toObject();
        appendU32(uint32_t(object["abc"].toInt(-1)));
        appendU32(uint32_t(object["method"].toInt(-1)));
        const auto code = QByteArray::fromBase64(object["code"].toString().toLatin1());
        appendU32(uint32_t(code.size()));
        bytes.append(code);
    }
    return QCryptographicHash::hash(bytes, QCryptographicHash::Sha256);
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

QString GameArtifactManager::codeManifestPath(const QString &swfPath) const {
    const auto hash = swfHash(swfPath);
    if (hash.isEmpty())
        return {};
    return QDir(cacheRoot).filePath(hash + ".nsr-code");
}

ArtifactInfo GameArtifactManager::inspect(const QString &swfPath) const {
    ArtifactInfo result{artifactPath(swfPath), manifestPath(swfPath), codeManifestPath(swfPath)};
    result.exists = !result.executable.isEmpty() && QFileInfo::exists(result.executable);
    if (QFileInfo::exists(result.manifest)) {
        try {
            const auto manifest = RunnableManifest::read(result.manifest);
            QFile source(swfPath);
            if (source.open(QIODevice::ReadOnly)) {
                const auto hash = QCryptographicHash::hash(source.readAll(), QCryptographicHash::Sha256);
                result.current = result.exists && manifest.swfSha256 == hash &&
                                 manifest.target == QSysInfo::buildAbi() && !manifest.compiler.isEmpty();
            }
        } catch (...) {
            result.current = false;
        }
    }
    if (QFileInfo::exists(result.codeManifest)) {
        try {
            QFile file(result.codeManifest);
            if (!file.open(QIODevice::ReadOnly) || file.size() > 65536)
                return result;
            const auto document = QJsonDocument::fromJson(file.readAll());
            const auto object = document.object();
            QFile source(swfPath);
            if (!source.open(QIODevice::ReadOnly))
                return result;
            const auto hash = QCryptographicHash::hash(source.readAll(), QCryptographicHash::Sha256);
            result.codeCurrent = object["format"] == "NativeSwfRunner.compilation" &&
                                 object["version"].toInt() == 1 &&
                                 QByteArray::fromHex(object["sha256"].toString().toLatin1()) == hash &&
                                 object["target"].toString() == QSysInfo::buildAbi() &&
                                 object["methods"].isArray();
        } catch (...) {
            result.codeCurrent = false;
        }
    }
    return result;
}

void GameArtifactManager::recordCompilation(const QString &swfPath,
                                            const CompileResult &result) const {
    recordCompilation(swfPath, result, {});
}

void GameArtifactManager::recordCompilation(const QString &swfPath,
                                            const CompileResult &result,
                                            const std::vector<Abc> &files) const {
    const auto path = codeManifestPath(swfPath);
    const auto digest = swfDigest(swfPath);
    if (path.isEmpty() || digest.isEmpty())
        return;
    QDir().mkpath(cacheRoot);
    QJsonArray diagnostics;
    for (const auto &diagnostic : result.diagnostics)
        diagnostics.append(diagnostic);
    QJsonArray methods;
    for (size_t abc = 0; abc < files.size(); ++abc)
        for (const auto &body : files[abc].bodies)
            methods.append(QJsonObject{{"abc", int(abc)},
                                       {"method", int(body.method)},
                                       {"code", QString::fromLatin1(body.code.toBase64())}});
    const auto planHash = methodPlanDigest(methods);
    QJsonObject object{{"format", "NativeSwfRunner.compilation"},
                       {"version", 1},
                       {"sha256", QString::fromLatin1(digest.toHex())},
                       {"target", QSysInfo::buildAbi()},
                       {"compiled", result.compiled},
                       {"interpreted", result.interpreted},
                       {"rejected", result.rejected},
                       {"diagnostics", diagnostics},
                       {"codeHash", QString::fromLatin1(planHash.toHex())},
                       {"methods", methods}};
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly))
        return;
    const auto data = QJsonDocument(object).toJson(QJsonDocument::Compact);
    if (file.write(data) == data.size())
        file.commit();
}

QJsonObject GameArtifactManager::readCompilationPlan(const QString &swfPath) const {
    const auto path = codeManifestPath(swfPath);
    if (path.isEmpty())
        return {};
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly) || file.size() > 65536)
        return {};
    const auto document = QJsonDocument::fromJson(file.readAll());
    if (!document.isObject())
        return {};
    const auto object = document.object();
    QFile source(swfPath);
    if (!source.open(QIODevice::ReadOnly))
        return {};
    const auto hash = QCryptographicHash::hash(source.readAll(), QCryptographicHash::Sha256);
    if (object["format"] != "NativeSwfRunner.compilation" || object["version"].toInt() != 1 ||
        QByteArray::fromHex(object["sha256"].toString().toLatin1()) != hash ||
        object["target"].toString() != QSysInfo::buildAbi() || !object["methods"].isArray() ||
        QByteArray::fromHex(object["codeHash"].toString().toLatin1()) !=
            methodPlanDigest(object["methods"].toArray()))
        return {};
    return object;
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
    const QDir sourceExecutableDirectory(QFileInfo(builderExecutable).absolutePath());
    const QDir sourceSchemaDirectory(
        sourceExecutableDirectory.filePath("schemas/avm1"));
    const auto schemaFiles = sourceSchemaDirectory.entryList(
        {QStringLiteral("*.json")}, QDir::Files | QDir::Readable, QDir::Name);
    if (schemaFiles.isEmpty())
        return {};
    const auto targetSchemaDirectory = QDir(cacheRoot).filePath("schemas/avm1");
    if (!QDir().mkpath(targetSchemaDirectory))
        return {};
    for (const auto &name : schemaFiles) {
        QFile source(sourceSchemaDirectory.filePath(name));
        if (!source.open(QIODevice::ReadOnly) || source.size() > 4 * 1024 * 1024)
            return {};
        const auto contents = source.readAll();
        const auto targetSchemaPath = QDir(targetSchemaDirectory).filePath(name);
        QFile existing(targetSchemaPath);
        if (existing.open(QIODevice::ReadOnly) && existing.readAll() == contents)
            continue;
        QSaveFile destination(targetSchemaPath);
        if (!destination.open(QIODevice::WriteOnly) ||
            destination.write(contents) != contents.size() || !destination.commit())
            return {};
    }
    const auto digest = swfDigest(swfPath);
    if (digest.isEmpty())
        return {};
    try {
        RunnableManifest manifest;
        manifest.swfPath = QFileInfo(swfPath).absoluteFilePath();
        manifest.swfSha256 = digest;
        manifest.target = QSysInfo::buildAbi();
        manifest.compiler = "NativeSwfRunner local worker artifact v1";
        manifest.write(manifestPath(swfPath));
    } catch (...) {
        return {};
    }
    return target;
}

} // namespace nsr
