#include "library.h"
#include "logger.h"

#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QSet>
#include <algorithm>
#include <utility>

namespace nsr {

SwfLibrary::SwfLibrary(QString currentDirectory, QString applicationDirectory)
    : currentDirectory(std::move(currentDirectory)),
      applicationDirectory(std::move(applicationDirectory)) {}

QStringList SwfLibrary::directories() const {
    const QStringList candidates = {QDir(currentDirectory).filePath("SWFs"),
                                    QDir(applicationDirectory).filePath("SWFs"),
                                    QDir(applicationDirectory).filePath("../SWFs")};
    QStringList result;
    for (const auto &candidate : candidates) {
        const auto absolute = QDir(candidate).absolutePath();
        if (QDir(absolute).exists() && !result.contains(absolute))
            result << absolute;
    }
    return result;
}

QStringList SwfLibrary::files() const {
    QStringList result;
    for (const auto &entry : entries())
        result << entry.path;
    std::sort(result.begin(), result.end(), [](const QString &left, const QString &right) {
        return QFileInfo(left).fileName().toLower() < QFileInfo(right).fileName().toLower();
    });
    return result;
}

QVector<SwfLibrary::Entry> SwfLibrary::entries() const {
    auto logger = Logger::global().scoped("library");
    QVector<Entry> result;
    for (const auto &directory : directories()) {
        QDirIterator iterator(directory, {"*.swf", "*.SWF"}, QDir::Files,
                              QDirIterator::Subdirectories);
        const QDir root(directory);
        while (iterator.hasNext()) {
            const auto path = iterator.next();
            const auto relative = root.relativeFilePath(path);
            auto folder = QFileInfo(relative).path();
            if (folder == ".")
                folder = "(root)";
            result.push_back({path, folder});
        }
    }
    std::sort(result.begin(), result.end(), [](const Entry &left, const Entry &right) {
        const auto leftFolder = left.folder.toLower();
        const auto rightFolder = right.folder.toLower();
        if (leftFolder == "(root)" && rightFolder != "(root)")
            return true;
        if (leftFolder != "(root)" && rightFolder == "(root)")
            return false;
        if (leftFolder != rightFolder)
            return leftFolder < rightFolder;
        return QFileInfo(left.path).fileName().toLower() <
               QFileInfo(right.path).fileName().toLower();
    });
    QVector<Entry> unique;
    QSet<QString> seen;
    for (const auto &entry : result)
        if (!seen.contains(entry.path)) {
            seen.insert(entry.path);
            unique.push_back(entry);
        }
    logger.debug("discovered " + std::to_string(unique.size()) + " SWF files");
    return unique;
}

} // namespace nsr
