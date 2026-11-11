#pragma once

#include "abc.h"
#include "asset_resolver.h"
#include "timer.h"
#include <QHash>
#include <QImage>
#include <QJsonObject>
#include <QVector>
#include <QStringList>
#include <QSet>
#include <functional>
#include <deque>
#include <chrono>
#include <memory>
#include <optional>
#include <variant>

namespace nsr {

class Movie;

class AvmCallable {
  public:
    using Callback = std::function<AvmValue(const std::vector<AvmValue> &)>;
    explicit AvmCallable(Callback callback) : callback(std::move(callback)) {}
    AvmValue operator()(const std::vector<AvmValue> &args) const { return callback(args); }

  private:
    Callback callback;
};
struct SoundEvent {
    QString action;
    uint16_t assetId = 0;
    double position = 0.;
    double volume = 1.;
    double pan = 0.;
    bool stream = false;
};
struct NestedMovieFrame {
    QImage image;
    double x = 0;
    double y = 0;
    double scaleX = 1;
    double scaleY = 1;
    double alpha = 1;
    int depth = 0;
    QRectF clip;
};

class AvmObject : public std::enable_shared_from_this<AvmObject> {
  public:
    explicit AvmObject(AvmClassPtr classType = {}) : classType(std::move(classType)) {}
    AvmValue get(const QString &name) const;
    void set(const QString &name, AvmValue value);
    bool contains(const QString &name) const;
    QStringList propertyNames() const;
    void remove(const QString &name);
    void clear();
    void setDictionaryValue(const AvmValue &key, AvmValue value);
    AvmValue dictionaryValue(const AvmValue &key) const;
    bool containsDictionaryValue(const AvmValue &key) const;
    void removeDictionaryValue(const AvmValue &key);
    void addEventListener(const QString &event, AvmFunction listener);
    void addEventListener(const QString &event, AvmEventFunction listener);
    void removeEventListener(const QString &event);
    bool hasEventListener(const QString &event) const;
    QStringList eventListenerNames() const;
    void removeChildren();
    size_t dispatchEvent(const QString &event, const std::vector<double> &arguments = {},
                         bool capture = false);
    bool onStage() const;
    void setOnStage(bool staged, const AvmObjectPtr &stage = {});
    AvmObjectPtr addChild(AvmObjectPtr child);
    AvmObjectPtr addChildAt(AvmObjectPtr child, size_t index);
    void removeChild(AvmObjectPtr child);
    AvmObjectPtr removeChildAt(size_t index);
    AvmObjectPtr childAt(size_t index) const;
    size_t childIndex(AvmObjectPtr child) const;
    void setChildIndex(AvmObjectPtr child, size_t index);
    void swapChildren(AvmObjectPtr first, AvmObjectPtr second);
    AvmValue valueAt(size_t index) const;
    QJsonObject snapshot() const;
    QJsonObject debugScalarState(int maxProperties = 512) const;
    QByteArray debugScalarDigest() const;
    void restoreSnapshot(const QJsonObject &snapshot);
    size_t childCount() const {
        return children.size();
    }
    AvmClassPtr type() const {
        return classType;
    }

  private:
    QJsonObject snapshot(QSet<const AvmObject *> &active, int &budget) const;
    QHash<QString, AvmValue> properties;
    QHash<QString, AvmValue> dictionaryProperties;
    QHash<QString, QVector<AvmFunction>> listeners;
    QHash<QString, QVector<AvmEventFunction>> eventListeners;
    QVector<AvmObjectPtr> children;
    std::weak_ptr<AvmObject> parent;
    AvmClassPtr classType;
};

class AvmClass : public std::enable_shared_from_this<AvmClass> {
  public:
    explicit AvmClass(ClassInfo info, AvmClassPtr base = {})
        : info(std::move(info)), base(std::move(base)) {}
    const ClassInfo &metadata() const {
        return info;
    }
    AvmClassPtr parent() const {
        return base;
    }
    bool inherits(const QString &name) const;
    const Trait *findTrait(const QString &name) const;
    AvmObjectPtr construct() const;

  private:
    ClassInfo info;
    AvmClassPtr base;
};

class Avm2Interpreter {
  public:
    explicit Avm2Interpreter(const Abc &abc) : abc(abc) {}

    // The launcher supplies the SWF load start so inspection can report the
    // first bytecode lookup without relying on logger wall-clock timestamps.
    void setExecutionStart(std::chrono::steady_clock::time_point start) const {
        executionStart = start;
        hasExecutionStart = true;
        firstOpcodeMs.reset();
    }
    std::optional<long long> firstOpcodeLookupMs() const { return firstOpcodeMs; }

    /**
     * Execute one ABC method body with the supplied arguments and receiver.
     * The instruction budget bounds malformed or non-terminating bytecode;
     * unsupported operations retain interpreter diagnostics at the call site.
     */
    AvmValue run(const Body &body, const std::vector<AvmValue> &args = {},
                 AvmObjectPtr receiver = {}, uint64_t instructionBudget = 1000000) const;
    size_t dispatchGlobalEvent(const QString &event,
                               const std::vector<double> &arguments = {}) const;
    size_t dispatchPointerEvent(const QString &event, double x, double y,
                                const std::vector<double> &arguments = {}) const;
    bool focusNext(bool reverse = false) const;
    void queueGlobalEvent(QString event, std::vector<double> arguments = {}) const;
    size_t drainQueuedEvents() const;
    bool bootstrapDocumentClass(const QString &name) const;
    AvmObjectPtr instantiateClass(const QString &name) const;
    // Run an ABC instance initializer after timeline children have been
    // attached. Timeline-linked classes can legally resolve named children
    // from their constructor path.
    bool initializeInstance(const AvmObjectPtr &instance) const;
    bool executeTimelineFrame(const AvmObjectPtr &instance, uint64_t frame) const;
    void advanceTimers(double seconds) const;
    void setSoundAssets(const QHash<uint16_t, qint64> &assets) const;
    void setSoundFormats(const QHash<uint16_t, QString> &formats) const;
    std::vector<SoundEvent> takeSoundEvents() const;
    void setAssetRoot(QString root) const;
    void setNetworkFallbackEnabled(bool enabled) const { networkFallbackEnabled = enabled; }
    size_t nestedMovieCount() const { return nestedMovies.size(); }
    size_t nestedRuntimeCount(size_t index) const {
        return index < size_t(nestedRuntimes.size()) ? nestedRuntimes[int(index)].size() : 0;
    }
    QVector<NestedMovieFrame> nestedMovieFrames(uint64_t tick, QSize size) const;
    void advanceNestedTimelines(uint64_t tick) const;
    bool executeNestedFrameScripts(size_t index, uint64_t frame) const;
    size_t dispatchNestedEvent(size_t index, const QString &event,
                               const std::vector<double> &arguments = {}) const;
    QJsonObject nestedMovieProvenance(size_t index) const;
    AssetResolveResult resolveNestedAsset(size_t index, const QString &requested,
                                          AssetResolveOptions options = {}) const;
    std::optional<uint64_t> takeFrameRequest() const {
        auto request = requestedFrame;
        requestedFrame.reset();
        return request;
    }
    QJsonObject snapshot() const;
    // Stable opt-in diagnostic digest for comparing deterministic gameplay
    // checkpoints without exposing the AVM2 heap to the launcher UI.
    QByteArray stateDigest() const;
    QJsonObject debugScalarState() const;
    void restoreSnapshot(const QJsonObject &snapshot) const;
    // Exposes the global namespace for launcher diagnostics and SWF-backed
    // compatibility tests; normal movie execution does not depend on it.
    AvmValue globalProperty(const QString &name) const;

  private:
    const Abc &abc;
    mutable AvmObjectPtr globalState;
    mutable AvmObjectPtr stageObject;
    mutable QVector<AvmObjectPtr> eventTargets;
    mutable std::optional<uint64_t> requestedFrame;
    mutable std::vector<AvmClassPtr> runtimeClasses;
    // Class initializers are side effects of loading an ABC and must run once
    // before script/frame code can construct instances or register listeners.
    mutable bool classInitializersRun = false;
    mutable TimerScheduler timers;
    mutable QHash<uint16_t, qint64> soundAssets;
    mutable QHash<uint16_t, QString> soundFormats;
    mutable std::deque<SoundEvent> soundEvents;
    mutable QString assetRoot;
    mutable bool networkFallbackEnabled = false;
    mutable std::chrono::steady_clock::time_point executionStart{};
    mutable bool hasExecutionStart = false;
    mutable std::optional<long long> firstOpcodeMs;
    mutable QVector<std::shared_ptr<Movie>> nestedMovies;
    mutable QVector<QByteArray> nestedMoviePayloads;
    // Each nested SWF owns an independent AVM2 heap/event scope when its ABC
    // startup data is available. The parent only routes explicitly scoped
    // events into these runtimes.
    mutable QVector<QVector<std::shared_ptr<Avm2Interpreter>>> nestedRuntimes;
    mutable QVector<uint64_t> nestedFrameTicks;
    mutable double elapsedSeconds = 0.;
    mutable uint64_t randomState = 0x9e3779b97f4a7c15ULL;
    struct PendingEvent {
        QString name;
        std::vector<double> arguments;
    };
    mutable std::vector<PendingEvent> pendingEvents;
};

double avmNumber(const AvmValue &value);
bool avmTruthy(const AvmValue &value);
QString avmString(const AvmValue &value);
AvmValue avmCall(const AvmValue &value, const std::vector<AvmValue> &args);

// JSON helpers shared by the AVM2 JSON builtin and host-side tests/tools.
AvmValue avmJsonParse(const QString &text);
QString avmJsonStringify(const AvmValue &value);

} // namespace nsr
