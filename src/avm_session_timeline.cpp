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
#include <array>
#include <cmath>
#include <bit>
#include <chrono>
#include <functional>
#include <iterator>
#include <limits>
#include <numbers>
#include <optional>
#include <unordered_map>
#include <QJsonArray>
#include "avm_session_helpers.h"
namespace nsr {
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

/** Clear script-observed display overrides when a detached clip starts a new placement lifetime. */
static void resetFreshTimelineScriptOverrides(const AvmObjectPtr &node) {
    if (!node)
        return;
    for (const auto &property : {QStringLiteral("x"), QStringLiteral("y"),
                                 QStringLiteral("scaleX"), QStringLiteral("scaleY"),
                                 QStringLiteral("rotation"), QStringLiteral("visible"),
                                 QStringLiteral("alpha")}) {
        node->remove(QStringLiteral("__timelineChanged_") + property);
        node->remove(QStringLiteral("__timelineObserved_") + property);
    }
}

void AvmSession::queueAvm1TimelineStreamStopsSubtree(const AvmObjectPtr &target) {
    if (!target)
        return;
    // A removed clip takes its nested timeline streams off the stage too; queue
    // those stops before unplacing the subtree so no detached stream stays live.
    std::vector<AvmObjectPtr> pending{target};
    QSet<const AvmObject *> visited;
    while (!pending.empty()) {
        auto clip = std::move(pending.back());
        pending.pop_back();
        if (!clip || visited.contains(clip.get()))
            continue;
        visited.insert(clip.get());
        queueAvm1TimelineStreamStops(clip);
        for (size_t i = 0; i < clip->childCount(); ++i)
            if (auto child = clip->childAt(i))
                pending.push_back(std::move(child));
    }
}

static void resetRemovedTimelineInstanceNames(const AvmObjectPtr &node) {
    if (!node)
        return;
    std::vector<AvmObjectPtr> removedSubtree{node};
    while (!removedSubtree.empty()) {
        const auto current = removedSubtree.back();
        removedSubtree.pop_back();
        for (size_t i = 0; i < current->childCount() && removedSubtree.size() < 4096; ++i) {
            const auto child = current->childAt(i);
            if (child)
                removedSubtree.push_back(child);
        }
        if (!current->contains("__timelineOwner") ||
            avmTruthy(current->get("__timelineDynamicClone")) ||
            current->contains(QStringLiteral("__timelineButtonStateDepth")) ||
            !avmString(current->get("__timelineInstanceName")).isEmpty())
            continue;
        const auto oldHandle = avmString(current->get("__timelineInstanceHandle"));
        if (oldHandle.isEmpty())
            continue;
        // An authored RemoveObject ends this placement lifetime. Remove the old
        // generated alias before the next placement takes a new player-wide name;
        // transient unplaces deliberately keep their existing handle.
        const auto boundName = avmString(current->get("__timelineBoundName"));
        const auto aliasName = boundName.isEmpty() ? oldHandle : boundName;
        const auto parentValue = current->get("parent");
        if (const auto parent = std::get_if<AvmObjectPtr>(&parentValue);
            parent && *parent && !aliasName.isEmpty()) {
            const auto alias = (*parent)->get(aliasName);
            if (const auto bound = std::get_if<AvmObjectPtr>(&alias);
                bound && *bound == current)
                (*parent)->remove(aliasName);
        }
        const auto currentName = avmString(current->get("name"));
        if (currentName == oldHandle || (!boundName.isEmpty() && currentName == boundName))
            current->set("name", QString());
        current->remove("__timelineBoundName");
        current->set("__timelineInstanceHandle", QString());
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
    resetRemovedTimelineInstanceNames(node);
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
bool AvmSession::timelineClipReachableFromRoot(
    const AvmObjectPtr &clip, const AvmObjectPtr &root) const {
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
bool AvmSession::timelineGotoBindEquivalent(const Timeline &timeline, uint64_t fromFrame,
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

void AvmSession::refreshBoundTimeline(uint64_t frame, bool executeFrameScripts,
                                   const AvmObjectPtr &onlySubtree, bool advanceChildren,
                                   bool queueFrameScripts, uint64_t foldFromFrame,
                                   bool publishDynamicClones, bool deferFrameScriptDrain,
                                   bool suppressPlacedEntryQueue) {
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
    const auto profileTimelineTask = [this](uint64_t &nanoseconds, uint64_t &calls,
                                             const auto &task) {
        if (!metrics.enabled) {
            task();
            return;
        }
        const auto start = std::chrono::steady_clock::now();
        task();
        nanoseconds += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    std::chrono::steady_clock::now() - start).count());
        ++calls;
    };
    auto rootObject = avm1Root;
    if (!avm2Runtimes.empty()) {
        const auto rootValue = avm2Runtimes.front()->globalProperty("root");
        const auto root = std::get_if<AvmObjectPtr>(&rootValue);
        rootObject = root ? *root : AvmObjectPtr{};
    }
    if (!rootObject)
        return;
    const bool stageRoot = rootObject == avm1Root && !avm1ParentSession;
    const bool rootResumeFromStop = stageRoot &&
                                    avm1RootStoppedSinceLastResume &&
                                    avmTruthy(rootObject->get("playing"));
    struct RegularFrameEntry
    {
        AvmObjectPtr clip;
        uint32_t frameIndex = 0;
        /// The instantiation sequence of the clip whose tag scan queued this
        /// entry. A newly placed child can share its placing parent's slot; the
        /// authored tag order resolves that tie against the parent's DoAction.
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
        if (NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE_SUBTREE"))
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
    const bool stageSession = !levelSession;
    const auto frameIndex = [stageSession](const Timeline &timeline, uint64_t tick, bool rootTimeline) {
        if (timeline.frames.empty())
            return size_t(0);
        auto index = size_t(tick % timeline.frames.size());
        // The skip only models the STAGE's first player frame: a loaded level clip sits on exactly the
        // frame its playhead names (`../RuffleTrace core/src/display_object/movie_clip.rs:453` indexes
        // `frames[current_frame - 1]` and never searches for the next populated frame), so the extended
        // tests/fixtures/host-extra-stop-after-nav-demo.swf answers `avm1.clip._level3.childCount` 0 with
        // `width`/`height` 0 at its frame-1 park while NSR folded frame 2's named `huhn` in (debug-tmp/
        // duel-levelbox-named.txt). Skipping for a level session too also broke 1,618 of the 2,185 C++
        // assertions when the skip was dropped everywhere (debug-tmp/build-foldskip.txt), so it stays for
        // the stage's own timeline.
        if (rootTimeline && stageSession && index == 0 && timeline.frames.front().isEmpty()) {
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
                               NSR_TRACE_ENABLED("NSR_TRACE_AVM1_DISPLAY");
    unsigned namingTraceRecords = 0;
    const auto traceNameAssignment = [&](const QString &source,
                                         const AvmObjectPtr &parentClip,
                                         const AvmObjectPtr &childClip,
                                         uint16_t owner, uint64_t localFrame,
                                         int placementDepth) {
        if (!NSR_TRACE_ENABLED("NSR_TRACE_AVM1_NAMING") ||
            namingTraceRecords >= 10000 || !childClip)
            return;
        ++namingTraceRecords;
        Logger::global().scoped("avm1.naming").debug(
            "assign source=" + source.toStdString() +
            " parent=" + avmString(parentClip ? parentClip->get("__timelineInstanceKey")
                                               : AvmValue{}).toStdString() +
            " owner=" + std::to_string(owner) + " frame=" +
            std::to_string(localFrame + 1) + " depth=" +
            std::to_string(placementDepth) + " id=" +
            std::to_string(uint16_t(std::clamp(
                avmNumber(childClip->get("characterId")), 0., 65535.))) +
            " handle=" + avmString(childClip->get("__timelineInstanceHandle")).toStdString() +
            " key=" + avmString(childClip->get("__timelineInstanceKey")).toStdString());
    };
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
    // Sprite instances share immutable authored frames. Cache each frame's tag-order
    // sort for this refresh instead of sorting it again for every instance. Keep the
    // cache local so its Frame pointers cannot outlive this Movie's parsed timelines.
    std::unordered_map<const Frame *, QVector<QPair<uint64_t, uint16_t>>>
        authoredPlacementDepthCache;
    const auto authoredPlacementDepths = [&authoredPlacementDepthCache](
                                             const Frame &placements)
        -> const QVector<QPair<uint64_t, uint16_t>> & {
        const auto [cached, inserted] = authoredPlacementDepthCache.try_emplace(&placements);
        if (!inserted)
            return cached->second;
        auto &ordered = cached->second;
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
    const auto hasAvm1DefaultInstanceName = [&](uint16_t id) {
        // EditText::post_instantiation names AVM1 fields too; static graphics/text
        // only consume the counter for AVM2.
        return movie->sprites.contains(id) || movie->buttonRecords.contains(id) ||
               movie->editableTextAssets.contains(id);
    };
    const auto allocateDetachedInstanceName = [&](const QString &source,
                                                  const QString &parentKey,
                                                  uint16_t owner, uint64_t localFrame,
                                                  uint16_t placementDepth, uint16_t id,
                                                  const QString &childKey) {
        const auto handle = QStringLiteral("instance%1").arg(avm1InstanceCounter++);
        auto parentClip = std::make_shared<AvmObject>();
        parentClip->set("__timelineInstanceKey", parentKey);
        auto childClip = std::make_shared<AvmObject>();
        childClip->set("characterId", double(id));
        childClip->set("__timelineInstanceHandle", handle);
        childClip->set("__timelineInstanceKey", childKey);
        traceNameAssignment(source, parentClip, childClip, owner, localFrame,
                            placementDepth);
        return handle;
    };
    std::function<void(uint16_t, const QString &, unsigned, QSet<uint16_t> &)> countTimelineNames;
    std::function<void(uint16_t, const QString &, unsigned, QSet<uint16_t> &,
                       const AvmObjectPtr &)> countButtonNames;
    countTimelineNames = [&](uint16_t owner, const QString &parentKey, unsigned depth,
                             QSet<uint16_t> &activeOwners) {
        if (depth > 16 || activeOwners.contains(owner))
            return;
        const auto sprite = movie->sprites.constFind(owner);
        if (sprite == movie->sprites.cend() || sprite->frames.empty())
            return;
        activeOwners.insert(owner);
        const auto &placements = sprite->frames.front();
        for (const auto &entry : authoredPlacementDepths(placements)) {
            const auto placementIt = placements.constFind(entry.second);
            if (placementIt == placements.cend())
                continue;
            const auto &placement = placementIt.value();
            const auto childKey = parentKey + QStringLiteral("/%1:%2:%3:%4")
                .arg(entry.second).arg(placement.id).arg(placement.birth)
                .arg(placement.instanceName);
            if (placement.instanceName.isEmpty() &&
                hasAvm1DefaultInstanceName(placement.id))
                allocateDetachedInstanceName(QStringLiteral("button-timeline"), parentKey,
                                             owner, 0, entry.second, placement.id, childKey);
            if (movie->sprites.contains(placement.id))
                countTimelineNames(placement.id, childKey, depth + 1, activeOwners);
            else if (movie->buttonRecords.contains(placement.id))
                countButtonNames(placement.id, childKey, depth + 1, activeOwners, {});
        }
        activeOwners.remove(owner);
    };
    countButtonNames = [&](uint16_t buttonId, const QString &parentKey, unsigned depth,
                           QSet<uint16_t> &activeOwners,
                           const AvmObjectPtr &liveButton) {
        if (depth > 16 || activeOwners.contains(buttonId))
            return;
        const auto records = movie->buttonRecords.value(buttonId);
        if (records.isEmpty())
            return;
        activeOwners.insert(buttonId);
        // Ruffle instantiates Up-state children in record order (running each
        // MovieClip's first frame), then separately instantiates hit-area children.
        QSet<QString> countedUpRecords;
        for (const auto &record : records) {
            if (!(record.stateFlags & 1u) || !record.characterId)
                continue;
            const auto recordIdentity = QStringLiteral("%1:%2")
                .arg(record.depth).arg(record.characterId);
            if (countedUpRecords.contains(recordIdentity))
                continue;
            countedUpRecords.insert(recordIdentity);
            const auto childKey = parentKey + QStringLiteral(".button%1:%2")
                .arg(record.depth).arg(record.characterId);
            QString childHandle;
            if (hasAvm1DefaultInstanceName(record.characterId))
                childHandle = allocateDetachedInstanceName(
                    QStringLiteral("button-state"), parentKey, buttonId, 0,
                    record.depth, record.characterId, childKey);
            if (liveButton)
                liveButton->set(QStringLiteral("__timelineButtonStateChild_%1")
                                    .arg(record.depth), double(record.characterId));
            if (liveButton)
                liveButton->set(QStringLiteral("__timelineButtonStateHandle_%1_%2")
                                    .arg(record.depth).arg(record.characterId), childHandle);
            if (movie->sprites.contains(record.characterId))
                countTimelineNames(record.characterId, childKey, depth + 1, activeOwners);
            else if (movie->buttonRecords.contains(record.characterId))
                countButtonNames(record.characterId, childKey, depth + 1, activeOwners, {});
        }
        QSet<QString> countedHitRecords;
        for (const auto &record : records) {
            if (!(record.stateFlags & 8u) || !record.characterId)
                continue;
            const auto recordIdentity = QStringLiteral("%1:%2")
                .arg(record.depth).arg(record.characterId);
            if (countedHitRecords.contains(recordIdentity))
                continue;
            countedHitRecords.insert(recordIdentity);
            const auto childKey = parentKey + QStringLiteral(".hit%1:%2")
                .arg(record.depth).arg(record.characterId);
            if (hasAvm1DefaultInstanceName(record.characterId))
                allocateDetachedInstanceName(QStringLiteral("button-hit"), parentKey,
                                             buttonId, 0, record.depth,
                                             record.characterId, childKey);
            if (movie->buttonRecords.contains(record.characterId))
                countButtonNames(record.characterId, childKey, depth + 1, activeOwners, {});
        }
        if (liveButton)
            liveButton->set("__timelineButtonStateNamesInitialized", true);
        if (liveButton)
            liveButton->set("__timelineButtonNamingState", 1.);
        activeOwners.remove(buttonId);
    };
    const auto syncLiveButtonStateNames = [&](uint16_t buttonId, const QString &parentKey,
                                              const AvmObjectPtr &button,
                                              uint8_t state, unsigned depth) {
        if (!button)
            return;
        const auto previousState = button->get("__timelineButtonNamingState");
        if (std::get_if<double>(&previousState) &&
            uint8_t(avmNumber(previousState)) == state)
            return;
        if (NSR_TRACE_ENABLED("NSR_TRACE_AVM1_NAMING")) {
            Logger::global().scoped("avm1.naming").debug(
                "button-state owner=" + std::to_string(buttonId) +
                " previous=" + std::to_string(avmNumber(previousState)) +
                " next=" + std::to_string(state) +
                " parent=" + parentKey.toStdString());
        }
        const auto records = movie->buttonRecords.value(buttonId);
        QSet<uint16_t> activeDepths;
        QSet<QString> seenRecords;
        for (const auto &record : records) {
            if (!(record.stateFlags & state) || !record.characterId)
                continue;
            const auto identity = QStringLiteral("%1:%2")
                .arg(record.depth).arg(record.characterId);
            if (seenRecords.contains(identity))
                continue;
            seenRecords.insert(identity);
            activeDepths.insert(record.depth);
            const auto childKey = parentKey + QStringLiteral(".button%1:%2")
                .arg(record.depth).arg(record.characterId);
            const auto activeKey = QStringLiteral("__timelineButtonStateChild_%1")
                .arg(record.depth);
            const auto previousValue = button->get(activeKey);
            const auto previousId = std::get_if<double>(&previousValue);
            if (previousId && uint16_t(*previousId) == record.characterId)
                continue;
            if (previousId) {
                button->remove(QStringLiteral("__timelineButtonStateHandle_%1_%2")
                                   .arg(record.depth).arg(uint16_t(*previousId)));
            }
            button->set(activeKey, double(record.characterId));
            if (hasAvm1DefaultInstanceName(record.characterId)) {
                const auto handle = allocateDetachedInstanceName(
                    QStringLiteral("button-state"), parentKey, buttonId, 0,
                    record.depth, record.characterId, childKey);
                button->set(QStringLiteral("__timelineButtonStateHandle_%1_%2")
                                .arg(record.depth).arg(record.characterId), handle);
            }
            QSet<uint16_t> activeOwners{buttonId};
            if (movie->sprites.contains(record.characterId))
                countTimelineNames(record.characterId, childKey, depth + 1, activeOwners);
            else if (movie->buttonRecords.contains(record.characterId))
                countButtonNames(record.characterId, childKey, depth + 1,
                                 activeOwners, {});
        }
        for (const auto &record : records) {
            if (activeDepths.contains(record.depth))
                continue;
            const auto activeKey = QStringLiteral("__timelineButtonStateChild_%1")
                .arg(record.depth);
            const auto previousValue = button->get(activeKey);
            const auto previousId = std::get_if<double>(&previousValue);
            if (!previousId)
                continue;
            button->remove(activeKey);
            button->remove(QStringLiteral("__timelineButtonStateHandle_%1_%2")
                               .arg(record.depth).arg(uint16_t(*previousId)));
        }
        button->set("__timelineButtonNamingState", double(state));
    };
    std::function<void(const AvmObjectPtr &, uint64_t, unsigned)> assignInstantiationSequences;
    struct SequenceAssignmentStamp {
        const Timeline *timeline = nullptr;
        uint64_t localTick = 0;
        size_t frameIndex = 0;
        uint64_t childRevision = 0;
        uint64_t placementRevision = 0;
        uint64_t placementBirth = 0;
        bool placed = false;
        bool sequencePreassigned = false;
    };
    // The root sequence pass recursively visits the whole active timeline before
    // refresh descends into each clip. Reuse that result for the later nested
    // visits in this refresh, but keep the memo local and include placement-lifetime
    // revisions so a same-frame remove/re-place cannot reuse stale sequence work.
    QHash<const AvmObject *, SequenceAssignmentStamp> sequenceAssignmentCache;
    QHash<const AvmObject *, uint64_t> sequenceAssignmentRevisions;
    const auto invalidateSequenceAssignment = [&sequenceAssignmentCache,
                                                &sequenceAssignmentRevisions](
        const AvmObjectPtr &parent, const AvmObjectPtr &child) {
        if (parent && sequenceAssignmentCache.contains(parent.get()))
            ++sequenceAssignmentRevisions[parent.get()];
        if (child && sequenceAssignmentCache.contains(child.get()))
            ++sequenceAssignmentRevisions[child.get()];
    };
    assignInstantiationSequences = [&](const AvmObjectPtr &instance, uint64_t localTick,
                                       unsigned depth) {
        if (!instance || depth > 32)
            return;
        const auto owner = uint16_t(std::clamp(
            avmNumber(instance->get("characterId")), 0., 65535.));
        const Timeline *timeline = nullptr;
        if (owner == 0)
            timeline = &movie->timeline;
        else if (const auto sprite = movie->sprites.constFind(owner);
                 sprite != movie->sprites.cend())
            timeline = &*sprite;
        if (!timeline || timeline->frames.empty())
            return;
        const auto parentPath = instance == rootObject
                                    ? QStringLiteral("root")
                                    : avmString(instance->get("__timelineInstanceKey"));
        if (parentPath.isEmpty())
            return;
        const auto instanceFrameIndex = frameIndex(*timeline, localTick, owner == 0);
        const auto makeSequenceAssignmentStamp = [&] {
            return SequenceAssignmentStamp{
                timeline,
                localTick,
                instanceFrameIndex,
                instance->childListRevision(),
                sequenceAssignmentRevisions.value(instance.get()),
                uint64_t(std::max(0., avmNumber(instance->get(
                    "__timelinePlacementBirth")))),
                avmTruthy(instance->get("__timelinePlaced")),
                avmTruthy(instance->get("__avm1ClipExecutionSequencePreassigned"))};
        };
        const auto stamp = makeSequenceAssignmentStamp();
        const auto cached = sequenceAssignmentCache.constFind(instance.get());
        if (cached != sequenceAssignmentCache.cend() &&
            cached->timeline == stamp.timeline &&
            cached->localTick == stamp.localTick &&
            cached->frameIndex == stamp.frameIndex &&
            cached->childRevision == stamp.childRevision &&
            cached->placementRevision == stamp.placementRevision &&
            cached->placementBirth == stamp.placementBirth &&
            cached->placed == stamp.placed &&
            cached->sequencePreassigned == stamp.sequencePreassigned)
            return;
        const auto &placements = timeline->frames[instanceFrameIndex];
        for (const auto &ordered : authoredPlacementDepths(placements)) {
            const auto placementIt = placements.constFind(ordered.second);
            if (placementIt == placements.cend())
                continue;
            const auto &placement = placementIt.value();
            // Execution sequences belong only to placed MovieClips. Static
            // shapes, buttons, and text have no child timeline to visit here.
            if (!movie->sprites.contains(placement.id))
                continue;
            const auto child = avm1TimelineInstances.value(
                timelineInstanceKey(parentPath, ordered.second, placement));
            if (!child)
                continue;
            if (localTick >= placement.birth &&
                !avmTruthy(child->get("__timelinePlaced")) &&
                !avmTruthy(child->get("__avm1ClipExecutionSequencePreassigned"))) {
                child->set("__avm1ClipExecutionSequence",
                           double(nextAvm1ClipExecutionSequence()));
                child->set("__avm1ClipExecutionSequencePreassigned", true);
            }
            const auto childTick = avmTruthy(child->get("__timelinePlayheadStarted"))
                                       ? localTick
                                       : uint64_t(std::max(
                                             0., avmNumber(child->get("currentFrame")) - 1.));
            assignInstantiationSequences(child, childTick, depth + 1);
        }
        sequenceAssignmentCache.insert(instance.get(), makeSequenceAssignmentStamp());
    };
    std::function<void(const AvmObjectPtr &, uint64_t, unsigned)> numberPlacedSubtree;
    numberPlacedSubtree = [&](const AvmObjectPtr &instance, uint64_t localTick, unsigned depth) {
        if (!instance || depth > 16)
            return;
        const auto ownerId = uint16_t(std::clamp(avmNumber(instance->get("characterId")), 0., 65535.));
        // A nested clip's host-local tick can be ahead of its own playhead after
        // Stop/goto navigation. Use the clip's currentFrame when numbering its
        // subtree; otherwise a newly placed main clip at frame 1 can pre-number
        // its frame-41 actor before it has added the frame-12 EditText/Button.
        const auto instanceTick = ownerId == 0
            ? localTick
            : uint64_t(std::max(0., avmNumber(instance->get("currentFrame")) - 1.));
        const auto parentPath = avmString(instance->get("__timelineInstanceKey"));
        if (movie->buttonRecords.contains(ownerId) &&
            !avmTruthy(instance->get("__timelineButtonStateNamesInitialized"))) {
            QSet<uint16_t> activeButtonOwners;
            countButtonNames(ownerId, parentPath, depth, activeButtonOwners, instance);
        }
        if (movie->buttonRecords.contains(ownerId)) {
            const auto state = movie->buttonInstanceVisualState(parentPath, ownerId);
            syncLiveButtonStateNames(ownerId, parentPath, instance, state, depth);
        }
        const Timeline *timeline = nullptr;
        if (ownerId == 0)
            timeline = &movie->timeline;
        else if (const auto sprite = movie->sprites.constFind(ownerId);
                 sprite != movie->sprites.cend())
            timeline = &*sprite;
        if (!timeline || timeline->frames.empty())
            return;
        if (parentPath.isEmpty())
            return;
        const auto &placements = timeline->frames[
            frameIndex(*timeline, instanceTick, ownerId == 0)];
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
                hasAvm1DefaultInstanceName(placement.id)) {
                child->set("__timelineInstanceHandle",
                           QStringLiteral("instance%1").arg(avm1InstanceCounter++));
                traceNameAssignment(QStringLiteral("subtree"), instance, child,
                                    ownerId, instanceTick, placementDepth);
            }
            const auto childTick = avmTruthy(child->get("__timelinePlayheadStarted"))
                                       ? instanceTick
                                       : uint64_t(std::max(0., avmNumber(child->get("currentFrame")) - 1.));
            numberPlacedSubtree(child, childTick, depth + 1);
        }
    };
    std::function<void(const AvmObjectPtr &, const QTransform &, uint64_t, uint64_t,
                       unsigned, bool, bool, bool, bool)> refresh;
    refresh = [&](const AvmObjectPtr &parent, const QTransform &parentWorld,
                  uint64_t localTick, uint64_t sessionTick, unsigned depth,
                  bool withinSubtree, bool allowCachedChildren, bool runScripts,
                  bool forceFrameScripts) {
        if (!parent || depth > 32)
            return;
        if (onlySubtree && !withinSubtree && !ancestors.contains(parent.get())) {
            if (NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE_SUBTREE"))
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
            profileTimelineTask(metrics.timelineActivePlacementIndexNanoseconds,
                                metrics.timelineActivePlacementIndexCalls, [&] {
                parentFrameIndex = frameIndex(*parentTimeline, localTick, parentOwner == 0);
                const auto &placements = parentTimeline->frames[parentFrameIndex];
                activePlacementDepths.reserve(placements.size());
                for (auto it = placements.cbegin(); it != placements.cend(); ++it) {
                    if (metrics.enabled)
                        ++metrics.timelinePlacementEntriesScanned;
                    activePlacementDepths.insert(
                        timelineInstanceKey(parentPath, it.key(), it.value()), it.key());
                }
            });
        }
        if (!onlySubtree)
            profileTimelineTask(metrics.timelineSequenceAssignmentNanoseconds,
                                metrics.timelineSequenceAssignmentCalls,
                                [&] { assignInstantiationSequences(parent, localTick, depth); });
        bool cachedChildren = false;
        uint64_t cachedChildRevision = 0;
        std::shared_ptr<TimelineParentCache> parentCache;
        QVector<AvmObjectPtr> refreshChildren;
        QVector<AvmObjectPtr> aliasChildren;
        QVector<AvmObjectPtr> aliasBindingChildren;
        QVector<AvmObjectPtr> timelineNamingCandidates;
        const auto childCacheStart = metrics.enabled ? std::chrono::steady_clock::now()
                                                     : std::chrono::steady_clock::time_point{};
        if (allowCachedChildren && !onlySubtree && parent->childCount() > 8 &&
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
                    if (!avmString(child->get("__timelineInstanceName")).isEmpty())
                        parentCache->namedAliasChildren.push_back(child);
                    const auto childId = uint16_t(std::clamp(
                        avmNumber(child->get("characterId")), 0., 65535.));
                    if (!avmTruthy(child->get("__timelineDynamicClone")) &&
                        (movie->sprites.contains(childId) ||
                         movie->buttonRecords.contains(childId) ||
                         movie->editableTextAssets.contains(childId)))
                        parentCache->timelineNamingCandidates.push_back(child);
                    if (avmTruthy(child->get("__timelinePlaced")) &&
                        !avmTruthy(child->get("__timelineDynamicClone")))
                        parentCache->activeChildren.push_back(child);
                }
                timelineParentCaches.insert(parent.get(), parentCache);
            }
            cachedChildRevision = parentCache->childRevision;
            QSet<const AvmObject *> seenChildren;
            QSet<const AvmObject *> seenAliasBindingChildren;
            QVector<QPair<size_t, AvmObjectPtr>> orderedCandidates;
            const auto addCandidate = [&](const AvmObjectPtr &child) {
                if (!child || seenChildren.contains(child.get()))
                    return;
                seenChildren.insert(child.get());
                orderedCandidates.push_back(
                    {parentCache->childOrder.value(child.get(), parent->childCount()), child});
            };
            const auto addAliasBindingCandidate = [&](const AvmObjectPtr &child) {
                if (child && !seenAliasBindingChildren.contains(child.get())) {
                    seenAliasBindingChildren.insert(child.get());
                    aliasBindingChildren.push_back(child);
                }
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
                if (!activePlacement->instanceName.isEmpty() ||
                    !avmString(child->get("__timelineInstanceName")).isEmpty())
                    addAliasBindingCandidate(child);
            }
            if (cacheComplete) {
                for (const auto &weakChild : parentCache->dynamicClones) {
                    const auto child = weakChild.lock();
                    addCandidate(child);
                    if (!avmString(child ? child->get("__timelineInstanceName")
                                         : AvmValue{})
                             .isEmpty())
                        addAliasBindingCandidate(child);
                }
                for (const auto &weakChild : parentCache->fallbackChildren) {
                    const auto child = weakChild.lock();
                    addCandidate(child);
                    addAliasBindingCandidate(child);
                }
                std::sort(orderedCandidates.begin(), orderedCandidates.end(),
                          [](const auto &first, const auto &second) {
                              return first.first < second.first;
                          });
                refreshChildren.reserve(orderedCandidates.size());
                for (const auto &candidate : orderedCandidates)
                    refreshChildren.push_back(candidate.second);
                QSet<const AvmObject *> aliasesSeen;
                const auto addAliasCandidate = [&](const AvmObjectPtr &child) {
                    if (child &&
                        !avmString(child->get("__timelineInstanceName")).isEmpty() &&
                        !aliasesSeen.contains(child.get())) {
                        aliasesSeen.insert(child.get());
                        aliasChildren.push_back(child);
                    }
                };
                for (const auto &weakChild : parentCache->namedAliasChildren)
                    addAliasCandidate(weakChild.lock());
                for (const auto &child : refreshChildren)
                    addAliasCandidate(child);
                const auto currentSet = seenChildren;
                timelineNamingCandidates.reserve(
                    parentCache->timelineNamingCandidates.size());
                for (const auto &weakChild : parentCache->timelineNamingCandidates) {
                    const auto child = weakChild.lock();
                    if (child && currentSet.contains(child.get()))
                        timelineNamingCandidates.push_back(child);
                }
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
                    if (timelineDepthRemovedOnFrame(parentTimeline, parentFrameIndex, childKey)) {
                        invalidateSequenceAssignment(parent, child);
                        queueAvm1TimelineStreamStopsSubtree(child);
                        unplaceRemovedTimelineSubtree(
                            child, displayTraced, displayRecords, parentPath, parentOwner,
                            parentFrameIndex,
                            avmString(child->get("__timelineInstanceKey")));
                    } else if (!keepGotoFoldedPlacement(child, parentTimeline,
                                                        parentFrameIndex, childKey)) {
                        invalidateSequenceAssignment(parent, child);
                        queueAvm1TimelineStreamStopsSubtree(child);
                        unplaceTimelineNode(child);
                    }
                    child->set("__timelineLastSoundFrame", -1.);
                }
                cachedChildren = true;
            }
        }
        if (metrics.enabled) {
            metrics.timelineChildCacheNanoseconds += uint64_t(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - childCacheStart)
                    .count());
            ++metrics.timelineChildCacheCalls;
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
            if (metrics.enabled)
                ++metrics.timelineChildEntriesVisited;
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
            int depth = 0;
        };
        QVector<AuthoredNaming> authoredNaming;
        QSet<const AvmObject *> authoredNamingSeen;
        const auto namingCandidateCount = cachedChildren
                                              ? timelineNamingCandidates.size()
                                              : refreshChildCount;
        for (size_t i = 0; i < namingCandidateCount; ++i) {
            if (metrics.enabled)
                ++metrics.timelineChildEntriesVisited;
            const auto child = cachedChildren
                                   ? timelineNamingCandidates[int(i)]
                                   : refreshChildAt(i);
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
            if (instanceName.isEmpty() && !hasAvm1DefaultInstanceName(id))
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
                authoredNaming.push_back({placement.authoredOrder, child,
                                          instanceName.isEmpty(), placementDepth});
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
                avmString(child->get("__timelineInstanceHandle")).isEmpty()) {
                child->set("__timelineInstanceHandle",
                           QStringLiteral("instance%1").arg(avm1InstanceCounter++));
                traceNameAssignment(QStringLiteral("authored"), parent, child,
                                    parentOwner, localTick, naming.depth);
            }
            // The sweep walks the child's OWN frame: an unstarted playhead answers
            // its frame `currentFrame` (1 at bind), not the parent refresh's tick --
            // rabbitkiller's named Hilfe places its depth-20 button on ITS frame 1,
            // which the parent's tick mapped to sprite frame 2 and skipped, leaving
            // the button for a later refresh (`instance9` behind the root tags).
            const auto namingChildTick = avmTruthy(child->get("__timelinePlayheadStarted"))
                        ? localTick
                        : uint64_t(std::max(0., avmNumber(child->get("currentFrame")) - 1.));
            profileTimelineTask(metrics.timelineNamingTraversalNanoseconds,
                                metrics.timelineNamingTraversalCalls,
                                [&] { numberPlacedSubtree(child, namingChildTick, 0); });
        }
        // Restore all active instance names before running any child frame
        // scripts. A child script can target a sibling through its parent;
        // binding aliases only as each sibling is recursively refreshed
        // makes later siblings temporarily invisible to that script.
        const auto aliasBindingCandidateCount = cachedChildren
                                                    ? aliasBindingChildren.size()
                                                    : refreshChildCount;
        for (size_t i = 0; i < aliasBindingCandidateCount; ++i) {
            if (metrics.enabled)
                ++metrics.timelineChildEntriesVisited;
            const auto child = cachedChildren
                                   ? aliasBindingChildren[int(i)]
                                   : refreshChildAt(i);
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
            bool freshPlayhead = false;
        };
        QVector<PendingRefresh> pendingRefresh;
        for (size_t i = 0; i < refreshChildCount; ++i) {
            if (metrics.enabled)
                ++metrics.timelineChildEntriesVisited;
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
            const bool buttonStateChild =
                child->contains(QStringLiteral("__timelineButtonStateDepth"));
            if (!dynamicClone && !buttonStateChild && owner == parentOwner &&
                !wantedKey.isEmpty() &&
                !activePlacementDepths.contains(wantedKey)) {
                logTimelineUnplacedBinding(bindingRecords, parentPath, parentOwner,
                                           parentFrameIndex, wantedKey,
                                           avmString(child->get("__timelineInstanceName")), id);
                if (child->contains("__timelineOwner")) {
                    if (timelineDepthRemovedOnFrame(parentTimeline, parentFrameIndex, wantedKey)) {
                        invalidateSequenceAssignment(parent, child);
                        queueAvm1TimelineStreamStopsSubtree(child);
                        unplaceRemovedTimelineSubtree(
                            child, displayTraced, displayRecords, parentPath, parentOwner,
                            parentFrameIndex, wantedKey);
                    } else if (!keepGotoFoldedPlacement(child, parentTimeline,
                                                        parentFrameIndex, wantedKey)) {
                        invalidateSequenceAssignment(parent, child);
                        queueAvm1TimelineStreamStopsSubtree(child);
                        unplaceTimelineNode(child);
                    }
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
            bool freshPlayheadOnThisRefresh = false;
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
                        simulationFrameSequence > lastSequence) {
                        const auto frameDelta = simulationFrameSequence - lastSequence;
                        if (total == 1) {
                            // A one-frame clip cannot loop here either: the reference's
                            // determine_next_frame_avm1 returns NextFrame::Same (which stops
                            // the clip) once frames_loaded <= 1, so queued-clone's lateClone
                            // takes its single charge and freezes instead of answering 3.
                            current = 1.;
                            child->set("playing", false);
                        } else {
                            current = double((uint64_t(current - 1.) +
                                             frameDelta) % total + 1);
                        }
                        if (NSR_TRACE_ENABLED("NSR_TRACE_ENTRY_CREDIT"))
                            Logger::global().scoped("avm1.entry").debug(
                                "level-increment path=" +
                                    avmString(child->get(QStringLiteral("__timelineTargetPath"))).toStdString() +
                                    " char=" + std::to_string(id) +
                                    " total=" + std::to_string(total) +
                                    " before=" + std::to_string(avmNumber(child->get("__avm1ClipFrameEntries"))) +
                                    " delta=" + std::to_string(frameDelta) +
                                    " sim=" + std::to_string(simulationFrameSequence) +
                                    " lastSeq=" + std::to_string(lastSequence) +
                                    " livePlaying=1");
                        child->set("__avm1ClipFrameEntries",
                                   avmNumber(child->get("__avm1ClipFrameEntries")) +
                                       double(frameDelta));
                        if (collectRegularFrameEntries) {
                            const auto frameIndex = uint32_t(current - 1.);
                            const auto frameScripts = sprite->frameScripts.value(frameIndex);
                            if (!frameScripts.isEmpty()) {
                                uint64_t sequence = uint64_t(std::max(
                                    0., avmNumber(child->get(
                                        "__avm1ClipExecutionSequence"))));
                                uint64_t entryOrder = ++regularFrameEntryOrder;
                                bool childEntry = false;
                                const bool firstEntryPending =
                                    avmNumber(child->get("__timelinePlayheadStartTick")) ==
                                        double(sessionTick) &&
                                    avmString(child->get("__lastAvm1FrameScript")) !=
                                        QString::number(frameIndex);
                                if (firstEntryPending) {
                                    // A clip's first frame action occupies the placing
                                    // parent's slot in the global execution list. The
                                    // session clock can differ from local placement age
                                    // after a root goto, so use the playhead start marker
                                    // and the still-unrun frame marker to identify it.
                                    childEntry = true;
                                    bool inheritedSequence = false;
                                    for (const auto &queued : regularFrameEntries) {
                                        if (queued.clip == parent) {
                                            sequence = queued.sequence;
                                            inheritedSequence = true;
                                            break;
                                        }
                                    }
                                    if (!inheritedSequence)
                                        sequence = uint64_t(std::max(0., avmNumber(
                                            parent->get("__avm1ClipExecutionSequence"))));
                                    const auto placementOrder = uint64_t(std::max(
                                        0., avmNumber(child->get(
                                            "__timelinePlacementAuthoredOrder"))));
                                    if (placementOrder)
                                        entryOrder = placementOrder;
                                }
                                regularFrameEntries.push_back({
                                    child, frameIndex, sequence, entryOrder, childEntry});
                            }
                        }
                    }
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
                    if (NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE_RABBIT"))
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
                    const bool wasBoundPreviously =
                        avmTruthy(child->get("__timelinePlaced"));
                    const bool removedByTag =
                        avmTruthy(child->get("__timelineRemovedByTag"));
                    const bool removedBeforePlacement = parentTimeline &&
                        timelineDepthRemovedBeforePlacement(
                            parentTimeline, uint16_t(placementDepth), placement.birth);
                    const auto previousBirthValue =
                        child->get("__timelinePlacementBirth");
                    const auto previousBirth =
                        std::get_if<double>(&previousBirthValue);
                    // A seek can jump over RemoveObject2 and land on a new
                    // placement at the same depth. The reused AvmObject still
                    // says "placed", but the changed authored birth marks a
                    // distinct display-object lifetime. Do this only once per
                    // birth transition; later refreshes of the same placement
                    // must not restart its playhead.
                    const bool replacedAtDepth = wasBoundPreviously &&
                        removedBeforePlacement && previousBirth &&
                        uint64_t(std::max(0., *previousBirth)) != placement.birth;
                    const bool wasPlaced = wasBoundPreviously && !removedByTag &&
                        !replacedAtDepth;
                    const auto instanceKey = timelineInstanceKey(parentPath, placementDepth,
                                                                 placement);
                    if (!wantedKey.isEmpty() && instanceKey != wantedKey)
                        return false;
                    // The reference creates a fresh display object after a clip
                    // leaves the display list and later returns. NSR may reuse its
                    // AvmObject, so discard the prior lifetime's script overrides
                    // before binding the new authored matrix. An already-placed
                    // rebind keeps its one authoritative script-mutated matrix.
                    if (replacedAtDepth) {
                        unplaceTimelineSubtree(child);
                        resetRemovedTimelineInstanceNames(child);
                    }
                    if (!wasPlaced) {
                        invalidateSequenceAssignment(parent, child);
                        resetFreshTimelineScriptOverrides(child);
                    }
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
                    child->set("__timelinePlaced", true);
                    child->set("__timelinePlacementBirth", double(placement.birth));
                    child->set("__timelinePlacementTagOrder", double(placement.frameTagOrder));
                    child->set("__timelinePlacementAuthoredOrder",
                               double(placement.authoredOrder));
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
                    const bool hadPreassignedClipSequence = avmTruthy(
                        child->get("__avm1ClipExecutionSequencePreassigned"));
                    freshPlayheadOnThisRefresh = !wasPlaced || playheadStartsNow;
                    // A timeline cache may create a future child before its PlaceObject
                    // is reached. It joins the AVM1 execution list when its authored
                    // placement starts; a timeline-driven Goto bind can replace a cached
                    // sequence when the actual bind order establishes a later slot.
                    if (localTick >= placement.birth && (!wasPlaced || playheadStartsNow)) {
                        // A timeline-driven Goto bind may attach a preassigned nested
                        // child after its direct siblings were already bound. Give that
                        // fresh host child the list position it receives at this bind
                        // point; loaded-level queue ordering stays on its existing path.
                        if (!hadPreassignedClipSequence ||
                            (avm1GotoBindEntryQueue && !wasPlaced && !levelSession))
                            child->set("__avm1ClipExecutionSequence",
                                       double(nextAvm1ClipExecutionSequence()));
                        child->remove(QStringLiteral(
                            "__avm1ClipExecutionSequencePreassigned"));
                    }
                    if (NSR_TRACE_ENABLED("NSR_TRACE_AVM1_ENTRY_QUEUE"))
                        Logger::global().scoped("avm1.entry").debug(
                            "bind key=" + instanceKey.toStdString() +
                            " id=" + std::to_string(id) +
                            " wasPlaced=" + std::to_string(wasPlaced) +
                            " boundPreviously=" + std::to_string(wasBoundPreviously) +
                            " replacedAtDepth=" + std::to_string(replacedAtDepth) +
                            " startNow=" + std::to_string(playheadStartsNow) +
                            " localTick=" + std::to_string(localTick) +
                            " birth=" + std::to_string(placement.birth) +
                            " onlySubtree=" + std::to_string(bool(onlySubtree)) +
                            " within=" + std::to_string(withinSubtree) +
                            " actionDepth=" + std::to_string(avm1ActionExecutionDepth) +
                            " timelineSource=" + std::to_string(avm1TimelineScriptSource));
                    if (!wasPlaced || playheadStartsNow) {
                        if (!suppressPlacedEntryQueue && onlySubtree && withinSubtree &&
                            child != onlySubtree &&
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
                            deferred.afterPlayerPass =
                                avm1DeferLoadedLevelFrameScriptsToHostPass;
                            deferred.placementBirth = placement.birth;
                            deferred.placementOwner = parent;
                            deferred.hasPlacementBirth = true;
                            deferred.freshPlacementEntry = !wasPlaced;
                            if (NSR_TRACE_ENABLED("NSR_TRACE_AVM1_ENTRY_QUEUE"))
                                Logger::global().scoped("avm1.queue").debug(
                                    "push order=" + std::to_string(deferred.order) +
                                    " source=placement key=" + instanceKey.toStdString() +
                                    " frame=1 birth=" + std::to_string(placement.birth) +
                                    " execSequence=" + std::to_string(deferred.executionSequence) +
                                    " execPass=" +
                                        std::to_string(deferred.playerExecutionPass ? 1 : 0) +
                                    " clipSequence=" + std::to_string(uint64_t(std::max(
                                        0., avmNumber(child->get(
                                            QStringLiteral("__avm1ClipExecutionSequence")))))) +
                                    " preassigned=" +
                                        std::to_string(hadPreassignedClipSequence ? 1 : 0) +
                                    " navDepth=" + std::to_string(avm1NavigationDepth));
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
                        const auto cloneEntryFrameValue =
                            child->get("__timelineCloneEntryFrameSequence");
                        const auto cloneEntryFrameSequence =
                            std::get_if<double>(&cloneEntryFrameValue);
                        const bool cloneEntryQueuedThisFrame = cloneEntryFrameSequence &&
                            *cloneEntryFrameSequence == double(simulationFrameSequence);
                        if (!cloneEntryQueuedThisFrame &&
                            avmString(child->get("__timelineEntryMarkerSequence")) !=
                                QString::number(avm1ActionSequenceId))
                            child->remove(QStringLiteral("__lastAvm1FrameScript"));
                        child->remove(QStringLiteral("__timelineCloneEntryFrameSequence"));
                        child->set("currentFrame", 1.);
                        child->set("playing", true);
                        child->set("__timelineLastSoundFrame", -1.);
                        // First placement is the reference's instantiation: an unnamed display
                        // object takes its `instanceN` handle from the player-wide counter HERE,
                        // in add order, so leo56's unnamed root container (character 234, the
                        // third clip instantiated) answers `instance3` like the reference's
                        // `_level0.instance3`. The AVM1 naming sites include movie clips, buttons,
                        // and EditText (`movie_clip.rs:2824`, `avm1_button.rs:275`,
                        // `edit_text.rs:2577`); static graphics/text/morph/bitmap/video variants
                        // only call it for AVM2, so those stay nameless and
                        // their debug paths collapse onto the parent's, exactly like the reference
                        // worker's `emit_clips` (`name.is_empty() ? path : path.name`). Measured on
                        // leo56: the buttons at container depths 71 (id 190) and 79 (id 72) answer
                        // `instance16`/`instance11` there while our clip-only rule left them namele
                        // ss — and the button CHILDREN inside ids 64/67/70/75/85/91 (ids 63/66/69/
                        // 74/80/83) answer `instance6/8/10/13/14/15`, so the counter spends their
                        // numbers before the sprites behind them take 5/7/9/12. The playhead pair
                        // stays movie-clip-only: the reference answers no `currentFrame`/`playing`
                        // for a named button. A transient unplace keeps its handle, but an authored
                        // RemoveObject ends that instance lifetime and the next placement gets a
                        // fresh player-wide name, like the reference's on_add naming pass.
                        if (avmString(child->get("__timelineInstanceName")).isEmpty() &&
                            avmString(child->get("__timelineInstanceHandle")).isEmpty() &&
                            hasAvm1DefaultInstanceName(id)) {
                            child->set("__timelineInstanceHandle",
                                       QStringLiteral("instance%1")
                                           .arg(avm1InstanceCounter++));
                            traceNameAssignment(QStringLiteral("place"), parent, child,
                                                parentOwner, localTick, placementDepth);
                        }
                        // Depth-first add order: the reference instantiated this instance's own
                        // frame children during its instantiation, so they take their numbers
                        // before the sibling sweep continues (`instance5` then `instance6`).
                        profileTimelineTask(metrics.timelineNamingTraversalNanoseconds,
                                            metrics.timelineNamingTraversalCalls,
                                            [&] { numberPlacedSubtree(child, childTick, 0); });
                        // The target path rebuilds on every placement because a parent's own
                        // path may only exist once the parent is placed: parents place before
                        // their children in this top-down walk.
                        const auto parentTargetPath = parent == rootObject
                                                          ? (avm1ParentSession
                                                                 ? avm1TargetPath
                                                                 : QStringLiteral("_root"))
                                                          : avmString(parent->get("__timelineTargetPath"));
                        const auto pathHandle = avmString(child->get("__timelineInstanceHandle"));
                        child->set("__timelineTargetPath",
                                   pathHandle.isEmpty()
                                       ? parentTargetPath
                                       : parentTargetPath + QLatin1Char('.') + pathHandle);
                        if (movie->buttonRecords.contains(id)) {
                            child->set("__timelineIsButton", true);
                            if (!pathHandle.isEmpty() &&
                                avmString(child->get("__timelineInstanceName")).isEmpty()) {
                                child->set("name", pathHandle);
                                bindAvm1InstanceName(parent, pathHandle, child);
                            }
                        }
                        // The widened key rebuilds beside the target path: named segment
                        // `handle#depth`, nameless segment `@depth`, so a nameless child keeps
                        // its own key instead of collapsing onto the parent's.
                        const auto parentUniquePath = parent == rootObject
                                                          ? (avm1ParentSession
                                                                 ? avm1TargetPath
                                                                 : QStringLiteral("_root"))
                                                          : avmString(parent->get("__timelineUniquePath"));
                        child->set("__timelineUniquePath",
                                   (parentUniquePath.isEmpty()
                                        ? (avm1ParentSession ? avm1TargetPath
                                                             : QStringLiteral("_root"))
                                        : parentUniquePath) +
                                   QLatin1Char('.') +
                                   (pathHandle.isEmpty()
                                        ? QStringLiteral("@%1").arg(placementDepth)
                                        : pathHandle + QLatin1Char('#') + QString::number(placementDepth)));
                    }
                    if (!wasPlaced) {
                        const auto nested = movie->sprites.constFind(id);
                        if (nested != movie->sprites.cend() &&
                            (!nested->frames.empty() || !nested->frameScripts.isEmpty())) {
                            // A fresh clip can be deeper than the startup subtree
                            // binding budget, leaving its descendants absent from
                            // avm1TimelineInstances. Restart the recursive walk at
                            // this clip, as Ruffle does at instantiation, before its
                            // frame-1 entry is queued.
                            bindAvm1TimelineSubtree(child, id);
                            profileTimelineTask(
                                metrics.timelineNamingTraversalNanoseconds,
                                metrics.timelineNamingTraversalCalls,
                                [&] { numberPlacedSubtree(child, 0, 0); });
                        }
                    }
                    placementAgeStarted = localTick >= placement.birth;
                    const auto stageValue = parent->get("stage");
                    const auto stage = std::get_if<AvmObjectPtr>(&stageValue);
                    profileTimelineTask(metrics.timelineOnStageNanoseconds,
                                        metrics.timelineOnStageCalls, [&] {
                        child->setOnStage(parent->onStage(), stage ? *stage : AvmObjectPtr{});
                    });
                    TimelineRenderOverride renderOverride;
                    const auto resolveTextVariable = [&](uint16_t textId) -> std::optional<QString> {
                        if (!movie->editableTextVariables.contains(textId))
                            return std::nullopt;
                        const auto variableName = movie->editableTextVariables.value(textId);
                        const auto binding = resolveAvm1TextFieldBinding(parent, variableName);
                        std::optional<AvmValue> variable;
                        if (binding.first && !binding.second.isEmpty()) {
                            if (binding.first->hasAvm1Property(binding.second))
                                variable = binding.first->getAvm1Property(binding.second);
                        }
                        if (variable)
                            return avm1EditTextString(*variable);
                        return std::nullopt;
                    };
                    if (movie->editableTextVariables.contains(id)) {
                        const auto variableName = movie->editableTextVariables.value(id);
                        const auto value = resolveTextVariable(id);
                        if (value) {
                            renderOverride.text = *value;
                            if (NSR_TRACE_ENABLED("NSR_TRACE_TEXT"))
                                Logger::global().scoped("avm1.editText").debug(
                                    "instance=" + instanceKey.toStdString() +
                                    " variable=" + variableName.toStdString() +
                                    " value=" + value->toStdString());
                        } else if (NSR_TRACE_ENABLED("NSR_TRACE_TEXT")) {
                            Logger::global().scoped("avm1.editText").debug(
                                "instance=" + instanceKey.toStdString() +
                                " unresolved variable=" + variableName.toStdString());
                        }
                    }
                    if (movie->buttonRecords.contains(id)) {
                        for (const auto &record : movie->buttonRecords.value(id)) {
                            const auto value = resolveTextVariable(record.characterId);
                            if (value)
                                renderOverride.nestedEditText.insert(record.characterId, *value);
                        }
                    }
                    // Qt stores QTransform row-vector style (point * matrix, translation in m31/m32),
                    // so a placement composes local-then-parent: placement.matrix * parentWorld. The
                    // reversed product scales the PARENT's translation by the child's matrix --
                    // leo56's depth-13 child answered 2937.3157 twips against the reference's exact
                    // 2939 = 13 + 2926 (13 * 0.8704376220703125 + 2926 for the reversed order).
                    // AVM1 getters, including _width and _xscale, use the
                    // clip's own placement. Only the draw/bounds walk needs
                    // the parent transform. AVM2 stores the composed base.
                    const auto base = avm2Runtimes.empty() ? placement.matrix
                                                          : placement.matrix * parentWorld;
                    world = timelineMatrix(base, placement.alpha, placement.visible,
                                           child, renderOverride);
                    if (avm2Runtimes.empty())
                        world *= parentWorld;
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
                        const auto cached = cachedDisplayMatrix(child);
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
                    setTimelinePlacementColor(child, placement.colorMul, placement.colorAdd,
                                              placement.alphaAdd);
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
                        if (NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE")) {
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
                                PropDrivenOverride{child, base, parentWorld,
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
                    if (timelineDepthRemovedOnFrame(parentTimeline, parentFrameIndex, wantedKey)) {
                        invalidateSequenceAssignment(parent, child);
                        queueAvm1TimelineStreamStopsSubtree(child);
                        unplaceRemovedTimelineSubtree(
                            child, displayTraced, displayRecords, parentPath, parentOwner,
                            parentFrameIndex, wantedKey);
                    } else if (!keepGotoFoldedPlacement(child, parentTimeline,
                                                        parentFrameIndex, wantedKey)) {
                        invalidateSequenceAssignment(parent, child);
                        queueAvm1TimelineStreamStopsSubtree(child);
                        unplaceTimelineNode(child);
                    }
                    child->set("__timelineLastSoundFrame", -1.);
                    continue;
                }
            }
            const auto sprite = movie->sprites.constFind(id);
            if (sprite != movie->sprites.cend() && sprite->frames.empty() &&
                !sprite->frameScripts.isEmpty() && placementAgeStarted &&
                !avmTruthy(child->get("__timelinePlayheadStarted"))) {
                // Action-only sprites have no ShowFrame to enter, but Ruffle
                // still registers their first DoAction when the clip is placed.
                child->set("__timelinePlayheadStarted", true);
                child->set("__timelinePlayheadStartTick", double(sessionTick));
                child->set("__timelineLastFrameSequence",
                           double(simulationFrameSequence));
            }
            if (sprite != movie->sprites.cend() && !sprite->frames.empty()) {
                const auto total = sprite->frames.size();
                child->set("totalFrames", double(total));
                const auto clipFrameEntries = avmNumber(child->get("__avm1ClipFrameEntries"));
                if (!std::isfinite(clipFrameEntries) || clipFrameEntries < 0.)
                    child->set("__avm1ClipFrameEntries", 0.);
                const bool explicitFrame = avmTruthy(child->get("__timelineExplicitFrame"));
                // The clip's `playing` at ITS execution-list pass rather than the live key: the host
                // `Play` (0x06) in this visit re-arms a level clip the reference had already passed
                // while stopped, and charging it there is what made rabbitkiller's mask level answer
                // `avm1.clip._level2.frameEntries` 90 against the reference's 8. A clip AVM1 never
                // stopped or played carries no stamp at all (missing reads monostate), so it keeps its
                // live flag as before.
                const auto execPassValue = child->get("__avm1ClipPlayingAtExecPass");
                const bool playingAtExecPass = std::holds_alternative<std::monostate>(execPassValue)
                                                     ? avmTruthy(child->get("playing"))
                                                     : avmTruthy(execPassValue);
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
                    }
                } else if (advanceChildren && playingAtExecPass &&
                           simulationFrameSequence > lastSequence) {
                    // Diagnostic only (env NSR_TRACE_ENTRY_CREDIT): the ONE host-side increment that
                    // can charge `avm1.clip._levelN.frameEntries`, which src/avm_session_debug.cpp:359
                    // reads off the placed clip's own `__avm1ClipFrameEntries` property. Print the
                    // gate inputs this visit saw so the counter's owner is named, not inferred.
                    if (NSR_TRACE_ENABLED("NSR_TRACE_ENTRY_CREDIT"))
                        Logger::global().scoped("avm1.entry").debug(
                            "host-increment path=" +
                                avmString(child->get(QStringLiteral("__timelineTargetPath"))).toStdString() +
                                " char=" + std::to_string(id) +
                                " total=" + std::to_string(total) +
                                " before=" + std::to_string(avmNumber(child->get("__avm1ClipFrameEntries"))) +
                                " delta=" + std::to_string(simulationFrameSequence - lastSequence) +
                                " sim=" + std::to_string(simulationFrameSequence) +
                                " lastSeq=" + std::to_string(lastSequence) +
                                " stampSet=" + std::to_string(int(!std::holds_alternative<std::monostate>(execPassValue))) +
                                " stampVal=" + std::to_string(int(avmTruthy(execPassValue))) +
                                " livePlaying=" + std::to_string(int(avmTruthy(child->get("playing")))) +
                                " current=" + std::to_string(current) +
                                " advanceChildren=" + std::to_string(int(advanceChildren)));
                    child->set("__avm1ClipFrameEntries",
                               avmNumber(child->get("__avm1ClipFrameEntries")) +
                                   double(simulationFrameSequence - lastSequence));
                    if (total == 1) {
                        // A one-frame clip cannot loop: the reference's determine_next_frame
                        // returns NextFrame::Same (which stops the clip) when frames_loaded
                        // <= 1, so the clip freezes at its only frame instead of replaying
                        // it (cf14's q under the oscillating container answers playing=false).
                        child->set("playing", false);
                        if (!sprite->frameScripts.value(1).isEmpty() &&
                            !avmTruthy(child->get("__timelineTerminalFrameActionExecuted")))
                            child->set("__timelineTerminalFrameActionPending", true);
                    } else if (!sprite->hasEndTag) {
                        // A sprite without EndTag is not a looping clip. It can
                        // still advance through all complete ShowFrame records,
                        // then stops on its last loaded frame (Ruffle's
                        // determine_next_frame_avm1 checks has_end_tag only after
                        // the current frame reaches frames_loaded).
                        if (current >= double(total)) {
                            child->set("playing", false);
                        } else {
                            current = std::min(double(total), current +
                                double(simulationFrameSequence - lastSequence));
                        }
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
                // A bind-only input refresh can instantiate a clip immediately before
                // the next player frame. That next pass must run its frame-1 entry
                // before advancing the playhead, so reserve that sequence as the
                // entry pass; ordinary placements made during an advancing refresh
                // consume the current sequence instead.
                if (playheadJustStarted)
                    child->set("__timelineLastFrameSequence",
                               double(simulationFrameSequence + uint64_t(
                                   rootResumeFromStop && !advanceChildren)));
                else if (advanceChildren && simulationFrameSequence >= lastSequence)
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
                if (((NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE_RABBIT") &&
                      (id == 183 || id == 117)) ||
                     (NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE") &&
                     (id == 1982 || id == 451 || id == 450 || id == 9 ||
                      (id == 157 && NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE_TIMER")) ||
                      (NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE_PLAYER") &&
                       avmString(child->get("__timelineInstanceKey")).contains(
                           QStringLiteral("player"), Qt::CaseInsensitive))))) ||
                    ((id == 217 || id == 224) &&
                     NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE_MRS")) ||
                    ((id == 90 || id == 234 || id == 408 || id == 359) &&
                     NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE_LEO")) ||
                    ((id == 293 || id == 355 || id == 352 || id == 323 || id == 321 || id == 295) &&
                     NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE_GEN")))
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
            // The global AVM1 clip list advances placed hidden clips too;
            // visibility gates drawing and hit testing, not frame actions.
            const bool loadedTargetClip = std::any_of(
                avm1LoadedLevels.cbegin(), avm1LoadedLevels.cend(),
                [&child](const auto &level) {
                    return level.targetClip && level.targetObject == child;
                });
            // Loading into a MovieClip replaces its timeline data and children
            // (`MovieClip::replace_with_movie` in Ruffle), so the host sprite
            // must not recurse into the old definition after the loaded AvmSession
            // has taken ownership of the target's child timeline.
            if ((!onlySubtree || withinSubtree || child == onlySubtree ||
                 ancestors.contains(child.get())) && !loadedTargetClip)
                pendingRefresh.push_back(PendingRefresh{child, world, childTick,
                        withinSubtree || child == onlySubtree, placed,
                        freshPlayheadOnThisRefresh});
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
                    step.within, allowCachedChildren, step.scripts, forceFrameScripts);
            if (!step.child)
                return;
            const auto buttonId = uint16_t(std::clamp(
                avmNumber(step.child->get("characterId")), 0., 65535.));
            const auto buttonRecords = movie->buttonRecords.constFind(buttonId);
            if (buttonRecords == movie->buttonRecords.cend())
                return;
            const auto instanceKey = avmString(step.child->get("__timelineInstanceKey"));
            if (!avmTruthy(step.child->get("__timelineButtonStateNamesInitialized"))) {
                QSet<uint16_t> activeButtonOwners;
                countButtonNames(buttonId, instanceKey, 0, activeButtonOwners, step.child);
            }
            const auto state = movie->buttonInstanceVisualState(instanceKey, buttonId);
            syncLiveButtonStateNames(buttonId, instanceKey, step.child, state, 0);
            const auto parentPath = avmString(step.child->get("__timelineTargetPath"));
            QSet<QString> activeStateChildren;
            for (const auto &record : *buttonRecords) {
                if (!(record.stateFlags & state) || !record.characterId)
                    continue;
                activeStateChildren.insert(QStringLiteral("%1:%2")
                                               .arg(record.depth).arg(record.characterId));
            }
            // Button state MovieClips are real AVM1 clips. Ruffle creates them
            // when a state becomes active, runs frame 1 immediately, and leaves
            // them on the global clip execution list until that state goes away.
            // Keep live state children in the button's object tree so later frame
            // actions and nested placements get the same player passes.
            for (size_t childIndex = 0; childIndex < step.child->childCount();) {
                const auto stateChild = step.child->childAt(childIndex);
                if (!stateChild ||
                    !stateChild->contains(QStringLiteral("__timelineButtonStateDepth"))) {
                    ++childIndex;
                    continue;
                }
                const auto childDepth = uint16_t(std::clamp(
                    avmNumber(stateChild->get("__timelineButtonStateDepth")), 0., 65535.));
                const auto childCharacterId = uint16_t(std::clamp(
                    avmNumber(stateChild->get("characterId")), 0., 65535.));
                const auto identity = QStringLiteral("%1:%2")
                    .arg(childDepth).arg(childCharacterId);
                if (activeStateChildren.contains(identity)) {
                    ++childIndex;
                    continue;
                }
                queueAvm1TimelineStreamStopsSubtree(stateChild);
                unplaceTimelineSubtree(stateChild);
                step.child->removeChild(stateChild);
            }
            QSet<QString> processedStateChildren;
            for (const auto &record : *buttonRecords) {
                if (!(record.stateFlags & state) || !record.characterId)
                    continue;
                const auto recordIdentity = QStringLiteral("%1:%2")
                    .arg(record.depth).arg(record.characterId);
                if (processedStateChildren.contains(recordIdentity))
                    continue;
                processedStateChildren.insert(recordIdentity);
                const auto childKey = instanceKey + QStringLiteral(".button%1:%2")
                    .arg(record.depth).arg(record.characterId);
                const auto sprite = movie->sprites.constFind(record.characterId);
                const bool movieClipChild = sprite != movie->sprites.cend() &&
                    (!sprite->frames.empty() || !sprite->frameScripts.isEmpty());
                if (!movieClipChild && !movie->buttonRecords.contains(record.characterId))
                    continue;
                const auto stateHandleKey = QStringLiteral("__timelineButtonStateHandle_%1_%2")
                    .arg(record.depth).arg(record.characterId);
                auto childHandle = avmString(step.child->get(stateHandleKey));
                if (childHandle.isEmpty())
                    childHandle = allocateDetachedInstanceName(
                        QStringLiteral("button-state"), instanceKey, buttonId, 0,
                        record.depth, record.characterId, childKey);
                AvmObjectPtr stateChild;
                for (size_t childIndex = 0; childIndex < step.child->childCount(); ++childIndex) {
                    const auto candidate = step.child->childAt(childIndex);
                    if (!candidate ||
                        !candidate->contains(QStringLiteral("__timelineButtonStateDepth")) ||
                        uint16_t(std::clamp(
                            avmNumber(candidate->get("__timelineButtonStateDepth")),
                            0., 65535.)) != record.depth)
                        continue;
                    stateChild = candidate;
                    break;
                }
                if (stateChild &&
                    uint16_t(std::clamp(avmNumber(stateChild->get("characterId")),
                                        0., 65535.)) == record.characterId) {
                    uint64_t stateTick = uint64_t(std::max(
                        0., avmNumber(stateChild->get("currentFrame")) - 1.));
                    const auto stateSprite = movie->sprites.constFind(record.characterId);
                    if (stateSprite != movie->sprites.cend() &&
                        !stateSprite->frames.empty()) {
                        const auto total = stateSprite->frames.size();
                        auto current = std::clamp(avmNumber(stateChild->get("currentFrame")),
                                                  1., double(total));
                        const auto lastSequence = uint64_t(std::max(
                            0., avmNumber(stateChild->get("__timelineLastFrameSequence"))));
                        const auto execPassValue =
                            stateChild->get("__avm1ClipPlayingAtExecPass");
                        const bool playingAtExecPass =
                            std::holds_alternative<std::monostate>(execPassValue)
                                ? avmTruthy(stateChild->get("playing"))
                                : avmTruthy(execPassValue);
                        if (advanceChildren && playingAtExecPass &&
                            simulationFrameSequence > lastSequence) {
                            const auto frameDelta = simulationFrameSequence - lastSequence;
                            stateChild->set(
                                "__avm1ClipFrameEntries",
                                avmNumber(stateChild->get("__avm1ClipFrameEntries")) +
                                    double(frameDelta));
                            if (total == 1) {
                                stateChild->set("playing", false);
                            } else if (!stateSprite->hasEndTag) {
                                if (current >= double(total)) {
                                    stateChild->set("playing", false);
                                } else {
                                    current = std::min(double(total),
                                                       current + double(frameDelta));
                                }
                            } else {
                                current = double((uint64_t(current - 1.) + frameDelta) %
                                                 total + 1);
                            }
                            stateChild->set("currentFrame", current);
                        }
                        if (advanceChildren && simulationFrameSequence >= lastSequence)
                            stateChild->set("__timelineLastFrameSequence",
                                            double(simulationFrameSequence));
                        stateTick = uint64_t(current - 1.);
                    }
                    refresh(stateChild, step.world, stateTick, sessionTick, depth + 1,
                            false, allowCachedChildren, true, forceFrameScripts);
                    continue;
                }
                if (stateChild) {
                    queueAvm1TimelineStreamStopsSubtree(stateChild);
                    unplaceTimelineSubtree(stateChild);
                    step.child->removeChild(stateChild);
                }
                auto scriptClip = std::make_shared<AvmObject>();
                scriptClip->set("characterId", double(record.characterId));
                scriptClip->set("name", childHandle);
                scriptClip->set("parent", step.child);
                const auto buttonParentValue = step.child->get("parent");
                if (const auto parent = std::get_if<AvmObjectPtr>(
                        &buttonParentValue); parent && *parent)
                    scriptClip->set("_parent", *parent);
                scriptClip->set("currentFrame", 1.);
                scriptClip->set("playing", true);
                scriptClip->set("__timelineOwner", double(buttonId));
                scriptClip->set("__timelinePlaced", true);
                scriptClip->set("__timelineInstanceHandle", childHandle);
                scriptClip->set("__timelineInstanceKey", childKey);
                scriptClip->set("__timelineTargetPath",
                                parentPath.isEmpty()
                                    ? childHandle
                                    : parentPath + QLatin1Char('.') + childHandle);
                scriptClip->set("__timelineButtonStateDepth", double(record.depth));
                scriptClip->set("__timelinePlacementBirth", double(sessionTick));
                scriptClip->set("__timelinePlayheadStartTick", double(sessionTick));
                scriptClip->set("__timelinePlayheadStarted", true);
                scriptClip->set("__timelineLastFrameSequence",
                                double(simulationFrameSequence));
                scriptClip->set("__avm1ClipFrameEntries", 1.);
                scriptClip->set("__avm1ClipExecutionSequence",
                                double(nextAvm1ClipExecutionSequence()));
                scriptClip->set("__avm1ClipExecutionSequencePreassigned", true);
                initializeTimelineProperties(scriptClip, record.matrix, 1., false);
                step.child->addChild(scriptClip);
                if (movieClipChild) {
                    // `refreshBoundTimeline` updates bound instances but does not
                    // manufacture placements. Bind this new MovieClip's descendants
                    // before its frame-1 action, just as AvmSession::open does for clips
                    // that are present when the movie is first bound.
                    bindAvm1TimelineSubtree(scriptClip, record.characterId);
                    // On startup, AvmSession::open may bind the display list before
                    // running root DoActions that precede every placement. Do not
                    // run this state child's frame-1 actions in that bind-only
                    // pass: the reference queues them behind those root actions.
                    // Likewise, an interleaved startup/action refresh owns the
                    // entry queue and must enqueue this clip rather than execute it
                    // inline. Input-driven state changes after startup still enter
                    // immediately, after the event has changed the button state.
                    const bool queueStateEntry = avm1ForceQueueFrameEntry ||
                        (queueFrameScripts && avm1ActionExecutionDepth > 0);
                    const bool deferStateEntry = queueStateEntry ||
                        (!executeFrameScripts && !avm1StartupRootFrameActionsRun);
                    // An immediate or queued state entry must also enter its nested
                    // clips, even during a refresh that is otherwise bind-only.
                    // Keep a pure startup bind deferred until root startup actions run.
                    const bool forceStateChildScripts = queueStateEntry || !deferStateEntry;
                    if (!deferStateEntry) {
                        for (const auto &bytes : sprite->frameScripts.value(0)) {
                            const auto program = movie->avm1Program(bytes);
                            if (!executeActionRecords(program->instructions, {}, scriptClip)) {
                                paused = true;
                                pauseReason = PauseReason::Unsupported;
                                break;
                            }
                        }
                        if (!sprite->frameScripts.value(0).isEmpty())
                            scriptClip->set("__lastAvm1FrameScript", QStringLiteral("0"));
                    }
                    // A deferred entry is left unmarked for the later script pass;
                    // queued entries are collected by the same refresh below.
                    refresh(scriptClip, step.world, 0, sessionTick, depth + 1,
                            false, allowCachedChildren, true, forceStateChildScripts);
                }
            }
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
            const bool newlyPlaced = step.freshPlayhead || birth >= localTick;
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
                (!parentTimeline->frames.empty() ||
                 !parentTimeline->frameScripts.isEmpty()) &&
                timelineClipReachableFromRoot(parent, rootObject) &&
                avmTruthy(parent->get("__timelinePlayheadStarted"))) {
                auto scriptFrame = parentTimeline->frames.empty()
                                       ? uint64_t(0)
                                       : localTick % parentTimeline->frames.size();
                const bool terminalActionExecuted =
                    avmTruthy(parent->get("__timelineTerminalFrameActionExecuted")) &&
                    parentTimeline->frames.size() == 1 &&
                    !parentTimeline->frameScripts.value(1).isEmpty();
                const bool terminalActionPending =
                    parentTimeline->frames.size() == 1 &&
                    avmTruthy(parent->get("__timelineTerminalFrameActionPending")) &&
                    !parentTimeline->frameScripts.value(1).isEmpty();
                if (terminalActionExecuted)
                    scriptFrame = 1;
                if (terminalActionPending) {
                    scriptFrame = 1;
                    parent->set("__timelineTerminalFrameActionPending", false);
                    parent->set("__timelineTerminalFrameActionExecuted", true);
                    parent->set("__lastAvm1FrameScript", QString::number(scriptFrame));
                    parent->set("__timelineEntryMarkerSequence",
                                QString::number(avm1ActionSequenceId));
                    DeferredFrameScript deferred;
                    deferred.kind = DeferredFrameScript::Kind::Clip;
                    deferred.order = ++avm1DeferredFrameScriptOrder;
                    deferred.targetSession = this;
                    deferred.target = parent;
                    deferred.frameIndex = 1;
                    deferred.executionSequence = uint64_t(std::max(
                        0., avmNumber(parent->get("__avm1ClipExecutionSequence"))));
                    deferred.afterPlayerPass = true;
                    deferred.afterChildPass = true;
                    deferred.playerExecutionPass = true;
                    deferred.countPlayerFrameEntry = true;
                    avm1DeferredFrameScripts.push_back(std::move(deferred));
                    return;
                }
                if (!avm2Runtimes.empty()) {
                    avm2Runtimes.front()->executeTimelineFrame(parent, scriptFrame);
                } else if ((executeFrameScripts || forceFrameScripts) &&
                           avmString(parent->get("__lastAvm1FrameScript")) !=
                           QString::number(scriptFrame)) {
                    const bool firstFrameUnrun =
                        std::holds_alternative<std::monostate>(
                            parent->get("__lastAvm1FrameScript"));
                    parent->set("__lastAvm1FrameScript", QString::number(scriptFrame));
                    parent->set("__timelineEntryMarkerSequence",
                                QString::number(avm1ActionSequenceId));
                    const auto frameScripts = parentTimeline->frameScripts.value(scriptFrame);
                    if (NSR_TRACE_ENABLED("NSR_TRACE_AVM1_TIMELINE_SCRIPTS"))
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
                        auto entryOrder = ++regularFrameEntryOrder;
                        const auto placementOrder = uint64_t(std::max(
                            0., avmNumber(parent->get(
                                "__timelinePlacementAuthoredOrder"))));
                        if (childEntry && placementOrder)
                            entryOrder = placementOrder;
                        if (firstFrameUnrun &&
                            scriptFrame != 0 &&
                            !parentTimeline->frameScripts.value(0).isEmpty()) {
                            // A first refresh may be deferred until the placing
                            // root's DoAction has run. If the clip has already
                            // advanced by the time it enters the regular collector,
                            // retain its unrun frame-1 initialization before the
                            // currently reached frame action.
                            regularFrameEntries.push_back({parent, 0, sequence,
                                                          entryOrder, childEntry});
                        }
                        regularFrameEntries.push_back({parent, uint32_t(scriptFrame), sequence,
                                                      entryOrder, childEntry});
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
                        deferred.afterPlayerPass =
                            avm1DeferLoadedLevelFrameScriptsToHostPass;
                        deferred.afterChildPass =
                            avm1DeferLoadedLevelFrameScriptsToHostPass;
                        if (!levelSession) {
                            // Nested child entries inherit the tag position of
                            // their top-level root placement so root DoAction
                            // tags can interleave with nested frame actions.
                            auto rootPlacement = parent;
                            auto ownerValue = rootPlacement->get(QStringLiteral("parent"));
                            auto owner = std::get_if<AvmObjectPtr>(&ownerValue);
                            while (owner && *owner && *owner != rootObject) {
                                rootPlacement = *owner;
                                ownerValue = rootPlacement->get(QStringLiteral("parent"));
                                owner = std::get_if<AvmObjectPtr>(&ownerValue);
                            }
                            if (owner && *owner == rootObject) {
                                const auto rootPlacementTagOrder = uint64_t(std::max(
                                    0., avmNumber(rootPlacement->get(
                                            "__timelinePlacementTagOrder"))));
                                if (localTick == 0)
                                    deferred.frameTagOrder = rootPlacementTagOrder;
                                const auto rootPlacementBirth = uint64_t(std::max(
                                    0., avmNumber(rootPlacement->get(
                                            "__timelinePlacementBirth"))));
                                if (rootPlacementBirth == sessionTick) {
                                    deferred.rootPlacementBirth = rootPlacementBirth;
                                    deferred.rootPlacementTagOrder =
                                        rootPlacementTagOrder;
                                }
                            }
                        }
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
                        if (NSR_TRACE_ENABLED("NSR_TRACE_AVM1_ENTRY_QUEUE"))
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
                        if (!previousDefer && !avm1DrainingDeferredFrameScripts) {
                            if (NSR_TRACE_ENABLED("NSR_TRACE_AVM1_ENTRY_QUEUE"))
                                Logger::global().scoped("avm1.queue").debug(
                                    "drain-call caller=nestedTimelineRefresh sim=" +
                                    std::to_string(simulationFrameSequence) +
                                    " key=" + avmString(parent->get(
                                        "__timelineInstanceKey")).toStdString() +
                                    " frame=" + std::to_string(scriptFrame + 1) +
                                    " queued=" + std::to_string(avm1DeferredFrameScripts.size()) +
                                    " loadedQueued=" + std::to_string(
                                        avm1DeferredLoadedLevelFrameScripts.size()));
                            drainDeferredFrameScripts();
                        }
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
                AvmSession *session;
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
                    withinSubtree, false, runScripts, forceFrameScripts);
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
    // CloneSprite's subtree bind must not replace the owning level's playhead
    // with the frame-zero value used to enter the fresh clone.
    const auto subtreeRootFrame = onlySubtree && suppressPlacedEntryQueue
                                      ? std::optional<AvmValue>(rootObject->get("currentFrame"))
                                      : std::nullopt;
    auto rootTick = frame;
    const auto explicitlyNavigated = avmTruthy(rootObject->get("__timelineExplicitFrame"));
    const auto lastTick = uint64_t(std::max(
        0., avmNumber(rootObject->get("__timelineLastSessionTick"))));
    const bool hasLastTick = rootObject->contains("__timelineLastSessionTick");
    const bool playing = avmTruthy(rootObject->get("playing"));
    const bool resumedInCurrentPlayerFrame =
        rootObject == avm1Root &&
        rootObject->contains("__timelineResumeFrameSequence") &&
        avmNumber(rootObject->get("__timelineResumeFrameSequence")) ==
            double(simulationFrameSequence);
    // A loaded clip's goto sets the destination immediately. Once a later player frame
    // arrives, resume its ordinary playhead clock so its display-list refresh and frame
    // action entry advance together.
    if (levelSession && explicitlyNavigated && hasLastTick && playing && frame > lastTick) {
        rootObject->set("__timelineExplicitFrame", false);
        rootObject->set("__timelineLastSessionTick", double(frame));
    }
    if (avmTruthy(rootObject->get("__timelineExplicitFrame"))) {
        const auto total = std::max<size_t>(1, movie->timeline.frames.size());
        auto current = std::clamp(avmNumber(rootObject->get("currentFrame")), 1., double(total));
        if (NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE") && frame != lastTick)
            Logger::global().scoped("session.timeline").debug(
                "root refresh sessionFrame=" + std::to_string(frame) +
                " current=" + std::to_string(current) +
                " lastSessionFrame=" + std::to_string(lastTick) +
                " playing=" + (avmTruthy(rootObject->get("playing")) ? "1" : "0"));
        // A goto sets the clip's playhead immediately. On each later player frame, a playing clip
        // advances from that destination; its display-list refresh and frame-action entry must use
        // the same resulting frame. Loaded levels are MovieClips too, so holding their display
        // refresh at the explicit destination while `tick` advances runs actions against a stale
        // display list.
        if (hasLastTick && playing && frame > lastTick && !resumedInCurrentPlayerFrame)
            current = double((uint64_t(current - 1.) + frame - lastTick) % total + 1);
        rootObject->set("currentFrame", current);
        // Startup frame scripts can navigate before the initial frame-zero
        // display refresh. Preserve the seek's clock origin across that stale
        // refresh so the first real tick advances exactly once.
        if ((!hasLastTick || frame >= lastTick) && !resumedInCurrentPlayerFrame) {
            // A level can be sought by a startup frame script before its initial
            // player frame. Keep the seek origin one tick behind only while that
            // initial level frame is pending; ordinary level seeks must retain
            // their actual player-frame origin.
            const auto sessionTick = levelSession && avm1FirstLevelFramePending && frame > 0
                                         ? frame - 1
                                         : frame;
            rootObject->set("__timelineLastSessionTick", double(sessionTick));
        }
        rootTick = uint64_t(current - 1.);
    } else if (!movie->timeline.frames.empty()) {
        if (rootObject == avm1Root && !avmTruthy(rootObject->get("playing"))) {
            const auto total = std::max<size_t>(1, movie->timeline.frames.size());
            const auto current = std::clamp(avmNumber(rootObject->get("currentFrame")),
                                            1., double(total));
            rootObject->set("currentFrame", current);
            rootTick = uint64_t(current - 1.);
        } else {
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
    if (subtreeRootFrame)
        rootObject->set("currentFrame", *subtreeRootFrame);
    if (NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE"))
        Logger::global().scoped("session.timeline").debug(
            "root clock frame=" + std::to_string(frame) + " decodedTotal=" +
            std::to_string(movie->timeline.frames.size()) + " headerTotal=" +
            std::to_string(movie->swf.frames) + " rootTick=" + std::to_string(rootTick) +
            " playing=" + (avmTruthy(rootObject->get("playing")) ? "1" : "0"));
    profileTimelineTask(metrics.timelineRefreshWalkNanoseconds,
                        metrics.timelineRefreshWalkCalls,
                        [&] { refresh(rootObject, QTransform(), rootTick, frame, 0,
                                      false, true, true, false); });
    const auto rootFrameIndex = frame % std::max<size_t>(1, movie->timeline.frames.size());
    const auto rootScriptOrders = movie->timeline.frameScriptTagOrders.value(rootFrameIndex);
    if (collectRegularFrameEntries) {
        if (!regularFrameEntries.isEmpty()) {
            // A nested child's frame-1 entry borrows its parent's execution slot,
            // but Ruffle still honors their authored tag order: a placement before
            // the parent's DoAction runs first, and a later placement runs after it.
            const auto childEntryBeforeParentTag = [this](
                const RegularFrameEntry &childEntry,
                const RegularFrameEntry &parentEntry) -> std::optional<bool> {
                if (!childEntry.childEntry || childEntry.childEntry == parentEntry.childEntry ||
                    !childEntry.clip || !parentEntry.clip)
                    return std::nullopt;
                const auto parentValue = childEntry.clip->get(QStringLiteral("parent"));
                const auto childParent = std::get_if<AvmObjectPtr>(&parentValue);
                if (!childParent || *childParent != parentEntry.clip)
                    return std::nullopt;
                const auto childTagOrder = uint64_t(std::max(
                    0., avmNumber(childEntry.clip->get(
                            QStringLiteral("__timelinePlacementTagOrder")))));
                if (!childTagOrder)
                    return std::nullopt;
                const auto ownerId = uint16_t(std::clamp(
                    avmNumber(parentEntry.clip->get(QStringLiteral("characterId"))),
                    0., 65535.));
                const Timeline *timeline = ownerId == 0 ? &movie->timeline : nullptr;
                if (ownerId != 0) {
                    const auto sprite = movie->sprites.constFind(ownerId);
                    if (sprite != movie->sprites.cend())
                        timeline = &*sprite;
                }
                if (!timeline)
                    return std::nullopt;
                const auto frameScriptOrders =
                    timeline->frameScriptTagOrders.value(parentEntry.frameIndex);
                if (frameScriptOrders.isEmpty())
                    return std::nullopt;
                return childTagOrder < frameScriptOrders.front();
            };
            const bool useAuthoredHostEntryOrder = !levelSession;
            std::stable_sort(regularFrameEntries.begin(), regularFrameEntries.end(),
                             [&childEntryBeforeParentTag,
                              useAuthoredHostEntryOrder](const RegularFrameEntry &a,
                                                         const RegularFrameEntry &b) {
                                 if (a.sequence != b.sequence)
                                     return a.sequence > b.sequence;
                                 if (a.childEntry != b.childEntry) {
                                     if (useAuthoredHostEntryOrder) {
                                         if (a.childEntry) {
                                             if (const auto before = childEntryBeforeParentTag(a, b))
                                                 return *before;
                                         } else if (b.childEntry) {
                                             if (const auto before = childEntryBeforeParentTag(b, a))
                                                 return !*before;
                                         }
                                     }
                                     return !a.childEntry;
                                 }
                                 return a.order < b.order;
                             });
            for (const auto &entry : regularFrameEntries) {
                DeferredFrameScript deferred;
                deferred.kind = DeferredFrameScript::Kind::Clip;
                deferred.order = ++avm1DeferredFrameScriptOrder;
                deferred.targetSession = this;
                deferred.target = entry.clip;
                if (entry.childEntry) {
                    const auto parentValue = entry.clip->get(QStringLiteral("parent"));
                    const auto parent = std::get_if<AvmObjectPtr>(&parentValue);
                    if (parent)
                        deferred.navigationActionSource = *parent;
                }
                deferred.frameIndex = entry.frameIndex;
                deferred.executionSequence = entry.sequence;
                const auto entryOwnerValue = entry.clip->get("parent");
                const auto entryOwner = std::get_if<AvmObjectPtr>(&entryOwnerValue);
                const bool freshRootPlacement = entry.childEntry && entryOwner &&
                                                *entryOwner == rootObject;
                const bool topLevelEntry = entryOwner && *entryOwner == rootObject;
                // A newly placed child in a loaded level enters from its
                // PlaceObject tag while that level's root is running inside
                // the player's global clip pass. Host-root placements retain
                // their separate tag-order drain around the host DoActions.
                deferred.playerExecutionPass = collectRegularFrameEntries &&
                    (!freshRootPlacement || (levelSession && avm1ParentSession) ||
                     (!levelSession && topLevelEntry));
                deferred.countPlayerFrameEntry = !avmTruthy(
                    entry.clip->get(QStringLiteral("__timelineDynamicClone")));
                AvmObjectPtr rootPlacement = entry.clip;
                auto entryParentValue = rootPlacement->get(QStringLiteral("parent"));
                auto entryParent = std::get_if<AvmObjectPtr>(&entryParentValue);
                while (entryParent && *entryParent && *entryParent != rootObject) {
                    rootPlacement = *entryParent;
                    entryParentValue = rootPlacement->get(QStringLiteral("parent"));
                    entryParent = std::get_if<AvmObjectPtr>(&entryParentValue);
                }
                const auto rootPlacementBirth = uint64_t(std::max(
                    0., avmNumber(rootPlacement->get("__timelinePlacementBirth"))));
                const auto rootPlacementTagOrder = uint64_t(std::max(
                    0., avmNumber(rootPlacement->get("__timelinePlacementTagOrder"))));
                if (entryParent && *entryParent == rootObject &&
                    rootPlacementBirth == rootFrameIndex && rootPlacementTagOrder != 0 &&
                    !rootScriptOrders.isEmpty()) {
                    // Root tag order gates entries around the host DoAction. Once
                    // that boundary has passed, a fresh top-level clip participates
                    // in the same player queue as the existing siblings.
                    deferred.frameTagOrder = rootPlacementTagOrder;
                    deferred.rootPlacementBirth = rootPlacementBirth;
                    deferred.rootPlacementTagOrder = rootPlacementTagOrder;
                }
                // Entries discovered while a deferred destination is being
                // bound were outside the player's clip-list snapshot.
                deferred.afterPlayerPass = deferred.afterPlayerPass ||
                                           avm1DrainingDeferredFrameScripts ||
                                           avm1DeferLoadedLevelFrameScriptsToHostPass;
                if (NSR_TRACE_ENABLED("NSR_TRACE_AVM1_ENTRY_QUEUE"))
                    Logger::global().scoped("avm1.queue").debug(
                        "push order=" + std::to_string(deferred.order) +
                        " source=regular key=" +
                        avmString(entry.clip->get("__timelineInstanceKey")).toStdString() +
                        " sim=" + std::to_string(simulationFrameSequence) +
                        " frame=" + std::to_string(entry.frameIndex + 1) +
                        " birth=" + std::to_string(uint64_t(std::max(
                            0., avmNumber(entry.clip->get("__timelinePlacementBirth"))))) +
                        " execSequence=" + std::to_string(entry.sequence) +
                        " tagOrder=" + std::to_string(deferred.frameTagOrder) +
                        " afterChild=" + std::to_string(deferred.afterChildPass) +
                        " afterPlayer=" + std::to_string(deferred.afterPlayerPass) +
                        " execPass=" + std::to_string(deferred.playerExecutionPass ? 1 : 0) +
                        " queue=" + std::to_string(reinterpret_cast<uintptr_t>(this)));
                avm1DeferredFrameScripts.push_back(deferred);
            }
        }
        if (!deferFrameScriptDrain && !avm1DeferFrameScriptDrain)
            drainDeferredFrameScripts();
    }
    // The stage's bounds pair answers its current display list, not the header RECT:
    // the reference's node.bounds(BoundsMode::Script) for a movie clip unions the
    // placed children's active-frame bounds through their placement matrices (leo56's
    // `_root` answers 789.1 px of content against a 400 px RECT; two 40 px boxes at
    // x=0 and x=100 union to 140 px; an all-empty display answers 0).
    if (rootObject == avm1Root) {
        // The reference's node.bounds(BoundsMode::Script) recurses through the
        // display list, composing each child's 16.16 matrix into the chain
        // (`*matrix * child.base().matrix()`) and mapping each node's SELF
        // bounds through the composed matrix before unioning — so the
        // translation is Twips-rounded at every level, and a container
        // contributes its children's mapped AABBs, not its own static
        // character box.
        const auto isPlaced = [](const AvmObjectPtr &child) {
            return child && (avmTruthy(child->get("__timelinePlaced")) ||
                             avmTruthy(child->get("__timelineDynamicClone")));
        };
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
                // A sprite is a container whose own character box is empty in
                // this model; the reference's bounds() unions the LIVE child
                // display list. Folding the character's authored frames here
                // keeps a stopped container's stale art in the pair (cf27: the
                // child advances to frame 2 while the parent sits on frame 1).
                const bool container = movie && movie->sprites.contains(characterId);
                if (!container) {
                    const auto bounds = movie->characterBounds(
                        characterId, uint64_t(currentFrame - 1.),
                        avmString(parent->get("__timelineInstanceKey")));
                    if (!bounds.isEmpty()) {
                        const std::array<QPointF, 4> corners = {
                            QPointF(bounds.left(), bounds.top()),
                            QPointF(bounds.right(), bounds.top()),
                            QPointF(bounds.left(), bounds.bottom()),
                            QPointF(bounds.right(), bounds.bottom())};
                        for (const auto &corner : corners) {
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
                }
                if (depth >= 32)
                    return;
                for (size_t i = 0; i < parent->childCount(); ++i) {
                    const auto child = parent->childAt(i);
                    if (!isPlaced(child))
                        continue;
                    walk(child, chain.mul(localMatrix(child)), acc, depth + 1);
                }
            };
        BoundsAcc stage;
        walk(rootObject, DisplayMatrix{}, stage, 0);
        const auto stageWidth = stage.set ? double(stage.maxX - stage.minX) / 20. : 0.;
        const auto stageHeight = stage.set ? double(stage.maxY - stage.minY) / 20. : 0.;
        rootObject->set("__timelineAvm1BoundsWidth", stageWidth);
        rootObject->set("__timelineAvm1BoundsHeight", stageHeight);
#if defined(NSR_ENABLE_DIAGNOSTICS) && NSR_ENABLE_DIAGNOSTICS
        rootObject->set("__timelineDebugBoundsWidth", stageWidth);
        rootObject->set("__timelineDebugBoundsHeight", stageHeight);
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
#endif
        // Accumulate each node's self-bounds into all live ancestors during one
        // traversal. Each ancestor uses the exact composed DisplayMatrix chain
        // and Twips corner rounding that `walk` uses, including its 32-level
        // relative depth limit. Debug builds also compare these results with the
        // retained direct fold below.
        constexpr unsigned maxInstanceBoundsDepth = 32;
        constexpr unsigned maxBoundsWalkDepth = maxInstanceBoundsDepth * 2;
        std::array<std::array<DisplayMatrix, maxBoundsWalkDepth + 1>,
                   maxBoundsWalkDepth + 1> relativeChains{};
        std::array<BoundsAcc *, maxBoundsWalkDepth + 1> activeAccumulators{};
        std::function<void(const AvmObjectPtr &, unsigned)> stampInstanceBoundsOnce =
            [&](const AvmObjectPtr &parent, unsigned depth) {
                if (depth >= maxBoundsWalkDepth)
                    return;
                for (size_t i = 0; i < parent->childCount(); ++i) {
                    const auto child = parent->childAt(i);
                    if (!isPlaced(child))
                        continue;
                    const auto childDepth = depth + 1;
                    const auto local = localMatrix(child);
                    const auto firstAncestor = childDepth > maxInstanceBoundsDepth
                                                   ? childDepth - maxInstanceBoundsDepth
                                                   : 1u;
                    for (unsigned ancestor = firstAncestor;
                         ancestor < childDepth && ancestor <= maxInstanceBoundsDepth;
                         ++ancestor)
                        relativeChains[ancestor][childDepth] =
                            relativeChains[ancestor][childDepth - 1].mul(local);
                    relativeChains[childDepth][childDepth] = local;

                    BoundsAcc instanceAcc;
                    if (childDepth <= maxInstanceBoundsDepth)
                        activeAccumulators[childDepth] = &instanceAcc;
                    const auto characterId = uint16_t(std::clamp(
                        avmNumber(child->get("characterId")), 0., 65535.));
                    const auto currentFrame = std::max(
                        1., avmNumber(child->get("currentFrame")));
                    const bool container = movie && movie->sprites.contains(characterId);
                    if (!container) {
                        const auto bounds = movie->characterBounds(
                            characterId, uint64_t(currentFrame - 1.),
                            avmString(child->get("__timelineInstanceKey")));
                        if (!bounds.isEmpty()) {
                            const std::array<QPointF, 4> corners = {
                                QPointF(bounds.left(), bounds.top()),
                                QPointF(bounds.right(), bounds.top()),
                                QPointF(bounds.left(), bounds.bottom()),
                                QPointF(bounds.right(), bounds.bottom())};
                            for (unsigned ancestor = firstAncestor;
                                 ancestor <= childDepth &&
                                 ancestor <= maxInstanceBoundsDepth;
                                 ++ancestor) {
                                auto *acc = activeAccumulators[ancestor];
                                if (!acc)
                                    continue;
                                const auto &chain = relativeChains[ancestor][childDepth];
                                for (const auto &corner : corners) {
                                    const auto cornerX = std::int32_t(
                                        std::llround(corner.x() * 20.));
                                    const auto cornerY = std::int32_t(
                                        std::llround(corner.y() * 20.));
                                    const auto mappedX = qint64(chain.mapX(cornerX, cornerY));
                                    const auto mappedY = qint64(chain.mapY(cornerX, cornerY));
                                    if (!acc->set) {
                                        acc->minX = acc->maxX = mappedX;
                                        acc->minY = acc->maxY = mappedY;
                                        acc->set = true;
                                    } else {
                                        acc->minX = std::min(acc->minX, mappedX);
                                        acc->maxX = std::max(acc->maxX, mappedX);
                                        acc->minY = std::min(acc->minY, mappedY);
                                        acc->maxY = std::max(acc->maxY, mappedY);
                                    }
                                }
                            }
                        }
                    }
                    stampInstanceBoundsOnce(child, childDepth);
                    if (childDepth <= maxInstanceBoundsDepth) {
                        child->set("__timelineAvm1BoundsWidth", instanceAcc.set
                            ? double(instanceAcc.maxX - instanceAcc.minX) / 20. : 0.);
                        child->set("__timelineAvm1BoundsHeight", instanceAcc.set
                            ? double(instanceAcc.maxY - instanceAcc.minY) / 20. : 0.);
                        activeAccumulators[childDepth] = nullptr;
                    }
                }
            };
        stampInstanceBoundsOnce(rootObject, 0);
        // The AVM `_width`/`_height` getters answer local_bounds — the node's OWN
        // matrix composed into the live child chain — while the debug surface's
        // per-node pair answers bounds() with an identity chain (the reference
        // worker's `node.bounds(BoundsMode::Script)`).
#if defined(NSR_ENABLE_DIAGNOSTICS) && NSR_ENABLE_DIAGNOSTICS
        // Keep the direct diagnostic fold: it also stamps the independent
        // identity-chain bounds, global positions, and child-list scalars.
        std::function<void(const AvmObjectPtr &, const DisplayMatrix &, unsigned)> stampInstanceBounds =
            [&](const AvmObjectPtr &parent, const DisplayMatrix &chain, unsigned depth) {
                if (depth >= 32)
                    return;
                for (size_t i = 0; i < parent->childCount(); ++i) {
                    const auto child = parent->childAt(i);
                    if (!isPlaced(child))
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
                    const auto expectedWidth = scriptAcc.set
                        ? double(scriptAcc.maxX - scriptAcc.minX) / 20. : 0.;
                    const auto expectedHeight = scriptAcc.set
                        ? double(scriptAcc.maxY - scriptAcc.minY) / 20. : 0.;
                    Q_ASSERT(avmNumber(child->get("__timelineAvm1BoundsWidth")) == expectedWidth);
                    Q_ASSERT(avmNumber(child->get("__timelineAvm1BoundsHeight")) == expectedHeight);
                    child->set("__timelineAvm1BoundsWidth", scriptAcc.set ?
                        double(scriptAcc.maxX - scriptAcc.minX) / 20. : 0.);
                    child->set("__timelineAvm1BoundsHeight", scriptAcc.set ?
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
#endif
        // The level session's own root IS the loaded level's clip, and its scalars are what the
        // host publishes under `avm1.clip._levelN`, so the count answers here; the stage root is
        // skipped because tests/runtime_tests.cpp pins ActionEnumerate over the root's enumerable
        // AVM1 keys.
        // The root object's own enumerable key set is pinned by tests/runtime_tests.cpp, so the
        // level clips below are stamped from the host's level map instead.
#if defined(NSR_ENABLE_DIAGNOSTICS) && NSR_ENABLE_DIAGNOSTICS
        for (auto it = avm1LoadedLevels.cbegin(); it != avm1LoadedLevels.cend(); ++it)
            if (it->levelObject)
                stampChildSurface(it->levelObject);
#endif
        if (NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE"))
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
            if (NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE"))
                Logger::global().scoped("session.timeline").debug(
                    "override refresh MISS key=" + entry.instanceKey.toStdString() +
                    " present=" +
                    (overrideIt == timelineFrameOverrides.end() ? "n" : "y"));
            continue;
        }
        TimelineRenderOverride refreshed;
        timelineMatrix(entry.base, entry.alpha, entry.visible, entry.instance, refreshed);
        if (!refreshed.matrix) {
            if (NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE"))
                Logger::global().scoped("session.timeline").debug(
                    "override refresh no-matrix key=" + entry.instanceKey.toStdString() +
                    " props=" + std::to_string(avmNumber(entry.instance->get("x"))) + "," +
                    std::to_string(avmNumber(entry.instance->get("y"))));
            continue;
        }
        if (NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE"))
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
        const auto cached = cachedDisplayMatrix(entry.instance);
        overrideIt->matrix = cached ? *cached : *refreshed.matrix;
    }
    // Keep the runtime clone list free of detached clips. Active clone playheads
    // and frame actions are handled in the same regular frame-entry collection
    // as authored clips; this list only retains live clones between refreshes.
    // A clone detached by RemoveSprite or a depth replacement answers a null
    // parent property (AvmObject::removeChild clears it), so it can be discarded.
    if ((advanceChildren || publishDynamicClones) && !onlySubtree) {
        for (auto cloneIt = avm1DynamicClones.begin(); cloneIt != avm1DynamicClones.end();) {
            const auto clone = cloneIt->lock();
            const auto parentValue = clone ? clone->get("parent") : AvmValue{};
            if (!clone || !std::get_if<AvmObjectPtr>(&parentValue))
                cloneIt = avm1DynamicClones.erase(cloneIt);
            else {
                if (NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE"))
                    Logger::global().scoped("session.clone.walk").debug(
                        "prefix=runtime:" +
                        std::to_string(uint16_t(std::clamp(
                            avmNumber(clone->get(QStringLiteral("characterId"))), 0., 65535.))) +
                        ":" + std::to_string(qint64(avmNumber(clone->get(
                            QStringLiteral("__timelineDepth"))))) +
                        " birth=" + std::to_string(avmNumber(clone->get(
                            QStringLiteral("__runtimeSubtreeSequence")))) +
                        " seq=" + std::to_string(simulationFrameSequence));
                ++cloneIt;
            }
        }
    }
    if (stageRoot) {
        if (!avmTruthy(rootObject->get("playing")))
            avm1RootStoppedSinceLastResume = true;
        else if (rootResumeFromStop && advanceChildren)
            avm1RootStoppedSinceLastResume = false;
    }
    ++renderRevision;
}
} // namespace nsr
