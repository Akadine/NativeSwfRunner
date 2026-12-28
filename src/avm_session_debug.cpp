#include "avm_session.h"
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
#include <algorithm>
#include <cmath>
#include <bit>
#include <chrono>
#include <functional>
#include <iterator>
#include <limits>
#include <numbers>
#include <optional>
#include <vector>
#include <QJsonArray>
#include "avm_session_helpers.h"
namespace nsr {
static constexpr qsizetype kMaxShapeFillStyles = 256;
static constexpr qsizetype kMaxShapeGradientStops = 256;

QByteArray AvmSession::debugStateDigest() const {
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
QJsonObject AvmSession::debugScalarState() const {
    QJsonObject result;
    const auto childTimelineDepth = [](const AvmObjectPtr &child) {
        if (avmTruthy(child->get("__timelineDynamicClone")))
            return avmNumber(child->get("__timelineDepth"));
        const auto instanceKey = avmString(child->get(QStringLiteral("__timelineInstanceKey")));
        bool hasDepth = false;
        const auto keyDepth = instanceKey.section(QLatin1Char('/'), -1)
                                 .section(QLatin1Char(':'), 0, 0)
                                 .toDouble(&hasDepth);
        return hasDepth ? keyDepth : avmNumber(child->get(QStringLiteral("__timelineDepth")));
    };
    const auto childrenInRenderOrder = [&childTimelineDepth](const AvmObjectPtr &parent) {
        std::vector<AvmObjectPtr> children;
        if (!parent)
            return children;
        for (size_t index = 0; index < parent->childCount(); ++index) {
            const auto child = parent->childAt(index);
            if (!child || (child->contains(QStringLiteral("__timelineOwner")) &&
                           !avmTruthy(child->get(QStringLiteral("__timelinePlaced")))))
                continue;
            children.push_back(child);
        }
        std::stable_sort(children.begin(), children.end(),
                         [&](const auto &left, const auto &right) {
                             return childTimelineDepth(left) < childTimelineDepth(right);
                         });
        return children;
    };
    result.insert(QStringLiteral("avm1.clip._root.frameEntries"),
                  static_cast<double>(avm1FrameEntries));
    // The entry predicate the reference publishes under the same name, so a duel probe compares
    // the gate that decides whether an entry accrues instead of inferring it from `playing` at
    // dump time (rabbitkiller's mask level answers clipPlayingAtExecPass 0 with frameEntries 8
    // against NSR's 90 once the two engines agree on the predicate).
    result.insert(QStringLiteral("avm1.clip._root.clipPlayingAtExecPass"),
                  avm1ClipPlayingAtExecPass ? 1. : 0.);
    // Diagnostic parity with the instrumented reference: the last WaitForFrame (0x8a) decision this
    // clip answered plus its inputs, so the duel can compare the decision itself rather than infer it
    // from the opcodes that happened to run.
    result.insert(QStringLiteral("avm1.clip._root.waitRan"), avm1WaitRan ? 1. : 0.);
    result.insert(QStringLiteral("avm1.clip._root.waitSatisfied"), avm1WaitSatisfied ? 1. : 0.);
    result.insert(QStringLiteral("avm1.clip._root.waitFrameArg"), double(avm1WaitFrameArg));
    result.insert(QStringLiteral("avm1.clip._root.waitFramesLoaded"), double(avm1WaitFramesLoaded));
    result.insert(QStringLiteral("avm1.clip._root.waitHeaderFrames"), double(avm1WaitHeaderFrames));
    result.insert(QStringLiteral("avm1.clip._root.waitSkipped"), double(avm1WaitSkipped));
    const auto rootState = avm1Root ? avm1Root->debugScalarState(256) : QJsonObject{};
    for (auto it = avm1Globals.begin(); it != avm1Globals.end(); ++it) {
        // `ACTIVATED` is this engine's compatibility flag; timeline variables are
        // published separately under `avm1.root.*` or the owning clip path.
        if (it.key() == QStringLiteral("ACTIVATED"))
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
            QStringLiteral("x"), QStringLiteral("y"),
            QStringLiteral("currentFrame"), QStringLiteral("playing"),
            QStringLiteral("width"), QStringLiteral("height")};
        for (auto it = rootState.begin(); it != rootState.end(); ++it) {
            if (it.key().startsWith(QStringLiteral("__")) || rootInternalFields.contains(it.key()))
                continue;
            // Script variables are emitted below using Number() semantics, even
            // when their value is undefined and the object's scalar walk omits it.
            if (avm1RootVariableNames.contains(it.key()))
                continue;
            result.insert(QStringLiteral("avm1.root.") + it.key(), it.value());
        }
        for (const auto &name : avm1RootVariableNames) {
            if (!avm1Root->contains(name))
                continue;
            const auto numeric = avmNumber(avm1Root->get(name));
            result.insert(QStringLiteral("avm1.root.") + avm1VariableName(name),
                          std::isfinite(numeric) ? numeric : 0.);
        }
    }

    for (auto it = avm1LoadedLevels.constBegin(); it != avm1LoadedLevels.constEnd(); ++it) {
        if (it->targetClip)
            continue;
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
        QStringList liveClonePrefixes;
        // A loaded session's own debug walk uses `_root`, while its dynamic
        // instances carry `_levelN` target paths. Preserve both spellings so
        // the first-frame child filter does not hide a clone already on stage.
        std::function<void(const AvmObjectPtr &, bool, unsigned)> collectLiveClonePrefixes;
        collectLiveClonePrefixes = [&](const AvmObjectPtr &object, bool inCloneTree,
                                       unsigned depth) {
            if (!object || depth >= 32)
                return;
            const bool inLiveCloneTree = inCloneTree ||
                avmTruthy(object->get(QStringLiteral("__runtimeCreatedDisplayObject")));
            if (inLiveCloneTree) {
                for (const auto &pathField : {QStringLiteral("__timelineTargetPath"),
                                              QStringLiteral("__timelineUniquePath")}) {
                    const auto path = avmString(object->get(pathField));
                    if (!path.isEmpty()) {
                        liveClonePrefixes.push_back(QStringLiteral("avm1.clip.") + path +
                                                    QLatin1Char('.'));
                        const auto levelPath = QStringLiteral("_level") + levelNumber;
                        if (path == levelPath || path.startsWith(levelPath + QLatin1Char('.'))) {
                            auto relative = path.mid(levelPath.size());
                            if (relative.startsWith(QLatin1Char('.')))
                                relative.remove(0, 1);
                            liveClonePrefixes.push_back(sourcePrefix + relative +
                                                        QLatin1Char('.'));
                            if (pathField == QStringLiteral("__timelineTargetPath")) {
                                auto uniqueRelative = relative;
                                const auto depth = avmNumber(
                                    object->get(QStringLiteral("__timelineDepth")));
                                uniqueRelative += QStringLiteral("#%1").arg(qint64(depth));
                                liveClonePrefixes.push_back(sourcePrefix + uniqueRelative +
                                                            QLatin1Char('.'));
                            }
                        }
                    }
                }
            }
            for (size_t childIndex = 0; childIndex < object->childCount(); ++childIndex)
                collectLiveClonePrefixes(object->childAt(childIndex), inLiveCloneTree,
                                         depth + 1);
        };
        collectLiveClonePrefixes(it->session->avm1Root, false, 0);
        const auto isLiveCloneScalar = [&liveClonePrefixes](const QString &key) {
            return std::any_of(liveClonePrefixes.cbegin(), liveClonePrefixes.cend(),
                               [&key](const QString &prefix) { return key.startsWith(prefix); });
        };
        // Loaded sessions publish their own root's children using the host-visible
        // `_levelN` target path. Copy those child keys as-is alongside the root
        // scalars remapped below; otherwise the level root appears to have a child
        // count while none of its rabbit, UI, or gameplay clips are inspectable.
        for (auto sit = levelState.constBegin(); sit != levelState.constEnd(); ++sit) {
            const bool rootScalar = sit.key().startsWith(sourcePrefix);
            const bool levelChildScalar = sit.key().startsWith(targetPrefix) &&
                                          sit.key().size() > targetPrefix.size();
            if (!rootScalar && !levelChildScalar)
                continue;
            const auto suffix = sit.key().mid(rootScalar ? sourcePrefix.size()
                                                        : targetPrefix.size());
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
            // A REPLACED level is a fresh clip whose display list is not attached in the loading visit:
            // loader.rs:1794 replace_with_movie -> runtime.rs:512 snapshot had already passed it, so the walk
            // answers no children and a zero bounds pair until that clip runs its own next player frame: the gate
            // fixture host-regeturl-wait-frame-level-demo.swf pins _level3.childCount 0 and _level3.width / _level3
            // .height 0 at _level3.currentFrame 0 (rabbitkiller's empty _level2 at first_div=48). A FIRST load is
            // not fresh this way, which is why host-regeturl-level-playing-demo keeps answering _level3.width /
            // _level3.height 40 at its first host tick (debug-tmp/sweep-levelids4.txt).
            if (it->replacementFresh && it->session->tick == 0ULL) {
                if (suffix.contains(QLatin1Char('.')) && !isLiveCloneScalar(sit.key()))
                    continue;
                if (suffix == QStringLiteral("width") || suffix == QStringLiteral("height")) {
                    result.insert(targetPrefix + suffix, 0.);
                    continue;
                }
                if (suffix == QStringLiteral("childCount")) {
                    result.insert(targetPrefix + suffix, 0.);
                    continue;
                }
            }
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
                if (suffix.contains(QLatin1Char('.')) && !isLiveCloneScalar(sit.key()))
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
                          double(it->session->avm1RootFramesLoaded()));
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
                                                       const QJsonObject &state,
                                                       const QString &instancePath) {
        static const QStringList displayFields = {
            QStringLiteral("alpha"), QStringLiteral("characterId"),
            QStringLiteral("visible"), QStringLiteral("x"), QStringLiteral("y"),
            QStringLiteral("scaleX"), QStringLiteral("scaleY"), QStringLiteral("rotation"),
            QStringLiteral("childCount")};
        for (int childIndex = 0; childIndex < 16; ++childIndex) {
            const auto atField = QStringLiteral("childAt%1").arg(childIndex);
            if (state.contains(atField))
                result.insert(prefix + atField, state.value(atField));
            const auto depthField = QStringLiteral("childDepthAt%1").arg(childIndex);
            if (state.contains(depthField))
                result.insert(prefix + depthField, state.value(depthField));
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
        // `node.base().color_transform()`: the RGB multipliers are Fixed8 256ths and the
        // addends (including alphaAdd) are raw signed units, so a fixture can assert where
        // an authored tint/alpha adjustment lives instead of only that the movie loads.
        static const QList<std::pair<QString, QString>> colorFields = {
            {QStringLiteral("colorMul.r"), QStringLiteral("__timelineColorMulR")},
            {QStringLiteral("colorMul.g"), QStringLiteral("__timelineColorMulG")},
            {QStringLiteral("colorMul.b"), QStringLiteral("__timelineColorMulB")},
            {QStringLiteral("colorAdd.r"), QStringLiteral("__timelineColorAddR")},
            {QStringLiteral("colorAdd.g"), QStringLiteral("__timelineColorAddG")},
            {QStringLiteral("colorAdd.b"), QStringLiteral("__timelineColorAddB")},
            {QStringLiteral("alphaAdd"), QStringLiteral("__timelineAlphaAdd")}};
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
                uint64_t(std::clamp(currentFrame - 1., 0., double(UINT32_MAX))),
                instancePath);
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
            // The entry predicate the reference reports as `clipPlayingAtExecPass` (RuffleTrace
            // core/examples/avm1_debug_worker.rs:369, reading avm1_playing_at_exec_pass set at the
            // clip's own turn in the clip_exec_list before that frame's actions run). NSR stamps the
            // same predicate at the top of the host visit in src/avm_session_playhead.cpp, before the
            // visit's frame script can `Play` the level again, so a duel probe compares the gate that
            // decides whether an entry accrues instead of inferring it from the final `playing`.
            if (state.contains(QStringLiteral("__avm1ClipPlayingAtExecPass"))) {
                const auto execPass = state.value(QStringLiteral("__avm1ClipPlayingAtExecPass"));
                result.insert(prefix + QStringLiteral("clipPlayingAtExecPass"),
                              execPass.type() == QJsonValue::Bool
                                  ? QJsonValue(execPass.toBool() ? 1. : 0.)
                                  : execPass);
            }
            if (state.contains(QStringLiteral("currentFrame")))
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
            result.insert(rootPrefix + field, [&] {
                if (field == QStringLiteral("width") &&
                    rootState.contains(QStringLiteral("__timelineDebugBoundsWidth")))
                    return rootState.value(QStringLiteral("__timelineDebugBoundsWidth"));
                if (field == QStringLiteral("height") &&
                    rootState.contains(QStringLiteral("__timelineDebugBoundsHeight")))
                    return rootState.value(QStringLiteral("__timelineDebugBoundsHeight"));
                return rootState.contains(field) ? rootState.value(field)
                                                 : QJsonValue(0.);
            }());
        // The root is a movie clip too, so the reference answers its load pair there
        // (`core/examples/avm1_debug_worker.rs:361 framesLoaded`, `:362 totalFrames`):
        // rabbitkiller's root answers 16/16 while NSR omitted both keys.
        if (movie) {
            result.insert(rootPrefix + QStringLiteral("framesLoaded"),
                          double(avm1RootFramesLoaded()));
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
            const auto placed = childrenInRenderOrder(avm1Root);
            int placedChildren = 0;
            for (const auto &child : placed) {
                if (placedChildren < 16)
                    result.insert(rootPrefix + QStringLiteral("childAt%1").arg(placedChildren),
                                  avmNumber(child->get(QStringLiteral("characterId"))));
                if (placedChildren < 16)
                    result.insert(rootPrefix + QStringLiteral("childDepthAt%1").arg(placedChildren),
                                  childTimelineDepth(child));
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
        auto state = instance->debugScalarState(256);
        int childDepthIndex = 0;
        for (int childIndex = 0; childIndex < 16; ++childIndex) {
            state.remove(QStringLiteral("childAt%1").arg(childIndex));
            state.remove(QStringLiteral("childDepthAt%1").arg(childIndex));
        }
        const auto placedChildren = childrenInRenderOrder(instance);
        for (const auto &child : placedChildren) {
            if (childDepthIndex < 16) {
                state.insert(QStringLiteral("childAt%1").arg(childDepthIndex),
                             std::clamp(avmNumber(child->get("characterId")), 0., 65535.));
                state.insert(QStringLiteral("childDepthAt%1").arg(childDepthIndex),
                             childTimelineDepth(child));
            }
            ++childDepthIndex;
        }
        if (state.contains(QStringLiteral("childCount")))
            state.insert(QStringLiteral("childCount"), childDepthIndex);
        const auto uniquePrefix = QStringLiteral("avm1.clip.") +
                                  (uniquePath.isEmpty() ? path + QLatin1Char('#') + depthField
                                                        : uniquePath) + QLatin1Char('.');
        insertInstanceScalars(uniquePrefix, state, key);
        result.insert(uniquePrefix + QStringLiteral("depth"), depthField.toDouble());
        if (collapsedWinner.value(path) == key) {
            const auto scalarPrefix = QStringLiteral("avm1.clip.") +
                                      (path.isEmpty() ? key : path) + QLatin1Char('.');
            insertInstanceScalars(scalarPrefix, state, key);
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
    std::function<void(const AvmObjectPtr &, const QString &, const QString &, unsigned, bool)>
        emitRuntimeTree;
    const auto stampRuntimeChildSurface = [&childTimelineDepth, &childrenInRenderOrder](
                                             const AvmObjectPtr &object, QJsonObject state) {
        for (int index = 0; index < 16; ++index) {
            state.remove(QStringLiteral("childAt%1").arg(index));
            state.remove(QStringLiteral("childDepthAt%1").arg(index));
        }
        int placed = 0;
        for (const auto &child : childrenInRenderOrder(object)) {
            if (placed < 16)
                state.insert(QStringLiteral("childAt%1").arg(placed),
                             std::clamp(avmNumber(child->get("characterId")), 0., 65535.));
            if (placed < 16)
                state.insert(QStringLiteral("childDepthAt%1").arg(placed),
                             childTimelineDepth(child));
            ++placed;
        }
        state.insert(QStringLiteral("childCount"), placed);
        return state;
    };
    emitRuntimeTree = [&](const AvmObjectPtr &parent, const QString &uniquePath,
                          const QString &path, unsigned level, bool inRuntimeSubtree) {
        if (!parent || level >= 12)
            return;
        for (size_t i = 0; i < parent->childCount(); ++i) {
            const auto child = parent->childAt(i);
            if (!child)
                continue;
            const auto runtime = avmTruthy(child->get(QStringLiteral("__runtimeCreatedDisplayObject")));
            const auto name = avmString(child->get(QStringLiteral("name")));
            const bool trackRuntimeSubtree = inRuntimeSubtree || runtime;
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
            // one (SnakeMania's `body1` sits under the placed `snake#1`). Within
            // that subtree, publish the same live child-list scalars Ruffle emits
            // for every MovieClip, including authored descendants that are not
            // runtime-created objects themselves.
            const auto storedUnique = avmString(child->get(QStringLiteral("__timelineUniquePath")));
            const auto storedPath = avmString(child->get(QStringLiteral("__timelineTargetPath")));
            const auto resolvedUnique = storedUnique.isEmpty() ? childUniquePath : storedUnique;
            const auto resolvedPath = storedPath.isEmpty() ? childPath : storedPath;
            if (trackRuntimeSubtree) {
                const auto childState = stampRuntimeChildSurface(
                    child, child->debugScalarState(256));
                const auto insertChildList = [&result, &childState](const QString &prefix) {
                    for (int childIndex = 0; childIndex < 16; ++childIndex) {
                        const auto field = QStringLiteral("childAt%1").arg(childIndex);
                        if (childState.contains(field))
                            result.insert(prefix + field, childState.value(field));
                        const auto depthField = QStringLiteral("childDepthAt%1").arg(childIndex);
                        if (childState.contains(depthField))
                            result.insert(prefix + depthField, childState.value(depthField));
                    }
                    if (childState.contains(QStringLiteral("childCount")))
                        result.insert(prefix + QStringLiteral("childCount"),
                                      childState.value(QStringLiteral("childCount")));
                };
                insertChildList(QStringLiteral("avm1.clip.") + resolvedUnique +
                                QLatin1Char('.'));
                if (!resolvedPath.isEmpty())
                    insertChildList(QStringLiteral("avm1.clip.") + resolvedPath +
                                    QLatin1Char('.'));
            }
            if (!runtime) {
                emitRuntimeTree(child, resolvedUnique, resolvedPath, level + 1,
                                trackRuntimeSubtree);
                continue;
            }
            const auto state = stampRuntimeChildSurface(
                child, child->debugScalarState(256));
            const auto uniquePrefix = QStringLiteral("avm1.clip.") + childUniquePath + QLatin1Char('.');
            insertInstanceScalars(uniquePrefix, state, childUniquePath);
            result.insert(uniquePrefix + QStringLiteral("depth"), depthValue);
            if (!childPath.isEmpty()) {
                const auto collapsedPrefix = QStringLiteral("avm1.clip.") + childPath + QLatin1Char('.');
                insertInstanceScalars(collapsedPrefix, state, childUniquePath);
                result.insert(collapsedPrefix + QStringLiteral("depth"), depthValue);
            }
            emitRuntimeTree(child, childUniquePath, childPath, level + 1,
                            trackRuntimeSubtree);
        }
    };
    if (avm1Root)
        emitRuntimeTree(avm1Root, QStringLiteral("_root"), QStringLiteral("_root"), 0,
                        false);
    if (movie) {
        result.insert(QStringLiteral("avm1.player.quality_samples"), movie->stageQuality->samples());
        result.insert(QStringLiteral("avm1.player.quality_linear"),
                      movie->stageQuality->linear() ? 1. : 0.);
    }
    if (movie && movie->swf.fps > 0.)
        result.insert(QStringLiteral("avm1.player.frame_rate"), double(movie->swf.fps));
    result.insert(QStringLiteral("avm1.player.frames_advanced_total"),
                  double(simulationFrameSequence));
    result.insert(QStringLiteral("avm1.player.rng_draw_count"),
                  double(avm1RandomDrawCount));
    result.insert(QStringLiteral("avm1.player.rng_seed"), double(avm1RandomSeed));
    if (avm1RandomDrawCount > 0)
        result.insert(QStringLiteral("avm1.player.rng_state"), double(avm1RandomState));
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
} // namespace nsr
