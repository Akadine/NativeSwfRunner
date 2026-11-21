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
#include <cmath>
#include <bit>
#include <chrono>
#include <functional>
#include <iterator>
#include <limits>
#include <numbers>
#include <optional>
#include <QJsonArray>
namespace nsr {
namespace {
struct Avm1OpcodeProfileScope {
    SessionExecutionMetrics *metrics = nullptr;
    uint8_t opcode = 0;
    std::chrono::steady_clock::time_point start;

    ~Avm1OpcodeProfileScope() {
        if (!metrics)
            return;
        metrics->avm1OpcodeNanoseconds[opcode] += uint64_t(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - start)
                .count());
        ++metrics->avm1OpcodeSamples[opcode];
    }
};
} // namespace
static bool appendLoadedMovieSounds(Movie &destination, const Movie &source,
                                    QHash<int, int> &soundIds,
                                    QHash<int, int> &streamIds) {
    int nextSoundId = destination.sounds.isEmpty()
                          ? 0
                          : int(destination.sounds.lastKey()) + 1;
    for (auto it = source.sounds.cbegin(); it != source.sounds.cend(); ++it) {
        if (soundIds.contains(int(it.key())))
            continue;
        while (nextSoundId <= std::numeric_limits<uint16_t>::max() &&
               destination.sounds.contains(uint16_t(nextSoundId)))
            ++nextSoundId;
        if (nextSoundId > std::numeric_limits<uint16_t>::max())
            return false;
        soundIds.insert(int(it.key()), nextSoundId);
        destination.sounds.insert(uint16_t(nextSoundId), it.value());
        ++nextSoundId;
    }
    for (int sourceIndex = 0; sourceIndex < source.streamSounds.size(); ++sourceIndex) {
        if (streamIds.contains(sourceIndex))
            continue;
        if (destination.streamSounds.size() > std::numeric_limits<uint16_t>::max())
            return false;
        const auto destinationIndex = destination.streamSounds.size();
        streamIds.insert(sourceIndex, int(destinationIndex));
        destination.streamSounds.push_back(source.streamSounds[sourceIndex]);
    }
    return true;
}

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
static std::optional<AvmValue> avm1MathCall(const QString &method,
                                            const std::vector<AvmValue> &arguments) {
    const auto name = method.toLower();
    const auto numberAt = [&arguments](size_t index) {
        return index < arguments.size()
                   ? avmNumber(arguments[index])
                   : std::numeric_limits<double>::quiet_NaN();
    };
    if (name == "abs" && !arguments.empty())
        return std::abs(numberAt(0));
    if (name == "ceil" && !arguments.empty())
        return std::ceil(numberAt(0));
    if (name == "floor" && !arguments.empty())
        return std::floor(numberAt(0));
    if (name == "round" && !arguments.empty()) {
        const auto value = numberAt(0);
        return std::isfinite(value) ? std::floor(value + .5) : value;
    }
    if (name == "sqrt" && !arguments.empty())
        return std::sqrt(numberAt(0));
    if (name == "sin" && !arguments.empty())
        return std::sin(numberAt(0));
    if (name == "cos" && !arguments.empty())
        return std::cos(numberAt(0));
    if (name == "tan" && !arguments.empty())
        return std::tan(numberAt(0));
    if (name == "exp" && !arguments.empty())
        return std::exp(numberAt(0));
    if (name == "log" && !arguments.empty())
        return std::log(numberAt(0));
    if (name == "pow" && arguments.size() >= 2)
        return std::pow(numberAt(0), numberAt(1));
    if (name == "min" || name == "max") {
        auto result = name == "min" ? std::numeric_limits<double>::infinity()
                                     : -std::numeric_limits<double>::infinity();
        for (const auto &argument : arguments) {
            const auto value = avmNumber(argument);
            if (std::isnan(value))
                return value;
            result = name == "min" ? std::min(result, value) : std::max(result, value);
        }
        return result;
    }
    return std::nullopt;
}
static bool buttonConditionMatches(const ClipActionSet &set, uint32_t mask) {
    if (set.eventFlags & mask)
        return true;
    const auto condition = set.conditionFlags;
    if (!condition)
        return false;
    if (mask == 2u)
        return (condition & 0xfe00u) != 0;
    // Keep the raw ButtonCondAction transitions available for producers that
    // use aliases not represented by the normalized dispatch mask.
    if (mask == 16u)
        return (condition & (0x0001u | 0x0020u)) != 0;
    if (mask == 32u)
        return (condition & (0x0002u | 0x0010u | 0x0100u)) != 0;
    if (mask == 8u)
        return (condition & (0x0004u | 0x0080u)) != 0;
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

uint64_t Session::avm1ElapsedMilliseconds() const {
    if (executionStart == std::chrono::steady_clock::time_point{})
        return avm1GetTimeOffsetMs;
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - executionStart)
                             .count();
    return avm1GetTimeOffsetMs + uint64_t(std::max<int64_t>(0, elapsed));
}

void Session::open(const QString &path, bool compileNative) {
    auto logger = Logger::global().scoped("session");
    executionStart = std::chrono::steady_clock::now();
    avm1GetTimeOffsetMs = 0;
    avm1RandomState = uint64_t(executionStart.time_since_epoch().count()) ^
                      0x9e3779b97f4a7c15ULL;
    if (!avm1RandomState)
        avm1RandomState = 0x9e3779b97f4a7c15ULL;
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
    avm1PressedKeys.clear();
    avm1LocalScopes.clear();
    avm1WithScopes.clear();
    avm1FunctionReturns.clear();
    avm1FunctionCallSucceeded = true;
    avm1NavigationDepth = 0;
    avm1ExecutionTarget.reset();
    avm1TimelineInstances.clear();
    avm1InstanceNames.clear();
    avm1Globals.insert(QStringLiteral("ACTIVATED"), true);
    avm1Root = std::make_shared<AvmObject>();
    avm1Root->set("currentFrame", 1.);
    avm1Root->set("playing", true);
    avm1Root->set("__timelineLastSessionTick", 0.);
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
            for (const auto &frame : timeline.frames) {
                for (auto placementIt = frame.cbegin(); placementIt != frame.cend();
                     ++placementIt) {
                    const auto &placement = placementIt.value();
                    if (!placement.id)
                        continue;
                    const auto key = timelineInstanceKey(parentKey, placementIt.key(), placement);
                    if (visited.contains(key))
                        continue;
                    visited.insert(key);
                    auto child = avm1TimelineInstances.value(key);
                    if (!child) {
                        child = std::make_shared<AvmObject>();
                        child->set("characterId", double(placement.id));
                        child->set("__timelineOwner", double(ownerId));
                        child->set("__timelinePlaced", false);
                        child->set("__timelineInstanceName", placement.instanceName);
                        child->set("__timelineInstanceKey", key);
                        child->set("__timelineParentInstanceKey", parentKey);
                        const auto targetPath = parent == avm1Root
                                                    ? QStringLiteral("_root")
                                                    : avmString(parent->get("__timelineTargetPath"));
                        child->set("__timelineTargetPath",
                                   placement.instanceName.isEmpty()
                                       ? targetPath
                                       : targetPath + QLatin1Char('.') + placement.instanceName);
                        initializeTimelineProperties(child, parentWorld * placement.matrix,
                                                     placement.alpha, placement.visible);
                        child->set("name", placement.instanceName);
                        child->set("currentFrame", 1.);
                        child->set("playing", true);
                        child->set("__timelineLastSessionTick", 0.);
                        if (const auto sprite = movie->sprites.constFind(placement.id);
                            sprite != movie->sprites.cend() && !sprite->frames.empty()) {
                            child->set("totalFrames", double(sprite->frames.size()));
                        }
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
                                     parentWorld * placement.matrix, depth + 1);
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
    if (allowed && !dispatchClipActions(1u) && !movie->warnings.contains("Unsupported load ClipAction"))
        movie->warnings << "Unsupported load ClipAction";
    if (allowed && !dispatchClipActions(0x4000u) && !movie->warnings.contains("Unsupported initialize ClipAction"))
        movie->warnings << "Unsupported initialize ClipAction";
    if (allowed && !dispatchClipActions(0x40000u) && !movie->warnings.contains("Unsupported construct ClipAction"))
        movie->warnings << "Unsupported construct ClipAction";
    if (allowed) {
        if (!runFrameScript(0)) {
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
                    auto local = QTransform();
                    const auto sx = child->contains("scaleX")
                                        ? avmNumber(child->get("scaleX")) : 1.;
                    const auto sy = child->contains("scaleY")
                                        ? avmNumber(child->get("scaleY")) : 1.;
                    const auto radians = avmNumber(child->get("rotation")) *
                                         std::numbers::pi / 180.;
                    const auto c = std::cos(radians), s = std::sin(radians);
                    local = QTransform(c * sx, s * sx, -s * sy, c * sy,
                                        avmNumber(child->get("x")),
                                        avmNumber(child->get("y")));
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
                        if (id) {
                            runtimeItems.push_back({id,
                                uint64_t(std::max(0., avmNumber(child->get("currentFrame")) - 1.)),
                                world, alpha, avmString(child->get("name"))});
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
    // above lower numbered levels. Keep the root movie at the bottom, then
    // paint loaded local SWFs in level order; each nested render clips itself
    // to that SWF's stage and leaves its letterbox transparent.
    if (drawLoadedLevels && !frame.isNull()) {
        QPainter levelPainter(&frame);
        QList<int> levelIds = avm1LoadedLevels.keys();
        std::sort(levelIds.begin(), levelIds.end());
        for (const auto levelId : levelIds) {
            const auto level = avm1LoadedLevels.constFind(levelId);
            if (level == avm1LoadedLevels.cend() || !level->session)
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
    avm1PressedKeys.clear();
    avm1LocalScopes.clear();
    avm1WithScopes.clear();
    avm1FunctionReturns.clear();
    avm1FunctionCallSucceeded = true;
    avm1NavigationDepth = 0;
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

    unloadAvm1Level(level);
    const auto candidates = AssetResolver::plan(url, assetRoot);
    if (candidates.isEmpty() || candidates.front().remote)
        return false;
    const auto sourcePath = candidates.front().location;
    auto loaded = std::make_shared<Session>();
    loaded->speed = speed;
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

    Avm1LoadedLevel levelState;
    levelState.session = std::move(loaded);
    if (!appendLoadedMovieSounds(*movie, *levelState.session->movie,
                                 levelState.soundIds, levelState.streamIds)) {
        Logger::global().scoped("avm1.level").warn(
            "sound ID space exhausted while loading level " + std::to_string(level));
        return false;
    }
    levelState.levelObject = levelState.session->avm1Root;
    const auto levelName = QStringLiteral("_level%1").arg(level);
    const auto frames = double(levelState.session->movie->timeline.frames.size());
    levelState.levelObject->set("__timelineOwner", true);
    levelState.levelObject->set("__timelineTargetPath", levelName);
    levelState.levelObject->set("name", levelName);
    levelState.levelObject->set("_name", levelName);
    levelState.levelObject->set("url", sourcePath);
    levelState.levelObject->set("_url", sourcePath);
    levelState.levelObject->set("currentFrame", 1.);
    levelState.levelObject->set("_currentframe", 1.);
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
    avm1LoadedLevels.insert(level, std::move(levelState));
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

/** Resolve a DefineEditText variable relative to its owning timeline. */
static std::optional<AvmValue> resolveAvm1EditTextVariable(
    const AvmObjectPtr &scope, const AvmObjectPtr &root, QString variableName) {
    variableName.replace('/', '.');
    const auto parts = variableName.split('.', Qt::SkipEmptyParts);
    if (parts.isEmpty())
        return {};

    AvmValue value;
    qsizetype nextPart = 1;
    if (parts.front() == QStringLiteral("_root") ||
        parts.front() == QStringLiteral("_level0")) {
        if (!root)
            return {};
        value = root;
    } else if (parts.front() == QStringLiteral("this")) {
        if (!scope)
            return {};
        value = scope;
    } else {
        auto target = scope;
        if (!target || !target->contains(parts.front()))
            target = root;
        if (!target || !target->contains(parts.front()))
            return {};
        value = target->get(parts.front());
    }

    for (; nextPart < parts.size(); ++nextPart) {
        const auto object = std::get_if<AvmObjectPtr>(&value);
        if (!object || !*object || !(*object)->contains(parts[nextPart]))
            return {};
        value = (*object)->get(parts[nextPart]);
    }
    return value;
}

/** Convert an AVM1 value for display in a bound EditText field. */
static QString avm1EditTextString(const AvmValue &value) {
    if (std::holds_alternative<std::monostate>(value))
        return {};
    return avmString(value);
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
        if (!instance || avmString(instance->get("__timelineInstanceName")).isEmpty())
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
    const auto insertScalars = [&result](const QString &prefix,
                                         const QJsonObject &state) {
        for (auto it = state.begin(); it != state.end(); ++it) {
            if (it.key().startsWith(QStringLiteral("__")) ||
                it.key() == QStringLiteral("_children") ||
                it.key() == QStringLiteral("_listeners"))
                continue;
            result.insert(prefix + it.key(), it.value());
        }
    };
    for (auto it = avm1Globals.begin(); it != avm1Globals.end(); ++it) {
        const auto &value = it.value();
        const auto key = QStringLiteral("avm1.global.") + it.key();
        if (const auto number = std::get_if<double>(&value))
            result.insert(key, *number);
        else if (const auto boolean = std::get_if<bool>(&value))
            result.insert(key, *boolean);
        else if (const auto string = std::get_if<QString>(&value))
            result.insert(key, *string);
    }
    if (avm1Root)
        insertScalars(QStringLiteral("avm1.root."), avm1Root->debugScalarState(256));

    QStringList instanceKeys = avm1TimelineInstances.keys();
    instanceKeys.sort();
    int namedInstanceCount = 0;
    for (const auto &key : instanceKeys) {
        const auto instance = avm1TimelineInstances.value(key);
        if (!instance || avmString(instance->get("__timelineInstanceName")).isEmpty())
            continue;
        if (namedInstanceCount++ >= 128)
            break;
        const auto path = avmString(instance->get("__timelineTargetPath"));
        insertScalars(QStringLiteral("avm1.clip.") +
                          (path.isEmpty() ? key : path) + QLatin1Char('.'),
                      instance->debugScalarState(64));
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
    refreshBoundTimeline(avm1Clock);
    if (qEnvironmentVariableIsSet("NSR_TRACE_INPUT"))
        Logger::global().scoped("avm1.drag").debug(
            "moved target=" +
            avmString(avm1DraggedObject->get("__timelineTargetPath")).toStdString() +
            " pointer=" + std::to_string(pointerStagePosition.x()) + "," +
            std::to_string(pointerStagePosition.y()) + " position=" +
            std::to_string(x) + "," + std::to_string(y));
}

/** Cap timeline-binding records per refresh so a traced route cannot flood the log. */
static constexpr unsigned kTraceBindingRecords = 24;
/** Format a placement matrix as one comparable token for binding records. */
static std::string timelineMatrixText(const QTransform &matrix)
{
    return std::to_string(matrix.m11()) + "," + std::to_string(matrix.m12()) + "," +
           std::to_string(matrix.m21()) + "," + std::to_string(matrix.m22()) + "," +
           std::to_string(matrix.dx()) + "," + std::to_string(matrix.dy());
}
/** Return true when a clip path should emit timeline-binding records. */
static bool timelineBindingTraced(const QString &clipPath)
{
    const auto filter = qEnvironmentVariable("NSR_TRACE_DISPLAY_MATCH");
    if (filter.isEmpty())
        return false;
    for (const auto &needle : filter.split(QLatin1Char(','))) {
        const auto wanted = needle.trimmed();
        if (!wanted.isEmpty() && clipPath.contains(wanted, Qt::CaseInsensitive))
            return true;
    }
    return false;
}
/** Log the authored placement a traced clip binds at its current frame. */
static void logTimelinePlacementBinding(unsigned &emitted, const QString &clipPath,
                                       uint16_t owner, uint64_t frameIndex, int depth,
                                       const Placement &placement)
{
    if (!timelineBindingTraced(clipPath) || emitted >= kTraceBindingRecords)
        return;
    ++emitted;
    Logger::global().scoped("display.bind").debug(
        "place clip=" + clipPath.toStdString() + " owner=" + std::to_string(owner) +
        " frame=" + std::to_string(frameIndex + 1) + " depth=" + std::to_string(depth) +
        " id=" + std::to_string(placement.id) + " name=" + placement.instanceName.toStdString() +
        " matrix=" + timelineMatrixText(placement.matrix) +
        " visible=" + (placement.visible ? "1" : "0") +
        " ratio=" + (placement.morphRatio
                          ? QString::number(placement.morphRatio.value(), 'f', 4).toStdString()
                          : std::string("-")) +
        " birth=" + std::to_string(placement.birth));
}
/** Log that a traced clip no longer places this instance at its current frame. */
static void logTimelineUnplacedBinding(unsigned &emitted, const QString &clipPath,
                                       uint16_t owner, uint64_t frameIndex,
                                       const QString &instanceKey, const QString &name,
                                       uint16_t id)
{
    if (!timelineBindingTraced(clipPath) || emitted >= kTraceBindingRecords)
        return;
    ++emitted;
    Logger::global().scoped("display.bind").debug(
        "unplace clip=" + clipPath.toStdString() + " owner=" + std::to_string(owner) +
        " frame=" + std::to_string(frameIndex + 1) + " instance=" + instanceKey.toStdString() +
        " name=" + name.toStdString() + " id=" + std::to_string(id));
}
void Session::refreshBoundTimeline(uint64_t frame, bool executeFrameScripts,
                                   const AvmObjectPtr &onlySubtree) {
    if (!movie)
        return;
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
    std::function<void(const AvmObjectPtr &, const QTransform &, uint64_t, uint64_t,
                       unsigned, bool, bool)> refresh;
    refresh = [&](const AvmObjectPtr &parent, const QTransform &parentWorld,
                  uint64_t localTick, uint64_t sessionTick, unsigned depth,
                  bool withinSubtree, bool allowCachedChildren) {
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
                    child->set("__timelinePlaced", false);
                    child->set("__timelineLastSoundFrame", -1.);
                    child->setOnStage(false);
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
            if (!name.isEmpty())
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
                    parent->set(name, child);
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
                    parent->set(placement.instanceName, child);
                return true;
            });
        }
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
                    child->set("__timelinePlaced", false);
                    child->set("__timelineLastSoundFrame", -1.);
                    child->setOnStage(false);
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
                const auto sx = avmNumber(child->get("scaleX"));
                const auto sy = avmNumber(child->get("scaleY"));
                const auto radians = avmNumber(child->get("rotation")) *
                                     std::numbers::pi / 180.;
                const auto c = std::cos(radians), s = std::sin(radians);
                world = parentWorld * QTransform(
                    c * sx, s * sx, -s * sy, c * sy,
                    avmNumber(child->get("x")), avmNumber(child->get("y")));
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
                    const auto lastTick = uint64_t(std::max(
                        0., avmNumber(child->get("__timelineLastSessionTick"))));
                    const auto previous = current;
                    if (avmTruthy(child->get("playing")) && sessionTick > lastTick)
                        current = double((uint64_t(current - 1.) + sessionTick - lastTick) %
                                             total +
                                         1);
                    child->set("currentFrame", current);
                    if (sessionTick >= lastTick)
                        child->set("__timelineLastSessionTick", double(sessionTick));
                    childTick = uint64_t(current - 1.);
                    if (qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE_RABBIT"))
                        Logger::global().scoped("session.clone.playhead").debug(
                            "name=" + avmString(child->get("name")).toStdString() +
                            " previous=" + std::to_string(previous) +
                            " current=" + std::to_string(current) +
                            " last=" + std::to_string(lastTick) +
                            " session=" + std::to_string(sessionTick) +
                            " playing=" +
                            (avmTruthy(child->get("playing")) ? "1" : "0"));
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
                    if (cachedChildren) {
                        parentCache->byInstanceKey.insert(instanceKey, child);
                        parentCache->childOrder.insert(child.get(), parent->childIndex(child));
                    }
                    logTimelinePlacementBinding(bindingRecords, parentPath, parentOwner,
                                                parentFrameIndex, placementDepth, placement);
                    child->set("__timelinePlaced", true);
                    if (!wasPlaced) {
                        child->set("__timelinePlayheadStarted", false);
                        child->set("__timelineLastSoundFrame", -1.);
                    }
                    placementAgeStarted = localTick >= placement.birth;
                    const auto stageValue = parent->get("stage");
                    const auto stage = std::get_if<AvmObjectPtr>(&stageValue);
                    child->setOnStage(parent->onStage(), stage ? *stage : AvmObjectPtr{});
                    TimelineRenderOverride renderOverride;
                    if (movie->editableTextVariables.contains(id)) {
                        const auto variableName = movie->editableTextVariables.value(id);
                        const auto variable = resolveAvm1EditTextVariable(
                            parent, rootObject, variableName);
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
                    if (!wantedName.isEmpty())
                        parent->set(wantedName, child);
                    childTick = localTick >= placement.birth ? localTick - placement.birth : 0;
                    placed = true;
                    renderOverride.frame = childTick;
                    if (!onlySubtree || withinSubtree || child == onlySubtree)
                        timelineFrameOverrides.insert(instanceKey, renderOverride);
                    return true;
                });
                if (!placed && child->contains("__timelineOwner")) {
                    logTimelineUnplacedBinding(bindingRecords, parentPath, parentOwner,
                                               parentFrameIndex, wantedKey, wantedName, id);
                    child->set("__timelinePlaced", false);
                    child->set("__timelineLastSoundFrame", -1.);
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
                } else if (avmTruthy(child->get("playing")) && sessionTick > lastTick) {
                    current = double((uint64_t(current - 1.) + sessionTick - lastTick) % total + 1);
                }
                child->set("currentFrame", current);
                // Refreshes can arrive out of order during startup: an AVM1
                // frame script may seek to a later frame before the initial
                // frame-zero display binding pass. Do not rewind the child
                // clock or its next update will consume the whole seek as
                // elapsed playback time.
                if (sessionTick >= lastTick)
                    child->set("__timelineLastSessionTick", double(sessionTick));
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
                refresh(child, world, childTick, sessionTick, depth + 1,
                        withinSubtree || child == onlySubtree, allowCachedChildren);
            if (placed && objectVisible) {
                const auto sprite = movie->sprites.constFind(id);
                if (sprite != movie->sprites.cend() && !sprite->frames.empty()) {
                    const auto scriptFrame = childTick % sprite->frames.size();
                    if (!avm2Runtimes.empty()) {
                        avm2Runtimes.front()->executeTimelineFrame(child, scriptFrame);
                    } else if (executeFrameScripts &&
                               avmString(child->get("__lastAvm1FrameScript")) !=
                               QString::number(scriptFrame)) {
                        child->set("__lastAvm1FrameScript", QString::number(scriptFrame));
                        const auto frameScripts = sprite->frameScripts.value(scriptFrame);
                        if (qEnvironmentVariableIsSet("NSR_TRACE_AVM1_TIMELINE_SCRIPTS"))
                            Logger::global().scoped("avm1.timeline").debug(
                                "sprite=" + std::to_string(id) + " key=" +
                                avmString(child->get("__timelineInstanceKey")).toStdString() +
                                " frame=" +
                                std::to_string(scriptFrame + 1) + " scripts=" +
                                std::to_string(frameScripts.size()));
                        for (const auto &bytes : frameScripts) {
                            try {
                                const auto program = movie->avm1Program(bytes);
                                if (!executeActionRecords(program->instructions, {}, child)) {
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
                    }
                }
            }
            if (cachedChildren && parent->childListRevision() != cachedChildRevision) {
                timelineParentCaches.remove(parent.get());
                refresh(parent, parentWorld, localTick, sessionTick, depth,
                        withinSubtree, false);
                return;
            }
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
        if (hasLastTick && avmTruthy(rootObject->get("playing")) && frame > lastTick)
            current = double((uint64_t(current - 1.) + frame - lastTick) % total + 1);
        rootObject->set("currentFrame", current);
        // Startup frame scripts can navigate before the initial frame-zero
        // display refresh. Preserve the seek's clock origin across that stale
        // refresh so the first real tick advances exactly once.
        if (!hasLastTick || frame >= lastTick)
            rootObject->set("__timelineLastSessionTick", double(frame));
        rootTick = uint64_t(current - 1.);
    } else if (!movie->timeline.frames.empty()) {
        if (rootObject == avm1Root && !avmTruthy(rootObject->get("playing"))) {
            const auto total = std::max<size_t>(1, movie->timeline.frames.size());
            const auto current = std::clamp(avmNumber(rootObject->get("currentFrame")),
                                            1., double(total));
            rootObject->set("currentFrame", current);
            rootTick = uint64_t(current - 1.);
        } else {
            rootObject->set("currentFrame", double(frame % movie->timeline.frames.size() + 1));
        }
    }
    refresh(rootObject, QTransform(), rootTick, frame, 0, false, true);
    if (!movie->timeline.frames.empty() && !avm2Runtimes.empty())
        avm2Runtimes.front()->executeTimelineFrame(
            rootObject, frameIndex(movie->timeline, rootTick, true));
    ++renderRevision;
}
static SoundEvent timelineSoundEvent(const TimelineSoundCue &cue) {
    SoundEvent event;
    event.action = cue.info.syncStop ? QStringLiteral("stop") : QStringLiteral("start");
    event.assetId = cue.soundId;
    event.syncNoMultiple = cue.info.syncNoMultiple;
    event.hasInPoint = cue.info.inPoint.has_value();
    event.inPoint = cue.info.inPoint.value_or(0);
    event.hasOutPoint = cue.info.outPoint.has_value();
    event.outPoint = cue.info.outPoint.value_or(0);
    event.hasLoops = cue.info.loopCount.has_value();
    event.loopCount = cue.info.loopCount.value_or(0);
    for (const auto &point : cue.info.envelope) {
        event.envelopePositions44.push_back(point.position44);
        event.envelopeLeftLevels.push_back(point.leftLevel);
        event.envelopeRightLevels.push_back(point.rightLevel);
    }
    return event;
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
bool Session::runFrameScript(uint64_t frame) {
    if (!movie)
        return true;
    const auto scripts = movie->timeline.frames.empty()
                             ? QVector<QByteArray>{}
                             : movie->timeline.frameScripts.value(
                                   frame % movie->timeline.frames.size());
    if (!scripts.isEmpty() && qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE"))
        Logger::global().scoped("session.timeline").debug(
            "executing " + std::to_string(scripts.size()) + " AVM1 frame scripts at frame " +
            std::to_string(frame + 1));
    for (const auto &bytes : scripts) {
        const auto previousRootContext = avm1CurrentActionIsRoot;
        avm1CurrentActionIsRoot = true;
        std::shared_ptr<const Avm1Program> program;
        try {
            program = movie->avm1Program(bytes);
        } catch (const std::exception &e) {
            avm1CurrentActionIsRoot = previousRootContext;
            Logger::global().scoped("avm1").debug(std::string("action decode failed: ") + e.what());
            return false;
        }
        if (!executeActionRecords(program->instructions, {}, avm1Root)) {
            avm1CurrentActionIsRoot = previousRootContext;
            return false;
        }
        avm1CurrentActionIsRoot = previousRootContext;
    }
    return true;
}
bool Session::executeActionRecords(const QVector<ActionRecord> &records,
                                  std::vector<QString> inheritedConstantPool,
                                  AvmObjectPtr target,
                                  std::vector<AvmValue> *sharedStack,
                                  std::vector<AvmValue> *sharedRegisters,
                                  std::vector<QString> *sharedConstantPool) {
    ++avm1ActionExecutionDepth;
    struct ActionExecutionGuard {
        std::function<void()> finish;
        ~ActionExecutionGuard() { finish(); }
    } actionExecution{[this] {
        if (avm1ActionExecutionDepth > 0)
            --avm1ActionExecutionDepth;
        if (avm1ActionExecutionDepth != 0 || avm1DrainingDeferredRootFrameScripts)
            return;
        avm1DrainingDeferredRootFrameScripts = true;
        unsigned enteredFrames = 0;
        while (!avm1DeferredRootFrameScripts.isEmpty()) {
            const auto frame = avm1DeferredRootFrameScripts.takeFirst();
            if (++enteredFrames > 16) {
                avm1DeferredRootFrameScripts.clear();
                paused = true;
                pauseReason = PauseReason::Unsupported;
                Logger::global().scoped("session.timeline").debug(
                    "stopped recursive deferred frame entry after 16 navigation levels");
                break;
            }
            ++avm1NavigationDepth;
            const bool entered = runFrameScript(frame);
            --avm1NavigationDepth;
            if (!entered) {
                paused = true;
                pauseReason = PauseReason::Unsupported;
            }
        }
        avm1DrainingDeferredRootFrameScripts = false;
    }};
    struct ContextGuard {
        AvmObjectPtr &target;
        QString &path;
        bool &rootContext;
        AvmObjectPtr previousTarget;
        QString previousPath;
        bool previousRootContext;
        ~ContextGuard() {
            target = std::move(previousTarget);
            path = std::move(previousPath);
            rootContext = previousRootContext;
        }
    } context{avm1ExecutionTarget, avm1TargetPath, avm1CurrentActionIsRoot,
              avm1ExecutionTarget, avm1TargetPath, avm1CurrentActionIsRoot};
    if (target) {
        avm1ExecutionTarget = std::move(target);
        avm1TargetPath = avmString(avm1ExecutionTarget->get("__timelineTargetPath"));
        if (avm1TargetPath.isEmpty() && avm1ExecutionTarget == avm1Root)
            avm1TargetPath = QStringLiteral("_root");
        avm1CurrentActionIsRoot = avm1ExecutionTarget == avm1Root;
    } else if (!avm1ExecutionTarget) {
        avm1ExecutionTarget = avm1Root;
    }
    const auto avm1BaseExecutionTarget = avm1ExecutionTarget;
    const auto findAvm1LevelSession = [this](int levelId) -> Session * {
        Session *host = this;
        while (host->avm1ParentSession)
            host = host->avm1ParentSession;
        if (levelId == 0)
            return host;
        const auto level = host->avm1LoadedLevels.constFind(levelId);
        return level != host->avm1LoadedLevels.cend() && level->session
                   ? level->session.get()
                   : nullptr;
    };
    const auto findAvm1TargetSession = [this](const AvmObjectPtr &object) -> Session * {
        if (!object)
            return nullptr;
        Session *host = this;
        while (host->avm1ParentSession)
            host = host->avm1ParentSession;
        QSet<Session *> visited;
        std::function<Session *(Session *)> find = [&](Session *candidate) -> Session * {
            if (!candidate || visited.contains(candidate))
                return nullptr;
            visited.insert(candidate);
            if (candidate->avm1Root == object)
                return candidate;
            for (auto it = candidate->avm1TimelineInstances.cbegin();
                 it != candidate->avm1TimelineInstances.cend(); ++it)
                if (it.value() == object)
                    return candidate;
            for (auto it = candidate->avm1LoadedLevels.cbegin();
                 it != candidate->avm1LoadedLevels.cend(); ++it) {
                if (it->levelObject == object)
                    return it->session.get();
                if (it->session)
                    if (auto *owner = find(it->session.get()))
                        return owner;
            }
            return nullptr;
        };
        return find(host);
    };
    qsizetype index = 0;
    uint8_t currentOpcode = 0;
    uint32_t currentOffset = 0;
    std::vector<AvmValue> ownedStack;
    auto &stack = sharedStack ? *sharedStack : ownedStack;
    std::vector<AvmValue> ownedRegisters(256);
    auto &registers = sharedRegisters ? *sharedRegisters : ownedRegisters;
    std::vector<QString> ownedConstantPool = std::move(inheritedConstantPool);
    auto &constantPool = sharedConstantPool ? *sharedConstantPool : ownedConstantPool;
    const bool traceAvm1 = qEnvironmentVariableIsSet("NSR_TRACE_AVM1");
    const bool traceOpcodes = qEnvironmentVariableIsSet("NSR_TRACE_AVM1_OPCODES");
    const bool profileOpcodeCosts =
        qEnvironmentVariableIsSet("NSR_PROFILE_AVM1_OPCODE_COSTS");
    const auto traceLevelVariable = [this, &currentOffset](const QString &name) {
        if (!qEnvironmentVariableIsSet("NSR_TRACE_AVM1_LEVEL_PROPERTIES"))
            return false;
        if (avm1CurrentActionIsRoot && currentOffset < 600)
            return true;
        const auto lowerName = name.toLower();
        return lowerName.contains(QStringLiteral("punkte")) ||
               lowerName.endsWith(QStringLiteral("treffer")) ||
               lowerName.endsWith(QStringLiteral("shot")) ||
               lowerName.endsWith(QStringLiteral("ebene"));
    };
    const auto traceCollisionVariable = [](const QString &name) {
        if (!qEnvironmentVariableIsSet("NSR_TRACE_AVM1_COLLISION"))
            return false;
        const auto lowerName = name.toLower();
        return lowerName == QStringLiteral("target") ||
               lowerName == QStringLiteral("ballx") ||
               lowerName == QStringLiteral("bally") ||
               lowerName == QStringLiteral("ballleft") ||
               lowerName == QStringLiteral("ballright") ||
               lowerName == QStringLiteral("balltop") ||
               lowerName == QStringLiteral("ballbottom") ||
               lowerName.contains(QStringLiteral("pad")) ||
               lowerName == QStringLiteral("z") ||
               lowerName == QStringLiteral("hasenname") ||
               lowerName == QStringLiteral("lochname") ||
               lowerName.contains(QStringLiteral("cloner:stage")) ||
               lowerName.contains(QStringLiteral("hole_at")) ||
               lowerName.contains(QStringLiteral("treffer")) ||
               lowerName.contains(QStringLiteral("punkte"));
    };
    const auto pop = [&]() {
        if (stack.empty())
            throw std::runtime_error(
                "AVM1 stack underflow at action 0x" +
                QString::number(currentOpcode, 16).toStdString() + " offset " +
                std::to_string(currentOffset) + " in " +
                (movie ? movie->path.toStdString() : std::string("no movie")));
        auto value = std::move(stack.back());
        stack.pop_back();
        return value;
    };
    const auto reportUnsupportedAction = [this, &currentOpcode, &currentOffset]() {
        if (!movie)
            return;
        const auto warning = QStringLiteral("Unsupported AVM1 action 0x%1 at offset %2")
                                 .arg(currentOpcode, 2, 16, QLatin1Char('0'))
                                 .arg(currentOffset);
        if (!movie->warnings.contains(warning))
            movie->warnings.push_back(warning);
    };
    const auto branch = [&records, &index](const ActionRecord &record) {
        size_t resolvedIndex = 0;
        const auto resolved = applyVmBranchTarget(
            record.vmInstruction, size_t(records.size()), resolvedIndex);
        if (resolved == VmBranchResult::Taken) {
            index = qsizetype(resolvedIndex);
            return true;
        }
        if (resolved == VmBranchResult::End) {
            if (record.payload.size() != 2) {
                Logger::global().scoped("avm1.branch").debug(
                    "malformed branch operand width at action " +
                    std::to_string(record.opcode) + " offset " +
                    std::to_string(record.offset));
                return false;
            }
            const auto offset = int16_t(uint16_t(uint8_t(record.payload[0])) |
                                        (uint16_t(uint8_t(record.payload[1])) << 8));
            const auto target = int64_t(record.offset) + 3 + record.payload.size() + offset;
            if (qEnvironmentVariableIsSet("NSR_TRACE_AVM1_OPCODES"))
                Logger::global().scoped("avm1.branch").debug(
                    "out-of-range branch from " + std::to_string(record.offset) +
                    " to " + std::to_string(target) + "; ended action block");
            index = qsizetype(resolvedIndex);
            return true;
        }
        if (resolved == VmBranchResult::Invalid)
            return false;
        if (record.payload.size() != 2) {
            Logger::global().scoped("avm1.branch").debug(
                "malformed branch operand width at action " +
                std::to_string(record.opcode) + " offset " +
                std::to_string(record.offset));
            return false;
        }
        const auto offset = int16_t(uint16_t(uint8_t(record.payload[0])) |
                                    (uint16_t(uint8_t(record.payload[1])) << 8));
        const auto target = int64_t(record.offset) + 3 + record.payload.size() + offset;
        switch (record.vmInstruction.branchTarget) {
        case VmBranchTarget::Instruction:
            return false; // handled by the shared VM branch helper above
        case VmBranchTarget::End:
            return false; // handled by the shared VM branch helper above
        case VmBranchTarget::Invalid:
            Logger::global().scoped("avm1.branch").debug(
                "branch target is not an action boundary from action " +
                std::to_string(record.opcode) + " offset " +
                std::to_string(record.offset) + " to " + std::to_string(target));
            return false;
        case VmBranchTarget::None:
            break;
        }
        const auto targetIt = std::find_if(records.cbegin(), records.cend(),
                                           [target](const ActionRecord &candidate) {
                                               return candidate.offset == target;
                                           });
        if (targetIt != records.cend()) {
            index = targetIt - records.cbegin();
            return true;
        }
        const auto endOffset = records.isEmpty()
                                   ? int64_t(0)
                                   : int64_t(records.back().offset) + 1 +
                                         (records.back().opcode >= 0x80
                                              ? 2 + records.back().payload.size()
                                              : 0);
        // The zero terminator is not retained as an ActionRecord, so a branch
        // to that byte is represented as normal end-of-block control flow.
        // Ruffle's AVM1 reader clamps an out-of-range relative seek to the
        // action block end. Preserve that recovery instead of rejecting the
        // whole SWF; offsets that land inside the block still need a decoded
        // action boundary, and a non-boundary seek stops this action block.
        if (target < 0 || target >= endOffset) {
            if (qEnvironmentVariableIsSet("NSR_TRACE_AVM1_OPCODES"))
                Logger::global().scoped("avm1.branch").debug(
                    "out-of-range branch from " + std::to_string(record.offset) +
                    " to " + std::to_string(target) + "; ended action block at " +
                    std::to_string(endOffset));
            index = records.size();
            return true;
        }
        Logger::global().scoped("avm1.branch").debug(
            "branch target is not an action boundary from action " +
            std::to_string(record.opcode) + " offset " +
            std::to_string(record.offset) + " to " + std::to_string(target));
        return false;
    };
    const auto rootNavigation = [this](const AvmValue &frameValue,
                                       const std::vector<AvmValue> &arguments,
                                       bool play) {
        if (!movie)
            return false;
        if (qEnvironmentVariableIsSet("NSR_TRACE_AVM1_TARGET_CONTEXT"))
            Logger::global().scoped("avm1.target").debug(
                "rootNavigation request value=" + avmString(frameValue).toStdString() +
                " currentTarget=" + avm1TargetPath.toStdString() +
                " rootContext=" + std::to_string(avm1CurrentActionIsRoot));
        std::optional<uint64_t> destination;
        if (const auto label = std::get_if<QString>(&frameValue)) {
            for (const auto &scene : movie->scenes) {
                if (scene.name != *label)
                    continue;
                const auto sceneFrame = arguments.size() > 1
                                            ? int64_t(std::trunc(avmNumber(arguments[1])))
                                            : 1;
                if (sceneFrame > 0)
                    destination = uint64_t(scene.offset) + uint64_t(sceneFrame - 1);
                break;
            }
            if (!destination && movie->scenes.isEmpty() &&
                label->compare(QStringLiteral("Main"), Qt::CaseInsensitive) == 0) {
                // Older SWFs can omit DefineSceneAndFrameLabelData while still
                // addressing their authored main scene. Squirrel1's first
                // named control label follows the Main menu by one frame.
                const auto remembered = movie->frameForLabel(QStringLiteral("remember"));
                if (remembered && *remembered > 0)
                    destination = *remembered - 1;
                if (destination)
                    Logger::global().scoped("session.timeline").debug(
                        "resolved implicit Main scene to frame before remember label");
            }
            if (!destination)
                destination = movie->frameForLabel(*label);
        } else {
            const auto frame = int64_t(std::trunc(avmNumber(frameValue)));
            if (frame > 0)
                destination = uint64_t(frame - 1);
        }
        if (!destination || *destination >= movie->timeline.frames.size()) {
            Logger::global().scoped("session.timeline").debug(
                "ignored unresolved root frame target " + avmString(frameValue).toStdString());
            return false;
        }
        if (!movie->actionScript3 && tick == *destination) {
            if (avm1Root)
                avm1Root->set("playing", play);
            paused = !play;
            pauseReason = play ? PauseReason::Runner : PauseReason::Game;
            return true;
        }
        tick = *destination;
        avm1Clock = tick;
        fractional = 0;
        if (avm1Root) {
            avm1Root->set("currentFrame", double(tick + 1));
            avm1Root->set("playing", play);
            avm1Root->set("__timelineExplicitFrame", true);
            avm1Root->set("__timelineLastSessionTick", double(tick));
        }
        const auto refreshBeforeNavigation = metrics.fullTimelineRefreshNanoseconds;
        refreshBoundTimeline(tick);
        if (metrics.enabled) {
            metrics.rootNavigationRefreshNanoseconds +=
                metrics.fullTimelineRefreshNanoseconds - refreshBeforeNavigation;
            ++metrics.rootNavigationRefreshCalls;
        }
        queueFrameSounds(tick);
        paused = !play;
        pauseReason = play ? PauseReason::Runner : PauseReason::Game;
        Logger::global().scoped("session.timeline").debug(
            "root navigation to frame " + std::to_string(tick + 1) +
            (play ? " playing" : " stopped"));
        if (avm1ActionExecutionDepth > 0) {
            avm1DeferredRootFrameScripts.clear();
            avm1DeferredRootFrameScripts.push_back(tick);
        } else if (avm1NavigationDepth >= 16) {
            Logger::global().scoped("session.timeline").debug(
                "stopped recursive frame entry after 16 navigation levels");
            paused = true;
            pauseReason = PauseReason::Unsupported;
        } else {
            ++avm1NavigationDepth;
            const bool entered = runFrameScript(tick);
            --avm1NavigationDepth;
            if (!entered) {
                paused = true;
                pauseReason = PauseReason::Unsupported;
            }
        }
        return true;
    };
    const auto childNavigation = [this, &findAvm1LevelSession, &findAvm1TargetSession](
                                    const AvmObjectPtr &target,
                                    const AvmValue &frameValue, bool play) {
        if (!target)
            return false;
        static const QRegularExpression loadedLevelPath(
            QStringLiteral("^_level([0-9]+)$"),
            QRegularExpression::CaseInsensitiveOption);
        auto targetPath = avm1TargetPath;
        if (targetPath.isEmpty())
            targetPath = avmString(target->get("__timelineTargetPath"));
        if (targetPath.startsWith(QLatin1Char('/')))
            targetPath.remove(0, 1);
        const auto levelMatch = loadedLevelPath.match(targetPath);
        bool levelOk = false;
        const auto levelId = levelMatch.hasMatch()
                                 ? levelMatch.captured(1).toInt(&levelOk)
                                 : -1;
        auto *targetSession = levelOk ? findAvm1LevelSession(levelId)
                                      : findAvm1TargetSession(target);
        if (!targetSession)
            targetSession = this;
        if (!targetSession->movie)
            return false;

        if (levelOk) {
            auto &loaded = *targetSession;
            std::optional<uint64_t> destination;
            if (const auto label = std::get_if<QString>(&frameValue)) {
                destination = loaded.movie->frameForLabel(*label);
            } else {
                const auto frame = int64_t(std::trunc(avmNumber(frameValue)));
                if (frame > 0)
                    destination = std::min<uint64_t>(uint64_t(frame - 1),
                        loaded.movie->timeline.frames.empty()
                            ? 0
                            : loaded.movie->timeline.frames.size() - 1);
            }
            if (!destination || loaded.movie->timeline.frames.empty() ||
                *destination >= loaded.movie->timeline.frames.size()) {
                Logger::global().scoped("avm1.level").debug(
                    "ignored unresolved level navigation to " +
                    avmString(frameValue).toStdString() + " on " +
                    levelMatch.captured(0).toStdString());
                return false;
            }
            if (qEnvironmentVariableIsSet("NSR_PROFILE_AVM1_OPCODE_COSTS"))
                Logger::global().scoped("avm1.navigation.profile").debug(
                    "level target=" + targetPath.toStdString() +
                    " from=" + std::to_string(loaded.tick + 1) +
                    " to=" + std::to_string(*destination + 1) +
                    " play=" + std::to_string(play));
            if (!loaded.movie->actionScript3 && loaded.tick == *destination) {
                if (loaded.avm1Root)
                    loaded.avm1Root->set("playing", play);
                target->set("playing", play);
                loaded.paused = !play;
                loaded.pauseReason = play ? PauseReason::Runner : PauseReason::Game;
                return true;
            }
            loaded.tick = *destination;
            loaded.avm1Clock = loaded.tick;
            loaded.fractional = 0;
            if (loaded.avm1Root) {
                loaded.avm1Root->set("currentFrame", double(loaded.tick + 1));
                loaded.avm1Root->set("playing", play);
                loaded.avm1Root->set("__timelineExplicitFrame", true);
                loaded.avm1Root->set("__timelineLastSessionTick", double(loaded.tick));
            }
            target->set("currentFrame", double(loaded.tick + 1));
            target->set("_currentframe", double(loaded.tick + 1));
            target->set("playing", play);
            target->set("__timelineExplicitFrame", true);
            target->set("__timelineLastSessionTick", double(loaded.tick));
            loaded.refreshBoundTimeline(loaded.tick);
            loaded.queueFrameSounds(loaded.tick);
            loaded.paused = !play;
            loaded.pauseReason = play ? PauseReason::Runner : PauseReason::Game;
            if (++loaded.avm1NavigationDepth > 16) {
                --loaded.avm1NavigationDepth;
                loaded.paused = true;
                loaded.pauseReason = PauseReason::Unsupported;
                return false;
            }
            const bool entered = loaded.runFrameScript(loaded.tick);
            --loaded.avm1NavigationDepth;
            if (!entered) {
                loaded.paused = true;
                loaded.pauseReason = PauseReason::Unsupported;
            }
            Logger::global().scoped("avm1.level").debug(
                "level navigation " + levelMatch.captured(0).toStdString() +
                " frame=" + std::to_string(loaded.tick + 1) +
                (play ? " playing" : " stopped"));
            return entered;
        }

        const auto characterId = uint16_t(std::clamp(
            avmNumber(target->get("characterId")), 0., 65535.));
        const auto sprite = targetSession->movie->sprites.constFind(characterId);
        if (!characterId || sprite == targetSession->movie->sprites.cend() ||
            sprite->frames.empty())
            return false;
        std::optional<uint64_t> destination;
        if (const auto label = std::get_if<QString>(&frameValue)) {
            destination = sprite->frameForLabel(
                *label, !targetSession->movie->actionScript3);
        } else {
            const auto frame = int64_t(std::trunc(avmNumber(frameValue)));
            if (frame <= 1)
                destination = 0;
            else
                destination = std::min<uint64_t>(uint64_t(frame - 1),
                                                 sprite->frames.size() - 1);
        }
        if (!destination || *destination >= sprite->frames.size()) {
            Logger::global().scoped("session.timeline").debug(
                "ignored unresolved child frame target " + avmString(frameValue).toStdString() +
                " on " + targetPath.toStdString());
            return false;
        }
        if (qEnvironmentVariableIsSet("NSR_TRACE_AVM1_NAVIGATION_PROFILE"))
            Logger::global().scoped("avm1.navigation.profile").debug(
                "sprite target=" + targetPath.toStdString() +
                " id=" + std::to_string(characterId) +
                " from=" + std::to_string(uint64_t(avmNumber(target->get("currentFrame")))) +
                " to=" + std::to_string(*destination + 1) +
                " play=" + std::to_string(play));
        if (!targetSession->movie->actionScript3 &&
            avmNumber(target->get("currentFrame")) == double(*destination + 1)) {
            target->set("playing", play);
            return true;
        }
        target->set("currentFrame", double(*destination + 1));
        target->set("playing", play);
        target->set("__timelineExplicitFrame", true);
        target->set("__timelineLastSessionTick", double(targetSession->avm1Clock + 1));
        // A goto enters the destination frame atomically: the entry actions of
        // that frame run in the same pass that installs its placements, before
        // the frame can reach the renderer. Deferring them (executeFrameScripts
        // false) leaves the raw destination placements -- a speech bubble's
        // initial frame or another room's children -- visible for exactly one
        // rendered frame (the one-frame "hunger" flash on leo56 rope-room nav
        // clicks). Bound the entry chain like the root/level guards.
        if (++targetSession->avm1NavigationDepth > 16) {
            --targetSession->avm1NavigationDepth;
            targetSession->paused = true;
            targetSession->pauseReason = PauseReason::Unsupported;
            Logger::global().scoped("session.timeline").debug(
                "stopped recursive clip frame entry after 16 navigation levels");
            return false;
        }
        targetSession->refreshBoundTimeline(targetSession->avm1Clock, false, target);
        // Only the navigated instance's own destination-frame DoAction runs in
        // this pass: the frame must never reach the renderer with its raw
        // placements (the one-frame flashes on leo56 nav clicks). Running the
        // whole subtree's frame scripts instead (executeFrameScripts true)
        // additionally re-runs age-based room-manager DoActions of
        // pre-navigation frames -- in the leo56 generator room the room
        // manager's goto froze `_root.a.seil` (the rope) to its taken frame at
        // room entry, hiding it forever and corrupting the puzzle glyphs.
        // Other clips' scripts keep running on their regular refresh ticks.
        const auto destinationScripts = sprite->frameScripts.value(*destination);
        target->set(QStringLiteral("__lastAvm1FrameScript"),
                    QString::number(*destination));
        if (!destinationScripts.isEmpty()
            && qEnvironmentVariableIsSet("NSR_TRACE_AVM1_TIMELINE_SCRIPTS"))
            Logger::global().scoped("avm1.timeline").debug(
                "sprite=" + std::to_string(characterId) +
                " key=" + avmString(target->get("__timelineInstanceKey")).toStdString() +
                " frame=" + std::to_string(*destination + 1) +
                " scripts=" + std::to_string(destinationScripts.size()));
        for (const auto &bytes : destinationScripts) {
            std::shared_ptr<const Avm1Program> program;
            try {
                program = targetSession->movie->avm1Program(bytes);
            } catch (const std::exception &error) {
                targetSession->paused = true;
                targetSession->pauseReason = PauseReason::Unsupported;
                Logger::global().scoped("avm1.timeline").debug(
                    "sprite frame script failed: " + std::string(error.what()));
                break;
            }
            if (!targetSession->executeActionRecords(program->instructions, {}, target)) {
                targetSession->paused = true;
                targetSession->pauseReason = PauseReason::Unsupported;
                break;
            }
        }
        --targetSession->avm1NavigationDepth;
        if (qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE"))
            Logger::global().scoped("session.timeline").debug(
                "child navigation to " + targetPath.toStdString() +
                " frame " + std::to_string(*destination + 1) +
                (play ? " playing" : " stopped"));
        return true;
    };
    // Declared here so legacy slash/colon variable paths can resolve a target
    // with the same MovieClip path rules as ActionSetTarget below.
    std::function<AvmObjectPtr(const AvmValue &, const AvmObjectPtr &)> resolveAvm1Target;
    const auto legacyPathVariable = [this, &resolveAvm1Target](const QString &name)
        -> QPair<AvmObjectPtr, QString> {
        const auto separator = name.lastIndexOf(QLatin1Char(':'));
        if (separator <= 0 || separator + 1 >= name.size())
            return {};
        const auto targetPath = name.left(separator);
        if (!targetPath.contains(QLatin1Char('/')))
            return {};
        const auto target = resolveAvm1Target(targetPath, avm1Root);
        return target ? qMakePair(target, name.mid(separator + 1))
                      : QPair<AvmObjectPtr, QString>{};
    };
    const auto legacyRootVariable = [this](const QString &name)
        -> QPair<Session *, QString> {
        if (name.startsWith(QStringLiteral("/:")))
            return {this, name.mid(2)};
        static const QString levelZeroPrefix = QStringLiteral("_level0/:");
        if (name.startsWith(levelZeroPrefix, Qt::CaseInsensitive))
            return {avm1ParentSession ? avm1ParentSession : this,
                    name.mid(levelZeroPrefix.size())};
        return {nullptr, {}};
    };
    const auto storeAvm1Variable = [this, &legacyRootVariable,
                                    &legacyPathVariable](const QString &name,
                                                         const AvmValue &value) {
        const auto [rootSession, rootProperty] = legacyRootVariable(name);
        if (rootSession && rootSession->avm1Root) {
            rootSession->avm1Root->set(rootProperty, value);
            rootSession->avm1Globals.insert(rootProperty, value);
            return;
        }
        const auto [pathTarget, pathProperty] = legacyPathVariable(name);
        if (pathTarget) {
            pathTarget->set(pathProperty, value);
            return;
        }
        for (auto it = avm1WithScopes.rbegin(); it != avm1WithScopes.rend(); ++it) {
            if (*it && (*it)->contains(name)) {
                (*it)->set(name, value);
                return;
            }
        }
        for (auto it = avm1LocalScopes.rbegin(); it != avm1LocalScopes.rend(); ++it) {
            if (it->contains(name)) {
                it->insert(name, value);
                return;
            }
        }
        if (name.startsWith(QStringLiteral("_root.")) && avm1Root) {
            const auto property = name.mid(6);
            avm1Root->set(property, value);
            avm1Globals.insert(property, value);
        } else if (avm1ExecutionTarget && avm1ExecutionTarget != avm1Root) {
            avm1ExecutionTarget->set(name, value);
        } else {
            avm1Globals.insert(name, value);
            if (avm1Root)
                avm1Root->set(name, value);
        }
    };
    const auto readAvm1Variable = [this, &legacyRootVariable,
                                  &legacyPathVariable](const QString &name)
        -> AvmValue {
        const auto [rootSession, rootProperty] = legacyRootVariable(name);
        if (rootSession && rootSession->avm1Root)
            return rootSession->avm1Root->get(rootProperty);
        const auto [pathTarget, pathProperty] = legacyPathVariable(name);
        if (pathTarget)
            return pathTarget->get(pathProperty);
        for (auto it = avm1WithScopes.rbegin(); it != avm1WithScopes.rend(); ++it) {
            if (*it && (*it)->contains(name))
                return (*it)->get(name);
        }
        for (auto it = avm1LocalScopes.rbegin(); it != avm1LocalScopes.rend(); ++it) {
            if (it->contains(name))
                return it->value(name);
        }
        if (name == QStringLiteral("_root"))
            return avm1Root ? AvmValue(avm1Root) : AvmValue(std::monostate{});
        if (name == QStringLiteral("this"))
            return avm1ExecutionTarget ? AvmValue(avm1ExecutionTarget)
                                       : (avm1Root ? AvmValue(avm1Root)
                                                   : AvmValue(std::monostate{}));
        if (name.startsWith(QStringLiteral("_root.")) && avm1Root) {
            const auto property = name.mid(6);
            auto value = AvmValue(avm1Root);
            for (const auto &part : property.split('.', Qt::SkipEmptyParts)) {
                const auto object = std::get_if<AvmObjectPtr>(&value);
                if (!object || !*object)
                    return std::monostate{};
                value = (*object)->get(part);
            }
            return value;
        }
        if (avm1ExecutionTarget && avm1ExecutionTarget->contains(name))
            return avm1ExecutionTarget->get(name);
        return avm1Globals.value(name, AvmValue(std::monostate{}));
    };
    const auto pushAvm1Enumeration = [this, &stack](const AvmValue &value) {
        // Ruffle's AVM1 reader uses undefined as the for-in end sentinel;
        // Adobe's SWF v10 text instead describes a null sentinel.
        stack.emplace_back(std::monostate{});
        const auto object = std::get_if<AvmObjectPtr>(&value);
        if (!object || !*object)
            return;
        auto names = (*object)->propertyNames();
        const bool timelineObject = *object == avm1Root ||
                                    (*object)->contains("__timelineOwner");
        if (timelineObject) {
            // Timeline bookkeeping and MovieClip's built-in properties live
            // beside script variables in AvmObject, but ActionEnumerate must
            // expose only the clip's dynamic names and placed child instances.
            static const QSet<QString> builtInProperties = {
                QStringLiteral("characterid"), QStringLiteral("currentframe"),
                QStringLiteral("totalframes"), QStringLiteral("playing"),
                QStringLiteral("framesloaded"), QStringLiteral("name"),
                QStringLiteral("x"), QStringLiteral("y"),
                QStringLiteral("scalex"), QStringLiteral("scaley"),
                QStringLiteral("alpha"), QStringLiteral("visible"),
                QStringLiteral("width"), QStringLiteral("height"),
                QStringLiteral("rotation"), QStringLiteral("target"),
                QStringLiteral("droptarget"), QStringLiteral("url"),
                QStringLiteral("highquality"), QStringLiteral("focusrect"),
                QStringLiteral("soundbuffertime"), QStringLiteral("quality"),
                QStringLiteral("mousex"), QStringLiteral("mousey")};
            names.erase(std::remove_if(names.begin(), names.end(), [&](const QString &name) {
                            return name.startsWith(QStringLiteral("__")) ||
                                   builtInProperties.contains(name.toLower());
                        }),
                        names.end());
        }
        names.sort(Qt::CaseSensitive);
        for (auto it = names.crbegin(); it != names.crend(); ++it)
            stack.emplace_back(*it);
    };
    resolveAvm1Target = [this, &findAvm1LevelSession](
                                      const AvmValue &target,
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
            // named property alias is temporarily absent during frame
            // rebinding. AVM1 target paths resolve through the display list,
            // so consult the active placed children before failing the path.
            for (size_t i = 0; i < current->childCount(); ++i) {
                const auto child = current->childAt(i);
                if (child && avmTruthy(child->get("__timelinePlaced")) &&
                    (avmString(child->get("__timelineInstanceName")) == name ||
                     (legacyCaseInsensitiveTargets &&
                      avmString(child->get("__timelineInstanceName")).compare(
                          name, Qt::CaseInsensitive) == 0))) {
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
            const auto levelId = match.hasMatch()
                                     ? match.captured(1).toInt(&levelOk)
                                     : -1;
            if (levelOk) {
                if (levelId == 0) {
                    Session *host = this;
                    while (host->avm1ParentSession)
                        host = host->avm1ParentSession;
                    current = host->avm1Root;
                } else if (auto *level = findAvm1LevelSession(levelId)) {
                    current = level->avm1Root;
                } else {
                    return AvmObjectPtr{};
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
    };
    const auto setAvm1Target = [this, &resolveAvm1Target,
                                &avm1BaseExecutionTarget](const AvmValue &target) {
        if (std::holds_alternative<std::monostate>(target)) {
            if (movie && movie->swf.version <= 6) {
                avm1ExecutionTarget = avm1BaseExecutionTarget;
                avm1TargetPath = avm1ExecutionTarget
                                     ? avmString(avm1ExecutionTarget->get("__timelineTargetPath"))
                                     : QString();
            } else {
                avm1ExecutionTarget.reset();
                avm1TargetPath.clear();
            }
        } else {
            const auto path = avmString(target).trimmed();
            // SetTarget paths in one DoAction are expressed from that action's
            // original timeline, even while the selected target changes. An
            // empty target restores the DoAction's timeline as well.
            const auto resolved = path.isEmpty()
                                      ? avm1BaseExecutionTarget
                                      : resolveAvm1Target(target, avm1BaseExecutionTarget);
            avm1ExecutionTarget = resolved;
            auto globalPath = path;
            if (globalPath.startsWith(QLatin1Char('/')))
                globalPath.remove(0, 1);
            while (globalPath.endsWith(QLatin1Char('/')))
                globalPath.chop(1);
            static const QRegularExpression globalLevel(
                QStringLiteral("^_level[0-9]+(?:[/.:]|$)"),
                QRegularExpression::CaseInsensitiveOption);
            avm1TargetPath = globalLevel.match(globalPath).hasMatch()
                                 ? globalPath
                                 : resolved ? avmString(resolved->get("__timelineTargetPath"))
                                            : path;
            if (avm1TargetPath.isEmpty() && resolved == avm1Root)
                avm1TargetPath = QStringLiteral("_root");
        }
        avm1CurrentActionIsRoot = avm1ExecutionTarget && avm1ExecutionTarget == avm1Root;
        if (qEnvironmentVariableIsSet("NSR_TRACE_AVM1_TARGET_CONTEXT")) {
            const auto describe = [](const AvmObjectPtr &object) {
                if (!object)
                    return std::string("null");
                return avmString(object->get("__timelineTargetPath")).toStdString() +
                       "#" + std::to_string(uint16_t(std::clamp(
                           avmNumber(object->get("characterId")), 0., 65535.)));
            };
            Logger::global().scoped("avm1.target").debug(
                "SetTarget context base=" + describe(avm1BaseExecutionTarget) +
                " selected=" + describe(avm1ExecutionTarget) +
                " targetType=" + std::to_string(target.index()));
        }
    };
    const auto getAvm1DisplayProperty = [this](const AvmObjectPtr &object,
                                               int index) -> AvmValue {
        static const QStringList properties = {
            QStringLiteral("_x"), QStringLiteral("_y"), QStringLiteral("_xscale"),
            QStringLiteral("_yscale"), QStringLiteral("_currentframe"),
            QStringLiteral("_totalframes"), QStringLiteral("_alpha"),
            QStringLiteral("_visible"), QStringLiteral("_width"),
            QStringLiteral("_height"), QStringLiteral("_rotation"),
            QStringLiteral("_target"), QStringLiteral("_framesloaded"),
            QStringLiteral("_name"), QStringLiteral("_droptarget"),
            QStringLiteral("_url"), QStringLiteral("_highquality"),
            QStringLiteral("_focusrect"), QStringLiteral("_soundbuftime"),
            QStringLiteral("_quality"), QStringLiteral("_xmouse"),
            QStringLiteral("_ymouse")};
        if (!object || index < 0 || index >= properties.size())
            return AvmValue(std::monostate{});
        const auto rootTarget = object == avm1Root;
        const auto member = [&object](const QString &name, const AvmValue &fallback) {
            return object->contains(name) ? object->get(name) : fallback;
        };
        const auto timelineBounds = [this, &object, &member]() -> QRectF {
            if (!movie || !object || !object->contains("__timelineOwner"))
                return {};
            const auto characterId = avmNumber(object->get("characterId"));
            const auto currentFrame = avmNumber(member(QStringLiteral("currentFrame"), 1.));
            if (!std::isfinite(characterId) || characterId <= 0. ||
                !std::isfinite(currentFrame) || currentFrame < 1.)
                return {};
            return movie->characterBounds(
                uint16_t(std::clamp(characterId, 1., 65535.)),
                uint64_t(std::clamp(currentFrame - 1., 0., double(UINT32_MAX))));
        };
        switch (index) {
        case 0: return member(QStringLiteral("x"), 0.);
        case 1: return member(QStringLiteral("y"), 0.);
        case 2: return std::abs(avmNumber(member(QStringLiteral("scaleX"), 1.))) * 100.;
        case 3: return std::abs(avmNumber(member(QStringLiteral("scaleY"), 1.))) * 100.;
        case 4: return rootTarget ? member(QStringLiteral("currentFrame"), double(tick + 1))
                                  : member(QStringLiteral("currentFrame"), 1.);
        case 5: return rootTarget && movie
                           ? AvmValue(double(movie->timeline.frames.size()))
                           : member(QStringLiteral("totalFrames"), 1.);
        case 6: return avmNumber(member(QStringLiteral("alpha"), 1.)) * 100.;
        case 7: return member(QStringLiteral("visible"), true);
        case 8:
        case 9: {
            const auto bounds = timelineBounds();
            if (!bounds.isEmpty()) {
                const auto scaleX = avmNumber(member(QStringLiteral("scaleX"), 1.));
                const auto scaleY = avmNumber(member(QStringLiteral("scaleY"), 1.));
                const auto rotation = avmNumber(member(QStringLiteral("rotation"), 0.));
                QTransform transform;
                transform.rotate(rotation);
                transform.scale(scaleX, scaleY);
                const auto displayedBounds = transform.mapRect(bounds);
                return index == 8 ? displayedBounds.width() : displayedBounds.height();
            }
            return member(index == 8 ? QStringLiteral("width") : QStringLiteral("height"), 0.);
        }
        case 10: return member(QStringLiteral("rotation"), 0.);
        case 11: return member(QStringLiteral("target"), QStringLiteral("_root"));
        case 12: return rootTarget && movie
                            ? AvmValue(double(movie->timeline.frames.size()))
                            : member(QStringLiteral("framesLoaded"), 1.);
        case 13: return member(QStringLiteral("name"), QString{});
        case 14: return member(QStringLiteral("dropTarget"), QString{});
        case 15: return movie ? AvmValue(movie->path) : AvmValue(QString{});
        case 16: return member(QStringLiteral("highQuality"), true);
        case 17: return member(QStringLiteral("focusRect"), true);
        case 18: return member(QStringLiteral("soundBufferTime"), 5.);
        case 19: return member(QStringLiteral("quality"), QStringLiteral("HIGH"));
        case 20: return member(QStringLiteral("mouseX"), 0.);
        case 21: return member(QStringLiteral("mouseY"), 0.);
        default: return AvmValue(std::monostate{});
        }
    };
    const auto getAvm1Member = [&getAvm1DisplayProperty](const AvmObjectPtr &object,
                                                         const QString &name) {
        static const QStringList names = {
            QStringLiteral("_x"), QStringLiteral("_y"), QStringLiteral("_xscale"),
            QStringLiteral("_yscale"), QStringLiteral("_currentframe"),
            QStringLiteral("_totalframes"), QStringLiteral("_alpha"),
            QStringLiteral("_visible"), QStringLiteral("_width"),
            QStringLiteral("_height"), QStringLiteral("_rotation")};
        const auto index = names.indexOf(name.toLower());
        return index >= 0 ? getAvm1DisplayProperty(object, index)
                          : (object ? object->get(name) : AvmValue(std::monostate{}));
    };
    const auto setAvm1Member = [](const AvmObjectPtr &object, const QString &name,
                                  const AvmValue &value) {
        if (!object)
            return;
        const auto lower = name.toLower();
        if (lower == "_x") object->set("x", avmNumber(value));
        else if (lower == "_y") object->set("y", avmNumber(value));
        else if (lower == "_xscale") object->set("scaleX", avmNumber(value) / 100.);
        else if (lower == "_yscale") object->set("scaleY", avmNumber(value) / 100.);
        else if (lower == "_alpha") object->set("alpha", avmNumber(value) / 100.);
        else if (lower == "_visible") object->set("visible", avmTruthy(value));
        else if (lower == "_rotation") object->set("rotation", avmNumber(value));
        else if (lower == "_width") object->set("width", avmNumber(value));
        else if (lower == "_height") object->set("height", avmNumber(value));
        else object->set(name, value);
    };
    const auto resolveActionProgram =
        [this](const QByteArray &source, uint8_t version)
            -> std::shared_ptr<const Avm1Program> {
        if (movie)
            return movie->avm1Program(source, version);
        auto program = std::make_shared<Avm1Program>();
        program->sourceBytes = source;
        program->swfVersion = version ? version : uint8_t(3);
        program->instructions = Movie::decodeActionRecords(source, program->swfVersion);
        return program;
    };
    while (index < records.size()) {
        const auto &record = records[index];
        const auto opcode = record.opcode;
        const Avm1OpcodeProfileScope opcodeProfile{
            profileOpcodeCosts ? &metrics : nullptr, opcode,
            profileOpcodeCosts ? std::chrono::steady_clock::now()
                               : std::chrono::steady_clock::time_point{}};
        currentOpcode = opcode;
        currentOffset = record.offset;
        const auto &payload = record.payload;
        std::optional<VmInstruction> loweredInstruction;
        if (record.validation == Avm1RecordValidation::Unchecked &&
            record.vmInstruction.opcode == VmOpcode::SourceSpecific &&
            record.vmInstruction.sourceOpcode == 0 &&
            record.vmInstruction.sourceOffset == 0)
            loweredInstruction = lowerAvm1Action(opcode, record.swfVersion, record.offset);
        const auto &instruction = loweredInstruction ? *loweredInstruction
                                                     : record.vmInstruction;
        if (traceOpcodes)
            Logger::global().scoped("avm1.step").debug(
                "offset=" + std::to_string(currentOffset) + " opcode=0x" +
                QString::number(opcode, 16).toStdString() + " stack=" +
                std::to_string(stack.size()) + " functionDepth=" +
                std::to_string(avm1FunctionReturns.size()) + " target=" +
                avm1TargetPath.toStdString() + " root=" +
                std::to_string(avm1CurrentActionIsRoot));
        if (qEnvironmentVariableIsSet("NSR_TRACE_AVM1_LEVEL_PROPERTIES") &&
            avm1CurrentActionIsRoot && currentOffset < 600 && opcode == 0x96) {
            QStringList pushed;
            for (const auto &operand : instruction.operands)
                pushed.push_back(avmString(operand.literal));
            Logger::global().scoped("avm1.level.value").debug(
                "offset=" + std::to_string(currentOffset) +
                " pushed=" + pushed.join(QLatin1Char('|')).toStdString());
        }
        if (record.validation != Avm1RecordValidation::Valid) {
            switch (record.validation) {
            case Avm1RecordValidation::UnknownAction:
                reportUnsupportedAction();
                Logger::global().scoped("avm1").debug(
                    "unknown action " + std::to_string(opcode) + " in SWF " +
                    std::to_string(record.swfVersion));
                return false;
            case Avm1RecordValidation::Unavailable:
                Logger::global().scoped("avm1").debug(
                    "action " + std::to_string(opcode) + " is unavailable in SWF " +
                    std::to_string(record.swfVersion));
                return false;
            case Avm1RecordValidation::InvalidOperands:
                Logger::global().scoped("avm1").debug(
                    "action " + std::to_string(opcode) +
                    " violates its resolved operand shape");
                return false;
            case Avm1RecordValidation::Unchecked:
                if (record.schemaApplied && !record.schemaDefined) {
                    reportUnsupportedAction();
                    Logger::global().scoped("avm1").debug(
                        "unknown action " + std::to_string(opcode) + " in SWF " +
                        std::to_string(record.swfVersion));
                    return false;
                }
                if (record.schemaDefined && !record.available) {
                    Logger::global().scoped("avm1").debug(
                        "action " + std::to_string(opcode) + " is unavailable in SWF " +
                        std::to_string(record.swfVersion));
                    return false;
                }
                if (record.schemaDefined && !record.operandsValid) {
                    Logger::global().scoped("avm1").debug(
                        "action " + std::to_string(opcode) +
                        " violates its resolved operand shape");
                    return false;
                }
                break;
            case Avm1RecordValidation::Valid:
                break;
            }
        }
        if (metrics.enabled)
            ++metrics.avm1ActionDispatches;
        if (instruction.opcode == VmOpcode::ReturnValue &&
            avm1FunctionReturns.empty())
            return false;
        if (instruction.opcode != VmOpcode::SourceSpecific) {
            const auto vmResult = executeVmInstruction(
                instruction, stack,
                [&registers](uint16_t registerIndex) -> std::optional<AvmValue> {
                    if (registerIndex >= registers.size())
                        return std::nullopt;
                    return registers[registerIndex];
                },
                [&constantPool](uint16_t constantIndex) -> std::optional<AvmValue> {
                    if (size_t(constantIndex) >= constantPool.size())
                        return std::nullopt;
                    return AvmValue(constantPool[constantIndex]);
                },
                [&branch, &record](const VmInstruction &) { return branch(record); },
                [&](const VmInstruction &) -> std::optional<bool> {
                    if (payload.size() != 2)
                        return std::nullopt;
                    const auto conditionValue = pop();
                    const auto condition = avm1ConditionTruthy(
                        conditionValue, record.swfVersion);
                    if (qEnvironmentVariableIsSet(
                            "NSR_TRACE_AVM1_LEVEL_PROPERTIES") &&
                        avm1CurrentActionIsRoot && currentOffset < 600)
                        Logger::global().scoped("avm1.level.branch").debug(
                            "offset=" + std::to_string(currentOffset) +
                            " value=" + avmString(conditionValue).toStdString() +
                            " truthy=" + std::to_string(condition ? 1 : 0));
                    return condition;
                },
                [&](VmOpcode operation) {
                    if (operation == VmOpcode::Swap && opcode == 0x4d)
                        throw std::runtime_error("AVM1 StackSwap needs two stack values");
                    throw std::runtime_error(
                        "AVM1 stack underflow at action 0x" +
                        QString::number(currentOpcode, 16).toStdString() + " offset " +
                        std::to_string(currentOffset) + " in " +
                        (movie ? movie->path.toStdString() : std::string("no movie")));
                },
                [&](const VmInstruction &instruction) {
                    if (!avm1vm::executeValueOperation(
                            instruction, stack, pop,
                            [](const AvmObjectPtr &object) {
                                return object && object->contains("characterId");
                            }))
                        throw std::runtime_error("unsupported lowered AVM1 value action");
                    return true;
                },
                [&](const VmInstruction &instruction) {
                    switch (instruction.opcode) {
                    case VmOpcode::AudioOperation:
                        if (instruction.sourceOpcode != 0x09)
                            return false;
                        timelineSoundEvents.push_back(
                            {QStringLiteral("stopAll"), 0, 0., 1., 0.});
                        return true;
                    case VmOpcode::RandomNumberOperation: {
                        return avm1vm::executeRandomNumberOperation(
                            instruction, stack, pop,
                            [this](double number) {
                                int32_t maximum = 0;
                                if (std::isfinite(number)) {
                                    if (number >=
                                        double(std::numeric_limits<int32_t>::max()))
                                        maximum = std::numeric_limits<int32_t>::max();
                                    else if (number <=
                                             double(std::numeric_limits<int32_t>::min()))
                                        maximum = std::numeric_limits<int32_t>::min();
                                    else
                                        maximum = int32_t(std::trunc(number));
                                } else if (number > 0.) {
                                    maximum = std::numeric_limits<int32_t>::max();
                                }
                                if (maximum <= 0)
                                    return 0.;
                                avm1RandomState ^= avm1RandomState >> 12;
                                avm1RandomState ^= avm1RandomState << 25;
                                avm1RandomState ^= avm1RandomState >> 27;
                                const auto random31 = uint32_t(
                                    (avm1RandomState * 0x2545F4914F6CDD1DULL) >> 33);
                                return double(random31 % uint32_t(maximum));
                            });
                    }
                    case VmOpcode::TraceOperation:
                        Logger::global().scoped("avm1.trace").info(
                            avmString(pop()).toStdString());
                        return true;
                    case VmOpcode::ReadClock:
                        return executeVmReadClock(
                            instruction, stack, [this] {
                                return AvmValue(double(uint32_t(
                                    avm1ElapsedMilliseconds())));
                            });
                    case VmOpcode::WaitForFrame:
                    case VmOpcode::WaitForFrame2:
                        if (instruction.source != VmSource::Avm1)
                            return false;
                        if (payload.size() !=
                            (instruction.opcode == VmOpcode::WaitForFrame ? 3 : 1))
                            return false;
                        return executeVmWaitForFrame(
                            instruction, pop,
                            [&](const VmInstruction &waitInstruction) {
                                if (waitInstruction.opcode == VmOpcode::WaitForFrame) {
                                    const auto frame = uint16_t(uint8_t(payload[0])) |
                                                       (uint16_t(uint8_t(payload[1])) << 8);
                                    Logger::global().scoped("avm1").debug(
                                        "satisfied offline WaitForFrame action for frame " +
                                        std::to_string(frame));
                                } else {
                                    Logger::global().scoped("avm1").debug(
                                        "satisfied offline WaitForFrame2 action");
                                }
                            });
                    case VmOpcode::OfflineRequest:
                        if (instruction.source != VmSource::Avm1 ||
                            payload.size() != 1)
                            return false;
                        return executeVmOfflineRequest(
                            instruction, pop,
                            [&](const VmInstruction &, AvmValue url,
                                AvmValue target) {
                                const auto flags = uint8_t(payload[0]);
                                const auto urlText = avmString(url);
                                const auto targetText = avmString(target);
                                if (flags & 0x40u) {
                                    static const QRegularExpression levelPattern(
                                        QStringLiteral("^_level([0-9]+)$"),
                                        QRegularExpression::CaseInsensitiveOption);
                                    const auto match = levelPattern.match(targetText);
                                    bool ok = false;
                                    const auto level = match.hasMatch()
                                                           ? match.captured(1).toInt(&ok)
                                                           : -1;
                                    if (ok && level > 0) {
                                        if (urlText.isEmpty())
                                            unloadAvm1Level(level);
                                        else
                                            loadAvm1Level(level, urlText);
                                        return;
                                    }
                                }
                                Logger::global().scoped("avm1").debug(
                                    QStringLiteral("ignored offline GetURL2 action url=\"%1\" target=\"%2\" flags=0x%3")
                                        .arg(urlText, targetText)
                                        .arg(flags, 2, 16, QLatin1Char('0'))
                                        .toStdString());
                            });
                    case VmOpcode::NavigationOperation:
                        switch (instruction.sourceOpcode) {
                        case 0x20:
                            return executeVmNavigationOperand(
                                instruction, pop,
                                [&](const VmInstruction &, AvmValue target) {
                                    setAvm1Target(target);
                                });
                        case 0x81: {
                            const auto frame = instruction.immediate;
                            if (avm1CurrentActionIsRoot) {
                                if (!rootNavigation(double(frame + 1), {}, false))
                                    Logger::global().scoped("avm1.timeline").debug(
                                        "ignored unresolved root GotoFrame target " +
                                        std::to_string(frame));
                            } else if (avm1ExecutionTarget) {
                                childNavigation(avm1ExecutionTarget, double(frame + 1), false);
                            }
                            return true;
                        }
                        case 0x8c: {
                            if (instruction.operands.empty())
                                return false;
                            const auto label = std::get_if<QString>(
                                &instruction.operands.front().literal);
                            if (!label)
                                return false;
                            if (qEnvironmentVariableIsSet("NSR_TRACE_AVM1_TARGET_CONTEXT"))
                                Logger::global().scoped("avm1.target").debug(
                                    "GotoLabel context root=" +
                                    std::to_string(avm1CurrentActionIsRoot) +
                                    " target=" + avm1TargetPath.toStdString() +
                                    " label=" + label->toStdString());
                            if (avm1CurrentActionIsRoot && movie && !label->isEmpty()) {
                                const auto navigated = rootNavigation(*label, {}, false);
                                if (qEnvironmentVariableIsSet("NSR_TRACE_INPUT"))
                                    Logger::global().scoped("avm1.timeline").debug(
                                        "root GotoLabel " + label->toStdString() +
                                        (navigated ? " applied" : " unresolved"));
                            } else if (!avm1CurrentActionIsRoot &&
                                       avm1ExecutionTarget && !label->isEmpty()) {
                                if (!childNavigation(avm1ExecutionTarget, *label, false))
                                    Logger::global().scoped("avm1.timeline").debug(
                                        "unresolved child-target GotoLabel " +
                                        label->toStdString() + " on " +
                                        avm1TargetPath.toStdString());
                            }
                            return true;
                        }
                        case 0x8b: {
                            if (instruction.operands.empty())
                                return false;
                            const auto target = std::get_if<QString>(
                                &instruction.operands.front().literal);
                            if (!target)
                                return false;
                            setAvm1Target(*target);
                            if (qEnvironmentVariableIsSet("NSR_TRACE_INPUT"))
                                Logger::global().scoped("avm1.target").debug(
                                    "SetTarget " + target->toStdString() +
                                    " resolved=" + avm1TargetPath.toStdString() +
                                    " character=" +
                                    std::to_string(avm1ExecutionTarget
                                        ? uint16_t(std::clamp(
                                              avmNumber(avm1ExecutionTarget->get(
                                                  "characterId")),
                                              0., 65535.))
                                        : 0));
                            return true;
                        }
                        case 0x9f: {
                            if (payload.size() != 1 && payload.size() != 3)
                                return false;
                            const auto flags = uint8_t(payload[0]);
                            if (flags & ~uint8_t(3))
                                return false;
                            uint16_t sceneOffset = 0;
                            if (flags & 2) {
                                if (payload.size() != 3)
                                    return false;
                                sceneOffset = uint16_t(uint8_t(payload[1])) |
                                              (uint16_t(uint8_t(payload[2])) << 8);
                            } else if (payload.size() != 1) {
                                return false;
                            }
                            return executeVmNavigationOperand(
                                instruction, pop,
                                [&](const VmInstruction &, AvmValue frame) {
                                    if (avm1TargetPath.isEmpty() ||
                                        avm1TargetPath == QStringLiteral("_root")) {
                                        const auto number = int64_t(
                                            std::trunc(avmNumber(frame)));
                                        if (number > 0 && avm1CurrentActionIsRoot)
                                            rootNavigation(
                                                double(number + sceneOffset), {},
                                                flags & 1);
                                    } else if (avm1ExecutionTarget) {
                                        childNavigation(avm1ExecutionTarget, frame,
                                                        flags & 1);
                                    } else {
                                        Logger::global()
                                            .scoped("avm1.timeline")
                                            .debug(
                                                "ignored target-frame navigation on " +
                                                avm1TargetPath.toStdString());
                                    }
                                });
                        }
                        default:
                            return false;
                        }
                    case VmOpcode::TimelineOperation:
                        switch (instruction.sourceOpcode) {
                        case 0x04: {
                            if (avm1CurrentActionIsRoot) {
                                const auto total = movie
                                                       ? movie->timeline.frames.size()
                                                       : 0;
                                if (tick + 1 < total)
                                    rootNavigation(double(tick + 2), {}, false);
                            } else if (avm1ExecutionTarget) {
                                const auto total = std::max(
                                    1., avmNumber(avm1ExecutionTarget->get(
                                            "totalFrames")));
                                const auto current = std::max(
                                    1., avmNumber(avm1ExecutionTarget->get(
                                            "currentFrame")));
                                if (current < total) {
                                    avm1ExecutionTarget->set("currentFrame",
                                                             current + 1.);
                                    avm1ExecutionTarget->set("playing", false);
                                    avm1ExecutionTarget->set(
                                        "__timelineExplicitFrame", true);
                                    avm1ExecutionTarget->set(
                                        "__timelineLastSessionTick",
                                        double(avm1Clock));
                                }
                            }
                            return true;
                        }
                        case 0x05:
                            if (avm1CurrentActionIsRoot) {
                                if (tick > 0)
                                    rootNavigation(double(tick), {}, false);
                            } else if (avm1ExecutionTarget) {
                                const auto current = std::max(
                                    1., avmNumber(avm1ExecutionTarget->get(
                                            "currentFrame")));
                                if (current > 1.) {
                                    avm1ExecutionTarget->set("currentFrame",
                                                             current - 1.);
                                    avm1ExecutionTarget->set("playing", false);
                                    avm1ExecutionTarget->set(
                                        "__timelineExplicitFrame", true);
                                    avm1ExecutionTarget->set(
                                        "__timelineLastSessionTick",
                                        double(avm1Clock));
                                }
                            }
                            return true;
                        case 0x06:
                            if (avm1CurrentActionIsRoot) {
                                paused = false;
                                if (avm1Root)
                                    avm1Root->set("playing", true);
                            } else if (avm1ExecutionTarget) {
                                avm1ExecutionTarget->set("playing", true);
                                if (auto *owner = findAvm1TargetSession(avm1ExecutionTarget);
                                    owner && owner != this && owner->avm1Root == avm1ExecutionTarget) {
                                    owner->paused = false;
                                    owner->pauseReason = PauseReason::Runner;
                                }
                            }
                            return true;
                        case 0x07:
                            if (avm1CurrentActionIsRoot) {
                                paused = true;
                                pauseReason = PauseReason::Game;
                                if (avm1Root)
                                    avm1Root->set("playing", false);
                            } else if (avm1ExecutionTarget) {
                                avm1ExecutionTarget->set("playing", false);
                                if (auto *owner = findAvm1TargetSession(avm1ExecutionTarget);
                                    owner && owner != this && owner->avm1Root == avm1ExecutionTarget) {
                                    owner->paused = true;
                                    owner->pauseReason = PauseReason::Game;
                                }
                            }
                            return true;
                        default:
                            return false;
                        }
                    case VmOpcode::StoreRegister:
                        return avm1vm::executeRegisterOperation(
                            instruction, stack, registers);
                    case VmOpcode::LoadConstantPool:
                        return avm1vm::executeConstantPoolOperation(
                            instruction, constantPool);
                    case VmOpcode::GetMember:
                    case VmOpcode::SetMember:
                        return avm1vm::executeMemberOperation(
                            instruction, stack, pop,
                            [&](AvmValue target, const QString &name) {
                                if (const auto object =
                                        std::get_if<AvmObjectPtr>(&target);
                                    object && *object) {
                                    const auto value = getAvm1Member(*object, name);
                                    if (qEnvironmentVariableIsSet(
                                            "NSR_TRACE_AVM1_LEVEL_PROPERTIES") &&
                                        avm1CurrentActionIsRoot && currentOffset < 600) {
                                        Logger::global().scoped("avm1.level.member").debug(
                                            "offset=" + std::to_string(currentOffset) +
                                            " object=" +
                                            avmString((*object)->get("__timelineTargetPath"))
                                                .toStdString() +
                                            " name=" + name.toStdString() + " value=" +
                                            avmString(value).toStdString());
                                    }
                                    return value;
                                }
                                if (qEnvironmentVariableIsSet(
                                        "NSR_TRACE_AVM1_LEVEL_PROPERTIES") &&
                                    avm1CurrentActionIsRoot && currentOffset < 600)
                                    Logger::global().scoped("avm1.level.member").debug(
                                        "offset=" + std::to_string(currentOffset) +
                                        " object=undefined name=" + name.toStdString() +
                                        " value=undefined");
                                return AvmValue(std::monostate{});
                            },
                            [&](AvmValue target, const QString &name,
                                AvmValue value) {
                                if (const auto object =
                                        std::get_if<AvmObjectPtr>(&target);
                                    object && *object)
                                    setAvm1Member(*object, name, value);
                            });
                    case VmOpcode::ReadDisplayProperty:
                    case VmOpcode::WriteDisplayProperty:
                        if (instruction.source != VmSource::Avm1)
                            return false;
                        return executeVmDisplayPropertyOperation(
                            instruction, stack, pop,
                            [&](AvmValue target, AvmValue indexValue) {
                                const auto propertyIndex = avmNumber(indexValue);
                                const auto object = resolveAvm1Target(
                                    target, avm1ExecutionTarget);
                                if (!std::isfinite(propertyIndex) ||
                                    propertyIndex < 0. || propertyIndex >= 22.)
                                    return AvmValue(std::monostate{});
                                const auto index = int(std::trunc(propertyIndex));
                                const auto value = getAvm1DisplayProperty(object, index);
                                const auto targetName = avmString(target);
                                if (qEnvironmentVariableIsSet(
                                        "NSR_TRACE_AVM1_LEVEL_PROPERTIES") &&
                                    avm1CurrentActionIsRoot) {
                                    Logger::global().scoped("avm1.level.property").debug(
                                        "offset=" + std::to_string(currentOffset) +
                                        " target=" + targetName.toStdString() +
                                        " index=" + std::to_string(index) +
                                        " resolved=" +
                                        (object ? avmString(object->get("__timelineTargetPath"))
                                                      .toStdString()
                                                : std::string("undefined")) +
                                        " value=" + avmString(value).toStdString());
                                }
                                return value;
                            },
                            [&](AvmValue target, AvmValue indexValue,
                                AvmValue value) {
                                const auto propertyIndex = avmNumber(indexValue);
                                const auto object = resolveAvm1Target(
                                    target, avm1ExecutionTarget);
                                if (!object || !std::isfinite(propertyIndex) ||
                                    propertyIndex < 0. || propertyIndex >= 22.) {
                                    Logger::global().scoped("avm1.display").debug(
                                        "ignored SetProperty target=" +
                                        avmString(target).toStdString() + " index=" +
                                        avmString(indexValue).toStdString() + " resolved=" +
                                        (object ? avmString(object->get("__timelineTargetPath"))
                                                      .toStdString()
                                                : std::string("undefined")));
                                    return;
                                }
                                const auto index = int(std::trunc(propertyIndex));
                                switch (index) {
                                case 0:
                                    object->set(QStringLiteral("x"), avmNumber(value));
                                    break;
                                case 1:
                                    object->set(QStringLiteral("y"), avmNumber(value));
                                    break;
                                case 2:
                                    object->set(QStringLiteral("scaleX"),
                                                avmNumber(value) / 100.);
                                    break;
                                case 3:
                                    object->set(QStringLiteral("scaleY"),
                                                avmNumber(value) / 100.);
                                    break;
                                case 6:
                                    object->set(QStringLiteral("alpha"),
                                                avmNumber(value) / 100.);
                                    break;
                                case 7:
                                    object->set(QStringLiteral("visible"),
                                                avmTruthy(value));
                                    break;
                                case 8:
                                    object->set(QStringLiteral("width"), avmNumber(value));
                                    break;
                                case 9:
                                    object->set(QStringLiteral("height"), avmNumber(value));
                                    break;
                                case 10:
                                    object->set(QStringLiteral("rotation"),
                                                avmNumber(value));
                                    break;
                                case 13:
                                    object->set(QStringLiteral("name"), avmString(value));
                                    break;
                                case 16:
                                    object->set(QStringLiteral("highQuality"),
                                                avmTruthy(value));
                                    break;
                                case 17:
                                    object->set(QStringLiteral("focusRect"), value);
                                    break;
                                case 18:
                                    object->set(QStringLiteral("soundBufferTime"),
                                                avmNumber(value));
                                    break;
                                case 19:
                                    object->set(QStringLiteral("quality"),
                                                avmString(value));
                                    break;
                                default:
                                    Logger::global().scoped("avm1.display").debug(
                                        "ignored read-only or unsupported SetProperty index " +
                                        std::to_string(index));
                                    break;
                                }
                                if (qEnvironmentVariableIsSet(
                                        "NSR_TRACE_AVM1_DISPLAY")) {
                                    const auto path = avmString(
                                        object->get("__timelineTargetPath"));
                                    if (path.startsWith(QStringLiteral("_root.player"),
                                                        Qt::CaseInsensitive) ||
                                        path.contains(QStringLiteral("hase_"),
                                                      Qt::CaseInsensitive))
                                        Logger::global().scoped("avm1.display").debug(
                                            "SetProperty target=" + path.toStdString() +
                                            " index=" + std::to_string(index) +
                                            " value=" + avmString(value).toStdString() +
                                            " x=" + avmString(object->get("x")).toStdString() +
                                            " y=" + avmString(object->get("y")).toStdString() +
                                            " scaleX=" + avmString(object->get("scaleX")).toStdString() +
                                            " scaleY=" + avmString(object->get("scaleY")).toStdString());
                                }
                            });
                    case VmOpcode::LoadVariable:
                    case VmOpcode::StoreVariable:
                        return avm1vm::executeVariableOperation(
                            instruction, stack, pop,
                            [&](const QString &name) {
                                const auto value = readAvm1Variable(name);
                                if (traceCollisionVariable(name))
                                    Logger::global().scoped("avm1.collision.variable").debug(
                                        "offset=" + std::to_string(currentOffset) +
                                        " read=" + name.toStdString() + " value=" +
                                        avmString(value).toStdString() + " in=" +
                                        (avm1ExecutionTarget
                                             ? avmString(avm1ExecutionTarget->get(
                                                   "__timelineTargetPath"))
                                                   .toStdString()
                                             : std::string("undefined")));
                                if (traceLevelVariable(name))
                                    Logger::global().scoped("avm1.level.variable").debug(
                                        "offset=" + std::to_string(currentOffset) +
                                        " read=" + name.toStdString() + " value=" +
                                        avmString(value).toStdString());
                                return value;
                            },
                            [&](const QString &name, const AvmValue &value) {
                                if (traceCollisionVariable(name))
                                    Logger::global().scoped("avm1.collision.variable").debug(
                                        "offset=" + std::to_string(currentOffset) +
                                        " write=" + name.toStdString() + " value=" +
                                        avmString(value).toStdString() + " in=" +
                                        (avm1ExecutionTarget
                                             ? avmString(avm1ExecutionTarget->get(
                                                   "__timelineTargetPath"))
                                                   .toStdString()
                                             : std::string("undefined")));
                                if (traceLevelVariable(name))
                                    Logger::global().scoped("avm1.level.variable").debug(
                                        "offset=" + std::to_string(currentOffset) +
                                        " write=" + name.toStdString() + " value=" +
                                        avmString(value).toStdString());
                                storeAvm1Variable(name, value);
                            });
                    case VmOpcode::DefineVariable:
                    case VmOpcode::DefineVariableIfAbsent:
                        return executeVmLocalDefinition(
                            instruction, pop,
                            [&](AvmValue nameValue, AvmValue value) {
                                const auto name = avmString(nameValue);
                                if (!avm1LocalScopes.empty())
                                    avm1LocalScopes.back().insert(name,
                                                                  std::move(value));
                                else
                                    storeAvm1Variable(name, value);
                            },
                            [&](AvmValue nameValue) {
                                const auto name = avmString(nameValue);
                                if (!avm1LocalScopes.empty()) {
                                    if (!avm1LocalScopes.back().contains(name))
                                        avm1LocalScopes.back().insert(
                                            name, std::monostate{});
                                } else {
                                    const auto exists = avm1Globals.contains(name) ||
                                                        (avm1Root &&
                                                         avm1Root->contains(name));
                                    if (!exists)
                                        storeAvm1Variable(name, std::monostate{});
                                }
                            });
                    case VmOpcode::EnumerateVariable:
                    case VmOpcode::EnumerateValue:
                        return executeVmEnumeration(
                            instruction, pop,
                            [&](AvmValue nameValue) {
                                return readAvm1Variable(avmString(nameValue));
                            },
                            [&](AvmValue value) {
                                pushAvm1Enumeration(value);
                            });
                    case VmOpcode::InitArray:
                    case VmOpcode::InitObject:
                        return avm1vm::executeLiteralInitializer(
                            instruction, stack, pop,
                            [](AvmValue countValue) -> std::optional<uint32_t> {
                                const auto value = avmNumber(countValue);
                                if (!std::isfinite(value) || value < 0. ||
                                    value > 4096.)
                                    return std::nullopt;
                                return uint32_t(std::trunc(value));
                            },
                            [] {
                                throw std::runtime_error(
                                    "AVM1 literal initializer stack underflow");
                            },
                            [](const VmInstruction &) {
                                return std::make_shared<AvmObject>();
                            },
                            [](const AvmObjectPtr &object, uint32_t index,
                               AvmValue value) {
                                object->set(QString::number(index), std::move(value));
                            },
                            [](const AvmObjectPtr &object, uint32_t,
                               AvmValue name, AvmValue value) {
                                object->set(avmString(name), std::move(value));
                            },
                            [](AvmObjectPtr object, uint32_t count, bool isArray) {
                                if (isArray)
                                    object->set(QStringLiteral("length"),
                                                double(count));
                                return AvmValue(std::move(object));
                            });
                    default:
                        return false;
                    }
                });
            switch (vmResult) {
            case VmExecutionResult::Executed:
                ++index;
                continue;
            case VmExecutionResult::ControlFlow:
                continue;
            case VmExecutionResult::ReturnedValue:
                if (avm1FunctionReturns.empty() || stack.empty())
                    return false;
                avm1FunctionReturns.back() = std::move(stack.back());
                stack.clear();
                return true;
            case VmExecutionResult::ReturnedVoid:
                return false;
            case VmExecutionResult::Failed:
                return false;
            case VmExecutionResult::SourceSpecific:
                break;
            }
        }
        switch (opcode) {
        case 0x01: // reserved/no-op action emitted by some button records
            break;
        case 0x08: // ToggleQuality has no effect in the fixed-quality renderer
            if (record.schemaDefined &&
                record.disposition != Avm1ActionDisposition::IgnoreAndContinue)
                return false;
            if (!payload.isEmpty())
                return false;
            break;
        case 0x04:
            if (avm1CurrentActionIsRoot) {
                const auto total = movie ? movie->timeline.frames.size() : 0;
                if (tick + 1 < total)
                    rootNavigation(double(tick + 2), {}, false);
            } else if (avm1ExecutionTarget) {
                const auto total = std::max(1., avmNumber(avm1ExecutionTarget->get("totalFrames")));
                const auto current = std::max(1., avmNumber(avm1ExecutionTarget->get("currentFrame")));
                if (current < total) {
                    avm1ExecutionTarget->set("currentFrame", current + 1.);
                    avm1ExecutionTarget->set("playing", false);
                    avm1ExecutionTarget->set("__timelineExplicitFrame", true);
                    avm1ExecutionTarget->set("__timelineLastSessionTick", double(avm1Clock));
                }
            }
            break; // nextFrame
        case 0x05:
            if (avm1CurrentActionIsRoot) {
                if (tick > 0)
                    rootNavigation(double(tick), {}, false);
            } else if (avm1ExecutionTarget) {
                const auto current = std::max(1., avmNumber(avm1ExecutionTarget->get("currentFrame")));
                if (current > 1.) {
                    avm1ExecutionTarget->set("currentFrame", current - 1.);
                    avm1ExecutionTarget->set("playing", false);
                    avm1ExecutionTarget->set("__timelineExplicitFrame", true);
                    avm1ExecutionTarget->set("__timelineLastSessionTick", double(avm1Clock));
                }
            }
            break; // prevFrame
        case 0x06:
            if (avm1CurrentActionIsRoot) {
                paused = false;
                if (avm1Root)
                    avm1Root->set("playing", true);
            } else if (avm1ExecutionTarget) {
                avm1ExecutionTarget->set("playing", true);
                if (auto *owner = findAvm1TargetSession(avm1ExecutionTarget);
                    owner && owner != this && owner->avm1Root == avm1ExecutionTarget) {
                    owner->paused = false;
                    owner->pauseReason = PauseReason::Runner;
                }
            }
            break; // play
        case 0x07:
            if (avm1CurrentActionIsRoot) {
                paused = true;
                pauseReason = PauseReason::Game;
                if (avm1Root)
                    avm1Root->set("playing", false);
            } else if (avm1ExecutionTarget) {
                avm1ExecutionTarget->set("playing", false);
                if (auto *owner = findAvm1TargetSession(avm1ExecutionTarget);
                    owner && owner != this && owner->avm1Root == avm1ExecutionTarget) {
                    owner->paused = true;
                    owner->pauseReason = PauseReason::Game;
                }
            }
            break; // stop
        case 0x24: { // cloneSprite (SWF4+)
            if (payload.size() != 0 || stack.size() < 3)
                return false;
            const auto depthValue = avmNumber(pop());
            const auto instanceName = avmString(pop());
            const auto sourceValue = pop();
            const auto source = resolveAvm1Target(sourceValue, avm1ExecutionTarget);
            const auto parentValue = source ? source->get(QStringLiteral("parent"))
                                            : AvmValue(std::monostate{});
            const auto parentPtr = std::get_if<AvmObjectPtr>(&parentValue);
            const auto parent = parentPtr ? *parentPtr : AvmObjectPtr{};
            const auto cloneDepth = std::isfinite(depthValue)
                                        ? int32_t(std::clamp(
                                              std::trunc(depthValue),
                                              double(std::numeric_limits<int32_t>::min()),
                                              double(std::numeric_limits<int32_t>::max())))
                                        : -1;
            const auto character = uint16_t(std::clamp(
                avmNumber(source ? source->get(QStringLiteral("characterId")) : AvmValue{}),
                0., 65535.));
            if (!source || !parent || !character || cloneDepth < 0 ||
                instanceName.isEmpty())
                break;
            // CloneSprite inserts a new instance beside the source, copying
            // its character and current display properties. RabbitKiller's
            // SWF4 spawner relies on this to create its moving targets.
            auto clone = std::make_shared<AvmObject>();
            const auto sourceProperty = [&source](const QString &name,
                                                  AvmValue fallback) {
                const auto value = source->get(name);
                return std::holds_alternative<std::monostate>(value)
                           ? std::move(fallback)
                           : value;
            };
            clone->set(QStringLiteral("characterId"), double(character));
            clone->set(QStringLiteral("name"), instanceName);
            clone->set(QStringLiteral("__timelineInstanceName"), instanceName);
            clone->set(QStringLiteral("__timelineTargetPath"),
                       parent == avm1Root
                           ? QStringLiteral("_root.") + instanceName
                           : avmString(parent->get("__timelineTargetPath")) +
                                 QLatin1Char('.') + instanceName);
            clone->set(QStringLiteral("currentFrame"), 1.);
            clone->set(QStringLiteral("totalFrames"),
                       sourceProperty(QStringLiteral("totalFrames"), 1.));
            // CloneSprite creates a fresh clip instance with an active
            // playhead. A stopped source is often an authoring template (for
            // example RabbitKiller's hidden hase_1); copying its stopped flag
            // leaves every clone frozen on its template frame.
            clone->set(QStringLiteral("playing"), true);
            clone->set(QStringLiteral("x"), sourceProperty(QStringLiteral("x"), 0.));
            clone->set(QStringLiteral("y"), sourceProperty(QStringLiteral("y"), 0.));
            clone->set(QStringLiteral("scaleX"),
                       sourceProperty(QStringLiteral("scaleX"), 1.));
            clone->set(QStringLiteral("scaleY"),
                       sourceProperty(QStringLiteral("scaleY"), 1.));
            clone->set(QStringLiteral("alpha"),
                       sourceProperty(QStringLiteral("alpha"), 1.));
            clone->set(QStringLiteral("visible"),
                       sourceProperty(QStringLiteral("visible"), true));
            clone->set(QStringLiteral("rotation"),
                       sourceProperty(QStringLiteral("rotation"), 0.));
            clone->set(QStringLiteral("__runtimeCreatedDisplayObject"), true);
            clone->set(QStringLiteral("__timelineDynamicClone"), true);
            clone->set(QStringLiteral("__timelineDepth"), double(cloneDepth));
            clone->set(QStringLiteral("__timelineLastSessionTick"), double(avm1Clock));
            clone->set(QStringLiteral("__timelinePlayheadStarted"), true);
            QVector<AvmObjectPtr> replacedClones;
            for (size_t index = 0; index < parent->childCount(); ++index) {
                const auto sibling = parent->childAt(index);
                if (sibling && avmTruthy(sibling->get("__timelineDynamicClone")) &&
                    avmNumber(sibling->get("__timelineDepth")) == cloneDepth)
                    replacedClones.push_back(sibling);
            }
            for (const auto &replaced : replacedClones) {
                const auto replacedName = avmString(replaced->get("name"));
                if (!replacedName.isEmpty())
                    parent->remove(replacedName);
                parent->removeChild(replaced);
            }
            size_t childIndex = parent->childCount();
            for (size_t index = 0; index < parent->childCount(); ++index) {
                const auto sibling = parent->childAt(index);
                if (sibling && avmTruthy(sibling->get("__timelineDynamicClone")) &&
                    avmNumber(sibling->get("__timelineDepth")) > cloneDepth) {
                    childIndex = index;
                    break;
                }
            }
            parent->addChildAt(clone, childIndex);
            parent->set(instanceName, clone);
            if (qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE"))
                Logger::global().scoped("avm1.clone").debug(
                    "cloned character=" + std::to_string(character) + " name=" +
                    instanceName.toStdString() + " depth=" + std::to_string(cloneDepth) +
                    " parent=" + avmString(parent->get("__timelineTargetPath")).toStdString());
            break;
        }
        case 0x25: { // removeSprite (SWF4+)
            if (!payload.isEmpty() || stack.size() < 1)
                return false;
            const auto target = resolveAvm1Target(pop(), avm1ExecutionTarget);
            if (!target || !avmTruthy(target->get(QStringLiteral("__timelineDynamicClone"))))
                break;
            const auto parentValue = target->get(QStringLiteral("parent"));
            const auto parentPtr = std::get_if<AvmObjectPtr>(&parentValue);
            if (parentPtr && *parentPtr) {
                (*parentPtr)->remove(avmString(target->get(QStringLiteral("name"))));
                (*parentPtr)->removeChild(target);
            }
            break;
        }
        case 0x09:
            timelineSoundEvents.push_back(
                {QStringLiteral("stopAll"), 0, 0., 1., 0.});
            break; // stopSounds
        // Preserve hand-built ActionRecord vectors that have not been lowered.
        case 0x17: pop(); break;
        case 0x0a: // add: numeric-only legacy addition
        case 0x0b: // subtract
        case 0x0c: // multiply
        case 0x0d: { // divide
            if (!avm1vm::executeValueOperation(opcode, record.swfVersion, currentOffset,
                                               stack, pop))
                throw std::runtime_error("unsupported AVM1 arithmetic fallback");
            break;
        }
        case 0x3f: { // modulo: arg2 % arg1
            if (!avm1vm::executeValueOperation(opcode, record.swfVersion, currentOffset,
                                               stack, pop))
                throw std::runtime_error("unsupported AVM1 modulo fallback");
            break;
        }
        case 0x60: // bitAnd
        case 0x62: { // bitXor
            if (!avm1vm::executeValueOperation(opcode, record.swfVersion, currentOffset,
                                               stack, pop))
                throw std::runtime_error("unsupported AVM1 bitwise fallback");
            break;
        }
        case 0x47: { // add2: ECMA-262 addition with AVM1 operand ordering
            if (!avm1vm::executeValueOperation(opcode, record.swfVersion, currentOffset,
                                               stack, pop))
                throw std::runtime_error("unsupported AVM1 Add2 fallback");
            break;
        }
        case 0x21: { // stringAdd: SWF 4 string concatenation
            if (!avm1vm::executeValueOperation(opcode, record.swfVersion, currentOffset,
                                               stack, pop))
                throw std::runtime_error("unsupported AVM1 StringAdd fallback");
            break;
        }
        case 0x26: { // trace: consume one value and expose it through the AVM1 trace log
            const auto value = pop();
            Logger::global().scoped("avm1.trace").info(avmString(value).toStdString());
            break;
        }
        case 0x42: // initArray
        case 0x43: { // initObject
            const auto countValue = avmNumber(pop());
            if (!std::isfinite(countValue) || countValue < 0. || countValue > 4096.) {
                stack.emplace_back(std::monostate{});
                break;
            }
            const auto count = size_t(std::trunc(countValue));
            if ((opcode == 0x42 && count > stack.size()) ||
                (opcode == 0x43 && count > stack.size() / 2))
                throw std::runtime_error("AVM1 literal initializer stack underflow");
            auto object = std::make_shared<AvmObject>();
            if (opcode == 0x42) {
                for (size_t element = 0; element < count; ++element)
                    object->set(QString::number(qulonglong(element)), pop());
                object->set(QStringLiteral("length"), double(count));
            } else {
                for (size_t property = 0; property < count; ++property) {
                    const auto value = pop();
                    object->set(avmString(pop()), value);
                }
            }
            stack.emplace_back(std::move(object));
            break;
        }
        case 0x0e: // equals: legacy numeric equality
        case 0x0f: // less: legacy numeric comparison
        case 0x10: // and: legacy numeric logical operation
        case 0x11: // or: legacy numeric logical operation
        case 0x13: // stringEquals: legacy string equality
        case 0x29: // stringLess: string comparison
        case 0x48: // less2: abstract comparison
        case 0x49: // equals2: abstract equality
        case 0x66: // strictEquals: same-type equality
        case 0x67: // greater: reverse abstract less-than
        case 0x68: { // stringGreater: string comparison
            if (!avm1vm::executeValueOperation(opcode, record.swfVersion, currentOffset,
                                               stack, pop))
                throw std::runtime_error("unsupported AVM1 comparison fallback");
            break;
        }
        case 0x1c: { // getVariable
            const auto name = avmString(pop());
            stack.push_back(readAvm1Variable(name));
            break;
        }
        case 0x1d: { // setVariable
            const auto value = pop();
            const auto name = avmString(pop());
            storeAvm1Variable(name, value);
            break;
        }
        case 0x3b: { // delete2; supported AVM1 actions are decoded across SWF versions
            // Ruffle's AVM1 stack returns undefined on underflow. Some real
            // SWF3 button records end with Delete2 and have no stack operand.
            const auto name = avmString(stack.empty() ? AvmValue(std::monostate{}) : pop());
            bool removed = false;
            for (auto it = avm1WithScopes.rbegin(); it != avm1WithScopes.rend(); ++it) {
                if (*it && (*it)->contains(name)) {
                    (*it)->remove(name);
                    removed = true;
                    break;
                }
            }
            if (!removed) {
                for (auto it = avm1LocalScopes.rbegin(); it != avm1LocalScopes.rend(); ++it) {
                    if (it->remove(name) > 0) {
                        removed = true;
                        break;
                    }
                }
            }
            if (!removed && avm1ExecutionTarget && avm1ExecutionTarget->contains(name)) {
                avm1ExecutionTarget->remove(name);
                removed = true;
            }
            if (avm1Globals.remove(name) > 0) {
                if (avm1Root)
                    avm1Root->remove(name);
                removed = true;
            }
            stack.emplace_back(removed);
            break;
        }
        case 0x4e: { // getMember
            const auto name = avmString(pop());
            const auto object = pop();
            if (const auto instance = std::get_if<AvmObjectPtr>(&object); instance && *instance)
                stack.push_back(getAvm1Member(*instance, name));
            else
                stack.push_back(std::monostate{});
            break;
        }
        case 0x4f: { // setMember
            const auto value = pop();
            const auto name = avmString(pop());
            const auto object = pop();
            if (const auto instance = std::get_if<AvmObjectPtr>(&object); instance && *instance)
                setAvm1Member(*instance, name, value);
            break;
        }
        case 0x94: { // with: execute its separately length-delimited action body
            if (payload.size() < 2)
                return false;
            const auto codeSize = uint16_t(uint8_t(payload[0])) |
                                  (uint16_t(uint8_t(payload[1])) << 8);
            if (qsizetype(codeSize) + 2 != payload.size())
                return false;
            const auto scopeValue = pop();
            if (std::holds_alternative<std::monostate>(scopeValue) ||
                std::holds_alternative<std::nullptr_t>(scopeValue))
                break;
            auto scopeObject = std::get_if<AvmObjectPtr>(&scopeValue);
            AvmObjectPtr boxedScope = scopeObject && *scopeObject
                                          ? *scopeObject
                                          : std::make_shared<AvmObject>();
            std::shared_ptr<const Avm1Program> bodyProgram;
            try {
                bodyProgram = resolveActionProgram(payload.mid(2, codeSize),
                                                   record.swfVersion);
            } catch (const std::exception &error) {
                Logger::global().scoped("avm1.with").debug(
                    std::string("rejected ActionWith body: ") + error.what());
                return false;
            }
            avm1WithScopes.push_back(std::move(boxedScope));
            bool succeeded = false;
            try {
                succeeded = executeActionRecords(bodyProgram->instructions, constantPool,
                                                 avm1ExecutionTarget,
                                                 &stack, &registers, &constantPool);
            } catch (...) {
                avm1WithScopes.pop_back();
                throw;
            }
            avm1WithScopes.pop_back();
            if (!succeeded)
                return false;
            break;
        }
        case 0x9b: { // defineFunction
            qsizetype cursor = 0;
            const auto readString = [&payload, &cursor]() {
                const auto end = payload.indexOf('\0', cursor);
                if (end < 0)
                    throw std::runtime_error("Malformed AVM1 function string");
                const auto result = QString::fromUtf8(payload.constData() + cursor,
                                                      end - cursor);
                cursor = end + 1;
                return result;
            };
            const auto readU16 = [&payload, &cursor]() {
                if (cursor + 2 > payload.size())
                    throw std::runtime_error("Truncated AVM1 function metadata");
                const auto result = uint16_t(uint8_t(payload[cursor])) |
                                    (uint16_t(uint8_t(payload[cursor + 1])) << 8);
                cursor += 2;
                return result;
            };
            const auto functionName = readString();
            const auto parameterCount = readU16();
            QStringList parameters;
            parameters.reserve(parameterCount);
            for (uint16_t parameter = 0; parameter < parameterCount; ++parameter)
                parameters.push_back(readString());
            const auto codeSize = readU16();
            if (cursor + codeSize != payload.size())
                return false;
            std::shared_ptr<const Avm1Program> bodyProgram;
            try {
                bodyProgram = resolveActionProgram(payload.mid(cursor, codeSize),
                                                   record.swfVersion);
            } catch (const std::exception &error) {
                Logger::global().scoped("avm1.function").debug(
                    std::string("rejected DefineFunction body: ") + error.what());
                return false;
            }
            if (qEnvironmentVariableIsSet("NSR_TRACE_AVM1"))
                Logger::global().scoped("avm1.function").debug(
                    "defined " + functionName.toStdString() + " parameters=" +
                    std::to_string(parameters.size()) + " actions=" +
                    std::to_string(bodyProgram->instructions.size()) + " constants=" +
                    std::to_string(constantPool.size()));
            const auto invokeFunction =
                [this, functionName, functionConstantPool = constantPool,
                 parameters = std::move(parameters), bodyProgram = std::move(bodyProgram)](
                    const std::vector<AvmValue> &arguments,
                    const AvmObjectPtr &constructedThis) -> AvmValue {
                    if (qEnvironmentVariableIsSet("NSR_TRACE_AVM1"))
                        Logger::global().scoped("avm1.function").debug(
                            "enter " + functionName.toStdString() + " arguments=" +
                            std::to_string(arguments.size()) + " actions=" +
                            std::to_string(bodyProgram->instructions.size()));
                    avm1LocalScopes.emplace_back();
                    if (constructedThis)
                        avm1LocalScopes.back().insert(QStringLiteral("this"), constructedThis);
                    for (qsizetype index = 0; index < parameters.size(); ++index)
                        avm1LocalScopes.back().insert(
                            parameters[index], size_t(index) < arguments.size()
                                                   ? arguments[size_t(index)]
                                                   : AvmValue(std::monostate{}));
                    avm1FunctionReturns.emplace_back();
                    bool succeeded = false;
                    try {
                        succeeded = executeActionRecords(bodyProgram->instructions,
                                                         functionConstantPool);
                    } catch (...) {
                        avm1FunctionReturns.pop_back();
                        avm1LocalScopes.pop_back();
                        avm1FunctionCallSucceeded = false;
                        throw;
                    }
                    const auto result = avm1FunctionReturns.back().value_or(
                        AvmValue(std::monostate{}));
                    avm1FunctionReturns.pop_back();
                    avm1LocalScopes.pop_back();
                    if (!succeeded)
                        avm1FunctionCallSucceeded = false;
                    return result;
                };
            const auto callable = std::make_shared<AvmCallable>(
                [invokeFunction](const std::vector<AvmValue> &arguments) {
                    return invokeFunction(arguments, {});
                },
                [invokeFunction](const std::vector<AvmValue> &arguments,
                                 const AvmObjectPtr &constructedThis) {
                    (void)invokeFunction(arguments, constructedThis);
                    return AvmValue(constructedThis);
                });
            if (functionName.isEmpty()) {
                stack.emplace_back(callable);
            } else if (!avm1LocalScopes.empty()) {
                avm1LocalScopes.back().insert(functionName, callable);
            } else {
                storeAvm1Variable(functionName, callable);
            }
            break;
        }
        case 0x8e: { // defineFunction2: parameter and supported preload registers
            qsizetype cursor = 0;
            const auto readString = [&payload, &cursor]() {
                const auto end = payload.indexOf('\0', cursor);
                if (end < 0)
                    throw std::runtime_error("Malformed AVM1 Function2 string");
                const auto result = QString::fromUtf8(payload.constData() + cursor,
                                                      end - cursor);
                cursor = end + 1;
                return result;
            };
            const auto readU8 = [&payload, &cursor]() {
                if (cursor >= payload.size())
                    throw std::runtime_error("Truncated AVM1 Function2 metadata");
                return uint8_t(payload[cursor++]);
            };
            const auto readU16 = [&payload, &cursor]() {
                if (cursor + 2 > payload.size())
                    throw std::runtime_error("Truncated AVM1 Function2 metadata");
                const auto result = uint16_t(uint8_t(payload[cursor])) |
                                    (uint16_t(uint8_t(payload[cursor + 1])) << 8);
                cursor += 2;
                return result;
            };
            struct Function2Parameter {
                uint8_t registerIndex = 0;
                QString name;
            };
            const auto functionName = readString();
            const auto parameterCount = readU16();
            const auto registerCount = readU8();
            const auto flags = readU16();
            constexpr uint16_t preloadRootFlag = 0x0040;
            if (flags & ~preloadRootFlag) {
                Logger::global().scoped("avm1.function").debug(
                    "unsupported DefineFunction2 preload/suppress flags " +
                    std::to_string(flags));
                return false;
            }
            if ((flags & preloadRootFlag) && registerCount < 2) {
                Logger::global().scoped("avm1.function").debug(
                    "DefineFunction2 PreloadRootFlag needs register 1");
                return false;
            }
            std::vector<Function2Parameter> parameters;
            parameters.reserve(parameterCount);
            for (uint16_t parameter = 0; parameter < parameterCount; ++parameter) {
                Function2Parameter entry;
                entry.registerIndex = readU8();
                entry.name = readString();
                if (entry.registerIndex && entry.registerIndex >= registerCount) {
                    Logger::global().scoped("avm1.function").debug(
                        "DefineFunction2 parameter register exceeds RegisterCount");
                    return false;
                }
                parameters.push_back(std::move(entry));
            }
            const auto codeSize = readU16();
            if (cursor + codeSize != payload.size())
                return false;
            std::shared_ptr<const Avm1Program> bodyProgram;
            try {
                bodyProgram = resolveActionProgram(payload.mid(cursor, codeSize),
                                                   record.swfVersion);
            } catch (const std::exception &error) {
                Logger::global().scoped("avm1.function").debug(
                    std::string("rejected DefineFunction2 body: ") + error.what());
                return false;
            }
            const auto functionTarget = avm1ExecutionTarget;
            const auto invokeFunction =
                [this, functionName, functionConstantPool = constantPool, functionTarget,
                 registerCount, flags, parameters = std::move(parameters),
                 bodyProgram = std::move(bodyProgram)](
                    const std::vector<AvmValue> &arguments,
                    const AvmObjectPtr &constructedThis) -> AvmValue {
                    avm1LocalScopes.emplace_back();
                    if (constructedThis)
                        avm1LocalScopes.back().insert(QStringLiteral("this"), constructedThis);
                    std::vector<AvmValue> functionRegisters(registerCount);
                    for (size_t index = 0; index < parameters.size(); ++index) {
                        const auto value = index < arguments.size()
                                               ? arguments[index]
                                               : AvmValue(std::monostate{});
                        const auto registerIndex = parameters[index].registerIndex;
                        if (registerIndex)
                            functionRegisters[registerIndex] = value;
                        else
                            avm1LocalScopes.back().insert(parameters[index].name, value);
                    }
                    if (flags & 0x0040)
                        functionRegisters[1] = avm1Root ? AvmValue(avm1Root)
                                                        : AvmValue(std::monostate{});
                    avm1FunctionReturns.emplace_back();
                    bool succeeded = false;
                    try {
                        succeeded = executeActionRecords(bodyProgram->instructions,
                                                         functionConstantPool,
                                                         functionTarget, nullptr,
                                                         &functionRegisters);
                    } catch (...) {
                        avm1FunctionReturns.pop_back();
                        avm1LocalScopes.pop_back();
                        avm1FunctionCallSucceeded = false;
                        throw;
                    }
                    const auto result = avm1FunctionReturns.back().value_or(
                        AvmValue(std::monostate{}));
                    avm1FunctionReturns.pop_back();
                    avm1LocalScopes.pop_back();
                    if (!succeeded)
                        avm1FunctionCallSucceeded = false;
                    if (qEnvironmentVariableIsSet("NSR_TRACE_AVM1"))
                        Logger::global().scoped("avm1.function").debug(
                            "returned from DefineFunction2 " +
                            functionName.toStdString() + " actions=" +
                            std::to_string(bodyProgram->instructions.size()));
                    return result;
                };
            const auto callable = std::make_shared<AvmCallable>(
                [invokeFunction](const std::vector<AvmValue> &arguments) {
                    return invokeFunction(arguments, {});
                },
                [invokeFunction](const std::vector<AvmValue> &arguments,
                                 const AvmObjectPtr &constructedThis) {
                    (void)invokeFunction(arguments, constructedThis);
                    return AvmValue(constructedThis);
                });
            if (functionName.isEmpty()) {
                stack.emplace_back(callable);
            } else if (!avm1LocalScopes.empty()) {
                avm1LocalScopes.back().insert(functionName, callable);
            } else {
                storeAvm1Variable(functionName, callable);
            }
            break;
        }
        case 0x12: // not
        {
            if (!avm1vm::executeValueOperation(opcode, record.swfVersion, currentOffset,
                                               stack, pop))
                throw std::runtime_error("unsupported AVM1 Not fallback");
            break;
        }
        case 0x30: { // randomNumber
            const auto number = avmNumber(pop());
            int32_t maximum = 0;
            if (std::isfinite(number)) {
                if (number >= double(std::numeric_limits<int32_t>::max()))
                    maximum = std::numeric_limits<int32_t>::max();
                else if (number <= double(std::numeric_limits<int32_t>::min()))
                    maximum = std::numeric_limits<int32_t>::min();
                else
                    maximum = int32_t(std::trunc(number));
            } else if (number > 0.) {
                maximum = std::numeric_limits<int32_t>::max();
            }
            if (maximum > 0) {
                avm1RandomState ^= avm1RandomState >> 12;
                avm1RandomState ^= avm1RandomState << 25;
                avm1RandomState ^= avm1RandomState >> 27;
                const auto random31 = uint32_t(
                    (avm1RandomState * 0x2545F4914F6CDD1DULL) >> 33);
                stack.push_back(double(random31 % uint32_t(maximum)));
            } else {
                stack.push_back(0.);
            }
            break;
        }
        case 0x4a: // toNumber
        case 0x4b: // toString
        case 0x18: // toInteger
        case 0x14: // stringLength
        case 0x31: // mbStringLength
        case 0x15: // stringExtract
        case 0x35: // mbStringExtract
        case 0x44: // typeOf
        case 0x50: // increment
        case 0x51: // decrement
            if (!avm1vm::executeValueOperation(
                    opcode, record.swfVersion, currentOffset, stack, pop,
                    [](const AvmObjectPtr &object) {
                        return object && object->contains("characterId");
                    }))
                throw std::runtime_error("unsupported AVM1 value-operation fallback");
            break;
        case 0x4c: { // PushDuplicate fallback for hand-built records
            const auto value = pop();
            stack.push_back(value);
            stack.push_back(value);
            break;
        }
        case 0x4d: // StackSwap fallback for hand-built records
            if (stack.size() < 2)
                throw std::runtime_error("AVM1 StackSwap needs two stack values");
            std::iter_swap(stack.end() - 1, stack.end() - 2);
            break;
        case 0x96: { // push
            if (!record.schemaApplied && record.swfVersion && record.swfVersion < 4)
                return false;
            qsizetype pos = 0;
            while (pos < payload.size()) {
                const auto type = uint8_t(payload[pos++]);
                if (!record.schemaApplied && record.swfVersion &&
                    record.swfVersion < 5 && type >= 2)
                    return false;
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
                } else if (type == 1) {
                    if (pos + 4 > payload.size())
                        return false;
                    uint32_t bits = uint8_t(payload[pos]) |
                                    (uint32_t(uint8_t(payload[pos + 1])) << 8) |
                                    (uint32_t(uint8_t(payload[pos + 2])) << 16) |
                                    (uint32_t(uint8_t(payload[pos + 3])) << 24);
                    pos += 4;
                    stack.push_back(double(std::bit_cast<float>(bits)));
                } else if (type == 7) {
                    if (pos + 4 > payload.size()) return false;
                    uint32_t value = uint8_t(payload[pos]) |
                                     (uint32_t(uint8_t(payload[pos + 1])) << 8) |
                                     (uint32_t(uint8_t(payload[pos + 2])) << 16) |
                                     (uint32_t(uint8_t(payload[pos + 3])) << 24);
                    pos += 4;
                    stack.push_back(double(int32_t(value)));
                } else if (type == 6) {
                    if (pos + 8 > payload.size())
                        return false;
                    const auto readWord = [&payload](qsizetype offset) {
                        return uint32_t(uint8_t(payload[offset])) |
                               (uint32_t(uint8_t(payload[offset + 1])) << 8) |
                               (uint32_t(uint8_t(payload[offset + 2])) << 16) |
                               (uint32_t(uint8_t(payload[offset + 3])) << 24);
                    };
                    // AVM1 DOUBLE stores its high 32-bit word before its low
                    // word, with each word itself little-endian.
                    const uint64_t bits = (uint64_t(readWord(pos)) << 32) |
                                          readWord(pos + 4);
                    pos += 8;
                    stack.push_back(std::bit_cast<double>(bits));
                } else if (type == 4) {
                    if (pos >= payload.size())
                        return false;
                    const auto registerIndex = uint8_t(payload[pos++]);
                    if (registerIndex >= registers.size())
                        return false;
                    stack.push_back(registers[registerIndex]);
                } else if (type == 8 || type == 9) {
                    const auto width = type == 8 ? 1 : 2;
                    if (pos + width > payload.size())
                        return false;
                    const auto poolIndex = uint8_t(payload[pos]) |
                                           (width == 2
                                                ? uint16_t(uint8_t(payload[pos + 1])) << 8
                                                : 0);
                    pos += width;
                    if (size_t(poolIndex) >= constantPool.size())
                        return false;
                    stack.push_back(constantPool[poolIndex]);
                } else {
                    return false;
                }
            }
            break;
        }
        case 0x81:
            if (payload.size() != 2)
                return false;
            if (avm1CurrentActionIsRoot) {
                const auto frame = uint16_t(uint8_t(payload[0])) |
                                   (uint16_t(uint8_t(payload[1])) << 8);
                if (!rootNavigation(double(frame + 1), {}, false))
                    Logger::global().scoped("avm1.timeline").debug(
                        "ignored unresolved root GotoFrame target " +
                        std::to_string(frame));
            } else if (avm1ExecutionTarget) {
                const auto frame = uint16_t(uint8_t(payload[0])) |
                                   (uint16_t(uint8_t(payload[1])) << 8);
                childNavigation(avm1ExecutionTarget, double(frame + 1), false);
            }
            break;
        case 0x87: // storeRegister: retain the value on the stack per AVM1
            if (payload.size() != 1 || stack.empty() ||
                uint8_t(payload[0]) >= registers.size())
                return false;
            registers[uint8_t(payload[0])] = stack.back();
            break;
        case 0x88: { // constantPool
            if (payload.size() < 2)
                return false;
            const auto count = uint16_t(uint8_t(payload[0])) |
                               (uint16_t(uint8_t(payload[1])) << 8);
            qsizetype pos = 2;
            std::vector<QString> nextPool;
            nextPool.reserve(count);
            for (uint16_t item = 0; item < count; ++item) {
                const auto end = payload.indexOf('\0', pos);
                if (end < 0)
                    return false;
                nextPool.push_back(QString::fromUtf8(payload.constData() + pos, end - pos));
                pos = end + 1;
            }
            if (pos != payload.size())
                return false;
            constantPool = std::move(nextPool);
            break;
        }
        case 0x89: // strictMode: the bounded runtime does not apply its flag
            if (payload.size() != 1 ||
                (record.schemaDefined &&
                 record.disposition != Avm1ActionDisposition::IgnoreAndContinue))
                return false;
            Logger::global().scoped("avm1").debug(
                "ignored StrictMode flag " + std::to_string(uint8_t(payload[0])));
            break;
        case 0x83: { // getURL: validate its strings, but preserve offline behavior
            const auto urlEnd = payload.indexOf('\0');
            const auto targetEnd = urlEnd >= 0 ? payload.indexOf('\0', urlEnd + 1) : -1;
            if (urlEnd < 0 || targetEnd != payload.size() - 1)
                return false;
            const auto url = QString::fromUtf8(payload.constData(), urlEnd);
            const auto target = QString::fromUtf8(payload.constData() + urlEnd + 1,
                                                   targetEnd - urlEnd - 1);
            static const QRegularExpression levelPattern(
                QStringLiteral("^_level([0-9]+)$"),
                QRegularExpression::CaseInsensitiveOption);
            const auto match = levelPattern.match(target);
            bool ok = false;
            const auto level = match.hasMatch() ? match.captured(1).toInt(&ok) : -1;
            if (ok && level > 0) {
                if (url.isEmpty())
                    unloadAvm1Level(level);
                else
                    loadAvm1Level(level, url);
                break;
            }
            Logger::global().scoped("avm1").debug(
                "ignored offline GetURL url=\"" + url.toStdString() +
                "\" target=\"" +
                target.toStdString() + "\"");
            break;
        }
        case 0x20: { // setTarget2: pop the evaluated target path
            if (!payload.isEmpty())
                return false;
            setAvm1Target(pop());
            break;
        }
        case 0x27: { // startDrag: bind a timeline instance to the stage pointer
            if (!payload.isEmpty() || stack.size() < 3)
                return false;
            const auto targetValue = pop();
            const bool lockCenter = avmNumber(pop()) == 1.;
            const bool constrain = avmNumber(pop()) == 1.;
            double xMin = 0., xMax = 0., yMin = 0., yMax = 0.;
            if (constrain) {
                if (stack.size() < 4)
                    return false;
                yMax = avmNumber(pop());
                xMax = avmNumber(pop());
                yMin = avmNumber(pop());
                xMin = avmNumber(pop());
            }
            const auto target = resolveAvm1Target(targetValue, avm1ExecutionTarget);
            if (target && hasPointerStagePosition) {
                avm1DraggedObject = target;
                dragOffset = lockCenter
                                 ? QPointF{}
                                 : QPointF(avmNumber(target->get(QStringLiteral("x"))) -
                                               pointerStagePosition.x(),
                                           avmNumber(target->get(QStringLiteral("y"))) -
                                               pointerStagePosition.y());
                dragConstrained = constrain;
                if (constrain) {
                    if (xMax < xMin)
                        std::swap(xMin, xMax);
                    if (yMax < yMin)
                        std::swap(yMin, yMax);
                    dragBounds = QRectF(xMin, yMin, xMax - xMin, yMax - yMin);
                }
                if (qEnvironmentVariableIsSet("NSR_TRACE_INPUT"))
                    Logger::global().scoped("avm1.drag").debug(
                        "started target=" +
                        avmString(target->get("__timelineTargetPath")).toStdString() +
                        " lockCenter=" + std::to_string(lockCenter ? 1 : 0) +
                        " constrained=" + std::to_string(constrain ? 1 : 0));
            }
            break;
        }
        case 0x28: // endDrag
            if (!payload.isEmpty())
                return false;
            updateAvm1DraggedObject();
            avm1DraggedObject.reset();
            dragConstrained = false;
            break;
        case 0x8b: { // setTarget
            const auto end = payload.indexOf('\0');
            if (end < 0 || end != payload.size() - 1)
                return false;
            setAvm1Target(QString::fromUtf8(payload.constData(), end));
            if (qEnvironmentVariableIsSet("NSR_TRACE_INPUT"))
                Logger::global().scoped("avm1.target").debug(
                    "SetTarget " + QString::fromUtf8(payload.constData(), end).toStdString() +
                    " resolved=" + avm1TargetPath.toStdString() + " character=" +
                    std::to_string(avm1ExecutionTarget
                                       ? uint16_t(std::clamp(
                                             avmNumber(avm1ExecutionTarget->get("characterId")),
                                             0., 65535.))
                                       : 0));
            break;
        }
        case 0x8c: { // gotoLabel
            const auto labelEnd = payload.indexOf('\0');
            if (labelEnd < 0 || labelEnd != payload.size() - 1)
                return false;
            const auto label = QString::fromUtf8(payload.constData(), labelEnd);
            if (qEnvironmentVariableIsSet("NSR_TRACE_AVM1_TARGET_CONTEXT"))
                Logger::global().scoped("avm1.target").debug(
                    "GotoLabel context root=" + std::to_string(avm1CurrentActionIsRoot) +
                    " target=" + avm1TargetPath.toStdString() +
                    " label=" + label.toStdString());
            if (avm1CurrentActionIsRoot && movie && !label.isEmpty()) {
                const auto navigated = rootNavigation(label, {}, false);
                if (qEnvironmentVariableIsSet("NSR_TRACE_INPUT"))
                    Logger::global().scoped("avm1.timeline").debug(
                        "root GotoLabel " + label.toStdString() +
                        (navigated ? " applied" : " unresolved"));
            }
            else if (!avm1CurrentActionIsRoot && avm1ExecutionTarget && !label.isEmpty()) {
                if (!childNavigation(avm1ExecutionTarget, label, false))
                    Logger::global().scoped("avm1.timeline").debug(
                        "unresolved child-target GotoLabel " + label.toStdString() + " on " +
                        avm1TargetPath.toStdString());
            }
            break;
        }
        case 0x3d: { // callFunction
            if (stack.size() < 2)
                throw std::runtime_error("AVM1 CallFunction needs a name and argument count");
            const auto functionName = avmString(pop());
            const auto argumentCount = int(std::clamp(avmNumber(pop()), 0., 256.));
            if (size_t(argumentCount) > stack.size())
                throw std::runtime_error("AVM1 CallFunction argument count exceeds stack depth");
            auto arguments = popVmArgumentsInPopOrder(
                uint32_t(argumentCount), pop);
            if (functionName.compare(QStringLiteral("eval"), Qt::CaseInsensitive) == 0) {
                if (arguments.empty()) {
                    stack.emplace_back(std::monostate{});
                    break;
                }
                const auto expression = avmString(arguments.front()).trimmed();
                bool numeric = false;
                const auto number = expression.toDouble(&numeric);
                if (numeric) {
                    stack.push_back(number);
                    break;
                }
                bool simplePath = !expression.isEmpty();
                for (const auto character : expression)
                    simplePath = simplePath &&
                                 (character.isLetterOrNumber() || character == '_' ||
                                  character == '$' || character == '.' || character == '/');
                if (!simplePath) {
                    Logger::global().scoped("avm1").debug(
                        "unsupported eval expression " + expression.toStdString());
                    stack.emplace_back(std::monostate{});
                    break;
                }
                stack.push_back(readAvm1Variable(expression));
            } else if (functionName.compare(QStringLiteral("int"), Qt::CaseInsensitive) == 0) {
                const auto value = arguments.empty() ? 0. : avmNumber(arguments.front());
                stack.push_back(std::isfinite(value) ? std::trunc(value) : 0.);
            } else {
                const auto targetFunction = readAvm1Variable(functionName);
                if (const auto callable = std::get_if<AvmCallablePtr>(&targetFunction);
                    callable && *callable) {
                    avm1FunctionCallSucceeded = true;
                    if (traceAvm1)
                        Logger::global().scoped("avm1.function").debug(
                            "call " + functionName.toStdString() + " arguments=" +
                            std::to_string(arguments.size()));
                    stack.push_back((**callable)(arguments));
                    if (!avm1FunctionCallSucceeded)
                        return false;
                } else {
                    Logger::global().scoped("avm1").debug(
                        "unsupported CallFunction " + functionName.toStdString());
                    return false;
                }
            }
            break;
        }
        case 0x40: { // newObject: invoke a user-defined constructor with a new this object
            const auto functionName = avmString(pop());
            const auto rawArgumentCount = avmNumber(pop());
            if (!std::isfinite(rawArgumentCount) || rawArgumentCount < 0. ||
                rawArgumentCount > 256.)
                throw std::runtime_error("AVM1 NewObject argument count is outside the limit");
            const auto argumentCount = size_t(std::trunc(rawArgumentCount));
            if (argumentCount > stack.size())
                throw std::runtime_error(
                    "AVM1 NewObject argument count exceeds stack depth");
            auto arguments = popVmArgumentsInPopOrder(
                uint32_t(argumentCount), pop);
            const auto constructorValue = readAvm1Variable(functionName);
            const auto constructor = std::get_if<AvmCallablePtr>(&constructorValue);
            if (!constructor || !*constructor || !(*constructor)->constructible()) {
                Logger::global().scoped("avm1").debug(
                    "unsupported NewObject constructor " + functionName.toStdString());
                return false;
            }
            const auto instance = std::make_shared<AvmObject>();
            avm1FunctionCallSucceeded = true;
            stack.push_back((*constructor)->construct(arguments, instance));
            if (!avm1FunctionCallSucceeded)
                return false;
            break;
        }
        case 0x52: { // callMethod
            const auto method = avmString(pop());
            const auto receiver = pop();
            const auto argumentCount = int(std::clamp(avmNumber(pop()), 0., 256.));
            auto arguments = popVmArgumentsInPopOrder(
                uint32_t(argumentCount), pop);
            if (traceAvm1) {
                std::string detail = "method=" + method.toStdString() +
                                     " receiverType=" + std::to_string(receiver.index()) +
                                     " receiver=" + avmString(receiver).toStdString() +
                                     " argc=" + std::to_string(arguments.size());
                for (size_t argument = 0; argument < arguments.size(); ++argument)
                    detail += " arg" + std::to_string(argument) + "=" +
                              avmString(arguments[argument]).toStdString();
                Logger::global().scoped("avm1.call").debug(std::move(detail));
            }
            if (method.compare(QStringLiteral("substring"), Qt::CaseInsensitive) == 0 &&
                std::holds_alternative<QString>(receiver)) {
                if (arguments.empty()) {
                    stack.push_back(std::monostate{});
                    break;
                }
                const auto &source = std::get<QString>(receiver);
                const auto length = source.size();
                const auto normalizeIndex = [length](const AvmValue &value) {
                    const auto number = avmNumber(value);
                    if (!std::isfinite(number))
                        return qsizetype(0);
                    return qsizetype(std::clamp(std::trunc(number), 0., double(length)));
                };
                auto start = normalizeIndex(arguments.front());
                auto end = arguments.size() > 1 ? normalizeIndex(arguments[1]) : length;
                if (end < start)
                    std::swap(start, end);
                stack.push_back(source.mid(start, end - start));
                break;
            }
            if (method.compare(QStringLiteral("isDown"), Qt::CaseInsensitive) == 0) {
                const auto keyObject = std::get_if<AvmObjectPtr>(&receiver);
                if (keyObject && *keyObject && *keyObject == avm1KeyObject) {
                    if (arguments.empty()) {
                        stack.emplace_back(false);
                    } else {
                        const auto code = avmNumber(arguments.front());
                        stack.push_back(std::isfinite(code) &&
                                        avm1PressedKeys.contains(int(std::trunc(code))));
                    }
                } else if (std::holds_alternative<std::monostate>(receiver) ||
                           std::holds_alternative<std::nullptr_t>(receiver)) {
                    stack.emplace_back(std::monostate{});
                } else {
                    Logger::global().scoped("avm1").debug(
                        "unsupported isDown receiver " + avmString(receiver).toStdString());
                    return false;
                }
                break;
            }
            if (const auto mathObject = std::get_if<AvmObjectPtr>(&receiver);
                mathObject && *mathObject && *mathObject == avm1MathObject) {
                const auto result = avm1MathCall(method, arguments);
                if (!result) {
                    Logger::global().scoped("avm1").debug(
                        "unsupported Math method " + method.toStdString());
                    return false;
                }
                stack.push_back(*result);
                break;
            }
            if (method.compare(QStringLiteral("hitTest"), Qt::CaseInsensitive) == 0) {
                const auto object = std::get_if<AvmObjectPtr>(&receiver);
                bool hit = false;
                if (object && *object && !arguments.empty()) {
                    const auto bounds = [](const AvmObjectPtr &instance) {
                        if (!instance)
                            return QRectF{};
                        const auto x = instance->contains("x")
                                           ? avmNumber(instance->get("x")) : 0.;
                        const auto y = instance->contains("y")
                                           ? avmNumber(instance->get("y")) : 0.;
                        const auto width = avmNumber(instance->get("width"));
                        const auto height = avmNumber(instance->get("height"));
                        if (!std::isfinite(x) || !std::isfinite(y) ||
                            !std::isfinite(width) || !std::isfinite(height) ||
                            width <= 0. || height <= 0.)
                            return QRectF{};
                        return QRectF(x, y, width, height).normalized();
                    };
                    if (arguments.size() == 1) {
                        if (const auto target =
                                std::get_if<AvmObjectPtr>(&arguments.front());
                            target && *target) {
                            const auto targetBounds = bounds(*target);
                            const auto receiverBounds = bounds(*object);
                            hit = !targetBounds.isEmpty() && !receiverBounds.isEmpty() &&
                                  receiverBounds.intersects(targetBounds);
                        }
                        // MovieClip.hitTest returns false when its target
                        // argument does not resolve to a display object.
                    } else if (arguments.size() >= 2) {
                        const auto x = avmNumber(arguments[0]);
                        const auto y = avmNumber(arguments[1]);
                        const auto receiverBounds = bounds(*object);
                        hit = std::isfinite(x) && std::isfinite(y) &&
                              !receiverBounds.isEmpty() &&
                              receiverBounds.contains(QPointF(x, y));
                        if (qEnvironmentVariableIsSet("NSR_TRACE_AVM1_HITTEST")) {
                            const auto path = avmString((*object)->get("__timelineTargetPath"));
                            Logger::global().scoped("avm1.hitTest").debug(
                                "target=" + path.toStdString() + " point=" +
                                std::to_string(x) + "," + std::to_string(y) +
                                " bounds=" + std::to_string(receiverBounds.x()) + "," +
                                std::to_string(receiverBounds.y()) + "," +
                                std::to_string(receiverBounds.width()) + "," +
                                std::to_string(receiverBounds.height()) + " result=" +
                                (hit ? "1" : "0"));
                        }
                    }
                }
                stack.push_back(hit);
                break;
            }
            if (std::holds_alternative<std::monostate>(receiver) ||
                std::holds_alternative<std::nullptr_t>(receiver)) {
                // AVM1 CallMethod on null or undefined yields undefined and
                // continues; it does not reject the containing action block.
                stack.emplace_back(std::monostate{});
                break;
            }
            const auto rootReceiver = std::get_if<AvmObjectPtr>(&receiver);
            const bool asksBytes =
                method.compare(QStringLiteral("getBytesTotal"), Qt::CaseInsensitive) == 0 ||
                method.compare(QStringLiteral("getBytesLoaded"), Qt::CaseInsensitive) == 0;
            if (rootReceiver && *rootReceiver && asksBytes) {
                const auto isTotal =
                    method.compare(QStringLiteral("getBytesTotal"), Qt::CaseInsensitive) == 0;
                const auto size = *rootReceiver == avm1Root
                                      ? (movie ? double(QFileInfo(movie->path).size()) : 0.)
                                      : avmNumber((*rootReceiver)->get(
                                            isTotal ? QStringLiteral("bytesTotal")
                                                    : QStringLiteral("bytesLoaded")));
                stack.push_back(std::max(1., size));
            } else if (rootReceiver && *rootReceiver && *rootReceiver == avm1Root) {
                if (method.compare(QStringLiteral("gotoAndStop"), Qt::CaseInsensitive) == 0 ||
                           method.compare(QStringLiteral("gotoAndPlay"), Qt::CaseInsensitive) == 0) {
                    const auto frame = arguments.empty() ? AvmValue(std::monostate{})
                                                         : arguments.front();
                    rootNavigation(frame, arguments,
                                   method.compare(QStringLiteral("gotoAndPlay"),
                                                  Qt::CaseInsensitive) == 0);
                    stack.push_back(std::monostate{});
                } else {
                    Logger::global().scoped("avm1").debug(
                        "unsupported root CallMethod " + method.toStdString());
                    return false;
                }
            } else if ((method.compare(QStringLiteral("gotoAndStop"), Qt::CaseInsensitive) == 0 ||
                        method.compare(QStringLiteral("gotoAndPlay"), Qt::CaseInsensitive) == 0) &&
                       rootReceiver && *rootReceiver && !arguments.empty()) {
                const auto play = method.compare(QStringLiteral("gotoAndPlay"),
                                                 Qt::CaseInsensitive) == 0;
                childNavigation(*rootReceiver, arguments.front(), play);
                stack.push_back(std::monostate{});
            } else {
                Logger::global().scoped("avm1").debug(
                    "unsupported CallMethod " + method.toStdString());
                return false;
            }
            break;
        }
        case 0x9f: { // gotoFrame2
            if (payload.size() != 1 && payload.size() != 3)
                return false;
            const auto flags = uint8_t(payload[0]);
            if (flags & ~uint8_t(3))
                return false;
            uint16_t sceneOffset = 0;
            if (flags & 2) {
                if (payload.size() != 3)
                    return false;
                sceneOffset = uint16_t(uint8_t(payload[1])) |
                              (uint16_t(uint8_t(payload[2])) << 8);
            } else if (payload.size() != 1) {
                return false;
            }
            const auto frame = pop();
            if (avm1TargetPath.isEmpty() || avm1TargetPath == QStringLiteral("_root")) {
                const auto number = int64_t(std::trunc(avmNumber(frame)));
                if (number > 0 && avm1CurrentActionIsRoot)
                    rootNavigation(double(number + sceneOffset), {}, flags & 1);
            } else {
                Logger::global().scoped("avm1.timeline").debug(
                    "ignored target-frame navigation on " + avm1TargetPath.toStdString());
            }
            break;
        }
        case 0x9e: // call has an ActionLength of zero and no encoded payload
            if (!payload.isEmpty()) {
                Logger::global().scoped("avm1").debug(
                    "malformed ActionCall has a nonempty payload");
                return false;
            }
            reportUnsupportedAction();
            Logger::global().scoped("avm1").debug(
                "unsupported ActionCall (zero-length payload)");
            return false;
        case 0x9d: // ActionIf fallback for hand-built records
            if (payload.size() != 2)
                return false;
            if (avm1ConditionTruthy(pop(), record.swfVersion)) {
                if (!branch(record))
                    return false;
                continue;
            }
            break;
        case 0x99: // ActionJump fallback for hand-built records
            if (!branch(record))
                return false;
            continue;
        default:
            reportUnsupportedAction();
            Logger::global().scoped("avm1").debug("unsupported frame action " +
                                                   std::to_string(opcode) + " at offset " +
                                                   std::to_string(currentOffset));
            return false;
        }
        ++index;
    }
    return true;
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
void Session::advance(double seconds) {
    if (!movie)
        return;
    if (!std::isfinite(seconds) || seconds < 0)
        return;
    // Authored AVM1 Stop pauses the playhead without disabling interaction.
    // Keep runner/startup/unsupported pauses frozen and preserve their queued
    // input, while allowing stopped game screens to receive button events.
    if (paused && pauseReason != PauseReason::Game)
        return;
    const bool profileFrames = qEnvironmentVariableIsSet("NSR_PROFILE_FRAMES");
    if (profileFrames && !metrics.enabled)
        setExecutionMetricsEnabled(true);
    const auto actionDispatchStart = metrics.avm1ActionDispatches;
    const auto timelineRefreshNanosecondsStart = metrics.timelineRefreshNanoseconds;
    const auto timelineRefreshCallsStart = metrics.timelineRefreshCalls;
    const auto fullTimelineRefreshNanosecondsStart = metrics.fullTimelineRefreshNanoseconds;
    const auto subtreeTimelineRefreshNanosecondsStart = metrics.subtreeTimelineRefreshNanoseconds;
    const auto rootNavigationRefreshNanosecondsStart = metrics.rootNavigationRefreshNanoseconds;
    const auto rootNavigationRefreshCallsStart = metrics.rootNavigationRefreshCalls;
    const auto profileOpcodeCosts = qEnvironmentVariableIsSet("NSR_PROFILE_AVM1_OPCODE_COSTS");
    const auto opcodeNanosecondsStart = profileOpcodeCosts
                                            ? metrics.avm1OpcodeNanoseconds
                                            : std::array<uint64_t, 256>{};
    const auto opcodeSamplesStart = profileOpcodeCosts
                                        ? metrics.avm1OpcodeSamples
                                        : std::array<uint64_t, 256>{};
    const auto frameStart = profileFrames ? std::chrono::steady_clock::now()
                                          : std::chrono::steady_clock::time_point{};
    // Keep input frame-scoped. The AVM2 event dispatcher will consume this
    // batch; clearing it here prevents stale clicks and unbounded growth while
    // a movie is paused or waiting for unsupported APIs.
    auto frameInput = takeInput();
    if (!frameInput.empty()) {
        if (qEnvironmentVariableIsSet("NSR_TRACE_INPUT"))
            Logger::global()
                .scoped("session.input")
                .debug("dispatching " + std::to_string(frameInput.size()) + " input events");
        for (const auto &event : frameInput) {
            if (event.type == "mouse" && event.pressed == pointerPressed) {
                if (qEnvironmentVariableIsSet("NSR_TRACE_INPUT"))
                    Logger::global().scoped("session.input").debug(
                        std::string("ignored duplicate mouse") +
                        (event.pressed ? "Down" : "Up") + " without a pointer transition");
                continue;
            }
            uint16_t buttonTarget = 0;
            QString name;
            QString secondary;
            if (event.type == "mouse") {
                name = event.pressed ? "mouseDown" : "mouseUp";
                // Flash dispatches CLICK after a matching release. Deliver
                // the semantic event to the stage/object listener fan-out.
                if (!event.pressed)
                    secondary = "click";
            } else if (event.type == "mousemove") {
                name = "mouseMove";
            } else if (event.type.startsWith("key:")) {
                if (!focused)
                    continue;
                const auto keyCode = keyCodeForInput(event.type.mid(4));
                if (keyCode) {
                    if (event.pressed)
                        avm1PressedKeys.insert(keyCode);
                    else
                        avm1PressedKeys.remove(keyCode);
                }
                if (event.pressed && movie) {
                    if (keyCode == 9) {
                        movie->focusEditableText(tick, event.modifiers & 0x02000000);
                        Logger::global().scoped("session.text").debug(
                            "advanced editable focus");
                    } else if (keyCode && movie->applyEditableKey(keyCode, event.modifiers)) {
                        Logger::global().scoped("session.text").debug(
                            "applied editable key " + std::to_string(keyCode));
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
            if (pointerEvent && movie && resolution.width() > 0 && resolution.height() > 0) {
                const QRectF stage(movie->swf.x, movie->swf.y,
                                   movie->swf.width, movie->swf.height);
                if (!stage.isEmpty()) {
                    const auto scale = std::min(resolution.width() / stage.width(),
                                                resolution.height() / stage.height());
                    const QPointF viewportOffset(
                        (resolution.width() - stage.width() * scale) / 2.,
                        (resolution.height() - stage.height() * scale) / 2.);
                    pointerStagePosition = QPointF(event.x / scale, event.y / scale) -
                                           viewportOffset / scale +
                                           QPointF(stage.left(), stage.top());
                    hasPointerStagePosition = true;
                    updateAvm1DraggedObject();

                    const auto viewportPosition =
                        (pointerStagePosition - QPointF(stage.left(), stage.top())) * scale +
                        viewportOffset;
                    for (auto it = avm1LoadedLevels.begin();
                         it != avm1LoadedLevels.end(); ++it) {
                        auto *loaded = it->session.get();
                        if (!loaded || !loaded->movie)
                            continue;
                        loaded->resolution = resolution;
                        const QRectF loadedStage(loaded->movie->swf.x,
                                                 loaded->movie->swf.y,
                                                 loaded->movie->swf.width,
                                                 loaded->movie->swf.height);
                        if (loadedStage.isEmpty())
                            continue;
                        const auto loadedScale = std::min(
                            resolution.width() / loadedStage.width(),
                            resolution.height() / loadedStage.height());
                        const QPointF loadedViewportOffset(
                            (resolution.width() - loadedStage.width() * loadedScale) / 2.,
                            (resolution.height() - loadedStage.height() * loadedScale) / 2.);
                        loaded->pointerStagePosition =
                            (viewportPosition - loadedViewportOffset) / loadedScale +
                            QPointF(loadedStage.left(), loadedStage.top());
                        loaded->hasPointerStagePosition = true;
                        loaded->updateAvm1DraggedObject();
                    }
                }
            }
            QVector<ClipActionSet> mouseClipActionTargets;
            bool buttonConsumesMouseEvent = false;
            QString buttonParentPath;
            const auto buttonParentObject = [this](const QString &path) {
                if (path.isEmpty() || path == QStringLiteral("root"))
                    return avm1Root;
                return avm1TimelineInstances.value(path);
            };
            if (pointerEvent && movie) {
                movie->setAllButtonVisualStates(1);
                buttonTarget = movie->buttonAtPoint(tick,
                                                    QPointF(double(event.x), double(event.y)),
                                                    resolution, &timelineFrameOverrides,
                                                    event.type == "mouse" &&
                                                        qEnvironmentVariableIsSet(
                                                            "NSR_TRACE_INPUT"),
                                                    &buttonParentPath);
                if (event.type == "mouse")
                    // Keep every target tied to the display list that received
                    // this physical event. Button actions below can navigate
                    // immediately; re-hit-testing ClipActions afterward would
                    // deliver the same mouse edge to content on the new frame.
                    mouseClipActionTargets = movie->clipActionsAtPoint(
                        tick, QPointF(double(event.x), double(event.y)), resolution);
                if (event.type == "mouse")
                    // A Button2 owns the complete press/release gesture. Its
                    // press action may navigate before the matching release;
                    // do not let that release leak to a MovieClip newly placed
                    // beneath the same pointer in the destination frame.
                    // SWF 9 is the minimum format for ActionScript 3's event
                    // flow; earlier Button2 gestures consume propagation.
                    buttonConsumesMouseEvent = movie->swf.version < 9 &&
                                               (buttonTarget != 0 ||
                                                (!event.pressed && pressedButtonTarget != 0));
                if (event.type == "mouse" && event.pressed)
                    movie->setEditableTextTarget(movie->editableTextAtPoint(
                        tick, QPointF(double(event.x), double(event.y)), resolution));
                if (event.type == "mousemove" && buttonTarget != pointerButtonTarget) {
                    if (!pointerPressed) {
                        if (pointerButtonTarget)
                            queueButtonSounds(pointerButtonTarget, 0); // OverUp to Idle
                        if (buttonTarget)
                            queueButtonSounds(buttonTarget, 1); // Idle to OverUp
                    }
                    const auto dispatchButtonMask = [&](uint16_t id, const QString &parentPath,
                                                        uint32_t mask) {
                        if (!id)
                            return;
                        const auto parent = buttonParentObject(parentPath);
                        const auto sets = movie->buttonActionSets.value(id);
                        for (const auto &set : sets)
                            if (buttonConditionMatches(set, mask) &&
                                (set.keyCode < 0 || set.keyCode == event.x) &&
                                executeActionRecords(set.records, {}, parent))
                                break;
                    };
                    dispatchButtonMask(pointerButtonTarget, pointerButtonParentPath, 32u);
                    dispatchButtonMask(buttonTarget, buttonParentPath, 16u);
                    if (pointerButtonTarget)
                        dispatchClipActions(0x200u); // rollOut
                    if (buttonTarget)
                        dispatchClipActions(0x400u); // rollOver
                }
                if (event.type == "mousemove") {
                    pointerButtonTarget = buttonTarget;
                    pointerButtonParentPath = buttonParentPath;
                }
                if (buttonTarget)
                    movie->setButtonVisualState(buttonTarget, event.type == "mousemove"
                                                          ? 2
                                                          : (event.pressed ? 4 : 2));
                if (event.type == "mouse" && qEnvironmentVariableIsSet("NSR_TRACE_INPUT"))
                    Logger::global().scoped("session.input").debug(
                        "pointer " + name.toStdString() + " at=" +
                        std::to_string(event.x) + "," + std::to_string(event.y) +
                        " buttonTarget=" + std::to_string(buttonTarget) +
                        " pressedTarget=" + std::to_string(pressedButtonTarget) +
                        " pointerTarget=" + std::to_string(pointerButtonTarget));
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
            delivered += pointerEvent && !buttonConsumesMouseEvent
                                 ? runtime->dispatchPointerEvent(name, event.x, event.y, args)
                             : pointerEvent ? 0 : runtime->dispatchGlobalEvent(name, args);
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
                    delivered += pointerEvent && !buttonConsumesMouseEvent
                                     ? runtime->dispatchPointerEvent(secondary, event.x, event.y,
                                                                     args)
                                     : pointerEvent ? 0
                                                    : runtime->dispatchGlobalEvent(secondary, args);
                }
            if (delivered && qEnvironmentVariableIsSet("NSR_TRACE_INPUT"))
                Logger::global()
                    .scoped("session.input")
                    .debug("delivered " + std::to_string(delivered) + " " + name.toStdString() +
                           " listeners");
            if (pointerEvent && movie && event.type == "mouse") {
                const bool transition = event.pressed != pointerPressed;
                if (transition) {
                    pointerPressed = event.pressed;
                    if (event.pressed) {
                        pressedButtonTarget = buttonTarget;
                        pressedButtonParentPath = buttonParentPath;
                    }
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
                    const auto actionParentPath = event.pressed
                                                      ? buttonParentPath
                                                      : (pressedButtonTarget
                                                             ? pressedButtonParentPath
                                                             : buttonParentPath);
                    const bool traceRocketButton =
                        qEnvironmentVariableIsSet("NSR_TRACE_AUDIO") &&
                        actionTarget >= 417 && actionTarget <= 420;
                    if (actionTarget) {
                        if (event.pressed && actionTarget == pointerButtonTarget)
                            queueButtonSounds(actionTarget, 2); // OverUp to OverDown
                        else if (!event.pressed && buttonTarget == pressedButtonTarget)
                            queueButtonSounds(actionTarget, 3); // OverDown to OverUp
                        for (auto it = movie->buttonActionSets.cbegin();
                             it != movie->buttonActionSets.cend(); ++it) {
                            if (it.key() != actionTarget)
                                continue;
                            for (const auto &set : it.value()) {
                                const bool conditionMatch =
                                    buttonConditionMatches(set, buttonMask);
                                if (qEnvironmentVariableIsSet("NSR_TRACE_INPUT") ||
                                    traceRocketButton)
                                    Logger::global().scoped("avm1.button").debug(
                                        "button action candidate asset=" +
                                        std::to_string(it.key()) + " eventMask=" +
                                        std::to_string(buttonMask) + " condition=" +
                                        std::to_string(set.conditionFlags) + " actionMask=" +
                                        std::to_string(set.eventFlags) + " key=" +
                                        std::to_string(set.keyCode) + " records=" +
                                        std::to_string(set.records.size()) + " matched=" +
                                        std::to_string(conditionMatch ? 1 : 0));
                                if (!conditionMatch)
                                    continue;
                                const auto actionParent =
                                    buttonParentObject(actionParentPath);
                                const auto parentFrameBefore = actionParent
                                                                   ? avmNumber(actionParent->get(
                                                                         "currentFrame"))
                                                                   : 0.;
                                const bool actionCompleted = executeActionRecords(
                                    set.records, {}, actionParent);
                                if (traceRocketButton)
                                    Logger::global().scoped("avm1.button").debug(
                                        "rocket panel click asset=" +
                                        std::to_string(actionTarget) + " at=" +
                                        std::to_string(event.x) + "," +
                                        std::to_string(event.y) + " parent=" +
                                        actionParentPath.toStdString() + " frame=" +
                                        std::to_string(parentFrameBefore) + "->" +
                                        std::to_string(actionParent
                                                           ? avmNumber(actionParent->get(
                                                                 "currentFrame"))
                                                           : 0.) + " completed=" +
                                        std::to_string(actionCompleted ? 1 : 0));
                                if (actionCompleted) {
                                    if (qEnvironmentVariableIsSet("NSR_TRACE_INPUT") ||
                                        traceRocketButton)
                                        Logger::global().scoped("avm1.button").debug(
                                            "button action completed for asset " +
                                            std::to_string(it.key()));
                                    continue;
                                }
                                if (qEnvironmentVariableIsSet("NSR_TRACE_INPUT") ||
                                    traceRocketButton)
                                    Logger::global().scoped("avm1.button").debug(
                                        "button action execution stopped for asset " +
                                        std::to_string(it.key()));
                                break;
                            }
                        }
                    }
                    if (!event.pressed) {
                        pressedButtonTarget = 0;
                        pressedButtonParentPath.clear();
                    }
                }
            }
            if (movie) {
                uint32_t clipMask = 0;
                if (event.type == "mouse")
                    // SWF ClipEventReleaseOutside (0x0800) is used by authored
                    // AVM1 `on(release)` handlers on movie clips, including
                    // Squirrel1's GO! instance. Route it with mouse-up for a
                    // hit-tested target; Button2 release conditions stay separate.
                    clipMask = event.pressed ? (0x0010u | 0x2000u)
                                             : (0x0020u | 0x0800u | 0x1000u);
                else if (event.type == "mousemove")
                    clipMask = 8u;
                else if (event.type.startsWith("key:"))
                    clipMask = event.pressed ? 0x0040u : 0x0080u;
                if (clipMask) {
                    if (event.type == "mouse") {
                        if (!buttonConsumesMouseEvent) {
                            if (qEnvironmentVariableIsSet("NSR_TRACE_INPUT") &&
                                !mouseClipActionTargets.isEmpty())
                                Logger::global().scoped("session.input").debug(
                                    "clip-action hit target sets=" +
                                    std::to_string(mouseClipActionTargets.size()));
                            dispatchClipActions(mouseClipActionTargets, clipMask);
                        }
                    } else {
                        bool parsed = false;
                        const auto keyCode = event.type.mid(4).toInt(&parsed);
                        dispatchAvm1TimelineClipActions(clipMask, parsed ? keyCode : -1);
                    }
                }
            }
            if (!buttonConsumesMouseEvent && !avm1LoadedLevels.isEmpty()) {
                QList<int> levelIds = avm1LoadedLevels.keys();
                std::sort(levelIds.begin(), levelIds.end(), std::greater<int>());
                for (const auto levelId : levelIds) {
                    const auto loaded = avm1LoadedLevels.constFind(levelId);
                    if (loaded == avm1LoadedLevels.cend() || !loaded->session)
                        continue;
                    loaded->session->focused = focused;
                    loaded->session->resolution = resolution;
                    loaded->session->enqueueInput(event);
                    if (qEnvironmentVariableIsSet("NSR_TRACE_INPUT"))
                        Logger::global().scoped("avm1.level").debug(
                            "forwarded " + event.type.toStdString() + " input to _level" +
                            std::to_string(levelId));
                }
            }
        }
    }
    if (paused && pauseReason != PauseReason::Game)
        return;
    for (const auto &runtime : avm2Runtimes)
        if (const auto requested = runtime->takeFrameRequest()) {
            tick = *requested;
            fractional = 0;
            Logger::global()
                .scoped("session.timeline")
                .debug("script requested frame " + std::to_string(tick + 1));
        }
    const auto gameSeconds = seconds * speed;
    timers.advance(gameSeconds);
    for (const auto &runtime : avm2Runtimes)
        runtime->advanceTimers(gameSeconds);
    fractional += gameSeconds * movie->swf.fps;
    auto frames = uint64_t(fractional);
    fractional -= frames;
    for (uint64_t frame = 0; frame < frames; ++frame) {
        ++simulationFrameSequence;
        if (metrics.enabled)
            ++metrics.simulationTicks;
        movie->advanceButtonVisualStates();
        if (paused && pauseReason == PauseReason::Game) {
            ++avm1Clock;
            refreshBoundTimeline(avm1Clock);
            if (!dispatchAvm1TimelineClipActions(2u)) {
                paused = true;
                pauseReason = PauseReason::Unsupported;
                break;
            }
            refreshBoundTimeline(avm1Clock);
            // The root playhead is stopped, but placed movie clips keep
            // advancing and can emit their own frame sounds.
            queueFrameSounds(avm1Clock, false);
            continue;
        }
        ++tick;
        avm1Clock = tick;
        // ENTER_FRAME is broadcast to timeline instances that were on stage
        // for the previous display-list state, before this frame's scripts.
        // Those handlers can change play state and transforms used below.
        for (const auto &runtime : avm2Runtimes)
            if (runtime)
                runtime->dispatchGlobalEvent("enterFrame", {double(tick)});
        refreshBoundTimeline(tick);
        if (avm2Runtimes.empty() && !dispatchAvm1TimelineClipActions(2u)) {
            paused = true;
            pauseReason = PauseReason::Unsupported;
            break;
        }
        for (const auto &runtime : avm2Runtimes)
            if (runtime)
                runtime->advanceNestedTimelines(tick);
        queueFrameSounds(tick);
        if (!runFrameScript(tick)) {
            paused = true;
            pauseReason = PauseReason::Unsupported;
            break;
        }
        // enterFrame handlers and frame scripts may change transforms or
        // variables used by display objects. Bind those values for this frame.
        refreshBoundTimeline(tick);
        // A frame script can jump the playhead and stop it. `frames` was
        // computed from the elapsed wall time before this loop, so consuming
        // another iteration here would advance past that stop even though
        // the movie is paused. Honor navigation immediately at the frame
        // boundary.
        if (paused)
            break;
        if (movie && !avm2Runtimes.empty()) {
            for (auto it = movie->clipActionSets.cbegin();
                 it != movie->clipActionSets.cend(); ++it) {
                for (const auto &set : it.value()) {
                    if ((set.eventFlags & 2u) == 0)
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
            " elapsed=" + std::to_string(elapsed) + "us actions=" +
            std::to_string(metrics.avm1ActionDispatches - actionDispatchStart) +
            " timeline_refresh=" +
            std::to_string((metrics.timelineRefreshNanoseconds -
                            timelineRefreshNanosecondsStart) / 1000) + "us/" +
            std::to_string(metrics.timelineRefreshCalls - timelineRefreshCallsStart) +
            " full=" +
            std::to_string((metrics.fullTimelineRefreshNanoseconds -
                            fullTimelineRefreshNanosecondsStart) / 1000) + "us subtree=" +
            std::to_string((metrics.subtreeTimelineRefreshNanoseconds -
                            subtreeTimelineRefreshNanosecondsStart) / 1000) + "us root_nav=" +
            std::to_string((metrics.rootNavigationRefreshNanoseconds -
                            rootNavigationRefreshNanosecondsStart) / 1000) + "us/" +
            std::to_string(metrics.rootNavigationRefreshCalls -
                           rootNavigationRefreshCallsStart));
        if (profileOpcodeCosts) {
            std::vector<uint8_t> opcodes;
            for (unsigned opcode = 0; opcode < metrics.avm1OpcodeSamples.size(); ++opcode)
                if (metrics.avm1OpcodeSamples[opcode] > opcodeSamplesStart[opcode])
                    opcodes.push_back(uint8_t(opcode));
            std::sort(opcodes.begin(), opcodes.end(), [this, &opcodeNanosecondsStart](uint8_t first,
                                                                                     uint8_t second) {
                return metrics.avm1OpcodeNanoseconds[first] - opcodeNanosecondsStart[first] >
                       metrics.avm1OpcodeNanoseconds[second] - opcodeNanosecondsStart[second];
            });
            QStringList costs;
            for (size_t i = 0; i < std::min<size_t>(8, opcodes.size()); ++i) {
                const auto opcode = opcodes[i];
                costs.push_back(
                    QStringLiteral("0x%1:%2us/%3")
                        .arg(opcode, 2, 16, QLatin1Char('0'))
                        .arg((metrics.avm1OpcodeNanoseconds[opcode] -
                              opcodeNanosecondsStart[opcode]) / 1000)
                        .arg(metrics.avm1OpcodeSamples[opcode] - opcodeSamplesStart[opcode]));
            }
            Logger::global().scoped("session.profile").info(
                "AVM1 opcode costs " + costs.join(',').toStdString());
        }
    }
    for (auto it = avm1LoadedLevels.begin(); it != avm1LoadedLevels.end(); ++it) {
        if (!it->session)
            continue;
        it->session->speed = speed;
        it->session->advance(seconds);
        if (it->levelObject) {
            const auto loadedFrames = it->session->movie
                                          ? double(it->session->movie->timeline.frames.size())
                                          : 0.;
            it->levelObject->set("framesLoaded", loadedFrames);
            it->levelObject->set("_framesloaded", loadedFrames);
        }
    }
}
bool Session::gotoLabel(const QString &label, bool play) {
    if (!movie)
        return false;
    const auto frame = movie->frameForLabel(label);
    if (!frame)
        return false;
    tick = *frame;
    avm1Clock = tick;
    fractional = 0;
    if (avm1Root) {
        avm1Root->set("currentFrame", double(tick + 1));
        avm1Root->set("playing", play);
        avm1Root->set("__timelineExplicitFrame", true);
        avm1Root->set("__timelineLastSessionTick", double(tick));
    }
    refreshBoundTimeline(tick);
    queueFrameSounds(tick);
    paused = !play;
    // GotoLabel can stop the root playhead while placed MovieClips keep
    // advancing. Treat this like an authored Stop action so advance() still
    // clocks child timelines and delivers their frame events.
    pauseReason = play ? PauseReason::Runner : PauseReason::Game;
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
                      {"pressedButtonParentPath", pressedButtonParentPath},
                      {"paused", paused}};
    state.insert("avm1ElapsedMs", QString::number(avm1ElapsedMilliseconds()));
    state.insert("avm1RandomState", QString::number(avm1RandomState));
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
                                      {"pan", event.pan},
                                      {"syncNoMultiple", event.syncNoMultiple},
                                      {"hasInPoint", event.hasInPoint},
                                      {"inPoint", double(event.inPoint)},
                                      {"hasOutPoint", event.hasOutPoint},
                                      {"outPoint", double(event.outPoint)},
                                      {"hasLoops", event.hasLoops},
                                      {"loopCount", int(event.loopCount)},
                                      {"envelopePositions44", [&event] {
                                          QJsonArray points;
                                          for (const auto point : event.envelopePositions44)
                                              points.append(double(point));
                                          return points;
                                      }()},
                                      {"envelopeLeftLevels", [&event] {
                                          QJsonArray levels;
                                          for (const auto level : event.envelopeLeftLevels)
                                              levels.append(int(level));
                                          return levels;
                                      }()},
                                      {"envelopeRightLevels", [&event] {
                                          QJsonArray levels;
                                          for (const auto level : event.envelopeRightLevels)
                                              levels.append(int(level));
                                          return levels;
                                      }()}});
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
    bool avm1ElapsedOk = true;
    const auto avm1ElapsedOffset = o.value("avm1ElapsedMs").isUndefined()
                                       ? uint64_t(0)
                                       : o.value("avm1ElapsedMs").toString().toULongLong(
                                             &avm1ElapsedOk);
    if (!avm1ElapsedOk)
        fail("Invalid AVM1 elapsed-time save-state field");
    restored.avm1GetTimeOffsetMs = avm1ElapsedOffset;
    bool avm1RandomStateOk = true;
    if (!o.value("avm1RandomState").isUndefined()) {
        const auto restoredRandomState = o.value("avm1RandomState").toString().toULongLong(
            &avm1RandomStateOk);
        if (!avm1RandomStateOk || !restoredRandomState)
            fail("Invalid AVM1 random-state save-state field");
        restored.avm1RandomState = restoredRandomState;
    }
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
    restored.pressedButtonParentPath = o.value("pressedButtonParentPath").toString();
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
        SoundEvent restoredEvent;
        restoredEvent.action = event["action"].toString();
        restoredEvent.assetId = uint16_t(asset);
        restoredEvent.position = event["position"].toDouble();
        restoredEvent.volume = event["volume"].toDouble(1.);
        restoredEvent.pan = event["pan"].toDouble();
        restoredEvent.stream = event["stream"].toBool(false);
        restoredEvent.syncNoMultiple = event["syncNoMultiple"].toBool(false);
        restoredEvent.hasInPoint = event["hasInPoint"].toBool(false);
        restoredEvent.inPoint = uint32_t(event["inPoint"].toDouble());
        restoredEvent.hasOutPoint = event["hasOutPoint"].toBool(false);
        restoredEvent.outPoint = uint32_t(event["outPoint"].toDouble());
        restoredEvent.hasLoops = event["hasLoops"].toBool(false);
        restoredEvent.loopCount = uint16_t(event["loopCount"].toInt());
        for (const auto &point : event["envelopePositions44"].toArray())
            restoredEvent.envelopePositions44.push_back(uint32_t(point.toDouble()));
        for (const auto &level : event["envelopeLeftLevels"].toArray())
            restoredEvent.envelopeLeftLevels.push_back(uint16_t(level.toInt()));
        for (const auto &level : event["envelopeRightLevels"].toArray())
            restoredEvent.envelopeRightLevels.push_back(uint16_t(level.toInt()));
        restored.timelineSoundEvents.push_back(std::move(restoredEvent));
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
