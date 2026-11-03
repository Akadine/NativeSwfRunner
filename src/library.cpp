#include "library.h"
#include "logger.h"

#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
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
    auto logger = Logger::global().scoped("library");
    QStringList result;
    for (const auto &directory : directories()) {
        QDirIterator iterator(directory, {"*.swf", "*.SWF"}, QDir::Files,
                              QDirIterator::Subdirectories);
        while (iterator.hasNext())
            result << iterator.next();
    }
    result.removeDuplicates();
    std::sort(result.begin(), result.end(), [](const QString &left, const QString &right) {
        return QFileInfo(left).fileName().toLower() < QFileInfo(right).fileName().toLower();
    });
    logger.debug("discovered " + std::to_string(result.size()) + " SWF files");
    return result;
}

} // namespace nsr
