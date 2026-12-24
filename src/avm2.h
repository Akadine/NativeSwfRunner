#pragma once

#include "abc.h"
#include "asset_resolver.h"
#include "timer.h"
#include "vm_instruction.h"
#include <QHash>
#include <QImage>
#include <QJsonObject>
#include <QSizeF>
#include <QVector>
#include <QStringList>
#include <QSet>
#include <functional>
#include <deque>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <variant>
#include <vector>

namespace nsr {

class Movie;

class AvmCallable {
  public:
    using Callback = std::function<AvmValue(const std::vector<AvmValue> &)>;
    using ConstructorCallback =
        std::function<AvmValue(const std::vector<AvmValue> &, const AvmObjectPtr &)>;
    explicit AvmCallable(Callback callback, ConstructorCallback constructor = {},
                         ConstructorCallback method = {})
        : callback(std::move(callback)), constructor(std::move(constructor)),
          method(std::move(method)) {}
    AvmValue operator()(const std::vector<AvmValue> &args) const { return callback(args); }
    AvmValue call(const AvmObjectPtr &receiver, const std::vector<AvmValue> &args) const {
        return method ? method(args, receiver) : callback(args);
    }
    AvmObjectPtr avm1Properties();
    bool constructible() const { return bool(constructor); }
    AvmValue construct(const std::vector<AvmValue> &args,
                       const AvmObjectPtr &receiver) const {
        return constructor ? constructor(args, receiver) : AvmValue(std::monostate{});
    }

  private:
    Callback callback;
    ConstructorCallback constructor;
    ConstructorCallback method;
    AvmObjectPtr functionProperties;
};
struct SoundEvent {
    QString action;
    uint16_t assetId = 0;
    double position = 0.;
    // Zero-based timeline frame of the block at which a streamed voice starts.
    std::optional<uint64_t> streamStartFrame;
    double volume = 1.;
    double pan = 0.;
    bool stream = false;
    bool syncNoMultiple = false;
    bool hasInPoint = false;
    uint32_t inPoint = 0;
    bool hasOutPoint = false;
    uint32_t outPoint = 0;
    bool hasLoops = false;
    uint16_t loopCount = 0;
    QVector<uint32_t> envelopePositions44;
    QVector<uint16_t> envelopeLeftLevels;
    QVector<uint16_t> envelopeRightLevels;
};
struct AvmLinkedSymbol {
    uint16_t characterId = 0;
    QSizeF bounds;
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
    void changeAvm1PropertyFlags(const QString &name, uint16_t setFlags, uint16_t clearFlags);
    bool hasAvm1Property(const QString &name) const;
    AvmValue getAvm1Property(const QString &name) const;
    bool avm1PropertyVisible(const QString &name, uint8_t version) const;
    bool avm1PropertyEnumerable(const QString &name) const;
    bool removeAvm1Property(const QString &name);
    void setAvm1Property(const QString &name, const AvmValue &value);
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
    /** Resolve a live placed child by name, keeping duplicate-depth order cached. */
    AvmObjectPtr targetChildByName(const QString &name,
                                   bool caseInsensitive = false) const;
    AvmValue valueAt(size_t index) const;
    QJsonObject snapshot() const;
    QJsonObject debugScalarState(int maxProperties = 512) const;
    QByteArray debugScalarDigest() const;
    void restoreSnapshot(const QJsonObject &snapshot);
    size_t childCount() const {
        return children.size();
    }
    uint64_t childListRevision() const {
        return childListRevisionValue;
    }
    AvmClassPtr type() const {
        return classType;
    }

  private:
    QJsonObject snapshot(QSet<const AvmObject *> &active, int &budget) const;
    QHash<QString, AvmValue> properties;
    QHash<QString, uint16_t> avm1PropertyFlags;
    // AVM1 script variables named `name` shadow a MovieClip's internal display
    // name without changing the identity used by its timeline.
    QHash<QString, AvmValue> avm1VariableOverrides;
    QHash<QString, AvmValue> dictionaryProperties;
    QHash<QString, QVector<AvmFunction>> listeners;
    QHash<QString, QVector<AvmEventFunction>> eventListeners;
    QVector<AvmObjectPtr> children;
    uint64_t childListRevisionValue = 0;
    mutable QHash<QString, AvmObjectPtr> targetChildLookupCache;
    mutable uint64_t targetChildLookupCacheRevisionValue = UINT64_MAX;
    uint64_t targetChildRevisionValue = 0;
    void invalidateTargetChildLookup() { ++targetChildRevisionValue; }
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

    /** Enable opt-in counting of interpreted ABC opcode dispatches. */
    void setInstructionMetricsEnabled(bool enabled) const;
    /** Return this runtime's dispatch count, including nested SWF runtimes. */
    uint64_t instructionDispatchCount() const;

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
    void setLinkedSymbols(QHash<QString, AvmLinkedSymbol> symbols) const {
        linkedSymbols = std::move(symbols);
    }
    std::vector<SoundEvent> takeSoundEvents() const;
    void setAssetRoot(QString root) const;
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
    struct AbcVmProgram {
        QByteArray sourceCode;
        std::vector<VmInstructionSpan> instructions;
        std::vector<int32_t> branchTableOffsets;
        std::vector<uint32_t> branchTableTargetIndices;
        // UINT32_MAX marks bytes that are not instruction starts.
        std::vector<uint32_t> instructionIndexByOffset;
        size_t metadataBytes = 0;
        bool instructionStreamValid = true;
    };
    /** Return a cached immutable ABC instruction-boundary and VM-op stream. */
    std::shared_ptr<const AbcVmProgram> programFor(const Body &body) const;
    mutable AvmObjectPtr globalState;
    mutable AvmObjectPtr stageObject;
    mutable QString documentClassBeingBootstrapped;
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
    mutable QHash<QString, AvmLinkedSymbol> linkedSymbols;
    mutable std::chrono::steady_clock::time_point executionStart{};
    mutable bool hasExecutionStart = false;
    mutable std::optional<long long> firstOpcodeMs;
    mutable bool instructionMetricsEnabled = false;
    mutable uint64_t instructionDispatches = 0;
    mutable std::mutex programCacheMutex;
    mutable std::unordered_map<const char *, std::shared_ptr<const AbcVmProgram>> programCache;
    mutable size_t programCacheBytes = 0;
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
/** Apply AVM1 ActionIf truthiness, including its SWF 7 string rule change. */
bool avm1ConditionTruthy(const AvmValue &value, uint8_t swfVersion);
QString avmString(const AvmValue &value);
AvmValue avmCall(const AvmValue &value, const std::vector<AvmValue> &args);

// JSON helpers shared by the AVM2 JSON builtin and host-side tests/tools.
AvmValue avmJsonParse(const QString &text);
QString avmJsonStringify(const AvmValue &value);

} // namespace nsr
