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
#include <QSettings>
#include <QSet>
#include <cmath>
#include <bit>
#include <chrono>
#include <functional>
#include <iterator>
#include <limits>
#include <numbers>
#include <optional>
#include <QJsonArray>
#include "session_helpers.h"
namespace nsr {
// The shape-style surface mirrors the reference worker's unbounded tag-stream scan. These
// bounds only keep a malformed tag from pinning the debug probe; they sit above SWF's own
// style/count encodings, so the emitted key set is unchanged for valid movies.
static constexpr qsizetype kMaxShapeFillStyles = 256;
static constexpr qsizetype kMaxShapeGradientStops = 256;

QString Session::capabilityState() const {
    if (!movie)
        return "empty";
    if (playable)
        return "interactive";
    if (movie->complete)
        return "timeline-only";
    return "unsupported";
}

/**
 * The player's emulated clock, not the wall clock: each processed host player frame advances
 * it by one host-frame budget, which is the clock's source of truth in this engine, so an
 * authored `GetTime - oldtime < N` limiter cannot depend on how fast this engine happens to
 * run. rabbitkiller's limiter (`debug-tmp/hostwalk.txt` tag #00015) stores `oldtime`, then
 * compares that delta against 20 and `If`-branches into the seek that advances the placed
 * `bunny` clip and the loaded levels; NSR's ~27 ms per frame WALL cost (10.946 s for the same
 * 90 ticks, `debug-tmp/duel-rk-sp2.txt`) made that test fail and froze every level animation
 * while the reference's faster worker (1.076 s, `debug-tmp/duel-rk-sp1.txt`) took the branch.
 */
uint64_t Session::avm1ElapsedMilliseconds() const {
    // Sixty host-frame budgets per second, rounded to whole milliseconds.
    return (simulationFrameSequence * 1000ULL + 30ULL) / 60ULL;
}

/** Read AVM1 `GetTime` (0x34) once: the emulated player clock, kept MONOTONIC per read. The
 * reference's clock never answers the same value twice in a row - its own busy-loop fake time
 * pushes a one-millisecond advance (`../RuffleTrace core/src/avm1/activation.rs:1250-1257`
 * `times_get_time_called`/`time_offset`) so a delay loop still progresses without waiting for a
 * player frame, and `tests/runtime_tests.cpp` pins that two reads in one frame must increase
 * ("AVM1 GetTime did not push advancing monotonic milliseconds"). The floor is the processed
 * host-frame budget, so a game's authored `GetTime - oldtime < N` limiter (rabbitkiller uses
 * 20 ms, `debug-tmp/hostwalk.txt` tag #00015) sees the emulated cadence rather than this
 * engine's wall cost per frame (27 ms, `debug-tmp/duel-rk-sp2.txt`). */
uint64_t Session::avm1ReadClockMilliseconds() {
    ++avm1TimesGetTimeCalled;
    avm1GetTimeOffsetMs = std::max<uint64_t>(avm1GetTimeOffsetMs + 1, avm1ElapsedMilliseconds());
    return avm1GetTimeOffsetMs;
}

/**
 * Draw the next AVM1 random number with the AVM reference generator: avmplus'
 * `MathUtils` pair, where the 32-bit state halves with an XOR mask and is then
 * hashed once. All arithmetic wraps in 32-bit two's-complement form, and the
 * signed right shifts keep the sign, exactly as the reference generator does.
 */
uint32_t Session::avm1RandomDraw() {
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
    auto logger = Logger::global().scoped("session");
    executionStart = std::chrono::steady_clock::now();
    avm1GetTimeOffsetMs = 0;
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
    const auto phaseStart = executionStart;
    const auto logPhase = [&](const char *phase) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - phaseStart)
                                 .count();
        logger.info(std::string("open phase ") + phase + " elapsed=" +
                    std::to_string(elapsed) + "ms");
    };
    logger.info("opening " + path.toStdString());
    const auto artifact = GameArtifactManager().inspect(path);
    logger.info(std::string("game artifact: ") +
                (artifact.current && artifact.exists ? "current" : "missing or stale") +
                " (launcher fallback active)");
    logger.info(std::string("SWF compilation plan: ") +
                (artifact.codeCurrent ? "validated and available" : "missing or stale") +
                " (in-memory JIT remains authoritative)");
    auto next = Movie::load(path);
    // Stage AA is a runner option persisted under the app settings (Options →
    // Anti-aliasing); NSR_DISABLE_ANTIALIASING=1 overrides it off for the
    // binary center-sampled surface the pixel-exact pins and comparison runs
    // reproduce (see the Movie::render hint and the member comment in movie.h).
    if (qEnvironmentVariableIsSet("NSR_DISABLE_ANTIALIASING"))
        next->setAntiAliasing(false);
    else
        next->setAntiAliasing(QSettings().value(QStringLiteral("runner/antiAliasing"), true).toBool());
    logPhase("parse");
    logger.debug("startup assets: AVM1 frame scripts=" +
                 std::to_string(next->frameScripts.size()) +
                 " init actions=" + std::to_string(next->initActions.size()) +
                 " AVM2 blocks=" + std::to_string(next->abc.size()) +
                 " buttons=" + std::to_string(next->buttonAssets.size()));
    if (qEnvironmentVariableIsSet("NSR_TRACE_BUTTON_SCAN")) {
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
    // Large producer exports frequently contain isolated malformed optional
    // text/font/sprite assets while their root timeline and AVM2 startup are
    // still valid. Keep those movies runnable in degraded mode, but require
    // a substantial corpus movie so small malformed fixtures remain rejected.
    size_t methodCount = 0;
    for (const auto &abc : next->abc)
        methodCount += size_t(abc.bodies.size());
    const auto largeMovie = next->swf.body.size() > Movie::kDegradedRecoveryBytes;
    const bool isolatedMorphRatioWarning =
        !next->warnings.isEmpty() &&
        std::all_of(next->warnings.cbegin(), next->warnings.cend(), [](const QString &message) {
            return message == QStringLiteral(
                                 "Morph-shape placement references an undecoded morph asset");
        });
    if (!allowed && (methodCount > 1000 || largeMovie || isolatedMorphRatioWarning) &&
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
    timelineParentCaches.clear();
    movie = std::move(next);
    if (qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE")) {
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
    metrics.simulationTicks = 0;
    metrics.avm1ActionDispatches = 0;
    metrics.avm1OpcodeNanoseconds.fill(0);
    metrics.avm1OpcodeSamples.fill(0);
    avm1Clock = 0;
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
    dragConstrained = false;
    dragBounds = {};
    pointerButtonTarget = 0;
    pointerButtonParentPath.clear();
    pressedButtonTarget = 0;
    pressedButtonParentPath.clear();
    input.clear();
    avm1Globals.clear();
    avm1Input.clear();
    avm1LocalScopes.clear();
    avm1WithScopes.clear();
    avm1FunctionReturns.clear();
    avm1FunctionCallSucceeded = true;
    avm1NavigationDepth = 0;
    avm1PendingLabelGotoFrames.clear();
    avm1ExecutionTarget.reset();
    avm1TimelineInstances.clear();
    avm1InstanceNames.clear();
    avm1InstanceCounter = 1;
    avm1Globals.insert(QStringLiteral("ACTIVATED"), true);
    avm1Root = std::make_shared<AvmObject>();
    avm1Root->set(QStringLiteral("__timelineTargetPath"), QStringLiteral("_root"));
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
    avm1KeyObject = std::make_shared<AvmObject>();
    avm1Globals.insert(QStringLiteral("Key"), avm1KeyObject);
    avm1MathObject = std::make_shared<AvmObject>();
    avm1Globals.insert(QStringLiteral("Math"), avm1MathObject);
    avm1TargetPath = QStringLiteral("_root");
    if (avm2Runtimes.empty() && !movie->timeline.frames.empty()) {
        size_t boundInstances = 0;
        std::function<void(const AvmObjectPtr &, const Timeline &, uint16_t,
                           const QString &, const QTransform &, unsigned)> bindTimeline;
        bindTimeline = [&](const AvmObjectPtr &parent, const Timeline &timeline,
                           uint16_t ownerId, const QString &parentKey,
                           const QTransform &parentWorld, unsigned depth) {
            if (!parent || depth > 8 || boundInstances >= 4096)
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
                    if (qEnvironmentVariableIsSet("NSR_TRACE_BINDINGS")) {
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
                                                    ? QStringLiteral("_root")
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
                                                        ? QStringLiteral("_root")
                                                        : avmString(parent->get("__timelineUniquePath"));
                        child->set("__timelineUniquePath",
                                   (bindUniquePath.isEmpty() ? QStringLiteral("_root") : bindUniquePath) +
                                   QLatin1Char('.') +
                                   (instanceHandle.isEmpty()
                                        ? QStringLiteral("@%1").arg(placementIt.key())
                                        : instanceHandle + QLatin1Char('#') + QString::number(placementIt.key())));
                        initializeTimelineProperties(child, placement.matrix * parentWorld,
                                                     placement.alpha, placement.visible);
                        setTimelinePlacementColor(child, placement.colorMul, placement.colorAdd);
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
    refreshBoundTimeline(0);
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
    // A loaded level clip is its own clip in the host's clip_exec_list, whose first frame the
    // reference also runs through run_frame_avm1 under the same playing guard, so the load visit
    // credits an entry for loaded levels as well as the host movie.
    if (allowed) {
        if (avm1ParentSession) {
            if (!avm1LevelReloadSkipCredit)
                creditLoadedLevelEntry();
        } else if (!runFrameScript(0, true)) {
            if (!movie->warnings.contains("Unsupported frame-script action"))
                movie->warnings << "Unsupported frame-script action";
            playable = false;
            paused = true;
            pauseReason = PauseReason::Unsupported;
        } else {
            // Frame scripts can assign variables bound to visible EditText
            // fields; refresh those display values before the first render.
            refreshBoundTimeline(0);
        }
    }
    timelineSoundEvents.clear();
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

QImage Session::renderFrame(QSize size, int asset, bool transparentBackground,
                            unsigned levelDepth) const {
    if (!movie)
        return {};
    const bool profileFrames = qEnvironmentVariableIsSet("NSR_PROFILE_FRAMES");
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
    QVector<RuntimeRenderItem> runtimeItems;
    if (asset < 0 && renderRoot) {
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
                    const auto local = displayMatrixFromProperties(
                        child, avmNumber(child->get("x")), avmNumber(child->get("y")));
                    const bool isTimelineBound = child->contains("__timelineOwner");
                    const auto world = isTimelineBound ? local : local * parentMatrix;
                    const auto childAlpha = child->contains("alpha")
                                                ? avmNumber(child->get("alpha")) : 1.;
                    const auto alpha = parentAlpha * std::clamp(childAlpha, 0., 1.);
                    const auto visible = parentVisible &&
                                         (!child->contains("visible") || avmTruthy(child->get("visible")));
                    if (qEnvironmentVariableIsSet("NSR_TRACE_COLLECT") &&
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
                                          mul(QStringLiteral("__timelineColorAddB"), 0.))});
                            runtimeItems.last().renderPath =
                                QStringLiteral("runtime:%1:%2")
                                    .arg(id)
                                    .arg(qint64(avmNumber(child->get(QStringLiteral("__timelineDepth")))));
                            if (qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE_RABBIT") &&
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
                            if (qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE")) {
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
    }
    if (qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE")) {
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
            if (level == avm1LoadedLevels.cend() || !level->session || !level->navigated)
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
    pressedButtonTarget = 0;
    pressedButtonParentPath.clear();
    avm1Globals.clear();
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
    avm1LoadedLevels.clear();
    timelineParentCaches.clear();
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

    const auto payload = AssetResolver::inspectSwfPayload(resolved.data);
    if (!payload.isSwf || !payload.valid) {
        Logger::global().scoped("avm1.level").debug(
            "level " + std::to_string(level) + " URL=" + url.toStdString() +
            " is not a valid local SWF" +
            (payload.error.isEmpty() ? std::string() : ": " + payload.error.toStdString()));
        return false;
    }

    const auto candidates = AssetResolver::plan(url, assetRoot);
    if (candidates.isEmpty() || candidates.front().remote)
        return false;
    const auto sourcePath = candidates.front().location;

    uint64_t carriedFrameEntries = 0;
    bool reloadLevelInPlace = false;
    if (auto existing = avm1LoadedLevels.find(level); existing != avm1LoadedLevels.end()) {
        reloadLevelInPlace = true;
        if (existing->session)
            carriedFrameEntries = existing->session->avm1FrameEntries;
    }
    // AVM1 `GetURL` into an occupied `_levelN` REPLACES that clip every time (`../RuffleTrace
    // core/src/avm1/globals/movie_clip.rs get_url loads a new player and `movie_clip.rs` swaps the
    // registered clip), so the level re-enters its frame block on the NEXT host frame even when
    // its previous instance parked: rabbitkiller's menu loop answers `_level3.frameEntries` 9 over
    // eight host ticks with `currentFrame` 0 and `playing` 1, while reusing a parked instance left
    // 4 entries and a stuck clock (`menu-loop-level-reload-demo`, debug-tmp/sweep-pins.txt).
    // The counter still reads the level's life, so a re-open carries the previous instance's entries.

    unloadAvm1Level(level);
    auto loaded = std::make_shared<Session>();
    loaded->speed = speed;
    // Opcode tracing is a worker-wide stream. A level has its own Session for
    // timeline state, but its frame actions still belong in the host's trace.
    loaded->avm1TraceOpcodesRuntime = avm1TraceOpcodesRuntime;
    loaded->avm1ParentSession = this;
    try {
        loaded->open(sourcePath, false);
    } catch (const std::exception &error) {
        Logger::global().scoped("avm1.level").debug(
            "level " + std::to_string(level) + " parse/startup failed: " + error.what());
        return false;
    }
    if (!loaded->movie)
        return false;
    loaded->avm1FrameEntries = carriedFrameEntries;
    loaded->avm1LevelReloadSkipCredit = reloadLevelInPlace;

    // A loaded level session reports its playhead as the number of player frames it ran
    // (0 until its first frame runs, `core/src/display_object/movie_clip.rs:1356 determine_next_frame`
    // starting at 0) and places content one frame behind that reported frame, because the frame
    // that instantiated it did not run its display list (`core/src/avm1/runtime.rs:512` iterated a
    // snapshot the instantiation did not join).
    loaded->levelSession = true;
    Avm1LoadedLevel levelState;
    levelState.session = std::move(loaded);
    if (!appendLoadedMovieSounds(*movie, *levelState.session->movie,
                                 levelState.soundIds, levelState.streamIds)) {
        Logger::global().scoped("avm1.level").warn(
            "sound ID space exhausted while loading level " + std::to_string(level));
        return false;
    }
    levelState.levelObject = levelState.session->avm1Root;
    // The deferred frame-1 action below is this host frame's one level entry.
    // The loading host frame is already in progress when this level is created.
    // Its queued frame-1 script is the level's sole entry for that frame, so the
    // post-frame credit walk must begin with the next processed host frame.
    levelState.lastHostSequence = simulationFrameSequence + 1;
    const auto levelName = QStringLiteral("_level%1").arg(level);
    const auto frames = double(levelState.session->movie->timeline.frames.size());
    levelState.levelObject->set("__timelineOwner", true);
    // Inside a loaded level its own root IS `_root`: `docs/swf-spec-19.txt:1797-1805` makes `_root`
    // name the loaded file's root, and the engine starts the level's action activation at that clip
    // (`../RuffleTrace core/src/avm1/activation.rs:305-336`). So the level session's default target
    // path is `_levelN` and a relative `SetTarget timer` inside the level reads `_level3.timer`, the
    // reference's Stop target, rather than `_root.timer`, which is where NSR aimed the level's actio
    // ns at the stage (`debug-tmp/duel-audit/rabbitkiller/nsr-final.worker.log`).
    levelState.session->avm1TargetPath = levelName;
    levelState.levelObject->set("__timelineTargetPath", levelName);
    levelState.levelObject->set("name", levelName);
    levelState.levelObject->set("_name", levelName);
    levelState.levelObject->set("url", sourcePath);
    levelState.levelObject->set("_url", sourcePath);
    // A freshly loaded level clip sits at frame 0 until its first player frame runs it
    // (`core/src/display_object/movie_clip.rs:1356 determine_next_frame` starts from 0 and the
    // loading frame's clip_exec_list snapshot already passed it), so the debug surface answers
    // 0 here rather than 1; the loading host frame must not advance it either.
    levelState.levelObject->set("currentFrame", 0.);
    levelState.levelObject->set("_currentframe", 0.);
    levelState.advanceSkip = 0;
    levelState.levelObject->set("totalFrames", frames);
    levelState.levelObject->set("_totalframes", frames);
    levelState.levelObject->set("framesLoaded", frames);
    levelState.levelObject->set("_framesloaded", frames);
    levelState.levelObject->set("playing", true);
    const auto levelBytes = double(QFileInfo(sourcePath).size());
    levelState.levelObject->set("bytesLoaded", levelBytes);
    levelState.levelObject->set("bytesTotal", levelBytes);
    avm1Globals.insert(levelName, levelState.levelObject);
    if (avm1Root)
        avm1Root->set(levelName, levelState.levelObject);
    Logger::global().scoped("avm1.level").info(
        "loaded local level " + std::to_string(level) + " URL=" + url.toStdString() +
        " SWF=" + sourcePath.toStdString() + " sounds=" +
        std::to_string(levelState.soundIds.size()) + " streams=" +
        std::to_string(levelState.streamIds.size()) +
        " playable=" + std::to_string(levelState.session->playable ? 1 : 0));
    auto inserted = avm1LoadedLevels.insert(level, std::move(levelState));
    if (qEnvironmentVariableIsSet("NSR_TRACE_AVM1_ENTRY_QUEUE"))
        Logger::global().scoped("avm1.queue").debug(
            "push order=" + std::to_string(avm1DeferredFrameScriptOrder + 1) +
            " source=level frame=1 level=" + std::to_string(level));
    DeferredFrameScript deferred;
    deferred.kind = DeferredFrameScript::Kind::Level;
    deferred.order = ++avm1DeferredFrameScriptOrder;
    deferred.levelId = level;
    deferred.fromLoad = true;
    // AVM1 clip execution is newest-first: loading several levels in one host
    // action block enters the last instantiated level first.
    avm1DeferredFrameScripts.push_front(deferred);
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
    return avm1Globals.value(name, AvmValue(std::monostate{}));
}

// A placement's instance name is an alias for the placed child inside its parent
// clip's scope, sharing the map that holds that clip's script variables. The
// reference keeps the two apart: script variables live in the clip's own scope,
// so a name a script assigned wins over the display list's binding. Rebinding an
// earlier alias is still required, since the display list is rebuilt every frame.
void Session::bindAvm1InstanceName(const AvmObjectPtr &parent,
                                   const QString &name,
                                   const AvmObjectPtr &child) {
    if (!parent || name.isEmpty() || !child)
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
    const bool slashPath = path.contains(QLatin1Char('/'));
    const bool absolute = path.startsWith(QLatin1Char('/'));
    QStringList pathParts = path.split(slashPath ? QLatin1Char('/') : QLatin1Char('.'),
                                       Qt::KeepEmptyParts);

    auto current = absolute ? avm1Root : contextTarget ? contextTarget : avm1Root;
    const auto parentTarget = [this](const AvmObjectPtr &object) {
        if (!object || object == avm1Root)
            return AvmObjectPtr{};
        const auto parentKey = avmString(object->get("__timelineParentInstanceKey"));
        if (parentKey.isEmpty() || parentKey == QStringLiteral("root"))
            return avm1Root;
        return avm1TimelineInstances.value(parentKey);
    };
    const bool legacyCaseInsensitiveTargets = movie && movie->swf.version <= 6;
    const auto descend = [&current, legacyCaseInsensitiveTargets](const QString &name) {
        if (!current)
            return false;
        const auto value = current->get(name);
        const auto object = std::get_if<AvmObjectPtr>(&value);
        if (object && *object) {
            current = *object;
            return true;
        }
        // A timeline instance can be active in the display list while its
        // named property alias is temporarily absent during frame rebinding.
        // AVM1 target paths resolve through the display list, so consult the
        // active placed children before failing the path.
        for (size_t i = 0; i < current->childCount(); ++i) {
            const auto child = current->childAt(i);
            if (!child)
                continue;
            const auto placedName = avmString(child->get("__timelineInstanceName"));
            const auto handleName = avmString(child->get("__timelineInstanceHandle"));
            if (avmTruthy(child->get("__timelinePlaced")) &&
                (placedName == name || handleName == name ||
                 (legacyCaseInsensitiveTargets &&
                  (placedName.compare(name, Qt::CaseInsensitive) == 0 ||
                   handleName.compare(name, Qt::CaseInsensitive) == 0)))) {
                current = child;
                return true;
            }
        }
        return false;
    };
    bool firstComponent = true;
    qsizetype firstPathPart = 0;
    while (firstPathPart < pathParts.size() && pathParts[firstPathPart].isEmpty())
        ++firstPathPart;
    static const QRegularExpression globalLevel(
        QStringLiteral("^_level([0-9]+)$"),
        QRegularExpression::CaseInsensitiveOption);
    if (firstPathPart < pathParts.size()) {
        const auto match = globalLevel.match(pathParts[firstPathPart]);
        bool levelOk = false;
        const auto levelId = match.hasMatch() ? match.captured(1).toInt(&levelOk) : -1;
        if (levelOk) {
            Session *host = this;
            while (host->avm1ParentSession)
                host = host->avm1ParentSession;
            if (levelId == 0) {
                current = host->avm1Root;
            } else {
                const auto level = host->avm1LoadedLevels.constFind(levelId);
                if (level == host->avm1LoadedLevels.cend() || !level->session) {
                    current = {};
                    return {};
                }
                current = level->session->avm1Root;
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
        if (firstComponent && (part == QStringLiteral("_root") ||
                               part == QStringLiteral("_level0"))) {
            current = avm1Root;
            firstComponent = false;
            continue;
        }
        firstComponent = false;
        auto dottedPath = part;
        dottedPath.replace(QLatin1Char(':'), QLatin1Char('.'));
        const auto dottedNames = dottedPath.split(QLatin1Char('.'), Qt::SkipEmptyParts);
        for (const auto &name : dottedNames) {
            if (name == QStringLiteral("_root") || name == QStringLiteral("_level0")) {
                current = avm1Root;
                continue;
            }
            if (!descend(name))
                return AvmObjectPtr{};
        }
    }
    return current == avm1Root ||
                   (current && (current->contains("__timelineOwner") ||
                                avmTruthy(current->get("__timelineDynamicClone"))))
               ? current
               : AvmObjectPtr{};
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
    if (binding.first->contains(binding.second) ||
        (rootBinding && avm1Globals.contains(binding.second)))
        return;
    binding.first->set(binding.second, *initial);
    if (rootBinding)
        avm1Globals.insert(binding.second, *initial);
    if (qEnvironmentVariableIsSet("NSR_TRACE_TEXT"))
        Logger::global().scoped("avm1.editText").debug(
            "initialized variable=" + variable->toStdString() + " initial=" +
            initial->toStdString());
}

QByteArray Session::debugStateDigest() const {
    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(QByteArray::number(tick));
    hash.addData(paused ? "paused" : "running");
    QStringList globalNames = avm1Globals.keys();
    globalNames.sort();
    for (const auto &name : globalNames) {
        const auto &value = avm1Globals[name];
        hash.addData(name.toUtf8());
        hash.addData("=");
        if (const auto number = std::get_if<double>(&value))
            hash.addData(QByteArray::number(*number, 'g', 17));
        else if (const auto boolean = std::get_if<bool>(&value))
            hash.addData(*boolean ? "true" : "false");
        else if (const auto string = std::get_if<QString>(&value))
            hash.addData(string->toUtf8());
        hash.addData(";");
    }
    if (avm1Root)
        hash.addData(avm1Root->debugScalarDigest());
    QStringList instanceKeys = avm1TimelineInstances.keys();
    instanceKeys.sort();
    for (const auto &key : instanceKeys) {
        const auto instance = avm1TimelineInstances.value(key);
        // A placement is reportable when it is ON the display list and a target path can
        // reach it: the reference's debug walk visits the live render list, so an instance
        // its timeline never placed has no name and no path there either — reporting the
        // whole bound tree (1,632 keys at frame 2 against the reference's 8) kept the two
        // debug-state key sets disjoint.
        // Every PLACED instance reports: the reference's debug walk visits the live render
        // list, and an unnamed non-clip (shape, text) keeps the parent's path there, so our
        // collapsed path reports the same keys.
        if (!instance || !avmTruthy(instance->get("__timelinePlaced")))
            continue;
        hash.addData(key.toUtf8());
        hash.addData(instance->debugScalarDigest());
    }
    for (const auto &runtime : avm2Runtimes)
        if (runtime)
            hash.addData(runtime->stateDigest());
    return hash.result().toHex();
}

/** Return bounded scalar values from AVM1 globals, the root, and named clips. */
QJsonObject Session::debugScalarState() const {
    QJsonObject result;
    result.insert(QStringLiteral("avm1.clip._root.frameEntries"),
                  static_cast<double>(avm1FrameEntries));
    const auto rootState = avm1Root ? avm1Root->debugScalarState(256) : QJsonObject{};
    for (auto it = avm1Globals.begin(); it != avm1Globals.end(); ++it) {
        // `ACTIVATED` is this engine's compatibility flag, and a root variable is mirrored
        // here so bare-name reads resolve (`storeAvm1Variable`). Ruffle's global object
        // carries neither: a script's root assignment stays under `avm1.root.*` there.
        if (it.key() == QStringLiteral("ACTIVATED") || rootState.contains(it.key()))
            continue;
        const auto &value = it.value();
        const auto key = QStringLiteral("avm1.global.") + it.key();
        if (const auto number = std::get_if<double>(&value))
            result.insert(key, *number);
        else if (const auto boolean = std::get_if<bool>(&value))
            result.insert(key, *boolean);
        else if (const auto string = std::get_if<QString>(&value))
            result.insert(key, *string);
    }
    if (avm1Root) {
        // The clip surface already publishes the playhead/timeline pair under
        // `avm1.clip._root.*`. Ruffle's root OBJECT only has stored script variables, so
        // echoing our internal bookkeeping under `avm1.root.*` would add keys the
        // reference never answers.
        static const QSet<QString> rootInternalFields{
            QStringLiteral("currentFrame"), QStringLiteral("playing"),
            QStringLiteral("width"), QStringLiteral("height")};
        for (auto it = rootState.begin(); it != rootState.end(); ++it) {
            if (it.key().startsWith(QStringLiteral("__")) || rootInternalFields.contains(it.key()))
                continue;
            // A root key an AVM1 script stored publishes as a number on the reference: it applies
            // AVM1 Number() semantics to the stored value. rabbitkiller pushes the name and the
            // TEXT value with type-0 CSTRINGs (`lowerpush ver=4 payload=00-31-00 ops=str="1"` in
            // debug-tmp/duel-audit/rabbitkiller/nsr-op73.worker.log line 30) and answers
            // `avm1.root.level2` 1.0 and the credits text 0.0, which the same-spelling fixture
            // avm1-root-string-store-sw4-demo pins (the text "42" answers 42.0). Built-in clip
            // properties keep their own types, so only names in avm1Globals coerce.
            const auto stored = avm1Globals.constFind(it.key());
            if (stored != avm1Globals.cend()) {
                if (const auto text = std::get_if<QString>(&*stored)) {
                    const auto numeric = avmNumber(*text);
                    result.insert(QStringLiteral("avm1.root.") + it.key(),
                                  std::isfinite(numeric) ? numeric : 0.);
                } else {
                    result.insert(QStringLiteral("avm1.root.") + it.key(), it.value());
                }
                continue;
            }
            result.insert(QStringLiteral("avm1.root.") + it.key(), it.value());
        }
    }

    for (auto it = avm1LoadedLevels.constBegin(); it != avm1LoadedLevels.constEnd(); ++it) {
        // The reference snapshots every stage child, so a loaded external level answers
        // `avm1.clip._levelN.*` with its own playhead pair (reference naming: activation.rs
        // attaches the level clip at its level ID as the stage depth). Map each loaded
        // level session's root-clip surface onto that spelling; other prefixes stay out
        // because their keys belong to the host movie's surface.
        if (!it->session || !it->session->movie)
            continue;
        const auto levelState = it->session->debugScalarState();
        const auto sourcePrefix = QStringLiteral("avm1.clip._root.");
        const auto levelNumber = QString::number(it.key());
        const auto targetPrefix = QStringLiteral("avm1.clip._level") + levelNumber + QLatin1Char('.');
        for (auto sit = levelState.constBegin(); sit != levelState.constEnd(); ++sit) {
            if (!sit.key().startsWith(sourcePrefix))
                continue;
            const auto suffix = sit.key().mid(sourcePrefix.size());
            // The level clip is not a stage child NSR placed: the reference keeps a
            // loaded level at the stage depth equal to its level ID (`../RuffleTrace/core/src/avm1/
            // activation.rs:2975 level.set_depth(level_id)` and `:2978 replace_at_depth(..., level_id)`
            // in `get_or_create_level`, looked up by `activation.rs:2993 child_by_depth(level_id)` and
            // the `_levelN` spelling at `object/stage_object.rs:182 parse_level_id`), so its `depth`
            // scalar answers the level ID while NSR's own session root stays at 0
            // (rabbitkiller's `_level2`/`_level3`/`_level10` answered 0 against 2/3/10).
            // A loaded level clip only ATTACHES its display list once its own playhead reaches
            // the second frame: the frame that instantiated it did not run its display list
            // (loader.rs:1791 instantiates while core/src/avm1/runtime.rs:512 clip_exec_list had
            // not reached it, movie_clip.rs:1356 determine_next_frame starts at 0), so the debug
            // walk answers no children and its bounds pair is 0 until then -- the keeper gains
            // `avm1.clip._level2.@1.*` only once `_level2.currentFrame` answers 2, and rabbitkiller
            // answers `_level2.width`/`_level3.width` 0 with both levels parked at frame 1
            // (core/examples/avm1_debug_worker.rs:326 node.bounds(BoundsMode::Script), :347/:348).
            const auto levelRoot = it->session->avm1Root;
            // The bounds PAIR follows the level's OWN playhead rather than the published debug
            // clock: a resolved seek that leaves the playhead where it stands still bound that frame's
            // placements (the level session's refresh logs `root bounds twips=12000,12000,800,800 set=1
            // children=3` in debug-tmp/duel-audit/navtrace/nsr-t1.worker.log), and `host-regeturl
            // level-playing-demo.swf` answers `avm1.clip._level3.width`/`height` 40 at that first host
            // tick (debug-tmp/sweep-levelids4.txt). `menu-loop-level-reload-demo.swf` and
            // `host-walk-order-level-stop-demo.swf` keep publishing `_level3.currentFrame` 0, so reading
            // that published key here would zero the pair again - NSR's tick 0 IS the level's first frame.
            const auto reportedFrame = double(it->session->tick + 1);
            if (reportedFrame < 2.) {
                if (suffix.contains(QLatin1Char('.')))
                    continue;
                // The bounds PAIR follows the level's own first run, not its second: once the level
                // reported frame 1 its display list is bound (the level session's refresh logs
                // `root bounds twips=12000,12000,800,800 set=1 children=3` in debug-tmp/duel-audit/navtrace/
                // nsr-t1.worker.log) and the reference answers that frame's box - `host-regeturl
                // level-playing-demo.swf` answers `avm1.clip._level3.width`/`height` 40 with `_level3
                // .currentFrame` 1 at the first host tick (debug-tmp/sweep-levelids4.txt). Only the CHILD
                // suffixes wait for the second frame, because the frame that instantiated a stage child
                // did not run its display list (loader.rs:1791 with runtime.rs:512).
                if (suffix == QStringLiteral("width") || suffix == QStringLiteral("height")) {
                    if (reportedFrame < 1.) {
                        result.insert(targetPrefix + suffix, 0.);
                        continue;
                    }
                }
            }
            if (suffix == QStringLiteral("depth")) {
                result.insert(targetPrefix + suffix, double(it.key()));
                continue;
            }
            result.insert(targetPrefix + suffix, sit.value());
        }
        // Same load pair for a loaded level clip (the reference walks the level clip as a
        // stage child: `core/examples/avm1_debug_worker.rs:361 framesLoaded`, `:362 totalFrames`).
        if (it->session->movie) {
            result.insert(targetPrefix + QStringLiteral("framesLoaded"),
                          double(it->session->movie->timeline.frames.size()));
            result.insert(targetPrefix + QStringLiteral("totalFrames"),
                          double(it->session->movie->swf.frames));
        }
    }

    QStringList instanceKeys = avm1TimelineInstances.keys();
    instanceKeys.sort();
    // The debug surface answers TWO keys per placed instance. The AVM1 target path stays
    // reachable by the name a SetTarget would use, but only the placement that name lookup
    // resolves to writes it: the reference's `child_by_name` takes the LOWEST-depth same-named
    // child (`../RuffleTrace/core/src/display_object/container.rs:841-869`, "If multiple
    // children with the same name exist, the one that occurs first in the render list wins",
    // the render list being depth-ordered), and a placement with no name has no path that
    // reaches it at all, so it must not overwrite its parent's own key. leo56's container 234
    // authors several placements named `a` (depths 5, 8 and 45), and last-writer-wins on one
    // shared key hid which of them the duel was reading.
    // The widened key appends the placement depth, which is unique among siblings, so every
    // placed instance answers its own scalars and the two engines' surfaces stay aligned.
    QHash<QString, double> collapsedDepth;
    QHash<QString, QString> collapsedWinner;
    for (const auto &key : instanceKeys) {
        const auto instance = avm1TimelineInstances.value(key);
        if (!instance || !avmTruthy(instance->get("__timelinePlaced")) ||
            avmString(instance->get("__timelineInstanceHandle")).isEmpty())
            continue;
        const auto path = avmString(instance->get("__timelineTargetPath"));
        const auto depth = key.section(QLatin1Char('/'), -1).section(QLatin1Char(':'), 0, 0).toDouble();
        if (!collapsedWinner.contains(path) || depth < collapsedDepth.value(path)) {
            collapsedDepth.insert(path, depth);
            collapsedWinner.insert(path, key);
        }
    }
    // The per-instance FIELD set is the reference worker's canon set rather than every property
    // the AVM object carries: the reference answers the transform/display fields for every placed
    // node and the playhead pair (`currentFrame`, `playing`) ONLY for movie clips — a shape or
    // text has no playhead (`movie_clip.rs` carries it, the graphic variants do not) — and it
    // never answers `name`, whose authored identity the widened key already carries. Script
    // `width`/`height` fall back to the ACTIVE timeline frame bounds, the same
    // `characterBounds(characterId, currentFrame-1)` read the `_width` built-in uses, because a
    // clip whose frame-0 bounds are empty carries no cached property yet (leo56's `ausg`, `bl`
    // and `display` answered nothing there while the reference answers their frame bounds).
    const auto insertInstanceScalars = [this, &result](const QString &prefix,
                                                       const QJsonObject &state) {
        static const QStringList displayFields = {
            QStringLiteral("alpha"), QStringLiteral("characterId"),
            QStringLiteral("visible"), QStringLiteral("x"), QStringLiteral("y"),
            QStringLiteral("scaleX"), QStringLiteral("scaleY"), QStringLiteral("rotation"),
            QStringLiteral("childCount")};
        for (int childIndex = 0; childIndex < 16; ++childIndex) {
            const auto atField = QStringLiteral("childAt%1").arg(childIndex);
            if (state.contains(atField))
                result.insert(prefix + atField, state.value(atField));
        }
        for (const auto &field : displayFields) {
            if (!state.contains(field))
                continue;
            // The reference's display-object transform lives in integer Twips, so its debug
            // walk answers a twip-grid position even when the AVM side set a float (leo56's
            // `bl.x` 316.84999999999997 against the reference's 316.85, `@13.x` 146.95000000000002
            // against 146.95); snap the pair to the grid at the emission. The scale/rotation
            // triple instead decomposes the node's LOCAL matrix while x/y stay global, so a
            // chain of distinct per-level scales answers each level's own placement scale
            // (leo56's `a#45.@1` scale 1.0 against the accumulated 1.16595458984375 = 76417/65536).
            const auto localKey = [](const QString &field) {
                if (field == QStringLiteral("scaleX"))
                    return QStringLiteral("__timelineLocalScaleX");
                if (field == QStringLiteral("scaleY"))
                    return QStringLiteral("__timelineLocalScaleY");
                if (field == QStringLiteral("rotation"))
                    return QStringLiteral("__timelineLocalRotation");
                return QString();
            };
            // The reference's debug walk answers `local_to_global_matrix().tx/ty`,
            // which the refresh composes from the live display chain; the stored
            // property only records where the placement pass left the instance, so
            // a script that moved the parent after that pass still has to re-derive
            // where its children sit.
            const auto globalKey = [](const QString &field) {
                if (field == QStringLiteral("x"))
                    return QStringLiteral("__timelineDebugX");
                if (field == QStringLiteral("y"))
                    return QStringLiteral("__timelineDebugY");
                return QString();
            };
            const auto value = state.value(field);
            const auto localName = localKey(field);
            const auto globalName = globalKey(field);
            if (!globalName.isEmpty() && state.contains(globalName) &&
                state.value(globalName).type() == QJsonValue::Double)
                result.insert(prefix + field,
                              std::llround(state.value(globalName).toDouble() * 20.) / 20.);
            else if ((field == QStringLiteral("x") || field == QStringLiteral("y")) &&
                     value.type() == QJsonValue::Double)
                result.insert(prefix + field, std::llround(value.toDouble() * 20.) / 20.);
            else if (!localName.isEmpty() && state.contains(localName) &&
                     state.value(localName).type() == QJsonValue::Double)
                result.insert(prefix + field, state.value(localName));
            else
                result.insert(prefix + field, value);
        }
        // The placement's OWN color transform, mirroring the reference worker's
        // `node.base().color_transform()` pair: the multipliers are the Fixed8 256ths the
        // tag carries and the addends are raw signed units, so a fixture can assert where
        // a tint's authored mul/add actually lives instead of only that the movie loads.
        static const QList<std::pair<QString, QString>> colorFields = {
            {QStringLiteral("colorMul.r"), QStringLiteral("__timelineColorMulR")},
            {QStringLiteral("colorMul.g"), QStringLiteral("__timelineColorMulG")},
            {QStringLiteral("colorMul.b"), QStringLiteral("__timelineColorMulB")},
            {QStringLiteral("colorAdd.r"), QStringLiteral("__timelineColorAddR")},
            {QStringLiteral("colorAdd.g"), QStringLiteral("__timelineColorAddG")},
            {QStringLiteral("colorAdd.b"), QStringLiteral("__timelineColorAddB")}};
        for (const auto &[field, internal] : colorFields)
            result.insert(prefix + field,
                          state.contains(internal) ? state.value(internal)
                                                   : QJsonValue(field.startsWith(QStringLiteral("colorMul")) ? 1.
                                                                                                           : 0.));
        const auto characterId = state.value(QStringLiteral("characterId")).toDouble();
        const auto currentFrame = state.contains(QStringLiteral("currentFrame"))
                                      ? state.value(QStringLiteral("currentFrame")).toDouble()
                                      : 1.;
        QRectF bounds;
        if (movie && characterId > 0. && currentFrame >= 1.)
            bounds = movie->characterBounds(
                uint16_t(std::clamp(characterId, 1., 65535.)),
                uint64_t(std::clamp(currentFrame - 1., 0., double(UINT32_MAX))));
        // The bounds pair belongs to EVERY placed instance on the surface, the reference worker's
        // `node.bounds(BoundsMode::Script)` rule: an instance whose active frame carries no
        // visible content answers 0, it does not omit the key — leo56's `ausg`, `bl`, `buch`,
        // `display`, `es` and `grr` answer width/height 0 at their current frames while our
        // static walk came back empty. A cached script property still wins over empty bounds.
        double width = 0.;
        double height = 0.;
        // The live fold from refreshBoundTimeline wins: a container's static
        // character frames can lag its placed children (cf27), while the
        // reference worker always walks the current display list.
        if (state.contains(QStringLiteral("__timelineDebugBoundsWidth")) &&
            state.contains(QStringLiteral("__timelineDebugBoundsHeight"))) {
            width = state.value(QStringLiteral("__timelineDebugBoundsWidth")).toDouble();
            height = state.value(QStringLiteral("__timelineDebugBoundsHeight")).toDouble();
        } else {
            width = bounds.width();
            height = bounds.height();
            if (bounds.isEmpty()) {
                if (state.contains(QStringLiteral("width")))
                    width = state.value(QStringLiteral("width")).toDouble();
                if (state.contains(QStringLiteral("height")))
                    height = state.value(QStringLiteral("height")).toDouble();
            }
        }
        result.insert(prefix + QStringLiteral("width"), width);
        result.insert(prefix + QStringLiteral("height"), height);
        if (movie && movie->sprites.contains(uint16_t(std::clamp(characterId, 0., 65535.)))) {
            const auto entryValue = state.value(QStringLiteral("__avm1ClipFrameEntries"));
            result.insert(prefix + QStringLiteral("frameEntries"),
                          entryValue.type() == QJsonValue::Double ? entryValue.toDouble() : 0.);
            if (state.contains(QStringLiteral("currentFrame")))
                result.insert(prefix + QStringLiteral("currentFrame"),
                              state.value(QStringLiteral("currentFrame")));
            if (state.contains(QStringLiteral("playing"))) {
                const auto playing = state.value(QStringLiteral("playing"));
                result.insert(prefix + QStringLiteral("playing"),
                              playing.type() == QJsonValue::Bool
                                  ? QJsonValue(playing.toBool() ? 1. : 0.)
                                  : playing);
            }
            // A placed DefineSprite IS a movie clip, so the reference answers its load pair
            // for it as well (`core/examples/avm1_debug_worker.rs:361 ("framesLoaded", clip.frames_loaded())`
            // and `:362 ("totalFrames", clip.header_frames())`): rabbitkiller's `Hilfe#54`
            // answers 32/32 and `tafel#1` 10/10. A sprite NSR placed is fully parsed at
            // define time, so its loaded frame count is its declared count.
            const auto spriteFrames = double(movie->sprites.value(uint16_t(std::clamp(characterId, 0., 65535.))).frames.size());
            result.insert(prefix + QStringLiteral("framesLoaded"), spriteFrames);
            result.insert(prefix + QStringLiteral("totalFrames"), spriteFrames);
        }
    };
    // The reference's debug walk starts AT the root display object, so the root answers the
    // same canon field set under `avm1.clip._root.` that every placed instance does — the
    // duel's ruffle-only set (`alpha`, `characterId`, `currentFrame`, `depth`, `height`,
    // `playing`, `rotation`, `scaleX/scaleY`, `visible`, `width/height`, `x/y`) is exactly
    // that, while our side answered only the AVM root's own properties under `avm1.root.`.
    if (avm1Root) {
        const auto rootState = avm1Root->debugScalarState(256);
        const auto rootPrefix = QStringLiteral("avm1.clip._root.");
        // The root answers the canon set with its own defaults where the AVM root never
        // carried the property: an untransformed root is opaque, visible, unscaled and
        // unrotated, and its characterId is 0 — the reference's root display object.
        static const QJsonObject rootDefaults{{QStringLiteral("alpha"), 1.},
                                              {QStringLiteral("characterId"), 0.},
                                              {QStringLiteral("visible"), true},
                                              {QStringLiteral("scaleX"), 1.},
                                              {QStringLiteral("scaleY"), 1.},
                                              {QStringLiteral("rotation"), 0.},
                                              {QStringLiteral("colorMul.r"), 1.},
                                              {QStringLiteral("colorMul.g"), 1.},
                                              {QStringLiteral("colorMul.b"), 1.},
                                              {QStringLiteral("colorAdd.r"), 0.},
                                              {QStringLiteral("colorAdd.g"), 0.},
                                              {QStringLiteral("colorAdd.b"), 0.}};
        for (auto it = rootDefaults.constBegin(); it != rootDefaults.constEnd(); ++it)
            result.insert(rootPrefix + it.key(),
                          rootState.contains(it.key()) ? rootState.value(it.key()) : it.value());
        for (const auto &field : {QStringLiteral("x"), QStringLiteral("y"),
                                  QStringLiteral("width"), QStringLiteral("height")})
            result.insert(rootPrefix + field,
                          rootState.contains(field) ? rootState.value(field) : QJsonValue(0.));
        // The root is a movie clip too, so the reference answers its load pair there
        // (`core/examples/avm1_debug_worker.rs:361 framesLoaded`, `:362 totalFrames`):
        // rabbitkiller's root answers 16/16 while NSR omitted both keys.
        if (movie) {
            result.insert(rootPrefix + QStringLiteral("framesLoaded"), double(movie->timeline.frames.size()));
            result.insert(rootPrefix + QStringLiteral("totalFrames"), double(movie->swf.frames));
        }
        // The placement surface: `childCount` counts the children ON the display list (a
        // placement parsed but never bound keeps `__timelinePlaced` false), and `childAt0`...
        // `childAt15` give each one's character id in render order. That tells a probe whether
        // a loaded level's forward `ActionGotoFrame` (0x81, `docs/avm1-action-catalog.json:1281`)
        // folded the stepped-over frames' placements - the `avm1.clip._level3.width` 40 against
        // the reference's 290 at the goto target 7 of `level-empty-first-frame-demo.swf` - or
        // whether the placement is present while only the bounds stamp lags. Written into the
        // flat session surface, not as object properties: tests/runtime_tests.cpp pins the
        // ActionEnumerate pair over an object's enumerable AVM1 keys.
        if (avm1Root) {
            int placedChildren = 0;
            for (size_t i = 0; i < avm1Root->childCount(); ++i) {
                const auto child = avm1Root->childAt(i);
                if (!child || (child->contains(QStringLiteral("__timelineOwner")) &&
                                !avmTruthy(child->get(QStringLiteral("__timelinePlaced")))))
                    continue;
                if (placedChildren < 16)
                    result.insert(rootPrefix + QStringLiteral("childAt%1").arg(placedChildren),
                                  avmNumber(child->get(QStringLiteral("characterId"))));
                ++placedChildren;
            }
            result.insert(rootPrefix + QStringLiteral("childCount"), double(placedChildren));
        }
        // The root IS a movie clip: the reference answers its playhead pair there.
        if (rootState.contains(QStringLiteral("currentFrame")))
            result.insert(rootPrefix + QStringLiteral("currentFrame"),
                          rootState.value(QStringLiteral("currentFrame")));
        if (rootState.contains(QStringLiteral("playing"))) {
            const auto playing = rootState.value(QStringLiteral("playing"));
            result.insert(rootPrefix + QStringLiteral("playing"),
                          playing.type() == QJsonValue::Bool
                              ? QJsonValue(playing.toBool() ? 1. : 0.)
                              : playing);
        }
        result.insert(rootPrefix + QStringLiteral("depth"), 0.);
    }
    int namedInstanceCount = 0;
    for (const auto &key : instanceKeys) {
        const auto instance = avm1TimelineInstances.value(key);
        // A placement is reportable when it is ON the display list: the reference's debug
        // walk visits the live render list, so an instance its timeline never placed has no
        // name and no path there either.
        if (!instance || !avmTruthy(instance->get("__timelinePlaced")))
            continue;
        // The local scale/rotation triple rides in the property dump, so the cap has to
        // cover the instance's whole internal `__timeline*` set, not just the canon fields.
        // 128 instances cut MRS's depth-309 `Mort` clip out of the probe surface while the
        // reference's scalar-bounded walk still reported it. The widened `path#depth` key
        // emits roughly two dozen fields per placement, and the reference allows 8192
        // scalars, so let up to 512 placements through here; the field cap below still
        // bounds each instance's own property set.
        if (namedInstanceCount++ >= 512)
            break;
        const auto path = avmString(instance->get("__timelineTargetPath"));
        const auto uniquePath = avmString(instance->get("__timelineUniquePath"));
        const auto depthField = key.section(QLatin1Char('/'), -1).section(QLatin1Char(':'), 0, 0);
        const auto state = instance->debugScalarState(256);
        const auto uniquePrefix = QStringLiteral("avm1.clip.") +
                                  (uniquePath.isEmpty() ? path + QLatin1Char('#') + depthField
                                                        : uniquePath) + QLatin1Char('.');
        insertInstanceScalars(uniquePrefix, state);
        result.insert(uniquePrefix + QStringLiteral("depth"), depthField.toDouble());
        if (collapsedWinner.value(path) == key) {
            const auto scalarPrefix = QStringLiteral("avm1.clip.") +
                                      (path.isEmpty() ? key : path) + QLatin1Char('.');
            insertInstanceScalars(scalarPrefix, state);
            result.insert(scalarPrefix + QStringLiteral("depth"), depthField.toDouble());
        }
    }
    // Runtime-created display objects (AVM1 CloneSprite / duplicateMovieClip) answer
    // the same canon fields on both engines: the reference's debug walk visits the LIVE
    // render list, where a duplicate is a real display object with its own playhead, so
    // a duel reading the moving `body1#16385.currentFrame` of SnakeMania's cloned snake
    // segments finds nothing on our side while the loop above only sees authored
    // `__timelinePlaced` bindings. Walk the AVM child lists under the same grammar the
    // reference worker emits (`name#depth` unique keys, plain `name` collapsed keys, and
    // `@depth` for nameless nodes) and answer both surfaces for every runtime node.
    std::function<void(const AvmObjectPtr &, const QString &, const QString &, unsigned)>
        emitRuntimeTree;
    emitRuntimeTree = [&](const AvmObjectPtr &parent, const QString &uniquePath,
                          const QString &path, unsigned level) {
        if (!parent || level >= 12)
            return;
        for (size_t i = 0; i < parent->childCount(); ++i) {
            const auto child = parent->childAt(i);
            if (!child)
                continue;
            const auto runtime = avmTruthy(child->get(QStringLiteral("__runtimeCreatedDisplayObject")));
            const auto name = avmString(child->get(QStringLiteral("name")));
            const auto depthValue = avmNumber(child->get(QStringLiteral("__timelineDepth")));
            const auto depthText = QString::number(qint64(depthValue));
            const auto segment = name.isEmpty()
                ? QStringLiteral("@") + depthText
                : name + QLatin1Char('#') + depthText;
            const auto childUniquePath = uniquePath + QLatin1Char('.') + segment;
            const auto childPath = name.isEmpty()
                ? path
                : (path.isEmpty() ? name : path + QLatin1Char('.') + name);
            // Descend through authored placements too - a runtime clone hangs off
            // one (SnakeMania's `body1` sits under the placed `snake#1`) - but do
            // not re-emit them: the `__timelinePlaced` loop above already answers
            // those with the collapsed-winner rule. For the recursion path, the
            // stored authored grammar wins where it exists.
            if (!runtime) {
                const auto storedUnique = avmString(child->get(QStringLiteral("__timelineUniquePath")));
                const auto storedPath = avmString(child->get(QStringLiteral("__timelineTargetPath")));
                emitRuntimeTree(child,
                                storedUnique.isEmpty() ? childUniquePath : storedUnique,
                                storedPath.isEmpty() ? childPath : storedPath,
                                level + 1);
                continue;
            }
            const auto state = child->debugScalarState(256);
            const auto uniquePrefix = QStringLiteral("avm1.clip.") + childUniquePath + QLatin1Char('.');
            insertInstanceScalars(uniquePrefix, state);
            result.insert(uniquePrefix + QStringLiteral("depth"), depthValue);
            if (!childPath.isEmpty()) {
                const auto collapsedPrefix = QStringLiteral("avm1.clip.") + childPath + QLatin1Char('.');
                insertInstanceScalars(collapsedPrefix, state);
                result.insert(collapsedPrefix + QStringLiteral("depth"), depthValue);
            }
            emitRuntimeTree(child, childUniquePath, childPath, level + 1);
        }
    };
    if (avm1Root)
        emitRuntimeTree(avm1Root, QStringLiteral("_root"), QStringLiteral("_root"), 0);
    if (movie && movie->swf.fps > 0.)
        result.insert(QStringLiteral("avm1.player.frame_rate"), double(movie->swf.fps));
    // The parsed shape style TABLE, the reference worker's one-time scan of the tag stream:
    // the tessellated layers have already folded the stops into vertices, so the table is the
    // only place the authored style matrix, spread, interpolation and stop ratios survive,
    // and a gradient fixture asserts them there.
    if (movie) {
        for (auto it = movie->shapes.cbegin(); it != movie->shapes.cend(); ++it) {
            const auto shapeKey = QStringLiteral("avm1.shape.") + QString::number(it.key());
            result.insert(shapeKey + QStringLiteral(".fillCount"), double(it->fillStyles.size()));
            for (qsizetype style = 0; style < it->fillStyles.size() && style < kMaxShapeFillStyles; ++style) {
                const auto &fill = it->fillStyles.at(style);
                const auto fillKey = shapeKey + QStringLiteral(".fill") + QString::number(style);
                result.insert(fillKey + QStringLiteral(".type"), double(fill.style));
                if (fill.style == 0) {
                    const auto color = fill.brush.color();
                    result.insert(fillKey + QStringLiteral(".solid.r"), double(color.red()));
                    result.insert(fillKey + QStringLiteral(".solid.g"), double(color.green()));
                    result.insert(fillKey + QStringLiteral(".solid.b"), double(color.blue()));
                    result.insert(fillKey + QStringLiteral(".solid.a"), double(color.alpha()));
                    continue;
                }
                if (fill.style == 4) {
                    result.insert(fillKey + QStringLiteral(".bitmap"), double(fill.bitmap));
                    result.insert(fillKey + QStringLiteral(".smoothed"), fill.smoothed ? 1. : 0.);
                    result.insert(fillKey + QStringLiteral(".repeating"), fill.repeating ? 1. : 0.);
                    continue;
                }
                result.insert(fillKey + QStringLiteral(".matrix.a"), fill.styleMatrix.m11());
                result.insert(fillKey + QStringLiteral(".matrix.b"), fill.styleMatrix.m12());
                result.insert(fillKey + QStringLiteral(".matrix.c"), fill.styleMatrix.m21());
                result.insert(fillKey + QStringLiteral(".matrix.d"), fill.styleMatrix.m22());
                result.insert(fillKey + QStringLiteral(".matrix.tx"), fill.styleMatrix.dx());
                result.insert(fillKey + QStringLiteral(".matrix.ty"), fill.styleMatrix.dy());
                result.insert(fillKey + QStringLiteral(".spread"), double(fill.spread));
                result.insert(fillKey + QStringLiteral(".interpolation"), double(fill.interpolation));
                result.insert(fillKey + QStringLiteral(".stopCount"), double(fill.stops.size()));
                for (qsizetype stop = 0; stop < fill.stops.size() && stop < kMaxShapeGradientStops; ++stop) {
                    const auto &record = fill.stops.at(stop);
                    const auto stopKey = fillKey + QStringLiteral(".stop") + QString::number(stop);
                    result.insert(stopKey + QStringLiteral(".ratio"), double(record.ratio));
                    result.insert(stopKey + QStringLiteral(".r"), double(record.color.red()));
                    result.insert(stopKey + QStringLiteral(".g"), double(record.color.green()));
                    result.insert(stopKey + QStringLiteral(".b"), double(record.color.blue()));
                    result.insert(stopKey + QStringLiteral(".a"), double(record.color.alpha()));
                }
            }
        }
    }
    for (size_t i = 0; i < avm2Runtimes.size(); ++i) {
        const auto state = avm2Runtimes[i]->debugScalarState();
        for (auto it = state.begin(); it != state.end(); ++it)
            result.insert(QString("avm2.%1.%2").arg(i).arg(it.key()), it.value());
    }
    return result;
}
std::vector<SoundEvent> Session::takeSoundEvents() {
    std::vector<SoundEvent> events = std::move(timelineSoundEvents);
    timelineSoundEvents.clear();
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
void Session::updateAvm1DraggedObject() {
    if (!avm1DraggedObject || !hasPointerStagePosition)
        return;
    auto x = pointerStagePosition.x() + dragOffset.x();
    auto y = pointerStagePosition.y() + dragOffset.y();
    if (dragConstrained) {
        x = std::clamp(x, dragBounds.left(), dragBounds.right());
        y = std::clamp(y, dragBounds.top(), dragBounds.bottom());
    }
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
    if (qEnvironmentVariableIsSet("NSR_TRACE_INPUT"))
        Logger::global().scoped("avm1.drag").debug(
            "moved target=" +
            avmString(avm1DraggedObject->get("__timelineTargetPath")).toStdString() +
            " pointer=" + std::to_string(pointerStagePosition.x()) + "," +
            std::to_string(pointerStagePosition.y()) + " position=" +
            std::to_string(x) + "," + std::to_string(y));
}

// A removed instance drops its WHOLE subtree: the reference's RemoveObject2 takes the node and
// everything attached under it off the display list, and the refresh never walks into an unplaced
// child, so a stale-placed grandchild would keep answering on the debug surface long after its
// parent left the stage (leo56's `b` removed at instance1 frame 40 left `b#1.@1` reporting for
// hundreds of ticks -- 60 nsr-only keys at d70).
static void unplaceTimelineNode(const AvmObjectPtr &node) {
    node->set("__timelinePlaced", false);
    node->setOnStage(false);
}

static void unplaceTimelineSubtree(const AvmObjectPtr &node) {
    std::vector<AvmObjectPtr> removedSubtree{node};
    while (!removedSubtree.empty()) {
        const auto current = removedSubtree.back();
        removedSubtree.pop_back();
        for (size_t i = 0; i < current->childCount() && removedSubtree.size() < 4096; ++i) {
            const auto grand = current->childAt(i);
            if (grand)
                removedSubtree.push_back(grand);
        }
        unplaceTimelineNode(current);
    }
}

// Depth of an instance key's own segment (`depth:name#depth` or `@depth`), matching the
// split `timelineDepthRemovedOnFrame` reads.
static int instanceKeyDepth(const QString &instanceKey)
{
    const auto slash = instanceKey.lastIndexOf('/');
    const auto segment = slash >= 0 ? instanceKey.mid(slash + 1) : instanceKey;
    const auto colon = segment.indexOf(':');
    return colon > 0 ? segment.left(colon).toInt() : -1;
}

/**
 * @brief Take an authored RemoveObject/RemoveObject2 subtree off the display list and
 * remember that its root was explicitly removed.
 *
 * A later placement of the same object is a re-instantiation, so its frame-1 entry must
 * be drained at the end of the seeking action sequence even when that sequence came
 * from a button event rather than a timeline DoAction. A child that merely appears in
 * a seeked frame without ever being removed stays on the old rule: button-driven
 * navigation does not run descendant frame entries (the room-manager nav fixture).
 */
static void unplaceRemovedTimelineSubtree(const AvmObjectPtr &node, bool traced,
                                          unsigned &displayRecords,
                                          const QString &clipPath, uint16_t clipId,
                                          uint64_t frameIndex, const QString &instanceKey) {
    if (!node)
        return;
    // The ported reference remove records (movie_clip.rs:4558 prints the addressed
    // depth, :4570 the instance it took off the list, path/id/name included).
    logAvm1DisplayRemove(traced, displayRecords, clipPath, clipId, frameIndex,
                         instanceKeyDepth(instanceKey),
                         avmString(node->get("__timelineTargetPath")),
                         uint16_t(std::clamp(avmNumber(node->get("characterId")), 0., 65535.)),
                         [&node] {
                             const auto name = avmString(node->get("__timelineInstanceName"));
                             return name.isEmpty()
                                        ? avmString(node->get("__timelineInstanceHandle"))
                                        : name;
                         }());
    node->set(QStringLiteral("__timelineRemovedByTag"), true);
    node->set(QStringLiteral("__timelineGotoFoldedPlacement"), false);
    unplaceTimelineSubtree(node);
}

// Only an authored RemoveObject/RemoveObject2 may cascade the unplace: a placement that is merely
// absent from the parent's current-frame map (a seeked re-placement, a stale refresh frame) is a
// transient the pre-existing node-only sweep already survives, and cascading it would reset the
// playheads of descendants that are about to be re-placed (cf10's seeked `m` cascading onto `c`).
// The parser records the depth each remove tag addressed per frame, so the refresh can tell an
// explicit removal from "never placed / carried away".
static bool timelineDepthRemovedOnFrame(const Timeline *timeline, size_t frameIndex,
                                        const QString &instanceKey) {
    if (!timeline || instanceKey.isEmpty())
        return false;
    const auto slash = instanceKey.lastIndexOf('/');
    const auto segment = slash >= 0 ? instanceKey.mid(slash + 1) : instanceKey;
    const auto colon = segment.indexOf(':');
    if (colon <= 0)
        return false;
    const auto removed = timeline->removedDepths.constFind(uint64_t(frameIndex));
    return removed != timeline->removedDepths.cend() &&
           removed.value().contains(uint16_t(segment.left(colon).toInt()));
}

/**
 * @brief Whether an authored RemoveObject cleared this depth before its current placement.
 *
 * An action-driven seek jumps straight to the destination frame's placement map, so it
 * never applies the intermediate RemoveObject2/PlaceObject2 tags one by one. The reference
 * does: a depth whose LAST event before the current placement was a removal is a fresh
 * instantiation, and that new clip's frame-1 entry joins the running action queue. A depth
 * whose last event was an ordinary PlaceObject (the room-manager fixture's `rope` replacing
 * a static shape at depth 0) only swaps static art in the reference and runs no entry.
 * Walking back from the placement's birth stops at the first placement/removal for the
 * depth, so a distant old removal cannot make a later ordinary replacement look fresh.
 */
static bool timelineDepthRemovedBeforePlacement(const Timeline *timeline, uint16_t depth,
                                                uint64_t placementBirth) {
    if (!timeline || depth == 0 || placementBirth == 0)
        return false;
    for (uint64_t frame = placementBirth; frame > 0; --frame) {
        const auto earlier = frame - 1;
        const auto removed = timeline->removedDepths.constFind(earlier);
        if (removed != timeline->removedDepths.cend() && removed.value().contains(depth))
            return true;
        if (earlier < timeline->frames.size() &&
            timeline->frames[size_t(earlier)].constFind(depth) !=
                timeline->frames[size_t(earlier)].cend())
            return false;
    }
    return false;
}

/**
 * @brief Whether a timeline clip still has a live placement chain to its root.
 *
 * A root goto can drop an ancestor's placement while the child objects are reused for a later
 * re-place. Those descendants keep their local `placed` flag, so a local check is not enough:
 * the reference removes the whole subtree from the display list and does not run its frame
 * actions while detached. Dynamic objects without a parent chain are left alone.
 */
static bool timelineClipReachableFromRoot(const AvmObjectPtr &clip, const AvmObjectPtr &root) {
    QSet<const AvmObject *> visited;
    auto current = clip;
    while (current && current != root) {
        if (visited.contains(current.get()))
            return false;
        visited.insert(current.get());
        if (current->contains(QStringLiteral("__timelineOwner")) &&
            !avmTruthy(current->get(QStringLiteral("__timelinePlaced"))))
            return false;
        const auto parentValue = current->get(QStringLiteral("parent"));
        const auto parent = std::get_if<AvmObjectPtr>(&parentValue);
        if (!parent)
            return true;
        current = *parent;
    }
    return current == root;
}

/**
 * @brief Decide whether a timeline seek can reuse its bound display list.
 *
 * Equivalent authored frames install the same placements, so rebuilding their display
 * list cannot change the visible tree. Variable-bound text is excluded because its
 * rendered string lives in the bind-time override and can change between frames; clip
 * actions and removal history are excluded by `timelineFramesBindEquivalent` itself.
 */
bool Session::timelineGotoBindEquivalent(const Timeline &timeline, uint64_t fromFrame,
                                         uint64_t toFrame) const {
    if (!movie || fromFrame == toFrame ||
        qEnvironmentVariableIsSet("NSR_DISABLE_TIMELINE_BIND_SKIP") ||
        !timelineFramesBindEquivalent(timeline, size_t(fromFrame), size_t(toFrame)))
        return false;
    const auto hasDynamicText = [this](const Frame &frame) {
        for (auto it = frame.cbegin(); it != frame.cend(); ++it)
            if (movie->editableTextVariables.contains(it.value().id))
                return true;
        return false;
    };
    return !hasDynamicText(timeline.frames[size_t(fromFrame)]) &&
           !hasDynamicText(timeline.frames[size_t(toFrame)]);
}

void Session::refreshBoundTimeline(uint64_t frame, bool executeFrameScripts,
                                   const AvmObjectPtr &onlySubtree, bool advanceChildren,
                                   bool queueFrameScripts, uint64_t foldFromFrame) {
    if (!movie)
        return;
    // A script-free re-ask of a frame whose bindings already are bound: the playhead stayed put,
    // so the bound list the previous fold produced is still exact and folding the whole timeline again
    // only costs. Equivalent frames (the existing goto rule) also reuse the list. The POINTER is part
    // of the key because hover repaints a button's Over/Out children on the SAME frame with no frame
    // script (`runtime` gate: `A button kept its Over-state child bounds after the pointer left it`).
    const bool quietRebind = !executeFrameScripts && !queueFrameScripts && !onlySubtree &&
                           foldFromFrame == UINT64_MAX;
    const bool pointerSame = pointerPressed == quietRefreshPointerPressed &&
                           pointerButtonTarget == quietRefreshPointerButtonTarget &&
                           hasPointerStagePosition == quietRefreshHasPointerStagePosition &&
                           (!hasPointerStagePosition || pointerStagePosition == quietRefreshPointerStagePosition);
    if (quietRebind && lastQuietRefreshFrame != UINT64_MAX && pointerSame &&
        advanceChildren == quietRefreshAdvancedChildren &&
        (lastQuietRefreshFrame == frame ||
         timelineGotoBindEquivalent(movie->timeline, lastQuietRefreshFrame, frame))) {
        return;
    }
    lastQuietRefreshFrame = quietRebind ? frame : UINT64_MAX;
    quietRefreshAdvancedChildren = advanceChildren;
    quietRefreshPointerPressed = pointerPressed;
    quietRefreshPointerButtonTarget = pointerButtonTarget;
    quietRefreshHasPointerStagePosition = hasPointerStagePosition;
    quietRefreshPointerStagePosition = pointerStagePosition;
    const auto foldTimelineOwner = onlySubtree ? onlySubtree : avm1Root;
    const auto keepGotoFoldedPlacement = [](const AvmObjectPtr &child,
                                            const Timeline *timeline,
                                            size_t frameIndex,
                                            const QString &instanceKey) {
        return child && avmTruthy(child->get(QStringLiteral("__timelineGotoFoldedPlacement"))) &&
               !timelineDepthRemovedOnFrame(timeline, frameIndex, instanceKey);
    };
    // A frame script drained later in this refresh can rewrite the transform
    // properties of a placement the walk already passed (SnakeMania moves its
    // eggs and head every frame inside the `game` container), so the override
    // matrices inserted while walking carry the pre-script values while the
    // reference composites the end-of-frame ones. Record each props-based
    // override with the base/parent matrices the walk used and rebuild it
    // after the final drain below.
    struct PropDrivenOverride {
        AvmObjectPtr instance;
        QTransform base;
        QTransform parent;
        double alpha = 1.;
        bool visible = true;
        QString instanceKey;
    };
    QVector<PropDrivenOverride> propDrivenOverrides;
    // The reference keeps ONE authoritative display matrix per node in fixed16
    // (`syncDisplayMatrixCache` recomposes it at every script write), and the
    // bounds chain above already decomposes that cache for the debug pair.
    // Script-driven render overrides must come from the same source: the
    // float-mirrored properties drift (a written scale answers 1.000030517578125
    // = 65538/65536 against the reference's exact 1.0) and the pair is
    // PARENT-relative integer Twips, exactly the local override the draw pass
    // concatenates with the parent CTM.
    const auto cacheMatrix = [](const AvmObjectPtr &instance)
        -> std::optional<QTransform> {
        if (!instance || !instance->contains(QStringLiteral("__matrixA")))
            return std::nullopt;
        const auto raw = [&instance](const QString &name) {
            return avmNumber(instance->get(name));
        };
        return QTransform(DisplayMatrix::fromRawFixed16(std::int32_t(raw(
                            QStringLiteral("__matrixA")))),
                          DisplayMatrix::fromRawFixed16(std::int32_t(raw(
                            QStringLiteral("__matrixB")))),
                          DisplayMatrix::fromRawFixed16(std::int32_t(raw(
                            QStringLiteral("__matrixC")))),
                          DisplayMatrix::fromRawFixed16(std::int32_t(raw(
                            QStringLiteral("__matrixD")))),
                          raw(QStringLiteral("__matrixTx")) / 65536. / 20.,
                          raw(QStringLiteral("__matrixTy")) / 65536. / 20.);
    };
    // A runtime-created clone's authored SUBTREE (the sprite placements inside
    // the duplicated character) has no AVM child objects the refresh can bind,
    // so its playhead is published as render overrides keyed under the clone's
    // unique render-path prefix (`runtime:characterId:depth`, the prefix the
    // collect pass writes into RuntimeRenderItem::renderPath). Age counts from
    // THIS creation: a fresh `cloneSprite` registers a fresh clip in the
    // reference's execution list, which starts its walk at frame 1 (SnakeMania
    // duplicates its body clip every frame and each duplicate's segment
    // restarts), and the subtree advances on the PLAYER clock because the
    // reference's clip_exec_list runs every registered clip's `run_frame_avm1`
    // once per enter_frame regardless of the stage's own
    // clock (../RuffleTrace/core/src/avm1/runtime.rs:510-524 gates only on the
    // clip's own `playing`, so a clip parked by its one-frame Stop still runs).
    const auto publishRuntimeSubtreePlayhead = [&](const AvmObjectPtr &clone) {
        if (!avmTruthy(clone->get(QStringLiteral("__timelineDynamicClone"))))
            return;
        const auto characterId = uint16_t(std::clamp(
            avmNumber(clone->get(QStringLiteral("characterId"))), 0., 65535.));
        if (!characterId)
            return;
        const auto sprite = movie->sprites.constFind(characterId);
        if (sprite == movie->sprites.cend() || sprite->frames.empty())
            return;
        const auto total = sprite->frames.size();
        const auto current = std::clamp(avmNumber(clone->get("currentFrame")), 1., double(total));
        const auto birthSequence =
            avmNumber(clone->get(QStringLiteral("__runtimeSubtreeSequence")));
        const auto subtreeAge = uint64_t(std::max(
            0., double(simulationFrameSequence) - birthSequence));
        const auto runtimePrefix = QStringLiteral("runtime:%1:%2")
                                       .arg(characterId)
                                       .arg(qint64(avmNumber(clone->get(
                                           QStringLiteral("__timelineDepth")))));
        const auto &placements = sprite->frames.at(size_t(uint64_t(current - 1.) % total));
        for (auto placementIt = placements.cbegin();
             placementIt != placements.cend(); ++placementIt) {
            TimelineRenderOverride subtreeOverride;
            subtreeOverride.frame = subtreeAge;
            timelineFrameOverrides.insert(
                timelineInstanceKey(runtimePrefix, placementIt.key(), placementIt.value()),
                subtreeOverride);
        }
    };
    struct RefreshProfile {
        SessionExecutionMetrics *metrics = nullptr;
        bool subtree = false;
        std::chrono::steady_clock::time_point start;
        ~RefreshProfile() {
            if (!metrics)
                return;
            const auto elapsed = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                              std::chrono::steady_clock::now() - start).count());
            metrics->timelineRefreshNanoseconds += uint64_t(elapsed);
            ++metrics->timelineRefreshCalls;
            if (subtree)
                metrics->subtreeTimelineRefreshNanoseconds += elapsed;
            else
                metrics->fullTimelineRefreshNanoseconds += elapsed;
        }
    } refreshProfile{metrics.enabled ? &metrics : nullptr, bool(onlySubtree),
                     metrics.enabled ? std::chrono::steady_clock::now()
                                     : std::chrono::steady_clock::time_point{}};
    auto rootObject = avm1Root;
    if (!avm2Runtimes.empty()) {
        const auto rootValue = avm2Runtimes.front()->globalProperty("root");
        const auto root = std::get_if<AvmObjectPtr>(&rootValue);
        rootObject = root ? *root : AvmObjectPtr{};
    }
    if (!rootObject)
        return;
    struct RegularFrameEntry
    {
        AvmObjectPtr clip;
        uint32_t frameIndex = 0;
        /// The instantiation sequence of the clip whose tag scan queued this
        /// entry. A child placed in the same frame uses its parent's sequence so
        /// it follows the parent's entry but still precedes older clips.
        uint64_t sequence = 0;
        uint64_t order = 0;
        bool childEntry = false;
    };
    QVector<RegularFrameEntry> regularFrameEntries;
    uint64_t regularFrameEntryOrder = 0;
    // A regular player frame binds every clip first and queues their frame entries
    // on the shared action FIFO. Run existing entries after the bind in the
    // reference's prepend-on-instantiation order: a self-goto inside one of them
    // then appends its destination behind clips instantiated later. Running them
    // inline lets the first visited subtree drain its gotos before a newer
    // sibling's entry (leo56 step 72's `a` chain before `made.wurm`).
    const bool collectRegularFrameEntries = !onlySubtree && executeFrameScripts &&
        advanceChildren && !queueFrameScripts && avm2Runtimes.empty() &&
        avm1ActionExecutionDepth == 0 && frame > 0;
    QSet<const AvmObject *> ancestors;
    if (onlySubtree) {
        auto current = onlySubtree;
        while (current && current != rootObject) {
            ancestors.insert(current.get());
            const auto parentValue = current->get(QStringLiteral("parent"));
            const auto parent = std::get_if<AvmObjectPtr>(&parentValue);
            current = parent ? *parent : AvmObjectPtr{};
        }
        if (qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE_SUBTREE"))
            Logger::global().scoped("session.timeline").debug(
                "subtree walk target=" +
                avmString(onlySubtree->get("__timelineInstanceKey")).toStdString() +
                " ancestors=" + std::to_string(ancestors.size()) +
                (current == rootObject ? " reached-root" : " detached"));
        if (current != rootObject)
            return;
        // The stage itself is on the path to the subtree, so keep it as an
        // ancestor: a navigation refresh has to descend from the stage through
        // the placement chain that owns the navigated instance, otherwise the
        // destination frame's placement lifetime never reaches the render pass
        // and the display keeps the previous frame's content for one frame.
        ancestors.insert(rootObject.get());
        const auto key = avmString(onlySubtree->get("__timelineInstanceKey"));
        if (!key.isEmpty()) {
            const auto descendantPrefix = key + QLatin1Char('/');
            for (auto it = timelineFrameOverrides.begin();
                 it != timelineFrameOverrides.end();) {
                if (it.key().startsWith(descendantPrefix))
                    it = timelineFrameOverrides.erase(it);
                else
                    ++it;
            }
        }
    } else {
        timelineFrameOverrides.clear();
    }
    const auto frameIndex = [](const Timeline &timeline, uint64_t tick, bool rootTimeline) {
        if (timeline.frames.empty())
            return size_t(0);
        auto index = size_t(tick % timeline.frames.size());
        if (rootTimeline && index == 0 && timeline.frames.front().isEmpty()) {
            const auto populated = std::find_if(
                timeline.frames.cbegin(), timeline.frames.cend(),
                [](const Frame &candidate) { return !candidate.isEmpty(); });
            if (populated != timeline.frames.cend())
                index = size_t(std::distance(timeline.frames.cbegin(), populated));
        }
        return index;
    };
    // Budget shared by every clip visited in one refresh so a traced route
    // cannot flood the log with per-frame binding records.
    unsigned bindingRecords = 0;
    // The ported reference `display_place` gate (logger.rs:137 also answers the
    // env, and the probe's `trace = display on` verb sets the runtime flag).
    unsigned displayRecords = 0;
    const auto displayTraced = avm1TraceDisplayRuntime ||
                               qEnvironmentVariableIsSet("NSR_TRACE_AVM1_DISPLAY");
    // The reference numbers an unnamed instance when it is ADDED, and a clip's frame
    // children are added DURING that clip's instantiation, so the add order is depth-first:
    // leo56's container places sprite 64 at depth 73 and sprite 64's own timeline places
    // button 63 at depth 1, and the reference answers `instance5`/`instance6` back to back
    // while our batched refresh numbered 63 only after the whole sibling sweep (`instance10`).
    // Numbering only — no scripts, no descent — runs at a first placement so nested instances
    // take their add-order numbers before the sweep continues; the descent later finds the
    // handle already set and keeps it.
    // The order is the authored PlaceObject order, NOT the depth order of `Frame`'s QMap:
    // `alcohol&ammo.swf` places depth 44 before depth 42 and the reference answers those
    // unnamed buttons as `instance1`/`instance2` in that tag order. Sorting only this naming
    // walk keeps the display list and frame-script order pinned to depth/sequence semantics.
    const auto authoredPlacementDepths = [](const Frame &placements) {
        QVector<QPair<uint64_t, uint16_t>> ordered;
        ordered.reserve(placements.size());
        for (auto it = placements.cbegin(); it != placements.cend(); ++it)
            ordered.push_back(qMakePair(it.value().authoredOrder, it.key()));
        std::sort(ordered.begin(), ordered.end(),
                  [](const QPair<uint64_t, uint16_t> &left,
                     const QPair<uint64_t, uint16_t> &right) {
                      if (left.first != right.first)
                          return left.first < right.first;
                      return left.second < right.second;
                  });
        return ordered;
    };
    std::function<void(const AvmObjectPtr &, uint64_t, unsigned)> numberPlacedSubtree;
    numberPlacedSubtree = [&](const AvmObjectPtr &instance, uint64_t localTick, unsigned depth) {
        if (!instance || depth > 16)
            return;
        const auto ownerId = uint16_t(std::clamp(avmNumber(instance->get("characterId")), 0., 65535.));
        const Timeline *timeline = nullptr;
        if (ownerId == 0)
            timeline = &movie->timeline;
        else if (const auto sprite = movie->sprites.constFind(ownerId);
                 sprite != movie->sprites.cend())
            timeline = &*sprite;
        if (!timeline || timeline->frames.empty())
            return;
        const auto parentPath = avmString(instance->get("__timelineInstanceKey"));
        if (parentPath.isEmpty())
            return;
        const auto &placements = timeline->frames[frameIndex(*timeline, localTick, ownerId == 0)];
        const auto orderedDepths = authoredPlacementDepths(placements);
        for (const auto &entry : orderedDepths) {
            const auto placementIt = placements.constFind(entry.second);
            if (placementIt == placements.cend())
                continue;
            const auto placementDepth = placementIt.key();
            const auto &placement = placementIt.value();
            const auto key = timelineInstanceKey(parentPath, placementDepth, placement);
            const auto child = avm1TimelineInstances.value(key);
            if (!child)
                continue;
            if (avmString(child->get("__timelineInstanceName")).isEmpty() &&
                avmString(child->get("__timelineInstanceHandle")).isEmpty() &&
                (movie->sprites.contains(placement.id) || movie->buttonRecords.contains(placement.id)))
                child->set("__timelineInstanceHandle",
                           QStringLiteral("instance%1").arg(avm1InstanceCounter++));
            const auto childTick = avmTruthy(child->get("__timelinePlayheadStarted"))
                                       ? localTick
                                       : uint64_t(std::max(0., avmNumber(child->get("currentFrame")) - 1.));
            numberPlacedSubtree(child, childTick, depth + 1);
        }
    };
    std::function<void(const AvmObjectPtr &, const QTransform &, uint64_t, uint64_t,
                       unsigned, bool, bool, bool)> refresh;
    refresh = [&](const AvmObjectPtr &parent, const QTransform &parentWorld,
                  uint64_t localTick, uint64_t sessionTick, unsigned depth,
                  bool withinSubtree, bool allowCachedChildren, bool runScripts) {
        if (!parent || depth > 32)
            return;
        if (onlySubtree && !withinSubtree && !ancestors.contains(parent.get())) {
            if (qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE_SUBTREE"))
                Logger::global().scoped("session.timeline").debug(
                    "subtree refresh skipped outside ancestor chain at " +
                    (parent == rootObject ? QStringLiteral("root")
                                          : avmString(parent->get("__timelineInstanceKey")))
                        .toStdString());
            return;
        }
        const auto parentVisible = !parent->contains("visible") || avmTruthy(parent->get("visible"));
        const auto parentPath = parent == rootObject
                                   ? QStringLiteral("root")
                                   : avmString(parent->get("__timelineInstanceKey"));
        const auto parentOwner = parent == rootObject
                                     ? uint16_t(0)
                                     : uint16_t(std::clamp(
                                           avmNumber(parent->get("characterId")), 0., 65535.));
        const Timeline *parentTimeline = nullptr;
        size_t parentFrameIndex = 0;
        if (parentOwner == 0)
            parentTimeline = &movie->timeline;
        else if (const auto sprite = movie->sprites.constFind(parentOwner);
                 sprite != movie->sprites.cend())
            parentTimeline = &*sprite;
        QHash<QString, int> activePlacementDepths;
        if (parentTimeline && !parentTimeline->frames.empty()) {
            parentFrameIndex = frameIndex(*parentTimeline, localTick, parentOwner == 0);
            const auto &placements = parentTimeline->frames[parentFrameIndex];
            activePlacementDepths.reserve(placements.size());
            for (auto it = placements.cbegin(); it != placements.cend(); ++it)
                activePlacementDepths.insert(
                    timelineInstanceKey(parentPath, it.key(), it.value()), it.key());
        }
        bool cachedChildren = false;
        uint64_t cachedChildRevision = 0;
        std::shared_ptr<TimelineParentCache> parentCache;
        QVector<AvmObjectPtr> refreshChildren;
        QVector<AvmObjectPtr> aliasChildren;
        if (allowCachedChildren && !onlySubtree && parent->childCount() > 128 &&
            parentTimeline) {
            parentCache = timelineParentCaches.value(parent.get());
            if (!parentCache || parentCache->parent.lock() != parent ||
                parentCache->childRevision != parent->childListRevision()) {
                parentCache = std::make_shared<TimelineParentCache>();
                parentCache->parent = parent;
                parentCache->childRevision = parent->childListRevision();
                for (size_t i = 0; i < parent->childCount(); ++i) {
                    const auto child = parent->childAt(i);
                    if (!child)
                        continue;
                    parentCache->childOrder.insert(child.get(), i);
                    if (avmTruthy(child->get("__timelineDynamicClone")))
                        parentCache->dynamicClones.push_back(child);
                    else if (child->contains("__timelineOwner") &&
                             !avmString(child->get("__timelineInstanceKey")).isEmpty())
                        parentCache->byInstanceKey.insert(
                            avmString(child->get("__timelineInstanceKey")), child);
                    else
                        parentCache->fallbackChildren.push_back(child);
                    if (avmTruthy(child->get("__timelinePlaced")) &&
                        !avmTruthy(child->get("__timelineDynamicClone")))
                        parentCache->activeChildren.push_back(child);
                }
                timelineParentCaches.insert(parent.get(), parentCache);
            }
            cachedChildRevision = parentCache->childRevision;
            QSet<const AvmObject *> seenChildren;
            QVector<QPair<size_t, AvmObjectPtr>> orderedCandidates;
            const auto addCandidate = [&](const AvmObjectPtr &child) {
                if (!child || seenChildren.contains(child.get()))
                    return;
                seenChildren.insert(child.get());
                orderedCandidates.push_back(
                    {parentCache->childOrder.value(child.get(), parent->childCount()), child});
            };
            bool cacheComplete = true;
            for (auto placement = activePlacementDepths.cbegin();
                 placement != activePlacementDepths.cend(); ++placement) {
                const auto childIt = parentCache->byInstanceKey.constFind(placement.key());
                if (childIt == parentCache->byInstanceKey.cend())
                    continue;
                const auto child = childIt.value().lock();
                const auto childParentValue = child ? child->get("parent") : AvmValue{};
                const auto childParent = std::get_if<AvmObjectPtr>(&childParentValue);
                const auto &activePlacements = parentTimeline->frames[parentFrameIndex];
                const auto activePlacement = activePlacements.constFind(placement.value());
                if (!child || !childParent || *childParent != parent ||
                    activePlacement == activePlacements.cend() ||
                    uint16_t(std::clamp(avmNumber(child->get("characterId")), 0., 65535.)) !=
                        activePlacement->id ||
                    uint16_t(std::clamp(
                        avmNumber(child->get("__timelineOwner")), 0., 65535.)) != parentOwner) {
                    cacheComplete = false;
                    break;
                }
                addCandidate(child);
            }
            if (cacheComplete) {
                for (const auto &weakChild : parentCache->dynamicClones)
                    addCandidate(weakChild.lock());
                for (const auto &weakChild : parentCache->fallbackChildren)
                    addCandidate(weakChild.lock());
                std::sort(orderedCandidates.begin(), orderedCandidates.end(),
                          [](const auto &first, const auto &second) {
                              return first.first < second.first;
                          });
                refreshChildren.reserve(orderedCandidates.size());
                for (const auto &candidate : orderedCandidates)
                    refreshChildren.push_back(candidate.second);
                QSet<const AvmObject *> aliasesSeen;
                const auto addAliasCandidate = [&](const AvmObjectPtr &child) {
                    if (child && !aliasesSeen.contains(child.get())) {
                        aliasesSeen.insert(child.get());
                        aliasChildren.push_back(child);
                    }
                };
                for (const auto &weakChild : parentCache->activeChildren)
                    addAliasCandidate(weakChild.lock());
                for (const auto &weakChild : parentCache->dynamicClones)
                    addAliasCandidate(weakChild.lock());
                for (const auto &weakChild : parentCache->fallbackChildren)
                    addAliasCandidate(weakChild.lock());
                for (const auto &child : refreshChildren)
                    addAliasCandidate(child);
                const auto currentSet = seenChildren;
                for (const auto &weakChild : parentCache->activeChildren) {
                    const auto child = weakChild.lock();
                    if (!child || currentSet.contains(child.get()) ||
                        !child->contains("__timelineOwner"))
                        continue;
                    logTimelineUnplacedBinding(bindingRecords, parentPath, parentOwner,
                                               parentFrameIndex,
                                               avmString(child->get("__timelineInstanceKey")),
                                               avmString(child->get("__timelineInstanceName")),
                                               uint16_t(std::clamp(
                                                   avmNumber(child->get("characterId")), 0., 65535.)));
                    const auto childKey = avmString(child->get("__timelineInstanceKey"));
                    if (timelineDepthRemovedOnFrame(parentTimeline, parentFrameIndex, childKey))
                        unplaceRemovedTimelineSubtree(
                            child, displayTraced, displayRecords, parentPath, parentOwner,
                            parentFrameIndex,
                            avmString(child->get("__timelineInstanceKey")));
                    else if (!keepGotoFoldedPlacement(child, parentTimeline,
                                                      parentFrameIndex, childKey))
                        unplaceTimelineNode(child);
                    child->set("__timelineLastSoundFrame", -1.);
                }
                cachedChildren = true;
            }
        }
        const auto aliasCount = cachedChildren ? size_t(aliasChildren.size())
                                               : parent->childCount();
        const auto aliasAt = [&](size_t index) {
            return cachedChildren ? aliasChildren[int(index)] : parent->childAt(index);
        };
        const auto refreshChildCount = cachedChildren ? size_t(refreshChildren.size())
                                                     : parent->childCount();
        const auto refreshChildAt = [&](size_t index) {
            return cachedChildren ? refreshChildren[int(index)] : parent->childAt(index);
        };
        for (size_t i = 0; i < aliasCount; ++i) {
            const auto child = aliasAt(i);
            if (!child)
                continue;
            if (onlySubtree && !withinSubtree && child != onlySubtree &&
                !ancestors.contains(child.get()))
                continue;
            if (!cachedChildren &&
                !avmTruthy(child->get("__timelineDynamicClone")) &&
                !avmTruthy(child->get("__timelinePlaced")))
                continue;
            const auto name = avmString(child->get("__timelineInstanceName"));
            if (name.isEmpty())
                continue;
            // Only drop the alias itself. A script variable that uses the same
            // name belongs to the clip's scope, not the display list, and the
            // reference keeps it while the placement is rebound.
            const auto alias = parent->get(name);
            if (const auto bound = std::get_if<AvmObjectPtr>(&alias); bound && *bound == child)
                parent->remove(name);
        }
        const auto visitPlacements = [&](const Timeline &timeline, uint16_t owner,
                                         const QString &wantedKey,
                                         const auto &visit) {
            if (timeline.frames.empty())
                return false;
            const auto &placements = timeline.frames[
                frameIndex(timeline, localTick, owner == 0)];
            if (owner == parentOwner && !wantedKey.isEmpty()) {
                const auto depthIt = activePlacementDepths.constFind(wantedKey);
                if (depthIt == activePlacementDepths.cend())
                    return false;
                const auto placementIt = placements.constFind(depthIt.value());
                return placementIt != placements.cend() &&
                       visit(placementIt.key(), placementIt.value());
            }
            for (auto placementIt = placements.cbegin(); placementIt != placements.cend();
                 ++placementIt)
                if (visit(placementIt.key(), placementIt.value()))
                    return true;
            return false;
        };
        // Take `instanceN` handles in the authored PlaceObject order BEFORE the depth-ordered
        // bind sweep. Both engines keep the display list sorted by depth, but the reference
        // instantiates (and therefore names) each object while scanning that frame's tags:
        // `alcohol&ammo.swf` authors depth 44 before depth 42, so its two unnamed buttons are
        // `instance1`/`instance2` in tag order even though NSR's QMap walks 42 first. Pre-
        // numbering only unplaced children keeps frame-script and display-list order untouched;
        // the placement site below sees a handle already set and reuses it.
        struct AuthoredNaming {
            uint64_t order = 0;
            AvmObjectPtr child;
            bool assignHandle = false;
        };
        QVector<AuthoredNaming> authoredNaming;
        QSet<const AvmObject *> authoredNamingSeen;
        for (size_t i = 0; i < refreshChildCount; ++i) {
            const auto child = refreshChildAt(i);
            if (!child || authoredNamingSeen.contains(child.get()))
                continue;
            if (avmTruthy(child->get("__timelineDynamicClone")) ||
                avmTruthy(child->get("__timelinePlaced")))
                continue;
            const auto instanceName = avmString(child->get("__timelineInstanceName"));
            const auto handle = avmString(child->get("__timelineInstanceHandle"));
            const auto id = uint16_t(std::clamp(avmNumber(child->get("characterId")),
                                               0., 65535.));
            if (!handle.isEmpty() && instanceName.isEmpty())
                continue;
            // A NAMED placement carries no number, but its subtree spends numbers while
            // the placement is added -- rabbitkiller's named `schild`/`Hilfe` answer
            // `instance2`...`instance7` for their children BEFORE the root tags behind
            // them take `instance8`/`instance9`, so named clips join this sweep as
            // recursion-only entries (only sprites host placed children).
            if (!instanceName.isEmpty() && !movie->sprites.contains(id))
                continue;
            if (instanceName.isEmpty() && !movie->sprites.contains(id) &&
                !movie->buttonRecords.contains(id))
                continue;
            const auto owner = uint16_t(std::clamp(avmNumber(child->get("__timelineOwner")),
                                                  0., 65535.));
            const Timeline *timeline = nullptr;
            if (owner == 0)
                timeline = &movie->timeline;
            else if (const auto sprite = movie->sprites.constFind(owner);
                     sprite != movie->sprites.cend())
                timeline = &*sprite;
            if (!timeline)
                continue;
            const auto wantedKey = avmString(child->get("__timelineInstanceKey"));
            const auto wantedName = avmString(child->get("__timelineInstanceName"));
            visitPlacements(*timeline, owner, wantedKey,
                            [&](int placementDepth, const Placement &placement) {
                if (placement.id != id ||
                    (!wantedName.isEmpty() && placement.instanceName != wantedName) ||
                    (!wantedKey.isEmpty() &&
                     timelineInstanceKey(parentPath, placementDepth, placement) != wantedKey))
                    return false;
                authoredNamingSeen.insert(child.get());
                authoredNaming.push_back({placement.authoredOrder, child, instanceName.isEmpty()});
                return true;
            });
        }
        std::sort(authoredNaming.begin(), authoredNaming.end(),
                  [](const AuthoredNaming &left, const AuthoredNaming &right) {
                      return left.order < right.order;
                  });
        for (const auto &naming : authoredNaming) {
            const auto child = naming.child;
            if (!child)
                continue;
            if (naming.assignHandle &&
                avmString(child->get("__timelineInstanceHandle")).isEmpty())
                child->set("__timelineInstanceHandle",
                           QStringLiteral("instance%1").arg(avm1InstanceCounter++));
            // The sweep walks the child's OWN frame: an unstarted playhead answers
            // its frame `currentFrame` (1 at bind), not the parent refresh's tick --
            // rabbitkiller's named Hilfe places its depth-20 button on ITS frame 1,
            // which the parent's tick mapped to sprite frame 2 and skipped, leaving
            // the button for a later refresh (`instance9` behind the root tags).
            const auto namingChildTick = avmTruthy(child->get("__timelinePlayheadStarted"))
                        ? localTick
                        : uint64_t(std::max(0., avmNumber(child->get("currentFrame")) - 1.));
            numberPlacedSubtree(child, namingChildTick, 0);
        }
        // Restore all active instance names before running any child frame
        // scripts. A child script can target a sibling through its parent;
        // binding aliases only as each sibling is recursively refreshed
        // makes later siblings temporarily invisible to that script.
        for (size_t i = 0; i < refreshChildCount; ++i) {
            const auto child = refreshChildAt(i);
            if (!child)
                continue;
            if (onlySubtree && !withinSubtree && child != onlySubtree &&
                !ancestors.contains(child.get()))
                continue;
            if (avmTruthy(child->get("__timelineDynamicClone"))) {
                const auto name = avmString(child->get("__timelineInstanceName"));
                if (!name.isEmpty())
                    bindAvm1InstanceName(parent, name, child);
                continue;
            }
            const auto owner = uint16_t(std::clamp(
                avmNumber(child->get("__timelineOwner")), 0., 65535.));
            const auto wantedKey = avmString(child->get("__timelineInstanceKey"));
            if (owner == parentOwner && !wantedKey.isEmpty() &&
                !activePlacementDepths.contains(wantedKey))
                continue;
            const auto id = uint16_t(std::clamp(avmNumber(child->get("characterId")),
                                                0., 65535.));
            const Timeline *timeline = nullptr;
            if (owner == 0)
                timeline = &movie->timeline;
            else if (const auto sprite = movie->sprites.constFind(owner);
                     sprite != movie->sprites.cend())
                timeline = &*sprite;
            if (!id || !timeline || timeline->frames.empty())
                continue;
            const auto wantedName = avmString(child->get("__timelineInstanceName"));
            visitPlacements(*timeline, owner, wantedKey,
                            [&](int placementDepth, const Placement &placement) {
                if (placement.id != id ||
                    (!wantedName.isEmpty() && placement.instanceName != wantedName))
                    return false;
                if (!wantedKey.isEmpty() &&
                    timelineInstanceKey(parentPath, placementDepth, placement) != wantedKey)
                    return false;
                if (!placement.instanceName.isEmpty())
                    bindAvm1InstanceName(parent, placement.instanceName, child);
                return true;
            });
        }
        struct PendingRefresh {
            AvmObjectPtr child;
            QTransform world;
            uint64_t childTick = 0;
            bool within = false;
            bool scripts = false;
        };
        QVector<PendingRefresh> pendingRefresh;
        for (size_t i = 0; i < refreshChildCount; ++i) {
            const auto child = refreshChildAt(i);
            if (!child)
                continue;
            if (onlySubtree && !withinSubtree && child != onlySubtree &&
                !ancestors.contains(child.get()))
                continue;
            const auto idValue = child->get("characterId");
            const auto id = uint16_t(std::clamp(avmNumber(idValue), 0., 65535.));
            const auto owner = uint16_t(std::clamp(
                avmNumber(child->get("__timelineOwner")), 0., 65535.));
            const bool dynamicClone =
                avmTruthy(child->get("__timelineDynamicClone"));
            const auto wantedKey = avmString(child->get("__timelineInstanceKey"));
            if (!dynamicClone && owner == parentOwner && !wantedKey.isEmpty() &&
                !activePlacementDepths.contains(wantedKey)) {
                logTimelineUnplacedBinding(bindingRecords, parentPath, parentOwner,
                                           parentFrameIndex, wantedKey,
                                           avmString(child->get("__timelineInstanceName")), id);
                if (child->contains("__timelineOwner")) {
                    if (timelineDepthRemovedOnFrame(parentTimeline, parentFrameIndex, wantedKey))
                        unplaceRemovedTimelineSubtree(
                            child, displayTraced, displayRecords, parentPath, parentOwner,
                            parentFrameIndex, wantedKey);
                    else if (!keepGotoFoldedPlacement(child, parentTimeline,
                                                      parentFrameIndex, wantedKey))
                        unplaceTimelineNode(child);
                    child->set("__timelineLastSoundFrame", -1.);
                }
                continue;
            }
            const Timeline *timeline = nullptr;
            if (owner == 0)
                timeline = &movie->timeline;
            else if (const auto sprite = movie->sprites.constFind(owner);
                     sprite != movie->sprites.cend())
                timeline = &*sprite;
            QTransform world = parentWorld;
            bool placed = false;
            bool objectVisible = parentVisible;
            bool placementAgeStarted = false;
            uint64_t childTick = localTick;
            if (dynamicClone) {
                world = displayMatrixFromProperties(
                            child, avmNumber(child->get("x")), avmNumber(child->get("y"))) *
                        parentWorld;
                childTick = uint64_t(std::max(
                    0., avmNumber(child->get("currentFrame")) - 1.));
                objectVisible = parentVisible &&
                                (!child->contains("visible") ||
                                 avmTruthy(child->get("visible")));
                placed = true;
                const auto sprite = movie->sprites.constFind(id);
                if (sprite != movie->sprites.cend() && !sprite->frames.empty()) {
                    const auto total = sprite->frames.size();
                    auto current = std::clamp(avmNumber(child->get("currentFrame")),
                                              1., double(total));
                    // The child clock is the monotonic Player-frame sequence, not the
                    // refresh's frame argument: a root goto rewrites the session tick to
                    // the destination (cf14's gotoAndPlay parks `tick` at frame 2 every
                    // frame), and the reference's clip_exec_list runs every placed clip's
                    // run_frame_avm1 exactly once per enter_frame regardless of the stage's
                    // rewritten clock, so cf14's container oscillates 2,1,2,1 per tick.
                    const auto lastSequence = uint64_t(std::max(
                        0., avmNumber(child->get("__timelineLastFrameSequence"))));
                    const auto previous = current;
                    if (advanceChildren && avmTruthy(child->get("playing")) &&
                        simulationFrameSequence > lastSequence)
                        current = double((uint64_t(current - 1.) +
                                         simulationFrameSequence - lastSequence) % total + 1);
                    child->set("currentFrame", current);
                    // Only an advance that actually ran consumes the Player-frame clock:
                    // a bind-only navigation refresh (advanceChildren=false) must not
                    // stamp it, or the next real advance finds the clock already spent
                    // and the placed clip trails the reference by one frame (cf14's
                    // gotoAndPlay parks the root and flips m's parity every other step).
                    if (advanceChildren && simulationFrameSequence >= lastSequence)
                        child->set("__timelineLastFrameSequence",
                                   double(simulationFrameSequence));
                    childTick = uint64_t(current - 1.);
                    if (qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE_RABBIT"))
                        Logger::global().scoped("session.clone.playhead").debug(
                            "name=" + avmString(child->get("name")).toStdString() +
                            " previous=" + std::to_string(previous) +
                            " current=" + std::to_string(current) +
                            " last=" + std::to_string(lastSequence) +
                            " session=" + std::to_string(sessionTick) +
                            " playing=" +
                            (avmTruthy(child->get("playing")) ? "1" : "0") +
                            " birth=" + std::to_string(avmNumber(child->get(QStringLiteral("__runtimeSubtreeSequence")))));
                    // The clone's authored SUBTREE plays itself on the session
                    // clock: the reference's clip_exec_list runs `run_frame` for
                    // every registered clip once per player frame regardless of
                    // the parent being parked, so SnakeMania's segment placed
                    // inside a stopped one-frame duplicate still walks its
                    // frames while the template answers currentFrame 1 forever.
                }
                child->set("__timelineWorldX", world.dx());
                child->set("__timelineWorldY", world.dy());
            }
            if (!dynamicClone && timeline && id && !timeline->frames.empty()) {
                const auto wantedName = avmString(child->get("__timelineInstanceName"));
                visitPlacements(*timeline, owner, wantedKey,
                                [&](int placementDepth, const Placement &placement) {
                    if (placement.id != id ||
                        (!wantedName.isEmpty() && placement.instanceName != wantedName))
                        return false;
                    const bool wasPlaced = avmTruthy(child->get("__timelinePlaced"));
                    const auto instanceKey = timelineInstanceKey(parentPath, placementDepth,
                                                                 placement);
                    if (!wantedKey.isEmpty() && instanceKey != wantedKey)
                        return false;
                    child->set("__timelineInstanceKey", instanceKey);
                    // The bounds chain needs the placement's RAW 16.16 matrix
                    // (the file's Fixed16 fields), not the decomposed x/y/scale/
                    // rotation props: decomposition of a sheared or rotated
                    // placement re-quantizes differently than the reference's
                    // `child.base().matrix()`.
                    //
                    // A re-bind of an instance that is already on the display list
                    // must not resurrect the authored terms for a transform a script
                    // already wrote: the reference keeps ONE authoritative matrix per
                    // instance and every setter mutates it in place, and its PlaceObject2
                    // at an occupied AVM1 depth is rejected outright (`instantiate_child`
                    // answers "Failed to place object at depth"), so SnakeMania's snake
                    // clip re-placing its body and eggs every frame leaves the script's
                    // `_x`/`_y` in force for the rest of that instance's life. The render
                    // path already keeps the script value through the `__timelineChanged_`
                    // flags, so the cache follows the same rule.
                    const auto scriptWrote = [&child](const QString &property) {
                        return avmTruthy(child->get(QStringLiteral("__timelineChanged_") + property));
                    };
                    if (!scriptWrote(QStringLiteral("scaleX")) &&
                        !scriptWrote(QStringLiteral("scaleY")) &&
                        !scriptWrote(QStringLiteral("rotation"))) {
                        child->set("__matrixA", double(DisplayMatrix::toRawFixed16(placement.matrix.m11())));
                        child->set("__matrixB", double(DisplayMatrix::toRawFixed16(placement.matrix.m12())));
                        child->set("__matrixC", double(DisplayMatrix::toRawFixed16(placement.matrix.m21())));
                        child->set("__matrixD", double(DisplayMatrix::toRawFixed16(placement.matrix.m22())));
                    }
                    if (!scriptWrote(QStringLiteral("x")))
                        child->set("__matrixTx", double(std::llround(placement.matrix.dx() * 20. * 65536.)));
                    if (!scriptWrote(QStringLiteral("y")))
                        child->set("__matrixTy", double(std::llround(placement.matrix.dy() * 20. * 65536.)));
                    if (cachedChildren) {
                        parentCache->byInstanceKey.insert(instanceKey, child);
                        parentCache->childOrder.insert(child.get(), parent->childIndex(child));
                    }
                    logTimelinePlacementBinding(bindingRecords, parentPath, parentOwner,
                                                parentFrameIndex, placementDepth, placement);
                    logAvm1DisplayPlace(displayTraced, displayRecords, parentOwner, parentPath,
                                        parentFrameIndex, placementDepth, placement,
                                        wasPlaced);
                    if (!wasPlaced)
                        child->set("__avm1ClipExecutionSequence",
                                   double(++avm1ClipExecutionSequence));
                    child->set("__timelinePlaced", true);
                    child->set("__timelinePlacementBirth", double(placement.birth));
                    child->set(QStringLiteral("__timelineGotoFoldedPlacement"),
                               foldFromFrame != UINT64_MAX &&
                                   parent == foldTimelineOwner &&
                                   foldFromFrame < placement.birth &&
                                   placement.birth < parentFrameIndex);
                    // Binding a DefineEditText variable happens at instantiation in
                    // the reference player: seed an absent variable from the
                    // definition's InitialText before any frame script can read it.
                    if (!wasPlaced)
                        initializeAvm1EditTextVariable(parent, id);
                    // Seeked-placement entry variant (leo56 step-1 opcode 34): an ancestor
                    // authored seek re-enters a clip's frame and this placement pass re-places
                    // the clip's children INSIDE the running action sequence. The reference
                    // treats each such re-placement as a fresh instantiation whose frame-1
                    // entry is pending and runs it at the end of the seeking sequence --
                    // leo56's container frame 110 seeks `bl` to frame 1, `bl` frame 1 places
                    // `t`, and `t`'s frame-1 `Stop` is the 52nd step-1 opcode with the
                    // post-seek playhead (`target_frame=3` after the `bl/t` seek to frame 2,
                    // ruffle-d55 lines 621-624). Only strict descendants of the seeked
                    // subtree qualify: `withinSubtree` turns true when the walk reaches the
                    // target root, so the ancestor re-placements on the path to the target
                    // (d64's `bl`/`a` extras) and the target root itself (d64's `t` extra in
                    // the `bl/t` sequence, already covered by the seek's own destination-entry
                    // queue) stay out. The sequence id dedups a second re-placement in the
                    // same sequence; regular refreshes run outside any sequence (depth 0).
                    // The entry must also be UN-entered in THIS sequence: d66's first
                    // container sequence seeks `bl/t` (the goto marks the target's entry)
                    // BEFORE the `bl` seek re-places `t`, and the reference runs no `t` Stop
                    // there, while the second sequence re-places `t` first and runs its
                    // frame-1 Stop at the sequence end. `__timelineEntryMarkerSequence`
                    // records the sequence that last entered a clip's frame script (the
                    // refresh's script gate and the goto's destination entry), so a
                    // placement whose entry was already entered in the running sequence
                    // stays out; startup and earlier sequences carry older ids.
                    // A timeline DoAction seek always queues the fresh entry. A button/clip
                    // event does not for a child that merely appears in the seeked frame --
                    // the room-manager nav fixture seeks `room3` from a Button2 action and the
                    // reference runs no `rope` frame-1 entry there (d68) -- but a genuinely
                    // NEW instantiation whose placement is born on the seeked frame still
                    // runs its authored frame-1 script: SnakeMania's 1P click seeks `game`
                    // to its `1p` frame, and Ruffle runs `snake1`'s initialization DoAction
                    // in that same action queue even though the enclosing seek came from a
                    // button. A placement born on an earlier frame (room-manager's `rope`)
                    // is merely becoming current and still queues nothing. An object
                    // explicitly removed before a button seek is a new instantiation too:
                    // leo56's hub-exit button seek of `bl` re-runs the frame-1 `Stop` of the
                    // RemoveObject2'd `t`.
                    // The same entry is required when the seek never actually visits the
                    // removal frame: an action-driven goto jumps to the destination's
                    // placement map, so `b` frame 375 -> `idcheck` (393) binds the NEW
                    // depth-105 `fahrkarte` directly without re-applying frame 376's
                    // PlaceObject2 or the earlier RemoveObject2. `replacedAtDepth` recovers
                    // that fresh instantiation from the authored removal that preceded
                    // this placement's birth. A depth first born on the destination frame,
                    // or merely replaced by another PlaceObject, still queues nothing.
                    // Seeked-placement entry variant (leo56 step-1 opcode 34, the `bl/t` leg):
                    // a placement reached strictly INSIDE a seeked subtree while an action
                    // sequence runs is a fresh instantiation only when the instance was
                    // UNPLACED -- leo56's `bl` frame 44 RemoveObject2 took `t` off the
                    // display list, and the container frame 110 seek `bl`->2 re-places it.
                    // The reference runs such a fresh frame-1 entry at the END of the
                    // seeking sequence (ruffle-d72 line 624: `bl.t`'s Stop lands after the
                    // `bl/t` seek to frame 3 with the post-seek playhead `target_frame=3`),
                    // so queue it once for the drain. A re-binding of an ALREADY-PLACED
                    // child (cf21's never-removed `c`) is not an instantiation and queues
                    // nothing, so the seek's Play leaves `c` playing on to its last frame.
                    // Regular refreshes run outside any sequence (depth 0): a fresh
                    // placement runs its frame-1 entry AT the placement refresh, and a
                    // re-placement after an unplace is a fresh instantiation again
                    // (cf17's `avm1-fresh-replacement-entry-restart-demo` stops the
                    // re-placed `c` at frame 1 on every loop). An ALREADY-PLACED re-bind
                    // runs no entry: leo56's container re-bound `a` at frame 50 and the
                    // frame-51 seek left `a` sitting at frame 1 with no Stop.
                    const bool removedByTag =
                        avmTruthy(child->get("__timelineRemovedByTag"));
                    const bool removedBeforePlacement = parentTimeline &&
                        timelineDepthRemovedBeforePlacement(
                            parentTimeline, uint16_t(placementDepth), placement.birth);
                    const auto freshSprite = movie->sprites.constFind(id);
                    const bool freshHasFrame1Script = freshSprite != movie->sprites.cend() &&
                        !freshSprite->frameScripts.value(0).isEmpty();
                    child->set("__timelineRemovedByTag", false);
                    // A goto re-binds children that were instantiated at startup but whose
                    // playhead has not started yet. Their first frame entry belongs to the
                    // SAME action queue as the goto, before the destination's own DoAction
                    // when the child first appears on an earlier frame (leo56's `a.zlinks`).
                    const bool playheadStartsNow =
                        !avmTruthy(child->get("__timelinePlayheadStarted")) &&
                        localTick >= placement.birth;
                    if (qEnvironmentVariableIsSet("NSR_TRACE_AVM1_ENTRY_QUEUE"))
                        Logger::global().scoped("avm1.entry").debug(
                            "bind key=" + instanceKey.toStdString() +
                            " id=" + std::to_string(id) +
                            " wasPlaced=" + std::to_string(wasPlaced) +
                            " startNow=" + std::to_string(playheadStartsNow) +
                            " localTick=" + std::to_string(localTick) +
                            " birth=" + std::to_string(placement.birth) +
                            " onlySubtree=" + std::to_string(bool(onlySubtree)) +
                            " within=" + std::to_string(withinSubtree) +
                            " actionDepth=" + std::to_string(avm1ActionExecutionDepth) +
                            " timelineSource=" + std::to_string(avm1TimelineScriptSource));
                    if (!wasPlaced || playheadStartsNow) {
                        if (onlySubtree && withinSubtree && child != onlySubtree &&
                            avm1ActionExecutionDepth > 0 &&
                            (avm1TimelineScriptSource || removedByTag || removedBeforePlacement ||
                             (!wasPlaced && localTick == placement.birth &&
                              freshHasFrame1Script) ||
                             (avm1GotoBindEntryQueue && playheadStartsNow)) &&
                            avmString(child->get("__timelinePendingEntrySequence")) !=
                                QString::number(avm1ActionSequenceId)) {
                            child->set("__timelinePendingEntrySequence",
                                       QString::number(avm1ActionSequenceId));
                            DeferredFrameScript deferred;
                            deferred.kind = DeferredFrameScript::Kind::Clip;
                            deferred.order = ++avm1DeferredFrameScriptOrder;
                            deferred.targetSession = this;
                            deferred.target = child;
                            deferred.frameIndex = 0;
                            deferred.placementBirth = placement.birth;
                            deferred.placementOwner = parent;
                            deferred.hasPlacementBirth = true;
                            if (qEnvironmentVariableIsSet("NSR_TRACE_AVM1_ENTRY_QUEUE"))
                                Logger::global().scoped("avm1.queue").debug(
                                    "push order=" + std::to_string(deferred.order) +
                                    " source=placement key=" + instanceKey.toStdString() +
                                    " frame=1 birth=" + std::to_string(placement.birth));
                            avm1DeferredFrameScripts.push_back(deferred);
                        }
                        child->set("__timelinePlayheadStarted", false);
                        if (playheadStartsNow || !wasPlaced)
                            child->set("__timelinePlayheadStartTick", double(sessionTick));
                        // A fresh instantiation is a NEW object at frame 1: the
                        // reference builds one there, so the playhead starts at 1
                        // even when the reused object still carries a goto's
                        // explicit-frame mark from the instance that left the
                        // display list -- cf17's loop re-placement of the seeked
                        // `c` resumed at the old seek frame 3 instead of entering
                        // frame 1 and running its Stop. A seek in the SAME refresh
                        // still overwrites this below (cf10's `m/c` goto parks
                        // `c` at its frame-3 entry in the placement pass).
                        // The entry marker belongs to the OLD instance: a reused object
                        // whose previous frame-1 entry already ran still carries "0",
                        // which would suppress the fresh instance's frame-1 DoAction
                        // (MRS's VarFumee1 is removed at Tableau 1045 and re-placed on
                        // the loop, so its Stop did not run and frame 2 hijacked the
                        // playhead). Dropping it lets this instantiation's entry run;
                        // a deferred entry queued in this same sequence re-stamps the
                        // marker before it executes, so the Stop is still emitted once.
                        child->remove(QStringLiteral("__lastAvm1FrameScript"));
                        child->set("currentFrame", 1.);
                        child->set("playing", true);
                        child->set("__timelineLastSoundFrame", -1.);
                        // First placement is the reference's instantiation: an unnamed display
                        // object takes its `instanceN` handle from the player-wide counter HERE,
                        // in add order, so leo56's unnamed root container (character 234, the
                        // third clip instantiated) answers `instance3` like the reference's
                        // `_level0.instance3`. The AVM1 naming sites are movie clips AND buttons:
                        // `set_default_instance_name` runs unconditionally in `post_instantiation`
                        // for both `movie_clip.rs:2765` and `avm1_button.rs:275`, while the shape
                        // /text/morph/bitmap/video variants call it only `if self.movie().is_action
                        // _script_3()` (`graphic.rs:302`), so shapes and texts stay nameless and
                        // their debug paths collapse onto the parent's, exactly like the reference
                        // worker's `emit_clips` (`name.is_empty() ? path : path.name`). Measured on
                        // leo56: the buttons at container depths 71 (id 190) and 79 (id 72) answer
                        // `instance16`/`instance11` there while our clip-only rule left them namele
                        // ss — and the button CHILDREN inside ids 64/67/70/75/85/91 (ids 63/66/69/
                        // 74/80/83) answer `instance6/8/10/13/14/15`, so the counter spends their
                        // numbers before the sprites behind them take 5/7/9/12. The playhead pair
                        // stays movie-clip-only: the reference answers no `currentFrame`/`playing`
                        // for a named button. The handle is assigned once — a re-placement after
                        // an unplace keeps the name.
                        if (avmString(child->get("__timelineInstanceName")).isEmpty() &&
                            avmString(child->get("__timelineInstanceHandle")).isEmpty() &&
                            (movie->sprites.contains(id) || movie->buttonRecords.contains(id)))
                            child->set("__timelineInstanceHandle",
                                       QStringLiteral("instance%1")
                                           .arg(avm1InstanceCounter++));
                        // Depth-first add order: the reference instantiated this instance's own
                        // frame children during its instantiation, so they take their numbers
                        // before the sibling sweep continues (`instance5` then `instance6`).
                        numberPlacedSubtree(child, childTick, 0);
                        // The target path rebuilds on every placement because a parent's own
                        // path may only exist once the parent is placed: parents place before
                        // their children in this top-down walk.
                        const auto parentTargetPath = parent == rootObject
                                                          ? QStringLiteral("_root")
                                                          : avmString(parent->get("__timelineTargetPath"));
                        const auto pathHandle = avmString(child->get("__timelineInstanceHandle"));
                        child->set("__timelineTargetPath",
                                   pathHandle.isEmpty()
                                       ? parentTargetPath
                                       : parentTargetPath + QLatin1Char('.') + pathHandle);
                        // The widened key rebuilds beside the target path: named segment
                        // `handle#depth`, nameless segment `@depth`, so a nameless child keeps
                        // its own key instead of collapsing onto the parent's.
                        const auto parentUniquePath = parent == rootObject
                                                          ? QStringLiteral("_root")
                                                          : avmString(parent->get("__timelineUniquePath"));
                        child->set("__timelineUniquePath",
                                   (parentUniquePath.isEmpty() ? QStringLiteral("_root") : parentUniquePath) +
                                   QLatin1Char('.') +
                                   (pathHandle.isEmpty()
                                        ? QStringLiteral("@%1").arg(placementDepth)
                                        : pathHandle + QLatin1Char('#') + QString::number(placementDepth)));
                    }
                    placementAgeStarted = localTick >= placement.birth;
                    const auto stageValue = parent->get("stage");
                    const auto stage = std::get_if<AvmObjectPtr>(&stageValue);
                    child->setOnStage(parent->onStage(), stage ? *stage : AvmObjectPtr{});
                    TimelineRenderOverride renderOverride;
                    if (movie->editableTextVariables.contains(id)) {
                        const auto variableName = movie->editableTextVariables.value(id);
                        const auto binding = resolveAvm1TextFieldBinding(parent, variableName);
                        std::optional<AvmValue> variable;
                        if (binding.first && !binding.second.isEmpty()) {
                            if (binding.first->contains(binding.second))
                                variable = binding.first->get(binding.second);
                            else if (binding.first == rootObject &&
                                     avm1Globals.contains(binding.second))
                                variable = avm1Globals.value(binding.second);
                        }
                        if (variable) {
                            renderOverride.text = avm1EditTextString(*variable);
                            if (qEnvironmentVariableIsSet("NSR_TRACE_TEXT"))
                                Logger::global().scoped("avm1.editText").debug(
                                    "instance=" + instanceKey.toStdString() +
                                    " variable=" + variableName.toStdString() +
                                    " value=" + renderOverride.text->toStdString());
                        } else if (qEnvironmentVariableIsSet("NSR_TRACE_TEXT")) {
                            Logger::global().scoped("avm1.editText").debug(
                                "instance=" + instanceKey.toStdString() +
                                " unresolved variable=" + variableName.toStdString());
                        }
                    }
                    // Qt stores QTransform row-vector style (point * matrix, translation in m31/m32),
                    // so a placement composes local-then-parent: placement.matrix * parentWorld. The
                    // reversed product scales the PARENT's translation by the child's matrix --
                    // leo56's depth-13 child answered 2937.3157 twips against the reference's exact
                    // 2939 = 13 + 2926 (13 * 0.8704376220703125 + 2926 for the reversed order).
                    const auto worldBase = placement.matrix * parentWorld;
                    world = timelineMatrix(worldBase, placement.alpha, placement.visible,
                                           child, renderOverride);
                    if (renderOverride.matrix) {
                        // A script rewrite of _x/_y/scale/rotation reaches the
                        // reference's single display matrix IN PLACE, in the
                        // placement's parent-relative space (`set_x` assigns
                        // matrix.tx on the node's OWN matrix, core/src/
                        // display_object.rs), so the override the draw pass
                        // concatenates with the parent CTM (movie_draw.cpp
                        // `setTransform(local, true)`) is that matrix verbatim
                        // -- decomposed from the authoritative __matrix* cache
                        // above, whose fixed16 terms also back the debug scale
                        // pair. Answering world composes the container
                        // (SnakeMania's eggs/head render at the written
                        // coordinate PLUS `game`'s (10,55) like the
                        // reference); the previous world-space conversion
                        // treated the written pair as stage coordinates and
                        // left them one parent translation short.
                        const auto cached = cacheMatrix(child);
                        if (cached)
                            *renderOverride.matrix = *cached;
                        world = *renderOverride.matrix * parentWorld;
                    }
                    objectVisible = parentVisible &&
                                    (renderOverride.visible.value_or(placement.visible));
                    child->set("__timelineWorldX", world.dx());
                    child->set("__timelineWorldY", world.dy());
                    // The reference's debug surface answers each node's OWN placement color
                    // transform (`node.base().color_transform()`), the same pair the render pass
                    // composes down the tree, so a tinted placement answers its own multipliers
                    // and addends rather than only the alpha the surface already carried.
                    setTimelinePlacementColor(child, placement.colorMul, placement.colorAdd);
                    // The reference's debug worker decomposes the node's LOCAL matrix for the
                    // scale/rotation triple while x/y come from the global matrix, so a chain of
                    // distinct per-level scales answers each level's own placement scale, not the
                    // accumulated product (leo56's `a#45.@1` scale 1.0 against NSR's accumulated
                    // 1.16595458984375 = 76417/65536). Keep the authored local triple beside the
                    // world pair; a script override was converted to parent space above.
                    const QTransform localMatrix = renderOverride.matrix
                                                       ? *renderOverride.matrix
                                                       : placement.matrix;
                    child->set("__timelineLocalScaleX",
                               std::hypot(localMatrix.m11(), localMatrix.m12()));
                    child->set("__timelineLocalScaleY",
                               std::hypot(localMatrix.m21(), localMatrix.m22()));
                    child->set("__timelineLocalRotation",
                               std::atan2(localMatrix.m12(), localMatrix.m11()) * 180. /
                                   std::numbers::pi);
                    if (!wantedName.isEmpty())
                        bindAvm1InstanceName(parent, wantedName, child);
                    // A navigation refresh re-binds the display list at the destination
                    // frame without advancing placed clips (the reference's run_goto keeps
                    // existing children), so an already-placed child keeps its own playhead
                    // instead of fast-forwarding to the new root tick.
                    if (!advanceChildren && wasPlaced)
                        childTick = uint64_t(std::max(0., avmNumber(child->get("currentFrame")) - 1.));
                    else
                        childTick = localTick >= placement.birth ? localTick - placement.birth : 0;
                    placed = true;
                    renderOverride.frame = childTick;
                    if (!onlySubtree || withinSubtree || child == onlySubtree) {
                        timelineFrameOverrides.insert(instanceKey, renderOverride);
                        if (qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE")) {
                            Logger::global().scoped("session.timeline").debug(
                                "override insert key=" + instanceKey.toStdString() +
                                " world=" + std::to_string(world.dx()) + "," +
                                std::to_string(world.dy()) +
                                " parent=" + std::to_string(parentWorld.dx()) + "," +
                                std::to_string(parentWorld.dy()) +
                                " stored=" +
                                (renderOverride.matrix
                                     ? std::to_string(renderOverride.matrix->dx()) + "," +
                                       std::to_string(renderOverride.matrix->dy())
                                     : std::string("n/a")) +
                                " flags=x" +
                                (avmTruthy(child->get(QStringLiteral("__timelineChanged_x")))
                                    ? "y" : "n") +
                                " y" +
                                (avmTruthy(child->get(QStringLiteral("__timelineChanged_y")))
                                    ? "y" : "n") +
                                " rot" +
                                (avmTruthy(child->get(QStringLiteral("__timelineChanged_rotation")))
                                    ? "y" : "n") +
                                " observed=" + std::to_string(avmNumber(child->get("x"))) + "," +
                                std::to_string(avmNumber(child->get("y"))) +
                                " obsProps=" + std::to_string(avmNumber(child->get(
                                    QStringLiteral("__timelineObserved_x")))) + "," +
                                std::to_string(avmNumber(child->get(
                                    QStringLiteral("__timelineObserved_y")))));
                        }
                        if (renderOverride.matrix)
                            propDrivenOverrides.push_back(
                                PropDrivenOverride{child, worldBase, parentWorld,
                                                   placement.alpha, placement.visible,
                                                   instanceKey});
                    }
                    return true;
                });
                if (!placed && child->contains("__timelineOwner")) {
                    logTimelineUnplacedBinding(bindingRecords, parentPath, parentOwner,
                                               parentFrameIndex, wantedKey, wantedName, id);
                    // A removed instance drops its WHOLE subtree (see unplaceTimelineSubtree):
                    // the refresh never walks into an unplaced child, so without the sweep a
                    // stale-placed grandchild keeps answering on the debug surface long after
                    // its parent left the stage (leo56's `b` removed at instance1 frame 40 left
                    // `b#1.@1` reporting for hundreds of ticks).
                    if (timelineDepthRemovedOnFrame(parentTimeline, parentFrameIndex, wantedKey))
                        unplaceRemovedTimelineSubtree(
                            child, displayTraced, displayRecords, parentPath, parentOwner,
                            parentFrameIndex, wantedKey);
                    else if (!keepGotoFoldedPlacement(child, parentTimeline,
                                                      parentFrameIndex, wantedKey))
                        unplaceTimelineNode(child);
                    child->set("__timelineLastSoundFrame", -1.);
                    continue;
                }
            }
            const auto sprite = movie->sprites.constFind(id);
            if (sprite != movie->sprites.cend() && !sprite->frames.empty()) {
                const auto total = sprite->frames.size();
                child->set("totalFrames", double(total));
                const auto clipFrameEntries = avmNumber(child->get("__avm1ClipFrameEntries"));
                if (!std::isfinite(clipFrameEntries) || clipFrameEntries < 0.)
                    child->set("__avm1ClipFrameEntries", 0.);
                const bool explicitFrame = avmTruthy(child->get("__timelineExplicitFrame"));
                auto current = std::clamp(avmNumber(child->get("currentFrame")), 1.,
                                          double(total));
                // The placed-clip playhead follows the monotonic Player-frame sequence,
                // not the refresh's frame argument: a root goto rewrites the session tick
                // to its destination (cf14's gotoAndPlay parks `tick` at frame 2 every
                // frame), while the reference's enter_frame recursion runs every placed
                // clip's run_frame once per Player frame regardless, so the container
                // oscillates 2,1,2,1 and the frame-2 Move lands on the odd duel steps.
                const auto lastSequence = uint64_t(std::max(
                    0., avmNumber(child->get("__timelineLastFrameSequence"))));
                const bool playheadStarted = avmTruthy(child->get("__timelinePlayheadStarted"));
                bool playheadJustStarted = false;
                if (!playheadStarted) {
                    if (!explicitFrame)
                        current = 1.;
                    if (placementAgeStarted) {
                        child->set("__timelinePlayheadStarted", true);
                        playheadJustStarted = true;
                        if (avmTruthy(child->get("playing")))
                            child->set("__avm1ClipFrameEntries",
                                       avmNumber(child->get("__avm1ClipFrameEntries")) + 1.);
                        // The reference runs the placement frame's `run_frame` immediately,
                        // so `determine_next_frame` already answers NextFrame::Same for a
                        // one-frame clip (frames_loaded <= 1) and `stop` clears `playing` on
                        // the tick the instance appears -- the fixture's `body#1` answers
                        // playing=false at tick 1, not after a later advance.
                        if (total == 1)
                            child->set("playing", false);
                    }
                } else if (advanceChildren && avmTruthy(child->get("playing")) &&
                           simulationFrameSequence > lastSequence) {
                    child->set("__avm1ClipFrameEntries",
                               avmNumber(child->get("__avm1ClipFrameEntries")) +
                                   double(simulationFrameSequence - lastSequence));
                    if (total == 1) {
                        // A one-frame clip cannot loop: the reference's determine_next_frame
                        // returns NextFrame::Same (which stops the clip) when frames_loaded
                        // <= 1, so the clip freezes at its only frame instead of replaying
                        // it (cf14's q under the oscillating container answers playing=false).
                        child->set("playing", false);
                    } else {
                        current = double((uint64_t(current - 1.) +
                                         simulationFrameSequence - lastSequence) % total + 1);
                    }
                }
                child->set("currentFrame", current);
                // The stamp records the Player-frame sequence the clip last ADVANCED at,
                // so a bind-only navigation refresh (advanceChildren=false) must not spend
                // the clock: cf14's root goto re-binds m every frame without advancing it,
                // and stamping there leaves the next real advance one frame behind the
                // reference's per-enter_frame run (m parks at 2 instead of oscillating).
                // A clip whose playhead STARTS in that bind-only refresh is different:
                // the reference instantiates it at the current Player frame, so its first
                // run_frame is the NEXT one. Without this stamp leo56's z3 kept a zero
                // clock from an earlier placement and fast-forwarded 1058 frames on its
                // first advancing refresh, skipping the frame-2 GotoFrame that returns it
                // to frame 1 and leaving the holo puzzle unfold wrong.
                if (playheadJustStarted ||
                    (advanceChildren && simulationFrameSequence >= lastSequence))
                    child->set("__timelineLastFrameSequence",
                               double(simulationFrameSequence));
                // Each placed MovieClip owns its playhead. A stopped parent
                // selects which child instances exist, but does not freeze a
                // playing child's local timeline.
                childTick = uint64_t(current - 1.);
                const auto instanceKey = avmString(child->get("__timelineInstanceKey"));
                if (!instanceKey.isEmpty() &&
                    (!onlySubtree || withinSubtree || child == onlySubtree))
                    timelineFrameOverrides[instanceKey].frame = childTick;
                if (((qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE_RABBIT") &&
                      (id == 183 || id == 117)) ||
                     (qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE") &&
                     (id == 1982 || id == 451 || id == 450 || id == 9 ||
                      (id == 157 && qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE_TIMER")) ||
                      (qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE_PLAYER") &&
                       avmString(child->get("__timelineInstanceKey")).contains(
                           QStringLiteral("player"), Qt::CaseInsensitive))))) ||
                    ((id == 217 || id == 224) &&
                     qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE_MRS")) ||
                    ((id == 90 || id == 234 || id == 408 || id == 359) &&
                     qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE_LEO")) ||
                    ((id == 293 || id == 355 || id == 352 || id == 323 || id == 321 || id == 295) &&
                     qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE_GEN")))
                    Logger::global().scoped("session.timeline").debug(
                        "instance=" + std::to_string(id) + " key=" +
                        instanceKey.toStdString() + " session=" + std::to_string(frame) +
                        " local=" + std::to_string(childTick) + " frame=" +
                        std::to_string(uint64_t(avmNumber(child->get("currentFrame")))) +
                        " playing=" + (avmTruthy(child->get("playing")) ? "1" : "0") +
                        " explicit=" + (explicitFrame ? "1" : "0") + " x=" +
                        std::to_string(avmNumber(child->get("x"))) + " y=" +
                        std::to_string(avmNumber(child->get("y"))) + " world=" +
                        std::to_string(world.dx()) + "," + std::to_string(world.dy()));
            }
            if (!onlySubtree || withinSubtree || child == onlySubtree ||
                ancestors.contains(child.get()))
                pendingRefresh.push_back(PendingRefresh{child, world, childTick,
                        withinSubtree || child == onlySubtree, placed && objectVisible});
        }
        auto refreshChild = [&](const PendingRefresh &step) {
            // A SetTarget seek authored in this clip's frame actions moves a child's
            // playhead AFTER the bind pass computed that child's local tick, so the
            // descent would re-enter the PRE-seek frame: leo56's container seeks its
            // stopped `a` clip to frame 16, and the stale descent replayed `a`'s
            // frame-1 Stop, re-stopping it and freezing every remove behind that
            // frame (the holo subtree's nameless children stayed placed at tick 470
            // while the reference removed them). A seeked clip's playhead block
            // already wrote the post-seek frame into currentFrame, so an explicitly
            // seeked child descends at its own playhead; age-based children keep the
            // bind-time tick and the seek's __lastAvm1FrameScript marker defers the
            // destination frame's entry to the child's next advance, as the reference
            // queues it.
            auto stepTick = step.childTick;
            if (step.child && avmTruthy(step.child->get("__timelineExplicitFrame"))) {
                const auto stepOwner = uint16_t(std::clamp(
                    avmNumber(step.child->get("characterId")), 0., 65535.));
                const auto stepSprite = movie->sprites.constFind(stepOwner);
                if (stepSprite != movie->sprites.cend() && !stepSprite->frames.empty())
                    stepTick = uint64_t(std::clamp(
                        avmNumber(step.child->get("currentFrame")), 1.,
                        double(stepSprite->frames.size())) - 1.);
            }
            refresh(step.child, step.world, stepTick, sessionTick, depth + 1,
                    step.within, allowCachedChildren, step.scripts);
        };
        // The reference runs frame actions from its global clip execution list.
        // A child that already existed before this frame is on that list ahead of
        // its parent (new clips are prepended when instantiated), so its frame
        // action is queued first. A child instantiated BY this frame runs inside
        // the parent's tag scan, after the parent's DoAction tags; leo56's room
        // manager frame 1 has its three DoActions before every PlaceObject, and
        // its frame 61 re-enters the already-placed `a.a` before the room script.
        QVector<PendingRefresh> pendingBeforeScript;
        QVector<PendingRefresh> pendingAfterScript;
        for (const auto &step : pendingRefresh) {
            const auto birth = step.child
                ? uint64_t(std::max(
                      0., avmNumber(step.child->get("__timelinePlacementBirth"))))
                : localTick;
            const bool newlyPlaced = birth >= localTick;
            (newlyPlaced ? pendingAfterScript : pendingBeforeScript).push_back(step);
        }
        auto runParentFrameScript = [&]() {
            // A clip's own frame scripts run after its display list is bound but
            // before its children's playheads advance: the reference binds a clip's
            // placed children, runs that clip's frame action, then descends into
            // those children (pre-order). Running the subtree first turns a parent's
            // StopSounds into a late cue and hides the clip's own children from a
            // SetTarget seek authored in the same frame.
            // A placement's first-frame ENTRY waits for its own playhead: the bind pass
            // attaches every authored placement at load, but a clip the frame has not
            // reached yet must not run its frame-1 actions (a Stop included) in an
            // earlier tick — the reference ran leo56's container-placed `a` Stop only
            // AFTER the placing tick, and ours ran it at startup in root context,
            // freezing the root one tick behind.
            // Frame actions belong to a clip with a live placement chain to the root. A
            // root goto can drop an ancestor's placement while reusing the child objects
            // for a later re-place; those descendants keep their local placed flag, but
            // the reference removes them from the display list and never runs their frame
            // actions while detached (leo56's `instance3.bl.t` frame-1 Stop after the
            // frame-202 room change).
            if (runScripts && parentOwner != 0 && parentTimeline &&
                !parentTimeline->frames.empty() &&
                timelineClipReachableFromRoot(parent, rootObject) &&
                avmTruthy(parent->get("__timelinePlayheadStarted"))) {
                const auto scriptFrame = localTick % parentTimeline->frames.size();
                if (!avm2Runtimes.empty()) {
                    avm2Runtimes.front()->executeTimelineFrame(parent, scriptFrame);
                } else if (executeFrameScripts &&
                           avmString(parent->get("__lastAvm1FrameScript")) !=
                           QString::number(scriptFrame)) {
                    parent->set("__lastAvm1FrameScript", QString::number(scriptFrame));
                    parent->set("__timelineEntryMarkerSequence",
                                QString::number(avm1ActionSequenceId));
                    const auto frameScripts = parentTimeline->frameScripts.value(scriptFrame);
                    if (qEnvironmentVariableIsSet("NSR_TRACE_AVM1_TIMELINE_SCRIPTS"))
                        Logger::global().scoped("avm1.timeline").debug(
                            "sprite=" + std::to_string(parentOwner) + " key=" +
                            avmString(parent->get("__timelineInstanceKey")).toStdString() +
                            " frame=" + std::to_string(scriptFrame + 1) +
                            " scripts=" + std::to_string(frameScripts.size()));
                    // A goto's destination refresh runs inside an AVM1 action sequence.
                    // The reference builds the display list first but leaves every frame
                    // script it discovers on the player's action queue, so the current
                    // DoAction finishes (including its Play) before those entries run.
                    // The root's own destination entry is queued by rootNavigation; only
                    // child clips discovered by this refresh join the shared FIFO here.
                    const bool queueThisEntry =
                        (queueFrameScripts && avm1ActionExecutionDepth > 0) ||
                        avm1ForceQueueFrameEntry;
                    const auto birthValue = parent->get("__timelinePlacementBirth");
                    const auto placementBirth = std::get_if<double>(&birthValue);
                    const bool existingClip = !placementBirth ||
                        uint64_t(std::max(0., *placementBirth)) < sessionTick;
                    if (collectRegularFrameEntries && !queueThisEntry && parent != rootObject &&
                        !frameScripts.isEmpty()) {
                        uint64_t sequence = uint64_t(std::max(
                            0., avmNumber(parent->get("__avm1ClipExecutionSequence"))));
                        bool childEntry = false;
                        const bool freshPlayhead =
                            avmNumber(parent->get("__timelinePlayheadStartTick")) ==
                            double(sessionTick);
                        if (!existingClip || freshPlayhead) {
                            // A clip whose playhead starts in this frame queues its
                            // first-frame entry at its placing parent's position in the
                            // reference execution list, not at its own newer position.
                            // Reuse the parent's collected entry when it has one: a nested
                            // fresh clip's own execution sequence is newer than the slot
                            // its recursive bind inherited from the placing ancestor.
                            childEntry = true;
                            AvmObjectPtr placingParent = parent;
                            const auto ownerValue = parent->get(QStringLiteral("parent"));
                            if (const auto owner = std::get_if<AvmObjectPtr>(&ownerValue))
                                placingParent = *owner;
                            bool inheritedSequence = false;
                            for (const auto &queued : regularFrameEntries) {
                                if (queued.clip == placingParent) {
                                    sequence = queued.sequence;
                                    inheritedSequence = true;
                                    break;
                                }
                            }
                            if (!inheritedSequence)
                                sequence = uint64_t(std::max(0., avmNumber(
                                    placingParent->get("__avm1ClipExecutionSequence"))));
                        }
                        regularFrameEntries.push_back({parent, uint32_t(scriptFrame), sequence,
                                                      ++regularFrameEntryOrder, childEntry});
                        return;
                    }
                    if (queueThisEntry && parent != rootObject &&
                        !frameScripts.isEmpty()) {
                        DeferredFrameScript deferred;
                        deferred.kind = DeferredFrameScript::Kind::Clip;
                        deferred.order = ++avm1DeferredFrameScriptOrder;
                        deferred.targetSession = this;
                        deferred.target = parent;
                        deferred.frameIndex = uint32_t(scriptFrame);
                        // A goto refresh queues the entries of the children it binds. Their
                        // placement birth is the reference's goto-command frame: entries born
                        // before the destination precede the destination's own DoAction, while
                        // entries born ON the destination follow it (movie_clip.rs run_goto).
                        const auto birthValue = parent->get("__timelinePlacementBirth");
                        if (const auto birth = std::get_if<double>(&birthValue)) {
                            deferred.placementBirth = uint64_t(std::max(0., *birth));
                            deferred.placementOwner = parent;
                            const auto ownerValue = parent->get(QStringLiteral("parent"));
                            if (const auto owner = std::get_if<AvmObjectPtr>(&ownerValue))
                                deferred.placementOwner = *owner;
                            deferred.hasPlacementBirth = true;
                        }
                        if (qEnvironmentVariableIsSet("NSR_TRACE_AVM1_ENTRY_QUEUE"))
                            Logger::global().scoped("avm1.queue").debug(
                                "push order=" + std::to_string(deferred.order) +
                                " source=runParentFrameScript key=" +
                                avmString(parent->get("__timelineInstanceKey")).toStdString() +
                                " frame=" + std::to_string(scriptFrame + 1) +
                                " birth=" + std::to_string(deferred.placementBirth));
                        avm1DeferredFrameScripts.push_back(deferred);
                    } else {
                        const auto previousTimelineSource = avm1TimelineScriptSource;
                        const bool previousDefer = avm1DeferFrameScriptDrain;
                        avm1TimelineScriptSource = true;
                        // Every DoAction tag on this frame is its own queued action in
                        // the reference. Hold the shared FIFO until ALL sibling tags
                        // have run, otherwise a goto in tag 1 drains its destination
                        // before tag 2 has even queued its own goto (leo56's sprite
                        // 408 frame 775). An outer guard (a queued entry or the
                        // newly-placed-child bind) owns the drain when it set defer.
                        avm1DeferFrameScriptDrain = true;
                        for (const auto &bytes : frameScripts) {
                            try {
                                const auto program = movie->avm1Program(bytes);
                                if (!executeActionRecords(program->instructions, {}, parent)) {
                                    paused = true;
                                    pauseReason = PauseReason::Unsupported;
                                    break;
                                }
                            } catch (const std::exception &error) {
                                paused = true;
                                pauseReason = PauseReason::Unsupported;
                                Logger::global().scoped("avm1.timeline").debug(
                                    "sprite frame script failed: " + std::string(error.what()));
                                break;
                            }
                        }
                        avm1TimelineScriptSource = previousTimelineSource;
                        avm1DeferFrameScriptDrain = previousDefer;
                        if (!previousDefer && !avm1DrainingDeferredFrameScripts)
                            drainDeferredFrameScripts();
                    }
                }
            }
        };
        const bool queueParentEntry = queueFrameScripts && avm1ActionExecutionDepth > 0 &&
            parent != rootObject;
        // The reference's AVM1 clip execution list is prepend-on-instantiation, so a
        // newer sibling enters before an older one and a parent sits between the two
        // when it was re-instantiated after the older sibling. A goto queues its own
        // destination entry before refreshing, so queued child entries always follow
        // the parent; a regular frame refresh interleaves them by instance sequence.
        const auto executionOrder = [](const PendingRefresh &a, const PendingRefresh &b) {
            const auto aSequence = a.child
                ? avmNumber(a.child->get("__avm1ClipExecutionSequence")) : 0.;
            const auto bSequence = b.child
                ? avmNumber(b.child->get("__avm1ClipExecutionSequence")) : 0.;
            if (aSequence != bSequence)
                return aSequence < bSequence;
            const auto aBirth = a.child
                ? avmNumber(a.child->get("__timelinePlacementBirth")) : 0.;
            const auto bBirth = b.child
                ? avmNumber(b.child->get("__timelinePlacementBirth")) : 0.;
            if (aBirth != bBirth)
                return aBirth > bBirth;
            return a.child.get() < b.child.get();
        };
        // Already-placed clips come from the reference's GLOBAL execution list, not from
        // the display-list walk. add_to_exec_list prepends each instantiated clip, so a
        // newer sibling stands ahead of an older one and enters its frame action first
        // (leo56's `beam` frame 9 before `a` frame 40). Newly placed clips are different:
        // they run inline in authored PlaceObject order, so `executionOrder` keeps the
        // ascending sequence for that group.
        const auto existingExecutionOrder = [](const PendingRefresh &a, const PendingRefresh &b) {
            const auto aSequence = a.child
                ? avmNumber(a.child->get("__avm1ClipExecutionSequence")) : 0.;
            const auto bSequence = b.child
                ? avmNumber(b.child->get("__avm1ClipExecutionSequence")) : 0.;
            if (aSequence != bSequence)
                return aSequence > bSequence;
            const auto aBirth = a.child
                ? avmNumber(a.child->get("__timelinePlacementBirth")) : 0.;
            const auto bBirth = b.child
                ? avmNumber(b.child->get("__timelinePlacementBirth")) : 0.;
            if (aBirth != bBirth)
                return aBirth > bBirth;
            return a.child.get() < b.child.get();
        };
        std::stable_sort(pendingAfterScript.begin(), pendingAfterScript.end(), executionOrder);
        std::stable_sort(pendingBeforeScript.begin(), pendingBeforeScript.end(),
                         existingExecutionOrder);
        if (queueParentEntry) {
            // A goto's destination entry is already queued ahead of the display-list
            // entries discovered below, so it runs before every child entry.
            runParentFrameScript();
            for (const auto &step : pendingAfterScript)
                refreshChild(step);
            for (const auto &step : pendingBeforeScript)
                refreshChild(step);
        } else {
            // Already-placed clips follow the reference's prepend-on-instantiation
            // execution list: clips created after this parent enter before it. The
            // parent's DoAction then instantiates this frame's children, whose frame-1
            // scripts run inline after that DoAction, and the remaining older clips
            // enter afterwards.
            const auto parentSequence =
                avmNumber(parent->get("__avm1ClipExecutionSequence"));
            QVector<PendingRefresh> pendingBeforeParent;
            QVector<PendingRefresh> pendingAfterParent;
            for (const auto &step : pendingBeforeScript) {
                const auto sequence = step.child
                    ? avmNumber(step.child->get("__avm1ClipExecutionSequence")) : 0.;
                (sequence > parentSequence ? pendingBeforeParent : pendingAfterParent)
                    .push_back(step);
            }
            for (const auto &step : pendingBeforeParent)
                refreshChild(step);
            // A non-root clip's regular frame refresh can place children whose
            // first-frame entries belong to the same player action queue as the
            // gotos its DoAction is about to perform. Hold the queue until the
            // display list is bound, then drain once so the newly placed child
            // entry precedes the script's own gotos (leo56's `a.zlinks` before
            // `a.a`). The root's start-up placements have no seeking DoAction and
            // keep running inline after its script.
            const bool queueNewChildren = !collectRegularFrameEntries && parent != rootObject &&
                localTick > 0 && avm1ActionExecutionDepth == 0 &&
                !pendingAfterScript.isEmpty();
            struct NewChildEntryGuard {
                Session *session;
                bool active;
                ~NewChildEntryGuard() {
                    if (!active)
                        return;
                    session->avm1ForceQueueFrameEntry = false;
                    session->avm1DeferFrameScriptDrain = false;
                    session->drainDeferredFrameScripts();
                }
            } newChildEntryGuard{this, queueNewChildren};
            if (queueNewChildren) {
                avm1DeferFrameScriptDrain = true;
                // Bind the new children first, with their frame entries going
                // straight to the FIFO, so they precede the gotos the parent's
                // DoAction is about to queue.
                avm1ForceQueueFrameEntry = true;
                for (const auto &step : pendingAfterScript)
                    refreshChild(step);
                avm1ForceQueueFrameEntry = false;
                runParentFrameScript();
            } else {
                runParentFrameScript();
                for (const auto &step : pendingAfterScript)
                    refreshChild(step);
            }
            for (const auto &step : pendingAfterParent)
                refreshChild(step);
        }
        if (cachedChildren && parent->childListRevision() != cachedChildRevision) {
            timelineParentCaches.remove(parent.get());
            refresh(parent, parentWorld, localTick, sessionTick, depth,
                    withinSubtree, false, runScripts);
            return;
        }
        if (cachedChildren) {
            parentCache->activeChildren.clear();
            for (const auto &child : refreshChildren)
                if (child && !avmTruthy(child->get("__timelineDynamicClone")) &&
                    avmTruthy(child->get("__timelinePlaced")))
                    parentCache->activeChildren.push_back(child);
        }
    };
    auto rootTick = frame;
    if (avmTruthy(rootObject->get("__timelineExplicitFrame"))) {
        const auto total = std::max<size_t>(1, movie->timeline.frames.size());
        auto current = std::clamp(avmNumber(rootObject->get("currentFrame")), 1., double(total));
        const auto lastTick = uint64_t(std::max(
            0., avmNumber(rootObject->get("__timelineLastSessionTick"))));
        const bool hasLastTick = rootObject->contains("__timelineLastSessionTick");
        if (qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE") && frame != lastTick)
            Logger::global().scoped("session.timeline").debug(
                "root refresh sessionFrame=" + std::to_string(frame) +
                " current=" + std::to_string(current) +
                " lastSessionFrame=" + std::to_string(lastTick) +
                " playing=" + (avmTruthy(rootObject->get("playing")) ? "1" : "0"));
        // The drift applies to the STAGE: its own `gotoAndPlay` parks the session tick at the
        // destination every frame while the reference's Player still runs one enter_frame per host
        // frame, so the stage oscillates (cf14). A LOADED LEVEL is different: the host's `SetTarget
        // _levelN` + `GotoFrame` + `Play` block re-arms the level every host frame and the reference's
        // clip execution list re-enters that destination frame each time (rabbitkiller re-runs the
        // level's frame-1 preloader `0x8a WaitForFrame`/`0x96 Push _level0/:levelN`/`0x1d Less` on
        // every host frame, `debug-tmp/duel-rk-wrap1.txt` index 48 onward, where NSR repeated only
        // the frame-2 `0x81 0x06` self loop and pinned `_level2.currentFrame` at 1 against 5), so the
        // explicit destination wins over the drift for a level session.
        if (!levelSession && hasLastTick && avmTruthy(rootObject->get("playing")) && frame > lastTick)
            current = double((uint64_t(current - 1.) + frame - lastTick) % total + 1);
        rootObject->set("currentFrame", current);
        // Startup frame scripts can navigate before the initial frame-zero
        // display refresh. Preserve the seek's clock origin across that stale
        // refresh so the first real tick advances exactly once.
        if (!hasLastTick || frame >= lastTick)
            rootObject->set("__timelineLastSessionTick",
                            double(levelSession ? (frame > 0 ? frame - 1 : 0) : frame));
        rootTick = uint64_t(current - 1.);
    } else if (!movie->timeline.frames.empty()) {
        if (rootObject == avm1Root && !avmTruthy(rootObject->get("playing"))) {
            const auto total = std::max<size_t>(1, movie->timeline.frames.size());
            const auto current = std::clamp(avmNumber(rootObject->get("currentFrame")),
                                            1., double(total));
            rootObject->set("currentFrame", current);
            rootTick = uint64_t(current - 1.);
        } else {
            // The stage follows the same `determine_next_frame` rule as a placed
            // clip: a header that declares a single frame answers NextFrame::Same,
            // which stops the stage on the tick it runs (the morph fixture's
            // `avm1.clip._root.playing` answers false from tick 1), so the playhead
            // must not keep reporting itself as playing.
            if (rootObject == avm1Root && movie->timeline.frames.size() <= 1)
                rootObject->set("playing", false);
            // A loaded level clip reports the 1-based frame it is showing, but stays at frame 0
            // until its first player frame runs (movie_clip.rs:1356 determine_next_frame starts
            // at 0), so `frame` 0 answers 0 and later wraps the 1-based frame within the level's
            // frame count (the reference's `_level2` sequence was 0,1,2,3,1,2,3 for a 3-frame
            // level).
            rootObject->set("currentFrame",
                          levelSession
                              ? (frame == 0
                                     ? 0.
                                     : double((frame - 1) % movie->timeline.frames.size() + 1))
                              : double(frame % movie->timeline.frames.size() + 1));
        }
    }
    if (qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE"))
        Logger::global().scoped("session.timeline").debug(
            "root clock frame=" + std::to_string(frame) + " decodedTotal=" +
            std::to_string(movie->timeline.frames.size()) + " headerTotal=" +
            std::to_string(movie->swf.frames) + " rootTick=" + std::to_string(rootTick) +
            " playing=" + (avmTruthy(rootObject->get("playing")) ? "1" : "0"));
    refresh(rootObject, QTransform(), rootTick, frame, 0, false, true, true);
    if (collectRegularFrameEntries) {
        if (!regularFrameEntries.isEmpty()) {
            std::stable_sort(regularFrameEntries.begin(), regularFrameEntries.end(),
                             [](const RegularFrameEntry &a, const RegularFrameEntry &b) {
                                 if (a.sequence != b.sequence)
                                     return a.sequence > b.sequence;
                                 if (a.childEntry != b.childEntry)
                                     return !a.childEntry;
                                 return a.order < b.order;
                             });
            for (const auto &entry : regularFrameEntries) {
                DeferredFrameScript deferred;
                deferred.kind = DeferredFrameScript::Kind::Clip;
                deferred.order = ++avm1DeferredFrameScriptOrder;
                deferred.targetSession = this;
                deferred.target = entry.clip;
                deferred.frameIndex = entry.frameIndex;
                if (qEnvironmentVariableIsSet("NSR_TRACE_AVM1_ENTRY_QUEUE"))
                    Logger::global().scoped("avm1.queue").debug(
                        "push order=" + std::to_string(deferred.order) +
                        " source=regular key=" +
                        avmString(entry.clip->get("__timelineInstanceKey")).toStdString() +
                        " frame=" + std::to_string(entry.frameIndex + 1));
                avm1DeferredFrameScripts.push_back(deferred);
            }
        }
        drainDeferredFrameScripts();
    }
    // The stage's bounds pair answers its current display list, not the header RECT:
    // the reference's node.bounds(BoundsMode::Script) for a movie clip unions the
    // placed children's active-frame bounds through their placement matrices (leo56's
    // `_root` answers 789.1 px of content against a 400 px RECT; two 40 px boxes at
    // x=0 and x=100 union to 140 px; an all-empty display answers 0).
    if (rootObject == avm1Root) {
        qint64 minX = 0;
        qint64 minY = 0;
        qint64 maxX = 0;
        qint64 maxY = 0;
        bool stageSet = false;
        // The reference's node.bounds(BoundsMode::Script) recurses through the
        // display list, composing each child's 16.16 matrix into the chain
        // (`*matrix * child.base().matrix()`) and mapping each node's SELF
        // bounds through the composed matrix before unioning — so the
        // translation is Twips-rounded at every level, and a container
        // contributes its children's mapped AABBs, not its own static
        // character box.
        auto localMatrix = [](const AvmObjectPtr &child) {
            DisplayMatrix local{};
            if (child->contains("__matrixA")) {
                local.a = DisplayMatrix::fromRawFixed16(std::int32_t(avmNumber(child->get("__matrixA"))));
                local.b = DisplayMatrix::fromRawFixed16(std::int32_t(avmNumber(child->get("__matrixB"))));
                local.c = DisplayMatrix::fromRawFixed16(std::int32_t(avmNumber(child->get("__matrixC"))));
                local.d = DisplayMatrix::fromRawFixed16(std::int32_t(avmNumber(child->get("__matrixD"))));
                local.tx = std::int32_t(avmNumber(child->get("__matrixTx")) / 65536.);
                local.ty = std::int32_t(avmNumber(child->get("__matrixTy")) / 65536.);
            } else {
                // Script-set transforms decompose into x/y/scale/rotation props plus
                // the authored axis skew; the reference stores the translation as
                // Twips::from_pixels, so the bounds chain sees the x/y pair snapped
                // to the integer-Twips grid below.
                const auto propsMatrix = displayMatrixFromProperties(
                    child, avmNumber(child->get("x")), avmNumber(child->get("y")));
                local = DisplayMatrix{DisplayMatrix::fromFloat(propsMatrix.m11()),
                                      DisplayMatrix::fromFloat(propsMatrix.m12()),
                                      DisplayMatrix::fromFloat(propsMatrix.m21()),
                                      DisplayMatrix::fromFloat(propsMatrix.m22()),
                                      std::int32_t(std::llround(avmNumber(child->get("x")) * 20.)),
                                      std::int32_t(std::llround(avmNumber(child->get("y")) * 20.))};
            }
            return local;
        };
        struct BoundsAcc { qint64 minX = 0; qint64 minY = 0; qint64 maxX = 0; qint64 maxY = 0; bool set = false; };
        std::function<void(const AvmObjectPtr &, const DisplayMatrix &, BoundsAcc &, unsigned)> walk =
            [&](const AvmObjectPtr &parent, const DisplayMatrix &chain, BoundsAcc &acc, unsigned depth) {
                const auto characterId = uint16_t(std::clamp(
                    avmNumber(parent->get("characterId")), 0., 65535.));
                const auto currentFrame = std::max(1., avmNumber(parent->get("currentFrame")));
                const auto bounds = movie->characterBounds(
                    characterId, uint64_t(currentFrame - 1.));
                // A sprite is a container whose own character box is empty in
                // this model; the reference's bounds() unions the LIVE child
                // display list. Folding the character's authored frames here
                // keeps a stopped container's stale art in the pair (cf27: the
                // child advances to frame 2 while the parent sits on frame 1).
                const bool container = movie && movie->sprites.contains(characterId);
                if (!container && !bounds.isEmpty()) {
                    for (const auto &corner :
                         QVector<QPointF>{QPointF(bounds.left(), bounds.top()),
                                          QPointF(bounds.right(), bounds.top()),
                                          QPointF(bounds.left(), bounds.bottom()),
                                          QPointF(bounds.right(), bounds.bottom())}) {
                        const auto cornerX = std::int32_t(std::llround(corner.x() * 20.));
                        const auto cornerY = std::int32_t(std::llround(corner.y() * 20.));
                        const auto mappedX = qint64(chain.mapX(cornerX, cornerY));
                        const auto mappedY = qint64(chain.mapY(cornerX, cornerY));
                        if (!acc.set) {
                            acc.minX = acc.maxX = mappedX;
                            acc.minY = acc.maxY = mappedY;
                            acc.set = true;
                        } else {
                            acc.minX = std::min(acc.minX, mappedX);
                            acc.maxX = std::max(acc.maxX, mappedX);
                            acc.minY = std::min(acc.minY, mappedY);
                            acc.maxY = std::max(acc.maxY, mappedY);
                        }
                    }
                }
                if (depth >= 32)
                    return;
                for (size_t i = 0; i < parent->childCount(); ++i) {
                    const auto child = parent->childAt(i);
                    if (!child || !avmTruthy(child->get("__timelinePlaced")))
                        continue;
                    walk(child, chain.mul(localMatrix(child)), acc, depth + 1);
                }
            };
        BoundsAcc stage;
        walk(rootObject, DisplayMatrix{}, stage, 0);
        rootObject->set("width", stage.set ? double(stage.maxX - stage.minX) / 20. : 0.);
        rootObject->set("height", stage.set ? double(stage.maxY - stage.minY) / 20. : 0.);
        // Placement surface for the debug probes: `childCount` counts the children actually ON
        // the display list (a placement parsed but never bound stays parented with `__timelinePlaced`
        // false), and `childAt0`...`childAt15` carry each one's character id in render order. That
        // separates a level whose forward `ActionGotoFrame` (0x81, `docs/avm1-action-catalog.json:1281`)
        // never folded the stepped-over frames' placements in (`../RuffleTrace core/src/display_object/movie_clip.rs:1659-1764
        // accumulates the crossed frames' commands and applies them once) from one whose placement
        // is present but whose bounds stamp lags - the `avm1.clip._level3.width` 40 against the
        // reference's 290 in `level-empty-first-frame-demo.swf`. The stage root and the host root
        // are skipped: tests/runtime_tests.cpp pins ActionEnumerate over an object's enumerable keys.
        const auto stampChildSurface = [](AvmObjectPtr object) {
            if (!object)
                return;
            int placed = 0;
            for (size_t i = 0; i < object->childCount(); ++i) {
                const auto child = object->childAt(i);
                if (!child || (child->contains(QStringLiteral("__timelineOwner")) &&
                                !avmTruthy(child->get(QStringLiteral("__timelinePlaced")))))
                    continue;
                if (placed < 16)
                    object->set(QStringLiteral("childAt%1").arg(placed),
                                double(std::clamp(avmNumber(child->get(QStringLiteral("characterId"))),
                                                0., 65535.)));
                ++placed;
            }
            object->set(QStringLiteral("childCount"), double(placed));
        };
        // The AVM `_width`/`_height` getters answer local_bounds — the node's OWN
        // matrix composed into the live child chain — while the debug surface's
        // per-node pair answers bounds() with an identity chain (the reference
        // worker's `node.bounds(BoundsMode::Script)`). Keep both folds: a stopped
        // container's stale authored frame must not leak into the debug pair.
        std::function<void(const AvmObjectPtr &, const DisplayMatrix &, unsigned)> stampInstanceBounds =
            [&](const AvmObjectPtr &parent, const DisplayMatrix &chain, unsigned depth) {
                if (depth >= 32)
                    return;
                for (size_t i = 0; i < parent->childCount(); ++i) {
                    const auto child = parent->childAt(i);
                    if (!child || !avmTruthy(child->get("__timelinePlaced")) ||
                        !child->contains("__timelineOwner"))
                        continue;
                    const auto local = localMatrix(child);
                    // The reference's debug walk answers `local_to_global_matrix().tx/ty`,
                    // so the pair is composed from the live chain here rather than read
                    // back from the placement pass: a script that moved the PARENT after
                    // that pass still has to re-derive where its children sit (the set-
                    // property fixture's `marker#1.@1` answers 7 once `/marker._x = 7`
                    // ran, not the 0 its placement recorded).
                    const auto global = chain.mul(local);
                    child->set("__timelineDebugX", double(global.tx) / 20.);
                    child->set("__timelineDebugY", double(global.ty) / 20.);
                    BoundsAcc scriptAcc;
                    walk(child, local, scriptAcc, 0);
                    child->set("width", scriptAcc.set ?
                                            double(scriptAcc.maxX - scriptAcc.minX) / 20. : 0.);
                    child->set("height", scriptAcc.set ?
                                             double(scriptAcc.maxY - scriptAcc.minY) / 20. : 0.);
                    BoundsAcc debugAcc;
                    walk(child, DisplayMatrix{}, debugAcc, 0);
                    child->set("__timelineDebugBoundsWidth", debugAcc.set ?
                                                                 double(debugAcc.maxX - debugAcc.minX) / 20. : 0.);
                    child->set("__timelineDebugBoundsHeight", debugAcc.set ?
                                                                  double(debugAcc.maxY - debugAcc.minY) / 20. : 0.);
                    stampChildSurface(child);
                    stampInstanceBounds(child, global, depth + 1);
                }
            };
        stampInstanceBounds(rootObject, DisplayMatrix{}, 0);
        // The level session's own root IS the loaded level's clip, and its scalars are what the
        // host publishes under `avm1.clip._levelN`, so the count answers here; the stage root is
        // skipped because tests/runtime_tests.cpp pins ActionEnumerate over the root's enumerable
        // AVM1 keys.
        // The root object's own enumerable key set is pinned by tests/runtime_tests.cpp, so the
        // level clips below are stamped from the host's level map instead.
        for (auto it = avm1LoadedLevels.cbegin(); it != avm1LoadedLevels.cend(); ++it)
            if (it->levelObject)
                stampChildSurface(it->levelObject);
        if (qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE"))
            Logger::global().scoped("session.timeline").debug(
                "root bounds twips=" + std::to_string(stage.minX) + "," +
                std::to_string(stage.minY) + "," +
                std::to_string(stage.maxX - stage.minX) + "," +
                std::to_string(stage.maxY - stage.minY) +
                " set=" + std::to_string(stage.set) +
                " children=" + std::to_string(rootObject->childCount()));
    }
    if (!movie->timeline.frames.empty() && !avm2Runtimes.empty())
        avm2Runtimes.front()->executeTimelineFrame(
            rootObject, frameIndex(movie->timeline, rootTick, true));
    // Rebuild the recorded props-based overrides from the instances' CURRENT
    // transform properties after this refresh's frame scripts drained: the
    // reference composites the end-of-frame values, so a placement whose _x/_y
    // a same-frame script rewrote must render at the written coordinate
    // (SnakeMania's eggs/head inside the `game` container), and the draw pass
    // consumes the override as parent-space (`stored · parentWorld = world`).
    for (const auto &entry : propDrivenOverrides) {
        auto overrideIt = timelineFrameOverrides.find(entry.instanceKey);
        if (overrideIt == timelineFrameOverrides.end() || !overrideIt->matrix) {
            if (qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE"))
                Logger::global().scoped("session.timeline").debug(
                    "override refresh MISS key=" + entry.instanceKey.toStdString() +
                    " present=" +
                    (overrideIt == timelineFrameOverrides.end() ? "n" : "y"));
            continue;
        }
        TimelineRenderOverride refreshed;
        timelineMatrix(entry.base, entry.alpha, entry.visible, entry.instance, refreshed);
        if (!refreshed.matrix) {
            if (qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE"))
                Logger::global().scoped("session.timeline").debug(
                    "override refresh no-matrix key=" + entry.instanceKey.toStdString() +
                    " props=" + std::to_string(avmNumber(entry.instance->get("x"))) + "," +
                    std::to_string(avmNumber(entry.instance->get("y"))));
            continue;
        }
        if (qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE"))
            Logger::global().scoped("session.timeline").debug(
                "override refresh key=" + entry.instanceKey.toStdString() +
                " oldStored=" + std::to_string(overrideIt->matrix->dx()) + "," +
                std::to_string(overrideIt->matrix->dy()) +
                " newWorld=" + std::to_string(refreshed.matrix->dx()) + "," +
                std::to_string(refreshed.matrix->dy()) +
                " props=" + std::to_string(avmNumber(entry.instance->get("x"))) + "," +
                std::to_string(avmNumber(entry.instance->get("y"))));
        // Same authoritative source as the walk's store above: the reference's
        // single fixed16 display matrix for the instance (post-script writes).
        const auto cached = cacheMatrix(entry.instance);
        overrideIt->matrix = cached ? *cached : *refreshed.matrix;
    }
    // Live runtime clones publish their authored subtree's playhead LAST, after
    // this refresh's frame scripts and deferred entries drained: a `cloneSprite`
    // running in a same-frame script registers a fresh clip the reference renders
    // at that clip's frame 1 on the SAME player tick, so publishing before the
    // drain would show every duplicate one frame late. Publication is driven
    // from the Session's own clone list rather than the placement recursion
    // above, which only descends while the stage keeps advancing its
    // placements: the reference's `clip_exec_list` runs every registered
    // clip's `run_frame_avm1` once per enter_frame regardless of the stage's
    // own clock (`../RuffleTrace/core/src/avm1/runtime.rs:510-544` gates only
    // on the clip's own `playing`), so SnakeMania's body duplicates keep
    // walking after the stage parks. A clone detached by `RemoveObject` or a
    // depth replacement answers a null `parent` property (AvmObject::removeChild
    // at src/avm2.cpp:607-616 clears it), which is how dead entries leave the
    // list; creation order lets a later duplicate at the same depth win.
    if (advanceChildren && !onlySubtree) {
        for (auto cloneIt = avm1DynamicClones.begin(); cloneIt != avm1DynamicClones.end();) {
            const auto clone = cloneIt->lock();
            const auto parentValue = clone ? clone->get("parent") : AvmValue{};
            if (!clone || !std::get_if<AvmObjectPtr>(&parentValue))
                cloneIt = avm1DynamicClones.erase(cloneIt);
            else {
                if (qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE"))
                    Logger::global().scoped("session.clone.walk").debug(
                        "prefix=runtime:" +
                        std::to_string(uint16_t(std::clamp(
                            avmNumber(clone->get(QStringLiteral("characterId"))), 0., 65535.))) +
                        ":" + std::to_string(qint64(avmNumber(clone->get(
                            QStringLiteral("__timelineDepth"))))) +
                        " birth=" + std::to_string(avmNumber(clone->get(
                            QStringLiteral("__runtimeSubtreeSequence")))) +
                        " seq=" + std::to_string(simulationFrameSequence));
                publishRuntimeSubtreePlayhead(clone);
                ++cloneIt;
            }
        }
    }
    ++renderRevision;
}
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
                if (sprite != movie->sprites.cend() && !sprite->frames.empty()) {
                    const auto total = sprite->frames.size();
                    const auto requested = int64_t(std::trunc(
                        avmNumber(child->get("currentFrame")) - 1.));
                    const auto localFrame = size_t(std::clamp<int64_t>(
                        requested, 0, int64_t(total - 1)));
                    const bool hasLastFrame = child->contains("__timelineLastSoundFrame");
                    const auto lastFrame = int64_t(std::trunc(
                        avmNumber(child->get("__timelineLastSoundFrame"))));
                    if (!hasLastFrame || lastFrame != int64_t(localFrame)) {
                        for (const auto &cue : sprite->frameSounds.value(localFrame))
                            if (movie->sounds.contains(cue.soundId)) {
                                timelineSoundEvents.push_back(timelineSoundEvent(cue));
                                if ((id == 30 || id == 90 || id == 204 || id == 234 ||
                                     id == 408 || id == 500) &&
                                    qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE_LEO"))
                                    Logger::global().scoped("session.timeline").debug(
                                        "nested cue instance=" +
                                        avmString(child->get("__timelineInstanceKey"))
                                            .toStdString() +
                                        " sprite=" + std::to_string(id) + " frame=" +
                                        std::to_string(localFrame + 1) + " sound=" +
                                        std::to_string(cue.soundId));
                            }
                        child->set("__timelineLastSoundFrame", double(localFrame));
                    }
                }
            }
            queueSpriteSounds(child, active);
        }
    };
    queueSpriteSounds(avm1Root, true);

    if (frame == 0 && movie->timeline.streamSoundIndex &&
        *movie->timeline.streamSoundIndex < movie->streamSounds.size() &&
        isPlayableSoundFormat(
            movie->streamSounds[*movie->timeline.streamSoundIndex].format)) {
        SoundEvent event;
        event.action = QStringLiteral("start");
        event.assetId = *movie->timeline.streamSoundIndex;
        event.stream = true;
        timelineSoundEvents.push_back(std::move(event));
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
void Session::creditLoadedLevelEntry() {
    // A loaded level clip is its own clip in the host's clip_exec_list (`../RuffleTrace core/src/avm1/
    // runtime.rs:510-527`), so the player's next frame runs it through `run_frame_avm1`, whose `if
    // self.playing()` guard credits an entry before its tag pass (`core/src/display_object/movie_clip.rs
    // :453-472`). The level's frame-1 actions run later from that list pass, so here only the counter
    // moves: re-running the level's frame scripts at load duplicates its block in the trace.
    if (paused && pauseReason == PauseReason::Game)
        return;
    if (avm1Root && avmNumber(avm1Root->get("playing")) == 0.)
        return;
    ++avm1FrameEntries;
}

bool Session::runFrameScript(uint64_t frame, bool playerFrameEntry) {
    if (!movie)
        return true;
    // The reference counts this inside `if self.playing()` in `run_frame_avm1` (`../RuffleTrace
    // core/src/display_object/movie_clip.rs:453-472`, the counter itself declared on the clip's o
    // wned data at `:207-212` and `:236-250`), so a clip that is NOT playing accrues no entry even whe
    // n the player still visits it and rebuilds its display list. That is what holds rabbitkiller's
    // `avm1.clip._level2.frameEntries` at 4 while its clock keeps being re-armed by the host's
    // `SetTarget _levelN` + `GotoFrame 0` + `Play`, where NSR drove the same counter to 88-90.
    if (qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE"))
        Logger::global().scoped("session.entry").debug(
            "entry guard: playerFrameEntry=" + std::to_string(int(playerFrameEntry)) +
            " forced=" + std::to_string(int(avm1ForcedFrameEntry)) +
            " paused=" + std::to_string(int(paused)) +
            " pauseReason=" + (paused
                ? (pauseReason == PauseReason::Game ? std::string("Game") : std::string("Other"))
                : std::string("none")) +
            " playing=" + std::to_string(avm1Root ? avmNumber(avm1Root->get("playing")) : -1.) +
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
    if (!levelEntryAlreadyThisHost && (playerFrameEntry || avm1ForcedFrameEntry) && (avm1ForcedFrameEntry || !paused || pauseReason != PauseReason::Game) &&
        (avm1ForcedFrameEntry || !avm1Root || avmNumber(avm1Root->get("playing")) != 0. || avm1FrameEntries == 0ULL)) {
        ++avm1FrameEntries;
        if (levelHost) {
            avm1LevelEntryCreditedThisHost = true;
            avm1LevelEntryHostSequence = levelHost->simulationFrameSequence;
        }
    }
    const auto scripts = movie->timeline.frames.empty()
                             ? QVector<QByteArray>{}
                             : movie->timeline.frameScripts.value(
                                   frame % movie->timeline.frames.size());
    if (!scripts.isEmpty() && qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE"))
        Logger::global().scoped("session.timeline").debug(
            "executing " + std::to_string(scripts.size()) + " AVM1 frame scripts at frame " +
            std::to_string(frame + 1));
    // The root frame's DoAction tags are separate player actions on one queue: a
    // goto queued by tag 1 must not drain before tag 2 has queued its own goto.
    const bool previousDefer = avm1DeferFrameScriptDrain;
    avm1DeferFrameScriptDrain = true;
    bool complete = true;
    for (const auto &bytes : scripts) {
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
    if (qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE"))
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
    if (!previousDefer && !avm1DrainingDeferredFrameScripts)
        drainDeferredFrameScripts();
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
        if (qEnvironmentVariableIsSet("NSR_TRACE_INPUT"))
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
        for (auto placementIt = timeline.frames[frame].cbegin();
             placementIt != timeline.frames[frame].cend(); ++placementIt) {
            const auto &placement = placementIt.value();
            const auto key = timelineInstanceKey(parentKey, placementIt.key(), placement);
            auto child = avm1TimelineInstances.value(key);
            if (!child || !avmTruthy(child->get("__timelinePlaced")))
                continue;
            if (visited.contains(key))
                continue;
            visited.insert(key);
            if (placement.id == 150 &&
                qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE")) {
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
