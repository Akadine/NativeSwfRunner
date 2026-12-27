#include "movie.h"
#include "filter.h"
#include "logger.h"
#include <QBuffer>
#include <QCryptographicHash>
#include <QFile>
#include <QFileInfo>
#include <QFontMetricsF>
#include <QImageReader>
#include <QFont>
#include <QPainterPathStroker>
#include <QLinearGradient>
#include <QRadialGradient>
#include <algorithm>
#include <bit>
#include <cmath>
#include <deque>
#include <functional>
#include <limits>
#include <mutex>
#include "movie_decode.h"
namespace nsr {

/**
 * Consume one SWF SOUNDINFO record and validate every conditional field
 * against the enclosing tag's already bounded payload.
 */

uint16_t Movie::buttonStateCharacter(uint16_t buttonId, uint8_t stateMask) const {
    const auto records = buttonRecords.value(buttonId);
    if (records.isEmpty())
        return 0;
    for (const auto &record : records)
        if ((record.stateFlags & stateMask) && record.characterId)
            return record.characterId;
    if (stateMask != 1)
        for (const auto &record : records)
            if ((record.stateFlags & 1u) && record.characterId)
                return record.characterId;
    return records.front().characterId;
}

uint16_t Movie::buttonHitCharacter(uint16_t buttonId) const {
    const auto records = buttonRecords.value(buttonId);
    for (const auto &record : records)
        if ((record.stateFlags & 8u) && record.characterId)
            return record.characterId;
    return 0;
}

void Movie::setButtonVisualState(uint16_t buttonId, uint8_t stateMask) const {
    if (!buttonAssets.contains(buttonId))
        return;
    if (!(stateMask & 0x07u))
        stateMask = 1;
    stateMask &= 0x07u;
    const auto previousState = buttonVisualStates.value(buttonId, 1);
    if (previousState != stateMask) {
        if (stateMask == 1)
            buttonVisualFrameTicks.remove(buttonId);
        else
            buttonVisualFrameTicks.insert(buttonId, 0);
    }
    buttonVisualStates.insert(buttonId, stateMask);
    invalidatePlacementCache();
}

void Movie::setButtonInstanceVisualState(const QString &instanceKey, uint16_t buttonId,
                                         uint8_t stateMask) const {
    if (instanceKey.isEmpty() || !buttonAssets.contains(buttonId))
        return;
    if (!(stateMask & 0x07u))
        stateMask = 1;
    stateMask &= 0x07u;
    const auto previousState = buttonInstanceVisualStates.value(instanceKey, 1);
    if (previousState != stateMask) {
        if (stateMask == 1)
            buttonInstanceVisualFrameTicks.remove(instanceKey);
        else
            buttonInstanceVisualFrameTicks.insert(instanceKey, 0);
    }
    buttonInstanceVisualStates.insert(instanceKey, stateMask);
    invalidatePlacementCache();
}

void Movie::setAllButtonVisualStates(uint8_t stateMask) const {
    buttonInstanceVisualStates.clear();
    buttonInstanceVisualFrameTicks.clear();
    for (const auto buttonId : buttonAssets)
        setButtonVisualState(buttonId, stateMask);
}

void Movie::advanceButtonVisualStates() const {
    for (auto it = buttonVisualFrameTicks.begin(); it != buttonVisualFrameTicks.end(); ++it)
        if (it.value() < std::numeric_limits<uint64_t>::max())
            ++it.value();
    for (auto it = buttonInstanceVisualFrameTicks.begin();
         it != buttonInstanceVisualFrameTicks.end(); ++it)
        if (it.value() < std::numeric_limits<uint64_t>::max())
            ++it.value();
}

std::optional<QPointF> Movie::viewportPointToStage(QPointF point, QSize size) const {
    const QRectF bounds(swf.x, swf.y, swf.width, swf.height);
    if (size.width() < 1 || size.height() < 1 || bounds.isEmpty() ||
        !std::isfinite(point.x()) || !std::isfinite(point.y()))
        return std::nullopt;
    const auto scale = std::min(size.width() / bounds.width(), size.height() / bounds.height());
    if (!std::isfinite(scale) || scale <= 0.)
        return std::nullopt;
    QTransform view;
    view.translate((size.width() - bounds.width() * scale) / 2.,
                   (size.height() - bounds.height() * scale) / 2.);
    view.scale(scale, scale);
    view.translate(-bounds.left(), -bounds.top());
    bool valid = false;
    const auto stagePoint = view.inverted(&valid).map(point);
    return valid ? std::optional<QPointF>(stagePoint) : std::nullopt;
}

uint16_t Movie::buttonAtPoint(
    uint64_t tick, QPointF point, QSize size,
    const QHash<QString, TimelineRenderOverride> *frameOverrides, bool traceInput,
    QString *parentInstancePath, QString *buttonInstanceKey,
    const QVector<RuntimeRenderItem> &runtimeItems) const {
    if (timeline.frames.empty())
        return 0;
    const auto localPoint = viewportPointToStage(point, size);
    if (!localPoint)
        return 0;
    std::function<uint16_t(const Timeline &, uint64_t, QPointF, unsigned, const QTransform &,
                           const QString &)> hit =
        [&](const Timeline &timeline, uint64_t frameTick, QPointF query, unsigned depth,
            const QTransform &world, const QString &instancePath) {
            if (depth > 32 || timeline.frames.empty())
                return uint16_t(0);
            auto frameIndex = size_t(frameTick % timeline.frames.size());
            // Some producers emit an empty first root frame and place the
            // interactive content on the first populated frame. Root AVM2
            // binding already follows that convention; button hit testing
            // must use the same frame or clicks can never reach the menu.
            if (depth == 0 && actionScript3 &&
                timeline.frames[frameIndex].isEmpty()) {
                const auto populated = std::find_if(
                    timeline.frames.cbegin(), timeline.frames.cend(),
                    [](const auto &placements) { return !placements.isEmpty(); });
                if (populated != timeline.frames.cend())
                    frameIndex = size_t(std::distance(timeline.frames.cbegin(), populated));
            }
            const auto &frame = timeline.frames[frameIndex];
            if (traceInput && depth <= 8) {
                QStringList placementIds;
                for (auto it = frame.cbegin(); it != frame.cend() && placementIds.size() < 32; ++it)
                    placementIds << (QString::number(it.key()) + QStringLiteral("->") +
                                     QString::number(it->id) +
                                     (buttonAssets.contains(it->id) ? QStringLiteral("[button]")
                                                                     : QString()) +
                                     (it->visible ? QStringLiteral("[visible]")
                                                  : QStringLiteral("[hidden]")));
                Logger::global().scoped("movie.button").debug(
                    "timeline depth=" + std::to_string(depth) +
                    " path=" + instancePath.toStdString() +
                    " frame=" + std::to_string(frameIndex) +
                    " placements=" + placementIds.join(',').toStdString());
            }
            for (auto it = frame.cend(); it != frame.cbegin();) {
                --it;
                const auto instanceKey = timelineInstanceKey(instancePath, it.key(), it.value());
                const auto overrideIt = frameOverrides
                                            ? frameOverrides->constFind(instanceKey)
                                            : QHash<QString, TimelineRenderOverride>::const_iterator{};
                const bool hasOverride = frameOverrides && overrideIt != frameOverrides->cend();
                if (!it->visible || (hasOverride && overrideIt->visible &&
                                     !*overrideIt->visible))
                    continue;
                const auto &placementMatrix = hasOverride && overrideIt->matrix
                                                  ? *overrideIt->matrix
                                                  : it->matrix;
                const auto childTick = hasOverride && overrideIt->frame
                                           ? *overrideIt->frame
                                           : frameTick >= it->birth ? frameTick - it->birth : 0;
            if (it->id == 71 &&
                (it->instanceName.startsWith(QStringLiteral("hase_")) ||
                 instancePath.contains(QStringLiteral("hase_"))) &&
                NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE_RABBIT")) {
                Logger::global().scoped("movie.rabbit").debug(
                    "timeline=" +
                    instancePath.toStdString() + " depth=" + std::to_string(it.key()) +
                    " instance=" + it->instanceName.toStdString() +
                    " tick=" + std::to_string(childTick) +
                    " frameCount=" + std::to_string(sprites.contains(it->id)
                        ? sprites.value(it->id).frames.size() : size_t(0)) +
                    " local=" + std::to_string(placementMatrix.dx()) + "," +
                    std::to_string(placementMatrix.dy()) +
                    " bounds=" + std::to_string(characterBounds(it->id, childTick).width()) +
                    "x" + std::to_string(characterBounds(it->id, childTick).height()));
            }
                if (buttonAssets.contains(it->id)) {
                    const auto records = buttonRecords.value(it->id);
                    bool hasHitState = false;
                    for (const auto &hitRecord : records) {
                        if (!(hitRecord.stateFlags & 8u) || !hitRecord.characterId)
                            continue;
                        hasHitState = true;
                        const auto localBounds = characterBounds(hitRecord.characterId);
                        if (localBounds.isEmpty()) {
                            if (traceInput)
                                Logger::global().scoped("movie.button").debug(
                                    "hit state has empty bounds button=" +
                                    std::to_string(it->id) + " character=" +
                                    std::to_string(hitRecord.characterId));
                            continue;
                        }
                        const auto hitBounds = placementMatrix.mapRect(
                            hitRecord.matrix.mapRect(localBounds));
                        if (traceInput) {
                            const auto globalBounds = world.mapRect(hitBounds);
                            const QRectF stageBounds(swf.x, swf.y, swf.width, swf.height);
                            Logger::global().scoped("movie.button").debug(
                                "hit probe button=" + std::to_string(it->id) +
                                " character=" + std::to_string(hitRecord.characterId) + " bounds=" +
                                std::to_string(hitBounds.x()) + "," + std::to_string(hitBounds.y()) +
                                "," + std::to_string(hitBounds.width()) + "," +
                                std::to_string(hitBounds.height()) + " global=" +
                                std::to_string(globalBounds.x()) + "," +
                                std::to_string(globalBounds.y()) + "," +
                                std::to_string(globalBounds.width()) + "," +
                                std::to_string(globalBounds.height()) +
                                " offstage=" + std::to_string(stageBounds.intersects(globalBounds) ? 0 : 1));
                        }
                        bool placementInvertible = false;
                        bool recordInvertible = false;
                        const auto placementPoint = placementMatrix.inverted(&placementInvertible)
                                                        .map(query);
                        const auto characterPoint = hitRecord.matrix
                                                        .inverted(&recordInvertible)
                                                        .map(placementPoint);
                        if (placementInvertible && recordInvertible &&
                            hitBounds.contains(query) &&
                            characterContains(hitRecord.characterId, 0, characterPoint)) {
                            if (parentInstancePath)
                                *parentInstancePath = instancePath;
                            if (buttonInstanceKey)
                                *buttonInstanceKey = instanceKey;
                            return it->id;
                        }
                    }
                    if (!hasHitState && traceInput) {
                        Logger::global().scoped("movie.button").debug(
                            "button has no hit state button=" + std::to_string(it->id) +
                            " records=" + std::to_string(records.size()));
                    }
                }
                const auto sprite = sprites.constFind(it->id);
                if (sprite == sprites.cend())
                    continue;
                bool invertible = false;
                const auto childQuery = placementMatrix.inverted(&invertible).map(query);
                if (!invertible)
                    continue;
                if (const auto nested = hit(*sprite, childTick, childQuery, depth + 1,
                                            world * placementMatrix, instanceKey))
                    return nested;
            }
            return uint16_t(0);
        };
    // Runtime sprites are painted over the authored timeline. Traverse them
    // front to back using the same matrix and child override path as drawing.
    for (auto it = runtimeItems.crbegin(); it != runtimeItems.crend(); ++it) {
        const auto sprite = sprites.constFind(it->characterId);
        if (sprite == sprites.cend())
            continue;
        bool valid = false;
        const auto query = it->matrix.inverted(&valid).map(*localPoint);
        if (valid) {
            if (const auto button = hit(*sprite, it->frame, query, 1, it->matrix, it->renderPath))
                return button;
        }
    }
    return hit(timeline, tick, *localPoint, 0, QTransform(), QStringLiteral("root"));
}

uint16_t Movie::buttonForKeyPress(
    uint64_t tick, int keyCode,
    const QHash<QString, TimelineRenderOverride> *frameOverrides,
    QString *parentInstancePath,
    const QVector<RuntimeRenderItem> &runtimeItems) const {
    if (keyCode < 0 || timeline.frames.empty())
        return 0;
    // The reference walks the display list inside-out for a keyPress: a container
    // filters the event for itself, then lets its children answer in render-list
    // order (ascending depth, the opposite of a mouse event) before handling it
    // itself, and the first instance that handles it stops the walk.
    std::function<uint16_t(const Timeline &, uint64_t, unsigned, const QString &)> answer =
        [&](const Timeline &current, uint64_t frameTick, unsigned depth,
            const QString &instancePath) {
            if (depth > 32 || current.frames.empty())
                return uint16_t(0);
            const auto &frame = current.frames[size_t(frameTick % current.frames.size())];
            struct ChildCandidate {
                uint16_t depth = 0;
                const Placement *placement = nullptr;
                const RuntimeRenderItem *runtime = nullptr;
            };
            QVector<ChildCandidate> children;
            QVector<uint16_t> runtimeDepths;
            for (const auto &runtime : runtimeItems) {
                if (runtime.parentPath != instancePath)
                    continue;
                runtimeDepths.push_back(runtime.timelineDepth);
                children.push_back({runtime.timelineDepth, nullptr, &runtime});
            }
            for (auto it = frame.cbegin(); it != frame.cend(); ++it) {
                // CloneSprite replaces any occupant of its requested depth.
                if (runtimeDepths.contains(it.key()))
                    continue;
                children.push_back({it.key(), &it.value(), nullptr});
            }
            std::stable_sort(children.begin(), children.end(),
                             [](const auto &left, const auto &right) {
                                 return left.depth < right.depth;
                             });
            for (const auto &child : children) {
                if (child.runtime) {
                    const auto sprite = sprites.constFind(child.runtime->characterId);
                    if (sprite != sprites.cend())
                        if (const auto nested = answer(
                                *sprite, child.runtime->frame, depth + 1,
                                child.runtime->renderPath))
                            return nested;
                    continue;
                }
                const auto &placement = *child.placement;
                const auto instanceKey = timelineInstanceKey(
                    instancePath, child.depth, placement);
                const auto overrideIt = frameOverrides
                                            ? frameOverrides->constFind(instanceKey)
                                            : QHash<QString, TimelineRenderOverride>::const_iterator{};
                const bool hasOverride = frameOverrides && overrideIt != frameOverrides->cend();
                // An invisible instance filters every button event out of itself and
                // its subtree, so a keyPress never reaches content hidden above it.
                if (!placement.visible || (hasOverride && overrideIt->visible &&
                                           !*overrideIt->visible))
                    continue;
                const auto childTick = hasOverride && overrideIt->frame
                                           ? *overrideIt->frame
                                           : frameTick >= placement.birth
                                                 ? frameTick - placement.birth
                                                 : 0;
                const auto sprite = sprites.constFind(placement.id);
                if (sprite != sprites.cend()) {
                    if (const auto nested = answer(*sprite, childTick, depth + 1, instanceKey))
                        return nested;
                }
                if (!buttonAssets.contains(placement.id))
                    continue;
                // A keyPress condition carries the trapped code in the condition's
                // key bits, so the handler for this press is the one whose code
                // matches; the transition bits never gate a keyPress.
                for (const auto &set : buttonActionSets.value(placement.id))
                    if (set.keyCode == keyCode) {
                        if (parentInstancePath)
                            *parentInstancePath = instancePath;
                        return placement.id;
                    }
            }
            return uint16_t(0);
        };
    // CloneSprite instances participate at their requested depth alongside
    // authored placements, with cloned actions targeting the runtime clip.
    return answer(timeline, tick, 0, QStringLiteral("root"));
}

QVector<ClipActionSet> Movie::clipActionsAtPoint(uint64_t tick, QPointF point,
                                                 QSize size,
                                                 const QHash<QString, TimelineRenderOverride> *frameOverrides,
                                                 QString *hoveredInstanceKey) const {
    if (timeline.frames.empty())
        return {};
    const auto localPoint = viewportPointToStage(point, size);
    if (!localPoint)
        return {};

    // A pointer edge answers inside-out and keeps bubbling outward. The
    // reference fires a propagating mouse event at the stage and lets each
    // container walk its children in reverse depth order before handling
    // itself, and an AVM1 MovieClip's own clip-action dispatch reports the
    // event unhandled so handling by the pointer-most clip never cancels the
    // ancestor leg of the same input (the reference returns Handled only for
    // KeyPress). leo56's nested room clips and Squirrel1's GO! listener both
    // depend on that ancestor leg, while each placement still answers at most
    // once per edge here, which is what stops one object consuming the same
    // input twice.
    QVector<ClipActionSet> chain;
    std::function<bool(const Timeline &, uint64_t, QPointF, unsigned, const QString &)> answer =
        [&](const Timeline &current, uint64_t frameTick, QPointF query, unsigned depth,
            const QString &instancePath) {
            if (depth > 32 || current.frames.empty())
                return false;
            auto frameIndex = size_t(frameTick % current.frames.size());
            if (depth == 0 && current.frames[frameIndex].isEmpty()) {
                const auto populated = std::find_if(
                    current.frames.cbegin(), current.frames.cend(),
                    [](const auto &placements) { return !placements.isEmpty(); });
                if (populated != current.frames.cend())
                    frameIndex = size_t(std::distance(current.frames.cbegin(), populated));
            }
            const auto &frame = current.frames[frameIndex];
            auto it = frame.cend();
            while (it != frame.cbegin()) {
                --it;
                const auto &placement = it.value();
                if (!placement.visible || !placement.id)
                    continue;
                // A bound placement overrides the authored matrix the way the render
                // pass does, so a `startDrag` move stays under the pointer.
                const auto instanceKey = timelineInstanceKey(instancePath, it.key(), placement);
                const auto overrideIt = frameOverrides
                                            ? frameOverrides->constFind(instanceKey)
                                            : QHash<QString, TimelineRenderOverride>::const_iterator{};
                const bool hasOverride = frameOverrides && overrideIt != frameOverrides->cend();
                if (hasOverride && overrideIt->visible && !*overrideIt->visible)
                    continue;
                const auto placementMatrix = hasOverride && overrideIt->matrix
                                                 ? *overrideIt->matrix
                                                 : placement.matrix;
                bool invertible = false;
                const auto childQuery = placementMatrix.inverted(&invertible).map(query);
                if (!invertible)
                    continue;
                const auto age = hasOverride && overrideIt->frame
                                     ? *overrideIt->frame
                                     : frameTick >= placement.birth ? frameTick - placement.birth : 0;
                bool answered = false;
                if (buttonAssets.contains(placement.id)) {
                    // A Button2 is hit-tested from its HitState records, not
                    // from the button character's ordinary bounds. Count that
                    // nested hit as an answer so MovieClip ClipActions on its
                    // ancestors receive the same bubbling pointer event.
                    for (const auto &hitRecord : buttonRecords.value(placement.id)) {
                        if (!(hitRecord.stateFlags & 8u) || !hitRecord.characterId)
                            continue;
                        const auto localBounds = characterBounds(hitRecord.characterId);
                        if (localBounds.isEmpty())
                            continue;
                        const auto hitBounds = placementMatrix.mapRect(
                            hitRecord.matrix.mapRect(localBounds));
                        bool recordInvertible = false;
                        const auto characterPoint = hitRecord.matrix
                                                        .inverted(&recordInvertible)
                                                        .map(childQuery);
                        if (recordInvertible && hitBounds.contains(query) &&
                            characterContains(hitRecord.characterId, 0, characterPoint)) {
                            answered = true;
                            break;
                        }
                    }
                } else if (const auto sprite = sprites.constFind(placement.id);
                           sprite != sprites.cend()) {
                    answered = answer(*sprite, age, childQuery, depth + 1, instanceKey);
                }
                if (!answered && !placement.clipActions.isEmpty() &&
                    characterContains(placement.id, age, childQuery))
                    answered = true;
                if (answered && !placement.clipActions.isEmpty()) {
                    // The deepest placement that still contains the point is the hover
                    // target; a deeper answer already wrote its own, deeper key.
                    if (hoveredInstanceKey && hoveredInstanceKey->isEmpty())
                        *hoveredInstanceKey = instanceKey;
                    chain += placement.clipActions;
                }
                if (!answered)
                    continue;
                return true;
            }
            return false;
        };
    answer(timeline, tick, *localPoint, 0, QStringLiteral("root"));
    return chain;
}

QString Movie::displayTargetInstanceKeyAtStagePoint(
    uint64_t tick, QPointF point,
    const QHash<QString, TimelineRenderOverride> *frameOverrides,
    const QString &ignoredInstanceKey,
    const QVector<RuntimeRenderItem> &runtimeItems) const {
    if (timeline.frames.empty() || !std::isfinite(point.x()) || !std::isfinite(point.y()))
        return {};
    const auto isIgnored = [&ignoredInstanceKey](const QString &instanceKey) {
        return !ignoredInstanceKey.isEmpty() &&
               (instanceKey == ignoredInstanceKey ||
                instanceKey.startsWith(ignoredInstanceKey + QLatin1Char('/')));
    };
    std::function<QString(const Timeline &, uint64_t, QPointF, unsigned, const QString &)> hit;
    hit = [&](const Timeline &current, uint64_t frameTick, QPointF query, unsigned depth,
              const QString &instancePath) -> QString {
        if (depth > 32 || current.frames.empty())
            return {};
        auto frameIndex = size_t(frameTick % current.frames.size());
        if (depth == 0 && current.frames[frameIndex].isEmpty()) {
            const auto populated = std::find_if(
                current.frames.cbegin(), current.frames.cend(),
                [](const Frame &candidate) { return !candidate.isEmpty(); });
            if (populated != current.frames.cend())
                frameIndex = size_t(std::distance(current.frames.cbegin(), populated));
        }
        const auto &frame = current.frames[frameIndex];
        auto it = frame.cend();
        while (it != frame.cbegin()) {
            --it;
            const auto &placement = it.value();
            if (!placement.visible || !placement.id)
                continue;
            const auto instanceKey = timelineInstanceKey(instancePath, it.key(), placement);
            if (isIgnored(instanceKey))
                continue;
            const auto overrideIt = frameOverrides
                                        ? frameOverrides->constFind(instanceKey)
                                        : QHash<QString, TimelineRenderOverride>::const_iterator{};
            const bool hasOverride = frameOverrides && overrideIt != frameOverrides->cend();
            if (hasOverride && overrideIt->visible && !*overrideIt->visible)
                continue;
            const auto placementMatrix = hasOverride && overrideIt->matrix
                                             ? *overrideIt->matrix
                                             : placement.matrix;
            bool invertible = false;
            const auto childQuery = placementMatrix.inverted(&invertible).map(query);
            if (!invertible)
                continue;
            const auto childTick = hasOverride && overrideIt->frame
                                       ? *overrideIt->frame
                                       : frameTick >= placement.birth
                                             ? frameTick - placement.birth
                                             : 0;
            if (buttonAssets.contains(placement.id)) {
                bool placementInvertible = false;
                const auto placementPoint = placementMatrix.inverted(&placementInvertible)
                                                .map(query);
                if (placementInvertible) {
                    for (const auto &record : buttonRecords.value(placement.id)) {
                        if (!(record.stateFlags & 8u) || !record.characterId)
                            continue;
                        const auto localBounds = characterBounds(record.characterId);
                        if (localBounds.isEmpty())
                            continue;
                        const auto hitBounds = placementMatrix.mapRect(
                            record.matrix.mapRect(localBounds));
                        bool recordInvertible = false;
                        const auto characterPoint = record.matrix.inverted(&recordInvertible)
                                                        .map(placementPoint);
                        if (recordInvertible && hitBounds.contains(query) &&
                            characterContains(record.characterId, 0, characterPoint))
                            return instanceKey;
                    }
                }
                continue;
            }

            if (const auto sprite = sprites.constFind(placement.id);
                sprite != sprites.cend()) {
                const auto nested = hit(*sprite, childTick, childQuery, depth + 1,
                                        instanceKey);
                if (!nested.isEmpty())
                    return nested;
                continue;
            }
            if (!characterContains(placement.id, childTick, childQuery))
                continue;
            if (!placement.clipActions.isEmpty() ||
                editableTextBounds.contains(placement.id))
                return instanceKey;
            return instancePath;
        }
        return {};
    };

    for (auto it = runtimeItems.crbegin(); it != runtimeItems.crend(); ++it) {
        if (isIgnored(it->renderPath))
            continue;
        const auto sprite = sprites.constFind(it->characterId);
        if (sprite == sprites.cend())
            continue;
        bool invertible = false;
        const auto query = it->matrix.inverted(&invertible).map(point);
        if (!invertible)
            continue;
        const auto target = hit(*sprite, it->frame, query, 1, it->renderPath);
        if (!target.isEmpty())
            return target;
    }
    return hit(timeline, tick, point, 0, QStringLiteral("root"));
}

QRectF Movie::characterBounds(uint16_t id, uint64_t tick,
                              const QString &instancePath) const {
    const bool cacheable = sprites.contains(id) || buttonRecords.contains(id);
    QString cacheKey;
    if (cacheable) {
        cacheKey = QString::number(id) + QLatin1Char(':') + QString::number(tick) +
                   QLatin1Char(':') + instancePath;
        if (const auto cached = characterBoundsCache.constFind(cacheKey);
            cached != characterBoundsCache.cend())
            return cached.value();
    }
    std::function<QRectF(uint16_t, uint64_t, unsigned, const QString &)> boundsFor =
        [&](uint16_t character, uint64_t frameTick, unsigned depth,
            const QString &placementPath) -> QRectF {
        if (!character || depth > 32)
            return {};
        // Map a child rect through a placement matrix the way the reference unions
        // bounds: corners quantized to the integer-Twips grid, the combined f32
        // product rounded ties-to-even (`round_to_i32`), the Twips translation added
        // after (cf20 pins the pair).
        const auto mapThrough = [](const QTransform &matrix, const QRectF &child) {
            const float rawA = float(std::llround(matrix.m11() * 65536.)) / 65536.f;
            const float rawB = float(std::llround(matrix.m12() * 65536.)) / 65536.f;
            const float rawC = float(std::llround(matrix.m21() * 65536.)) / 65536.f;
            const float rawD = float(std::llround(matrix.m22() * 65536.)) / 65536.f;
            const qint64 rawTx = std::llround(matrix.dx() * 20.);
            const qint64 rawTy = std::llround(matrix.dy() * 20.);
            const qint64 cornerX[4] = {std::llround(child.x() * 20.),
                                       std::llround((child.x() + child.width()) * 20.),
                                       std::llround(child.x() * 20.),
                                       std::llround((child.x() + child.width()) * 20.)};
            const qint64 cornerY[4] = {std::llround(child.y() * 20.),
                                       std::llround(child.y() * 20.),
                                       std::llround((child.y() + child.height()) * 20.),
                                       std::llround((child.y() + child.height()) * 20.)};
            qint64 minX = 0;
            qint64 minY = 0;
            qint64 maxX = 0;
            qint64 maxY = 0;
            for (int corner = 0; corner < 4; ++corner) {
                const auto mappedX = qint64(std::nearbyint(rawA * float(cornerX[corner])
                                                          + rawC * float(cornerY[corner])))
                                     + rawTx;
                const auto mappedY = qint64(std::nearbyint(rawB * float(cornerX[corner])
                                                          + rawD * float(cornerY[corner])))
                                     + rawTy;
                if (corner == 0) {
                    minX = maxX = mappedX;
                    minY = maxY = mappedY;
                } else {
                    minX = std::min(minX, mappedX);
                    maxX = std::max(maxX, mappedX);
                    minY = std::min(minY, mappedY);
                    maxY = std::max(maxY, mappedY);
                }
            }
            return QRectF(minX / 20., minY / 20., (maxX - minX) / 20., (maxY - minY) / 20.);
        };
        if (const auto shape = shapes.constFind(character); shape != shapes.cend())
            return shape->bounds;
        // A DefineMorphShape answers the START shape's declared bounds: the
        // reference's `self_bounds` for a morph picks `shared.start.shape_bounds`
        // for BoundsMode::Script (getBounds/hitTestObject) and only interpolates
        // for BoundsMode::Engine, so SnakeMania's shape-tweened `body` (sprite 31
        // places morph 28 at ratio 0.166674) still answers its authored 10x6.15
        // box rather than the empty rectangle it had before.
        if (const auto morph = morphBounds.constFind(character); morph != morphBounds.cend())
            return morph->first;
        if (const auto image = images.constFind(character); image != images.cend())
            return QRectF(0, 0, image->width(), image->height());
        if (const auto text = editableTextBounds.constFind(character);
            text != editableTextBounds.cend())
            return text.value();
        // A static DefineText answers with its authored bounding RECT, the same
        // box the reference folds as the text's engine self-bounds (leo56's
        // `t#2.@1` text 34 answers 41.2/31.9 through an identity placement).
        if (const auto text = staticTexts.constFind(character);
            text != staticTexts.cend())
            return text->bounds;
        // A button's engine bounds fold its CURRENT visual-state children through
        // the records' own matrices (the reference instantiates the button's
        // display children for the live ButtonState; the HIT_TEST fold feeds
        // `hit_bounds`/highlight only — d87 over-fired with that fold, and d98
        // over-fired with a state-independent visual fold: the reference answers
        // 0 for idle hit-only/Over-only buttons like `instance11#79`). leo56's
        // `t#2.@1` answers 41.2/31.9 because it is TEXT 34, not a button.
        if (const auto records = buttonRecords.constFind(character);
            records != buttonRecords.cend()) {
            const auto state = buttonInstanceVisualStates.value(
                placementPath, buttonVisualState(character));
            QRectF result;
            for (const auto &record : *records) {
                if (!(record.stateFlags & state) || (record.stateFlags & 8u) ||
                    !record.characterId)
                    continue;
                const auto child = boundsFor(record.characterId, 0, depth + 1,
                                             placementPath);
                if (child.isEmpty())
                    continue;
                const auto quantized = mapThrough(record.matrix, child);
                result = result.isEmpty() ? quantized : result.united(quantized);
            }
            return result;
        }
        const auto sprite = sprites.constFind(character);
        if (sprite == sprites.cend() || sprite->frames.empty())
            return {};
        const auto frame = size_t(frameTick % sprite->frames.size());
        QRectF result;
        for (auto it = sprite->frames[frame].cbegin();
             it != sprite->frames[frame].cend(); ++it) {
            const auto &placement = it.value();
            if (!placement.visible || !placement.id)
                continue;
            const auto childPath = timelineInstanceKey(placementPath, it.key(), placement);
            const auto child = boundsFor(placement.id,
                                         frameTick >= placement.birth ? frameTick - placement.birth : 0,
                                         depth + 1, childPath);
            if (child.isEmpty())
                continue;
            // The reference unions node bounds in integer Twips and maps each corner through
            // the render matrix, which rounds the COMBINED f32 product to Twips with the
            // IEEE ties-to-even rule (`round_to_i32`, Flash's own rounding) before adding the
            // Twips translation — not a per-product floor and not a ties-away round of the
            // double accumulation (leo56's `a.width` 57.95 px against the ties-away round's
            // 57.92687606811524 and the per-product floor's 57.9; cf20
            // `avm1-bounds-union-twip-quantization-demo.swf` pins the pair).
            result = result.isEmpty() ? mapThrough(placement.matrix, child)
                                      : result.united(mapThrough(placement.matrix, child));
        }
        return result;
    };
    const auto bounds = boundsFor(id, tick, 0, instancePath);
    if (cacheable) {
        constexpr qsizetype maxCachedCharacterBounds = 4096;
        if (characterBoundsCache.size() >= maxCachedCharacterBounds)
            characterBoundsCache.clear();
        characterBoundsCache.insert(std::move(cacheKey), bounds);
    }
    return bounds;
}

bool Movie::characterContains(uint16_t id, uint64_t tick, QPointF point,
                              unsigned recursion) const {
    if (!id || recursion > 32)
        return false;
    if (const auto shape = shapes.constFind(id); shape != shapes.cend()) {
        for (const auto &layer : shape->layers) {
            if (layer.stroke) {
                QPainterPathStroker stroker;
                stroker.setWidth(std::max(1., layer.pen.widthF()));
                if (stroker.createStroke(layer.path).contains(point))
                    return true;
            } else if (layer.path.contains(point)) {
                return true;
            }
        }
        return false;
    }
    if (const auto image = images.constFind(id); image != images.cend())
        return QRectF(0, 0, image->width(), image->height()).contains(point);
    if (const auto text = editableTextBounds.constFind(id);
        text != editableTextBounds.cend())
        return text.value().contains(point);
    const auto sprite = sprites.constFind(id);
    if (sprite == sprites.cend() || sprite->frames.empty())
        return characterBounds(id, tick).contains(point);
    const auto frame = size_t(tick % sprite->frames.size());
    const auto &placements = sprite->frames[frame];
    auto it = placements.cend();
    while (it != placements.cbegin()) {
        --it;
        const auto &placement = it.value();
        if (!placement.visible || !placement.id)
            continue;
        bool invertible = false;
        const auto childPoint = placement.matrix.inverted(&invertible).map(point);
        if (!invertible)
            continue;
        const auto age = tick >= placement.birth ? tick - placement.birth : 0;
        if (characterContains(placement.id, age, childPoint, recursion + 1))
            return true;
    }
    return false;
}

namespace {
const std::array<QString, 8> qualityNames{
    QStringLiteral("LOW"), QStringLiteral("MEDIUM"), QStringLiteral("HIGH"),
    QStringLiteral("BEST"), QStringLiteral("8X8"), QStringLiteral("8X8"),
    QStringLiteral("16X16"), QStringLiteral("16X16")};
}

std::optional<StageQuality::Mode> StageQuality::parse(const QString &value) {
    const auto upper = value.toUpper();
    if (upper == QStringLiteral("8X8LINEAR"))
        return High8x8Linear;
    if (upper == QStringLiteral("16X16LINEAR"))
        return High16x16Linear;
    if (upper == QStringLiteral("LOW"))
        return Low;
    if (upper == QStringLiteral("MEDIUM"))
        return Medium;
    if (upper == QStringLiteral("HIGH"))
        return High;
    if (upper == QStringLiteral("BEST"))
        return Best;
    if (upper == QStringLiteral("8X8"))
        return High8x8;
    if (upper == QStringLiteral("16X16"))
        return High16x16;
    return std::nullopt;
}

QString StageQuality::name() const { return qualityNames[mode]; }

QString StageQuality::token() const {
    switch (mode) {
    case Low: return QStringLiteral("low");
    case Medium: return QStringLiteral("medium");
    case High: return QStringLiteral("high");
    case Best: return QStringLiteral("best");
    case High8x8: return QStringLiteral("8x8");
    case High8x8Linear: return QStringLiteral("8x8linear");
    case High16x16: return QStringLiteral("16x16");
    case High16x16Linear: return QStringLiteral("16x16linear");
    }
    return QStringLiteral("high");
}

QString StageQuality::displayName() const {
    switch (mode) {
    case Low: return QStringLiteral("Low");
    case Medium: return QStringLiteral("Medium");
    case High: return QStringLiteral("High");
    case Best: return QStringLiteral("Best");
    case High8x8: return QStringLiteral("High (8x8)");
    case High8x8Linear: return QStringLiteral("High (8x8) Linear");
    case High16x16: return QStringLiteral("High (16x16)");
    case High16x16Linear: return QStringLiteral("High (16x16) Linear");
    }
    return QStringLiteral("High");
}

int StageQuality::samples() const {
    constexpr std::array<int, 8> counts{1, 2, 4, 4, 8, 8, 16, 16};
    return counts[mode];
}

std::unique_ptr<Movie> Movie::load(const QString &path) {
    auto logger = Logger::global().scoped("movie");
    logger.debug("loading " + path.toStdString());
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        fail(f.errorString());
    if (f.size() > 256 * 1024 * 1024)
        fail("SWF exceeds 256 MiB input limit");
    return loadBytes(f.readAll(), QFileInfo(path).absoluteFilePath());
}

std::unique_ptr<Movie> Movie::loadBytes(const QByteArray &bytes, QString virtualPath) {
    static std::mutex parseMutex;
    const std::lock_guard parseLock(parseMutex);
    auto logger = Logger::global().scoped("movie");
    if (bytes.size() > 256 * 1024 * 1024)
        fail("SWF exceeds 256 MiB input limit");
    auto movie = std::make_unique<Movie>();
    movie->path = std::move(virtualPath);
    movie->hash = QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex();
    movie->forcePointSampling = qEnvironmentVariableIsSet("NSR_DISABLE_ANTIALIASING");
    movie->swf = flashlite::Swf::parse(
        std::span(reinterpret_cast<const uint8_t *>(bytes.constData()), size_t(bytes.size())));
    auto &swf = movie->swf;
    Reader r(QByteArray(reinterpret_cast<const char *>(swf.body.data()), swf.body.size()));
    // The tag walk names every placement and script literal in the encoding the
    // header declares, so sub-readers inherit the version rather than re-deriving it.
    r.version = int(swf.version);
    r.rect();
    r.u16();
    r.u16();
    logger.debug("timeline tag stream starts at byte " + std::to_string(r.pos) +
                 " of " + std::to_string(r.data.size()));
    try {
        movie->timeline = movie->parseTags(r, 0);
    } catch (const std::exception &e) {
        // A few large archival exports contain a corrupt optional root tag
        // after substantial assets have already decoded. Preserve those
        // assets behind an empty timeline only for bounded large inputs;
        // compact malformed fixtures remain strict parse failures.
        if (swf.body.size() < kDegradedRecoveryBytes)
            throw;
        movie->warning(QString("Root timeline decode failed: %1").arg(e.what()));
        movie->timeline.frames.push_back({});
        Logger::global().scoped("movie.timeline").warn(
            "large movie root timeline recovery: " + std::string(e.what()));
    }
    movie->resolveStaticTextGlyphs();
    movie->validateReferences();
    // The reference never compares the header's frame count against the tag
    // stream: `determine_next_frame` (../RuffleTrace/core/src/display_object/
    // movie_clip.rs:1356-1374) decides the next playhead step from `frames_loaded
    // ()`, the decoded count, and its own comment says "There was really only one
    // frame, regardless of what the header declared". A producer whose header
    // over-counts the frames it actually emits therefore still plays, so this is
    // a diagnostic only: clearing `complete` here would reject a movie the
    // reference runs.
    if (movie->timeline.frames.size() != swf.frames)
        logger.warn("root frame count " + std::to_string(movie->timeline.frames.size()) +
                    " decoded from the tag stream, header declares " +
                    std::to_string(swf.frames));
    logger.info("loaded " + movie->summary().toStdString());
    return movie;
}
void Movie::validateReferences() {
    auto validate = [&](const Timeline &timeline) {
        for (auto &frame : timeline.frames)
            for (auto &p : frame) {
                if (!shapes.contains(p.id) && !images.contains(p.id) && !sprites.contains(p.id) &&
                    !placeholders.contains(p.id))
                    warning(QString("Unresolved display character %1").arg(p.id));
            }
    };
    validate(timeline);
    for (auto &t : sprites)
        validate(t);
    for (auto &shape : shapes)
        for (auto &layer : shape.layers)
            if (layer.fill.bitmap && !images.contains(layer.fill.bitmap))
                warning(QString("Unresolved bitmap %1").arg(layer.fill.bitmap));
    QSet<uint16_t> active, done;
    std::function<void(uint16_t, unsigned)> visit = [&](uint16_t id, unsigned depth) {
        if (active.contains(id) || depth > 64) {
            warning("Cyclic or excessively nested sprite graph");
            return;
        }
        if (done.contains(id) || !sprites.contains(id))
            return;
        active.insert(id);
        for (auto &frame : sprites[id].frames)
            for (auto &p : frame)
                visit(p.id, depth + 1);
        active.remove(id);
        done.insert(id);
    };
    for (auto id : sprites.keys())
        visit(id, 0);
}
} // namespace nsr
