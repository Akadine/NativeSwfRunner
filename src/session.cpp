#include "session.h"
#include "artifact.h"
#include "audio.h"
#include "avm2.h"
#include "logger.h"
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QPainter>
#include <QJsonDocument>
#include <QCryptographicHash>
#include <QSaveFile>
#include <cmath>
#include <chrono>
#include <functional>
#include <iterator>
#include <numbers>
#include <QJsonArray>
namespace nsr {
static int keyCodeForInput(const QString &value) {
    bool numeric = false;
    auto code = value.toInt(&numeric);
    if (numeric) {
        // Qt key values are used by the display surface; normalize the
        // navigation keys to Flash's legacy keyCode values.
        switch (code) {
        case 0x01000012: return 37; // Qt::Key_Left
        case 0x01000013: return 39; // Qt::Key_Right
        case 0x01000014: return 38; // Qt::Key_Up
        case 0x01000015: return 40; // Qt::Key_Down
        case 0x01000004: return 13; // Qt::Key_Return
        case 0x01000005: return 27; // Qt::Key_Escape
        case 0x01000001: return 8;  // Qt::Key_Backspace
        case 0x01000009: return 9;  // Qt::Key_Tab
        default: return code;
        }
    }
    const auto key = value.toUpper();
    if (key == "LEFT") return 37;
    if (key == "RIGHT") return 39;
    if (key == "UP") return 38;
    if (key == "DOWN") return 40;
    if (key == "ENTER" || key == "RETURN") return 13;
    if (key == "ESC" || key == "ESCAPE") return 27;
    if (key == "BACKSPACE") return 8;
    if (key == "TAB") return 9;
    if (key == "SPACE") return 32;
    if (key.size() == 1 && key[0].isLetterOrNumber())
        return key[0].toLatin1() >= 'a' && key[0].toLatin1() <= 'z'
                   ? key[0].toLatin1() - 'a' + 'A'
                   : key[0].toLatin1();
    return 0;
}
static bool buttonConditionMatches(const ClipActionSet &set, uint32_t mask) {
    if (set.eventFlags & mask)
        return true;
    const auto condition = set.conditionFlags;
    if (!condition)
        return false;
    if (mask == 2u)
        return (condition & 0xff00u) != 0;
    // Keep the raw ButtonCondAction transitions available for producers that
    // use aliases not represented by the normalized dispatch mask.
    if (mask == 16u)
        return (condition & (0x0001u | 0x0020u | 0x0080u)) != 0;
    if (mask == 32u)
        return (condition & (0x0002u | 0x0010u)) != 0;
    if (mask == 8u)
        return (condition & (0x0004u | 0x0020u)) != 0;
    if (mask == 4u)
        return (condition & 0x0008u) != 0;
    if (mask == 128u)
        return (condition & 0x0040u) != 0;
    return false;
}
static QTransform timelineMatrix(const QTransform &base, double baseAlpha, bool baseVisible,
                                 const AvmObjectPtr &instance,
                                 TimelineRenderOverride &override) {
    const auto observeNumber = [&](const QString &property, double baseValue) {
        const auto observedName = QStringLiteral("__timelineObserved_") + property;
        const auto changedName = QStringLiteral("__timelineChanged_") + property;
        const auto current = avmNumber(instance->get(property));
        const auto observed = avmNumber(instance->get(observedName));
        if (instance->contains(observedName) && std::abs(current - observed) > 1e-6)
            instance->set(changedName, true);
        const auto changed = avmTruthy(instance->get(changedName));
        const auto value = changed ? current : baseValue;
        if (!changed)
            instance->set(property, value);
        instance->set(observedName, value);
        if (changed)
            return std::optional<double>(value);
        return std::optional<double>{};
    };
    const auto baseScaleX = std::hypot(base.m11(), base.m12());
    const auto baseScaleY = std::hypot(base.m21(), base.m22());
    const auto baseRotation = std::atan2(base.m12(), base.m11()) * 180. / std::numbers::pi;
    const auto x = observeNumber(QStringLiteral("x"), base.dx());
    const auto y = observeNumber(QStringLiteral("y"), base.dy());
    const auto scaleX = observeNumber(QStringLiteral("scaleX"), baseScaleX);
    const auto scaleY = observeNumber(QStringLiteral("scaleY"), baseScaleY);
    const auto rotation = observeNumber(QStringLiteral("rotation"), baseRotation);
    const auto hasTransformOverride = x || y || scaleX || scaleY || rotation;
    const auto visibleName = QStringLiteral("__timelineObserved_visible");
    const auto currentVisible = avmTruthy(instance->get("visible"));
    if (instance->contains(visibleName) && currentVisible != avmTruthy(instance->get(visibleName)))
        instance->set("__timelineChanged_visible", true);
    if (avmTruthy(instance->get("__timelineChanged_visible")))
        override.visible = currentVisible;
    else {
        instance->set("visible", baseVisible);
        instance->set(visibleName, baseVisible);
    }
    const auto alphaName = QStringLiteral("__timelineObserved_alpha");
    const auto currentAlpha = avmNumber(instance->get("alpha"));
    if (instance->contains(alphaName) && std::abs(currentAlpha - avmNumber(instance->get(alphaName))) > 1e-6)
        instance->set("__timelineChanged_alpha", true);
    if (avmTruthy(instance->get("__timelineChanged_alpha")))
        override.alpha = std::clamp(currentAlpha, 0., 1.);
    else {
        instance->set("alpha", baseAlpha);
        instance->set(alphaName, baseAlpha);
    }
    if (!hasTransformOverride)
        return base;
    const auto sx = scaleX.value_or(baseScaleX);
    const auto sy = scaleY.value_or(baseScaleY);
    const auto radians = rotation.value_or(baseRotation) * std::numbers::pi / 180.;
    const auto c = std::cos(radians);
    const auto s = std::sin(radians);
    const auto tx = x.value_or(base.dx());
    const auto ty = y.value_or(base.dy());
    override.matrix = QTransform(c * sx, s * sx, -s * sy, c * sy, tx, ty);
    return *override.matrix;
}
static void initializeTimelineProperties(const AvmObjectPtr &instance,
                                         const QTransform &matrix, double alpha, bool visible) {
    const auto scaleX = std::hypot(matrix.m11(), matrix.m12());
    const auto scaleY = std::hypot(matrix.m21(), matrix.m22());
    const auto rotation = std::atan2(matrix.m12(), matrix.m11()) * 180. / std::numbers::pi;
    for (const auto &[name, value] :
         {std::pair<QString, double>{QStringLiteral("x"), matrix.dx()},
          {QStringLiteral("y"), matrix.dy()}, {QStringLiteral("scaleX"), scaleX},
          {QStringLiteral("scaleY"), scaleY}, {QStringLiteral("rotation"), rotation},
          {QStringLiteral("alpha"), alpha}}) {
        instance->set(name, value);
        instance->set(QStringLiteral("__timelineObserved_") + name, value);
    }
    instance->set("visible", visible);
    instance->set("__timelineObserved_visible", visible);
}
static bool restoreCompilationPlan(const QJsonObject &plan, std::vector<Abc> &files) {
    if (plan.isEmpty() || !plan.value("methods").isArray())
        return false;
    const auto methods = plan.value("methods").toArray();
    size_t bodyCount = 0;
    for (const auto &file : files)
        bodyCount += file.bodies.size();
    if (methods.size() != int(bodyCount))
        return false;
    for (const auto &value : methods) {
        const auto object = value.toObject();
        const auto abc = object.value("abc").toInt(-1);
        const auto method = object.value("method").toInt(-1);
        if (abc < 0 || abc >= int(files.size()) || method < 0)
            return false;
        auto body = std::find_if(files[size_t(abc)].bodies.begin(), files[size_t(abc)].bodies.end(),
                                 [method](const Body &candidate) {
                                     return candidate.method == uint32_t(method);
                                 });
        if (body == files[size_t(abc)].bodies.end())
            return false;
        const auto encoded = object.value("code").toString();
        const auto code = QByteArray::fromBase64(encoded.toLatin1());
        if (encoded.isEmpty() || code.isEmpty())
            return false;
        body->code = code;
    }
    return true;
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

void Session::open(const QString &path) {
    auto logger = Logger::global().scoped("session");
    executionStart = std::chrono::steady_clock::now();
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
    logPhase("parse");
    logger.debug("startup assets: AVM1 frame scripts=" +
                 std::to_string(next->frameScripts.size()) +
                 " init actions=" + std::to_string(next->initActions.size()) +
                 " AVM2 blocks=" + std::to_string(next->abc.size()) +
                 " buttons=" + std::to_string(next->buttonAssets.size()));
    if (qEnvironmentVariableIsSet("NSR_TRACE_INPUT")) {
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
    const auto persistedPlan = artifact.codeCurrent
                                   ? GameArtifactManager().readCompilationPlan(path)
                                   : QJsonObject{};
    const bool loadedPlan = restoreCompilationPlan(persistedPlan, persistedFiles);
    logger.info(std::string("SWF code artifact: ") +
                (loadedPlan ? "validated serialized methods loaded" : "fresh method compilation"));
    auto jit = std::make_unique<NativeCompiler>();
    auto result = jit->compile(loadedPlan ? persistedFiles : next->abc);
    logPhase("compile");
    GameArtifactManager().recordCompilation(path, result, loadedPlan ? persistedFiles : next->abc);
    bool allowed = next->complete;
    // Large producer exports frequently contain isolated malformed optional
    // text/font/sprite assets while their root timeline and AVM2 startup are
    // still valid. Keep those movies runnable in degraded mode, but require
    // a substantial corpus movie so small malformed fixtures remain rejected.
    size_t methodCount = 0;
    for (const auto &abc : next->abc)
        methodCount += size_t(abc.bodies.size());
    const auto largeMovie = next->swf.body.size() > Movie::kDegradedRecoveryBytes;
    if (!allowed && (methodCount > 1000 || largeMovie) && !next->timeline.frames.empty()) {
        const auto recoverable = std::all_of(
            next->warnings.cbegin(), next->warnings.cend(), [](const QString &message) {
                return message.startsWith("DefineText ") || message.startsWith("Font ") ||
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
            logger.warn("allowing degraded large-movie playback after recoverable asset diagnostics");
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
    const auto allowNetwork = qEnvironmentVariable("NSR_ALLOW_NETWORK") == QStringLiteral("1");
    for (const auto &runtime : nextAvm2Runtimes)
        runtime->setNetworkFallbackEnabled(allowNetwork);
    if (next->scripts) {
        if (next->abc.empty() && next->frameScriptsAt(0).isEmpty() && next->initActions.isEmpty())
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
            if (!abc.classes && !abc.hasTraits) {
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
                jit->invoke(i, init);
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
                        const auto world = parentWorld * nested.matrix;
                        initializeTimelineProperties(child, world, nested.alpha, nested.visible);
                        if (!nested.instanceName.isEmpty()) {
                            child->set("name", nested.instanceName);
                            parent->set(nested.instanceName, child);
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
                            (*root)->set(placement.instanceName, child);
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
    movie = std::move(next);
    avm2Runtimes = std::move(nextAvm2Runtimes);
    for (const auto &runtime : avm2Runtimes)
        if (runtime)
            runtime->advanceNestedTimelines(0);
    refreshBoundTimeline(0);
    timers.clear();
    compiler = std::move(jit);
    compilation = std::move(result);
    compilationPlanLoaded = loadedPlan;
    tick = 0;
    fractional = 0;
    profileFrameCount = 0;
    profileRenderCount = 0;
    // Input state belongs to the loaded movie. Do not carry a held pointer
    // or queued events across an open, since that would suppress the first
    // button transition in the new movie and deliver stale launcher input.
    pointerPressed = false;
    pointerButtonTarget = 0;
    pressedButtonTarget = 0;
    input.clear();
    avm1Globals.clear();
    avm1Globals.insert(QStringLiteral("ACTIVATED"), true);
    playable = allowed;
    paused = !allowed;
    pauseReason = allowed ? PauseReason::Runner : PauseReason::Unsupported;
    if (allowed) {
        for (auto it = movie->initActions.cbegin(); it != movie->initActions.cend(); ++it) {
            try {
                const auto records = Movie::decodeActionRecords(it.value());
                if (!executeActionRecords(records))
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
    if (allowed && !dispatchClipActions(128u) && !movie->warnings.contains("Unsupported load ClipAction"))
        movie->warnings << "Unsupported load ClipAction";
    if (allowed && !dispatchClipActions(0x4000u) && !movie->warnings.contains("Unsupported initialize ClipAction"))
        movie->warnings << "Unsupported initialize ClipAction";
    if (allowed && !dispatchClipActions(0x10000u) && !movie->warnings.contains("Unsupported construct ClipAction"))
        movie->warnings << "Unsupported construct ClipAction";
    if (allowed && !runFrameScript(0)) {
        if (!movie->warnings.contains("Unsupported frame-script action"))
            movie->warnings << "Unsupported frame-script action";
        playable = false;
        paused = true;
        pauseReason = PauseReason::Unsupported;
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

QImage Session::renderFrame(QSize size, int asset) const {
    if (!movie)
        return {};
    const bool profileFrames = qEnvironmentVariableIsSet("NSR_PROFILE_FRAMES");
    const auto renderStart = profileFrames ? std::chrono::steady_clock::now()
                                           : std::chrono::steady_clock::time_point{};
    auto renderTick = tick;
    if (asset < 0 && !avm2Runtimes.empty() && !movie->timeline.frames.empty()) {
        const auto rootValue = avm2Runtimes.front()->globalProperty("root");
        const auto root = std::get_if<AvmObjectPtr>(&rootValue);
        if (root && *root && avmTruthy((*root)->get("__timelineExplicitFrame")))
            renderTick = uint64_t(std::clamp(avmNumber((*root)->get("currentFrame")), 1.,
                                            double(movie->timeline.frames.size())) - 1.);
    }
    QVector<RuntimeRenderItem> runtimeItems;
    if (asset < 0 && !avm2Runtimes.empty()) {
        const auto rootValue = avm2Runtimes.front()->globalProperty("root");
        const auto root = std::get_if<AvmObjectPtr>(&rootValue);
        if (root && *root) {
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
                    auto local = QTransform();
                    const auto sx = child->contains("scaleX")
                                        ? avmNumber(child->get("scaleX")) : 1.;
                    const auto sy = child->contains("scaleY")
                                        ? avmNumber(child->get("scaleY")) : 1.;
                    const auto radians = avmNumber(child->get("rotation")) *
                                         std::numbers::pi / 180.;
                    const auto c = std::cos(radians), s = std::sin(radians);
                    local = QTransform(c * sx, s * sx, -s * sy, c * sy,
                                        avmNumber(child->get("x")), avmNumber(child->get("y")));
                    const bool isTimelineBound = child->contains("__timelineOwner");
                    const auto world = isTimelineBound ? local : parentMatrix * local;
                    const auto childAlpha = child->contains("alpha")
                                                ? avmNumber(child->get("alpha")) : 1.;
                    const auto alpha = parentAlpha * std::clamp(childAlpha, 0., 1.);
                    const auto visible = parentVisible &&
                                         (!child->contains("visible") || avmTruthy(child->get("visible")));
                    if (visible && !isTimelineBound &&
                        avmTruthy(child->get("__runtimeCreatedDisplayObject"))) {
                        const auto id = classId(child);
                        if (id)
                            runtimeItems.push_back({id,
                                uint64_t(std::max(0., avmNumber(child->get("currentFrame")) - 1.)),
                                world, alpha});
                    }
                    collect(child, world, alpha, visible, depth + 1);
                }
            };
            collect(*root, QTransform(), 1., true, 0);
        }
    }
    if (qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE")) {
        QStringList ids;
        for (const auto &item : runtimeItems)
            ids << QString::number(item.characterId) + "@" +
                       QString::number(item.matrix.dx(), 'f', 1) + "," +
                       QString::number(item.matrix.dy(), 'f', 1);
        Logger::global().scoped("session.timeline").debug(
            "runtime render items=" + std::to_string(runtimeItems.size()) +
            " id@position=" + ids.join(',').toStdString());
    }
    auto frame = movie->render(renderTick, size, asset, &timelineFrameOverrides, runtimeItems);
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
    fractional = 0;
    profileFrameCount = 0;
    profileRenderCount = 0;
    paused = true;
    pauseReason = PauseReason::Startup;
    playable = false;
    pointerPressed = false;
    pointerButtonTarget = 0;
    pressedButtonTarget = 0;
    avm1Globals.clear();
    timelineSoundEvents.clear();
    timelineFrameOverrides.clear();
}
AvmValue Session::avm2GlobalProperty(size_t runtime, const QString &name) const {
    if (runtime >= avm2Runtimes.size() || !avm2Runtimes[runtime])
        return std::monostate{};
    return avm2Runtimes[runtime]->globalProperty(name);
}
AvmValue Session::avm1GlobalProperty(const QString &name) const {
    return avm1Globals.value(name, AvmValue(std::monostate{}));
}

QByteArray Session::debugStateDigest() const {
    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(QByteArray::number(tick));
    hash.addData(paused ? "paused" : "running");
    for (const auto &runtime : avm2Runtimes)
        if (runtime)
            hash.addData(runtime->stateDigest());
    return hash.result().toHex();
}

QJsonObject Session::debugScalarState() const {
    QJsonObject result;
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
    return events;
}
void Session::refreshBoundTimeline(uint64_t frame) {
    timelineFrameOverrides.clear();
    if (!movie || avm2Runtimes.empty())
        return;
    const auto rootValue = avm2Runtimes.front()->globalProperty("root");
    const auto root = std::get_if<AvmObjectPtr>(&rootValue);
    if (!root || !*root)
        return;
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
    std::function<void(const AvmObjectPtr &, const QTransform &, uint64_t, unsigned)> refresh;
    refresh = [&](const AvmObjectPtr &parent, const QTransform &parentWorld,
                  uint64_t localTick, unsigned depth) {
        if (!parent || depth > 32)
            return;
        const auto parentVisible = !parent->contains("visible") || avmTruthy(parent->get("visible"));
        const auto parentPath = parent == *root
                                   ? QStringLiteral("root")
                                   : avmString(parent->get("__timelineInstanceKey"));
        for (size_t i = 0; i < parent->childCount(); ++i) {
            const auto child = parent->childAt(i);
            if (!child)
                continue;
            const auto idValue = child->get("characterId");
            const auto id = uint16_t(std::clamp(avmNumber(idValue), 0., 65535.));
            const auto owner = uint16_t(std::clamp(
                avmNumber(child->get("__timelineOwner")), 0., 65535.));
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
            if (timeline && id && !timeline->frames.empty()) {
                const auto index = frameIndex(*timeline, localTick, owner == 0);
                const auto wantedName = avmString(child->get("__timelineInstanceName"));
                const auto wantedKey = avmString(child->get("__timelineInstanceKey"));
                const auto &placements = timeline->frames[index];
                for (auto placementIt = placements.cbegin(); placementIt != placements.cend();
                     ++placementIt) {
                    const auto &placement = placementIt.value();
                    if (placement.id != id ||
                        (!wantedName.isEmpty() && placement.instanceName != wantedName))
                        continue;
                    const bool wasPlaced = avmTruthy(child->get("__timelinePlaced"));
                    const auto instanceKey = timelineInstanceKey(parentPath, placementIt.key(),
                                                                 placement);
                    if (!wantedKey.isEmpty() && instanceKey != wantedKey)
                        continue;
                    child->set("__timelineInstanceKey", instanceKey);
                    child->set("__timelinePlaced", true);
                    if (!wasPlaced)
                        child->set("__timelinePlayheadStarted", false);
                    placementAgeStarted = localTick >= placement.birth;
                    const auto stageValue = parent->get("stage");
                    const auto stage = std::get_if<AvmObjectPtr>(&stageValue);
                    child->setOnStage(parent->onStage(), stage ? *stage : AvmObjectPtr{});
                    TimelineRenderOverride renderOverride;
                    const auto worldBase = parentWorld * placement.matrix;
                    world = timelineMatrix(worldBase, placement.alpha, placement.visible,
                                           child, renderOverride);
                    if (renderOverride.matrix) {
                        bool invertible = false;
                        const auto inverseParent = parentWorld.inverted(&invertible);
                        if (invertible)
                            renderOverride.matrix = inverseParent * *renderOverride.matrix;
                    }
                    objectVisible = parentVisible &&
                                    (renderOverride.visible.value_or(placement.visible));
                    child->set("__timelineWorldX", world.dx());
                    child->set("__timelineWorldY", world.dy());
                    childTick = localTick >= placement.birth ? localTick - placement.birth : 0;
                    placed = true;
                    renderOverride.frame = childTick;
                    timelineFrameOverrides.insert(instanceKey, renderOverride);
                    break;
                }
                if (!placed && child->contains("__timelineOwner")) {
                    child->set("__timelinePlaced", false);
                    child->setOnStage(false);
                    continue;
                }
            }
            const auto sprite = movie->sprites.constFind(id);
            if (sprite != movie->sprites.cend() && !sprite->frames.empty()) {
                const auto total = sprite->frames.size();
                child->set("totalFrames", double(total));
                const bool explicitFrame = avmTruthy(child->get("__timelineExplicitFrame"));
                auto current = std::clamp(avmNumber(child->get("currentFrame")), 1.,
                                          double(total));
                const auto lastTick = uint64_t(std::max(
                    0., avmNumber(child->get("__timelineLastSessionTick"))));
                const bool playheadStarted = avmTruthy(child->get("__timelinePlayheadStarted"));
                if (!playheadStarted) {
                    if (!explicitFrame)
                        current = 1.;
                    if (placementAgeStarted)
                        child->set("__timelinePlayheadStarted", true);
                } else if (avmTruthy(child->get("playing")) && frame > lastTick) {
                    current = double((uint64_t(current - 1.) + frame - lastTick) % total + 1);
                }
                child->set("currentFrame", current);
                child->set("__timelineLastSessionTick", double(frame));
                // Each placed MovieClip owns its playhead. A stopped parent
                // selects which child instances exist, but does not freeze a
                // playing child's local timeline.
                childTick = uint64_t(current - 1.);
                const auto instanceKey = avmString(child->get("__timelineInstanceKey"));
                if (!instanceKey.isEmpty())
                    timelineFrameOverrides[instanceKey].frame = childTick;
                if (qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE") &&
                    (id == 1982 || id == 451 || id == 450))
                    Logger::global().scoped("session.timeline").debug(
                        "instance=" + std::to_string(id) + " key=" +
                        instanceKey.toStdString() + " session=" + std::to_string(frame) +
                        " local=" + std::to_string(childTick) + " frame=" +
                        std::to_string(uint64_t(avmNumber(child->get("currentFrame")))) +
                        " playing=" + (avmTruthy(child->get("playing")) ? "1" : "0") +
                        " explicit=" + (explicitFrame ? "1" : "0"));
            }
            refresh(child, world, childTick, depth + 1);
            if (placed && objectVisible) {
                const auto sprite = movie->sprites.constFind(id);
                if (sprite != movie->sprites.cend() && !sprite->frames.empty())
                    avm2Runtimes.front()->executeTimelineFrame(child, childTick % sprite->frames.size());
            }
        }
    };
    auto rootTick = frame;
    if (avmTruthy((*root)->get("__timelineExplicitFrame"))) {
        const auto total = std::max<size_t>(1, movie->timeline.frames.size());
        auto current = std::clamp(avmNumber((*root)->get("currentFrame")), 1., double(total));
        const auto lastTick = uint64_t(std::max(
            0., avmNumber((*root)->get("__timelineLastSessionTick"))));
        const bool hasLastTick = (*root)->contains("__timelineLastSessionTick");
        if (hasLastTick && avmTruthy((*root)->get("playing")) && frame > lastTick)
            current = double((uint64_t(current - 1.) + frame - lastTick) % total + 1);
        (*root)->set("currentFrame", current);
        (*root)->set("__timelineLastSessionTick", double(frame));
        rootTick = uint64_t(current - 1.);
    } else if (!movie->timeline.frames.empty()) {
        (*root)->set("currentFrame", double(frame % movie->timeline.frames.size() + 1));
    }
    refresh(*root, QTransform(), rootTick, 0);
    if (!movie->timeline.frames.empty())
        avm2Runtimes.front()->executeTimelineFrame(
            *root, frameIndex(movie->timeline, rootTick, true));
}
void Session::queueFrameSounds(uint64_t frame) {
    if (!movie)
        return;
    const auto sounds = movie->frameSounds.value(frame);
    for (const auto id : sounds)
        if (movie->sounds.contains(id))
            timelineSoundEvents.push_back({QStringLiteral("start"), id, 0., 1., 0.});
    if (frame == 0 && !movie->streamSounds.isEmpty() &&
        isPlayableSoundFormat(movie->streamSounds.front().format))
        timelineSoundEvents.push_back({QStringLiteral("start"), 0, 0., 1., 0., true});
}
void Session::queueButtonSounds(uint16_t buttonId, int transition) {
    if (!movie || transition < 0)
        return;
    const auto sounds = movie->buttonSounds.value(buttonId);
    if (transition >= sounds.size())
        return;
    const auto soundId = sounds[transition];
    if (soundId && movie->sounds.contains(soundId))
        timelineSoundEvents.push_back({QStringLiteral("start"), soundId, 0., 1., 0.});
}
bool Session::runFrameScript(uint64_t frame) {
    if (!movie)
        return true;
    const auto scripts = movie->frameScriptsAt(frame);
    if (!scripts.isEmpty())
        Logger::global().scoped("session.timeline").debug(
            "executing " + std::to_string(scripts.size()) + " AVM1 frame scripts at frame " +
            std::to_string(frame + 1));
    for (const auto &bytes : scripts) {
        QVector<ActionRecord> records;
        try {
            records = Movie::decodeActionRecords(bytes);
        } catch (const std::exception &e) {
            Logger::global().scoped("avm1").debug(std::string("action decode failed: ") + e.what());
            return false;
        }
        if (!executeActionRecords(records))
            return false;
    }
    return true;
}
bool Session::executeActionRecords(const QVector<ActionRecord> &records) {
    qsizetype index = 0;
    std::vector<AvmValue> stack;
    std::vector<AvmValue> registers(256);
    const auto pop = [&]() {
        if (stack.empty())
            throw std::runtime_error("AVM1 stack underflow");
        auto value = stack.back();
        stack.pop_back();
        return value;
    };
    const auto branch = [&records, &index](const ActionRecord &record) {
        if (record.payload.size() != 2)
            throw std::runtime_error("AVM1 malformed branch action");
        const auto offset = int16_t(uint16_t(uint8_t(record.payload[0])) |
                                    (uint16_t(uint8_t(record.payload[1])) << 8));
        const auto target = int64_t(record.offset) + 3 + record.payload.size() + offset;
        const auto targetIt = std::find_if(records.cbegin(), records.cend(),
                                           [target](const ActionRecord &candidate) {
                                               return candidate.offset == target;
                                           });
        if (target < 0 || targetIt == records.cend())
            throw std::runtime_error("AVM1 branch target is outside action block");
        index = targetIt - records.cbegin();
    };
    while (index < records.size()) {
        const auto &record = records[index];
        const auto opcode = record.opcode;
        const auto &payload = record.payload;
        switch (opcode) {
        case 0x01: // reserved/no-op action emitted by some button records
            break;
        case 0x04: ++tick; break; // nextFrame
        case 0x05: tick = tick ? tick - 1 : 0; break; // prevFrame
        case 0x06: paused = false; break; // play
        case 0x07: paused = true; pauseReason = PauseReason::Game; break; // stop
        case 0x17: pop(); break; // pop
        case 0x1c: { // getVariable
            const auto name = avmString(pop());
            stack.push_back(avm1Globals.value(name, AvmValue(std::monostate{})));
            break;
        }
        case 0x1d: { // setVariable
            const auto value = pop();
            avm1Globals.insert(avmString(pop()), value);
            break;
        }
        case 0x96: { // push
            qsizetype pos = 0;
            while (pos < payload.size()) {
                const auto type = uint8_t(payload[pos++]);
                if (type == 0) {
                    const auto end = payload.indexOf('\0', pos);
                    if (end < 0) return false;
                    stack.push_back(QString::fromUtf8(payload.constData() + pos, end - pos));
                    pos = end + 1;
                } else if (type == 2) {
                    stack.push_back(nullptr);
                } else if (type == 3) {
                    stack.push_back(std::monostate{});
                } else if (type == 5) {
                    if (pos >= payload.size()) return false;
                    stack.push_back(bool(payload[pos++] != 0));
                } else if (type == 7) {
                    if (pos + 4 > payload.size()) return false;
                    uint32_t value = uint8_t(payload[pos]) |
                                     (uint32_t(uint8_t(payload[pos + 1])) << 8) |
                                     (uint32_t(uint8_t(payload[pos + 2])) << 16) |
                                     (uint32_t(uint8_t(payload[pos + 3])) << 24);
                    pos += 4;
                    stack.push_back(double(int32_t(value)));
                } else if (type == 4) {
                    if (pos >= payload.size())
                        return false;
                    stack.push_back(registers[uint8_t(payload[pos++])]);
                } else {
                    return false;
                }
            }
            break;
        }
        case 0x9d: // if
            if (avmTruthy(pop())) {
                branch(record);
                continue;
            }
            break;
        case 0x81:
            if (payload.size() != 2)
                return false;
            tick = uint64_t(uint8_t(payload[0])) | (uint64_t(uint8_t(payload[1])) << 8);
            fractional = 0;
            break;
        case 0x87: // storeRegister: retain the value on the stack per AVM1
            if (payload.size() != 1 || stack.empty())
                return false;
            registers[uint8_t(payload[0])] = stack.back();
            break;
        case 0x88: // constantPool: literal pool is not needed by this subset
        case 0x89: // strictMode: execution is always strict and bounded here
            break;
        case 0x83: // getURL: preserve offline behavior without network access
            Logger::global().scoped("avm1").debug("ignored offline GetURL action");
            break;
        case 0x8b: // setTarget: display targets are resolved by the native tree
            Logger::global().scoped("avm1").debug("ignored legacy SetTarget action");
            break;
        case 0x8c: { // gotoLabel
            const auto labelEnd = payload.indexOf('\0');
            const auto label = QString::fromUtf8(payload.constData(),
                                                 labelEnd < 0 ? payload.size() : labelEnd);
            if (movie && !label.isEmpty())
                gotoLabel(label, false);
            break;
        }
        case 0x8a: // waitForFrame: all local frames are available after load
        case 0x8d: // waitForFrame2: same bounded offline behavior
            Logger::global().scoped("avm1").debug("satisfied offline WaitForFrame action");
            break;
        case 0x99: // branch always, relative to the next action
            branch(record);
            continue;
        default:
            Logger::global().scoped("avm1").debug("unsupported frame action " +
                                                   std::to_string(opcode));
            return false;
        }
        ++index;
    }
    return true;
}
bool Session::dispatchClipActions(uint32_t mask, int keyCode) {
    if (!movie)
        return true;
    bool complete = true;
    for (auto it = movie->clipActionSets.cbegin(); it != movie->clipActionSets.cend(); ++it)
        for (const auto &set : it.value()) {
            if (!buttonConditionMatches(set, mask) || (set.keyCode >= 0 && set.keyCode != keyCode))
                continue;
            if (executeActionRecords(set.records))
                continue;
            complete = false;
            Logger::global().scoped("avm1.clip").debug(
                "clip action execution stopped at depth " + std::to_string(it.key()));
        }
    return complete;
}
void Session::advance(double seconds) {
    if (!movie || paused)
        return;
    if (!std::isfinite(seconds) || seconds < 0)
        return;
    const bool profileFrames = qEnvironmentVariableIsSet("NSR_PROFILE_FRAMES");
    const auto frameStart = profileFrames ? std::chrono::steady_clock::now()
                                          : std::chrono::steady_clock::time_point{};
    // Keep input frame-scoped. The AVM2 event dispatcher will consume this
    // batch; clearing it here prevents stale clicks and unbounded growth while
    // a movie is paused or waiting for unsupported APIs.
    auto frameInput = takeInput();
    if (!frameInput.empty()) {
        Logger::global()
            .scoped("session.input")
            .debug("dispatching " + std::to_string(frameInput.size()) + " input events");
        for (const auto &event : frameInput) {
            uint16_t buttonTarget = 0;
            QString name;
            QString secondary;
            if (event.type == "mouse") {
                name = event.pressed ? "mouseDown" : "mouseUp";
                // Flash dispatches CLICK after a matching release. The
                // runner has no hit-test tree yet, so deliver the semantic
                // event to the same stage/object listener fan-out.
                if (!event.pressed)
                    secondary = "click";
            } else if (event.type == "mousemove") {
                name = "mouseMove";
            } else if (event.type.startsWith("key:")) {
                if (!focused)
                    continue;
                if (event.pressed && movie) {
                    const auto key = keyCodeForInput(event.type.mid(4));
                    if (key == 9) {
                        movie->focusEditableText(tick, event.modifiers & 0x02000000);
                        Logger::global().scoped("session.text").debug(
                            "advanced editable focus");
                    } else if (key && movie->applyEditableKey(key, event.modifiers)) {
                        Logger::global().scoped("session.text").debug(
                            "applied editable key " + std::to_string(key));
                    }
                }
                name = event.pressed ? "keyDown" : "keyUp";
                secondary = event.pressed ? "KeyboardEvent.KEY_DOWN" : "KeyboardEvent.KEY_UP";
            } else if (event.type.startsWith("text:")) {
                if (!focused)
                    continue;
                if (movie && movie->applyEditableText(event.type.mid(5)))
                    Logger::global().scoped("session.text").debug("applied text input payload");
                name = "textInput";
            } else {
                name = event.type;
            }
            size_t delivered = 0;
            const auto pointerEvent = event.type == "mouse" || event.type == "mousemove";
            if (pointerEvent && movie) {
                movie->setAllButtonVisualStates(1);
                buttonTarget = movie->buttonAtPoint(tick,
                                                    QPointF(double(event.x), double(event.y)),
                                                    resolution);
                if (event.type == "mouse" && event.pressed)
                    movie->setEditableTextTarget(movie->editableTextAtPoint(
                        tick, QPointF(double(event.x), double(event.y)), resolution));
                if (event.type == "mousemove" && buttonTarget != pointerButtonTarget) {
                    const auto dispatchButtonMask = [&](uint16_t id, uint32_t mask) {
                        if (!id)
                            return;
                        const auto sets = movie->buttonActionSets.value(id);
                        for (const auto &set : sets)
                            if (buttonConditionMatches(set, mask) &&
                                (set.keyCode < 0 || set.keyCode == event.x) &&
                                executeActionRecords(set.records))
                                break;
                    };
                    dispatchButtonMask(pointerButtonTarget, 32u);
                    dispatchButtonMask(buttonTarget, 16u);
                    if (pointerButtonTarget)
                        dispatchClipActions(0x200u); // rollOut
                    if (buttonTarget)
                        dispatchClipActions(0x400u); // rollOver
                }
                if (event.type == "mousemove")
                    pointerButtonTarget = buttonTarget;
                if (buttonTarget)
                    movie->setButtonVisualState(buttonTarget, event.type == "mousemove"
                                                          ? 2
                                                          : (event.pressed ? 4 : 2));
                if (qEnvironmentVariableIsSet("NSR_TRACE_INPUT"))
                    Logger::global().scoped("session.input").debug(
                        "pointer " + name.toStdString() + " buttonTarget=" +
                        std::to_string(buttonTarget) + " pointerTarget=" +
                        std::to_string(pointerButtonTarget));
            }
            if (event.type.startsWith("key:") && movie) {
                const auto keyCode = keyCodeForInput(event.type.mid(4));
                if (keyCode)
                    for (auto it = movie->buttonActionSets.cbegin();
                         it != movie->buttonActionSets.cend(); ++it) {
                        bool matched = false;
                        for (const auto &set : it.value()) {
                            if (!buttonConditionMatches(set, 2u) ||
                                (set.keyCode >= 0 && set.keyCode != keyCode))
                                continue;
                            matched = true;
                            if (event.pressed && !executeActionRecords(set.records))
                                Logger::global().scoped("avm1.button").debug(
                                    "key button action execution stopped for asset " +
                                    std::to_string(it.key()));
                        }
                        if (matched)
                            movie->setButtonVisualState(it.key(), event.pressed ? 4 : 1);
                    }
            }
            for (const auto &runtime : avm2Runtimes) {
                const auto keyCode = event.type.startsWith("key:")
                                         ? keyCodeForInput(event.type.mid(4))
                                         : 0;
                const std::vector<double> args{event.type.startsWith("key:")
                                                   ? double(keyCode)
                                                   : double(event.x),
                                               event.type.startsWith("key:") ? 0. : double(event.y),
                                               event.pressed ? 1. : 0., double(event.modifiers)};
                delivered += pointerEvent
                                 ? runtime->dispatchPointerEvent(name, event.x, event.y, args)
                                 : runtime->dispatchGlobalEvent(name, args);
            }
            if (!secondary.isEmpty())
                for (const auto &runtime : avm2Runtimes) {
                    const auto keyCode = event.type.startsWith("key:")
                                             ? keyCodeForInput(event.type.mid(4))
                                             : 0;
                    const std::vector<double> args{event.type.startsWith("key:")
                                                       ? double(keyCode)
                                                       : double(event.x),
                                                   event.type.startsWith("key:") ? 0. : double(event.y),
                                                   event.pressed ? 1. : 0., double(event.modifiers)};
                    delivered += pointerEvent
                                     ? runtime->dispatchPointerEvent(secondary, event.x, event.y,
                                                                     args)
                                     : runtime->dispatchGlobalEvent(secondary, args);
                }
            if (delivered)
                Logger::global()
                    .scoped("session.input")
                    .debug("delivered " + std::to_string(delivered) + " " + name.toStdString() +
                           " listeners");
            if (pointerEvent && movie && event.type == "mouse") {
                const bool transition = event.pressed != pointerPressed;
                if (transition) {
                    pointerPressed = event.pressed;
                    if (event.pressed)
                        pressedButtonTarget = buttonTarget;
                }
                const bool trigger = transition;
                if (trigger) {
                    const auto buttonMask = event.pressed
                                                 ? 8u
                                                 : (buttonTarget == pressedButtonTarget ? 4u
                                                                                        : 128u);
                    const auto actionTarget = event.pressed
                                                  ? buttonTarget
                                                  : (pressedButtonTarget ? pressedButtonTarget
                                                                          : buttonTarget);
                    for (auto it = movie->buttonSounds.cbegin();
                         it != movie->buttonSounds.cend(); ++it)
                        if (!actionTarget || it.key() == actionTarget)
                            queueButtonSounds(it.key(), event.pressed ? 0 : 2);
                    for (auto it = movie->buttonActionSets.cbegin();
                         it != movie->buttonActionSets.cend(); ++it) {
                        if (actionTarget && it.key() != actionTarget)
                            continue;
                        for (const auto &set : it.value()) {
                            if (!buttonConditionMatches(set, buttonMask) ||
                                (set.keyCode >= 0 && set.keyCode != event.x))
                                continue;
                            if (executeActionRecords(set.records))
                                continue;
                            Logger::global().scoped("avm1.button").debug(
                                "button action execution stopped for asset " +
                                std::to_string(it.key()));
                            break;
                        }
                    }
                    if (!event.pressed)
                        pressedButtonTarget = 0;
                }
            }
            if (movie) {
                uint32_t clipMask = 0;
                if (event.type == "mouse")
                    clipMask = event.pressed ? (8u | 0x2000u) : (4u | 0x1000u);
                else if (event.type == "mousemove")
                    clipMask = 16u;
                else if (event.type.startsWith("key:"))
                    clipMask = event.pressed ? 2u : 1u;
                if (clipMask) {
                    bool parsed = false;
                    const auto keyCode = event.type.startsWith("key:")
                                             ? event.type.mid(4).toInt(&parsed)
                                             : -1;
                    dispatchClipActions(clipMask, parsed ? keyCode : -1);
                }
            }
        }
    }
    for (const auto &runtime : avm2Runtimes)
        if (const auto requested = runtime->takeFrameRequest()) {
            tick = *requested;
            fractional = 0;
            Logger::global()
                .scoped("session.timeline")
                .debug("script requested frame " + std::to_string(tick + 1));
        }
    timers.advance(seconds);
    for (const auto &runtime : avm2Runtimes)
        runtime->advanceTimers(seconds);
    fractional += std::min(seconds, .25) * movie->swf.fps * speed;
    auto frames = uint64_t(fractional);
    fractional -= frames;
    for (uint64_t frame = 0; frame < frames; ++frame) {
        ++tick;
        // ENTER_FRAME is broadcast to timeline instances that were on stage
        // for the previous display-list state, before this frame's scripts.
        // Those handlers can change play state and transforms used below.
        for (const auto &runtime : avm2Runtimes)
            if (runtime)
                runtime->dispatchGlobalEvent("enterFrame", {double(tick)});
        refreshBoundTimeline(tick);
        for (const auto &runtime : avm2Runtimes)
            if (runtime)
                runtime->advanceNestedTimelines(tick);
        queueFrameSounds(tick);
        if (!runFrameScript(tick)) {
            paused = true;
            pauseReason = PauseReason::Unsupported;
            break;
        }
        if (movie) {
            for (auto it = movie->clipActionSets.cbegin();
                 it != movie->clipActionSets.cend(); ++it) {
                for (const auto &set : it.value()) {
                    if ((set.eventFlags & 64u) == 0)
                        continue;
                    if (executeActionRecords(set.records))
                        continue;
                    Logger::global().scoped("avm1.clip").debug(
                        "clip action execution stopped at depth " + std::to_string(it.key()));
                    paused = true;
                    pauseReason = PauseReason::Unsupported;
                    break;
                }
                if (paused)
                    break;
            }
            if (paused)
                break;
        }
    }
    if (profileFrames && ++profileFrameCount % 25 == 0) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                                 std::chrono::steady_clock::now() - frameStart)
                                 .count();
        Logger::global().scoped("session.profile").info(
            "advance frames=" + std::to_string(frames) + " tick=" + std::to_string(tick) +
            " elapsed=" + std::to_string(elapsed) + "us");
    }
}
bool Session::gotoLabel(const QString &label, bool play) {
    if (!movie)
        return false;
    const auto frame = movie->frameForLabel(label);
    if (!frame)
        return false;
    tick = *frame;
    fractional = 0;
    refreshBoundTimeline(tick);
    queueFrameSounds(tick);
    paused = !play;
    pauseReason = PauseReason::Runner;
    Logger::global().scoped("session.timeline").debug(
        "navigated to label " + label.toStdString() + " frame " + std::to_string(tick + 1));
    return true;
}
void Session::save(const QString &path) const {
    if (!movie || !paused)
        fail("Save states require a loaded movie that is currently paused.");
    const auto pauseReasonName = [this] {
        switch (pauseReason) {
        case PauseReason::Game:
            return "game";
        case PauseReason::Unsupported:
            return "unsupported";
        case PauseReason::Startup:
            return "startup";
        case PauseReason::Runner:
        default:
            return "runner";
        }
    }();
    QJsonObject state{{"format", "NativeSwfRunner.timeline-state"},
                      {"version", 1},
                      {"runtimeState", playable ? "native" : "timeline"},
                      {"pauseReason", pauseReasonName},
                      {"swf", movie->path},
                      {"sha256", QString::fromLatin1(movie->hash)},
                      {"tick", QString::number(tick)},
                      {"fractional", fractional},
                      {"speed", speed},
                      {"width", resolution.width()},
                      {"height", resolution.height()},
                      {"focused", focused},
                      {"pointerPressed", pointerPressed},
                      {"pressedButtonTarget", int(pressedButtonTarget)},
                      {"paused", paused}};
    QJsonArray inputState;
    for (const auto &event : input)
        inputState.append(QJsonObject{{"type", event.type}, {"x", event.x}, {"y", event.y},
                                      {"pressed", event.pressed}, {"modifiers", event.modifiers}});
    state.insert("input", inputState);
    QJsonArray soundState;
    for (const auto &event : timelineSoundEvents)
        soundState.append(QJsonObject{{"action", event.action},
                                      {"asset", int(event.assetId)},
                                      {"stream", event.stream},
                                      {"position", event.position},
                                      {"volume", event.volume},
                                      {"pan", event.pan}});
    state.insert("timelineSounds", soundState);
    state.insert("timers", timers.snapshot());
    state.insert("editableText", movie->editableTextState());
    state.insert("editableTextTarget", int(movie->editableTextTargetId()));
    QJsonArray avm2State;
    for (const auto &runtime : avm2Runtimes)
        avm2State.append(runtime->snapshot());
    state.insert("avm2", avm2State);
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly))
        fail(file.errorString());
    auto data = QJsonDocument(state).toJson();
    if (file.write(data) != data.size() || !file.commit())
        fail("Cannot write save state");
}
void Session::restore(const QString &path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        fail(file.errorString());
    if (file.size() > 20 * 1024 * 1024)
        fail("Save state is too large");
    QJsonParseError error;
    auto doc = QJsonDocument::fromJson(file.readAll(), &error);
    if (error.error != QJsonParseError::NoError || !doc.isObject())
        fail("Invalid save state JSON");
    auto o = doc.object();
    if (o["format"] != "NativeSwfRunner.timeline-state" || o["version"].toInt() != 1)
        fail("Unsupported save-state format");
    const auto runtimeState = o["runtimeState"].toString("native");
    if (runtimeState != "native" && runtimeState != "timeline")
        fail("Unsupported runtime save-state kind");
    bool ok = false;
    auto frame = o["tick"].toString().toULongLong(&ok);
    double fraction = o["fractional"].toDouble(-1), rate = o["speed"].toDouble(-1);
    auto width = o["width"].toInt(), height = o["height"].toInt();
    if (!ok || frame > 1000000000000ULL || fraction < 0 || fraction >= 1 ||
        !std::isfinite(fraction) || rate < .1 || rate > 8 || !std::isfinite(rate) || width < 64 ||
        height < 64 || width > 4096 || height > 4096 || !o["paused"].isBool() ||
        o["swf"].toString().isEmpty())
        fail("Invalid save-state fields");
    auto swfPath = o["swf"].toString();
    if (!QFileInfo::exists(swfPath)) {
        const auto besideState = QFileInfo(path).dir().filePath(QFileInfo(swfPath).fileName());
        if (QFileInfo::exists(besideState))
            swfPath = besideState;
    }
    if (!QFileInfo::exists(swfPath))
        fail("The original SWF is missing; place it beside the saved runnable/state.");
    Session restored;
    restored.open(swfPath);
    if (QString::fromLatin1(restored.movie->hash) != o["sha256"].toString())
        fail("The SWF has changed; this state belongs to a different file.");
    if (!restored.playable && runtimeState != "timeline")
        fail("This state requires a runtime snapshot that this build cannot restore.");
    restored.tick = frame;
    restored.fractional = fraction;
    restored.speed = rate;
    restored.resolution = {width, height};
    restored.focused = o["focused"].isBool() ? o["focused"].toBool() : true;
    restored.pointerPressed = o["pointerPressed"].isBool() ? o["pointerPressed"].toBool() : false;
    const auto pressedTarget = o.value("pressedButtonTarget").toInt();
    if (pressedTarget >= 0 && pressedTarget <= 65535)
        restored.pressedButtonTarget = uint16_t(pressedTarget);
    restored.paused = o["paused"].toBool();
    restored.movie->restoreEditableTextState(o.value("editableText").toObject());
    const auto editableTarget = o.value("editableTextTarget").toInt();
    if (editableTarget >= 0 && editableTarget <= 65535)
        restored.movie->setEditableTextTarget(uint16_t(editableTarget));
    restored.timelineSoundEvents.clear();
    const auto soundState = o.value("timelineSounds").toArray();
    if (soundState.size() > 1024)
        fail("Save state contains too many pending sound events");
    for (const auto &value : soundState) {
        const auto event = value.toObject();
        const auto asset = event["asset"].toInt();
        if (asset < 0 || asset > 65535 || !event["action"].isString())
            fail("Invalid pending sound event");
        restored.timelineSoundEvents.push_back(
            {event["action"].toString(), uint16_t(asset), event["position"].toDouble(),
             event["volume"].toDouble(1.), event["pan"].toDouble(),
             event["stream"].toBool(false)});
    }
    for (const auto &value : o.value("input").toArray()) {
        const auto event = value.toObject();
        restored.enqueueInput({event["type"].toString(), event["x"].toInt(), event["y"].toInt(),
                               event["pressed"].toBool(), event["modifiers"].toInt()});
    }
    restored.timers.restoreSnapshot(o.value("timers").toArray());
    const auto avm2State = o.value("avm2").toArray();
    for (int i = 0; i < avm2State.size() && i < int(restored.avm2Runtimes.size()); ++i)
        restored.avm2Runtimes[size_t(i)]->restoreSnapshot(avm2State[i].toObject());
    const auto reason = o["pauseReason"].toString("runner");
    restored.pauseReason = reason == "game"          ? PauseReason::Game
                           : reason == "unsupported" ? PauseReason::Unsupported
                           : reason == "startup"     ? PauseReason::Startup
                                                     : PauseReason::Runner;
    *this = std::move(restored);
}
} // namespace nsr
