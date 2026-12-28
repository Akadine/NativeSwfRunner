/**
 * AvmSession runtime helpers shared by the session translation units: the AVM1 opcode
 * profile scope, loaded-movie sound merging, input key decoding, the AVM1 math and
 * editable-text resolvers, timeline matrix and property helpers, and the timeline
 * binding record emitters. They are inline in this internal contract rather than
 * file-local so an opcode host in another unit can call them, and rather than
 * public so avm_session.h stays the runtime contract.
 */
#pragma once

#include "avm_session.h"
#include "movie.h"
#include "logger.h"
#include <chrono>
#include <cmath>
#include <array>
#include <bit>
#include <numbers>
#include <optional>

namespace nsr {
inline uint32_t avm1RandomLfsrStep(uint32_t value) {
    return (value & 1u) ? (value >> 1) ^ 0x48000000u : value >> 1;
}

inline uint32_t avm1RandomApplyTransform(const std::array<uint32_t, 32> &transform,
                                         uint32_t value) {
    uint32_t result = 0;
    while (value) {
        const auto bit = unsigned(std::countr_zero(value));
        result ^= transform[bit];
        value &= value - 1;
    }
    return result;
}

inline uint32_t avm1RandomAdvance(uint32_t seed, uint64_t draws) {
    std::array<uint32_t, 32> transform{};
    for (unsigned bit = 0; bit < transform.size(); ++bit)
        transform[bit] = avm1RandomLfsrStep(uint32_t(1) << bit);
    while (draws) {
        if (draws & 1u)
            seed = avm1RandomApplyTransform(transform, seed);
        const auto previous = transform;
        for (unsigned bit = 0; bit < transform.size(); ++bit)
            transform[bit] = avm1RandomApplyTransform(previous, previous[bit]);
        draws >>= 1;
    }
    return seed;
}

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

// A host key event's Flash key codes belong to the input module (src/input.h),
// which keeps the `keyPress` condition space and the `Key.isDown` space apart.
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
inline constexpr uint32_t buttonKeyPressEvent = 0x80000000u;

inline bool buttonConditionMatches(const ClipActionSet &set, uint32_t mask) {
    const auto condition = set.conditionFlags;
    if (!condition)
        return (set.eventFlags & mask) != 0;
    if (mask == buttonKeyPressEvent)
        return (condition & 0xfe00u) != 0;
    // ButtonCondAction matches a particular state transition. `eventFlags`
    // is only a summary mask; using it here lets an action authored for
    // IdleToOverDown replay on OverUpToOverDown, for example.
    return (condition & mask) != 0;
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
/** Separate bare x/y variables from the MovieClip's _x/_y display properties. */
inline QString avm1VariableKey(const AvmObjectPtr &object, const QString &name, bool caseSensitive) {
    if (name.size() != 1 || !object)
        return name;
    const auto axis = caseSensitive ? name.front() : name.front().toLower();
    if ((axis != 'x' && axis != 'y') || !object->contains("__timelineTargetPath"))
        return name;
    return QStringLiteral("__avm1Variable_") + axis;
}

inline QString avm1VariableName(const QString &key) {
    return key.startsWith(QStringLiteral("__avm1Variable_")) ? key.right(1) : key;
}

/** Read a bound clip's parent-relative fixed-point placement. */
inline std::optional<QTransform> cachedDisplayMatrix(const AvmObjectPtr &instance) {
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
/**
 * Mirror the reference's AVM1 `_visible` setter (`set_visible`,
 * core/src/avm1/object/stage_object.rs:437): the value is coerced to a NUMBER,
 * and an Undefined/Null/NaN value leaves the flag untouched -- the property
 * dates to Flash 4, so SnakeMania's `body._visible = "0"` hides the clip while
 * `body._visible = "false"` does nothing at all.
 */
inline std::optional<bool> avm1VisibleFlag(const AvmValue &value)
{
    if (std::holds_alternative<std::monostate>(value) ||
        std::holds_alternative<std::nullptr_t>(value))
        return std::nullopt;
    const auto number = avmNumber(value);
    if (std::isnan(number))
        return std::nullopt;
    return number != 0.;
}
/**
 * Mirror the reference's in-place mutation of its ONE authoritative display
 * matrix when a script rewrites a transform property.
 *
 * The reference stores a single matrix per display object (`render/src/matrix.rs`:
 * float a/b/c/d plus integer-Twips tx/ty) and every setter edits that matrix
 * directly -- `set_x` assigns `matrix.tx`, `set_scale_x` recomposes a/b from the
 * remembered rotation, `set_scale_y` recomposes c/d from rotation + skew and
 * `set_rotation` recomposes all four terms from the remembered scale and skew
 * (`core/src/display_object.rs`, after `cache_scale_rotation` derives that
 * decomposition from the matrix itself) -- so the bounds chain, which composes
 * `child.base().matrix()`, and the `_x`/`_y` pair, which reads `matrix.tx`/`ty`,
 * can never disagree about where an instance sits. Rebuilding the whole cache
 * from the decomposed properties would re-quantize a sheared or rotated
 * placement, so only the terms the write actually reaches are touched.
 */
inline void syncDisplayMatrixCache(const AvmObjectPtr &instance, const QString &property)
{
    // An instance with no placement cache was not placed by a tag: the bounds
    // chain already decomposes its properties for those.
    if (!instance || !instance->contains(QStringLiteral("__matrixA")))
        return;
    // A script write is exactly the override the render path's `observeNumber`
    // looks for, and it records it here rather than waiting for the render pass:
    // the bounds pair is recomputed at the end of a refresh, before that pass has
    // run for this instance, so the next refresh's re-bind would otherwise
    // resurrect the authored matrix and answer the stale box.
    instance->set(QStringLiteral("__timelineChanged_") + property, true);
    const auto number = [&instance](const QString &name) {
        return avmNumber(instance->get(name));
    };
    if (NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE"))
        Logger::global().scoped("session.matrix").debug(
            "script write key=" +
            avmString(instance->get(QStringLiteral("__timelineInstanceKey"))).toStdString() +
            " prop=" + property.toStdString() +
            " value=" + std::to_string(number(property)));
    // The cache holds the authored Fixed16 terms, so store the recomposition the
    // same way the placement pass does.
    const auto remember = [&instance](const QString &name, double value) {
        const auto scaled = std::isfinite(value) ? value * 65536. : 0.;
        instance->set(name, scaled >= 2147483647. ? 2147483647.
                      : scaled <= -2147483648. ? -2147483648.
                                               : std::trunc(scaled));
    };
    // The reference's translation terms are `Twips`, an integer count of twips,
    // so a script write lands on the twip grid before it is composed. Keep the
    // cached 16.16-twip value wide: its valid signed-32-bit twip range is larger
    // than a signed-32-bit 16.16 value, and clipping it at that smaller range
    // makes distant offstage clips read back as +/-1638.4 px.
    const auto rememberTranslation = [&instance](const QString &name,
                                                  double pixels) {
        const auto rawTwips = std::isfinite(pixels) ? pixels * 20. : 0.;
        const auto twips = std::clamp(std::round(rawTwips),
                                      double(INT32_MIN), double(INT32_MAX));
        instance->set(name, twips * 65536.);
    };
    if (property == QLatin1String("x")) {
        rememberTranslation("__matrixTx", number("x"));
        return;
    }
    if (property == QLatin1String("y")) {
        rememberTranslation("__matrixTy", number("y"));
        return;
    }
    // The scale/rotation setters recompose from the decomposition of the matrix
    // that is currently stored, which is what `cache_scale_rotation` derives.
    const auto a = number("__matrixA") / 65536.;
    const auto b = number("__matrixB") / 65536.;
    const auto c = number("__matrixC") / 65536.;
    const auto d = number("__matrixD") / 65536.;
    const auto rotationX = std::atan2(b, a);
    const auto rotationY = std::atan2(-c, d);
    if (property == QLatin1String("scaleX")) {
        const auto value = number("scaleX");
        remember("__matrixA", std::cos(rotationX) * value);
        remember("__matrixB", std::sin(rotationX) * value);
    } else if (property == QLatin1String("scaleY")) {
        const auto value = number("scaleY");
        remember("__matrixC", -std::sin(rotationY) * value);
        remember("__matrixD", std::cos(rotationY) * value);
    } else {
        const auto radians = number("rotation") * std::numbers::pi / 180.;
        const auto scaleX = std::hypot(a, b);
        const auto scaleY = std::hypot(c, d);
        const auto skew = rotationY - rotationX;
        remember("__matrixA", std::cos(radians) * scaleX);
        remember("__matrixB", std::sin(radians) * scaleX);
        remember("__matrixC", -std::sin(radians + skew) * scaleY);
        remember("__matrixD", std::cos(radians + skew) * scaleY);
    }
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

/**
 * Record the authored PlaceObject color transform on a bound instance. The display
 * surface renders with this transform, and the debug surface answers the same RGB
 * multipliers/addends and additive alpha as the reference's per-placement
 * `color_transform()`.
 */
inline void setTimelinePlacementColor(const AvmObjectPtr &instance, const QVector3D &mul,
                                      const QVector3D &add, double alphaAdd = 0.) {
    instance->set(QStringLiteral("__timelineColorMulR"), double(mul.x()));
    instance->set(QStringLiteral("__timelineColorMulG"), double(mul.y()));
    instance->set(QStringLiteral("__timelineColorMulB"), double(mul.z()));
    instance->set(QStringLiteral("__timelineColorAddR"), double(add.x()));
    instance->set(QStringLiteral("__timelineColorAddG"), double(add.y()));
    instance->set(QStringLiteral("__timelineColorAddB"), double(add.z()));
    instance->set(QStringLiteral("__timelineAlphaAdd"), alphaAdd);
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
    const auto filter = NSR_TRACE_VALUE("NSR_TRACE_DISPLAY_MATCH");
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
/**
 * @brief Emit the reference's `display_place` records for one timeline placement pass.
 *
 * Mirrors the reference worker-visible trace lines: `movie_clip.rs:4497` prints a
 * raw-tag record (`clip_id` `frame` `depth` `action` `name` `visible` `matrix`
 * `ratio`) before it dispatches the tag, and `:4513` adds a `placed_id` record for
 * Place/Replace actions; the port folds both into one scope so a duel probe can
 * grep the placement set of a clip per frame. NSR applies a frame's merged
 * placement map instead of re-reading the tag stream, so a first placement reads
 * as `action=Place` and a re-bind of the standing instance as `action=Modify`.
 */
inline void logAvm1DisplayPlace(bool traced, unsigned &emitted, uint16_t clipId,
                                const QString &clipPath, uint64_t frameIndex, int depth,
                                const Placement &placement, bool rebind)
{
    if (!traced || emitted >= kTraceBindingRecords)
        return;
    ++emitted;
    Logger::global().scoped("avm1.display").debug(
        "place clip_id=" + std::to_string(clipId) + " clip_path=" + clipPath.toStdString() +
        " frame=" + std::to_string(frameIndex + 1) + " depth=" + std::to_string(depth) +
        " action=" + (rebind ? "Modify" : "Place") + " name=\"" +
        placement.instanceName.toStdString() + "\" visible=" +
        (placement.visible ? "true" : "false") + " matrix=" +
        timelineMatrixText(placement.matrix) + " ratio=" +
        (placement.morphRatio
             ? QString::number(placement.morphRatio.value(), 'f', 4).toStdString()
             : std::string("-")));
    Logger::global().scoped("avm1.display").debug(
        "place clip_id=" + std::to_string(clipId) + " clip_path=" + clipPath.toStdString() +
        " frame=" + std::to_string(frameIndex + 1) + " depth=" + std::to_string(depth) +
        " placed_id=" + std::to_string(placement.id) + " name=\"" +
        placement.instanceName.toStdString() + "\"");
}
/** @brief Emit the reference's remove records: `movie_clip.rs:4558/4570` prints the depth a
 * RemoveObject addressed, then the path/id/name of the instance it took off the list. */
inline void logAvm1DisplayRemove(bool traced, unsigned &emitted, const QString &clipPath,
                                 uint16_t clipId, uint64_t frameIndex, int depth,
                                 const QString &removedPath, uint16_t removedId,
                                 const QString &removedName)
{
    if (!traced || emitted >= kTraceBindingRecords)
        return;
    ++emitted;
    Logger::global().scoped("avm1.display").debug(
        "remove clip_path=" + clipPath.toStdString() + " clip_id=" + std::to_string(clipId) +
        " frame=" + std::to_string(frameIndex + 1) + " remove_depth=" + std::to_string(depth));
    Logger::global().scoped("avm1.display").debug(
        "remove clip_path=" + clipPath.toStdString() + " clip_id=" + std::to_string(clipId) +
        " frame=" + std::to_string(frameIndex + 1) + " remove_depth=" + std::to_string(depth) +
        " removed_path=" + removedPath.toStdString() + " removed_id=" + std::to_string(removedId) +
        " removed_name=\"" + removedName.toStdString() + "\"");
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
