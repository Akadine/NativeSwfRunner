/**
 * Session runtime helpers shared by the session translation units: the AVM1 opcode
 * profile scope, loaded-movie sound merging, input key decoding, the AVM1 math and
 * editable-text resolvers, timeline matrix and property helpers, and the timeline
 * binding record emitters. They are inline in this internal contract rather than
 * file-local so an opcode host in another unit can call them, and rather than
 * public so session.h stays the runtime contract.
 */
#pragma once

#include "session.h"
#include "movie.h"
#include "logger.h"
#include <chrono>
#include <cmath>
#include <numbers>
#include <optional>

namespace nsr {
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
inline bool appendLoadedMovieSounds(Movie &destination, const Movie &source,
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

inline int keyCodeForInput(const QString &value) {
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
inline std::optional<AvmValue> avm1MathCall(const QString &method,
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
inline bool buttonConditionMatches(const ClipActionSet &set, uint32_t mask) {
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
/**
 * Difference between the Y-axis and X-axis angles of an authored matrix. The
 * reference caches this skew when it decomposes a matrix for `_xscale`,
 * `_yscale` and `_rotation`; a horizontal mirror (`a < 0`, `d > 0`) therefore
 * reports rotation 180 with a -180 skew instead of a vertically flipped matrix.
 */
inline double matrixSkewDegrees(const QTransform &matrix) {
    const auto rotationX = std::atan2(matrix.m12(), matrix.m11());
    const auto rotationY = std::atan2(-matrix.m21(), matrix.m22());
    return (rotationY - rotationX) * 180. / std::numbers::pi;
}
/**
 * Rebuild the local linear transform from the reference's cached decomposition.
 * The X angle is `_rotation`; the Y axis keeps the authored skew so a mirrored
 * clip stays mirrored rather than turning upside down when a script rewrites
 * either scale property.
 */
inline QTransform displayMatrixFromProperties(const AvmObjectPtr &instance,
                                              double x, double y) {
    const auto property = [&instance](const QString &name, double fallback) {
        return instance->contains(name) ? avmNumber(instance->get(name)) : fallback;
    };
    const auto sx = property(QStringLiteral("scaleX"), 1.);
    const auto sy = property(QStringLiteral("scaleY"), 1.);
    const auto degrees = property(QStringLiteral("rotation"), 0.);
    const auto skew = instance->contains(QStringLiteral("__timelineSkew"))
                          ? avmNumber(instance->get(QStringLiteral("__timelineSkew")))
                          : 0.;
    const auto xRadians = degrees * std::numbers::pi / 180.;
    const auto yRadians = (degrees + skew) * std::numbers::pi / 180.;
    return QTransform(std::cos(xRadians) * sx, std::sin(xRadians) * sx,
                      -std::sin(yRadians) * sy, std::cos(yRadians) * sy, x, y);
}
inline QTransform timelineMatrix(const QTransform &base, double baseAlpha, bool baseVisible,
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
    const auto baseSkew = matrixSkewDegrees(base);
    const auto axisOverridden = avmTruthy(instance->get(QStringLiteral("__timelineChanged_scaleX"))) ||
                                avmTruthy(instance->get(QStringLiteral("__timelineChanged_scaleY"))) ||
                                avmTruthy(instance->get(QStringLiteral("__timelineChanged_rotation")));
    if (!axisOverridden)
        instance->set(QStringLiteral("__timelineSkew"), baseSkew);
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
    override.matrix = displayMatrixFromProperties(instance, x.value_or(base.dx()),
                                                   y.value_or(base.dy()));
    return *override.matrix;
}
inline void initializeTimelineProperties(const AvmObjectPtr &instance,
                                         const QTransform &matrix, double alpha, bool visible) {
    const auto scaleX = std::hypot(matrix.m11(), matrix.m12());
    const auto scaleY = std::hypot(matrix.m21(), matrix.m22());
    const auto rotation = std::atan2(matrix.m12(), matrix.m11()) * 180. / std::numbers::pi;
    // The reference keeps display-object positions in integer Twips, so a placement chain
    // answers an exact twip grid value; NSR's float px accumulation lands a hair off it
    // (leo56's `bl.x` 316.84999999999997 against the reference's 316.85, `@13.x` 146.95000000000002
    // against 146.95), so snap the pair to the twip grid at the property write.
    for (const auto &[name, value] :
         {std::pair<QString, double>{QStringLiteral("x"), std::llround(matrix.dx() * 20.) / 20.},
          {QStringLiteral("y"), std::llround(matrix.dy() * 20.) / 20.}, {QStringLiteral("scaleX"), scaleX},
          {QStringLiteral("scaleY"), scaleY}, {QStringLiteral("rotation"), rotation},
          {QStringLiteral("alpha"), alpha}}) {
        instance->set(name, value);
        instance->set(QStringLiteral("__timelineObserved_") + name, value);
    }
    instance->set("visible", visible);
    instance->set("__timelineObserved_visible", visible);
    instance->set(QStringLiteral("__timelineSkew"), matrixSkewDegrees(matrix));
}
inline bool restoreCompilationPlan(const QJsonObject &plan, std::vector<Abc> &files) {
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
/** Convert an AVM1 value for display in a bound EditText field. */
inline QString avm1EditTextString(const AvmValue &value) {
    if (std::holds_alternative<std::monostate>(value))
        return {};
    return avmString(value);
}
/** Cap timeline-binding records per refresh so a traced route cannot flood the log. */
constexpr unsigned kTraceBindingRecords = 64;
/** Format a placement matrix as one comparable token for binding records. */
inline std::string timelineMatrixText(const QTransform &matrix)
{
    return std::to_string(matrix.m11()) + "," + std::to_string(matrix.m12()) + "," +
           std::to_string(matrix.m21()) + "," + std::to_string(matrix.m22()) + "," +
           std::to_string(matrix.dx()) + "," + std::to_string(matrix.dy());
}
/** Return true when a clip path should emit timeline-binding records. */
inline bool timelineBindingTraced(const QString &clipPath)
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
inline void logTimelinePlacementBinding(unsigned &emitted, const QString &clipPath,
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
inline void logTimelineUnplacedBinding(unsigned &emitted, const QString &clipPath,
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
inline SoundEvent timelineSoundEvent(const TimelineSoundCue &cue) {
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
} // namespace nsr
