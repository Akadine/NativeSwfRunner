#include "asset_resolver.h"
#include <QDir>
#include <QFileInfo>
#include <QUrl>
#include <QFile>
#include <QEventLoop>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QTimer>
#include <QCryptographicHash>
#include <QSaveFile>

namespace nsr {
QVector<AssetCandidate> AssetResolver::plan(const QString &requested, const QString &assetRoot) {
    QVector<AssetCandidate> result;
    if (requested.isEmpty())
        return result;
    const QUrl url(requested);
    if (!url.isValid() || url.scheme().isEmpty() || url.scheme() == "file") {
        const auto path = url.scheme() == "file" ? url.toLocalFile() : requested;
        const auto local = QDir::isAbsolutePath(path) ? path : QDir(assetRoot).filePath(path);
        result.push_back({QStringLiteral("local"), QFileInfo(local).absoluteFilePath(), false});
        return result;
    }
    if (url.scheme() != "http" && url.scheme() != "https") {
        result.push_back({QStringLiteral("unsupported-scheme"), requested, true});
        return result;
    }
    result.push_back({QStringLiteral("original"), requested, true});
    const auto encoded = QString::fromUtf8(QUrl::toPercentEncoding(requested));
    result.push_back({QStringLiteral("internet-archive-availability"),
                      QStringLiteral("https://archive.org/wayback/available?url=") + encoded,
                      true});
    result.push_back({QStringLiteral("wayback-replay"),
                      QStringLiteral("https://web.archive.org/web/2id_/") + requested, true});
    return result;
}

QString AssetResolver::diagnostic(const QString &requested,
                                  const QVector<AssetCandidate> &candidates) {
    QStringList locations;
    for (const auto &candidate : candidates)
        locations.push_back(candidate.source + "=" + candidate.location);
    return QStringLiteral("resource unavailable: %1; attempted %2")
        .arg(requested, locations.join(QStringLiteral(", ")));
}

AssetResolveResult AssetResolver::resolve(const QString &requested, const QString &assetRoot,
                                          AssetResolveOptions options, Fetcher fetcher) {
    AssetResolveResult result;
    const auto candidates = plan(requested, assetRoot);
    for (const auto &candidate : candidates) {
        result.attempts.push_back(candidate.source + "=" + candidate.location);
        if (candidate.remote && !options.allowNetwork) {
            result.error = QStringLiteral("network fallback disabled");
            continue;
        }
        QString error;
        QByteArray data;
        if (fetcher)
            data = fetcher(candidate, options, error);
        else if (!candidate.remote) {
            QFile file(candidate.location);
            if (!file.open(QIODevice::ReadOnly)) {
                error = file.errorString();
            } else if (file.size() > options.maxBytes) {
                error = QStringLiteral("resource exceeds size limit");
            } else {
                data = file.readAll();
            }
        } else {
            QNetworkAccessManager manager;
            const auto cachePath = [&]() {
                if (!options.useCache || options.cacheDirectory.isEmpty())
                    return QString();
                const auto key = QCryptographicHash::hash(candidate.location.toUtf8(),
                                                          QCryptographicHash::Sha256)
                                     .toHex();
                return QDir(options.cacheDirectory).filePath(QString::fromLatin1(key) + ".bin");
            }();
            if (!cachePath.isEmpty()) {
                QFile cached(cachePath);
                if (cached.open(QIODevice::ReadOnly) && cached.size() <= options.maxBytes) {
                    data = cached.readAll();
                    result.ok = true;
                    result.data = std::move(data);
                    result.source = candidate.source + QStringLiteral("-cache");
                    result.error.clear();
                    return result;
                }
            }
            QUrl location(candidate.location);
            int redirects = 0;
            while (true) {
                QNetworkRequest request{location};
                request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                                     QNetworkRequest::ManualRedirectPolicy);
                auto *reply = manager.get(request);
                QEventLoop loop;
                QTimer timer;
                timer.setSingleShot(true);
                QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
                QObject::connect(&timer, &QTimer::timeout, &loop, &QEventLoop::quit);
                timer.start(std::max(1, options.timeoutMs));
                loop.exec();
                if (!reply->isFinished()) {
                    reply->abort();
                    error = QStringLiteral("request timed out");
                    reply->deleteLater();
                    break;
                }
                const auto redirect = reply->attribute(QNetworkRequest::RedirectionTargetAttribute);
                if (redirect.isValid() && redirect.toUrl().isValid()) {
                    if (redirects++ >= std::max(0, options.maxRedirects)) {
                        error = QStringLiteral("redirect limit exceeded");
                        reply->deleteLater();
                        break;
                    }
                    location = location.resolved(redirect.toUrl());
                    reply->deleteLater();
                    continue;
                }
                if (reply->error() != QNetworkReply::NoError) {
                    error = reply->errorString();
                } else if (reply->bytesAvailable() > options.maxBytes) {
                    error = QStringLiteral("resource exceeds size limit");
                } else {
                    data = reply->readAll();
                }
                reply->deleteLater();
                break;
            }
            if (error.isEmpty() && !cachePath.isEmpty()) {
                QDir().mkpath(options.cacheDirectory);
                QSaveFile cached(cachePath);
                if (cached.open(QIODevice::WriteOnly) && cached.write(data) == data.size())
                    cached.commit();
            }
        }
        if (!error.isEmpty()) {
            result.error = candidate.source + ": " + error;
            continue;
        }
        result.ok = true;
        result.data = std::move(data);
        result.source = candidate.source;
        result.error.clear();
        return result;
    }
    if (result.error.isEmpty())
        result.error = QStringLiteral("no candidate succeeded");
    return result;
}
} // namespace nsr
