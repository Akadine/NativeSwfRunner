#include "runnable.h"

#include "reader.h"
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>

namespace nsr {

void RunnableManifest::write(const QString &path) const {
    if (swfPath.isEmpty() || (swfSha256.size() != 32 && swfSha256.size() != 64) || target.isEmpty())
        fail("Runnable manifest is incomplete");
    const auto hash = swfSha256.size() == 32 ? swfSha256.toHex() : swfSha256;
    const QJsonObject object{
        {"format", "NativeSwfRunner.runnable"}, {"version", 1},     {"swf", swfPath},
        {"sha256", QString::fromLatin1(hash)},  {"target", target}, {"compiler", compiler}};
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly))
        fail(file.errorString());
    const auto data = QJsonDocument(object).toJson(QJsonDocument::Indented);
    if (file.write(data) != data.size() || !file.commit())
        fail("Cannot write runnable manifest");
}

RunnableManifest RunnableManifest::read(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        fail(file.errorString());
    if (file.size() > 65536)
        fail("Runnable manifest is too large");
    QJsonParseError error;
    const auto document = QJsonDocument::fromJson(file.readAll(), &error);
    if (error.error != QJsonParseError::NoError || !document.isObject())
        fail("Invalid runnable manifest");
    const auto object = document.object();
    if (object["format"] != "NativeSwfRunner.runnable" || object["version"].toInt() != 1)
        fail("Unsupported runnable manifest");
    RunnableManifest result;
    result.swfPath = object["swf"].toString();
    result.swfSha256 = QByteArray::fromHex(object["sha256"].toString().toLatin1());
    result.target = object["target"].toString();
    result.compiler = object["compiler"].toString();
    if (result.swfPath.isEmpty() || result.swfSha256.size() != 32 || result.target.isEmpty())
        fail("Invalid runnable manifest fields");
    return result;
}

QString RunnableManifest::resolveSwf(const QString &manifestPath) const {
    if (QFileInfo::exists(swfPath))
        return swfPath;
    const auto beside = QFileInfo(manifestPath).dir().filePath(QFileInfo(swfPath).fileName());
    return QFileInfo::exists(beside) ? beside : QString();
}

} // namespace nsr
