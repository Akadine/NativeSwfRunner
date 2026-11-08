#pragma once

#include <QString>
#include <QStringList>
#include <QByteArray>
#include <QVector>
#include <functional>

namespace nsr {

struct AssetCandidate {
    QString source;
    QString location;
    bool remote = false;
};
struct AssetResolveOptions {
    bool allowNetwork = false;
    int timeoutMs = 3000;
    qint64 maxBytes = 16 * 1024 * 1024;
    int maxRedirects = 3;
    bool useCache = false;
    QString cacheDirectory;
    bool enforceAssetRoot = false;
};
struct AssetResolveResult {
    bool ok = false;
    QByteArray data;
    QString source;
    QString error;
    QStringList attempts;
};
struct SwfPayloadInfo {
    bool isSwf = false;
    bool valid = false;
    int version = 0;
    int frames = 0;
    double width = 0;
    double height = 0;
    QString sourceHash;
    QString error;
};

// Plans deterministic local and preservation-archive candidates without
// performing network I/O. A future opt-in fetcher can consume this plan while
// keeping the interpreter and tests independent of network availability.
class AssetResolver {
  public:
    static QVector<AssetCandidate> plan(const QString &requested, const QString &assetRoot);
    static QString diagnostic(const QString &requested, const QVector<AssetCandidate> &candidates);
    using Fetcher = std::function<QByteArray(const AssetCandidate &, const AssetResolveOptions &, QString &)>;
    static AssetResolveResult resolve(const QString &requested, const QString &assetRoot,
                                      AssetResolveOptions options = {}, Fetcher fetcher = {});
    static SwfPayloadInfo inspectSwfPayload(const QByteArray &payload);
};

} // namespace nsr
