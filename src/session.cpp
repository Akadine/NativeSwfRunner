#include "session.h"
#include "asset_resolver.h"
#include "artifact.h"
#include "audio.h"
#include "avm2.h"
#include "avm1_vm_ops.h"
#include "logger.h"
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QPainter>
#include <QJsonDocument>
#include <QCryptographicHash>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <cmath>
#include <bit>
#include <chrono>
#include <functional>
#include <iterator>
#include <limits>
#include <numbers>
#include <optional>
#include <thread>
#include <QJsonArray>
#include "session_helpers.h"
namespace nsr {
namespace {
// A local SWF is already fully present, but expensive timelines can still
// become ready progressively as the player parses them. Count timeline tags
// as a deterministic work proxy; opaque payload size alone does not represent
// the amount of work needed to reach later ShowFrame boundaries.
constexpr uint64_t kAvm1PreloadTagsPerFrame = 800;
// Timeline instances are pre-bound across authored frames so a later placement
// can reuse its stable AVM1 object. Keep enough room for moderately large games:
// the old 4096 ceiling left later sprite shells without their nested timelines
// (destdeux binds 4199 instances).
constexpr size_t kMaxAvm1TimelineBindings = 65536;
}

uint64_t Session::avm1RootFramesLoaded() const {
    if (!movie)
        return 0;
    const auto &ends = movie->timeline.frameTagEnds;
    if (ends.empty())
        return movie->timeline.frames.size();
    const auto loadedEnd = std::upper_bound(
        ends.cbegin(), ends.cend(), avm1PreloadedRootTags);
    return std::min<uint64_t>(movie->timeline.frames.size(),
                              std::distance(ends.cbegin(), loadedEnd));
}

void Session::advanceAvm1RootPreload() {
    if (!movie || movie->timeline.frameTagEnds.empty())
        return;
    const auto lastFrameEnd = movie->timeline.frameTagEnds.back();
    avm1PreloadedRootTags = std::min(
        lastFrameEnd, avm1PreloadedRootTags + kAvm1PreloadTagsPerFrame);
}

QString Session::capabilityState() const {
    if (!movie)
        return "empty";
    if (playable)
        return "interactive";
    if (movie->complete)
        return "timeline-only";
    return "unsupported";
}

Session::~Session() {
    waitForAvm1LevelLoadTasks();
}

/** Return elapsed real time since this AVM1 player session began or was restored. */
uint64_t Session::avm1ElapsedMilliseconds() const {
    if (avm1ParentSession)
        return avm1ParentSession->avm1ElapsedMilliseconds();
    if (avm1ClockStart == std::chrono::steady_clock::time_point{})
        return avm1ElapsedBaseMs;
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - avm1ClockStart).count();
    return avm1ElapsedBaseMs + uint64_t(std::max<int64_t>(0, elapsed));
}

/** Read AVM1 `GetTime` as elapsed milliseconds since Player startup. */
uint64_t Session::avm1ReadClockMilliseconds() {
    const auto value = uint32_t(avm1ElapsedMilliseconds());
    if (NSR_TRACE_ENABLED("NSR_TRACE_AVM1_GETTIME"))
        Logger::global().scoped("avm1.time").debug(
            "GetTime value=" + std::to_string(value) +
            " target=" + avm1TargetPath.toStdString());
    return value;
}

/**
 * Draw the next AVM1 random number with the AVM reference generator: avmplus'
 * `MathUtils` pair, where the 32-bit state halves with an XOR mask and is then
 * hashed once. All arithmetic wraps in 32-bit two's-complement form, and the
 * signed right shifts keep the sign, exactly as the reference generator does.
 */
uint32_t Session::avm1RandomDraw() {
    // Loaded levels are part of the same AVM1 player (and Ruffle's Player owns
    // one AvmRng for every level), so their actions consume the host stream.
    if (avm1ParentSession)
        return avm1ParentSession->avm1RandomDraw();

    const auto arithmeticShift = [](uint32_t value, unsigned shift) {
        return uint32_t(int32_t(value) >> shift);
    };
    if (!avm1RandomState) {
        avm1RandomState = uint32_t(
                              std::chrono::steady_clock::now().time_since_epoch().count()) ^
                          0x9e3779b9u;
        if (!avm1RandomState)
            avm1RandomState = 0x9e3779b9u;
    }
    if (avm1RandomState & 1u)
        avm1RandomState = (avm1RandomState >> 1) ^ 0x48000000u;
    else
        avm1RandomState >>= 1;
    ++avm1RandomDrawCount;

    auto seed = uint32_t(avm1RandomState * 71u);
    seed = ((seed << 13) ^ seed) - arithmeticShift(seed, 21);
    auto result = seed * seed;
    result = result * 15731u;
    result = result + 789221u;
    result = result * seed;
    result = result + 1376312589u;
    result &= 0x7fffffffu;
    result = result + seed;
    result = ((result << 13) ^ result) - arithmeticShift(result, 21);
    return result & 0x7fffffffu;
}

void Session::open(const QString &path, bool compileNative) {
    waitForAvm1LevelLoadTasks();
    auto logger = Logger::global().scoped("session");
    levelSession = false;
    avm1TargetClipSession = false;
    avm1FirstLevelFramePending = false;
    executionStart = std::chrono::steady_clock::now();
    avm1ClockStart = executionStart;
    avm1ElapsedBaseMs = 0;
    avm1RandomDrawCount = 0;
    // Opt-in shared seed (`NSR_AVM1_RNG_SEED`): the reference player seeds its AVM1
    // generator from the clock, so a dual-engine probe pins both sides to the same
    // start value to compare RNG-driven behaviour without drift.
    if (const auto seed = qEnvironmentVariable("NSR_AVM1_RNG_SEED"); !seed.isEmpty()) {
        bool seedOk = false;
        const auto parsed = seed.trimmed().toULongLong(&seedOk);
        if (seedOk && parsed <= 0xffffffffULL)
            avm1RandomState = uint32_t(parsed);
    }
    if (!avm1RandomState)
        avm1RandomState = uint32_t(executionStart.time_since_epoch().count()) ^ 0x9e3779b9u;
    if (!avm1RandomState)
        avm1RandomState = 0x9e3779b9u;
    // Opt-in input recorder/replay (shared format with the reference player's
    // `RUFFLE_TRACE_INPUT_LOG`): record every event with its session tick, and
    // re-fire a recorded route at its recorded ticks.
    inputRecordPath = qEnvironmentVariable("NSR_RECORD_INPUT");
    replayQueue.clear();
    if (const auto replay = qEnvironmentVariable("NSR_REPLAY_INPUT"); !replay.isEmpty())
        loadInputReplay(replay);
    logger.info("opening " + path.toStdString());
    const auto artifact = GameArtifactManager().inspect(path);
    logger.info(std::string("game artifact: ") +
                (artifact.current && artifact.exists ? "current" : "missing or stale") +
                " (launcher fallback active)");
    logger.info(std::string("SWF compilation plan: ") +
                (artifact.codeCurrent ? "validated and available" : "missing or stale") +
                " (in-memory JIT remains authoritative)");
    auto next = Movie::load(path);
    openPreparedMovie(path, compileNative, std::move(next), executionStart);
}

void Session::openPreparedMovie(
    const QString &path, bool compileNative, std::unique_ptr<Movie> next,
    std::chrono::steady_clock::time_point startedAt) {
    auto logger = Logger::global().scoped("session");
    if (executionStart == std::chrono::steady_clock::time_point{}) {
        executionStart = std::chrono::steady_clock::now();
        if (!levelSession) {
            avm1ClockStart = executionStart;
            avm1ElapsedBaseMs = 0;
        }
        if (!avm1RandomState)
            avm1RandomState = uint32_t(executionStart.time_since_epoch().count()) ^ 0x9e3779b9u;
        if (!avm1RandomState)
            avm1RandomState = 0x9e3779b9u;
    }
    const auto phaseStart = startedAt == std::chrono::steady_clock::time_point{}
                                ? executionStart : startedAt;
    const auto logPhase = [&](const char *phase) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - phaseStart)
                                 .count();
        logger.info(std::string("open phase ") + phase + " elapsed=" +
                    std::to_string(elapsed) + "ms");
    };
    const auto artifact = GameArtifactManager().inspect(path);
    logger.info(std::string("game artifact: ") +
                (artifact.current && artifact.exists ? "current" : "missing or stale") +
                " (launcher fallback active)");
    logger.info(std::string("SWF compilation plan: ") +
                (artifact.codeCurrent ? "validated and available" : "missing or stale") +
                " (in-memory JIT remains authoritative)");
    if (avm1ParentSession && avm1ParentSession->movie)
        next->stageQuality = avm1ParentSession->movie->stageQuality;
    logPhase("parse");
    logger.debug("startup assets: AVM1 frame scripts=" +
                 std::to_string(next->frameScripts.size()) +
                 " init actions=" + std::to_string(next->initActions.size()) +
                 " AVM2 blocks=" + std::to_string(next->abc.size()) +
                 " buttons=" + std::to_string(next->buttonAssets.size()));
    if (NSR_TRACE_ENABLED("NSR_TRACE_BUTTON_SCAN")) {
        QStringList buttonIds;
        for (const auto id : next->buttonAssets)
            buttonIds << QString::number(id);
        logger.debug("input trace button assets=" + buttonIds.join(',').toStdString());
        for (auto spriteIt = next->sprites.cbegin(); spriteIt != next->sprites.cend(); ++spriteIt)
            for (size_t spriteFrame = 0; spriteFrame < spriteIt->frames.size(); ++spriteFrame)
                for (auto placement = spriteIt->frames[spriteFrame].cbegin();
                     placement != spriteIt->frames[spriteFrame].cend(); ++placement)
                    if (next->buttonAssets.contains(placement->id))
                        logger.debug("input trace button placement sprite=" +
                                     std::to_string(spriteIt.key()) +
                                     " frame=" + std::to_string(spriteFrame) +
                                     " depth=" + std::to_string(placement.key()) +
                                     " id=" + std::to_string(placement->id) +
                                     " matrix=" + std::to_string(placement->matrix.m11()) + "," +
                                     std::to_string(placement->matrix.m12()) + "," +
                                     std::to_string(placement->matrix.m21()) + "," +
                                     std::to_string(placement->matrix.m22()) + "," +
                                     std::to_string(placement->matrix.dx()) + "," +
                                     std::to_string(placement->matrix.dy()) +
                                     " birth=" + std::to_string(placement->birth));
        QSet<uint16_t> buttonHosts;
        for (auto spriteIt = next->sprites.cbegin(); spriteIt != next->sprites.cend(); ++spriteIt)
            for (const auto &placements : spriteIt->frames)
                for (auto placement = placements.cbegin(); placement != placements.cend(); ++placement)
                    if (next->buttonAssets.contains(placement->id))
                        buttonHosts.insert(spriteIt.key());
        bool expandedHosts = true;
        while (expandedHosts) {
            expandedHosts = false;
            for (auto spriteIt = next->sprites.cbegin(); spriteIt != next->sprites.cend(); ++spriteIt)
                for (const auto &placements : spriteIt->frames)
                    for (auto placement = placements.cbegin(); placement != placements.cend(); ++placement)
                        if (buttonHosts.contains(placement->id) && !buttonHosts.contains(spriteIt.key())) {
                            buttonHosts.insert(spriteIt.key());
                            expandedHosts = true;
                        }
        }
        for (size_t rootFrame = 0; rootFrame < next->timeline.frames.size(); ++rootFrame)
            for (auto placement = next->timeline.frames[rootFrame].cbegin();
                 placement != next->timeline.frames[rootFrame].cend(); ++placement)
                if (buttonHosts.contains(placement->id))
                    logger.debug("input trace button host root frame=" +
                                 std::to_string(rootFrame) + " id=" +
                                 std::to_string(placement->id));
        if (const auto menuSprite = next->sprites.constFind(451); menuSprite != next->sprites.cend()) {
            for (size_t menuFrame = 0; menuFrame < menuSprite->frames.size(); ++menuFrame) {
                QStringList placements;
                for (auto placement = menuSprite->frames[menuFrame].cbegin();
                     placement != menuSprite->frames[menuFrame].cend() && placements.size() < 16;
                     ++placement)
                    placements << (QString::number(placement.key()) + "=" +
                                   QString::number(placement->id) + "@" +
                                   QString::number(placement->matrix.dx(), 'f', 2) + "," +
                                   QString::number(placement->matrix.dy(), 'f', 2));
                logger.debug("input trace menu sprite=451 frame=" + std::to_string(menuFrame) +
                             " placements=" + placements.join(',').toStdString());
            }
        }
        for (auto spriteIt = next->sprites.cbegin(); spriteIt != next->sprites.cend(); ++spriteIt)
            for (size_t spriteFrame = 0; spriteFrame < spriteIt->frames.size(); ++spriteFrame)
                for (auto placement = spriteIt->frames[spriteFrame].cbegin();
                     placement != spriteIt->frames[spriteFrame].cend(); ++placement)
                    if (buttonHosts.contains(placement->id))
                        logger.debug("input trace button host sprite=" +
                                     std::to_string(spriteIt.key()) + " frame=" +
                                     std::to_string(spriteFrame) + " id=" +
                                     std::to_string(placement->id));
        for (size_t frame = 0; frame < next->timeline.frames.size() && frame < 16; ++frame) {
            QStringList placements;
            for (auto it = next->timeline.frames[frame].cbegin();
                 it != next->timeline.frames[frame].cend() && placements.size() < 32; ++it)
                placements << (QString::number(it.key()) + "=" + QString::number(it->id) +
                               (next->buttonAssets.contains(it->id) ? QStringLiteral("[button]")
                                                                       : QString()));
            logger.debug("input trace root frame=" + std::to_string(frame) +
                         " placements=" + placements.join(',').toStdString());
            for (auto it = next->timeline.frames[frame].cbegin();
                 it != next->timeline.frames[frame].cend(); ++it) {
                logger.debug("input trace root placement depth=" + std::to_string(it.key()) +
                             " id=" + std::to_string(it->id) + " matrix=" +
                             std::to_string(it->matrix.m11()) + "," +
                             std::to_string(it->matrix.m12()) + "," +
                             std::to_string(it->matrix.m21()) + "," +
                             std::to_string(it->matrix.m22()) + "," +
                             std::to_string(it->matrix.dx()) + "," +
                             std::to_string(it->matrix.dy()));
                const auto sprite = next->sprites.constFind(it->id);
                if (sprite == next->sprites.cend())
                    continue;
                for (size_t nestedFrame = 0;
                     nestedFrame < sprite->frames.size() && nestedFrame < 8; ++nestedFrame) {
                    QStringList nestedPlacements;
                    for (auto nested = sprite->frames[nestedFrame].cbegin();
                         nested != sprite->frames[nestedFrame].cend() && nestedPlacements.size() < 32;
                         ++nested)
                        nestedPlacements << (QString::number(nested.key()) + "=" +
                                             QString::number(nested->id) +
                                             (next->buttonAssets.contains(nested->id)
                                                  ? QStringLiteral("[button]")
                                                  : QString()));
                    logger.debug("input trace sprite=" + std::to_string(it->id) +
                                 " frame=" + std::to_string(nestedFrame) +
                                 " placements=" + nestedPlacements.join(',').toStdString());
                    if (it->id == 1982 && nestedFrame == 0) {
                        for (auto nested = sprite->frames[nestedFrame].cbegin();
                             nested != sprite->frames[nestedFrame].cend(); ++nested)
                            logger.debug("input trace startup placement id=" +
                                         std::to_string(nested->id) + " matrix=" +
                                         std::to_string(nested->matrix.m11()) + "," +
                                         std::to_string(nested->matrix.m12()) + "," +
                                         std::to_string(nested->matrix.m21()) + "," +
                                         std::to_string(nested->matrix.m22()) + "," +
                                         std::to_string(nested->matrix.dx()) + "," +
                                         std::to_string(nested->matrix.dy()));
                    }
                    if (it->id == 1982 && nestedFrame == 1) {
                        for (auto nested = sprite->frames[nestedFrame].cbegin();
                             nested != sprite->frames[nestedFrame].cend(); ++nested) {
                            const auto linked = next->symbolClasses.value(nested->id);
                            logger.debug("input trace frame-one symbol id=" +
                                         std::to_string(nested->id) + " name=" +
                                         nested->instanceName.toStdString() + " class=" +
                                         nested->className.toStdString() + " linked=" +
                                         linked.toStdString() + " matrix=" +
                                         std::to_string(nested->matrix.m11()) + "," +
                                         std::to_string(nested->matrix.m12()) + "," +
                                         std::to_string(nested->matrix.m21()) + "," +
                                         std::to_string(nested->matrix.m22()) + "," +
                                         std::to_string(nested->matrix.dx()) + "," +
                                         std::to_string(nested->matrix.dy()));
                        }
                    }
                    if (it->id == 1982 && nestedFrame == 1) {
                        for (auto nested = sprite->frames[nestedFrame].cbegin();
                             nested != sprite->frames[nestedFrame].cend(); ++nested)
                            if (nested->id == 451)
                                logger.debug("input trace menu host sprite=1982 frame=1 id=451 matrix=" +
                                             std::to_string(nested->matrix.m11()) + "," +
                                             std::to_string(nested->matrix.m12()) + "," +
                                             std::to_string(nested->matrix.m21()) + "," +
                                             std::to_string(nested->matrix.m22()) + "," +
                                             std::to_string(nested->matrix.dx()) + "," +
                                             std::to_string(nested->matrix.dy()));
                    }
                }
            }
        }
    }
    auto persistedFiles = next->abc;
    const auto persistedPlan = compileNative && artifact.codeCurrent
                                   ? GameArtifactManager().readCompilationPlan(path)
                                   : QJsonObject{};
    const bool loadedPlan = restoreCompilationPlan(persistedPlan, persistedFiles);
    logger.info(std::string("SWF code artifact: ") +
                (loadedPlan ? "validated serialized methods loaded"
                 : compileNative ? "fresh method compilation" : "native compilation disabled"));
    auto jit = std::make_unique<NativeCompiler>();
    CompileResult result;
    if (compileNative) {
        result = jit->compile(loadedPlan ? persistedFiles : next->abc);
        logPhase("compile");
        GameArtifactManager().recordCompilation(path, result,
                                               loadedPlan ? persistedFiles : next->abc);
    } else {
        for (const auto &abc : next->abc)
            result.interpreted += abc.bodies.size();
        logPhase("compile-skipped");
    }
    bool allowed = next->complete;
    // A single asset diagnostic already clears `complete`, so name the ones that
    // did: without this the worker reports `playable: false` and nothing says why.
    if (!next->warnings.isEmpty())
        Logger::global().scoped("movie").warn(
            "load diagnostics: " + next->warnings.join(QStringLiteral("; ")).toStdString());
    // Keep a movie runnable when a placed optional morph cannot be interpolated
    // but its root timeline is intact. Morph parsing retains bounded start-shape
    // bounds for this fallback; rejecting the whole movie prevents unrelated
    // content and scripts from running. Unplaced malformed morphs and other
    // recoverable producer-export diagnostics remain subject to the corpus-size
    // gate below.
    size_t methodCount = 0;
    for (const auto &abc : next->abc)
        methodCount += size_t(abc.bodies.size());
    const auto largeMovie = next->swf.body.size() > Movie::kDegradedRecoveryBytes;
    const bool onlyMorphDiagnostics =
        !next->warnings.isEmpty() &&
        std::all_of(next->warnings.cbegin(), next->warnings.cend(), [](const QString &message) {
            return message.startsWith("Morph shape ") ||
                   message.startsWith("Morph-shape ");
        });
    const auto hasPlacedMorphFallback = [&next](const Timeline &timeline) {
        for (const auto &frame : timeline.frames)
            for (auto placement = frame.cbegin(); placement != frame.cend(); ++placement)
                if (placement->morphRatio.value_or(0.) > 0. &&
                    next->morphBounds.contains(placement->id) &&
                    !next->morphEdges.contains(placement->id))
                    return true;
        return false;
    };
    bool referencesMalformedMorph = onlyMorphDiagnostics &&
        std::any_of(next->warnings.cbegin(), next->warnings.cend(), [](const QString &message) {
            return message.startsWith("Morph-shape interpolation unavailable");
        }) && hasPlacedMorphFallback(next->timeline);
    if (onlyMorphDiagnostics && !referencesMalformedMorph)
        for (auto sprite = next->sprites.cbegin(); sprite != next->sprites.cend(); ++sprite)
            if (hasPlacedMorphFallback(sprite.value())) {
                referencesMalformedMorph = true;
                break;
            }
    const bool isolatedMorphRatioWarning =
        !next->warnings.isEmpty() &&
        std::all_of(next->warnings.cbegin(), next->warnings.cend(), [](const QString &message) {
            return message == QStringLiteral(
                                 "Morph-shape placement references an undecoded morph asset");
        });
    // DefineSprite is length delimited. The decoded ShowFrames remain
    // usable even if their count disagrees with the header or the trailing
    // End marker is missing. Keep reporting these diagnostics.
    const bool spriteFramingWarningsOnly =
        !next->warnings.isEmpty() &&
        std::all_of(next->warnings.cbegin(), next->warnings.cend(), [](const QString &message) {
            return message == QStringLiteral("Sprite frame count mismatch") ||
                   message == QStringLiteral("Sprite body ended without an End tag");
        });
    if (!allowed && (methodCount > 1000 || largeMovie || referencesMalformedMorph ||
                     isolatedMorphRatioWarning || spriteFramingWarningsOnly) &&
        !next->timeline.frames.empty()) {
        const auto recoverable = std::all_of(
            next->warnings.cbegin(), next->warnings.cend(), [](const QString &message) {
                return message.startsWith("DefineText ") || message.startsWith("Font ") ||
                       message == QStringLiteral(
                                      "Morph-shape placement references an undecoded morph asset") ||
                       message.startsWith("Morph shape ") ||
                       message.startsWith("Morph-shape interpolation") ||
                       message.startsWith("Morph-shape placement") ||
                       message.startsWith("Scene/frame label data decode failed") ||
                       message.startsWith("Placement references an empty depth") ||
                       message.startsWith("Sprite frame count mismatch") ||
                       message == QStringLiteral("Sprite body ended without an End tag") ||
                       (message.startsWith("Sprite ") && message.contains(" decode failed:")) ||
                       message.startsWith("Unresolved display character ") ||
                       message.startsWith("Unresolved bitmap ") ||
                       message.startsWith("Bitmap ") ||
                       message.startsWith("Root timeline decode failed: ") ||
                       (message.startsWith("Tag ") && message.contains(" is not implemented"));
            });
        if (recoverable) {
            allowed = true;
            logger.warn("allowing degraded playback after recoverable asset diagnostics");
        }
    }
    const bool unresolvedLevelPlacementsOnly =
        levelSession && !next->warnings.isEmpty() &&
        std::all_of(next->warnings.cbegin(), next->warnings.cend(),
                    [](const QString &message) {
                        return message.startsWith("Unresolved display character ");
                    });
    if (!allowed && unresolvedLevelPlacementsOnly && !next->timeline.frames.empty()) {
        // Ruffle drops an unresolved PlaceObject when instantiate_by_id returns
        // None, while continuing to execute the loaded MovieClip. A missing
        // nested display object in a loaded level does not invalidate its
        // remaining frame actions.
        allowed = true;
        logger.warn("allowing loaded-level playback with unresolved display placements");
    }
    bool avm2StartupReady = true;
    size_t avm2Probed = 0;
    size_t avm2StartupMethods = 0;
    bool startupCapOk = false;
    const auto requestedStartupCap = qEnvironmentVariable("NSR_STARTUP_METHOD_CAP").toULongLong(&startupCapOk);
    const size_t avm2StartupBudget = startupCapOk
                                         ? std::clamp<size_t>(requestedStartupCap, 1, 4096)
                                         : 256;
    std::vector<std::unique_ptr<Avm2Interpreter>> nextAvm2Runtimes;
    nextAvm2Runtimes.reserve(next->abc.size());
    for (const auto &abc : next->abc)
        nextAvm2Runtimes.push_back(std::make_unique<Avm2Interpreter>(abc));
    QHash<QString, AvmLinkedSymbol> linkedSymbols;
    for (auto it = next->symbolClasses.cbegin(); it != next->symbolClasses.cend(); ++it) {
        const auto bounds = next->characterBounds(it.key(), 0);
        if (bounds.isEmpty())
            continue;
        const AvmLinkedSymbol symbol{it.key(), bounds.size()};
        const auto className = it.value();
        if (!linkedSymbols.contains(className))
            linkedSymbols.insert(className, symbol);
        auto avmClassName = className;
        avmClassName.replace('.', "::");
        if (!linkedSymbols.contains(avmClassName))
            linkedSymbols.insert(avmClassName, symbol);
        const auto separator = avmClassName.lastIndexOf("::");
        if (separator >= 0) {
            const auto shortName = avmClassName.mid(separator + 2);
            if (!linkedSymbols.contains(shortName))
                linkedSymbols.insert(shortName, symbol);
        }
    }
    for (const auto &runtime : nextAvm2Runtimes)
        runtime->setLinkedSymbols(linkedSymbols);
    for (const auto &runtime : nextAvm2Runtimes)
        runtime->setExecutionStart(executionStart);
    QHash<uint16_t, qint64> soundAssets;
    QHash<uint16_t, QString> soundFormats;
    for (auto it = next->sounds.cbegin(); it != next->sounds.cend(); ++it)
        soundAssets.insert(it.key(), it->data.size());
    for (auto it = next->sounds.cbegin(); it != next->sounds.cend(); ++it)
        soundFormats.insert(it.key(), it->format);
    for (const auto &runtime : nextAvm2Runtimes) {
        runtime->setSoundAssets(soundAssets);
        runtime->setSoundFormats(soundFormats);
    }
    const auto assetRoot = QFileInfo(path).absolutePath();
    for (const auto &runtime : nextAvm2Runtimes)
        runtime->setAssetRoot(assetRoot);
    if (next->scripts) {
        const bool hasAvm1Actions =
            !next->frameScripts.isEmpty() || !next->initActions.isEmpty() ||
            !next->buttonActionSets.isEmpty() || !next->clipActionSets.isEmpty() ||
            std::any_of(next->sprites.cbegin(), next->sprites.cend(), [](const Timeline &sprite) {
                return !sprite.frameScripts.isEmpty();
            });
        if (next->abc.empty() && !hasAvm1Actions)
            allowed = false;
        for (size_t i = 0; i < next->abc.size(); ++i) {
            auto &abc = next->abc[i];
            if (abc.classes || abc.hasTraits || result.rejected || result.interpreted) {
                // Class-heavy SWFs use AVM2. Probe every script initializer through the
                // generic runtime before allowing the movie into the live window.
                for (auto method : abc.scripts) {
                    if (avm2StartupMethods++ >= avm2StartupBudget) {
                        avm2StartupReady = false;
                        logger.debug("AVM2 startup probe budget exhausted; remaining methods deferred");
                        break;
                    }
                    auto body = std::find_if(
                        abc.bodies.begin(), abc.bodies.end(),
                        [method](const Body &candidate) { return candidate.method == method; });
                    if (body == abc.bodies.end()) {
                        avm2StartupReady = false;
                        continue;
                    }
                    try {
                        // Startup probes must never monopolize launcher discovery. A
                        // normal event callback keeps the full interpreter budget;
                        // load-time probes use a smaller per-method cap and can fall
                        // back to the explicit unsupported diagnostic below.
                        nextAvm2Runtimes[i]->run(*body, {}, {}, 100000);
                        ++avm2Probed;
                    } catch (const std::exception &error) {
                        avm2StartupReady = false;
                        Logger::global().scoped("avm2").debug("startup method " +
                                                              std::to_string(method) +
                                                              " rejected: " + error.what());
                    }
                }
            }
            if (compileNative && !abc.classes && !abc.hasTraits) {
                if (result.rejected)
                    allowed = false;
                for (auto init : abc.scripts)
                    if (!jit->contains(i, init) || !abc.methods[init].params.empty())
                        allowed = false;
            }
        }
    }
    logPhase("startup-probe");
    if (allowed && avm2Probed == 0) {
        size_t lazyInvocations = 0;
        for (size_t i = 0; i < next->abc.size() && lazyInvocations < avm2StartupBudget; ++i)
            for (auto init : next->abc[i].scripts) {
                if (lazyInvocations++ >= avm2StartupBudget)
                    break;
                if (compileNative) {
                    jit->invoke(i, init);
                } else {
                    const auto body = std::find_if(
                        next->abc[i].bodies.cbegin(), next->abc[i].bodies.cend(),
                        [init](const Body &candidate) { return candidate.method == init; });
                    if (body != next->abc[i].bodies.cend())
                        nextAvm2Runtimes[i]->run(*body, {}, {}, 100000);
                }
            }
        if (lazyInvocations >= avm2StartupBudget)
            logger.debug("AVM2 lazy startup invocation budget exhausted; remaining methods deferred");
    }
    if (next->scripts && avm2StartupReady && avm2Probed)
        allowed = true;
    if (!allowed && largeMovie &&
        next->warnings.join(" ").contains("Root timeline decode failed:")) {
        allowed = true;
        logger.warn("large movie root recovery remains playable without a decoded script timeline");
    }
    if (allowed && !next->documentClass.isEmpty() && !nextAvm2Runtimes.empty()) {
        try {
            nextAvm2Runtimes.front()->bootstrapDocumentClass(next->documentClass);
            const auto rootValue = nextAvm2Runtimes.front()->globalProperty("root");
            const auto root = std::get_if<AvmObjectPtr>(&rootValue);
            if (root && *root && !next->timeline.frames.empty()) {
                size_t bindFrame = 0;
                while (bindFrame < next->timeline.frames.size() &&
                       next->timeline.frames[bindFrame].empty())
                    ++bindFrame;
                logger.debug("first-frame display placements=" +
                             std::to_string(next->timeline.frames.front().size()) +
                             " timeline frames=" + std::to_string(next->timeline.frames.size()) +
                             " symbol classes=" + std::to_string(next->symbolClasses.size()) +
                             " binding frame=" +
                             (bindFrame < next->timeline.frames.size()
                                  ? std::to_string(bindFrame + 1)
                                  : std::string("none")));
                int instantiated = 0;
                int reported = 0;
                int nestedInstantiated = 0;
                std::function<void(const AvmObjectPtr &, uint16_t, unsigned,
                                   const QTransform &, const QString &)> bindTimelineChildren;
                bindTimelineChildren = [&](const AvmObjectPtr &parent, uint16_t spriteId,
                                            unsigned depth, const QTransform &parentWorld,
                                            const QString &parentPath) {
                    if (!parent || depth > 8 || nestedInstantiated >= 512)
                        return;
                    const auto spriteIt = next->sprites.constFind(spriteId);
                    if (spriteIt == next->sprites.cend() || spriteIt->frames.empty())
                        return;
                    QSet<QString> boundKeys;
                    for (const auto &frame : spriteIt->frames) {
                      for (auto placementIt = frame.cbegin(); placementIt != frame.cend();
                           ++placementIt) {
                        const auto &nested = placementIt.value();
                        if (!nested.id || nestedInstantiated >= 512)
                            continue;
                        const auto key = timelineInstanceKey(parentPath, placementIt.key(), nested);
                        const bool linkedClass = next->symbolClasses.contains(nested.id);
                        if ((!linkedClass && nested.instanceName.isEmpty()) || boundKeys.contains(key))
                            continue;
                        boundKeys.insert(key);
                        AvmObjectPtr child;
                        if (next->symbolClasses.contains(nested.id))
                            child = nextAvm2Runtimes.front()->instantiateClass(
                                next->symbolClasses.value(nested.id));
                        if (!child)
                            child = nextAvm2Runtimes.front()->instantiateClass("MovieClip");
                        if (!child)
                            continue;
                        child->set("characterId", double(nested.id));
                        child->set("__timelineOwner", double(spriteId));
                        child->set("__timelinePlaced", false);
                        child->set("__timelineInstanceName", nested.instanceName);
                        child->set("__timelineInstanceKey", key);
                        const auto world = nested.matrix * parentWorld;
                        initializeTimelineProperties(child, world, nested.alpha, nested.visible);
                        if (!nested.instanceName.isEmpty()) {
                            child->set("name", nested.instanceName);
                            bindAvm1InstanceName(parent, nested.instanceName, child);
                        } else if (!nested.className.isEmpty()) {
                            child->set("name", nested.className);
                        }
                        parent->addChild(child);
                        const auto bounds = next->characterBounds(nested.id, 0);
                        if (!bounds.isEmpty()) {
                            child->set("width", std::max(1., std::abs(bounds.width())));
                            child->set("height", std::max(1., std::abs(bounds.height())));
                        }
                        ++nestedInstantiated;
                        bindTimelineChildren(child, nested.id, depth + 1, world, key);
                        if (child->type() && child->type()->metadata().name == "MainMenu")
                            nextAvm2Runtimes.front()->initializeInstance(child);
                      }
                    }
                };
                if (bindFrame == next->timeline.frames.size())
                    bindFrame = 0;
                const auto &rootPlacements = next->timeline.frames[bindFrame];
                for (auto placementIt = rootPlacements.cbegin();
                     placementIt != rootPlacements.cend(); ++placementIt) {
                    const auto &placement = placementIt.value();
                    if (reported < 32 && next->symbolClasses.contains(placement.id)) {
                        logger.debug("first-frame symbol id=" + std::to_string(placement.id) +
                                     " class=" + next->symbolClasses.value(placement.id).toStdString() +
                                     (placement.className.isEmpty()
                                          ? ""
                                          : " placementClass=" + placement.className.toStdString()));
                        ++reported;
                    }
                    if (instantiated >= 256 || placement.id == 0 ||
                        !next->symbolClasses.contains(placement.id))
                        continue;
                    const auto name = next->symbolClasses.value(placement.id);
                    if (name == next->documentClass)
                        continue;
                    if (auto child = nextAvm2Runtimes.front()->instantiateClass(name)) {
                        child->set("characterId", double(placement.id));
                        child->set("__timelineOwner", 0.);
                        child->set("__timelinePlaced", true);
                        child->set("__timelineInstanceName", placement.instanceName);
                        child->set("__timelineInstanceKey",
                                   timelineInstanceKey(QStringLiteral("root"), placementIt.key(),
                                                       placement));
                        initializeTimelineProperties(child, placement.matrix, placement.alpha,
                                                     placement.visible);
                        if (!placement.instanceName.isEmpty()) {
                            child->set("name", placement.instanceName);
                            bindAvm1InstanceName(*root, placement.instanceName, child);
                        } else if (!placement.className.isEmpty()) {
                            child->set("name", placement.className);
                        }
                        // A class-backed placement often has no constructor
                        // width/height yet. Use the bounded SWF frame as its
                        // hit area until the class supplies a tighter bound.
                        if (avmNumber(child->get("width")) <= 0. && next->swf.width > 0.)
                            child->set("width", next->swf.width);
                        if (avmNumber(child->get("height")) <= 0. && next->swf.height > 0.)
                            child->set("height", next->swf.height);
                        logger.debug("first-frame child id=" + std::to_string(placement.id) +
                                     " listeners=" + child->eventListenerNames().join(',').toStdString());
                        (*root)->addChild(std::move(child));
                        ++instantiated;
                    }
                }
                for (size_t i = 0; i < next->timeline.frames.size(); ++i) {
                    const auto &rootFrame = next->timeline.frames[i];
                    for (auto placementIt = rootFrame.cbegin();
                         placementIt != rootFrame.cend(); ++placementIt) {
                        const auto &placement = placementIt.value();
                        if (placement.id == 0 || !next->sprites.contains(placement.id))
                            continue;
                        const auto key = timelineInstanceKey(QStringLiteral("root"),
                                                             placementIt.key(), placement);
                        AvmObjectPtr parent;
                        for (size_t childIndex = 0; childIndex < (*root)->childCount(); ++childIndex) {
                            auto candidate = (*root)->childAt(childIndex);
                            if (candidate &&
                                avmString(candidate->get("__timelineInstanceKey")) == key) {
                                parent = std::move(candidate);
                                break;
                            }
                        }
                        if (parent)
                            bindTimelineChildren(parent, placement.id, 0, QTransform(), key);
                    }
                }
                if (instantiated)
                    logger.info("instantiated " + std::to_string(instantiated) +
                                " first-frame symbol classes");
                if (nestedInstantiated)
                    logger.info("bound " + std::to_string(nestedInstantiated) +
                                " nested timeline display objects");
            }
        } catch (const std::exception &error) {
            logger.debug("document class bootstrap failed: " + std::string(error.what()));
        }
    }
    logPhase("bootstrap");
    // Commit only after parsing and compilation succeed. Old native code is then released.
    avm1LoadedLevels.clear();
    avm1PendingXmlLoads.clear();
    nextAvm1TargetClipLoadId = -1;
    clearTimelineCaches();
    timelineSoundEvents.clear();
    activeTimelineStreams.clear();
    movie = std::move(next);
    if (NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE")) {
        QStringList scenes;
        for (const auto &scene : movie->scenes)
            scenes << scene.name + QStringLiteral("@") + QString::number(scene.offset);
        logger.debug("AVM1 scenes=" + scenes.join(',').toStdString());
    }
    avm2Runtimes = std::move(nextAvm2Runtimes);
    for (const auto &runtime : avm2Runtimes)
        if (runtime) {
            runtime->advanceNestedTimelines(0);
            runtime->setInstructionMetricsEnabled(metrics.enabled);
        }
    timers.clear();
    compiler = std::move(jit);
    compilation = std::move(result);
    compilationPlanLoaded = loadedPlan;
    tick = 0;
    simulationFrameSequence = 0;
    avm1PreloadedRootTags = std::min(
        movie->timeline.frameTagEnds.empty()
            ? uint64_t(0)
            : movie->timeline.frameTagEnds.back(),
        kAvm1PreloadTagsPerFrame);
    avm1StartupRootFrameActionsRun = false;
    metrics.simulationTicks = 0;
    metrics.avm1ActionDispatches = 0;
    metrics.avm1OpcodeNanoseconds.fill(0);
    metrics.avm1OpcodeSamples.fill(0);
    avm1Clock = 0;
    avm1RootStoppedSinceLastResume = false;
    fractional = 0;
    profileFrameCount = 0;
    profileRenderCount = 0;
    // Input state belongs to the loaded movie. Do not carry a held pointer
    // or queued events across an open, since that would suppress the first
    // button transition in the new movie and deliver stale launcher input.
    pointerPressed = false;
    avm1DraggedObject.reset();
    pointerStagePosition = {};
    dragOffset = {};
    hasPointerStagePosition = false;
    focusedEditableTextParentKey.clear();
    dragConstrained = false;
    dragBounds = {};
    pointerButtonTarget = 0;
    pointerButtonParentPath.clear();
    pointerButtonInstanceKey.clear();
    pressedButtonTarget = 0;
    pressedButtonParentPath.clear();
    input.clear();
    avm1Globals.clear();
    avm1RootVariableNames.clear();
    avm1Input.clear();
    avm1LocalScopes.clear();
    avm1WithScopes.clear();
    avm1FunctionReturns.clear();
    avm1FunctionCallSucceeded = true;
    avm1NavigationDepth = 0;
    avm1ActionExecutionDepth = 0;
    avm1ActionSequenceId = 0;
    avm1TimelineScriptSource = false;
    avm1PendingLabelGotoFrames.clear();
    avm1ExecutionTarget.reset();
    avm1TimelineInstances.clear();
    avm1InstanceNames.clear();
    avm1InstanceCounter = 1;
    avm1DrainingDeferredFrameScripts = false;
    avm1DeferFrameScriptDrain = false;
    avm1ForceQueueFrameEntry = false;
    avm1ForcedFrameEntry = false;
    avm1LevelEntryCreditedThisHost = false;
    avm1LevelEntryHostSequence = 0;
    avm1GotoBindEntryQueue = false;
    avm1DeferredFrameScripts.clear();
    avm1DeferredFrameScriptOrder = 0;
    avm1ClipExecutionSequence = 0;
    avm1DynamicCloneOrder = 0;
    avm1DynamicClones.clear();
    avm1Globals.insert(QStringLiteral("ACTIVATED"), true);
    avm1Root = std::make_shared<AvmObject>();
    const auto rootTimelinePath = avm1ParentSession ? avm1TargetPath
                                                    : QStringLiteral("_root");
    avm1Root->set(QStringLiteral("__timelineTargetPath"), rootTimelinePath);
    const auto rootExecutionSequence = avm1PendingLevelExecutionSequence != 0
        ? avm1PendingLevelExecutionSequence
        : nextAvm1ClipExecutionSequence();
    avm1Root->set(QStringLiteral("__avm1ClipExecutionSequence"),
                  double(rootExecutionSequence));
    avm1Root->set("currentFrame", 1.);
    avm1Root->set("playing", true);
    avm1Root->set("__timelineLastSessionTick", 0.);
    // The root IS a movie clip, but its bounds pair answers its CONTENT, not the
    // header RECT: the reference's node.bounds(BoundsMode::Script) unions the
    // current display list (leo56's `_root` answers 789.1 px of content against a
    // 400 px RECT). `refreshBoundTimeline` recomputes the pair every refresh.
    avm1Root->set("width", 0.);
    avm1Root->set("height", 0.);
    avm1Globals.insert(QStringLiteral("_root"), avm1Root);
    if (movie->swf.version >= 5) {
        avm1Globals.insert(QStringLiteral("NaN"), std::numeric_limits<double>::quiet_NaN());
        avm1Globals.insert(QStringLiteral("Infinity"), std::numeric_limits<double>::infinity());
        avm1Globals.insert(QStringLiteral("MovieClip"), std::make_shared<AvmCallable>(
            [](const std::vector<AvmValue> &) -> AvmValue { return std::monostate{}; },
            [](const std::vector<AvmValue> &, const AvmObjectPtr &receiver) -> AvmValue {
                return receiver;
            }));
        auto dateConstructor = std::make_shared<AvmCallable>(
            [](const std::vector<AvmValue> &) -> AvmValue { return std::monostate{}; },
            [](const std::vector<AvmValue> &, const AvmObjectPtr &receiver) -> AvmValue {
                receiver->set("__avm1BuiltinClass", QStringLiteral("Date"));
                return receiver;
            });
        dateConstructor->avm1Properties()->set("prototype", std::make_shared<AvmObject>());
        avm1Globals.insert(QStringLiteral("Date"), dateConstructor);
        auto xmlConstructor = std::make_shared<AvmCallable>(
            [](const std::vector<AvmValue> &) -> AvmValue {
                return std::monostate{};
            },
            [this](const std::vector<AvmValue> &arguments,
                   const AvmObjectPtr &receiver) -> AvmValue {
                if (!receiver)
                    return std::monostate{};
                receiver->set(QStringLiteral("__avm1BuiltinClass"), QStringLiteral("XML"));
                receiver->set(QStringLiteral("loaded"), false);
                receiver->set(QStringLiteral("ignoreWhite"), false);
                receiver->set(QStringLiteral("status"), 0.);
                if (!arguments.empty())
                    receiver->set(QStringLiteral("__xml"), avmString(arguments.front()));
                auto loadMethod = std::make_shared<AvmCallable>(
                    [](const std::vector<AvmValue> &) -> AvmValue {
                        return false;
                    },
                    AvmCallable::ConstructorCallback{},
                    [this](const std::vector<AvmValue> &args,
                           const AvmObjectPtr &document) -> AvmValue {
                        if (args.empty() ||
                            std::holds_alternative<std::nullptr_t>(args.front()))
                            return false;
                        return loadAvm1Xml(document, avmString(args.front()));
                    });
                receiver->set(QStringLiteral("load"), std::move(loadMethod));
                return receiver;
            });
        avm1Globals.insert(QStringLiteral("XML"), std::move(xmlConstructor));
        for (const auto &className : {QStringLiteral("Sound"), QStringLiteral("TextSnapshot")}) {
            const QStringList methodNames = className == "Sound"
                ? QStringList{ "getPan", "getTransform", "setPan", "setTransform", "setVolume", "getVolume", "stop", "attachSound", "start" }
                : QStringList{ "getCount", "setSelected", "getSelected", "getText", "getSelectedText", "hitTestTextNearPos", "findText", "setSelectColor", "getTextRunInfo" };
            auto constructor = std::make_shared<AvmCallable>(
                [](const std::vector<AvmValue> &) -> AvmValue { return std::monostate{}; },
                [className](const std::vector<AvmValue> &, const AvmObjectPtr &receiver) -> AvmValue {
                    receiver->set("__avm1BuiltinClass", className);
                    return receiver;
                });
            auto prototype = std::make_shared<AvmObject>();
            prototype->set("__avm1BuiltinPrototype", className);
            for (const auto &methodName : methodNames) {
                if (className == "TextSnapshot")
                    prototype->set(methodName, std::monostate{});
                else
                    prototype->set(methodName, std::make_shared<AvmCallable>(
                        [](const std::vector<AvmValue> &) -> AvmValue { return std::monostate{}; }));
                if (className == "Sound")
                    prototype->changeAvm1PropertyFlags(methodName, 1, 0);
            }
            constructor->avm1Properties()->set("prototype", prototype);
            avm1Globals.insert(className, constructor);
        }
        const auto version = movie->swf.version;
        avm1Globals.insert(QStringLiteral("ASSetPropFlags"), std::make_shared<AvmCallable>(
            [version](const std::vector<AvmValue> &args) -> AvmValue {
                if (args.size() < 2)
                    return std::monostate{};
                const auto object = std::get_if<AvmObjectPtr>(&args.front());
                if (!object || !*object)
                    return std::monostate{};
                const auto flags = [&](size_t index) {
                    return index < args.size() ? uint16_t(avm1vm::toInt32(args[index], version)) : uint16_t(0);
                };
                const auto names = std::holds_alternative<std::nullptr_t>(args[1])
                                       ? (*object)->propertyNames()
                                       : avm1vm::legacyString(args[1], version).split(',');
                for (const auto &name : names)
                    (*object)->changeAvm1PropertyFlags(name, flags(2), flags(3));
                return std::monostate{};
            }));
        avm1Globals.insert(QStringLiteral("isNaN"), std::make_shared<AvmCallable>(
            [version](const std::vector<AvmValue> &args) -> AvmValue {
                return args.empty() || std::isnan(avm1vm::legacyNumber(args.front(), version));
            }));
        avm1Globals.insert(QStringLiteral("isFinite"), std::make_shared<AvmCallable>(
            [version](const std::vector<AvmValue> &args) -> AvmValue {
                return !args.empty() && std::isfinite(avm1vm::legacyNumber(args.front(), version));
            }));
        const auto box = [](const AvmValue &value) -> AvmValue {
            if (std::holds_alternative<AvmObjectPtr>(value))
                return value;
            auto object = std::make_shared<AvmObject>();
            if (!std::holds_alternative<std::monostate>(value) &&
                !std::holds_alternative<std::nullptr_t>(value))
                object->set("__avm1BoxedValue", value);
            return object;
        };
        for (const auto &name : {QStringLiteral("Object"), QStringLiteral("Number"),
                                 QStringLiteral("Boolean"), QStringLiteral("String")}) {
            const auto convert = [name, version, box](const std::vector<AvmValue> &args) -> AvmValue {
                const auto value = args.empty() ? AvmValue(std::monostate{}) : args.front();
                if (name == "Object") {
                    auto result = box(value);
                    if (args.empty() || std::holds_alternative<std::monostate>(value) ||
                        std::holds_alternative<std::nullptr_t>(value))
                        std::get<AvmObjectPtr>(result)->set("__avm1BareObject", true);
                    return result;
                }
                if (name == "Number")
                    return args.empty() ? 0. : avm1vm::legacyNumber(value, version);
                if (name == "Boolean")
                    return args.empty() ? AvmValue(std::monostate{})
                                        : AvmValue(avm1ConditionTruthy(value, version));
                return args.empty() ? QString{} : avm1vm::legacyString(value, version);
            };
            avm1Globals.insert(name, std::make_shared<AvmCallable>(convert,
                [convert, box, name](const std::vector<AvmValue> &args, const AvmObjectPtr &receiver) -> AvmValue {
                    if (name == "Object" &&
                        (args.empty() || std::holds_alternative<std::monostate>(args.front()) ||
                         std::holds_alternative<std::nullptr_t>(args.front())))
                        return receiver;
                    if (name == "Boolean" && args.empty())
                        return box(false);
                    return box(convert(args));
                }));
        }
    }
    avm1KeyObject = std::make_shared<AvmObject>();
    avm1Globals.insert(QStringLiteral("Key"), avm1KeyObject);
    avm1MathObject = std::make_shared<AvmObject>();
    avm1Globals.insert(QStringLiteral("Math"), avm1MathObject);
    avm1TargetPath = rootTimelinePath;
    if (avm2Runtimes.empty() && !movie->timeline.frames.empty()) {
        size_t boundInstances = 0;
        std::function<void(const AvmObjectPtr &, const Timeline &, uint16_t,
                           const QString &, const QTransform &, unsigned)> bindTimeline;
        bindTimeline = [&](const AvmObjectPtr &parent, const Timeline &timeline,
                           uint16_t ownerId, const QString &parentKey,
                           const QTransform &parentWorld, unsigned depth) {
            if (!parent || depth > 8 || boundInstances >= kMaxAvm1TimelineBindings)
                return;
            QSet<QString> visited;
            for (size_t frameIndex = 0; frameIndex < timeline.frames.size(); ++frameIndex) {
                const auto &frame = timeline.frames[frameIndex];
                for (auto placementIt = frame.cbegin(); placementIt != frame.cend();
                     ++placementIt) {
                    const auto &placement = placementIt.value();
                    // Env-gated bind trace: one record per authored placement with the
                    // decision NSR takes (keep / skip-no-id / skip-clip-depth / skip-duplicate),
                    // so a placement-set divergence reads off the log instead of off a guess.
                    if (NSR_TRACE_ENABLED("NSR_TRACE_BINDINGS")) {
                        const auto key = timelineInstanceKey(parentKey, placementIt.key(), placement);
                        const char *decision = "keep";
                        if (!placement.id)
                            decision = "skip-no-id";
                        else if (placement.clipDepthFlag)
                            decision = "skip-clip-depth";
                        else if (visited.contains(key))
                            decision = "skip-duplicate";
                        Logger::global().scoped("session.bind").debug(
                            "owner=" + std::to_string(ownerId) + " frame=" +
                            std::to_string(frameIndex + 1) + " depth=" +
                            std::to_string(placementIt.key()) + " id=" +
                            std::to_string(placement.id) + " name=" +
                            placement.instanceName.toStdString() + " decision=" + decision);
                    }
                    if (!placement.id)
                        continue;
                    // A PlaceObject2 carrying the ClipDepth flag is a clip DEFINITION. Measured split:
                    // at the HOST timeline the reference keeps it out of the container's children
                    // (`tests/runtime_tests.cpp:7662-7679` pins `childCount() == 1` for `avm1-clipdepth
                    // -not-a-child-demo.swf`, whose clip at depth 1 is followed by an unnamed sprite at
                    // depth 2 answering `instance1`), but inside a sprite timeline the placement IS a
                    // child: rabbitkiller's `_root.schild` (DefineSprite 108) answers `avm1.clip._root
                    // .schild.childCount` 7 with `childAt5` 57 for its depth-49 char-57 tag payload `46
                    // 31 00 39 00 00 33 00` (flags 0x46, ClipDepth 51 read through tests/swf_builder.py's
                    // reader), where dropping it answered 6 with `childAt5` 58. Handles and add-order nu
                    // mbers stay gated on sprites and buttons, so a shape clip definition consumes none.
                    if (placement.clipDepthFlag && ownerId == 0)
                        continue;
                    const auto key = timelineInstanceKey(parentKey, placementIt.key(), placement);
                    if (visited.contains(key))
                        continue;
                    visited.insert(key);
                    auto child = avm1TimelineInstances.value(key);
                    if (!child) {
                        child = std::make_shared<AvmObject>();
                        // An unnamed movie-clip placement still needs a handle, because a target
                        // path into that level and that level's own debug-state path both answer
                        // through a name. The handle stays separate from `__timelineInstanceName`,
                        // which is the authored identity the placement lifetime matches on, so an
                        // unnamed placement keeps matching its authored placement while still
                        // answering `instanceN`. The reference numbers only MOVIE CLIPS in AVM1
                        // from one player-wide counter (`../RuffleTrace/core/src/display_object/
                        // movie_clip.rs:2765`, `set_default_instance_name` in `post_instantiation`;
                        // the shape/text/button variants at `graphic.rs:302` name only for AVM2
                        // movies), measured on leo56 with an instrumented naming site: the named
                        // ids are 0 (root), 10, 21, 234, 61, ... — shapes and clip definitions
                        // consume nothing and the container (id 234) is `instance3`. So NSR hands
                        // a handle to a movie-clip instance at first placement only; a shape or
                        // text stays nameless and its debug path collapses onto the parent's,
                        // like the reference worker's `emit_clips` (`avm1-unnamed-instance-
                        // numbering-demo.swf` pins that the shape consumes nothing and the sprite
                        // behind it answers `instance1`).
                        // The handle is NOT assigned here: the reference names an unnamed
                        // display object when it is ADDED to the display list, from one
                        // counter (`../RuffleTrace/core/src/display_object.rs:2818`,
                        // `set_default_instance_name`, called from every display object's
                        // `on_add`), so leo56's unnamed root container is `instance3` — the
                        // third object actually added — not the 258th instance a static
                        // timeline walk would number it. `refreshBoundTimeline`'s placement
                        // site assigns the handle on first placement in add order instead;
                        // `avm1-unnamed-instance-numbering-demo.swf` pins that an unnamed
                        // shape consumes `instance1` before the unnamed sprite behind it
                        // answers `instance2`, and the step-1 duel rung needs those add-order
                        // numbers before its debug-state keys can intersect at all
                        // (`shared-keys=0` while bind-time numbers named the same container
                        // `instance258`).
                        const auto instanceHandle = placement.instanceName;
                        child->set("characterId", double(placement.id));
                        child->set("__timelineOwner", double(ownerId));
                        child->set("__timelinePlaced", false);
                        child->set("__timelineInstanceName", placement.instanceName);
                        child->set("__timelineInstanceHandle", instanceHandle);
                        child->set("__timelineInstanceKey", key);
                        child->set("__timelineParentInstanceKey", parentKey);
                        const auto targetPath = parent == avm1Root
                                                    ? rootTimelinePath
                                                    : avmString(parent->get("__timelineTargetPath"));
                        child->set("__timelineTargetPath",
                                   instanceHandle.isEmpty()
                                       ? targetPath
                                       : targetPath + QLatin1Char('.') + instanceHandle);
                        // The widened debug key's segment: a named placement carries its handle
                        // plus the placement depth (unique among siblings), a nameless one
                        // carries only `@depth`, so a nameless child never shares a key with
                        // the parent it collapses onto under the target-path rule.
                        const auto bindUniquePath = parent == avm1Root
                                                        ? rootTimelinePath
                                                        : avmString(parent->get("__timelineUniquePath"));
                        child->set("__timelineUniquePath",
                                   (bindUniquePath.isEmpty() ? rootTimelinePath : bindUniquePath) +
                                   QLatin1Char('.') +
                                   (instanceHandle.isEmpty()
                                        ? QStringLiteral("@%1").arg(placementIt.key())
                                        : instanceHandle + QLatin1Char('#') + QString::number(placementIt.key())));
                        initializeTimelineProperties(child, placement.matrix,
                                                     placement.alpha, placement.visible);
                        setTimelinePlacementColor(child, placement.colorMul, placement.colorAdd,
                                                  placement.alphaAdd);
                        child->set("name", placement.instanceName);
                        child->set("currentFrame", 1.);
                        child->set("playing", true);
                        child->set("__timelineLastSessionTick", 0.);
                        if (const auto sprite = movie->sprites.constFind(placement.id);
                            sprite != movie->sprites.cend() && !sprite->frames.empty()) {
                            child->set("totalFrames", double(sprite->frames.size()));
                        }
                        child->set("__matrixA", double(DisplayMatrix::toRawFixed16(placement.matrix.m11())));
                        child->set("__matrixB", double(DisplayMatrix::toRawFixed16(placement.matrix.m12())));
                        child->set("__matrixC", double(DisplayMatrix::toRawFixed16(placement.matrix.m21())));
                        child->set("__matrixD", double(DisplayMatrix::toRawFixed16(placement.matrix.m22())));
                        child->set("__matrixTx", double(std::llround(placement.matrix.dx() * 20. * 65536.)));
                        child->set("__matrixTy", double(std::llround(placement.matrix.dy() * 20. * 65536.)));
                        const auto bounds = movie->characterBounds(placement.id, 0);
                        if (!bounds.isEmpty()) {
                            child->set("width", std::max(1., std::abs(bounds.width())));
                            child->set("height", std::max(1., std::abs(bounds.height())));
                        }
                        parent->addChild(child);
                        avm1TimelineInstances.insert(key, child);
                        if (!placement.instanceName.isEmpty())
                            avm1InstanceNames.insert(placement.instanceName);
                        ++boundInstances;
                    }
                    if (const auto sprite = movie->sprites.constFind(placement.id);
                        sprite != movie->sprites.cend() && !sprite->frames.empty())
                        bindTimeline(child, *sprite, placement.id, key,
                                     placement.matrix * parentWorld, depth + 1);
                }
            }
        };
        bindTimeline(avm1Root, movie->timeline, 0, QStringLiteral("root"),
                     QTransform(), 0);
        if (boundInstances)
            logger.debug("bound " + std::to_string(boundInstances) +
                         " AVM1 timeline display instances");
    }
    bool interleavedRootActionsAndPlacements = false;
    if (!avm1FirstLevelFramePending) {
        // On first entry, when all root DoAction tags precede every placement,
        // run them before those newly placed clips' frame-1 actions. If a
        // placement precedes the root actions, its frame-1 action runs first.
        // Preserve those all-before/all-after cases from the SWF tag order.
        const auto rootScriptOrders = movie->timeline.frameScriptTagOrders.value(0);
        bool rootScriptBeforeEveryPlacement = !rootScriptOrders.isEmpty();
        bool placementBeforeRootScript = false;
        bool placementAfterRootScript = false;
        const auto rootFrame = movie->timeline.frames.empty()
                                   ? Frame{}
                                   : movie->timeline.frames.front();
        bool hasRootPlacement = false;
        if (rootScriptBeforeEveryPlacement) {
            for (auto it = rootFrame.cbegin(); it != rootFrame.cend(); ++it) {
                const auto placementOrder = it.value().frameTagOrder;
                if (!placementOrder)
                    continue;
                hasRootPlacement = true;
                for (const auto scriptOrder : rootScriptOrders) {
                    placementBeforeRootScript |= placementOrder < scriptOrder;
                    placementAfterRootScript |= placementOrder > scriptOrder;
                }
                if (placementOrder <= rootScriptOrders.back()) {
                    rootScriptBeforeEveryPlacement = false;
                }
            }
        }
        rootScriptBeforeEveryPlacement &= hasRootPlacement;
        interleavedRootActionsAndPlacements =
            placementBeforeRootScript && placementAfterRootScript;
        // A loaded level joins the host's global first-frame action queue:
        // bind its nested clips now, then let the host and level root actions
        // enqueue work before those fresh child entries drain.
        const bool deferInitialChildEntries =
            levelSession || rootScriptBeforeEveryPlacement;
        if (interleavedRootActionsAndPlacements) {
            // Queue placed clips' frame-1 actions so the root DoAction tags can
            // drain entries at their authored tag boundaries below.
            avm1DeferFrameScriptDrain = true;
            avm1ForceQueueFrameEntry = true;
            refreshBoundTimeline(0, true);
            avm1ForceQueueFrameEntry = false;
        } else {
            refreshBoundTimeline(0, !deferInitialChildEntries);
        }
    }
    playable = allowed;
    paused = !allowed;
    pauseReason = allowed ? PauseReason::Runner : PauseReason::Unsupported;
    if (allowed) {
        for (auto it = movie->initActions.cbegin(); it != movie->initActions.cend(); ++it) {
            try {
                const auto program = movie->avm1Program(it.value());
                if (!executeActionRecords(program->instructions))
                    throw std::runtime_error("DoInitAction execution stopped");
            } catch (const std::exception &error) {
                Logger::global().scoped("avm1.init").debug(
                    "DoInitAction for sprite " + std::to_string(it.key()) +
                    " rejected: " + error.what());
                if (!movie->warnings.contains("DoInitAction execution is partially implemented"))
                    movie->warnings << "DoInitAction execution is partially implemented";
                playable = false;
                paused = true;
                pauseReason = PauseReason::Unsupported;
                break;
            }
        }
    }
    // Adobe CLIPEVENTFLAGS (docs/swf-spec-19.txt:1336-1337 widths, :1342-1376 names
    // printed high-to-low inside each byte) calls this load trio ClipEventLoad 0x01
    // (:1349), ClipEventInitialize 0x200 (:1362) and ClipEventConstruct 0x40000
    // (:1367); the 0x4000 mask this block used before those names are pinned is
    // ClipEventRollOut, so a clip's on(rollout) handler used to run once at movie load
    // while its on(initialize) handler never did. This trio still covers only the root
    // movie's own placements; a clip instance created later (loaded level, dynamic
    // attach) gets no initialize or construct yet.
    if (allowed && !dispatchClipActions(1u) && !movie->warnings.contains("Unsupported load ClipAction"))
        movie->warnings << "Unsupported load ClipAction";
    if (allowed && !dispatchClipActions(0x200u) && !movie->warnings.contains("Unsupported initialize ClipAction"))
        movie->warnings << "Unsupported initialize ClipAction";
    if (allowed && !dispatchClipActions(0x40000u) && !movie->warnings.contains("Unsupported construct ClipAction"))
        movie->warnings << "Unsupported construct ClipAction";
    if (allowed && !levelSession) {
        if (!runFrameScript(0, true)) {
            if (!movie->warnings.contains("Unsupported frame-script action"))
                movie->warnings << "Unsupported frame-script action";
            playable = false;
            paused = true;
            pauseReason = PauseReason::Unsupported;
        } else {
            avm1StartupRootFrameActionsRun = true;
            // Frame scripts can assign variables bound to visible EditText
            // fields; refresh those display values before the first render.
            refreshBoundTimeline(0);
            if (interleavedRootActionsAndPlacements) {
                avm1DeferFrameScriptDrain = false;
                drainDeferredFrameScripts();
            }
        }
    }
    finalizeAvm1LevelInstantiations();
    if (allowed)
        queueFrameSounds(0);
    logger.info("compiled native=" + std::to_string(compilation.compiled) +
                " interpreted=" + std::to_string(compilation.interpreted) +
                " rejected=" + std::to_string(compilation.rejected) +
                " avm2-startup=" + std::to_string(avm2Probed));
}

std::optional<long long> Session::firstOpcodeLookupMs() const {
    std::optional<long long> result;
    for (const auto &runtime : avm2Runtimes) {
        if (!runtime)
            continue;
        const auto value = runtime->firstOpcodeLookupMs();
        if (value && (!result || *value < *result))
            result = value;
    }
    return result;
}

void Session::setExecutionMetricsEnabled(bool enabled) {
    metrics.enabled = enabled;
    for (const auto &runtime : avm2Runtimes)
        if (runtime)
            runtime->setInstructionMetricsEnabled(enabled);
}

uint64_t Session::avm2InstructionDispatchCount() const {
    uint64_t count = 0;
    for (const auto &runtime : avm2Runtimes)
        if (runtime)
            count += runtime->instructionDispatchCount();
    return count;
}

QVector<RuntimeRenderItem> Session::runtimeRenderItems(const AvmObjectPtr &renderRoot) const {
    QVector<RuntimeRenderItem> runtimeItems;
    QHash<QString, uint16_t> linkedClasses;
    for (auto it = movie->symbolClasses.cbegin(); it != movie->symbolClasses.cend(); ++it)
        linkedClasses.insert(it.value(), it.key());
    const auto classId = [&](const AvmObjectPtr &object) {
        auto id = uint16_t(std::clamp(avmNumber(object->get("characterId")), 0., 65535.));
        if (!id && object->type()) {
            auto name = object->type()->metadata().name;
            if (linkedClasses.contains(name))
                id = linkedClasses.value(name);
            else if (name.contains("::")) {
                name = name.section("::", -1);
                id = linkedClasses.value(name, 0);
            }
        }
        return id;
    };
    std::function<void(const AvmObjectPtr &, const QTransform &, double, bool, unsigned)> collect;
    collect = [&](const AvmObjectPtr &parent, const QTransform &parentMatrix,
                  double parentAlpha, bool parentVisible, unsigned depth) {
        if (!parent || depth > 32)
            return;
        for (size_t i = 0; i < parent->childCount(); ++i) {
            const auto child = parent->childAt(i);
            if (!child)
                continue;
            const bool isTimelineBound = child->contains("__timelineOwner");
            if (isTimelineBound && avm2Runtimes.empty() && !avmTruthy(child->get("__timelinePlaced")))
                continue;
            const auto cached = isTimelineBound && avm2Runtimes.empty()
                                    ? cachedDisplayMatrix(child) : std::nullopt;
            const auto local = cached ? *cached : displayMatrixFromProperties(
                child, avmNumber(child->get("x")), avmNumber(child->get("y")));
            const auto world = isTimelineBound && !avm2Runtimes.empty()
                                   ? local : local * parentMatrix;
            const auto childAlpha = child->contains("alpha")
                                        ? avmNumber(child->get("alpha")) : 1.;
            const auto alpha = parentAlpha * std::clamp(childAlpha, 0., 1.);
            const auto visible = parentVisible &&
                                 (!child->contains("visible") || avmTruthy(child->get("visible")));
            if (NSR_TRACE_ENABLED("NSR_TRACE_COLLECT") &&
                (avmTruthy(child->get("__runtimeCreatedDisplayObject")) ||
                 avmTruthy(child->get("__timelineDynamicClone")))) {
                Logger::global().scoped("session.collect").debug(
                    "candidate name=" + avmString(child->get("name")).toStdString() +
                    " char=" + std::to_string(avmNumber(child->get("characterId"))) +
                    " tlOwner=" + std::to_string(int(child->contains("__timelineOwner"))) +
                    " dynClone=" + std::to_string(avmTruthy(child->get("__timelineDynamicClone"))) +
                    " runtime=" + std::to_string(avmTruthy(child->get("__runtimeCreatedDisplayObject"))) +
                    " frame=" + std::to_string(avmNumber(child->get("currentFrame"))) +
                    " visible=" + std::to_string(int(visible)) +
                    " alpha=" + std::to_string(alpha) +
                    " depth=" + std::to_string(depth + 1) +
                    " world=" + std::to_string(world.dx()) + "," + std::to_string(world.dy()));
            }
            if (visible && !isTimelineBound &&
                avmTruthy(child->get("__runtimeCreatedDisplayObject"))) {
                const auto id = classId(child);
                if (id) {
                    const auto mul = [&](const QString &key, double fallback) {
                        return child->contains(key) ? avmNumber(child->get(key)) : fallback;
                    };
                    runtimeItems.push_back({id,
                        uint64_t(std::max(0., avmNumber(child->get("currentFrame")) - 1.)),
                        world, alpha, avmString(child->get("name")),
                        {},
                        QVector3D(mul(QStringLiteral("__timelineColorMulR"), 1.),
                                  mul(QStringLiteral("__timelineColorMulG"), 1.),
                                  mul(QStringLiteral("__timelineColorMulB"), 1.)),
                        QVector3D(mul(QStringLiteral("__timelineColorAddR"), 0.),
                                  mul(QStringLiteral("__timelineColorAddG"), 0.),
                                  mul(QStringLiteral("__timelineColorAddB"), 0.)),
                        mul(QStringLiteral("__timelineAlphaAdd"), 0.), {}, 0});
                    runtimeItems.last().parentPath = depth == 0
                                                         ? QStringLiteral("root")
                                                         : avmString(parent->get(
                                                               QStringLiteral("__timelineInstanceKey")));
                    runtimeItems.last().timelineDepth = uint16_t(std::clamp(
                        avmNumber(child->get(QStringLiteral("__timelineDepth"))), 0., 65535.));
                    runtimeItems.last().renderPath = avmString(
                        child->get(QStringLiteral("__timelineInstanceKey")));
                    if (runtimeItems.last().renderPath.isEmpty())
                        runtimeItems.last().renderPath =
                            QStringLiteral("runtime:%1:%2")
                                .arg(id)
                                .arg(qint64(avmNumber(child->get(
                                    QStringLiteral("__timelineDepth")))));
                    if (NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE_RABBIT") &&
                        avmTruthy(child->get("__timelineDynamicClone"))) {
                        QStringList descendants;
                        for (size_t childIndex = 0;
                             childIndex < child->childCount() && descendants.size() < 16;
                             ++childIndex) {
                            const auto nested = child->childAt(childIndex);
                            if (!nested)
                                continue;
                            descendants << avmString(nested->get("__timelineInstanceName")) +
                                QStringLiteral("#") +
                                QString::number(avmNumber(nested->get("characterId"))) +
                                QStringLiteral("f") +
                                QString::number(avmNumber(nested->get("currentFrame"))) +
                                (avmTruthy(nested->get("visible")) ? QStringLiteral("v")
                                                                    : QStringLiteral("h"));
                        }
                        Logger::global().scoped("session.rabbit").debug(
                            "movie=" + (movie ? movie->path.toStdString() : std::string("<none>")) +
                            " "
                            "clone=" + avmString(child->get("name")).toStdString() +
                            " path=" + avmString(child->get("__timelineTargetPath")).toStdString() +
                            " id=" + std::to_string(id) +
                            " frame=" + std::to_string(avmNumber(child->get("currentFrame"))) +
                            " local=" + std::to_string(avmNumber(child->get("x"))) + "," +
                                std::to_string(avmNumber(child->get("y"))) +
                            " scale=" + std::to_string(avmNumber(child->get("scaleX"))) + "," +
                                std::to_string(avmNumber(child->get("scaleY"))) +
                            " world=" + std::to_string(world.dx()) + "," +
                                std::to_string(world.dy()) +
                            " matrixScale=" + std::to_string(world.m11()) + "," +
                                std::to_string(world.m22()) +
                            " bounds=" + std::to_string(movie->characterBounds(
                                id, uint64_t(std::max(0., avmNumber(child->get("currentFrame")) - 1.))).width()) +
                                "x" + std::to_string(movie->characterBounds(
                                id, uint64_t(std::max(0., avmNumber(child->get("currentFrame")) - 1.))).height()) +
                            " visible=" + std::to_string(visible) +
                            " children=" + descendants.join(',').toStdString());
                    }
                    if (NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE")) {
                        const auto objectName = avmString(child->get("name"));
                        const auto parentName = avmString(parent->get("name"));
                        const auto typeName = child->type()
                                                  ? child->type()->metadata().name
                                                  : QStringLiteral("<untyped>");
                        Logger::global().scoped("session.timeline").debug(
                            "runtime child id=" + std::to_string(id) +
                            " depth=" + std::to_string(depth + 1) +
                            " name=" + objectName.toStdString() +
                            " type=" + typeName.toStdString() +
                            " parent=" + parentName.toStdString());
                    }
                }
            }
            collect(child, world, alpha, visible, depth + 1);
        }
    };
    collect(renderRoot, QTransform(), 1., true, 0);
    return runtimeItems;
}

QImage Session::renderFrame(QSize size, int asset, bool transparentBackground,
                            unsigned levelDepth) const {
    if (!movie)
        return {};
    const bool profileFrames = NSR_TIMING_ENABLED("NSR_PROFILE_FRAMES");
    const auto renderStart = profileFrames ? std::chrono::steady_clock::now()
                                           : std::chrono::steady_clock::time_point{};
    auto renderRoot = avm1Root;
    if (!avm2Runtimes.empty()) {
        const auto rootValue = avm2Runtimes.front()->globalProperty("root");
        const auto root = std::get_if<AvmObjectPtr>(&rootValue);
        renderRoot = root ? *root : AvmObjectPtr{};
    }
    auto renderTick = tick;
    if (asset < 0 && renderRoot && !movie->timeline.frames.empty()) {
        if (avmTruthy(renderRoot->get("__timelineExplicitFrame")))
            renderTick = uint64_t(std::clamp(avmNumber(renderRoot->get("currentFrame")), 1.,
                                            double(movie->timeline.frames.size())) - 1.);
    }
    const auto runtimeItems = asset < 0 && renderRoot
                                  ? runtimeRenderItems(renderRoot) : QVector<RuntimeRenderItem>{};
    if (NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE")) {
        QStringList ids;
        for (const auto &item : runtimeItems) {
            const auto kind = movie->sprites.contains(item.characterId) ? "sprite"
                              : movie->shapes.contains(item.characterId) ? "shape"
                              : movie->images.contains(item.characterId) ? "bitmap"
                              : movie->textAssets.contains(item.characterId) ? "text"
                                                                             : "unknown";
            ids << QString::number(item.characterId) + "@" +
                       QString::number(item.matrix.dx(), 'f', 1) + "," +
                       QString::number(item.matrix.dy(), 'f', 1) + " s=" +
                       QString::number(item.matrix.m11(), 'f', 3) + "," +
                       QString::number(item.matrix.m22(), 'f', 3) + ":" + kind + ":" +
                       item.instanceName;
        }
        Logger::global().scoped("session.timeline").debug(
            "runtime render items=" + std::to_string(runtimeItems.size()) +
            " id@position=" + ids.join(',').toStdString());
    }
    const bool drawLoadedLevels = asset < 0 && levelDepth < 8 &&
                                  !avm1LoadedLevels.isEmpty();
    auto frame = movie->render(renderTick, size, asset, &timelineFrameOverrides, runtimeItems,
                               transparentBackground);
    // Flash levels are composited above _level0, with higher numbered levels
    // above lower numbered levels, but only after the host timeline navigated into
    // them: a level loaded through GetURL/GetURL2 stays at frame 0 with its frame-1
    // tags unapplied and the reference never auto-advances stage children, so a
    // preloaded level must not paint over host menu frames (RabbitKiller's level2
    // and level3 preloads sitting on the menu were exactly this). Keep the root
    // movie at the bottom, then paint navigated local SWFs in level order; each
    // nested render clips itself to that SWF's stage and leaves its letterbox transparent.
    if (drawLoadedLevels && !frame.isNull()) {
        QPainter levelPainter(&frame);
        QList<int> levelIds = avm1LoadedLevels.keys();
        std::sort(levelIds.begin(), levelIds.end());
        for (const auto levelId : levelIds) {
            const auto level = avm1LoadedLevels.constFind(levelId);
            if (level == avm1LoadedLevels.cend() || level->targetClip ||
                !level->session || !level->navigated)
                continue;
            const auto levelFrame = level->session->renderFrame(size, -1, true, levelDepth + 1);
            if (!levelFrame.isNull())
                levelPainter.drawImage(0, 0, levelFrame);
        }
    }
    if (asset >= 0 || frame.isNull()) {
        if (profileFrames && ++profileRenderCount % 25 == 0) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                                     std::chrono::steady_clock::now() - renderStart)
                                     .count();
            Logger::global().scoped("session.profile").info(
                "render asset=" + std::to_string(asset) + " tick=" + std::to_string(tick) +
                " elapsed=" + std::to_string(elapsed) + "us");
        }
        return frame;
    }
    QPainter painter(&frame);
    for (const auto &runtime : avm2Runtimes) {
        if (!runtime)
            continue;
        for (const auto &nested : runtime->nestedMovieFrames(tick, size)) {
            if (nested.image.isNull() || nested.alpha <= 0.)
                continue;
            painter.save();
            painter.setOpacity(nested.alpha);
            if (!nested.clip.isEmpty())
                painter.setClipRect(nested.clip, Qt::IntersectClip);
            const QRectF target(nested.x, nested.y, nested.image.width() * nested.scaleX,
                                nested.image.height() * nested.scaleY);
            painter.drawImage(target, nested.image);
            painter.restore();
        }
    }
    if (profileFrames && ++profileRenderCount % 25 == 0) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                                 std::chrono::steady_clock::now() - renderStart)
                                 .count();
        Logger::global().scoped("session.profile").info(
            "render asset=" + std::to_string(asset) + " tick=" + std::to_string(tick) +
            " elapsed=" + std::to_string(elapsed) + "us");
    }
    return frame;
}
void Session::clearTimelineCaches() {
    timelineParentCaches.clear();
}

void Session::close() {
    Logger::global().scoped("session").debug("closing session");
    compiler.reset();
    avm2Runtimes.clear();
    timers.clear();
    movie.reset();
    compilation = {};
    compilationPlanLoaded = false;
    tick = 0;
    simulationFrameSequence = 0;
    metrics.simulationTicks = 0;
    metrics.avm1ActionDispatches = 0;
    fractional = 0;
    profileFrameCount = 0;
    profileRenderCount = 0;
    paused = true;
    pauseReason = PauseReason::Startup;
    playable = false;
    pointerPressed = false;
    avm1DraggedObject.reset();
    pointerStagePosition = {};
    dragOffset = {};
    hasPointerStagePosition = false;
    dragConstrained = false;
    dragBounds = {};
    pointerButtonTarget = 0;
    pointerButtonParentPath.clear();
    pointerButtonInstanceKey.clear();
    pressedButtonTarget = 0;
    pressedButtonParentPath.clear();
    avm1Globals.clear();
    avm1RootVariableNames.clear();
    avm1Input.clear();
    avm1LocalScopes.clear();
    avm1WithScopes.clear();
    avm1FunctionReturns.clear();
    avm1FunctionCallSucceeded = true;
    avm1NavigationDepth = 0;
    avm1PendingLabelGotoFrames.clear();
    avm1KeyObject.reset();
    avm1MathObject.reset();
    timelineSoundEvents.clear();
    activeTimelineStreams.clear();
    avm1LoadedLevels.clear();
    avm1PendingXmlLoads.clear();
    nextAvm1TargetClipLoadId = -1;
    clearTimelineCaches();
    timelineFrameOverrides.clear();
}

bool Session::loadAvm1Level(int level, const QString &url) {
    if (!movie || level <= 0 || url.isEmpty())
        return false;

    const auto assetRoot = QFileInfo(movie->path).absolutePath();
    AssetResolveOptions options;
    options.enforceAssetRoot = true;
    const auto resolved = AssetResolver::resolve(url, assetRoot, options);
    if (!resolved.ok || resolved.source != QStringLiteral("local")) {
        Logger::global().scoped("avm1.level").debug(
            "could not load level " + std::to_string(level) + " URL=" +
            url.toStdString() + "; " + resolved.error.toStdString());
        return false;
    }
    const auto candidates = AssetResolver::plan(url, assetRoot);
    if (candidates.isEmpty() || candidates.front().remote)
        return false;
    const auto sourcePath = candidates.front().location;

    std::erase_if(avm1LevelLoadTasks, [](const auto &task) {
        return task.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
    });

    uint64_t carriedFrameEntries = 0;
    bool replacement = false;
    if (const auto existing = avm1LoadedLevels.constFind(level);
        existing != avm1LoadedLevels.cend()) {
        if (existing->pending && existing->pending->sourcePath == sourcePath)
            return true;
        replacement = true;
        if (existing->session) {
            const auto previous = existing->session;
            if (existing->lastHostSequence < simulationFrameSequence) {
                const auto entriesBeforePass = previous->avm1FrameEntries;
                const bool playingAtPass = previous->avm1ClipPlayingAtExecPass;
                previous->advanceFrames(1);
                previous->avm1FrameEntries = playingAtPass
                                                 ? entriesBeforePass + 1
                                                 : entriesBeforePass;
            }
            carriedFrameEntries = previous->avm1FrameEntries;
        } else if (existing->pending) {
            carriedFrameEntries = existing->pending->carriedFrameEntries;
        }
    }

    unloadAvm1Level(level);
    auto pending = std::make_shared<Avm1LoadedLevel::PendingLoad>();
    pending->sourcePath = sourcePath;
    pending->carriedFrameEntries = carriedFrameEntries;
    pending->replacement = replacement;
    pending->clockStart = avm1ClockStart;
    pending->elapsedBaseMs = avm1ElapsedBaseMs;
    pending->traceOpcodes = avm1TraceOpcodesRuntime;
    auto promise = std::make_shared<std::promise<std::unique_ptr<Movie>>>();
    pending->movie = promise->get_future();
    auto completed = std::make_shared<std::promise<void>>();
    avm1LevelLoadTasks.push_back(completed->get_future().share());

    auto levelObject = std::make_shared<AvmObject>();
    const auto levelName = QStringLiteral("_level%1").arg(level);
    levelObject->set("__timelineOwner", true);
    levelObject->set("__timelineTargetPath", levelName);
    // AVM1 level roots have an empty display-list name; keep the synthetic
    // level identifier in __timelineTargetPath for resolution and diagnostics.
    levelObject->set("name", QString());
    levelObject->set("_name", QString());
    levelObject->set("url", sourcePath);
    levelObject->set("_url", sourcePath);
    levelObject->set("currentFrame", 0.);
    levelObject->set("_currentframe", 0.);
    levelObject->set("totalFrames", 0.);
    levelObject->set("_totalframes", 0.);
    levelObject->set("framesLoaded", 0.);
    levelObject->set("_framesloaded", 0.);
    levelObject->set("bytesLoaded", double(resolved.data.size()));
    levelObject->set("bytesTotal", double(resolved.data.size()));
    levelObject->set("playing", false);
    const auto executionSequence = nextAvm1ClipExecutionSequence();
    levelObject->set("__avm1ClipExecutionSequence", double(executionSequence));

    Avm1LoadedLevel levelState;
    levelState.pending = pending;
    levelState.levelObject = levelObject;
    levelState.lastHostSequence = simulationFrameSequence;
    levelState.replacementFresh = replacement;
    levelState.executionSequence = executionSequence;
    avm1Globals.insert(levelName, levelObject);
    if (avm1Root)
        avm1Root->set(levelName, levelObject);
    avm1LoadedLevels.insert(level, std::move(levelState));

    const auto levelBytes = resolved.data;
    std::thread([promise, completed, sourcePath, levelBytes]() mutable {
        try {
            promise->set_value(Movie::loadBytes(levelBytes, sourcePath));
        } catch (...) {
            try {
                promise->set_exception(std::current_exception());
            } catch (...) {
            }
        }
        completed->set_value();
    }).detach();

    Logger::global().scoped("avm1.level").info(
        "started local level " + std::to_string(level) + " URL=" + url.toStdString() +
        " SWF=" + sourcePath.toStdString());
    return true;
}

bool Session::loadAvm1TargetClip(const QString &url, const AvmObjectPtr &target) {
    if (!movie || !target || target == avm1Root)
        return false;
    if (url.isEmpty()) {
        unloadAvm1TargetClip(target);
        return true;
    }
    const auto targetPathValue = target->get(QStringLiteral("__timelineTargetPath"));
    const auto targetPathString = std::get_if<QString>(&targetPathValue);
    if (!targetPathString || targetPathString->isEmpty())
        return false;

    const auto assetRoot = QFileInfo(movie->path).absolutePath();
    AssetResolveOptions options;
    options.enforceAssetRoot = true;
    const auto resolved = AssetResolver::resolve(url, assetRoot, options);
    if (!resolved.ok || resolved.source != QStringLiteral("local")) {
        Logger::global().scoped("avm1.loadmovie").debug(
            "could not load target clip URL=" + url.toStdString() + "; " +
            resolved.error.toStdString());
        return false;
    }
    const auto candidates = AssetResolver::plan(url, assetRoot);
    if (candidates.isEmpty() || candidates.front().remote)
        return false;
    const auto sourcePath = candidates.front().location;

    for (auto it = avm1LoadedLevels.begin(); it != avm1LoadedLevels.end(); ++it) {
        if (!it->targetClip || it->targetObject != target)
            continue;
        if (it->pending && it->pending->sourcePath == sourcePath)
            return true;
        const auto previousKey = it.key();
        unloadAvm1Level(previousKey);
        break;
    }

    if (nextAvm1TargetClipLoadId == std::numeric_limits<int>::min())
        return false;
    const auto loadId = nextAvm1TargetClipLoadId--;
    auto pending = std::make_shared<Avm1LoadedLevel::PendingLoad>();
    pending->sourcePath = sourcePath;
    pending->targetObject = target;
    pending->targetPath = *targetPathString;
    if (pending->targetPath == QStringLiteral("_root"))
        pending->targetPath = QStringLiteral("_level0");
    else if (pending->targetPath.startsWith(QStringLiteral("_root.")))
        pending->targetPath.replace(0, 5, QStringLiteral("_level0"));
    pending->clockStart = avm1ClockStart;
    pending->elapsedBaseMs = avm1ElapsedBaseMs;
    pending->traceOpcodes = avm1TraceOpcodesRuntime;
    auto promise = std::make_shared<std::promise<std::unique_ptr<Movie>>>();
    pending->movie = promise->get_future();
    auto completed = std::make_shared<std::promise<void>>();
    avm1LevelLoadTasks.push_back(completed->get_future().share());

    Avm1LoadedLevel clipState;
    clipState.pending = pending;
    clipState.levelObject = target;
    clipState.targetObject = target;
    clipState.targetPath = pending->targetPath;
    clipState.targetClip = true;
    clipState.lastHostSequence = simulationFrameSequence;
    clipState.executionSequence = nextAvm1ClipExecutionSequence();
    avm1LoadedLevels.insert(loadId, std::move(clipState));

    const auto movieBytes = resolved.data;
    std::thread([promise, completed, sourcePath, movieBytes]() mutable {
        try {
            promise->set_value(Movie::loadBytes(movieBytes, sourcePath));
        } catch (...) {
            try {
                promise->set_exception(std::current_exception());
            } catch (...) {
            }
        }
        completed->set_value();
    }).detach();
    Logger::global().scoped("avm1.loadmovie").info(
        "started local target-clip load URL=" + url.toStdString() +
        " SWF=" + sourcePath.toStdString());
    return true;
}

void Session::unloadAvm1TargetClip(const AvmObjectPtr &target) {
    if (!target)
        return;
    QList<int> loadedIds;
    for (auto it = avm1LoadedLevels.cbegin(); it != avm1LoadedLevels.cend(); ++it)
        if (it->targetClip && it->targetObject == target)
            loadedIds.push_back(it.key());
    for (const auto loadedId : loadedIds)
        unloadAvm1Level(loadedId);
}

bool Session::loadAvm1Xml(const AvmObjectPtr &document, const QString &url) {
    if (!movie || !document || url.isEmpty())
        return false;
    document->set(QStringLiteral("loaded"), false);
    document->set(QStringLiteral("_bytesLoaded"), 0.);
    document->set(QStringLiteral("_bytesTotal"), std::monostate{});

    AssetResolveOptions options;
    options.enforceAssetRoot = true;
    const auto assetRoot = QFileInfo(movie->path).absolutePath();
    const auto resolved = AssetResolver::resolve(url, assetRoot, options);
    const bool success = resolved.ok &&
                         resolved.source == QStringLiteral("local");
    avm1PendingXmlLoads.push_back(Avm1PendingXmlLoad{
        document, success, success ? resolved.data.size() : 0,
        simulationFrameSequence});
    if (!success)
        Logger::global().scoped("avm1.xml").debug(
            "local XML.load failed URL=" + url.toStdString() + "; " +
            resolved.error.toStdString());
    return true;
}

void Session::waitForAvm1LevelLoadTasks() {
    for (const auto &task : avm1LevelLoadTasks)
        task.wait();
    avm1LevelLoadTasks.clear();
}

void Session::pollAvm1LevelLoads() {
    for (const auto &task : avm1LevelLoadTasks)
        task.wait();
    completeAvm1LevelLoads();
}

void Session::completeAvm1LevelLoads() {
    // QHash<int> iteration order is process-random; loaded-level completion
    // order feeds the shared deferred-order counter and first-open binding,
    // so entry counts drifted between runs (Wanze recurring pins flapped 10/11).
    // Walk level ids ascending like the reference's loader registration order.
    auto keys = avm1LoadedLevels.keys().toList();
    std::sort(keys.begin(), keys.end());
    for (const auto levelKey : keys) {
        auto it = avm1LoadedLevels.find(levelKey);
        if (it == avm1LoadedLevels.end())
            continue;
        if (!it->pending ||
            it->pending->movie.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
            continue;

        const auto levelId = it.key();
        const auto pending = it->pending;
        const bool targetClip = it->targetClip && pending->targetObject;
        std::unique_ptr<Movie> preparedMovie;
        try {
            preparedMovie = pending->movie.get();
        } catch (const std::exception &error) {
            Logger::global().scoped("avm1.level").debug(
                "level " + std::to_string(levelId) + " load failed: " + error.what());
            continue;
        }
        if (!preparedMovie) {
            Logger::global().scoped("avm1.level").debug(
                "level " + std::to_string(levelId) + " load produced no movie");
            continue;
        }

        auto loaded = std::make_shared<Session>();
        loaded->levelSession = true;
        loaded->avm1ParentSession = this;
        loaded->avm1TargetPath = targetClip
                                     ? pending->targetPath
                                     : QStringLiteral("_level%1").arg(levelId);
        loaded->avm1FirstLevelFramePending = true;
        loaded->avm1ClockStart = pending->clockStart;
        loaded->avm1ElapsedBaseMs = pending->elapsedBaseMs;
        loaded->avm1TraceOpcodesRuntime = pending->traceOpcodes;
        loaded->avm1PendingLevelExecutionSequence = it->executionSequence;
        loaded->openPreparedMovie(pending->sourcePath, false,
                                  std::move(preparedMovie));
        if (targetClip) {
            const auto loadedRoot = loaded->avm1Root;
            const auto target = pending->targetObject;
            QVector<AvmObjectPtr> loadedChildren;
            if (loadedRoot) {
                for (size_t index = 0; index < loadedRoot->childCount(); ++index)
                    if (auto child = loadedRoot->childAt(index))
                        loadedChildren.push_back(std::move(child));
                loadedRoot->removeChildren();
            }
            target->removeChildren();
            for (const auto &child : loadedChildren)
                target->addChild(child);
            loaded->avm1Root = target;
            loaded->avm1TargetClipSession = true;
            loaded->avm1Globals.insert(QStringLiteral("_root"), avm1Root);
            loaded->avm1Globals.insert(QStringLiteral("_level0"), avm1Root);
            target->set(QStringLiteral("currentFrame"), 1.);
            target->set(QStringLiteral("totalFrames"),
                        double(loaded->movie->timeline.frames.size()));
            target->set(QStringLiteral("framesLoaded"),
                        double(loaded->avm1RootFramesLoaded()));
            target->set(QStringLiteral("playing"), true);
            target->set(QStringLiteral("url"), pending->sourcePath);
            target->set(QStringLiteral("_url"), pending->sourcePath);
            if (!target->contains(QStringLiteral("getDepth")))
                target->set(QStringLiteral("getDepth"), std::make_shared<AvmCallable>(
                    [](const std::vector<AvmValue> &) -> AvmValue {
                        return std::monostate{};
                    }, AvmCallable::ConstructorCallback{}, [](const std::vector<AvmValue> &,
                              const AvmObjectPtr &receiver) -> AvmValue {
                        return receiver && receiver->contains(QStringLiteral("__timelineDepth"))
                                   ? receiver->get(QStringLiteral("__timelineDepth"))
                                   : AvmValue(std::monostate{});
                    }));
        }
        loaded->speed = speed;
        loaded->avm1FrameEntries = pending->carriedFrameEntries;
        loaded->levelSession = true;
        loaded->avm1LevelInstantiatedThisVisit = true;
        if (!appendLoadedMovieSounds(*movie, *loaded->movie, it->soundIds, it->streamIds)) {
            Logger::global().scoped("avm1.level").warn(
                "sound ID space exhausted while loading level " + std::to_string(levelId));
            continue;
        }
        it->session = std::move(loaded);
        it->levelObject = it->session->avm1Root;
        it->pending.reset();
        it->lastHostSequence = simulationFrameSequence;
        it->replacementFresh = pending->replacement;
        it->targetClipLoadEventPending = targetClip;

        const auto frames = double(it->session->movie->timeline.frames.size());
        const auto loadedFrames = double(it->session->avm1RootFramesLoaded());
        const auto levelBytes = double(QFileInfo(pending->sourcePath).size());
        if (targetClip) {
            it->levelObject->set("totalFrames", frames);
            it->levelObject->set("framesLoaded", loadedFrames);
            it->levelObject->set("bytesLoaded", levelBytes);
            it->levelObject->set("bytesTotal", levelBytes);
        } else {
            const auto levelName = QStringLiteral("_level%1").arg(levelId);
            it->levelObject->set("__timelineOwner", true);
            it->session->avm1TargetPath = levelName;
            it->levelObject->set("__timelineTargetPath", levelName);
            it->levelObject->set("name", QString());
            it->levelObject->set("_name", QString());
            it->levelObject->set("url", pending->sourcePath);
            it->levelObject->set("_url", pending->sourcePath);
            it->levelObject->set("currentFrame", 0.);
            it->levelObject->set("_currentframe", 0.);
            it->levelObject->set("totalFrames", frames);
            it->levelObject->set("_totalframes", frames);
            it->levelObject->set("framesLoaded", loadedFrames);
            it->levelObject->set("_framesloaded", loadedFrames);
            it->levelObject->set("playing", true);
            it->levelObject->set("bytesLoaded", levelBytes);
            it->levelObject->set("bytesTotal", levelBytes);
            avm1Globals.insert(levelName, it->levelObject);
            if (avm1Root)
                avm1Root->set(levelName, it->levelObject);
        }

        Logger::global().scoped(targetClip ? "avm1.loadmovie" : "avm1.level").info(
            std::string("loaded local ") + (targetClip ? "target clip" : "level") +
            " " + std::to_string(levelId) + " URL=" +
            pending->sourcePath.toStdString() + " sounds=" +
            std::to_string(it->soundIds.size()) + " streams=" +
            std::to_string(it->streamIds.size()) + " playable=" +
            std::to_string(it->session->playable ? 1 : 0));
    }
}

bool Session::loadAvm1Variables(const QString &url, const AvmValue &target) {
    if (!movie || url.isEmpty())
        return false;
    auto targetObject = std::holds_alternative<std::monostate>(target)
                            ? (avm1ExecutionTarget ? avm1ExecutionTarget : avm1Root)
                            : resolveAvm1TargetObject(target, avm1ExecutionTarget);
    if (!targetObject)
        return false;
    AssetResolveOptions options;
    options.enforceAssetRoot = true;
    options.maxBytes = 1024 * 1024;
    const auto loaded = AssetResolver::resolve(
        url, QFileInfo(movie->path).absolutePath(), options);
    if (!loaded.ok || loaded.source != QStringLiteral("local"))
        return false;

    const auto decodeComponent = [](const QByteArray &component) {
        QByteArray decoded;
        decoded.reserve(component.size());
        for (qsizetype index = 0; index < component.size(); ++index) {
            const auto value = uint8_t(component[index]);
            if (value == '+') {
                decoded.push_back(' ');
            } else if (value == '%' && index + 2 < component.size()) {
                bool valid = false;
                const auto byte = component.mid(index + 1, 2).toUShort(&valid, 16);
                if (valid) {
                    decoded.push_back(char(byte));
                    index += 2;
                } else {
                    decoded.push_back(component[index]);
                }
            } else {
                decoded.push_back(component[index]);
            }
        }
        return decoded;
    };
    const auto fields = loaded.data.split('&');
    const auto count = std::min<qsizetype>(fields.size(), 4096);
    for (qsizetype index = 0; index < count; ++index) {
        const auto equals = fields[index].indexOf('=');
        if (equals <= 0)
            continue;
        const auto name = decodeSwfText(decodeComponent(fields[index].left(equals)),
                                        movie->swf.version);
        const auto value = decodeSwfText(decodeComponent(fields[index].mid(equals + 1)),
                                         movie->swf.version);
        auto key = name;
        if (movie->swf.version < 7)
            for (const auto &existing : targetObject->propertyNames())
                if (existing.compare(name, Qt::CaseInsensitive) == 0) {
                    key = existing;
                    break;
                }
        targetObject->setAvm1Property(key, value);
        if (targetObject == avm1Root)
            avm1RootVariableNames.insert(key);
    }
    return true;
}

void Session::unloadAvm1Level(int level) {
    const auto it = avm1LoadedLevels.find(level);
    if (it == avm1LoadedLevels.end())
        return;
    for (const auto mappedId : it->soundIds) {
        SoundEvent event;
        event.action = QStringLiteral("stop");
        event.assetId = uint16_t(mappedId);
        timelineSoundEvents.push_back(std::move(event));
    }
    for (const auto mappedId : it->streamIds) {
        SoundEvent event;
        event.action = QStringLiteral("stop");
        event.assetId = uint16_t(mappedId);
        event.stream = true;
        timelineSoundEvents.push_back(std::move(event));
    }
    Logger::global().scoped("avm1.level").debug(
        "unloaded local level " + std::to_string(level));
    const auto levelName = QStringLiteral("_level%1").arg(level);
    avm1Globals.remove(levelName);
    if (avm1Root)
        avm1Root->remove(levelName);
    avm1LoadedLevels.erase(it);
}
AvmValue Session::avm2GlobalProperty(size_t runtime, const QString &name) const {
    if (runtime >= avm2Runtimes.size() || !avm2Runtimes[runtime])
        return std::monostate{};
    return avm2Runtimes[runtime]->globalProperty(name);
}
AvmValue Session::avm1GlobalProperty(const QString &name) const {
    const auto global = avm1Globals.constFind(name);
    if (global != avm1Globals.cend())
        return global.value();
    if (!avm1Root)
        return std::monostate{};
    const auto key = avm1VariableKey(avm1Root, name, !movie || movie->swf.version >= 7);
    return avm1Root->get(avm1Root->contains(key) ? key : name);
}

// A placement's instance name is an alias for the placed child inside its parent
// clip's scope, sharing the map that holds that clip's script variables. The
// reference keeps the two apart: script variables live in the clip's own scope,
// so a name a script assigned wins over the display list's binding. Rebinding an
// earlier alias is still required, since the display list is rebuilt every frame.
void Session::bindAvm1InstanceName(const AvmObjectPtr &parent,
                                   const QString &name,
                                   const AvmObjectPtr &child) {
    if (!parent || name.isEmpty() || !child ||
        avmString(child->get("name")) != name)
        return;
    const auto isInstanceAlias = [this](const AvmObjectPtr &object) {
        return bool(object) &&
               (object == avm1Root || object->contains("__timelineOwner") ||
                avmTruthy(object->get("__timelineDynamicClone")));
    };
    const auto existing = parent->get(name);
    if (const auto alias = std::get_if<AvmObjectPtr>(&existing); alias && *alias) {
        if (!isInstanceAlias(*alias))
            return;
    } else if (!std::holds_alternative<std::monostate>(existing)) {
        return;
    }
    parent->set(name, child);
    child->set("__timelineBoundName", name);
}

void Session::bindAvm1TimelineSubtree(const AvmObjectPtr &parentRoot,
                                     uint16_t characterId) {
    if (!parentRoot || !movie)
        return;
    size_t bound = 0;
    std::function<void(const AvmObjectPtr &, uint16_t, const QString &, unsigned)> bind;
    bind = [&](const AvmObjectPtr &parent, uint16_t ownerId,
               const QString &parentKey, unsigned depth) {
        if (!parent || depth > 8 || bound >= kMaxAvm1TimelineBindings)
            return;
        const auto timelineIt = movie->sprites.constFind(ownerId);
        if (timelineIt == movie->sprites.cend())
            return;
        QSet<QString> seen;
        for (const auto &frame : timelineIt->frames) {
            for (auto placementIt = frame.cbegin(); placementIt != frame.cend();
                 ++placementIt) {
                const auto &placement = placementIt.value();
                if (!placement.id)
                    continue;
                const auto key = timelineInstanceKey(parentKey, placementIt.key(), placement);
                if (seen.contains(key))
                    continue;
                seen.insert(key);
                auto child = avm1TimelineInstances.value(key);
                if (child) {
                    const auto childParentValue = child->get("parent");
                    const auto childParent = std::get_if<AvmObjectPtr>(&childParentValue);
                    if (childParent && *childParent && *childParent != parent)
                        child.reset();
                }
                if (!child) {
                    child = std::make_shared<AvmObject>();
                    child->set("characterId", double(placement.id));
                    child->set("__timelineOwner", double(ownerId));
                    child->set("__timelinePlaced", false);
                    child->set("__timelineInstanceName", placement.instanceName);
                    child->set("__timelineInstanceHandle", placement.instanceName);
                    child->set("__timelineInstanceKey", key);
                    child->set("__timelineParentInstanceKey", parentKey);
                    const auto parentTarget = avmString(parent->get("__timelineTargetPath"));
                    child->set("__timelineTargetPath",
                               placement.instanceName.isEmpty()
                                   ? parentTarget
                                   : parentTarget + QLatin1Char('.') + placement.instanceName);
                    const auto parentUnique = avmString(parent->get("__timelineUniquePath"));
                    child->set("__timelineUniquePath",
                               (parentUnique.isEmpty() ? parentTarget : parentUnique) +
                               QLatin1Char('.') +
                               (placement.instanceName.isEmpty()
                                    ? QStringLiteral("@%1").arg(placementIt.key())
                                    : placement.instanceName + QLatin1Char('#') +
                                          QString::number(placementIt.key())));
                    initializeTimelineProperties(child, placement.matrix,
                                                 placement.alpha, placement.visible);
                    setTimelinePlacementColor(child, placement.colorMul,
                                              placement.colorAdd, placement.alphaAdd);
                    child->set("name", placement.instanceName);
                    child->set("currentFrame", 1.);
                    child->set("playing", true);
                    if (const auto nested = movie->sprites.constFind(placement.id);
                        nested != movie->sprites.cend() && !nested->frames.empty())
                        child->set("totalFrames", double(nested->frames.size()));
                    if (const auto bounds = movie->characterBounds(placement.id, 0);
                        !bounds.isEmpty()) {
                        child->set("width", std::max(1., std::abs(bounds.width())));
                        child->set("height", std::max(1., std::abs(bounds.height())));
                    }
                    avm1TimelineInstances.insert(key, child);
                    parent->addChild(child);
                    if (!placement.instanceName.isEmpty())
                        bindAvm1InstanceName(parent, placement.instanceName, child);
                    ++bound;
                }
                bind(child, placement.id, key, depth + 1);
            }
        }
    };
    const auto parentKey = avmString(parentRoot->get("__timelineInstanceKey"));
    bind(parentRoot, characterId, parentKey, 0);
}

void Session::instantiateAvm1DynamicCloneSubtree(const AvmObjectPtr &clone,
                                                  uint16_t characterId) {
    if (!clone || !movie)
        return;
    const auto parentKey = avmString(clone->get("__timelineInstanceKey"));
    bindAvm1TimelineSubtree(clone, characterId);
    // Ruffle's CloneSprite post-instantiation runs frame 1 immediately, and an
    // AVM1 child placed by that frame is itself entered before CloneSprite
    // returns (movie_clip.rs:1033, 1640-1648). Bind only this fresh clone's
    // current display list now so its frame-1 children are live in the same
    // player pass; their actions remain on the existing child-first queue.
    refreshBoundTimeline(0, false, clone, false, false,
                         UINT64_MAX, false, true, true);
    std::function<void(const AvmObjectPtr &, uint16_t, const QString &, unsigned)> queueEntries;
    queueEntries = [&](const AvmObjectPtr &parent, uint16_t ownerId,
                       const QString &parentInstanceKey, unsigned depth) {
        if (!parent || depth > 8)
            return;
        const auto timelineIt = movie->sprites.constFind(ownerId);
        if (timelineIt == movie->sprites.cend() || timelineIt->frames.empty())
            return;
        const auto &firstFrame = timelineIt->frames.front();
        QVector<QPair<uint16_t, Placement>> placements;
        placements.reserve(qsizetype(firstFrame.size()));
        for (auto placementIt = firstFrame.cbegin(); placementIt != firstFrame.cend();
             ++placementIt)
            if (placementIt.value().id)
                placements.push_back({placementIt.key(), placementIt.value()});
        std::stable_sort(placements.begin(), placements.end(),
                         [](const auto &left, const auto &right) {
                             return left.second.authoredOrder < right.second.authoredOrder;
                         });
        for (const auto &[placementDepth, placement] : placements) {
            const auto key = timelineInstanceKey(parentInstanceKey, placementDepth, placement);
            const auto child = avm1TimelineInstances.value(key);
            if (!child)
                continue;
            queueEntries(child, placement.id, key, depth + 1);
            queueAvm1DynamicCloneInitialFrameScript(child, placement.id);
        }
    };
    queueEntries(clone, characterId, parentKey, 0);
}

AvmObjectPtr Session::resolveAvm1TargetObject(const AvmValue &target,
                                              const AvmObjectPtr &contextTarget) {
    if (const auto object = std::get_if<AvmObjectPtr>(&target); object && *object)
        return *object == avm1Root || (*object)->contains("__timelineOwner") ||
                       avmTruthy((*object)->get("__timelineDynamicClone"))
                   ? *object
                   : AvmObjectPtr{};
    auto path = avmString(target).trimmed();
    if (path.isEmpty())
        return contextTarget;
    const bool swf5PathSyntax = movie && movie->swf.version >= 5;
    const bool slashPath = path.contains(QLatin1Char('/'));
    const bool absolute = path.startsWith(QLatin1Char('/'));
    // A single leading slash selects the movie root. Further slashes
    // delimit real names, so an empty intermediate name fails resolution.
    if (path.contains(QStringLiteral("//")))
        return {};
    QStringList pathParts;
    if (slashPath)
        pathParts = path.split(QLatin1Char('/'), Qt::KeepEmptyParts);
    else if (swf5PathSyntax)
        pathParts = path.split(QLatin1Char('.'), Qt::KeepEmptyParts);
    else
        pathParts = {path};

    auto current = absolute ? avm1Root : contextTarget ? contextTarget : avm1Root;
    const auto parentTarget = [this](const AvmObjectPtr &object) {
        if (!object || object == avm1Root)
            return AvmObjectPtr{};
        const auto parentValue = object->get(QStringLiteral("parent"));
        if (const auto parent = std::get_if<AvmObjectPtr>(&parentValue);
            parent && *parent)
            return *parent;
        const auto parentKey = avmString(object->get("__timelineParentInstanceKey"));
        if (parentKey.isEmpty() || parentKey == QStringLiteral("root"))
            return avm1Root;
        return avm1TimelineInstances.value(parentKey);
    };
    const bool legacyCaseInsensitiveTargets = movie && movie->swf.version <= 6;
    const auto descend = [&current, legacyCaseInsensitiveTargets](const QString &name) {
        if (!current)
            return false;
        // A timeline instance can be active in the display list while its
        // named property alias is temporarily absent during frame rebinding.
        // AVM1 target paths resolve through the live display-list name first.
        // MovieClip._name may change that name without changing the authored
        // placement handle, so the handle is only a fallback for unnamed clips.
        AvmObjectPtr matchingChild;
        auto matchingDepth = std::numeric_limits<double>::infinity();
        for (size_t i = 0; i < current->childCount(); ++i) {
            const auto child = current->childAt(i);
            if (!child)
                continue;
            const auto liveName = avmString(child->get("name"));
            const auto handleName = avmString(child->get("__timelineInstanceHandle"));
            const bool nameMatches = liveName == name ||
                (liveName.isEmpty() && handleName == name);
            const bool legacyNameMatches = legacyCaseInsensitiveTargets &&
                (liveName.compare(name, Qt::CaseInsensitive) == 0 ||
                 (liveName.isEmpty() &&
                  handleName.compare(name, Qt::CaseInsensitive) == 0));
            if (avmTruthy(child->get("__timelinePlaced")) &&
                (nameMatches || legacyNameMatches)) {
                const auto depthValue = avmNumber(child->get("depth"));
                const auto depth = std::isfinite(depthValue)
                                       ? depthValue
                                       : double(i);
                // AVM1 resolves duplicate names to the first child in render
                // order, which is the lowest-depth matching placement. The
                // object vector is not guaranteed to be depth ordered.
                if (!matchingChild || depth < matchingDepth) {
                    matchingChild = child;
                    matchingDepth = depth;
                }
            }
        }
        if (matchingChild) {
            current = matchingChild;
            return true;
        }
        const auto value = current->get(name);
        const auto object = std::get_if<AvmObjectPtr>(&value);
        if (object && *object) {
            current = *object;
            return true;
        }
        return false;
    };
    bool firstComponent = true;
    // A first-element `_levelN` token names a loaded level ROOT (the reference's
    // `parse_level`, `../RuffleTrace core/src/avm1/activation.rs:2755-2760`). That root
    // is neither this session's `avm1Root` nor a placed clip, so the owner guard
    // below must not reject a path that resolves to it.
    bool resolvedLevelRoot = false;
    qsizetype firstPathPart = 0;
    while (firstPathPart < pathParts.size() && pathParts[firstPathPart].isEmpty())
        ++firstPathPart;
    // The original _flash prefix is an alias of _level. Flash consumes
    // just the initial signed decimal part of the suffix, including the
    // SWF 4 case where '.' and ':' are ordinary target-name characters.
    static const QRegularExpression globalLevel(QStringLiteral("^_(?:level|flash)(-?[0-9]*)"));
    if ((!absolute || swf5PathSyntax) && firstPathPart < pathParts.size()) {
        const auto &part = pathParts[firstPathPart];
        const auto match = globalLevel.match(legacyCaseInsensitiveTargets ? part.toLower() : part);
        bool levelOk = false;
        const auto digits = match.captured(1);
        const auto levelId = digits.toInt(&levelOk);
        if (match.hasMatch() && (digits.isEmpty() || digits == "-"))
            levelOk = true;
        if (levelOk) {
            Session *host = this;
            while (host->avm1ParentSession)
                host = host->avm1ParentSession;
            if (levelId == 0) {
                current = host->avm1Root;
                resolvedLevelRoot = current != nullptr;
            } else {
                const auto level = host->avm1LoadedLevels.constFind(levelId);
                if (level == host->avm1LoadedLevels.cend() || !level->session) {
                    current = {};
                    return {};
                }
                current = level->session->avm1Root;
                resolvedLevelRoot = current != nullptr;
            }
            pathParts.removeAt(firstPathPart);
            firstComponent = false;
        }
    }
    for (const auto &part : pathParts) {
        if (part.isEmpty() || part == QStringLiteral("."))
            continue;
        if (part == QStringLiteral("..")) {
            current = parentTarget(current);
            if (!current)
                return AvmObjectPtr{};
            firstComponent = false;
            continue;
        }
        if (swf5PathSyntax && firstComponent &&
            (part == QStringLiteral("_root") ||
             part == QStringLiteral("_level0"))) {
            current = avm1Root;
            firstComponent = false;
            continue;
        }
        firstComponent = false;
        auto dottedPath = part;
        QStringList dottedNames{dottedPath};
        if (swf5PathSyntax && slashPath) {
            dottedNames = dottedPath.split(QLatin1Char(':'), Qt::SkipEmptyParts);
        } else if (swf5PathSyntax) {
            dottedPath.replace(QLatin1Char(':'), QLatin1Char('.'));
            dottedNames = dottedPath.split(QLatin1Char('.'), Qt::SkipEmptyParts);
        }
        for (const auto &name : dottedNames) {
            if (swf5PathSyntax &&
                (name == QStringLiteral("_root") ||
                 name == QStringLiteral("_level0"))) {
                current = avm1Root;
                continue;
            }
            if (!descend(name))
                return AvmObjectPtr{};
        }
    }
    return current == avm1Root || resolvedLevelRoot ||
                   (current && (current->contains("__timelineOwner") ||
                                avmTruthy(current->get("__timelineDynamicClone"))))
               ? current
               : AvmObjectPtr{};
}

uint64_t Session::nextAvm1ClipExecutionSequence() {
    auto *player = this;
    while (player->avm1ParentSession)
        player = player->avm1ParentSession;
    return ++player->avm1ClipExecutionSequence;
}

QPair<AvmObjectPtr, QString> Session::resolveAvm1TextFieldBinding(
    const AvmObjectPtr &scope, const QString &variableName) {
    if (!scope || variableName.isEmpty())
        return {};
    // The reference's AVM1 variable-path binding splits at the right-most
    // ':' or '.', resolving the left side as a MovieClip target path. A bare
    // name binds to the display object that owns the text field.
    const auto separator = std::max(variableName.lastIndexOf(QLatin1Char(':')),
                                    variableName.lastIndexOf(QLatin1Char('.')));
    if (separator < 0)
        return {scope, variableName};
    if (separator == 0)
        return {};
    const auto property = variableName.mid(separator + 1);
    if (property.isEmpty())
        return {};
    const auto target = resolveAvm1TargetObject(variableName.left(separator), scope);
    if (!target)
        return {};
    return {target, property};
}

void Session::initializeAvm1EditTextVariable(const AvmObjectPtr &scope,
                                             uint16_t characterId) {
    if (!movie || !scope)
        return;
    const auto variable = movie->editableTextVariables.constFind(characterId);
    const auto initial = movie->editableTextInitialValues.constFind(characterId);
    if (variable == movie->editableTextVariables.cend() ||
        initial == movie->editableTextInitialValues.cend() || initial->isEmpty())
        return;
    const auto binding = resolveAvm1TextFieldBinding(scope, *variable);
    if (!binding.first || binding.second.isEmpty())
        return;
    const bool rootBinding = binding.first == avm1Root;
    // A value already set by a script (or a previous instance) wins. The
    // reference overwrites the field's text from that value instead of
    // re-seeding the authored InitialText.
    if (binding.first->hasAvm1Property(binding.second))
        return;
    binding.first->setAvm1Property(binding.second, *initial);
    if (rootBinding)
        avm1RootVariableNames.insert(binding.second);
    if (NSR_TRACE_ENABLED("NSR_TRACE_TEXT"))
        Logger::global().scoped("avm1.editText").debug(
            "initialized variable=" + variable->toStdString() + " initial=" +
            initial->toStdString());
}

void Session::syncFocusedEditableTextVariable() {
    if (!movie || !avm1Root)
        return;
    const auto characterId = movie->editableTextTargetId();
    const auto variable = movie->editableTextVariables.constFind(characterId);
    if (!characterId || variable == movie->editableTextVariables.cend())
        return;
    AvmObjectPtr scope;
    if (focusedEditableTextParentKey.isEmpty() ||
        focusedEditableTextParentKey == QStringLiteral("root"))
        scope = avm1Root;
    else
        scope = avm1TimelineInstances.value(focusedEditableTextParentKey);
    if (!scope)
        return;
    const auto binding = resolveAvm1TextFieldBinding(scope, *variable);
    if (!binding.first || binding.second.isEmpty())
        return;
    const auto value = movie->textContent.value(characterId);
    binding.first->setAvm1Property(binding.second, value);
    if (binding.first == avm1Root)
        avm1RootVariableNames.insert(binding.second);
    if (NSR_TRACE_ENABLED("NSR_TRACE_TEXT"))
        Logger::global().scoped("avm1.editText").debug(
            "updated variable=" + variable->toStdString() + " value=" +
            value.toStdString());
}

std::vector<SoundEvent> Session::takeSoundEvents() {
    std::vector<SoundEvent> events = std::move(timelineSoundEvents);
    timelineSoundEvents.clear();
    if (std::any_of(events.cbegin(), events.cend(), [](const SoundEvent &event) {
            return event.action == QStringLiteral("stopAll");
        }))
        activeTimelineStreams.clear();
    for (const auto &runtime : avm2Runtimes) {
        auto runtimeEvents = runtime->takeSoundEvents();
        events.insert(events.end(), std::make_move_iterator(runtimeEvents.begin()),
                      std::make_move_iterator(runtimeEvents.end()));
    }
    for (auto it = avm1LoadedLevels.begin(); it != avm1LoadedLevels.end(); ++it) {
        if (!it->session || !it->session->movie || !movie)
            continue;
        if (!appendLoadedMovieSounds(*movie, *it->session->movie,
                                     it->soundIds, it->streamIds)) {
            Logger::global().scoped("avm1.level").warn(
                "sound ID space exhausted while synchronizing level " +
                std::to_string(it.key()));
        }
        auto levelEvents = it->session->takeSoundEvents();
        for (auto &event : levelEvents) {
            if (event.action == QStringLiteral("stopAll")) {
                for (const auto mappedId : it->soundIds) {
                    SoundEvent stop;
                    stop.action = QStringLiteral("stop");
                    stop.assetId = uint16_t(mappedId);
                    events.push_back(std::move(stop));
                }
                for (const auto mappedId : it->streamIds) {
                    SoundEvent stop;
                    stop.action = QStringLiteral("stop");
                    stop.assetId = uint16_t(mappedId);
                    stop.stream = true;
                    events.push_back(std::move(stop));
                }
                continue;
            }
            const auto &ids = event.stream ? it->streamIds : it->soundIds;
            const auto mappedId = ids.constFind(int(event.assetId));
            if (mappedId == ids.cend()) {
                Logger::global().scoped("avm1.level").debug(
                    "discarded level " + std::to_string(it.key()) +
                    " sound event with unmapped asset " +
                    std::to_string(event.assetId));
                continue;
            }
            event.assetId = uint16_t(*mappedId);
            events.push_back(std::move(event));
        }
    }
    return events;
}
QPointF Session::avm1StagePointToLocal(const AvmObjectPtr &object,
                                       const QPointF &stagePoint) const {
    QVector<AvmObjectPtr> chain;
    auto current = object;
    while (current && current != avm1Root && chain.size() < 256) {
        chain.push_back(current);
        AvmObjectPtr parent;
        const auto parentValue = current->get(QStringLiteral("parent"));
        if (const auto parentObject = std::get_if<AvmObjectPtr>(&parentValue);
            parentObject && *parentObject && *parentObject != current) {
            parent = *parentObject;
        } else {
            const auto parentKey = avmString(
                current->get(QStringLiteral("__timelineParentInstanceKey")));
            parent = parentKey.isEmpty() || parentKey == QStringLiteral("root")
                         ? avm1Root
                         : avm1TimelineInstances.value(parentKey);
        }
        if (!parent || parent == current)
            break;
        current = parent;
    }

    QTransform objectToStage;
    for (auto it = chain.crbegin(); it != chain.crend(); ++it) {
        const auto &clip = *it;
        const auto local = cachedDisplayMatrix(clip).value_or(
            displayMatrixFromProperties(
                clip, avmNumber(clip->contains(QStringLiteral("x"))
                                    ? clip->get(QStringLiteral("x")) : AvmValue(0.)),
                avmNumber(clip->contains(QStringLiteral("y"))
                                    ? clip->get(QStringLiteral("y")) : AvmValue(0.))));
        objectToStage = local * objectToStage;
    }
    bool invertible = false;
    const auto stageToObject = objectToStage.inverted(&invertible);
    return invertible ? stageToObject.map(stagePoint) : QPointF{};
}

QPointF Session::avm1PointerInParentSpace(const AvmObjectPtr &object,
                                          const QPointF &stagePoint) const {
    if (!object)
        return stagePoint;
    AvmObjectPtr parent;
    const auto parentValue = object->get(QStringLiteral("parent"));
    if (const auto parentObject = std::get_if<AvmObjectPtr>(&parentValue);
        parentObject && *parentObject && *parentObject != object) {
        parent = *parentObject;
    } else {
        const auto parentKey = avmString(
            object->get(QStringLiteral("__timelineParentInstanceKey")));
        parent = parentKey.isEmpty() || parentKey == QStringLiteral("root")
                     ? avm1Root
                     : avm1TimelineInstances.value(parentKey);
    }
    return avm1StagePointToLocal(parent, stagePoint);
}

void Session::updateAvm1DraggedObject() {
    if (!avm1DraggedObject || !hasPointerStagePosition)
        return;
    const auto parentPointer =
        avm1PointerInParentSpace(avm1DraggedObject, pointerStagePosition);
    auto x = parentPointer.x() + dragOffset.x();
    auto y = parentPointer.y() + dragOffset.y();
    if (dragConstrained) {
        x = std::clamp(x, dragBounds.left(), dragBounds.right());
        y = std::clamp(y, dragBounds.top(), dragBounds.bottom());
    }
    // A drag update writes through the SWF's twip-based translation. Quantize the
    // destination here, matching the saved start offset, so live AVM1 and display state
    // agree instead of accumulating a sub-twip remainder across the drag delta.
    x = std::round(x * 20.) / 20.;
    y = std::round(y * 20.) / 20.;
    avm1DraggedObject->set(QStringLiteral("x"), x);
    avm1DraggedObject->set(QStringLiteral("y"), y);
    // A dragged instance follows the pointer the same way a script `sprite._x = …` does: the
    // reference's `update_drag` writes `matrix.tx`/`ty` (core/src/display_object.rs `set_x`), so
    // the placement cache has to see the new translation too. Setting only the script property
    // lets the next refresh re-bind the authored placement matrix and answers the instance's
    // original position on the debug surface and in the render chain.
    syncDisplayMatrixCache(avm1DraggedObject, QStringLiteral("x"));
    syncDisplayMatrixCache(avm1DraggedObject, QStringLiteral("y"));
    refreshBoundTimeline(avm1Clock);
    QString dropTargetKey;
    QString dropTargetPath;
    if (movie) {
        const auto ignoredInstanceKey =
            avmString(avm1DraggedObject->get("__timelineInstanceKey"));
        auto dropTargetTick = avm1Clock;
        if (avm1Root && !movie->timeline.frames.empty() &&
            avmTruthy(avm1Root->get("__timelineExplicitFrame")))
            dropTargetTick = uint64_t(std::clamp(
                avmNumber(avm1Root->get("currentFrame")), 1.,
                double(movie->timeline.frames.size())) - 1.);
        dropTargetKey = movie->displayTargetInstanceKeyAtStagePoint(
            dropTargetTick, pointerStagePosition, &timelineFrameOverrides,
            ignoredInstanceKey, runtimeRenderItems(avm1Root));
        AvmObjectPtr targetObject;
        if (dropTargetKey == QStringLiteral("root"))
            targetObject = avm1Root;
        else if (!dropTargetKey.isEmpty()) {
            targetObject = avm1TimelineInstances.value(dropTargetKey);
            if (!targetObject) {
                for (const auto &weak : avm1DynamicClones) {
                    const auto clone = weak.lock();
                    if (clone &&
                        avmString(clone->get("__timelineInstanceKey")) == dropTargetKey) {
                        targetObject = clone;
                        break;
                    }
                }
            }
        }
        if (targetObject) {
            const auto rootPath = avm1Root
                                      ? avmString(avm1Root->get("__timelineTargetPath"))
                                      : QString{};
            const auto targetPath =
                avmString(targetObject->get("__timelineTargetPath"));
            const bool namedLevelRoot = rootPath.startsWith(QStringLiteral("_level")) &&
                                        rootPath != QStringLiteral("_level0");
            if (targetPath == rootPath) {
                dropTargetPath = namedLevelRoot ? rootPath : QStringLiteral("/");
            } else if (targetPath.startsWith(rootPath + QLatin1Char('.'))) {
                const auto suffix = targetPath.mid(rootPath.size() + 1)
                                        .replace(QLatin1Char('.'), QLatin1Char('/'));
                dropTargetPath = (namedLevelRoot ? rootPath + QLatin1Char('/')
                                                 : QStringLiteral("/")) + suffix;
            }
        }
        avm1DraggedObject->set(
            QStringLiteral("__avm1DropTarget"),
            targetObject || movie->swf.version >= 6
                ? AvmValue(dropTargetPath)
                : AvmValue(std::monostate{}));
    }
    if (NSR_TRACE_ENABLED("NSR_TRACE_INPUT"))
        Logger::global().scoped("avm1.drag").debug(
            "moved target=" +
            avmString(avm1DraggedObject->get("__timelineTargetPath")).toStdString() +
            " pointer=" + std::to_string(pointerStagePosition.x()) + "," +
            std::to_string(pointerStagePosition.y()) + " position=" +
            std::to_string(x) + "," + std::to_string(y));
}

/**
 * @brief Consume the sound tags of a sprite frame once per entry.
 *
 * A seek can leave this frame before the next player pass. Record silent
 * destinations too, so returning to a cue frame plays it again. A clamped
 * seek parks the playhead without running the last frame's control tags.
 */
void Session::queueSpriteFrameSounds(const AvmObjectPtr &clip, const Timeline &sprite,
                                     uint64_t frame, bool clamped) {
    if (sprite.frameSounds.isEmpty() && sprite.streamSoundIndices.isEmpty())
        return;
    clip->set("__timelineLastSoundFrame", double(frame));
    if (clamped)
        return;
    const auto cues = sprite.frameSounds.constFind(frame);
    if (cues != sprite.frameSounds.cend()) {
        for (const auto &cue : *cues) {
            if (!movie->sounds.contains(cue.soundId))
                continue;
            timelineSoundEvents.push_back(timelineSoundEvent(cue));
            if (NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE_LEO"))
                Logger::global().scoped("session.timeline").debug(
                    "nested cue instance=" +
                    avmString(clip->get("__timelineInstanceKey")).toStdString() +
                    " sprite=" + avmString(clip->get("characterId")).toStdString() +
                    " frame=" + std::to_string(frame + 1) + " sound=" +
                    std::to_string(cue.soundId));
        }
    }
    for (const auto streamId : sprite.streamBlockSoundIndices.value(frame)) {
        if (streamId >= movie->streamSounds.size())
            continue;
        const auto &stream = movie->streamSounds[streamId];
        if (avmTruthy(clip->get("playing")) &&
            !activeTimelineStreams.contains(streamId) && isPlayableSoundFormat(stream.format)) {
            SoundEvent event;
            event.action = QStringLiteral("start");
            event.assetId = streamId;
            event.stream = true;
            event.streamStartFrame = frame;
            event.syncNoMultiple = true;
            activeTimelineStreams.insert(streamId);
            timelineSoundEvents.push_back(std::move(event));
            if (NSR_TRACE_ENABLED("NSR_TRACE_AUDIO_STREAM"))
                Logger::global().scoped("session.audio-stream").debug(
                    "nested start instance=" +
                    avmString(clip->get("__timelineInstanceKey")).toStdString() +
                    " sprite=" + avmString(clip->get("characterId")).toStdString() +
                    " frame=" + std::to_string(frame + 1) +
                    " stream=" + std::to_string(streamId));
        }
    }
}

/** @brief Collect root and placed sprite cues that ordinary playback entered. */
void Session::queueFrameSounds(uint64_t frame, bool includeRootTimeline) {
    if (!movie)
        return;
    if (includeRootTimeline) {
        const auto rootSounds = movie->timeline.frameSounds.value(frame);
        for (const auto &cue : rootSounds)
            if (movie->sounds.contains(cue.soundId))
                timelineSoundEvents.push_back(timelineSoundEvent(cue));
    }

    std::function<void(const AvmObjectPtr &, bool)> queueSpriteSounds;
    queueSpriteSounds = [&](const AvmObjectPtr &parent, bool parentActive) {
        if (!parent)
            return;
        for (size_t i = 0; i < parent->childCount(); ++i) {
            const auto child = parent->childAt(i);
            if (!child)
                continue;
            const bool timelineInstance = child->contains("__timelineOwner");
            const bool active = parentActive &&
                                (!timelineInstance ||
                                 avmTruthy(child->get("__timelinePlaced")));
            if (active && timelineInstance) {
                const auto id = uint16_t(std::clamp(
                    avmNumber(child->get("characterId")), 0., 65535.));
                const auto sprite = movie->sprites.constFind(id);
                if (sprite != movie->sprites.cend() && !sprite->frames.empty() &&
                    (!sprite->frameSounds.isEmpty() || !sprite->streamSoundIndices.isEmpty())) {
                    const auto total = sprite->frames.size();
                    const auto requested = int64_t(std::trunc(
                        avmNumber(child->get("currentFrame")) - 1.));
                    const auto localFrame = size_t(std::clamp<int64_t>(
                        requested, 0, int64_t(total - 1)));
                    if (!child->contains("__timelineLastSoundFrame") ||
                        avmNumber(child->get("__timelineLastSoundFrame")) != double(localFrame))
                        queueSpriteFrameSounds(child, *sprite, localFrame);
                }
            }
            queueSpriteSounds(child, active);
        }
    };
    queueSpriteSounds(avm1Root, true);

    if (includeRootTimeline) {
        for (const auto streamId : movie->timeline.streamBlockSoundIndices.value(frame)) {
            if (streamId >= movie->streamSounds.size())
                continue;
            const auto &stream = movie->streamSounds[streamId];
            if (avmTruthy(avm1Root->get("playing")) &&
                !activeTimelineStreams.contains(streamId) &&
                isPlayableSoundFormat(stream.format)) {
                SoundEvent event;
                event.action = QStringLiteral("start");
                event.assetId = streamId;
                event.stream = true;
                event.streamStartFrame = frame;
                event.syncNoMultiple = true;
                activeTimelineStreams.insert(streamId);
                timelineSoundEvents.push_back(std::move(event));
                if (NSR_TRACE_ENABLED("NSR_TRACE_AUDIO_STREAM"))
                    Logger::global().scoped("session.audio-stream").debug(
                        "root start frame=" + std::to_string(frame + 1) +
                        " stream=" + std::to_string(streamId));
            }
        }
    }
}
void Session::queueButtonSounds(uint16_t buttonId, int transition) {
    if (!movie || transition < 0)
        return;
    const auto sounds = movie->buttonSounds.value(buttonId);
    if (transition >= sounds.size())
        return;
    const auto &cue = sounds[transition];
    if (cue.soundId && movie->sounds.contains(cue.soundId))
        timelineSoundEvents.push_back(timelineSoundEvent(cue));
}
bool Session::runFrameScript(uint64_t frame, bool playerFrameEntry,
                             bool executeFrameActions) {
    if (!movie)
        return true;
    // The reference counts this inside `if self.playing()` in `run_frame_avm1` (`../RuffleTrace
    // core/src/display_object/movie_clip.rs:453-472`, the counter itself declared on the clip's o
    // wned data at `:207-212` and `:236-250`), so a clip that is NOT playing accrues no entry even whe
    // n the player still visits it and rebuilds its display list. That is what holds rabbitkiller's
    // `avm1.clip._level2.frameEntries` at 4 while its clock keeps being re-armed by the host's
    // `SetTarget _levelN` + `GotoFrame 0` + `Play`, where NSR drove the same counter to 88-90.
    if (NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE"))
        Logger::global().scoped("session.entry").debug(
            "entry guard: playerFrameEntry=" + std::to_string(int(playerFrameEntry)) +
            " forced=" + std::to_string(int(avm1ForcedFrameEntry)) +
            " paused=" + std::to_string(int(paused)) +
            " pauseReason=" + (paused
                ? (pauseReason == PauseReason::Game ? std::string("Game") : std::string("Other"))
                : std::string("none")) +
            " stamp=" + std::to_string(avm1ClipPlayingAtExecPass ? 1 : 0) +
            " level=" + std::to_string(avm1ParentSession ? 1 : 0) +
            " clock=" + std::to_string(avm1Clock) +
            " tick=" + std::to_string(tick) +
            " entries=" + std::to_string(avm1FrameEntries));
    // The reference worker primes one player frame before it prints READY (core/examples/avm1_debug_worker.rs:501-514
    // -> player.rs:559-579 tick -> :1999-2025 run_frame -> runtime.rs:501-527 clip list), and that pass
    // credits the stage's entry inside `if self.playing()` (movie_clip.rs:454-472) BEFORE its frame tags
    // run, so a stage that its own frame advance later stops still answers TWO entries over the priming
    // pass plus the first probe tick (`host-regeturl-level-demo.swf` answers `avm1.clip._root.frameEntries`
    // 2 with `_root.playing` 0 while NSR answered 0). This session's FIRST player-frame entry therefore
    // credits regardless of a stop the same visit's frame advance produced; later visits still honour the
    // flag. `GotoFrame`-driven visits keep using the existing forced/navigation rule.
    // One level entry per host player frame: the reference's clip execution list visits the loaded level
    // once per host frame (core/src/avm1/runtime.rs:501-527) and credits inside the playing guard
    // (movie_clip.rs:454-472, `:465-470` only when playing), so extra level-session credits in the SAME
    // host frame answer nothing - that is the difference between the pinned 8 on
    // `menu-loop-level-reload-demo.swf` (debug-tmp/sweep-restore-menu.txt, NSR 9) and the pinned 1 on
    // `host-regeturl-level-demo.swf` (NSR 4) and rabbitkiller's 4-8 against NSR's 91.
    const auto *levelHost = avm1ParentSession;
    const bool levelEntryAlreadyThisHost =
        levelHost && avm1LevelEntryCreditedThisHost && avm1LevelEntryHostSequence == levelHost->simulationFrameSequence;
    // No level-root entry credit on the host frame that requested the load:
    // the reference's exec-list snapshot (runtime.rs:510-512) had already
    // passed the newly added member, so the requesting frame answers no
    // entry even when the same action's GotoFrame destination runs its
    // frame-1 tags (host-level-goto-action-reentry-demo: x=77 lands while
    // frameEntries holds until the next player frame).
    if (!levelEntryAlreadyThisHost && (playerFrameEntry || avm1ForcedFrameEntry) && (avm1ForcedFrameEntry || !paused || pauseReason != PauseReason::Game) &&
        (avm1ForcedFrameEntry || !avm1Root || avmNumber(avm1Root->get("playing")) != 0. || avm1FrameEntries == 0ULL)) {
        ++avm1FrameEntries;
        if (levelHost) {
            avm1LevelEntryCreditedThisHost = true;
            avm1LevelEntryHostSequence = levelHost->simulationFrameSequence;
        }
    }
    const auto scripts = !executeFrameActions || movie->timeline.frames.empty()
                             ? QVector<QByteArray>{}
                             : movie->timeline.frameScripts.value(
                                   frame % movie->timeline.frames.size());
    // A loaded level's root frame action is part of the same player execution
    // pass as its placed clips. Hand it to the host's shared queue so existing
    // child entries can run first and newly placed children can be interleaved
    // by their root-frame tag order. Navigation entries retain their own phase.
    if (!scripts.isEmpty() && playerFrameEntry && avm1ParentSession &&
        avm1DeferLoadedLevelFrameScriptsToHostPass &&
        !avm1ExecutingDeferredLoadedLevelRootFrame) {
        for (auto level = avm1ParentSession->avm1LoadedLevels.begin();
             level != avm1ParentSession->avm1LoadedLevels.end(); ++level) {
            if (level->session.get() != this)
                continue;
            DeferredFrameScript deferred;
            deferred.kind = DeferredFrameScript::Kind::Level;
            deferred.order = ++avm1ParentSession->avm1DeferredFrameScriptOrder;
            deferred.executionSequence = uint64_t(std::max(
                0., avmNumber(avm1Root->get("__avm1ClipExecutionSequence"))));
            deferred.playerExecutionPass = true;
            const auto frameIndex = frame % movie->timeline.frames.size();
            deferred.rootFrame = frameIndex;
            deferred.levelId = level.key();
            deferred.afterPlayerPass = true;
            deferred.countPlayerFrameEntry = false;
            const auto scriptOrders = movie->timeline.frameScriptTagOrders.value(frameIndex);
            deferred.frameTagOrder = scriptOrders.isEmpty() ? 0 : scriptOrders.front();
            if (NSR_TRACE_ENABLED("NSR_TRACE_AVM1_ENTRY_QUEUE"))
                Logger::global().scoped("avm1.queue").debug(
                    "defer loaded root level=" + std::to_string(level.key()) +
                    " frame=" + std::to_string(frame + 1) +
                " execSequence=" + std::to_string(deferred.executionSequence) +
                    " tagOrder=" + std::to_string(deferred.frameTagOrder));
            avm1DeferredFrameScripts.push_back(deferred);
            return true;
        }
    }
    if (!scripts.isEmpty() && NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE"))
        Logger::global().scoped("session.timeline").debug(
            "executing " + std::to_string(scripts.size()) + " AVM1 frame scripts at frame " +
            std::to_string(frame + 1));
    // The root frame's DoAction tags are separate player actions on one queue: a
    // goto queued by tag 1 must not drain before tag 2 has queued its own goto.
    const bool previousDefer = avm1DeferFrameScriptDrain;
    avm1DeferFrameScriptDrain = true;
    bool complete = true;
    const auto scriptTagOrders = movie->timeline.frameScriptTagOrders.value(
        frame % std::max<size_t>(1, movie->timeline.frames.size()));
    for (qsizetype scriptIndex = 0; scriptIndex < scripts.size(); ++scriptIndex) {
        const auto &bytes = scripts[scriptIndex];
        if (scriptIndex < scriptTagOrders.size())
            drainDeferredFrameScripts(true, false, scriptTagOrders[scriptIndex]);
        const auto previousRootContext = avm1CurrentActionIsRoot;
        avm1CurrentActionIsRoot = true;
        std::shared_ptr<const Avm1Program> program;
        try {
            program = movie->avm1Program(bytes);
        } catch (const std::exception &e) {
            avm1CurrentActionIsRoot = previousRootContext;
            Logger::global().scoped("avm1").debug(std::string("action decode failed: ") + e.what());
            complete = false;
            break;
        }
        if (!executeActionRecords(program->instructions, {}, avm1Root)) {
            avm1CurrentActionIsRoot = previousRootContext;
            complete = false;
            break;
        }
        avm1CurrentActionIsRoot = previousRootContext;
    }
    // Debug-only: rabbitkiller's and our fixture level both run the frame script yet emit no action
    // records (`debug-tmp/duel-audit/navlevel/nsr-tzf-t1.normalized.log` has zero `_level3` records vs
    // 12 in `ruffle-tzf-t1.normalized.log`). Name the state that could suppress them at this call.
    if (NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE"))
        Logger::global().scoped("session.timeline").debug(
            "level-script audit: scripts=" + std::to_string(int(scripts.size())) +
            " complete=" + std::to_string(int(complete)) +
            " paused=" + std::to_string(int(paused)) +
            " pauseReason=" + (paused
                                   ? (pauseReason == PauseReason::Game ? std::string("Game")
                                                                      : std::string("other"))
                                   : std::string("none")) +
            " root=" + std::to_string(int(bool(avm1Root))) +
            " playing=" + (avm1Root ? avmString(avm1Root->get("playing")).toStdString()
                                     : std::string("n/a")) +
            " path=" + (avm1Root ? avmString(avm1Root->get("__timelineTargetPath")).toStdString()
                                  : std::string("n/a")));
    avm1DeferFrameScriptDrain = previousDefer;
    if (!previousDefer && !avm1DrainingDeferredFrameScripts) {
        // A loaded-level destination can be entered from the host's deferred
        // player action queue, after the normal clip pass. Finish its tag-scan
        // placements before returning to that queue, matching the inline
        // frame-1 entry performed when Ruffle instantiates a placed child.
        const bool finishLoadedLevelPlacements =
            avm1ParentSession && avm1ParentSession->avm1DrainingDeferredFrameScripts;
        drainDeferredFrameScripts(finishLoadedLevelPlacements, !avm1ParentSession);
    }
    return complete;
}
bool Session::dispatchClipActions(uint32_t mask, int keyCode) {
    if (!movie)
        return true;
    QVector<ClipActionSet> sets;
    for (auto it = movie->clipActionSets.cbegin(); it != movie->clipActionSets.cend(); ++it)
        sets += it.value();
    return dispatchClipActions(sets, mask, keyCode);
}

bool Session::dispatchClipActions(const QVector<ClipActionSet> &sets, uint32_t mask,
                                  int keyCode, AvmObjectPtr target) {
    bool complete = true;
    for (const auto &set : sets) {
        const bool matches = buttonConditionMatches(set, mask) &&
                             (set.keyCode < 0 || set.keyCode == keyCode);
        if (NSR_TRACE_ENABLED("NSR_TRACE_INPUT"))
            Logger::global().scoped("avm1.clip").debug(
                "clip action candidate mask=" + std::to_string(mask) + " flags=" +
                std::to_string(set.eventFlags) + " key=" + std::to_string(set.keyCode) +
                " records=" + std::to_string(set.records.size()) + " matched=" +
                std::to_string(matches ? 1 : 0));
        if (!matches)
            continue;
        if (executeActionRecords(set.records, {}, target))
            continue;
        complete = false;
        Logger::global().scoped("avm1.clip").debug("clip action execution stopped");
    }
    return complete;
}
bool Session::dispatchAvm1TimelineClipActions(uint32_t mask, int keyCode) {
    if (!movie || !avm1Root || !avm2Runtimes.empty())
        return true;
    bool complete = true;
    QSet<QString> visited;
    std::function<void(const AvmObjectPtr &, const Timeline &, uint16_t,
                       const QString &, uint64_t, unsigned)> dispatch;
    dispatch = [&](const AvmObjectPtr &parent, const Timeline &timeline, uint16_t ownerId,
                   const QString &parentKey, uint64_t requestedFrame, unsigned depth) {
        if (!parent || depth > 32 || timeline.frames.empty())
            return;
        auto frame = size_t(requestedFrame % timeline.frames.size());
        if (ownerId == 0 && frame == 0 && timeline.frames.front().isEmpty()) {
            const auto populated = std::find_if(
                timeline.frames.cbegin(), timeline.frames.cend(),
                [](const Frame &candidate) { return !candidate.isEmpty(); });
            if (populated != timeline.frames.cend())
                frame = size_t(std::distance(timeline.frames.cbegin(), populated));
        }
        QVector<uint16_t> placementDepths;
        placementDepths.reserve(timeline.frames[frame].size());
        for (auto placementIt = timeline.frames[frame].cbegin();
             placementIt != timeline.frames[frame].cend(); ++placementIt)
            placementDepths.push_back(placementIt.key());
        if (mask == 8u)
            std::sort(placementDepths.begin(), placementDepths.end(), std::greater<uint16_t>());
        for (const auto placementDepth : placementDepths) {
            const auto placementIt = timeline.frames[frame].constFind(placementDepth);
            if (placementIt == timeline.frames[frame].cend())
                continue;
            const auto &placement = placementIt.value();
            const auto key = timelineInstanceKey(parentKey, placementIt.key(), placement);
            auto child = avm1TimelineInstances.value(key);
            if (!child || !avmTruthy(child->get("__timelinePlaced")))
                continue;
            if (visited.contains(key))
                continue;
            visited.insert(key);
            if (placement.id == 150 &&
                NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE")) {
                QStringList flags;
                for (const auto &set : placement.clipActions)
                    flags << QString::number(set.eventFlags) + QLatin1Char(':') +
                                 QString::number(set.keyCode);
                Logger::global().scoped("avm1.clip").debug(
                    "active player clip event mask=" + std::to_string(mask) +
                    " name=" + placement.instanceName.toStdString() +
                    " key=" + key.toStdString() + " flags=" +
                    flags.join(',').toStdString());
            }
            if (!placement.clipActions.isEmpty() &&
                !dispatchClipActions(placement.clipActions, mask, keyCode, child))
                complete = false;
            const auto sprite = movie->sprites.constFind(placement.id);
            if (sprite == movie->sprites.cend() || sprite->frames.empty())
                continue;
            const auto current = std::clamp(avmNumber(child->get("currentFrame")),
                                            1., double(sprite->frames.size()));
            dispatch(child, *sprite, placement.id, key,
                     uint64_t(std::trunc(current - 1.)), depth + 1);
        }
    };
    const auto rootFrame = std::max(1., avmNumber(avm1Root->get("currentFrame")));
    dispatch(avm1Root, movie->timeline, 0, QStringLiteral("root"),
             uint64_t(std::trunc(rootFrame - 1.)), 0);
    return complete;
}
} // namespace nsr
