#include "session_avm1_actions_helpers.h"

#include "avm1_vm_ops.h"
#include "avm2.h"
#include "logger.h"
#include "reader.h"
#include "avm_session.h"
#include "avm_session_helpers.h"
#include <QFileInfo>
#include <QRegularExpression>
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <iterator>
#include <limits>
#include <stdexcept>


namespace nsr {

void AvmSession::queueAvm1TimelineStreamStops(const AvmObjectPtr &target) {
    if (!movie || !target)
        return;
    const QVector<uint16_t> *streamIds = nullptr;
    if (target == avm1Root) {
        streamIds = &movie->timeline.streamSoundIndices;
    } else {
        const auto characterId = uint16_t(std::clamp(
            avmNumber(target->get("characterId")), 0., 65535.));
        const auto sprite = movie->sprites.constFind(characterId);
        if (!characterId || sprite == movie->sprites.cend())
            return;
        streamIds = &sprite->streamSoundIndices;
    }
    for (const auto streamId : *streamIds) {
        if (streamId >= movie->streamSounds.size() ||
            !activeTimelineStreams.remove(streamId))
            continue;
        SoundEvent event;
        event.action = QStringLiteral("stopStream");
        event.assetId = streamId;
        event.stream = true;
        timelineSoundEvents.push_back(std::move(event));
    }
}

bool AvmSession::navigateAvm1LoadedLevel(
    AvmSession &loaded, int levelId, const QString &levelName,
    const QString &targetPath, const AvmObjectPtr &target,
    const AvmValue &frameValue, bool play) {
    std::optional<uint64_t> destination;
    if (const auto label = std::get_if<QString>(&frameValue)) {
        destination = loaded.movie->frameIndexForLabel(*label);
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
            levelName.toStdString());
        return false;
    }
    loaded.queueAvm1TimelineStreamStops(loaded.avm1Root);
    // A resolved seek into the level is the host telling the level to play;
    // that is the only event that lets its artwork composite (vanilla keeps a
    // loaded level at frame 0 until such a navigation).
    if (auto levelIt = avm1LoadedLevels.find(levelId); levelIt != avm1LoadedLevels.end())
        levelIt->navigated = true;
    if (auto levelIt = avm1LoadedLevels.find(levelId); levelIt != avm1LoadedLevels.end())
        levelIt->lastNavigationEntryHostSequence = simulationFrameSequence;
    if (NSR_TIMING_ENABLED("NSR_PROFILE_AVM1_OPCODE_COSTS"))
        Logger::global().scoped("avm1.navigation.profile").debug(
            "level target=" + targetPath.toStdString() +
            " from=" + std::to_string(loaded.tick + 1) +
            " to=" + std::to_string(*destination + 1) +
            " play=" + std::to_string(play));
    // The visit that INSTANTIATED the level already passed it in the clip_exec_list snapshot, so a
    // `GotoFrame` in that same block cannot move the new clip's playhead: it is the current-frame case
    // (which still sets `playing` and binds the frame the clip IS on), and the level advances from its
    // next processed player frame - `tests/fixtures/host-plays-level-children.swf` answers `avm1.clip.
    // _level3.currentFrame` 1 and `avm1.clip._level3.childCount` 0 at host tick 1 (debug-tmp/duel-level-
    // phase-trace.txt), rabbitkiller's `_level2.currentFrame` 1 at its `0x8a` first_div line.
    if (loaded.avm1LevelInstantiatedThisVisit)
        return navigateAvm1LoadedLevelAtCurrentFrame(loaded, target, play);
    if (!loaded.movie->actionScript3 && loaded.tick == *destination)
        return navigateAvm1LoadedLevelAtCurrentFrame(loaded, target, play);
    return enterAvm1LoadedLevelDestination(
        loaded, levelId, levelName, target, *destination, play);
}

bool AvmSession::enterAvm1LoadedLevelDestination(
    AvmSession &loaded, int levelId, const QString &levelName,
    const AvmObjectPtr &target, uint64_t destination, bool play) {
    loaded.tick = destination;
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
    if (avm1ActionExecutionDepth > 0) {
        DeferredFrameScript deferred;
        deferred.kind = DeferredFrameScript::Kind::Level;
        deferred.order = ++avm1DeferredFrameScriptOrder;
        deferred.rootFrame = destination;
        deferred.levelId = levelId;
        deferred.afterChildPass = true;
        if (NSR_TRACE_ENABLED("NSR_TRACE_AVM1_ENTRY_QUEUE"))
            Logger::global().scoped("avm1.queue").debug(
                "push source=level-target level=" + std::to_string(levelId) +
                " frame=" + std::to_string(destination + 1) +
                " sequence=" + std::to_string(simulationFrameSequence) +
                " afterChild=" + std::to_string(deferred.afterChildPass ? 1 : 0) +
                " queue=" + std::to_string(reinterpret_cast<uintptr_t>(this)));
        avm1DeferredFrameScripts.push_back(deferred);
    }
    // Bind the destination display list now, but leave its clip entries queued:
    // the loaded level's destination DoAction is already in the host action FIFO
    // and must run before newly bound child clips from that destination.
    loaded.refreshBoundTimeline(loaded.tick, true, {}, true, false, UINT64_MAX, false, true);
    loaded.queueFrameSounds(loaded.tick, true);
    loaded.paused = !play;
    loaded.pauseReason = play ? PauseReason::Runner : PauseReason::Game;
    if (++loaded.avm1NavigationDepth > 16) {
        --loaded.avm1NavigationDepth;
        loaded.paused = true;
        loaded.pauseReason = PauseReason::Unsupported;
        return false;
    }
    auto *host = loaded.avm1ParentSession;
    bool alreadyEnteredThisHostFrame = false;
    if (host) {
        auto levelState = host->avm1LoadedLevels.find(levelId);
        alreadyEnteredThisHostFrame =
            levelState != host->avm1LoadedLevels.end() &&
            (levelState->lastHostSequence >= host->simulationFrameSequence ||
             levelState->lastNavigationEntryHostSequence ==
                 host->simulationFrameSequence);
    }
    // A level is visited through the host's clip execution list after the
    // host frame's action records finish. Seeking it here updates its
    // playhead, but must not synchronously re-enter its frame block.
    const bool entered = alreadyEnteredThisHostFrame || host ||
                         loaded.runFrameScript(loaded.tick, false);
    --loaded.avm1NavigationDepth;
    if (!entered) {
        loaded.paused = true;
        loaded.pauseReason = PauseReason::Unsupported;
    }
    Logger::global().scoped("avm1.level").debug(
        "level navigation " + levelName.toStdString() +
        " frame=" + std::to_string(loaded.tick + 1) +
        (play ? " playing" : " stopped"));
    return entered;
}

bool AvmSession::navigateAvm1LoadedLevelAtCurrentFrame(
    AvmSession &loaded, const AvmObjectPtr &target, bool play) {
    // A seek whose destination IS the level's stored tick is still a RESOLVED navigation:
    // the reference's goto path runs that frame's placement commands even when the playhead
    // does not move (`../RuffleTrace core/src/avm1/activation.rs:1480-1496 ActionGotoFrame`
    // -> `core/src/display_object/movie_clip.rs:903-950` goto runs the placements), so the
    // level's display list binds here and its content answers in this host frame -
    // `host-regeturl-level-playing-demo.swf` answers `avm1.clip._level3.width`/`height` 40
    // with `_level3.currentFrame` 1 at the first host tick while NSR answered 0/0 (debug-tmp
    // /sweep-levelids4.txt). Only the display list binds: the frame's ACTIONS stay in the
    // deferred Level entry queued by `loadAvm1Level`, which is that level's sole entry.
    if (!loaded.avm1FirstLevelFramePending)
        loaded.refreshBoundTimeline(loaded.tick, false);
    if (loaded.avm1Root)
        loaded.avm1Root->set("playing", play);
    target->set("playing", play);
    loaded.paused = !play;
    loaded.pauseReason = play ? PauseReason::Runner : PauseReason::Game;
    return true;
}

bool AvmSession::navigateAvm1Child(
    const AvmObjectPtr &target, const AvmValue &frameValue, bool play,
    const AvmObjectPtr &baseExecutionTarget) {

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
    if (levelOk) {
        for (auto *owner = this; owner; owner = owner->avm1ParentSession) {
            auto pending = owner->avm1LoadedLevels.find(levelId);
            if (pending == owner->avm1LoadedLevels.end() || !pending->pending)
                continue;
            pending->navigated = true;
            pending->lastNavigationEntryHostSequence = owner->simulationFrameSequence;
            if (pending->levelObject)
                pending->levelObject->set("playing", play);
            return true;
        }
    }
    auto *targetSession = levelOk ? findLoadedAvm1LevelSession(levelId)
                                  : findAvm1TargetSession(target);
    if (!targetSession)
        targetSession = this;
    if (!targetSession->movie)
        return false;

    if (levelOk)
        return navigateAvm1LoadedLevel(*targetSession, levelId,
                                       levelMatch.captured(0), targetPath,
                                       target, frameValue, play);

    return navigateAvm1Sprite(targetSession, target, frameValue, play,
                               baseExecutionTarget, targetPath);
}

void AvmSession::reorderAvm1GotoBindEntries(
    QVector<DeferredFrameScript> &queue, uint64_t destinationEntryOrder,
    uint64_t destinationFrame, const AvmObjectPtr &target) {
    qsizetype destinationIndex = -1;
    for (qsizetype index = 0; index < queue.size(); ++index) {
        if (queue[index].order == destinationEntryOrder) {
            destinationIndex = index;
            break;
        }
    }
    if (destinationIndex < 0)
        return;
    const auto actionTarget = queue[destinationIndex].navigationActionTarget;
    const auto actionFrame = queue[destinationIndex].navigationActionFrame;
    const auto destinationEntry = queue[destinationIndex];
    if (destinationEntry.playerExecutionPass &&
        destinationEntry.playerPassDestinationEntry) {
        for (auto &entry : queue) {
            if (entry.order <= destinationEntryOrder ||
                !entry.hasPlacementBirth || !entry.target ||
                !entry.placementOwner)
                continue;
            auto topChild = entry.target;
            auto parentValue = topChild->get(QStringLiteral("parent"));
            auto parentObject = std::get_if<AvmObjectPtr>(&parentValue);
            auto parent = parentObject ? *parentObject : AvmObjectPtr{};
            while (parent && parent != target) {
                topChild = parent;
                parentValue = topChild->get(QStringLiteral("parent"));
                parentObject = std::get_if<AvmObjectPtr>(&parentValue);
                parent = parentObject ? *parentObject : AvmObjectPtr{};
            }
            const auto placementBirth = avmNumber(
                topChild->get(QStringLiteral("__timelinePlacementBirth")));
            if (parent != target || placementBirth > double(destinationFrame))
                continue;
            entry.playerExecutionPass = true;
            entry.playerPassDestinationEntry = true;
            entry.playerPassDestinationParentOrder = destinationEntryOrder;
            // Existing entries and placements born before this destination run
            // ahead of its DoAction. A fresh placement born on the destination
            // frame runs after that DoAction, matching Ruffle's player queue.
            entry.playerPassDestinationChildBeforeParent =
                !(entry.freshPlacementEntry &&
                  placementBirth == double(destinationFrame));
            std::vector<uint64_t> reversedPath;
            auto pathClip = entry.target;
            while (pathClip && pathClip != target) {
                const auto tagOrderValue = pathClip->get(
                    QStringLiteral("__timelinePlacementTagOrder"));
                const auto tagOrder = std::get_if<double>(&tagOrderValue);
                const auto pathOrder = tagOrder
                                           ? *tagOrder
                                           : avmNumber(pathClip->get(
                                                 QStringLiteral("__timelineDepth")));
                reversedPath.push_back(uint64_t(std::max(0., pathOrder)));
                const auto pathParentValue = pathClip->get(QStringLiteral("parent"));
                const auto pathParent = std::get_if<AvmObjectPtr>(&pathParentValue);
                pathClip = pathParent ? *pathParent : AvmObjectPtr{};
            }
            if (pathClip == target) {
                std::reverse(reversedPath.begin(), reversedPath.end());
                entry.playerPassDestinationPlacementPath = std::move(reversedPath);
            }
            entry.executionSequence = destinationEntry.executionSequence;
            entry.navigationActionSource = destinationEntry.navigationActionSource;
        }
    }
    if (actionTarget && actionTarget != target) {
        // The reference drains a placed child's subtree before the parent's
        // next placement, while preserving direct siblings' authored tag order.
        using PlacementOrderPath = std::vector<uint64_t>;
        const auto placementOrderPath =
            [actionTarget](const AvmObjectPtr &object)
                -> std::optional<std::pair<PlacementOrderPath, AvmObjectPtr>> {
            PlacementOrderPath reversed;
            auto current = object;
            AvmObjectPtr topChild;
            while (current && current != actionTarget) {
                topChild = current;
                const auto tagOrderValue = current->get(
                    QStringLiteral("__timelinePlacementTagOrder"));
                const auto tagOrder = std::get_if<double>(&tagOrderValue);
                const auto order = tagOrder
                                       ? *tagOrder
                                       : avmNumber(current->get(
                                             QStringLiteral("__timelineDepth")));
                reversed.push_back(uint64_t(std::max(0., order)));
                const auto parentValue = current->get(QStringLiteral("parent"));
                const auto parent = std::get_if<AvmObjectPtr>(&parentValue);
                current = parent ? *parent : AvmObjectPtr{};
            }
            if (current != actionTarget)
                return std::nullopt;
            std::reverse(reversed.begin(), reversed.end());
            return std::make_pair(std::move(reversed), topChild);
        };
        const auto destinationPath = placementOrderPath(target);
        if (destinationPath) {
            const auto belongsToActionFrame =
                [actionTarget, actionFrame, &placementOrderPath](
                    const DeferredFrameScript &entry) {
                    if (!entry.hasPlacementBirth || !entry.target ||
                        !entry.placementOwner)
                        return false;
                    const auto path = placementOrderPath(entry.target);
                    if (!path || !path->second)
                        return false;
                    return avmNumber(path->second->get(
                               QStringLiteral("__timelinePlacementBirth"))) ==
                           double(actionFrame);
                };
            struct OrderedEntry {
                DeferredFrameScript entry;
                PlacementOrderPath path;
            };
            QVector<OrderedEntry> beforeEntries;
            QVector<OrderedEntry> afterEntries;
            QVector<qsizetype> beforeSlots;
            QVector<qsizetype> afterSlots;
            for (qsizetype index = 0; index < queue.size(); ++index) {
                const auto &entry = queue[index];
                if (!entry.hasPlacementBirth ||
                    entry.order == destinationEntryOrder ||
                    !entry.target || !belongsToActionFrame(entry))
                    continue;
                const auto path = placementOrderPath(entry.target);
                if (!path)
                    continue;
                auto &entries = entry.order < destinationEntryOrder
                                    ? beforeEntries
                                    : afterEntries;
                auto &slots = entry.order < destinationEntryOrder
                                  ? beforeSlots
                                  : afterSlots;
                slots.push_back(index);
                entries.push_back({entry, path->first});
            }
            const auto sortGroup = [&](QVector<OrderedEntry> &entries,
                                       const QVector<qsizetype> &slots,
                                       const char *phase) {
                std::sort(entries.begin(), entries.end(),
                          [](const OrderedEntry &a, const OrderedEntry &b) {
                              if (a.path != b.path)
                                  return std::lexicographical_compare(
                                      a.path.begin(), a.path.end(),
                                      b.path.begin(), b.path.end());
                              return a.entry.order < b.entry.order;
                          });
                if (NSR_TRACE_ENABLED("NSR_TRACE_AVM1_ENTRY_QUEUE")) {
                    std::string detail =
                        "goto-bind-order phase=" + std::string(phase) +
                        " parent=" +
                        avmString(actionTarget->get(
                                      QStringLiteral("__timelineInstanceKey")))
                            .toStdString() +
                        " frame=" + std::to_string(actionFrame) +
                        " target=" +
                        avmString(target->get(
                                      QStringLiteral("__timelineInstanceKey")))
                            .toStdString() +
                        " entries=" + std::to_string(entries.size());
                    for (const auto &entry : entries)
                        detail += " -> " +
                                  avmString(entry.entry.target->get(
                                                QStringLiteral(
                                                    "__timelineInstanceKey")))
                                      .toStdString();
                    Logger::global().scoped("avm1.queue").debug(detail);
                }
                for (qsizetype index = 0; index < entries.size(); ++index)
                    queue[slots[index]] = entries[index].entry;
            };
            sortGroup(beforeEntries, beforeSlots, "before");
            sortGroup(afterEntries, afterSlots, "after");
        }
    }
    QVector<DeferredFrameScript> reordered;
    reordered.reserve(queue.size() - destinationIndex);
    const auto bornBeforeDestination = [destinationFrame, target](
                                           const DeferredFrameScript &entry) {
        // Only births in the seeked clip's OWN timeline are comparable with
        // the destination frame. A nested child's placement birth is local
        // to its placing sprite (SnakeMania's head/body are born on snake1
        // frame 1, not game frame 1), so it keeps its FIFO position after
        // the destination entry and after its placing parent's entry.
        return entry.hasPlacementBirth && entry.placementOwner == target &&
               entry.placementBirth < destinationFrame;
    };
    for (qsizetype index = destinationIndex + 1; index < queue.size(); ++index)
        if (bornBeforeDestination(queue[index]))
            reordered.push_back(queue[index]);
    reordered.push_back(queue[destinationIndex]);
    for (qsizetype index = destinationIndex + 1; index < queue.size(); ++index)
        if (!bornBeforeDestination(queue[index]))
            reordered.push_back(queue[index]);
    for (qsizetype index = 0; index < reordered.size(); ++index)
        queue[destinationIndex + index] = reordered[index];
}

bool AvmSession::navigateAvm1Sprite(
    AvmSession *targetSession, const AvmObjectPtr &target,
    const AvmValue &frameValue, bool play,
    const AvmObjectPtr &baseExecutionTarget, const QString &targetPath) {
    const auto characterId = uint16_t(std::clamp(
        avmNumber(target->get("characterId")), 0., 65535.));
    const auto sprite = targetSession->movie->sprites.constFind(characterId);
    if (!characterId || sprite == targetSession->movie->sprites.cend() ||
        sprite->frames.empty())
        return false;
    const auto resolvedDestination =
        avm1_action_helpers::resolveAvm1SpriteDestination(
            *sprite, frameValue, targetSession->movie->actionScript3);
    const auto destination = resolvedDestination.index;
    const auto destinationClamped = resolvedDestination.clamped;
    if (!destination || *destination >= sprite->frames.size()) {
        Logger::global().scoped("session.timeline").debug(
            "ignored unresolved child frame target " + avmString(frameValue).toStdString() +
            " on " + targetPath.toStdString());
        return false;
    }
    targetSession->queueAvm1TimelineStreamStops(target);
    if (NSR_TRACE_ENABLED("NSR_TRACE_AVM1_NAVIGATION_PROFILE"))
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
    const auto sourceFrame = uint64_t(std::clamp(
        avmNumber(target->get("currentFrame")) - 1., 0.,
        double(sprite->frames.size() - 1)));
    const auto foldFromFrame = avmNumber(target->get("currentFrame")) <= 0.
                                   ? uint64_t(1) : sourceFrame;
    const bool reuseBoundFrames = targetSession->timelineGotoBindEquivalent(
        *sprite, sourceFrame, *destination);
    return targetSession->enterAvm1SpriteDestination(
        targetSession, *sprite, target, characterId, *destination,
        destinationClamped, reuseBoundFrames, foldFromFrame,
        baseExecutionTarget, play, targetPath);
}

bool AvmSession::enterAvm1SpriteDestination(
    AvmSession *targetSession, const Timeline &sprite,
    const AvmObjectPtr &target, uint16_t characterId,
    uint64_t destination, bool destinationClamped,
    bool reuseBoundFrames, uint64_t foldFromFrame,
    const AvmObjectPtr &baseExecutionTarget, bool play,
    const QString &targetPath) {
    target->set("currentFrame", double(destination + 1));
    target->set("playing", play);
    target->set("__timelineExplicitFrame", true);
    // The seek's own tick is the child's last advanced tick: the seeking
    // clip's descent at the same session tick sees sessionTick == lastTick
    // and does not advance again, while the child's NEXT tick advances
    // normally (a +1 here froze one tick of every seeked clip's playback,
    // the depth-71 one-number shift behind leo56's frozen removes).
    target->set("__timelineLastSessionTick", double(targetSession->avm1Clock));
    if (!targetSession->beginAvm1SpriteFrameEntry())
        return false;
    // StartSound is a frame tag. Dispatch it before a queued action can
    // redirect the clip or a later player pass advances past the destination.
    targetSession->queueSpriteFrameSounds(target, sprite, destination, destinationClamped);
    // Only the navigated instance's own destination-frame DoAction runs in
    // this pass: the frame must never reach the renderer with its raw
    // placements. Running the whole subtree's frame scripts instead would
    // also re-run scripts of pre-navigation frames. Other clips' scripts keep
    // running on their regular refresh ticks.
    const auto destinationScripts = sprite.frameScripts.value(destination);
    // A goto authored by an ancestor moves the child's playhead first; its
    // destination entry runs after the seeking DoAction. Self-navigation is
    // inline only when no action records are running. Script-authored
    // self-gotos join the deferred queue to preserve their order.
    const bool selfNavigation = target == baseExecutionTarget;
    const bool selfNavigationInline =
        selfNavigation && avm1ActionExecutionDepth == 0 && !destinationClamped;
    target->set(QStringLiteral("__lastAvm1FrameScript"),
                QString::number(destination));
    target->set(QStringLiteral("__timelineEntryMarkerSequence"),
                QString::number(avm1ActionSequenceId));
    if (!destinationScripts.isEmpty() &&
        NSR_TRACE_ENABLED("NSR_TRACE_AVM1_TIMELINE_SCRIPTS"))
        Logger::global().scoped("avm1.timeline").debug(
            "sprite=" + std::to_string(characterId) +
            " key=" + avmString(target->get("__timelineInstanceKey")).toStdString() +
            " frame=" + std::to_string(destination + 1) +
            " scripts=" + std::to_string(destinationScripts.size()));
    // Queue before binding: intermediate-frame children run before the
    // destination entry, while destination-frame children run after it.
    const bool fromChildTimelineAction =
        avm1TimelineScriptSource && !avm1CurrentActionIsRoot;
    const auto destinationEntryOrder =
        targetSession->queueAvm1SpriteDestinationScripts(
            target, destination, destinationClamped, selfNavigationInline,
            destinationScripts, baseExecutionTarget, fromChildTimelineAction);
    const bool timelineAuthoredSeek = avm1CurrentActionIsRoot ||
        avm1TimelineScriptSource || avm1DeferFrameScriptDrain;
    targetSession->bindAvm1SpriteDestinationFrame(
        target, characterId, destination, reuseBoundFrames, foldFromFrame,
        timelineAuthoredSeek, destinationEntryOrder);
    if (selfNavigationInline)
        targetSession->executeAvm1SpriteDestinationScriptsInline(
            destinationScripts, target);
    --targetSession->avm1NavigationDepth;
    if (NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE"))
        Logger::global().scoped("session.timeline").debug(
            "child navigation to " + targetPath.toStdString() +
            " frame " + std::to_string(destination + 1) +
            (play ? " playing" : " stopped"));
    return true;
}

bool AvmSession::beginAvm1SpriteFrameEntry() {
    if (++avm1NavigationDepth > 16) {
        --avm1NavigationDepth;
        paused = true;
        pauseReason = PauseReason::Unsupported;
        Logger::global().scoped("session.timeline").debug(
            "stopped recursive clip frame entry after 16 navigation levels");
        return false;
    }
    return true;
}

uint64_t AvmSession::queueAvm1SpriteDestinationScripts(
    const AvmObjectPtr &target, uint64_t destination,
    bool destinationClamped, bool selfNavigationInline,
    const QVector<QByteArray> &destinationScripts,
    const AvmObjectPtr &baseExecutionTarget,
    bool fromChildTimelineAction) {
    if (destinationClamped || selfNavigationInline || destinationScripts.isEmpty())
        return 0;

    const bool hostActionQueueActive = avm1ParentSession &&
                                       avm1ParentSession->avm1ActionExecutionDepth > 0;
    AvmSession *queueSession = hostActionQueueActive ? avm1ParentSession : this;
    DeferredFrameScript deferred;
    deferred.kind = DeferredFrameScript::Kind::Clip;
    deferred.order = ++queueSession->avm1DeferredFrameScriptOrder;
    deferred.targetSession = this;
    deferred.target = target;
    deferred.frameIndex = uint32_t(destination);
    deferred.afterChildPass = !hostActionQueueActive &&
                              (avm1DeferLoadedLevelFrameScriptsToHostPass ||
                               avm1ParentSession != nullptr);
    auto actionBase = avm1ExecutionTarget;
    if (!actionBase || actionBase == target)
        actionBase = baseExecutionTarget;
    const auto placementOrderPathFrom = [](const AvmObjectPtr &object,
                                           const AvmObjectPtr &ancestor)
        -> std::optional<std::pair<std::vector<uint64_t>, AvmObjectPtr>> {
        std::vector<uint64_t> reversed;
        auto current = object;
        AvmObjectPtr topChild;
        while (current && current != ancestor) {
            topChild = current;
            const auto tagOrderValue = current->get(
                QStringLiteral("__timelinePlacementTagOrder"));
            const auto tagOrder = std::get_if<double>(&tagOrderValue);
            const auto order = tagOrder
                                   ? *tagOrder
                                   : avmNumber(current->get(
                                         QStringLiteral("__timelineDepth")));
            reversed.push_back(uint64_t(std::max(0., order)));
            const auto parentValue = current->get(QStringLiteral("parent"));
            const auto parent = std::get_if<AvmObjectPtr>(&parentValue);
            current = parent ? *parent : AvmObjectPtr{};
        }
        if (current != ancestor)
            return std::nullopt;
        std::reverse(reversed.begin(), reversed.end());
        return std::make_pair(std::move(reversed), topChild);
    };
    auto actionBasePath = actionBase
                              ? placementOrderPathFrom(target, actionBase)
                              : std::nullopt;
    if (!actionBasePath && baseExecutionTarget &&
        baseExecutionTarget != actionBase) {
        actionBase = baseExecutionTarget;
        actionBasePath = placementOrderPathFrom(target, baseExecutionTarget);
    }
    if (actionBasePath && actionBasePath->first.size() > 1) {
        auto ancestorValue = target->get(QStringLiteral("parent"));
        auto ancestorObject = std::get_if<AvmObjectPtr>(&ancestorValue);
        auto ancestor = ancestorObject ? *ancestorObject : AvmObjectPtr{};
        while (ancestor) {
            const auto targetPath = placementOrderPathFrom(target, ancestor);
            const auto actionFrame = uint64_t(std::max(
                0., avmNumber(ancestor->get(QStringLiteral("currentFrame"))) - 1.));
            bool hasSiblingBirth = false;
            if (targetPath && !targetPath->first.empty()) {
                for (const auto &entry : queueSession->avm1DeferredFrameScripts) {
                    if (!entry.hasPlacementBirth || !entry.target ||
                        entry.target == target ||
                        entry.placementOwner != ancestor ||
                        entry.placementBirth != actionFrame)
                        continue;
                    const auto entryPath =
                        placementOrderPathFrom(entry.target, ancestor);
                    if (!entryPath || entryPath->first.empty() ||
                        entryPath->first.front() == targetPath->first.front())
                        continue;
                    hasSiblingBirth = true;
                    break;
                }
            }
            if (hasSiblingBirth) {
                deferred.navigationActionTarget = ancestor;
                deferred.navigationActionFrame = actionFrame;
                break;
            }
            if (ancestor == actionBase)
                break;
            const auto parentValue = ancestor->get(QStringLiteral("parent"));
            const auto parent = std::get_if<AvmObjectPtr>(&parentValue);
            ancestor = parent ? *parent : AvmObjectPtr{};
        }
    }
    // Ordinary Goto destinations join the active player pass at their existing
    // clip-list sequence. Nested bind cohorts remain FIFO with their authored
    // destination and placement entries.
    const bool sharedPlayerPassEntry =
        avm1ExecutingPlayerPassEntry &&
        queueSession->avm1DrainingDeferredFrameScripts &&
        !queueSession->avm1DeferFrameScriptDrain;
    deferred.playerExecutionPass = sharedPlayerPassEntry;
    if (sharedPlayerPassEntry) {
        deferred.playerPassDestinationEntry = true;
        deferred.executionSequence = uint64_t(std::max(
            0., avmNumber(target->get(QStringLiteral("__avm1ClipExecutionSequence")))));
        deferred.navigationActionSource = actionBase;
    }
    deferred.afterPlayerPass =
        (!hostActionQueueActive &&
         (avm1DeferLoadedLevelFrameScriptsToHostPass || avm1ParentSession != nullptr));
    if (NSR_TRACE_ENABLED("NSR_TRACE_AVM1_ENTRY_QUEUE"))
        Logger::global().scoped("avm1.queue").debug(
            "push order=" + std::to_string(deferred.order) +
            " source=clip-goto key=" +
            avmString(target->get("__timelineInstanceKey")).toStdString() +
            " frame=" + std::to_string(destination + 1) +
            " afterPlayer=" + std::to_string(deferred.afterPlayerPass ? 1 : 0) +
            " afterChild=" + std::to_string(deferred.afterChildPass ? 1 : 0) +
            " sourceTimeline=" + std::to_string(fromChildTimelineAction ? 1 : 0) +
            " execSequence=" + std::to_string(deferred.executionSequence) +
            " sim=" + std::to_string(simulationFrameSequence) +
            " actionSeq=" + std::to_string(avm1ActionSequenceId) +
            " sourceAction=" +
                (actionBase
                     ? avmString(actionBase->get(
                           QStringLiteral("__timelineInstanceKey"))).toStdString()
                     : std::string("<none>")) +
            " sourceSequence=" +
                std::to_string(uint64_t(std::max(
                    0., actionBase
                            ? avmNumber(actionBase->get(
                                  QStringLiteral("__avm1ClipExecutionSequence")))
                            : 0.))) +
            " execPass=" + std::to_string(deferred.playerExecutionPass ? 1 : 0) +
            " selfTarget=" + std::to_string(target == baseExecutionTarget ? 1 : 0) +
            " navCohort=" + std::to_string(bool(deferred.navigationActionTarget) ? 1 : 0) +
            " gotoBind=" + std::to_string(avm1GotoBindEntryQueue ? 1 : 0) +
            " navDepth=" + std::to_string(avm1NavigationDepth) +
            " sharedPassEntry=" + std::to_string(sharedPlayerPassEntry ? 1 : 0) +
            " deferDrain=" + std::to_string(queueSession->avm1DeferFrameScriptDrain ? 1 : 0) +
            " queue=" + std::to_string(reinterpret_cast<uintptr_t>(queueSession)));
    queueSession->avm1DeferredFrameScripts.push_back(deferred);
    return deferred.order;
}

void AvmSession::bindAvm1SpriteDestinationFrame(
    const AvmObjectPtr &target, uint16_t characterId,
    uint64_t destination, bool reuseBoundFrames, uint64_t foldFromFrame,
    bool timelineAuthoredSeek, uint64_t destinationEntryOrder) {
    // A goto bind must queue frame-1 entries for clips whose playheads start in the
    // destination frame when the seek came from a timeline script. Button seeks must
    // not pull age-based manager DoActions from the room the button navigates into (the
    // room-manager fixture pins that: `rope`'s frame-1 leak must stay unset).
    const bool previousGotoBindQueue = avm1GotoBindEntryQueue;
    avm1GotoBindEntryQueue = previousGotoBindQueue || timelineAuthoredSeek;
    if (reuseBoundFrames) {
        ++metrics.timelineBindSkips;
        if (NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE_BIND_SKIP"))
            Logger::global().scoped("session.timeline").debug(
                "child bind skipped id=" +
                std::to_string(characterId) +
                " to frame " + std::to_string(destination + 1));
    } else {
        refreshBoundTimeline(avm1Clock, false, target, true, false, foldFromFrame);
    }
    avm1GotoBindEntryQueue = previousGotoBindQueue;
    if (destinationEntryOrder) {
        AvmSession *queueSession = avm1ParentSession &&
                                        avm1ParentSession->avm1ActionExecutionDepth > 0
                                    ? avm1ParentSession
                                    : this;
        reorderAvm1GotoBindEntries(queueSession->avm1DeferredFrameScripts,
                                   destinationEntryOrder, destination, target);
    }
}

void AvmSession::executeAvm1SpriteDestinationScriptsInline(
    const QVector<QByteArray> &destinationScripts,
    const AvmObjectPtr &target) {
    for (const auto &bytes : destinationScripts) {
        std::shared_ptr<const Avm1Program> program;
        try {
            program = movie->avm1Program(bytes);
        } catch (const std::exception &error) {
            paused = true;
            pauseReason = PauseReason::Unsupported;
            Logger::global().scoped("avm1.timeline").debug(
                "sprite frame script failed: " + std::string(error.what()));
            break;
        }
        if (!executeActionRecords(program->instructions, {}, target)) {
            paused = true;
            pauseReason = PauseReason::Unsupported;
            break;
        }
    }
}

std::optional<uint64_t> AvmSession::resolveAvm1RootDestination(
    const AvmValue &frameValue, const std::vector<AvmValue> &arguments) {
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
            const auto remembered = movie->frameIndexForLabel(QStringLiteral("remember"));
            if (remembered && *remembered > 0)
                destination = *remembered - 1;
            if (destination)
                Logger::global().scoped("session.timeline").debug(
                    "resolved implicit Main scene to frame before remember label");
        }
        if (!destination)
            destination = movie->frameIndexForLabel(*label);
    } else {
        const auto frame = int64_t(std::trunc(avmNumber(frameValue)));
        if (frame > 0)
            destination = uint64_t(frame - 1);
    }
    return destination;
}

bool AvmSession::navigateAvm1Root(
    const AvmValue &frameValue, const std::vector<AvmValue> &arguments,
    bool play) {

    if (!movie)
        return false;
    if (NSR_TRACE_ENABLED("NSR_TRACE_AVM1_TARGET_CONTEXT"))
        Logger::global().scoped("avm1.target").debug(
            "rootNavigation request value=" + avmString(frameValue).toStdString() +
            " currentTarget=" + avm1TargetPath.toStdString() +
            " rootContext=" + std::to_string(avm1CurrentActionIsRoot));
    const auto destination = resolveAvm1RootDestination(frameValue, arguments);
    if (!destination || *destination >= movie->timeline.frames.size()) {
        Logger::global().scoped("session.timeline").debug(
            "ignored unresolved root frame target " + avmString(frameValue).toStdString());
        return false;
    }
    queueAvm1TimelineStreamStops(avm1Root);
    if (!movie->actionScript3 && tick == *destination) {
        if (avm1Root)
            avm1Root->set("playing", play);
        paused = !play;
        pauseReason = play ? PauseReason::Runner : PauseReason::Game;
        return true;
    }
    const bool reuseBoundFrames =
        timelineGotoBindEquivalent(movie->timeline, tick, *destination);
    const auto gotoFromTick = tick;
    const bool levelAlreadyEnteredThisHostFrame =
        avm1LoadedLevelAlreadyEnteredThisHostFrame();
    tick = *destination;
    avm1Clock = tick;
    fractional = 0;
    if (avm1Root) {
        avm1Root->set("currentFrame", double(tick + 1));
        avm1Root->set("playing", play);
        avm1Root->set("__timelineExplicitFrame", true);
        avm1Root->set("__timelineLastSessionTick", double(tick));
    }
    bool rootEntryQueued = false;
    uint64_t destinationEntryOrder = 0;
    AvmSession *destinationQueueSession = this;
    if (avm1ActionExecutionDepth > 0) {
        if (avm1ParentSession) {
            for (auto level = avm1ParentSession->avm1LoadedLevels.begin();
                 level != avm1ParentSession->avm1LoadedLevels.end(); ++level) {
                if (level->session.get() != this)
                    continue;
                auto &entries = avm1ParentSession->avm1DeferredFrameScripts;
                for (auto queued = entries.begin(); queued != entries.end();) {
                    if (queued->kind == DeferredFrameScript::Kind::Level &&
                        queued->levelId == level.key())
                        queued = entries.erase(queued);
                    else
                        ++queued;
                }
                DeferredFrameScript deferred;
                deferred.kind = DeferredFrameScript::Kind::Level;
                deferred.order = ++avm1ParentSession->avm1DeferredFrameScriptOrder;
                destinationEntryOrder = deferred.order;
                destinationQueueSession = avm1ParentSession;
                deferred.rootFrame = tick;
                deferred.levelId = level.key();
                // Ruffle queues a loaded clip's destination DoAction while walking
                // clip_exec_list, then drains it after the host's frame actions.
                // Draining this self-navigation after only the child pass lets the
                // level's WaitForFrame run ahead of the host root Stop.
                deferred.afterChildPass = true;
                if (NSR_TRACE_ENABLED("NSR_TRACE_AVM1_ENTRY_QUEUE"))
                    Logger::global().scoped("avm1.queue").debug(
                        "push source=level-root level=" + std::to_string(level.key()) +
                        " frame=" + std::to_string(tick + 1) +
                        " sequence=" + std::to_string(
                            avm1ParentSession->simulationFrameSequence));
                entries.push_back(deferred);
                rootEntryQueued = true;
                break;
            }
        }
        if (!rootEntryQueued) {
            destinationEntryOrder = queueAvm1RootDestinationScript(tick);
            rootEntryQueued = true;
        }
    }
    // A local destination entry may drain from a nested placement refresh while the
    // destination is being bound, so establish navigation state before that bind.
    // Loaded-level entries drain on the host queue after this call returns; preserve
    // the navigation result until that queued action can override it in order.
    const bool localDestinationEntryCanDrainDuringBind =
        rootEntryQueued && destinationQueueSession == this && !avm1ParentSession;
    if (localDestinationEntryCanDrainDuringBind) {
        paused = !play;
        pauseReason = play ? PauseReason::Runner : PauseReason::Game;
    }
    bindAvm1RootDestinationFrame(tick, reuseBoundFrames, gotoFromTick);
    if (destinationEntryOrder)
        reorderAvm1GotoBindEntries(destinationQueueSession->avm1DeferredFrameScripts,
                                   destinationEntryOrder, tick, avm1Root);
    queueFrameSounds(tick, true);
    if (!localDestinationEntryCanDrainDuringBind) {
        paused = !play;
        pauseReason = play ? PauseReason::Runner : PauseReason::Game;
    }
    Logger::global().scoped("session.timeline").debug(
        "root navigation to frame " + std::to_string(tick + 1) +
        (play ? " playing" : " stopped"));
    if (rootEntryQueued || levelAlreadyEnteredThisHostFrame) {
        // Drained when the surrounding action sequence ends, after its Play.
    } else if (avm1NavigationDepth >= 16) {
        Logger::global().scoped("session.timeline").debug(
            "stopped recursive frame entry after 16 navigation levels");
        paused = true;
        pauseReason = PauseReason::Unsupported;
    } else {
        ++avm1NavigationDepth;
        const bool entered = runFrameScript(tick, false);
        --avm1NavigationDepth;
        if (!entered) {
            paused = true;
            pauseReason = PauseReason::Unsupported;
        }
    }
    return true;

}

bool AvmSession::avm1LoadedLevelAlreadyEnteredThisHostFrame() const {
    if (!levelSession || !avm1ParentSession)
        return false;
    auto *host = avm1ParentSession;
    for (const auto &level : host->avm1LoadedLevels) {
        if (level.session.get() != this)
            continue;
        return level.lastHostSequence >= host->simulationFrameSequence ||
               level.lastNavigationEntryHostSequence == host->simulationFrameSequence;
    }
    return false;
}

uint64_t AvmSession::queueAvm1RootDestinationScript(uint64_t destination) {
    // Keep the last-root-goto-wins rule, but only remove the ROOT family:
    // a child entry queued earlier in this same sequence stays ahead of it.
    for (auto it = avm1DeferredFrameScripts.begin();
         it != avm1DeferredFrameScripts.end();) {
        if (it->kind == DeferredFrameScript::Kind::Root)
            it = avm1DeferredFrameScripts.erase(it);
        else
            ++it;
    }
    DeferredFrameScript deferred;
    deferred.kind = DeferredFrameScript::Kind::Root;
    deferred.order = ++avm1DeferredFrameScriptOrder;
    deferred.rootFrame = destination;
    const auto rootFrameScriptOrders =
        movie->timeline.frameScriptTagOrders.value(destination);
    if (!rootFrameScriptOrders.isEmpty())
        deferred.rootFrameActionTagOrder = *std::min_element(
            rootFrameScriptOrders.cbegin(), rootFrameScriptOrders.cend());
    // Queue the root destination entry BEFORE the refresh below: the reference's
    // goto queues the destination frame's DoAction before child frame scripts,
    // even though the destination display list is built first.
    if (NSR_TRACE_ENABLED("NSR_TRACE_AVM1_ENTRY_QUEUE"))
        Logger::global().scoped("avm1.queue").debug(
            "push order=" + std::to_string(deferred.order) +
            " source=root-goto frame=" + std::to_string(destination + 1));
    avm1DeferredFrameScripts.push_back(deferred);
    return deferred.order;
}

void AvmSession::bindAvm1RootDestinationFrame(
    uint64_t destination, bool reuseBoundFrames, uint64_t gotoFromTick) {
    const auto refreshBeforeNavigation = metrics.fullTimelineRefreshNanoseconds;
    // Child frame entries discovered while building the destination display list
    // belong to the same action queue as the root entry above, not to this goto.
    if (reuseBoundFrames) {
        ++metrics.timelineBindSkips;
        if (NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE_BIND_SKIP"))
            Logger::global().scoped("session.timeline").debug(
                "root bind skipped to frame " + std::to_string(destination + 1));
    } else {
        refreshBoundTimeline(destination, true, {}, false, true, gotoFromTick,
                             true, true);
    }
    if (metrics.enabled) {
        metrics.rootNavigationRefreshNanoseconds +=
            metrics.fullTimelineRefreshNanoseconds - refreshBeforeNavigation;
        ++metrics.rootNavigationRefreshCalls;
    }
}

bool AvmSession::executeAvm1TimelineRuntimeGroup(
    const VmInstruction &instruction, uint64_t actionTick,
    const std::function<AvmObjectPtr()> &currentTarget,
    const std::function<AvmSession *(const AvmObjectPtr &)> &findTargetSession,
    const std::function<bool(const AvmValue &, const std::vector<AvmValue> &, bool)> &rootNavigation,
    const std::function<bool(const AvmObjectPtr &, const AvmValue &, bool)> &childNavigation) {
    if (instruction.opcode != VmOpcode::TimelineOperation)
        return false;
    switch (instruction.sourceOpcode) {
    case 0x04:
    case 0x05:
        return executeAvm1FrameStepRuntimeOperation(
            instruction.sourceOpcode, actionTick, rootNavigation,
            childNavigation);
    case 0x06:
        return executeAvm1PlayRuntimeOperation(
            currentTarget, findTargetSession);
    case 0x07:
        return executeAvm1StopRuntimeOperation(currentTarget,
                                               findTargetSession);
    default:
        return false;
    }
}

bool AvmSession::executeAvm1FrameStepRuntimeOperation(
    uint8_t sourceOpcode, uint64_t actionTick,
    const std::function<bool(const AvmValue &, const std::vector<AvmValue> &, bool)> &rootNavigation,
    const std::function<bool(const AvmObjectPtr &, const AvmValue &, bool)> &childNavigation) {
    if (sourceOpcode == 0x04) {
        if (avm1CurrentActionIsRoot) {
            const auto total = movie ? movie->timeline.frames.size() : 0;
            if (actionTick + 1 < total)
                rootNavigation(double(actionTick + 2), {}, false);
        } else if (avm1ExecutionTarget) {
            // NextFrame binds the destination on the current target and queues its DoAction.
            const auto current = std::max(
                1., avmNumber(avm1ExecutionTarget->get("currentFrame")));
            const auto total = std::max(
                1., avmNumber(avm1ExecutionTarget->get("totalFrames")));
            if (current < total)
                childNavigation(avm1ExecutionTarget, current + 1., false);
        }
        return true;
    }
    if (sourceOpcode == 0x05) {
        if (avm1CurrentActionIsRoot) {
            if (actionTick > 0)
                rootNavigation(double(actionTick), {}, false);
        } else if (avm1ExecutionTarget) {
            const auto current = std::max(
                1., avmNumber(avm1ExecutionTarget->get("currentFrame")));
            if (current > 1.)
                childNavigation(avm1ExecutionTarget, current - 1., false);
        }
        return true;
    }
    return false;
}

bool AvmSession::executeAvm1StopRuntimeOperation(
    const std::function<AvmObjectPtr()> &currentTarget,
    const std::function<AvmSession *(const AvmObjectPtr &)> &findTargetSession) {
    if (const auto selectedTarget = currentTarget()) {
        selectedTarget->set("playing", false);
        auto *owner = findTargetSession(selectedTarget);
        if (owner)
            owner->queueAvm1TimelineStreamStops(selectedTarget);
        if (owner && owner->avm1Root == selectedTarget) {
            owner->paused = true;
            owner->pauseReason = PauseReason::Game;
        }
    }
    return true;
}

bool AvmSession::executeAvm1PlayRuntimeOperation(
    const std::function<AvmObjectPtr()> &currentTarget,
    const std::function<AvmSession *(const AvmObjectPtr &)> &findTargetSession) {
    const auto selectedTarget = currentTarget();
    if (selectedTarget) {
        selectedTarget->set("playing", true);
        if (auto *owner = findTargetSession(selectedTarget);
            owner && owner->avm1Root == selectedTarget) {
            owner->resumeFromAuthoredStop();
            owner->paused = false;
            owner->pauseReason = PauseReason::Runner;
        }
    } else if (avm1CurrentActionIsRoot) {
        // A movie-less session has no root target, but Play still clears its authored pause.
        resumeFromAuthoredStop();
    }
    return true;
}

bool AvmSession::executeAvm1NavigationRuntimeGroup(
    const VmInstruction &instruction, const QByteArray &payload,
    const std::function<AvmValue()> &pop,
    const std::function<void(const AvmValue &)> &setTarget,
    const std::function<AvmObjectPtr()> &currentTarget,
    const std::function<bool(const AvmValue &, const std::vector<AvmValue> &, bool)> &rootNavigation,
    const std::function<bool(const AvmObjectPtr &, const AvmValue &, bool)> &childNavigation) {
    if (instruction.opcode != VmOpcode::NavigationOperation)
        return false;
    switch (instruction.sourceOpcode) {
    case 0x20:
        return executeVmNavigationOperand(
            instruction, pop,
            [&](const VmInstruction &, AvmValue target) { setTarget(target); });
    case 0x8a:
        // The action stream continues; this opcode has no navigation runtime effect here.
        return false;
    case 0x81:
        return executeAvm1GotoFrameRuntimeOperation(
            instruction, currentTarget, rootNavigation, childNavigation);
    case 0x8c:
        return executeAvm1GotoLabelRuntimeOperation(
            instruction, rootNavigation, childNavigation);
    case 0x8b:
        return executeAvm1SetTargetRuntimeOperation(instruction, setTarget);
    case 0x9f:
        return executeAvm1GotoFrame2RuntimeOperation(
            instruction, payload, pop, rootNavigation, childNavigation);
    default:
        return false;
    }
}

bool AvmSession::executeAvm1GotoLabelRuntimeOperation(
    const VmInstruction &instruction,
    const std::function<bool(const AvmValue &, const std::vector<AvmValue> &, bool)> &rootNavigation,
    const std::function<bool(const AvmObjectPtr &, const AvmValue &, bool)> &childNavigation) {
    if (instruction.operands.empty())
        return false;
    const auto label = std::get_if<QString>(
        &instruction.operands.front().literal);
    if (!label)
        return false;
    if (NSR_TRACE_ENABLED("NSR_TRACE_AVM1_TARGET_CONTEXT"))
        Logger::global().scoped("avm1.target").debug(
            "GotoLabel context root=" +
            std::to_string(avm1CurrentActionIsRoot) + " target=" +
            avm1TargetPath.toStdString() + " label=" + label->toStdString());
    if (avm1CurrentActionIsRoot && movie && !label->isEmpty()) {
        const auto navigated = rootNavigation(*label, {}, false);
        if (NSR_TRACE_ENABLED("NSR_TRACE_INPUT"))
            Logger::global().scoped("avm1.timeline").debug(
                "root GotoLabel " + label->toStdString() +
                (navigated ? " applied" : " unresolved"));
    } else if (!avm1CurrentActionIsRoot && avm1ExecutionTarget &&
               !label->isEmpty()) {
        if (!childNavigation(avm1ExecutionTarget, *label, false))
            Logger::global().scoped("avm1.timeline").debug(
                "unresolved child-target GotoLabel " + label->toStdString() +
                " on " + avm1TargetPath.toStdString());
    }
    return true;
}

bool AvmSession::executeAvm1SetTargetRuntimeOperation(
    const VmInstruction &instruction,
    const std::function<void(const AvmValue &)> &setTarget) {
    if (instruction.operands.empty())
        return false;
    const auto target = std::get_if<QString>(
        &instruction.operands.front().literal);
    if (!target)
        return false;
    setTarget(*target);
    if (NSR_TRACE_ENABLED("NSR_TRACE_INPUT"))
        Logger::global().scoped("avm1.target").debug(
            "SetTarget " + target->toStdString() +
            " resolved=" + avm1TargetPath.toStdString() + " character=" +
            std::to_string(avm1ExecutionTarget
                ? uint16_t(std::clamp(
                      avmNumber(avm1ExecutionTarget->get("characterId")),
                      0., 65535.))
                : 0));
    return true;
}

bool AvmSession::executeAvm1GotoFrameRuntimeOperation(
    const VmInstruction &instruction,
    const std::function<AvmObjectPtr()> &currentTarget,
    const std::function<bool(const AvmValue &, const std::vector<AvmValue> &, bool)> &rootNavigation,
    const std::function<bool(const AvmObjectPtr &, const AvmValue &, bool)> &childNavigation) {
    const auto frame = instruction.immediate;
    // A goto/Play targets the selected clip, including a loaded level's root clip.
    if (avm1CurrentActionIsRoot &&
        !isLoadedLevelTarget(currentTarget())) {
        if (!rootNavigation(double(frame + 1), {}, false))
            Logger::global().scoped("avm1.timeline").debug(
                "ignored unresolved root GotoFrame target " +
                std::to_string(frame));
    } else if (const auto selectedTarget = currentTarget()) {
        childNavigation(selectedTarget, double(frame + 1), false);
    }
    return true;
}

namespace {

struct Avm1GotoFrame2Operands {
    uint8_t flags = 0;
    uint16_t sceneOffset = 0;
};

std::optional<Avm1GotoFrame2Operands> decodeAvm1GotoFrame2Operands(
    const QByteArray &payload) {
    if (payload.size() != 1 && payload.size() != 3)
        return std::nullopt;
    Avm1GotoFrame2Operands operands;
    operands.flags = uint8_t(payload[0]);
    if (operands.flags & ~uint8_t(3))
        return std::nullopt;
    if (operands.flags & 2) {
        if (payload.size() != 3)
            return std::nullopt;
        operands.sceneOffset = uint16_t(uint8_t(payload[1])) |
                               (uint16_t(uint8_t(payload[2])) << 8);
    } else if (payload.size() != 1) {
        return std::nullopt;
    }
    return operands;
}

} // namespace

bool AvmSession::executeAvm1GotoFrame2RuntimeOperation(
    const VmInstruction &instruction, const QByteArray &payload,
    const std::function<AvmValue()> &pop,
    const std::function<bool(const AvmValue &, const std::vector<AvmValue> &, bool)> &rootNavigation,
    const std::function<bool(const AvmObjectPtr &, const AvmValue &, bool)> &childNavigation) {
    const auto operands = decodeAvm1GotoFrame2Operands(payload);
    if (!operands)
        return false;
    return executeVmNavigationOperand(
        instruction, pop,
        [&](const VmInstruction &, AvmValue frame) {
            if (avm1TargetPath.isEmpty() ||
                avm1TargetPath == QStringLiteral("_root")) {
                if (avm1CurrentActionIsRoot) {
                    const auto play = bool(operands->flags & 1);
                    if (std::get_if<QString>(&frame)) {
                        if (operands->sceneOffset == 0) {
                            rootNavigation(frame, {}, play);
                        } else if (const auto destination =
                                       resolveAvm1RootDestination(frame, {})) {
                            rootNavigation(double(*destination + 1 +
                                                  operands->sceneOffset),
                                           {}, play);
                        } else {
                            rootNavigation(frame, {}, play);
                        }
                    } else {
                        const auto number = int64_t(std::trunc(avmNumber(frame)));
                        if (number > 0)
                            rootNavigation(double(number + operands->sceneOffset),
                                           {}, play);
                    }
                }
            } else if (avm1ExecutionTarget) {
                childNavigation(avm1ExecutionTarget, frame,
                                operands->flags & 1);
            } else {
                Logger::global().scoped("avm1.timeline").debug(
                    "ignored target-frame navigation on " +
                    avm1TargetPath.toStdString());
            }
        });
}

namespace {

struct Avm1ActionCallAddress {
    AvmObjectPtr target;
    QString frameText;
};

Avm1ActionCallAddress resolveAvm1ActionCallAddress(
    const AvmValue &argument, const AvmObjectPtr &initialTarget,
    const std::function<AvmObjectPtr(const QString &, const AvmObjectPtr &)> &resolveTarget) {
    Avm1ActionCallAddress address{initialTarget, {}};
    const auto text = std::get_if<QString>(&argument);
    if (!text)
        return address;
    // The optional clip path precedes the frame number/label, separated by
    // the right-most ':' or '.', matching AVM1 variable paths.
    const auto separator = std::max(text->lastIndexOf(QLatin1Char(':')),
                                    text->lastIndexOf(QLatin1Char('.')));
    if (separator < 0) {
        address.frameText = *text;
        return address;
    }
    address.frameText = text->mid(separator + 1);
    const auto targetPath = text->left(separator);
    if (!targetPath.isEmpty())
        address.target = resolveTarget(targetPath, address.target);
    return address;
}

} // namespace

avm1_action_helpers::Avm1ActionGroupResult AvmSession::executeAvm1ActionCallFallbackGroup(
    uint8_t opcode, const QByteArray &payload, std::vector<AvmValue> &constantPool, unsigned callDepth, bool traceAvm1,
    const std::function<AvmValue()> &pop,
    const std::function<AvmObjectPtr(const QString &, const AvmObjectPtr &)> &resolveTarget,
    const std::function<AvmSession *(const AvmObjectPtr &)> &findTargetSession) {
    using avm1_action_helpers::Avm1ActionGroupResult;
    switch (opcode) {
    case 0x9e: { // ActionCall runs a frame's DoAction as a subroutine.
        if (!payload.isEmpty()) {
            Logger::global().scoped("avm1").debug(
                "malformed ActionCall has a nonempty payload");
            return Avm1ActionGroupResult::Fail;
        }
        if (callDepth >= 32) {
            if (traceAvm1)
                Logger::global().scoped("avm1").debug(
                    "bounded ActionCall recursion at depth " + std::to_string(callDepth));
            return Avm1ActionGroupResult::Continue;
        }
        const auto argument = pop();
        auto address = resolveAvm1ActionCallAddress(
            argument, avm1ExecutionTarget ? avm1ExecutionTarget : avm1Root,
            resolveTarget);
        return executeAvm1ActionCallFrame(
            argument, address.frameText, address.target, constantPool,
            callDepth, traceAvm1, findTargetSession);
    }
    default:
        return Avm1ActionGroupResult::Unhandled;
    }
}

avm1_action_helpers::Avm1ActionGroupResult AvmSession::executeAvm1ActionCallFrame(
    const AvmValue &argument, const QString &frameText,
    const AvmObjectPtr &callTarget,
    std::vector<AvmValue> &constantPool, unsigned callDepth,
    bool traceAvm1,
    const std::function<AvmSession *(const AvmObjectPtr &)> &findTargetSession) {
    using avm1_action_helpers::Avm1ActionGroupResult;
    if (!callTarget)
        return Avm1ActionGroupResult::Continue;
    auto *callSession = findTargetSession(callTarget);
    if (!callSession)
        callSession = this;
    if (!callSession->movie)
        return Avm1ActionGroupResult::Continue;
    const Timeline *timeline = nullptr;
    uint16_t characterId = 0;
    if (callTarget == callSession->avm1Root) {
        timeline = &callSession->movie->timeline;
    } else {
        characterId = uint16_t(std::clamp(
            avmNumber(callTarget->get("characterId")), 0., 65535.));
        const auto sprite = callSession->movie->sprites.constFind(characterId);
        if (sprite != callSession->movie->sprites.cend())
            timeline = &sprite.value();
    }
    if (!timeline)
        return Avm1ActionGroupResult::Continue;
    std::optional<uint64_t> frameIndex;
    bool numericFrame = false;
    double frameNumber = 0.;
    if (const auto number = std::get_if<double>(&argument)) {
        numericFrame = true;
        frameNumber = *number;
    } else if (!frameText.isEmpty()) {
        frameNumber = frameText.toDouble(&numericFrame);
    }
    if (numericFrame && std::isfinite(frameNumber)) {
        const auto wrapped = uint32_t(int64_t(std::trunc(frameNumber)));
        if (wrapped > 0 && wrapped <= timeline->frames.size())
            frameIndex = wrapped - 1;
    } else if (!frameText.isEmpty()) {
        frameIndex = timeline->frameIndexForLabel(
            frameText, !callSession->movie->actionScript3);
    }
    if (!frameIndex) {
        if (traceAvm1) {
            std::string labels;
            for (auto it = timeline->labels.cbegin(); it != timeline->labels.cend(); ++it) {
                if (!labels.empty())
                    labels += ',';
                labels += std::to_string(it.key() + 1) + ':' + it.value().toStdString();
            }
            Logger::global().scoped("avm1").debug(
                "ActionCall unresolved frame='" + frameText.toStdString() +
                "' target=" +
                avmString(callTarget->get("__timelineTargetPath")).toStdString() +
                " characterId=" + std::to_string(characterId) +
                " timelineFrames=" + std::to_string(timeline->frames.size()) +
                " labels=" + labels);
        }
        return Avm1ActionGroupResult::Continue;
    }
    const auto scripts = timeline->frameScripts.value(*frameIndex);
    if (scripts.isEmpty()) {
        if (traceAvm1)
            Logger::global().scoped("avm1").debug(
                "ActionCall frame " + std::to_string(*frameIndex + 1) +
                " has no DoAction target=" +
                avmString(callTarget->get("__timelineTargetPath")).toStdString() +
                " characterId=" + std::to_string(characterId));
        return Avm1ActionGroupResult::Continue;
    }
    if (traceAvm1)
        Logger::global().scoped("avm1").debug(
            "ActionCall frame " + std::to_string(*frameIndex + 1) +
            " on " + avmString(callTarget->get("__timelineTargetPath")).toStdString());
    return executeAvm1ActionCallFrameScripts(
        *callSession, callTarget, scripts, constantPool, callDepth);
}

avm1_action_helpers::Avm1ActionGroupResult AvmSession::executeAvm1ActionCallFrameScripts(
    AvmSession &callSession, const AvmObjectPtr &callTarget,
    const QVector<QByteArray> &scripts,
    std::vector<AvmValue> &constantPool, unsigned callDepth) {
    using avm1_action_helpers::Avm1ActionGroupResult;
    struct TimelineSourceGuard {
        bool &flag;
        bool previous;
        ~TimelineSourceGuard() { flag = previous; }
    } timelineSource{avm1TimelineScriptSource, avm1TimelineScriptSource};
    avm1TimelineScriptSource = true;
    for (const auto &bytes : scripts) {
        std::shared_ptr<const Avm1Program> program;
        try {
            program = callSession.movie->avm1Program(bytes);
        } catch (const std::exception &error) {
            Logger::global().scoped("avm1").debug(
                std::string("rejected ActionCall frame script: ") + error.what());
            return Avm1ActionGroupResult::Fail;
        }
        if (!callSession.executeActionRecords(program->instructions, {}, callTarget,
                                              nullptr, nullptr, &constantPool,
                                              callDepth + 1))
            return Avm1ActionGroupResult::Fail;
    }
    return Avm1ActionGroupResult::Continue;
}

avm1_action_helpers::Avm1ActionGroupResult AvmSession::executeAvm1MethodCallFallbackGroup(
    uint8_t opcode, std::vector<AvmValue> &stack,
    const std::function<AvmValue()> &pop, bool traceAvm1,
    const std::function<bool(const AvmValue &, const std::vector<AvmValue> &, bool)> &rootNavigation,
    const std::function<bool(const AvmObjectPtr &, const AvmValue &, bool)> &childNavigation) {
    using avm1_action_helpers::Avm1ActionGroupResult;
    switch (opcode) {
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
        if (const auto builtinResult = executeAvm1BuiltinMethodCall(
                method, receiver, arguments, stack))
            return *builtinResult;
        return executeAvm1NonBuiltinMethodCall(
            method, receiver, arguments, stack, rootNavigation,
            childNavigation);
    }
    default:
        return Avm1ActionGroupResult::Unhandled;
    }
}

} // namespace nsr
