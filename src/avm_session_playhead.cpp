/**
 * AvmSession playhead and state round trips split out of the session runtime: `advance`
 * steps the root and child playheads, `gotoLabel` drives authored navigation, and
 * `save`/`restore` round-trip a paused session through a bounded state file. Each
 * member moves whole, and the helpers they call already live in avm_session_helpers.h.
 */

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
#include <cmath>
#include <bit>
#include <chrono>
#include <functional>
#include <iterator>
#include <algorithm>
#include <limits>
#include <numbers>
#include <optional>
#include <QJsonArray>
#include "avm_session_helpers.h"
namespace nsr {

/** Append one recorded input line. The monotonic simulation-frame count is the
    canonical timing: it matches the reference player's `frames_advanced_total`,
    keeps a route stable when the PC lags, and does not collapse when the root
    playhead is stopped or looping. */
void AvmSession::appendInputRecord(const InputEvent &event) {
    if (inputRecordPath.isEmpty())
        return;
    const QJsonObject line{{"frame", double(simulationFrameSequence)},
                           {"event", event.type},
                           {"x", event.x},
                           {"y", event.y},
                           {"pressed", event.pressed},
                           {"modifiers", event.modifiers},
                           {"textinput", event.hasTextInput}};
    QFile handle(inputRecordPath);
    if (!handle.open(QIODevice::Append | QIODevice::Text)) {
        Logger::global().scoped("session.input").warn(
            "input recorder could not open " + inputRecordPath.toStdString());
        return;
    }
    handle.write(QJsonDocument(line).toJson(QJsonDocument::Compact));
    handle.write("\n");
}

/** Load a recorded route (one JSON line per event, as written by this recorder or
    the reference desktop player's `RUFFLE_TRACE_INPUT_LOG`) into the replay queue. */
void AvmSession::loadInputReplay(const QString &path) {
    QFile handle(path);
    if (!handle.open(QIODevice::ReadOnly)) {
        Logger::global().scoped("session.input").warn(
            "input replay could not open " + path.toStdString());
        return;
    }
    for (const auto &line : handle.readAll().split('\n')) {
        const auto trimmed = line.trimmed();
        if (trimmed.isEmpty())
            continue;
        const auto parsed = QJsonDocument::fromJson(trimmed);
        if (!parsed.isObject())
            continue;
        const auto object = parsed.object();
        InputEvent event;
        event.type = object["event"].toString();
        event.x = object["x"].toDouble();
        event.y = object["y"].toDouble();
        event.pressed = object["pressed"].toBool();
        event.modifiers = object["modifiers"].toInt();
        if (object.contains("textinput"))
            event.hasTextInput = object["textinput"].toBool();
        const auto frame = uint64_t(object["frame"].toDouble());
        if (!event.type.isEmpty())
            replayQueue.emplace_back(frame, std::move(event));
    }
    std::stable_sort(replayQueue.begin(), replayQueue.end(),
                     [](const auto &left, const auto &right) {
                         return left.first < right.first;
                     });
    Logger::global().scoped("session.input").debug(
        "input replay loaded " + std::to_string(replayQueue.size()) + " events");
}

/** Move recorded events due at the current simulation frame into the frame's input batch. */
void AvmSession::drainReplayQueue() {
    while (!replayQueue.empty() && replayQueue.front().first <= simulationFrameSequence) {
        auto event = replayQueue.front().second;
        replayQueue.pop_front();
        if (input.size() >= 1024)
            input.pop_front();
        input.push_back(std::move(event));
    }
}
/** Credit whole player frames: preset the accumulator and let the shared loop below consume it. */
void AvmSession::advanceFrames(uint64_t frames) {
    fractional = double(frames);
    advance(0.);
}

void AvmSession::advance(double seconds) {
    if (!movie)
        return;
    completeAvm1LevelLoads();
    if (!std::isfinite(seconds) || seconds < 0)
        return;
    // Authored AVM1 Stop pauses the playhead without disabling interaction.
    // Keep runner/startup/unsupported pauses frozen and preserve their queued
    // input, while allowing stopped game screens to receive button events.
    if (paused && pauseReason != PauseReason::Game) {
        if (NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE"))
            Logger::global().scoped("session.playhead").debug(
                "advance frozen paused=1 reason=" +
                std::string(pauseReason == PauseReason::Unsupported ? "unsupported" :
                            pauseReason == PauseReason::Runner ? "runner" :
                            pauseReason == PauseReason::Startup ? "startup" : "other") +
                " clock=" + std::to_string(avm1Clock));
        return;
    }
    // Startup frame actions run during openPreparedMovie and may start a local
    // AVM1 load. Resolve that load before the next player pass so the worker
    // thread's completion speed cannot decide whether the loaded clip enters
    // on this frame or is deferred to the following one.
    pollAvm1LevelLoads();
    const bool profileFrames = NSR_TIMING_ENABLED("NSR_PROFILE_FRAMES");
    if (profileFrames && !metrics.enabled)
        setExecutionMetricsEnabled(true);
    const auto actionDispatchStart = metrics.avm1ActionDispatches;
    const auto timelineRefreshNanosecondsStart = metrics.timelineRefreshNanoseconds;
    const auto timelineRefreshCallsStart = metrics.timelineRefreshCalls;
    const auto fullTimelineRefreshNanosecondsStart = metrics.fullTimelineRefreshNanoseconds;
    const auto subtreeTimelineRefreshNanosecondsStart = metrics.subtreeTimelineRefreshNanoseconds;
    const auto timelineSequenceAssignmentNanosecondsStart =
        metrics.timelineSequenceAssignmentNanoseconds;
    const auto timelineSequenceAssignmentCallsStart = metrics.timelineSequenceAssignmentCalls;
    const auto timelineNamingTraversalNanosecondsStart = metrics.timelineNamingTraversalNanoseconds;
    const auto timelineNamingTraversalCallsStart = metrics.timelineNamingTraversalCalls;
    const auto timelineRefreshWalkNanosecondsStart = metrics.timelineRefreshWalkNanoseconds;
    const auto timelineRefreshWalkCallsStart = metrics.timelineRefreshWalkCalls;
    const auto timelineActivePlacementIndexNanosecondsStart =
        metrics.timelineActivePlacementIndexNanoseconds;
    const auto timelineActivePlacementIndexCallsStart = metrics.timelineActivePlacementIndexCalls;
    const auto timelineChildCacheNanosecondsStart = metrics.timelineChildCacheNanoseconds;
    const auto timelineChildCacheCallsStart = metrics.timelineChildCacheCalls;
    const auto timelineOnStageNanosecondsStart = metrics.timelineOnStageNanoseconds;
    const auto timelineOnStageCallsStart = metrics.timelineOnStageCalls;
    const auto timelinePlacementEntriesScannedStart = metrics.timelinePlacementEntriesScanned;
    const auto timelineChildEntriesVisitedStart = metrics.timelineChildEntriesVisited;
    const auto rootNavigationRefreshNanosecondsStart = metrics.rootNavigationRefreshNanoseconds;
    const auto rootNavigationRefreshCallsStart = metrics.rootNavigationRefreshCalls;
    const auto targetSessionFastPathHitsStart = metrics.targetSessionFastPathHits;
    const auto targetSessionFallbackSearchesStart = metrics.targetSessionFallbackSearches;
    const auto profileOpcodeCosts = NSR_TIMING_ENABLED("NSR_PROFILE_AVM1_OPCODE_COSTS");
    const auto opcodeNanosecondsStart = profileOpcodeCosts
                                            ? metrics.avm1OpcodeNanoseconds
                                            : std::array<uint64_t, 256>{};
    const auto opcodeSamplesStart = profileOpcodeCosts
                                        ? metrics.avm1OpcodeSamples
                                        : std::array<uint64_t, 256>{};
    const auto frameStart = profileFrames ? std::chrono::steady_clock::now()
                                          : std::chrono::steady_clock::time_point{};
    // Recorded replay events fire at their recorded tick, ahead of live input.
    drainReplayQueue();
    // Keep input frame-scoped. The AVM2 event dispatcher will consume this
    // batch; clearing it here prevents stale clicks and unbounded growth while
    // a movie is paused or waiting for unsupported APIs.
    auto frameInput = takeInput();
    bool pointerStateMayHaveChanged = false;
    const auto updatePointerClipActionHover =
        [this](const QVector<ClipActionSet> &targets, const QString &key,
               bool dispatchRollovers) {
            if (key == pointerClipActionKey) {
                pointerClipActionTargets = targets;
                return false;
            }
            const auto previousKey = pointerClipActionKey;
            if (dispatchRollovers && !pointerClipActionTargets.isEmpty())
                dispatchClipActions(pointerClipActionTargets, 0x4000u); // ClipEventRollOut
            if (dispatchRollovers && !targets.isEmpty())
                dispatchClipActions(targets, 0x2000u); // ClipEventRollOver
            if (NSR_TRACE_ENABLED("NSR_TRACE_INPUT"))
                Logger::global().scoped("session.input").debug(
                    "clip-action pointer old=" + previousKey.toStdString() +
                    " new=" + key.toStdString() +
                    " rollover=" + std::to_string(dispatchRollovers ? 1 : 0));
            pointerClipActionTargets = targets;
            pointerClipActionKey = key;
            return dispatchRollovers;
        };
    if (!frameInput.empty()) {
        if (NSR_TRACE_ENABLED("NSR_TRACE_INPUT"))
            Logger::global()
                .scoped("session.input")
                .debug("dispatching " + std::to_string(frameInput.size()) + " input events");
        for (const auto &event : frameInput) {
            if (event.type == "mouse" && event.pressed == pointerPressed) {
                if (NSR_TRACE_ENABLED("NSR_TRACE_INPUT"))
                    Logger::global().scoped("session.input").debug(
                        std::string("ignored duplicate mouse") +
                        (event.pressed ? "Down" : "Up") + " without a pointer transition");
                continue;
            }
            uint16_t buttonTarget = 0;
            QString name;
            QString secondary;
            std::optional<QPointF> eventStagePosition;
            // One host key event, decoded once into every code space the rest of
            // this iteration asks for: `buttonCode` for a `keyPress` condition and
            // `legacyCode` for `Key.isDown` and the editable-text editor.
            FlashKey flash;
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
                flash = decodeHostKey(event.type.mid(4));
                if (event.pressed)
                    avm1Input.press(flash);
                else
                    avm1Input.release(flash);
                if (event.pressed && movie) {
                    if (flash.legacyCode == 9) {
                        const auto previousTarget = movie->editableTextTargetId();
                        movie->focusEditableText(tick, event.modifiers & 0x02000000);
                        if (movie->editableTextTargetId() != previousTarget)
                            focusedEditableTextParentKey.clear();
                        Logger::global().scoped("session.text").debug(
                            "advanced editable focus");
                    }
                }
                name = event.pressed ? "keyDown" : "keyUp";
                secondary = event.pressed ? "KeyboardEvent.KEY_DOWN" : "KeyboardEvent.KEY_UP";
            } else if (event.type.startsWith("text:")) {
                if (!focused)
                    continue;
                if (movie && movie->applyEditableText(event.type.mid(5))) {
                    syncFocusedEditableTextVariable();
                    Logger::global().scoped("session.text").debug("applied text input payload");
                }
                name = "textInput";
            } else {
                name = event.type;
            }
            size_t delivered = 0;
            const auto pointerEvent = event.type == "mouse" || event.type == "mousemove";
            if (event.type == "mouse")
                pointerStateMayHaveChanged = true;
            if (pointerEvent && movie && resolution.width() > 0 && resolution.height() > 0) {
                eventStagePosition = movie->viewportPointToStage(
                    QPointF(double(event.x), double(event.y)), resolution);
                if (eventStagePosition) {
                    pointerStagePosition = *eventStagePosition;
                    hasPointerStagePosition = true;
                    updateAvm1DraggedObject();

                    const QRectF stage(movie->swf.x, movie->swf.y,
                                       movie->swf.width, movie->swf.height);
                    const auto scale = std::min(resolution.width() / stage.width(),
                                                resolution.height() / stage.height());
                    const QPointF viewportOffset(
                        (resolution.width() - stage.width() * scale) / 2.,
                        (resolution.height() - stage.height() * scale) / 2.);
                    const auto viewportPosition =
                        (pointerStagePosition - QPointF(stage.left(), stage.top())) * scale +
                        viewportOffset;
                    for (auto it = avm1LoadedLevels.begin();
                         it != avm1LoadedLevels.end(); ++it) {
                        auto *loaded = it->session.get();
                        if (!loaded || !loaded->movie)
                            continue;
                        loaded->resolution = resolution;
                        const auto loadedStagePosition = loaded->movie->viewportPointToStage(
                            viewportPosition, resolution);
                        if (!loadedStagePosition)
                            continue;
                        loaded->pointerStagePosition = *loadedStagePosition;
                        loaded->hasPointerStagePosition = true;
                        loaded->updateAvm1DraggedObject();
                    }
                }
            }
            const auto pointerX = eventStagePosition ? eventStagePosition->x()
                                                      : double(event.x);
            const auto pointerY = eventStagePosition ? eventStagePosition->y()
                                                      : double(event.y);
            bool mousePressFromFocusedEditableText = false;
            QVector<ClipActionSet> mouseClipActionTargets;
            QString hoveredClipActionKey;
            bool buttonConsumesMouseEvent = false;
            QString buttonParentPath;
            QString buttonInstanceKey;
            const auto buttonParentObject = [this](const QString &path) {
                if (path.isEmpty() || path == QStringLiteral("root"))
                    return avm1Root;
                if (const auto placed = avm1TimelineInstances.value(path))
                    return placed;
                for (const auto &weak : avm1DynamicClones) {
                    if (const auto clone = weak.lock(); clone &&
                        avmString(clone->get("__timelineInstanceKey")) == path)
                        return clone;
                }
                return AvmObjectPtr{};
            };
            if (pointerEvent && movie) {
                const auto runtimeItems = avm1DynamicClones.isEmpty()
                                              ? QVector<RuntimeRenderItem>{}
                                              : runtimeRenderItems(avm1Root);
                buttonTarget = movie->buttonAtPoint(tick,
                                                    QPointF(double(event.x), double(event.y)),
                                                    resolution, &timelineFrameOverrides,
                                                    event.type == "mouse" &&
                                                        qEnvironmentVariableIsSet(
                                                            "NSR_TRACE_INPUT"),
                                                    &buttonParentPath, &buttonInstanceKey,
                                                    runtimeItems);
                if (event.type == "mouse" || event.type == "mousemove")
                    // Keep every target tied to the display list that received
                    // this physical event. Button actions below can navigate
                    // immediately; re-hit-testing ClipActions afterward would
                    // deliver the same mouse edge to content on the new frame.
                    // The bound placement matrices are part of that same display
                    // list, so a dragged instance still answers under a pointer
                    // that left its authored box.
                    mouseClipActionTargets = movie->clipActionsAtPoint(
                        tick, QPointF(double(event.x), double(event.y)), resolution,
                        &timelineFrameOverrides, &hoveredClipActionKey);
                if (event.type == "mouse") {
                    // Only a Button2 that received this gesture's press owns
                    // its release. A button that appears under the pointer
                    // after mouse-down must not swallow the new MovieClip's
                    // MouseUp ClipAction. SWF 9 is the minimum version for
                    // ActionScript 3's propagating event flow.
                    buttonConsumesMouseEvent = movie->swf.version < 9 &&
                                               (event.pressed ? buttonTarget != 0
                                                              : pressedButtonTarget != 0);
                }
                if (event.type == "mouse" && event.pressed) {
                    const bool hadFocusedEditableText =
                        !focusedEditableTextParentKey.isEmpty();
                    mousePressFromFocusedEditableText =
                        hadFocusedEditableText && buttonTarget != 0;
                    const auto target = movie->editableTextAtPoint(
                        tick, QPointF(double(event.x), double(event.y)), resolution,
                        &timelineFrameOverrides, runtimeItems,
                        &focusedEditableTextParentKey);
                    movie->setEditableTextTarget(target);
                    if (!target)
                        focusedEditableTextParentKey.clear();
                }
                if (event.type == "mousemove" &&
                    (buttonTarget != pointerButtonTarget ||
                     buttonInstanceKey != pointerButtonInstanceKey)) {
                    pointerStateMayHaveChanged = true;
                    const auto previousButtonInstance =
                        avm1TimelineInstances.value(pointerButtonInstanceKey);
                    const bool previousButtonIsPlaced =
                        pointerButtonTarget && previousButtonInstance &&
                        avmTruthy(previousButtonInstance->get("__timelinePlaced"));
                    if (previousButtonIsPlaced)
                        movie->setButtonInstanceVisualState(
                            pointerButtonInstanceKey, pointerButtonTarget,
                            pointerPressed ? 2 : 1);
                    if (!pointerPressed) {
                        if (previousButtonIsPlaced)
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
                    if (previousButtonIsPlaced)
                        dispatchButtonMask(pointerButtonTarget, pointerButtonParentPath,
                                           pointerPressed ? 0x0010u : 0x0002u);
                    dispatchButtonMask(buttonTarget, buttonParentPath,
                                       pointerPressed ? 0x0020u : 0x0001u);
                    pointerButtonActionTarget = buttonTarget;
                    pointerButtonActionParentPath = buttonParentPath;
                    pointerButtonActionInstanceKey = buttonInstanceKey;
                    // Adobe CLIPEVENTFLAGS names the hover pair ClipEventRollOver
                    // 0x2000 and ClipEventRollOut 0x4000; the 0x200/0x400 pair this
                    // dispatch used before those names are ClipEventInitialize and
                    // ClipEventPress, which made a hover enter run on(press) handlers.
                    // This leg still runs only when the button target changes, so a
                    // clip entered with no button under it gets no hover event yet —
                    // that gating is the next item on this leg, not the bit names.
                }
                if (event.type == "mousemove") {
                    pointerButtonTarget = buttonTarget;
                    pointerButtonParentPath = buttonParentPath;
                    pointerButtonInstanceKey = buttonInstanceKey;
                }
                if (event.type == "mouse" || event.type == "mousemove") {
                    const bool dispatchRollovers =
                        event.type == "mousemove" ? !pointerPressed : !event.pressed;
                    if (updatePointerClipActionHover(mouseClipActionTargets,
                                                     hoveredClipActionKey,
                                                     dispatchRollovers))
                        pointerStateMayHaveChanged = true;
                }
                if (buttonTarget) {
                    const auto nextState =
                        event.type == "mousemove" ? (pointerPressed ? 4 : 2)
                                                   : (event.pressed ? 4 : 2);
                    movie->setButtonInstanceVisualState(
                        buttonInstanceKey, buttonTarget, nextState);
                    if (mousePressFromFocusedEditableText && event.pressed) {
                        // Ruffle can run RollOut to Up followed by DragOver
                        // back to Down when a focused EditText was under the
                        // pointer's previous hover. Force the Up state through
                        // the quiet-rebind cache so the next frame's Down state
                        // gets a fresh handle for its re-instantiated child.
                        movie->setButtonInstanceVisualState(
                            buttonInstanceKey, buttonTarget, 1);
                        lastQuietRefreshFrame = UINT64_MAX;
                        refreshBoundTimeline(avm1Clock, false, {}, false);
                        movie->setButtonInstanceVisualState(
                            buttonInstanceKey, buttonTarget, 4);
                    }
                }
                if (event.type == "mouse" && NSR_TRACE_ENABLED("NSR_TRACE_INPUT"))
                    Logger::global().scoped("session.input").debug(
                        "pointer " + name.toStdString() + " at=" +
                        std::to_string(event.x) + "," + std::to_string(event.y) +
                        " buttonTarget=" + std::to_string(buttonTarget) +
                        " pressedTarget=" + std::to_string(pressedButtonTarget) +
                        " pointerTarget=" + std::to_string(pointerButtonTarget));
            }
            if (event.type.startsWith("key:") && movie && flash.buttonCode) {
                // A keyPress reaches the PLACED button instance rather than every button
                // asset, and its record runs relative to that instance's parent clip: the
                // reference queues a button's action against its parent because "AVM1
                // buttons run actions relative to their parent, not themselves." Content
                // that builds the variable it reads out of the current target (GetProperty
                // 13 = `_name` with an empty path) only sees the variable the placing clip
                // named when the handler runs relative to that clip.
                QString keyButtonParentPath;
                const auto runtimeItems = avm1DynamicClones.isEmpty()
                                              ? QVector<RuntimeRenderItem>{}
                                              : runtimeRenderItems(avm1Root);
                const auto keyButton = movie->buttonForKeyPress(
                    tick, flash.buttonCode, &timelineFrameOverrides, &keyButtonParentPath,
                    runtimeItems);
                if (keyButton) {
                    const auto parent = buttonParentObject(keyButtonParentPath);
                    if (NSR_TRACE_ENABLED("NSR_TRACE_INPUT"))
                        Logger::global().scoped("session.input").debug(
                            "keyPress button=" + std::to_string(keyButton) +
                            " parentPath=" + keyButtonParentPath.toStdString() +
                            " parentResolved=" + std::to_string(bool(parent)));
                    // A key press is an event, not held state. The Qt surface
                    // forwards OS-generated repeat transitions, like Ruffle's
                    // desktop frontend; explicit worker key events are also
                    // separate transitions. Printable probe tokens may mark a
                    // release as `hasTextInput`, a protocol choice
                    // (`avm1_debug_worker.rs`), not desktop input. Games that
                    // need held-key state read the separate pressed-key table
                    // through `Key.isDown`.
                    const auto keyPressFires =
                        event.pressed || (flash.codepoint != 0 && event.hasTextInput);
                    for (const auto &set : movie->buttonActionSets.value(keyButton)) {
                        if (!buttonConditionMatches(set, buttonKeyPressEvent) ||
                            (set.keyCode >= 0 && set.keyCode != flash.buttonCode))
                            continue;
                        if (keyPressFires && !executeActionRecords(set.records, {}, parent))
                            Logger::global().scoped("avm1.button").debug(
                                "key button action execution stopped for asset " +
                                std::to_string(keyButton));
                        // "KeyPress events are consumed by a single instance."
                        break;
                    }
                }
            }
            for (const auto &runtime : avm2Runtimes) {
                const std::vector<double> args{event.type.startsWith("key:")
                                                   ? double(flash.legacyCode)
                                                   : pointerEvent ? pointerX : double(event.x),
                                               event.type.startsWith("key:")
                                                   ? 0.
                                                   : pointerEvent ? pointerY : double(event.y),
                                               event.pressed ? 1. : 0., double(event.modifiers)};
            delivered += pointerEvent && !buttonConsumesMouseEvent
                                 ? runtime->dispatchPointerEvent(name, pointerX, pointerY, args)
                             : pointerEvent ? 0 : runtime->dispatchGlobalEvent(name, args);
            }
            if (!secondary.isEmpty())
                for (const auto &runtime : avm2Runtimes) {
                    const std::vector<double> args{event.type.startsWith("key:")
                                                       ? double(flash.legacyCode)
                                                       : pointerEvent ? pointerX : double(event.x),
                                                   event.type.startsWith("key:")
                                                       ? 0.
                                                       : pointerEvent ? pointerY : double(event.y),
                                                   event.pressed ? 1. : 0., double(event.modifiers)};
                    delivered += pointerEvent && !buttonConsumesMouseEvent
                                     ? runtime->dispatchPointerEvent(secondary, pointerX, pointerY,
                                                                     args)
                                     : pointerEvent ? 0
                                                    : runtime->dispatchGlobalEvent(secondary, args);
                }
            // Dispatch the Flash keyboard event before the EditText default
            // action. In particular, Enter must let game key handlers observe
            // the current field value before the editor submits/clears it. A
            // physical Qt printable key has a separate following `text:` event;
            // portable worker key tokens carry their character in `hasTextInput`.
            if (event.type.startsWith("key:") && event.pressed && movie &&
                flash.legacyCode && flash.legacyCode != 9) {
                const bool groupSwitch = event.modifiers & int(Qt::GroupSwitchModifier);
                const bool commandModifier = !groupSwitch &&
                    (event.modifiers & (int(Qt::ControlModifier) | int(Qt::MetaModifier)));
                bool textChanged = false;
                if (flash.codepoint && event.hasTextInput && !commandModifier) {
                    textChanged = movie->applyEditableText(
                        QString(QChar(ushort(flash.codepoint))));
                } else if (!flash.codepoint || commandModifier) {
                    textChanged = movie->applyEditableKey(flash.legacyCode,
                                                          event.modifiers);
                }
                if (textChanged) {
                    syncFocusedEditableTextVariable();
                    Logger::global().scoped("session.text").debug(
                        "applied editable key " + std::to_string(flash.legacyCode));
                }
            }
            if (pointerEvent && delivered)
                pointerStateMayHaveChanged = true;
            if (delivered && NSR_TRACE_ENABLED("NSR_TRACE_INPUT"))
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
                                                 ? 0x0004u
                                                 : (buttonTarget == pressedButtonTarget
                                                        ? 0x0008u
                                                        : 0x0040u);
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
                        NSR_TRACE_ENABLED("NSR_TRACE_AUDIO") &&
                        actionTarget >= 417 && actionTarget <= 420;
                    if (actionTarget) {
                        if (event.pressed && actionTarget == pointerButtonTarget)
                            queueButtonSounds(actionTarget, 2); // OverUp to OverDown
                        else if (!event.pressed && buttonTarget == pressedButtonTarget)
                            queueButtonSounds(actionTarget, 3); // OverDown to OverUp
                        const auto actionSets =
                            movie->buttonActionSets.value(actionTarget);
                        const auto matchingActionCount = std::count_if(
                            actionSets.cbegin(), actionSets.cend(),
                            [buttonMask, &event](const ClipActionSet &set) {
                                return buttonConditionMatches(set, buttonMask) &&
                                       (set.keyCode < 0 || set.keyCode == event.x);
                            });
                        // Multiple matching BUTTONCONDACTION records belong to one
                        // player action-queue pass. Hold destination frame entries until
                        // all have run; otherwise a later button Play can override a
                        // destination Stop (Bomberman's Exit route). Keep the existing
                        // bind timing when the transition has only one matching handler.
                        const bool deferButtonActionQueue = matchingActionCount > 1;
                        const bool previousDeferFrameScriptDrain = avm1DeferFrameScriptDrain;
                        if (deferButtonActionQueue)
                            avm1DeferFrameScriptDrain = true;
                        for (auto it = movie->buttonActionSets.cbegin();
                             it != movie->buttonActionSets.cend(); ++it) {
                            if (it.key() != actionTarget)
                                continue;
                            for (const auto &set : it.value()) {
                                const bool conditionMatch =
                                    buttonConditionMatches(set, buttonMask);
                                if (NSR_TRACE_ENABLED("NSR_TRACE_INPUT") ||
                                    traceRocketButton)
                                    Logger::global().scoped("avm1.button").debug(
                                        "button action candidate asset=" +
                                        std::to_string(it.key()) + " transition=" +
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
                                    if (NSR_TRACE_ENABLED("NSR_TRACE_INPUT") ||
                                        traceRocketButton)
                                        Logger::global().scoped("avm1.button").debug(
                                            "button action completed for asset " +
                                            std::to_string(it.key()));
                                    continue;
                                }
                                if (NSR_TRACE_ENABLED("NSR_TRACE_INPUT") ||
                                    traceRocketButton)
                                    Logger::global().scoped("avm1.button").debug(
                                        "button action execution stopped for asset " +
                                        std::to_string(it.key()));
                                break;
                            }
                        }
                        if (deferButtonActionQueue)
                            avm1DeferFrameScriptDrain = previousDeferFrameScriptDrain;
                        if (deferButtonActionQueue && !previousDeferFrameScriptDrain &&
                            avm1ActionExecutionDepth == 0 &&
                            !avm1DrainingDeferredFrameScripts)
                            drainDeferredFrameScripts();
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
                    // Adobe CLIPEVENTFLAGS (docs/swf-spec-19.txt:1342-1376, printed
                    // high-to-low inside each byte) names ClipEventMouseDown 0x10,
                    // ClipEventMouseUp 0x20, ClipEventPress 0x400, ClipEventRelease
                    // 0x800 and ClipEventReleaseOutside 0x1000, and the SWF 6 events
                    // are the button-shaped pair for the pre-SWF-6 MouseDown/MouseUp
                    // bits. A press edge therefore carries both names, so titles
                    // authored before SWF 6 keep firing their on(press) handlers, and
                    // a release carries ClipEventRelease, the bit authored AVM1
                    // `on(release)` handlers on movie clips use (Squirrel1's GO!
                    // instance among them). The outside leg is chosen at the release
                    // dispatch below, which answers ClipEventReleaseOutside 0x1000
                    // instead of ClipEventRelease 0x800 once the pointer has left the
                    // placement that took the press.
                    clipMask = event.pressed ? (0x0010u | 0x0400u)
                                             : 0x0020u;
                else if (event.type == "mousemove")
                    clipMask = 8u;
                else if (event.type.startsWith("key:"))
                    clipMask = event.pressed ? 0x0040u : 0x0080u;
                if (clipMask) {
                    if (event.type == "mouse") {
                        if (!buttonConsumesMouseEvent) {
                            // Adobe CLIPEVENTFLAGS split a mouse release into two legs:
                            // ClipEventRelease 0x800 answers while the pointer is still over
                            // the placement that took the press, and ClipEventReleaseOutside
                            // 0x1000 answers once the pointer has left it (docs/swf-spec-19.txt:1342-1376
                            // names both; the reference keeps the object it recorded at press and
                            // compares that with the hover at the release point, core/src/player.rs:1785
                            // `released_inside`, then pushes either leg AT THE PRESSED OBJECT).
                            // A `startDrag` follows the pointer, so the hit test has to see the
                            // bound placement matrices: with only the authored matrix an inside
                            // release answers no target at all and the handler that carries the
                            // matching `stopDrag` never runs, which leaves the instance chasing
                            // the pointer after the button came up.
                            if (event.pressed) {
                                pressedClipActionTargets = mouseClipActionTargets;
                                pressedClipActionKey = hoveredClipActionKey;
                                if (NSR_TRACE_ENABLED("NSR_TRACE_INPUT") &&
                                    !mouseClipActionTargets.isEmpty())
                                    Logger::global().scoped("session.input").debug(
                                        "clip-action hit target sets=" +
                                        std::to_string(mouseClipActionTargets.size()));
                                dispatchClipActions(mouseClipActionTargets, clipMask);
                            } else {
                                const auto releasedInside =
                                    !pressedClipActionKey.isEmpty() &&
                                    pressedClipActionKey == hoveredClipActionKey;
                                const auto releaseTargets =
                                    pressedClipActionTargets.isEmpty()
                                        ? mouseClipActionTargets
                                        : pressedClipActionTargets;
                                const auto releaseMask =
                                    0x0020u | (releasedInside ? 0x0800u : 0x1000u);
                                if (NSR_TRACE_ENABLED("NSR_TRACE_INPUT") &&
                                    !releaseTargets.isEmpty())
                                    Logger::global().scoped("session.input").debug(
                                        QString("clip-action release %1 sets=%2")
                                            .arg(releasedInside ? QStringLiteral("inside")
                                                                : QStringLiteral("outside"))
                                            .arg(releaseTargets.size()).toStdString());
                                dispatchClipActions(releaseTargets, releaseMask);
                            }
                            if (!event.pressed) {
                                pressedClipActionTargets.clear();
                                pressedClipActionKey.clear();
                            }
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
                    auto *loadedSession = loaded->session.get();
                    loadedSession->focused = focused;
                    loadedSession->resolution = resolution;
                    loadedSession->enqueueInput(event);
                    if (NSR_TRACE_ENABLED("NSR_TRACE_INPUT"))
                        Logger::global().scoped("avm1.level").debug(
                            "forwarded " + event.type.toStdString() + " input to _level" +
                            std::to_string(levelId));
                    // Loaded AVM1 levels are stage clips in the same player. Their
                    // input handlers run during this input dispatch, not on the next
                    // timeline tick. Consume the forwarded event through the
                    // zero-time path so nested levels receive the same immediate
                    // dispatch without advancing their playheads.
                    loadedSession->advance(0.);
                }
            }
            // A release handler can start an AVM1 drag. Ruffle updates its drag
            // after dispatching each input event (Player::handle_event), so apply
            // the pointer position again after the handlers have run. The update
            // at event entry above remains necessary for hit testing and release
            // classification when a drag was already active.
            if (pointerEvent)
                updateAvm1DraggedObject();
        }
    }
    // The reference computes a node's bounds when the debug worker asks for it, so
    // a pointer edge that changes a button's visual state has to be visible in the
    // SAME state snapshot. `advance(0.)` is the worker's immediate-input path: it
    // consumes the event without entering the frame loop below, which is where the
    // cached debug bounds are normally refreshed. Keyboard actions execute
    // directly and do not change Button2 artwork, so do not rebind the whole
    // timeline for them. Mouse moves need that rebind only when hover changes a
    // button's artwork (or a dispatched listener may have changed display state);
    // moving across empty space or within one button must not stall a large movie.
    if (pointerStateMayHaveChanged && seconds == 0.)
        refreshBoundTimeline(avm1Clock, false, {}, false);
    const auto refreshButtonPointerTarget = [this]() {
        if (!movie || !hasPointerStagePosition || resolution.width() <= 0 ||
            resolution.height() <= 0)
            return;
        const QRectF stage(movie->swf.x, movie->swf.y,
                           movie->swf.width, movie->swf.height);
        if (stage.width() <= 0. || stage.height() <= 0.)
            return;
        const auto scale = std::min(resolution.width() / stage.width(),
                                    resolution.height() / stage.height());
        if (scale <= 0.)
            return;
        const QPointF viewportOffset(
            (resolution.width() - stage.width() * scale) / 2.,
            (resolution.height() - stage.height() * scale) / 2.);
        const auto viewportPosition =
            (pointerStagePosition - QPointF(stage.left(), stage.top())) * scale +
            viewportOffset;
        const auto runtimeItems = avm1DynamicClones.isEmpty()
                                      ? QVector<RuntimeRenderItem>{}
                                      : runtimeRenderItems(avm1Root);
        QString nextParentPath;
        QString nextInstanceKey;
        const auto nextButton = movie->buttonAtPoint(
            tick, viewportPosition, resolution, &timelineFrameOverrides, false,
            &nextParentPath, &nextInstanceKey, runtimeItems);
        if (nextButton == pointerButtonTarget &&
            nextInstanceKey == pointerButtonInstanceKey)
            return;
        const auto previousButton = pointerButtonTarget;
        const auto previousInstanceKey = pointerButtonInstanceKey;
        if (previousButton && !previousInstanceKey.isEmpty())
            movie->setButtonInstanceVisualState(previousInstanceKey, previousButton, 1);
        if (nextButton && !nextInstanceKey.isEmpty())
            movie->setButtonInstanceVisualState(nextInstanceKey, nextButton,
                                                pointerPressed ? 4 : 2);
        if (NSR_TRACE_ENABLED("NSR_TRACE_INPUT"))
            Logger::global().scoped("session.input").debug(
                "frame pointer button old=" + std::to_string(previousButton) +
                " new=" + std::to_string(nextButton) +
                " pressed=" + std::to_string(pointerPressed ? 1 : 0) +
                " tick=" + std::to_string(tick));
        pointerButtonTarget = nextButton;
        pointerButtonParentPath = nextParentPath;
        pointerButtonInstanceKey = nextInstanceKey;
    };
    const auto refreshPointerClipActionTarget = [this, &updatePointerClipActionHover]() {
        if (!movie || !hasPointerStagePosition || resolution.width() <= 0 ||
            resolution.height() <= 0)
            return false;
        const QRectF stage(movie->swf.x, movie->swf.y,
                           movie->swf.width, movie->swf.height);
        if (stage.width() <= 0. || stage.height() <= 0.)
            return false;
        const auto scale = std::min(resolution.width() / stage.width(),
                                    resolution.height() / stage.height());
        if (scale <= 0.)
            return false;
        const QPointF viewportOffset(
            (resolution.width() - stage.width() * scale) / 2.,
            (resolution.height() - stage.height() * scale) / 2.);
        const auto viewportPosition =
            (pointerStagePosition - QPointF(stage.left(), stage.top())) * scale +
            viewportOffset;
        QString nextKey;
        const auto nextTargets = movie->clipActionsAtPoint(
            tick, viewportPosition, resolution, &timelineFrameOverrides, &nextKey);
        // Ruffle re-evaluates the stationary pointer after frame mutations,
        // including when a click is held across the transition. Deliver the
        // resulting ClipEventRollOver/Out before the release is processed.
        return updatePointerClipActionHover(nextTargets, nextKey, true);
    };
    const auto refreshPointerButtonActionTarget =
        [this, &refreshButtonPointerTarget]() {
            const auto nextButton = pointerButtonTarget;
            const auto nextParentPath = pointerButtonParentPath;
            const auto nextInstanceKey = pointerButtonInstanceKey;
            if (nextButton == pointerButtonActionTarget &&
                nextInstanceKey == pointerButtonActionInstanceKey)
                return false;

            const auto previousButton = pointerButtonActionTarget;
            const auto previousParentPath = pointerButtonActionParentPath;
            const auto previousInstanceKey = pointerButtonActionInstanceKey;
            const auto parentObject = [this](const QString &path) {
                if (path.isEmpty() || path == QStringLiteral("root"))
                    return avm1Root;
                if (const auto placed = avm1TimelineInstances.value(path))
                    return placed;
                for (const auto &weak : avm1DynamicClones) {
                    if (const auto clone = weak.lock(); clone &&
                        avmString(clone->get("__timelineInstanceKey")) == path)
                        return clone;
                }
                return AvmObjectPtr{};
            };
            const auto dispatch = [this, &parentObject](uint16_t id,
                                                        const QString &parentPath,
                                                        uint32_t condition) {
                if (!movie || !id)
                    return;
                const auto parent = parentObject(parentPath);
                for (const auto &set : movie->buttonActionSets.value(id)) {
                    if (!buttonConditionMatches(set, condition))
                        continue;
                    if (executeActionRecords(set.records, {}, parent))
                        break;
                }
            };

            const auto previousObject = previousInstanceKey.isEmpty()
                                            ? AvmObjectPtr{}
                                            : avm1TimelineInstances.value(previousInstanceKey);
            const bool previousIsPlaced =
                previousButton && previousObject &&
                avmTruthy(previousObject->get("__timelinePlaced"));
            if (!pointerPressed) {
                if (previousIsPlaced) {
                    queueButtonSounds(previousButton, 0); // OverUp to Idle
                    dispatch(previousButton, previousParentPath, 0x0002u);
                }
                if (nextButton) {
                    queueButtonSounds(nextButton, 1); // Idle to OverUp
                    dispatch(nextButton, nextParentPath, 0x0001u);
                }
            } else if (pressedButtonTarget) {
                if (previousButton == pressedButtonTarget &&
                    nextButton != previousButton && previousIsPlaced)
                    dispatch(previousButton, previousParentPath, 0x0010u);
                else if (nextButton == pressedButtonTarget &&
                         previousButton != nextButton)
                    dispatch(nextButton, nextParentPath, 0x0020u);
            }

            // Track the event target separately from pointerButtonTarget: the
            // latter is refreshed several times while a frame is being bound,
            // but Ruffle dispatches one rollover transition after that frame's
            // display list and scripts settle.
            pointerButtonActionTarget = nextButton;
            pointerButtonActionParentPath = nextParentPath;
            pointerButtonActionInstanceKey = nextInstanceKey;
            refreshButtonPointerTarget();
            return true;
        };
    // Drain worker-initiated label gotos before the clip execution list runs, just
    // as Ruffle's player drains queued actions at the start of `run_frame`. An
    // authored Stop then parks the playhead on the destination frame; an authored
    // Play can resume it there. Both still keep the goto's requested play state
    // until this point, so the queued action is observable on the correct tick.
    if (!avm1PendingLabelGotoFrames.isEmpty()) {
        QVector<uint64_t> pendingFrames;
        pendingFrames.swap(avm1PendingLabelGotoFrames);
        for (const auto frame : pendingFrames) {
            if (avm1NavigationDepth >= 16) {
                paused = true;
                pauseReason = PauseReason::Unsupported;
                break;
            }
            ++avm1NavigationDepth;
            const bool entered = runFrameScript(frame, false);
            --avm1NavigationDepth;
            if (!entered) {
                paused = true;
                pauseReason = PauseReason::Unsupported;
                break;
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
    struct PlayerPassCollectionGuard {
        bool &flag;
        bool previous;
        bool enabled;
        PlayerPassCollectionGuard(bool &value, bool active)
            : flag(value), previous(value), enabled(active) {
            if (enabled)
                flag = true;
        }
        void finish() {
            if (enabled) {
                flag = previous;
                enabled = false;
            }
        }
        ~PlayerPassCollectionGuard() { finish(); }
    };
    for (uint64_t frame = 0; frame < frames; ++frame) {
        // During the stopped-root player pass, loaded clips and still-playing
        // host children share one execution list. Hold their entries through
        // both collections so nested refreshes cannot split the shared drain.
        PlayerPassCollectionGuard playerPassCollection(
            avm1CollectingPlayerPassEntries,
            !avm1ParentSession && paused && pauseReason == PauseReason::Game);
        ++simulationFrameSequence;
        if (metrics.enabled)
            ++metrics.simulationTicks;
        advanceAvm1RootPreload();
        movie->advanceButtonVisualStates();
        // Snapshot loaded clips at the start of this processed player frame,
        // before the host's frame actions can change their playing state.
        for (auto levelIt = avm1LoadedLevels.begin(); levelIt != avm1LoadedLevels.end(); ++levelIt) {
            if (!levelIt->session)
                continue;
            const auto stampClip = levelIt->levelObject ? levelIt->levelObject : levelIt->session->avm1Root;
            if (stampClip)
                levelIt->session->avm1ClipPlayingAtExecPass = avmTruthy(stampClip->get("playing"));
        }
        advanceAvm1LoadedLevels(1);
        if (paused && pauseReason == PauseReason::Game) {
            ++avm1Clock;
            // Bind-only first: a full refresh here would advance the placed
            // clips, and the post-action refresh below advances them again.
            refreshBoundTimeline(avm1Clock, false);
            refreshButtonPointerTarget();
            if (!dispatchAvm1TimelineClipActions(2u)) {
                Logger::global().scoped("session.playhead").debug(
                    "stopped by stopped-root clip action dispatch at clock " +
                    std::to_string(avm1Clock));
                paused = true;
                pauseReason = PauseReason::Unsupported;
                pollAvm1LevelLoads();
                break;
            }
            if (avm1ParentSession && avm1DeferLoadedLevelFrameScriptsToHostPass) {
                refreshBoundTimeline(avm1Clock);
                refreshButtonPointerTarget();
                appendDeferredLoadedLevelFrameScripts();
            } else {
                appendDeferredLoadedLevelFrameScripts(false);
                refreshBoundTimeline(avm1Clock, true, {}, true, false, UINT64_MAX,
                                     false, true);
                refreshButtonPointerTarget();
                playerPassCollection.finish();
                drainDeferredFrameScripts(true, false, UINT64_MAX, false, true);
                // The reference drains its player action queue to empty after
                // the global clip-list pass even when the stage root is stopped.
                // Include queued clone entries and their after-child goto
                // destinations in that same post-player drain.
                drainDeferredFrameScripts(true, true);
                dispatchAvm1TargetClipLoadEvents();
                dispatchAvm1XmlLoadEvents();
            }
            refreshButtonPointerTarget();
            refreshPointerClipActionTarget();
            refreshPointerButtonActionTarget();
            // A stopped root freezes only its own playhead: the reference's
            // clip_exec_list runs every placed clip's run_frame_avm1 regardless
            // of the stage's stop flag, so placed clips keep advancing (and
            // emit their own frame sounds) while the root is stopped.
            queueFrameSounds(avm1Clock, false);
            // Ruffle still reaches Player::update after this stopped-root
            // frame pass, so a child frame action's startDrag follows the
            // current pointer even though the root playhead stays parked.
            updateAvm1DraggedObject();
            pollAvm1LevelLoads();
            continue;
        }
        const bool enteringInitialLevelFrame = avm1FirstLevelFramePending;
        if (enteringInitialLevelFrame)
            avm1FirstLevelFramePending = false;
        else
            ++tick;
        avm1Clock = tick;
        // ENTER_FRAME is broadcast to timeline instances that were on stage
        // for the previous display-list state, before this frame's scripts.
        // Those handlers can change play state and transforms used below.
        for (const auto &runtime : avm2Runtimes)
            if (runtime)
                runtime->dispatchGlobalEvent("enterFrame", {double(tick)});
        // Bind this frame's display list without running any clip's frame
        // action: the root's own scripts run below, and placed clips run
        // theirs in the second refresh after that (reference pre-order).
        refreshBoundTimeline(tick, false);
        refreshButtonPointerTarget();
        if (avm2Runtimes.empty() && !dispatchAvm1TimelineClipActions(2u)) {
            Logger::global().scoped("session.playhead").debug(
                "stopped by timeline clip action dispatch at tick " + std::to_string(tick));
            paused = true;
            pauseReason = PauseReason::Unsupported;
            pollAvm1LevelLoads();
            break;
        }
        for (const auto &runtime : avm2Runtimes)
            if (runtime)
                runtime->advanceNestedTimelines(tick);
        queueFrameSounds(tick);
        // A Stop (0x07) aimed at the stage's own root clip clears only that clip's playing
        // flag, and a clip's timeline tags and entry counter run only while it plays (`../RuffleTrace
        // core/src/avm1/execution.rs` ActionStopWith, `movie_clip.rs:3375-3416 stop()` on the TARGET
        // clip, and `movie_clip.rs:454-472 run_frame_avm1` guarding `avm1_frame_entries` and `run_frame
        // _internal` with `if self.playing()`), so a parked root must not re-enter that frame's DoAction
        // on later visits: measured in debug-tmp/stop-order-audit/nsr-trace.worker.log, re-entering it
        // unloaded and reloaded `_level3` three times across three host frames where the reference loads
        // it once. An authored Play (0x06) or GotoAndPlay (0x81) clears the flag again (`resumeFromAutho
        // redStop` plus `avm1Root->set("playing", true)` in `case 0x06`), so a restarted host runs here;
        // loaded-level execution is handled before these host frame actions on each player pass.
        if (NSR_TRACE_ENABLED("NSR_TRACE_LEVEL_CREDIT") && avm1ParentSession)
            Logger::global().scoped("avm1.level").debug(
                "child pass pending=" + std::to_string(avm1FirstLevelFramePending ? 1 : 0) +
                " tick=" + std::to_string(tick) +
                " rootPlaying=" + std::to_string(avm1Root ? avmNumber(avm1Root->get("playing")) : -1.) +
                " entries=" + std::to_string(avm1FrameEntries));
        // The AVM1 execution list visits already placed child clips before the
        // root when they were instantiated later. Collect the regular child
        // pass before root actions so queued entries can be ordered by both
        // player-wide instantiation and root-frame tag position.
        // Defer the existing host children until the loaded-level entries from
        // this same Player pass are available. The reference's clip_exec_list
        // is player-wide and prepends newer clips, so execution order follows
        // global instantiation sequence even when clips belong to loaded levels.
        if (avm1ParentSession && avm1DeferLoadedLevelFrameScriptsToHostPass) {
            refreshBoundTimeline(tick);
            refreshButtonPointerTarget();
            appendDeferredLoadedLevelFrameScripts();
        } else {
            appendDeferredLoadedLevelFrameScripts();
            refreshBoundTimeline(tick, true, {}, true, false, UINT64_MAX, false, true);
            refreshButtonPointerTarget();
            playerPassCollection.finish();
            const auto rootFrameIndex =
                tick % std::max<size_t>(1, movie->timeline.frames.size());
            const auto rootScripts = movie->timeline.frameScripts.value(rootFrameIndex);
            const auto rootScriptTagOrders =
                movie->timeline.frameScriptTagOrders.value(rootFrameIndex);
            const auto rootFrameCount = std::max<size_t>(1, movie->timeline.frames.size());
            const bool skipStartupRootActions =
                avm1StartupRootFrameActionsRun && (tick % rootFrameCount) == 0;
            const bool rootIsPlaying =
                avm1Root && avmNumber(avm1Root->get("playing")) != 0.;
            const auto beforeRootTagOrder =
                !avm1ParentSession && avm1LoadedLevels.isEmpty() &&
                        rootIsPlaying && !skipStartupRootActions &&
                        !rootScripts.isEmpty() && !rootScriptTagOrders.isEmpty()
                    ? rootScriptTagOrders.front()
                    : UINT64_MAX;
            // On a host-only frame, a newly placed child whose root placement
            // follows the first DoAction must enter after that script. Loaded
            // levels retain the player's full shared clip-list ordering.
            drainDeferredFrameScripts(true, false, beforeRootTagOrder, false, true);
        }
        const auto rootPlaying = avm1Root ? avmNumber(avm1Root->get("playing")) : 1.;
        bool skipStartupRootActions = false;
        if (avm1StartupRootFrameActionsRun) {
            const auto frameCount = std::max<size_t>(1, movie->timeline.frames.size());
            skipStartupRootActions = (tick % frameCount) == 0;
            avm1StartupRootFrameActionsRun = false;
        }
        if (rootPlaying != 0.) {
            if (!runFrameScript(tick, true, !skipStartupRootActions)) {
                Logger::global().scoped("session.playhead").debug(
                    "stopped by root frame script at tick " + std::to_string(tick));
                paused = true;
                pauseReason = PauseReason::Unsupported;
                pollAvm1LevelLoads();
                break;
            }
            // Ruffle enters the current frame before determine_next_frame()
            // stops a fully loaded one-frame clip (movie_clip.rs:1429-1471).
            // Apply the root's NextFrame::Same result after its frame actions,
            // not during the initial display-list bind.
            if (!enteringInitialLevelFrame &&
                movie->timeline.frames.size() <= 1 && avm1Root &&
                avmNumber(avm1Root->get("playing")) != 0.)
                avm1Root->set("playing", false);
        }
        finalizeAvm1LevelInstantiations();
        // The display pass before the action block already bound this frame.
        // If its actions stopped the clip, refreshing from the pre-advance tick
        // would select the preceding frame and discard the frame that ran Stop.
        if (!(avm1ParentSession && paused && pauseReason == PauseReason::Game))
            refreshBoundTimeline(tick, false, {}, false, false, UINT64_MAX, true);
        refreshButtonPointerTarget();
        appendDeferredLoadedLevelFrameScripts();
        drainDeferredFrameScripts(
            !avm1DeferLoadedLevelFrameScriptsToHostPass, true);
        dispatchAvm1TargetClipLoadEvents();
        dispatchAvm1XmlLoadEvents();
        refreshButtonPointerTarget();
        if (refreshPointerClipActionTarget()) {
            refreshBoundTimeline(tick, false, {}, false);
            refreshButtonPointerTarget();
        }
        refreshPointerButtonActionTarget();
        // A frame script can jump the playhead and stop it. `frames` was
        // computed from the elapsed wall time before this loop, so consuming
        // another iteration here would advance past that stop even though
        // the movie is paused. Honor navigation immediately at the frame
        // boundary -- but an authored root Stop (ActionStop 0x07) freezes only
        // the root playhead: the reference keeps placed clips advancing for
        // the rest of the elapsed time (the clip_exec_list runs every clip's
        // run_frame_avm1 regardless of the stage's stop flag), so a Game pause
        // re-enters the loop's stopped-root path instead of ending the advance.
        if (paused && pauseReason != PauseReason::Game) {
            pollAvm1LevelLoads();
            break;
        }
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
            if (paused) {
                pollAvm1LevelLoads();
                break;
            }
        }
        // Ruffle's Player::run_frame wraps its AVM1 phase in Player::update,
        // which synchronizes startDrag after the frame actions have completed.
        // A frame action may create the drag without another pointer event.
        updateAvm1DraggedObject();
        // Batched advances still represent separate player ticks. Resolve
        // loads started in this frame before processing the next frame.
        pollAvm1LevelLoads();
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
                           rootNavigationRefreshCallsStart) +
            " sequence=" +
            std::to_string((metrics.timelineSequenceAssignmentNanoseconds -
                            timelineSequenceAssignmentNanosecondsStart) / 1000) + "us/" +
            std::to_string(metrics.timelineSequenceAssignmentCalls -
                           timelineSequenceAssignmentCallsStart) +
            " naming=" +
            std::to_string((metrics.timelineNamingTraversalNanoseconds -
                            timelineNamingTraversalNanosecondsStart) / 1000) + "us/" +
            std::to_string(metrics.timelineNamingTraversalCalls -
                           timelineNamingTraversalCallsStart) +
            " walk=" +
            std::to_string((metrics.timelineRefreshWalkNanoseconds -
                            timelineRefreshWalkNanosecondsStart) / 1000) + "us/" +
            std::to_string(metrics.timelineRefreshWalkCalls - timelineRefreshWalkCallsStart) +
            " placement_index=" +
            std::to_string((metrics.timelineActivePlacementIndexNanoseconds -
                            timelineActivePlacementIndexNanosecondsStart) / 1000) + "us/" +
            std::to_string(metrics.timelineActivePlacementIndexCalls -
                           timelineActivePlacementIndexCallsStart) +
            " child_cache=" +
            std::to_string((metrics.timelineChildCacheNanoseconds -
                            timelineChildCacheNanosecondsStart) / 1000) + "us/" +
            std::to_string(metrics.timelineChildCacheCalls - timelineChildCacheCallsStart) +
            " onstage=" +
            std::to_string((metrics.timelineOnStageNanoseconds -
                            timelineOnStageNanosecondsStart) / 1000) + "us/" +
            std::to_string(metrics.timelineOnStageCalls - timelineOnStageCallsStart) +
            " placement_entries=" +
            std::to_string(metrics.timelinePlacementEntriesScanned -
                           timelinePlacementEntriesScannedStart) +
            " child_entries=" +
            std::to_string(metrics.timelineChildEntriesVisited -
                           timelineChildEntriesVisitedStart) +
            " target_session=" +
            std::to_string(metrics.targetSessionFastPathHits -
                           targetSessionFastPathHitsStart) + "/" +
            std::to_string(metrics.targetSessionFallbackSearches -
                           targetSessionFallbackSearchesStart) +
            " clones=" + std::to_string(avm1DynamicClones.size()) +
            " levels=" + std::to_string(avm1LoadedLevels.size()) +
            " timers=" + std::to_string(timers.snapshot().size()));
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
    // The reference worker drives its loader executor after Player::tick returns.
    // Resolve local level-load futures at this same outer tick boundary, after
    // the host's frames for this advance have run.
    pollAvm1LevelLoads();
}
void AvmSession::advanceAvm1LoadedLevels(uint64_t hostFrames) {
    const auto deferLevelEntries = [this](AvmSession &loaded) {
        for (auto entry = loaded.avm1DeferredFrameScripts.begin();
             entry != loaded.avm1DeferredFrameScripts.end();) {
            if (!entry->afterPlayerPass ||
                (entry->kind != DeferredFrameScript::Kind::Clip &&
                 entry->kind != DeferredFrameScript::Kind::Level)) {
                ++entry;
                continue;
            }
            if (entry->kind == DeferredFrameScript::Kind::Clip)
                entry->targetSession = &loaded;
            auto *queueOwner = this;
            if (entry->kind == DeferredFrameScript::Kind::Clip &&
                entry->playerExecutionPass) {
                // Ruffle drains one player-wide action queue after the global clip
                // pass. Nested AvmSession queues must reach that owner together so
                // their shared execution sequences determine the order.
                while (queueOwner->avm1ParentSession)
                    queueOwner = queueOwner->avm1ParentSession;
            }
            if (NSR_TRACE_ENABLED("NSR_TRACE_AVM1_ENTRY_QUEUE"))
                Logger::global().scoped("avm1.queue").debug(
                    "handoff kind=" + std::string(entry->kind == DeferredFrameScript::Kind::Clip ? "clip" : "level") +
                    " sim=" + std::to_string(simulationFrameSequence) +
                    " key=" + (entry->target
                                    ? avmString(entry->target->get(QStringLiteral("__timelineInstanceKey"))).toStdString()
                                    : std::string("level" + std::to_string(entry->levelId))) +
                    " execSequence=" + std::to_string(entry->executionSequence) +
                    " execPass=" + std::to_string(entry->playerExecutionPass ? 1 : 0) +
                    " afterChild=" + std::to_string(entry->afterChildPass) +
                    " afterPlayer=" + std::to_string(entry->afterPlayerPass) +
                    " from=" + std::to_string(reinterpret_cast<uintptr_t>(&loaded)) +
                    " into=" + std::to_string(reinterpret_cast<uintptr_t>(queueOwner)));
            queueOwner->avm1DeferredLoadedLevelFrameScripts.push_back(*entry);
            entry = loaded.avm1DeferredFrameScripts.erase(entry);
        }
    };
    auto loadedLevelIds = avm1LoadedLevels.keys();
    // Ruffle inserts each level clip into the player-wide AVM1 execution list
    // when GetURL creates it, prepending the newest level. Visit those roots in
    // that same order so children created during the pass receive matching
    // player-wide clip sequences.
    std::sort(loadedLevelIds.begin(), loadedLevelIds.end(), [this](int a, int b) {
        const auto aLevel = avm1LoadedLevels.constFind(a);
        const auto bLevel = avm1LoadedLevels.constFind(b);
        if (aLevel != avm1LoadedLevels.cend() && bLevel != avm1LoadedLevels.cend() &&
            aLevel->executionSequence != bLevel->executionSequence)
            return aLevel->executionSequence > bLevel->executionSequence;
        return a > b;
    });
    for (const auto levelId : loadedLevelIds) {
        auto it = avm1LoadedLevels.find(levelId);
        if (it == avm1LoadedLevels.end())
            continue;
        if (!it->session)
            continue;
        it->session->speed = speed;
        // The instantiating visit is over once this host frame's post-frame walk runs, so a later
        // `GotoFrame` aimed at the level navigates it normally again.
        it->session->avm1LevelInstantiatedThisVisit = false;
        // A loaded level is a clip in the host's clip_exec_list, and the reference runs that list
        // for every player frame it PROCESSES (`../RuffleTrace/core/src/player.rs:559` tick loop,
        // `:579` frames_advanced_total, `../RuffleTrace/core/src/avm1/runtime.rs:510` walk),
        // which a stopped root does not stop: the extended stack gate proves the level keeps
        // running while its host loops. Only a non-halt pause (runner/startup/unsupported) freezes
        // the crediting, and the credit below is bounded by the host frames not yet run, so a
        // multi-frame advance command cannot replay the level 87 frames past its playfield.
        if ((paused && pauseReason != PauseReason::Game) || hostFrames == 0)
            continue;
        // The frame that loaded the level instantiated its clip mid-frame, so that frame
        // does not also run it; skip one host advance per load.
        // The frame that loaded the level instantiated its clip mid-frame and the walk had
        // already taken its list snapshot, so that frame does not run the level; seeding the
        // level's last-processed sequence at creation is exactly that exclusion (`../RuffleTrace
        // core/src/avm1/runtime.rs:510` walk plus `../RuffleTrace/core/src/avm1/loader.rs:1791`
        // instantiation), and the rest of the command's host frames DO run it - skipping a whole
        // command instead left `avm1.clip._level3.width` 40 against the reference's 290 one host
        // frame behind (`duel-c4.probe.txt`).
        if (it->advanceSkip > 0) {
            --it->advanceSkip;
            continue;
        }
        // A loaded level parks at its authored last frame like any movie clip. The extended
        // stack gate (`level-empty-first-frame-demo.swf`, five looping host frames against a
        // three-frame level) pins the reference at `avm1.clip._level2.currentFrame` 3 after
        // twenty host frames AND after forty-four, while a cycling level answered 2 - so the
        // playhead stops at its last frame (`docs/swf-spec-19.txt:1157-1163` `Play frame: ...
        // stays on the last frame`, `../RuffleTrace/core/src/display_object/movie_clip.rs:1385
        // NextFrame::Same` calling stop), which is what keeps rabbitkiller's `_level2`/`_level3`
        // off the end-game panel rows its 87/88 clocks were drawing.
        // A host halted by its own AVM1 Stop stops crediting every loaded level: the halt is of
                //        // the whole host advance, not of the level's playhead (`../RuffleTrace core/src
        // `../RuffleTrace core/src display_object/movie_clip.rs:3375-3416 sets playing false, and
        // the `host-*` fixture pins expect the level clocks to hold).
        // Without this the level clocks climbed with the host budget, which is how rabbitkiller drew
        // `avm1.clip._level2.frameEntries` 88 against the reference's 4-8.
        // The halt belongs to the HOST session, not the loaded level: testing this session froze
        // every parked level (rabbitkiller dropped to `raw_nsr=59 norm_nsr=43` and its clocks read
                // `nsr=2 ruffle=4.0` and `nsr=3 ruffle=8.0`).
        // The host session is the one with no parent; only its halt stops the crediting.
        // A Stop aimed at the stage halts the stage's own playhead, not the loaded levels': the reference
        // walks the whole clip execution list every host frame (runtime.rs:510-527) and each clip's incre
        // ment is guarded by ITS OWN playing flag (movie_clip.rs:465-470), and an explicit navigation (t
        // he host's `GetURL` + `GotoFrame` + `Play` on the level, recorded for this host visit) re-arms t
        // hat clip - rabbitkiller's reference stream runs the levels' own `gotoAndPlay`/`play` block (`0x8
        // a`, `0x96`, `0x3d`, `0x1d` for `_level3` and `_level2`) which NSR skipped, leaving raw 55 of 65.
        const auto navigatedThisVisit =
            it->lastNavigationEntryHostSequence == simulationFrameSequence;
        if (navigatedThisVisit && it->levelObject)
            it->levelObject->set("playing", true);
        // A stopped loaded-level root still owns playing child clips in the
        // player's execution list. Let advanceFrames enter its stopped-root
        // path so those children take their frame passes; that path leaves the
        // level root's own playhead and frame-entry count parked.
        // Credit only the host player frames this clip has not already run, as WHOLE frames.
        auto credit = it->lastHostSequence < simulationFrameSequence
                          ? std::min<uint64_t>(hostFrames,
                                               simulationFrameSequence - it->lastHostSequence)
                          : 0;

        // No extra skip for a navigation visit: the reference walks the clip execution list ONCE per
        // PROCESSED player frame (core/src/avm1/runtime.rs:510-527) and every clip's pass, navigated or not,
        // bumps its entry counter once under its own playing flag (core/src/display_object/movie_clip.rs:453-
        // 498, increment at :491); the frame that INSTANTIATED the level is excluded because the snapshot at
        // runtime.rs:510-512 had already passed the new member, which src/avm_session.cpp:1327 `advanceSkip` and
        // the load-site `lastHostSequence` seeding already model. The old skip-on-nav hack was a pin-fit:
        // with the playhead-advance charge gate below it double-penalizes the same visit.

        if (NSR_TRACE_ENABLED("NSR_TRACE_LEVEL_CREDIT"))
            Logger::global().scoped("avm1.level").debug(
                "credit visit sim=" + std::to_string(simulationFrameSequence) +
                " entries=" + std::to_string(it->session->avm1FrameEntries) +
                " prev=" + std::to_string(it->lastHostSequence) +
                " executed=" + std::to_string(hostFrames) +
                " credit=" + std::to_string(credit) +
                " paused=" + std::to_string(it->session->paused) +
                " navigated=" + std::to_string(navigatedThisVisit) +
                " firstFramePending=" + std::to_string(it->session->avm1FirstLevelFramePending ? 1 : 0) +
                " passPlaying=" + std::to_string(it->session->avm1ClipPlayingAtExecPass ? 1 : 0) +
                " level=" + std::to_string(it->levelObject ? 1 : 0) +
                " clipPlaying=" + std::to_string(it->levelObject ? avmNumber(it->levelObject->get("playing")) : -1.) +
                " rootPlaying=" + std::to_string(it->session->avm1Root
                                                        ? avmNumber(it->session->avm1Root->get("playing"))
                                                        : -1.) +
                " target=" + (it->levelObject ? avmString(it->levelObject->get(QStringLiteral("__timelineTargetPath"))).toStdString() : std::string("-")) +
                " clock=" + std::to_string(it->session->avm1Clock) +
                " tick=" + std::to_string(it->session->tick));
        it->lastHostSequence = simulationFrameSequence;
        const bool playingAtPass = it->session->avm1ClipPlayingAtExecPass;
        if (credit > 0) {
            // Ruffle's MovieClip::run_frame_avm1 increments the entry count and applies the
            // current frame's tags only when this clip is playing. Still run the AvmSession frame
            // pass for a stopped level: its own stopped-root path advances any playing child
            // clips in the global execution list while leaving this root's timeline parked.
            const auto entriesBefore = it->session->avm1FrameEntries;
            const auto previousDeferLoadedEntries =
                it->session->avm1DeferLoadedLevelFrameScriptsToHostPass;
            it->session->avm1DeferLoadedLevelFrameScriptsToHostPass = true;
            it->session->advanceFrames(credit);
            it->session->avm1DeferLoadedLevelFrameScriptsToHostPass =
                previousDeferLoadedEntries;
            deferLevelEntries(*it->session);
            if (playingAtPass)
                it->session->avm1FrameEntries = entriesBefore + credit;
            if (NSR_TRACE_ENABLED("NSR_TRACE_LEVEL_CREDIT"))
                Logger::global().scoped("avm1.level").debug(
                    "credit result sim=" + std::to_string(simulationFrameSequence) +
                    " entries=" + std::to_string(it->session->avm1FrameEntries) +
                    " tick=" + std::to_string(it->session->tick) +
                    " paused=" + std::to_string(it->session->paused) +
                    " rootPlaying=" + std::to_string(it->session->avm1Root
                        ? avmNumber(it->session->avm1Root->get("playing")) : -1.));
        }

        if (credit == 0) {
            // A host visit that NAVIGATED a parked level RE-ARMS it and re-runs its CURRENT frame block
            // without advancing its tick: an authored `Play` (0x06) clears the level clip's stopped state
            // (`../RuffleTrace core/src/avm1/activation.rs:1873-1884` -> `movie_clip.rs:3419-3420` sets
            // playing), and the reference then runs that clip's frame tags (`runtime.rs:510` visits every
            // clip in the execution list, `movie_clip.rs:453-470` runs the tags under the clip's OWN
            // playing flag). `host-extra-stop-after-nav-demo.swf` re-emits the level's frame-1 preloader
            // group and its trailing `GotoFrame 0` + `Play` (0x81/0x06, the self-loop of
            // `tests/fixtures/level-nav-continues-playing.swf`) every host tick - 16 of the 28 reference
            // opcode lines at first_div=0 (debug-tmp/duel-replay2.txt) - while that goto pins
            // `avm1.clip._level3.currentFrame` at 1. The Stop's park stays for visits the host did NOT
            // navigate, which is what keeps `menu-loop-level-reload-demo` and `host-walk-order-level-stop
            // demo` clocks parked today (debug-tmp/sweep-replay2-menu.txt).
            // Re-run the level's CURRENT frame action block on EVERY host visit, not only on the visits
            // the host navigated: at first_div=48 on the documented rabbitkiller route (`debug-tmp/rk-
            // shotdiag.probe`, `debug-tmp/duel-rk-shotdiag.txt`) the reference stream repeats `offset=0
            // opcode=0x8a`, `6 0x96`, `26 0x96`, `32 0x1d` for `_level3` and `_level2` once per host visit
            // (its lines 50-57), while NSR emitted only the host's `0x81`/`0x06` pair there - the reference
            // visits every clip in the execution list each processed frame (`../RuffleTrace core/src/avm1/
            // runtime.rs:510`) and the clip's own frame tags run under its playing flag (`movie_clip.rs:453-470`),
            // so a visited level re-runs its current frame without moving that frame's playhead.
            it->session->paused = false;
            it->session->pauseReason = PauseReason::Runner;
            const auto previousDeferLoadedEntries =
                it->session->avm1DeferLoadedLevelFrameScriptsToHostPass;
            it->session->avm1DeferLoadedLevelFrameScriptsToHostPass = true;
            it->session->refreshBoundTimeline(it->session->tick, true);
            it->session->avm1DeferLoadedLevelFrameScriptsToHostPass =
                previousDeferLoadedEntries;
            deferLevelEntries(*it->session);
            if (it->levelObject)
                it->levelObject->set("playing", true);
            continue;
        }
        const auto levelFrames = it->session->movie
                                    ? it->session->movie->timeline.frames.size()
                                    : size_t(0);
        // A loaded level stops only where its own timeline says so: an AVM1 `Stop` (0x07)
        // (`docs/avm1-action-catalog.json:1313`) clears the clip's playing flag (`../RuffleTrace
        // core/src/display_object/movie_clip.rs:3375-3416` stop sets playing false) and parks the
        // clock on that frame - the extended stack gate proves frame 2 of 4 with `playing` 0,
        // `duel-b1.probe.txt`. Without such a Stop the clip WRAPS at its last loaded frame
        // (`../RuffleTrace core/src/display_object/movie_clip.rs:1355-1373` runs an implicit
        // `run_goto(1, true)` for a playing clip at its last frame with an End tag), so the
        // reference answers `avm1.clip._level3.currentFrame` 7 then 2 as the host keeps looping;
        // parking every level at its last frame was what froze the mask level at 7 while the
        // playfield rows scrolled.
        if (it->session->paused) {
            it->session->paused = true;
            it->session->pauseReason = PauseReason::Game;
            if (it->levelObject) {
                it->levelObject->set("playing", false);
                it->levelObject->set("currentFrame",
                                    double(std::min<uint64_t>(it->session->tick + 1,
                                                              levelFrames > 0 ? levelFrames : 1)));
            }
            // The frame pass that executed Stop already bound this parked frame.
        }
        // A stopped root still receives each host player-frame visit. The advance dispatch above
        // already ran either the re-run (stopped level clip) or the whole-frame advance for this visit.
        // A crediting advance leaves the level's own `currentFrame` debug key at whatever
        // `AvmSession::refreshBoundTimeline` last stamped, and its explicit-navigation branch
        // (`src/avm_session.cpp:3859-3871`, keyed on `__timelineExplicitFrame`, which a goto sets at
        // `src/avm_session_playhead.cpp:891`) restamps only while the stored tick is behind - so once
        // the level ran its own `ActionGotoFrame` (0x81, `docs/avm1-action-catalog.json:1281`) the
        // key kept answering 4 three host frames in while the clip's tick had reached the goto
        // target, the reference's `avm1.clip._level3.currentFrame` 7 (`duel-c10.probe.txt`).
        if (it->levelObject && !it->session->paused)
            it->levelObject->set("currentFrame",
                                double(it->session->tick % uint64_t(levelFrames > 0 ? levelFrames : 1) + 1));
        if (it->levelObject) {
            const auto loadedFrames = it->session->movie
                                          ? double(it->session->avm1RootFramesLoaded())
                                          : 0.;
            it->levelObject->set("framesLoaded", loadedFrames);
            it->levelObject->set("_framesloaded", loadedFrames);
        }
        // Diagnostic only (NSR_TRACE_LEVEL_PLACEMENT): the duel's remaining rabbitkiller gap is the level's
        // placed children, not its entry credit - the reference answers `avm1.clip._level2.childCount` 15 with
        // `width` 559.6 and `height` 139.05 at probe 10 while NSR answers 0 there and had answered 8 at the
        // first post-click dump (debug-tmp/duel-rk-revert4.txt), so something UNPLACES them. This record names
        // the visit where the count moves without touching behavior: `c/p` is the level root's children over its
        // children carrying `__timelinePlaced` (src/avm_session_timeline.cpp:939 sets that flag, the cached-refresh
        // sweep at src/avm_session_timeline.cpp:551 and the absent-placement sweep at :1328 clear it).
        if (NSR_TRACE_ENABLED("NSR_TRACE_LEVEL_PLACEMENT")) {
            const auto placementDigest = [](const AvmObjectPtr &root) {
                if (!root)
                    return std::string("-");
                size_t placed = 0;
                for (size_t index = 0; index < root->childCount(); ++index) {
                    const auto child = root->childAt(index);
                    if (child && avmTruthy(child->get(QStringLiteral("__timelinePlaced"))))
                        ++placed;
                }
                return std::to_string(root->childCount()) + "/" + std::to_string(placed);
            };
            Logger::global().scoped("avm1.level").debug(
                "level placement id=" +
                std::to_string(reinterpret_cast<std::uintptr_t>(it->session.get())) +
                " sim=" + std::to_string(simulationFrameSequence) +
                " target=" + (it->levelObject
                                    ? avmString(it->levelObject->get(QStringLiteral("__timelineTargetPath")))
                                          .toStdString()
                                    : std::string("-")) +
                " clock=" + std::to_string(it->session->avm1Clock) +
                " tick=" + std::to_string(it->session->tick) +
                " paused=" + std::to_string(it->session->paused) +
                " c/p=" + placementDigest(it->session->avm1Root) +
                " fresh=" + std::to_string(it->replacementFresh) +
                " nav=" + std::to_string(navigatedThisVisit) +
                " playing=" + std::to_string(it->levelObject
                                                              ? avmTruthy(it->levelObject->get(QStringLiteral("playing")))
                                                              : 1) +
                " quiet=" + std::to_string(it->session->lastQuietRefreshFrame) +
                " adv=" + std::to_string(it->session->quietRefreshAdvancedChildren) +
                // How many PLACEMENTS the level's parsed timeline has AT its current tick: non-zero
                // with `c/p=n/0` means the bind walk skipped the parked frame while a zero count means
                // the loader dropped that frame's tags (src/avm_session_timeline.cpp:462 reads the same map).
                " plc=" + std::to_string(!it->session->movie || it->session->movie->timeline.frames.empty()
                    ? -1
                    : int(it->session->movie->timeline
                          .frames[std::min<size_t>(size_t(it->session->tick),
                              it->session->movie->timeline.frames.size() - 1)].size())));
        }
    }
}

void AvmSession::appendDeferredLoadedLevelFrameScripts(bool afterPlayerPass) {
    for (auto &entry : avm1DeferredLoadedLevelFrameScripts) {
        entry.order = ++avm1DeferredFrameScriptOrder;
        entry.afterPlayerPass = afterPlayerPass;
        avm1DeferredFrameScripts.push_back(std::move(entry));
    }
    avm1DeferredLoadedLevelFrameScripts.clear();
}

void AvmSession::dispatchAvm1TargetClipLoadEvents() {
    for (auto it = avm1LoadedLevels.begin(); it != avm1LoadedLevels.end(); ++it) {
        if (!it->targetClip || !it->targetClipLoadEventPending || !it->session ||
            it->session->avm1FirstLevelFramePending || !it->targetObject)
            continue;
        it->targetClipLoadEventPending = false;
        const auto onLoad = it->targetObject->get(QStringLiteral("onLoad"));
        if (const auto callable = std::get_if<AvmCallablePtr>(&onLoad);
            callable && *callable)
            (*callable)->call(it->targetObject, {});
    }
}

void AvmSession::dispatchAvm1XmlLoadEvents() {
    std::vector<Avm1PendingXmlLoad> ready;
    for (auto it = avm1PendingXmlLoads.begin();
         it != avm1PendingXmlLoads.end();) {
        if (it->dueFrame > simulationFrameSequence) {
            ++it;
            continue;
        }
        ready.push_back(std::move(*it));
        it = avm1PendingXmlLoads.erase(it);
    }
    for (const auto &load : ready) {
        if (!load.document)
            continue;
        load.document->set(QStringLiteral("loaded"), load.success);
        if (load.success) {
            load.document->set(QStringLiteral("_bytesLoaded"),
                               double(load.byteLength));
            load.document->set(QStringLiteral("_bytesTotal"),
                               double(load.byteLength));
        }
        const auto onLoad = getAvm1Member(
            load.document, QStringLiteral("onLoad"));
        if (const auto callable = std::get_if<AvmCallablePtr>(&onLoad);
            callable && *callable)
            (*callable)->call(load.document, {load.success});
    }

    QVector<std::shared_ptr<AvmSession>> loadedSessions;
    for (auto it = avm1LoadedLevels.cbegin();
         it != avm1LoadedLevels.cend(); ++it)
        if (it->session)
            loadedSessions.push_back(it->session);
    for (const auto &loaded : loadedSessions)
        loaded->dispatchAvm1XmlLoadEvents();
}

void AvmSession::finalizeAvm1LevelInstantiations() {
    for (auto it = avm1LoadedLevels.begin(); it != avm1LoadedLevels.end(); ++it) {
        if (!it->session || !it->session->avm1LevelInstantiatedThisVisit)
            continue;
        auto &loaded = *it->session;
        loaded.avm1LevelInstantiatedThisVisit = false;
        loaded.tick = 0;
        loaded.avm1Clock = 0;
        loaded.fractional = 0;
        loaded.paused = false;
        loaded.pauseReason = PauseReason::Runner;
        loaded.avm1ClipPlayingAtExecPass = true;
        if (loaded.avm1Root) {
            loaded.avm1Root->set("currentFrame", 0.);
            loaded.avm1Root->set("_currentframe", 0.);
            loaded.avm1Root->set("playing", true);
            loaded.avm1Root->set("__timelineExplicitFrame", false);
        }
        if (it->levelObject) {
            it->levelObject->set("currentFrame", 0.);
            it->levelObject->set("_currentframe", 0.);
            it->levelObject->set("playing", true);
            it->levelObject->set("__timelineExplicitFrame", false);
        }
    }
}

bool AvmSession::gotoLabel(const QString &label, bool play) {
    if (!movie)
        return false;
    const auto frame = movie->frameIndexForLabel(label);
    if (!frame)
        return false;
    queueAvm1TimelineStreamStops(avm1Root);
    tick = *frame;
    avm1Clock = tick;
    fractional = 0;
    if (avm1Root) {
        avm1Root->set("currentFrame", double(tick + 1));
        avm1Root->set("playing", play);
        avm1Root->set("__timelineExplicitFrame", true);
        avm1Root->set("__timelineLastSessionTick", double(tick));
    }
    // Ruffle's `goto_frame_now` applies StopOrPlay BEFORE it runs the destination
    // frame's actions. Set the playback state first so an authored Stop or Play
    // on that frame wins; assigning it after `refreshBoundTimeline` would undo
    // the frame script and make `goto <label> play=1` resume a stopped scene.
    paused = !play;
    pauseReason = play ? PauseReason::Runner : PauseReason::Game;
    refreshBoundTimeline(tick, true, {}, false);
    queueFrameSounds(tick, true);
    // Ruffle's explicit goto queues the destination frame's DoAction on the
    // player action queue; it reaches that action at the START of the next tick,
    // before the clip execution list advances the playhead. Without the queued
    // entry, the Stop on MRS's `Tableau1` frame was only discovered when the
    // playhead came back around, so `goto ... play=1` ran through the life-loss
    // ladder. Running it inline here would fix the playhead but emit the opcode
    // one step too early, so leave it for advance().
    avm1PendingLabelGotoFrames.push_back(tick);
    // A label seek re-binds the destination frame without advancing placed clips:
    // the reference's run_goto keeps existing children, and a stopped root's
    // Player.tick returns early, so child playheads stay put until the root
    // plays again (cf22's GotoFrame stop froze m and its frame-2 Move).
    Logger::global().scoped("session.timeline").debug(
        "navigated to label " + label.toStdString() + " frame " + std::to_string(tick + 1));
    return true;
}
void AvmSession::save(const QString &path) const {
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
    const auto savedWallClockMs = avm1ElapsedMilliseconds();
    QJsonObject state{{"format", "NativeSwfRunner.timeline-state"},
                      {"version", 2},
                      {"runtimeState", playable ? "native" : "timeline"},
                      {"pauseReason", pauseReasonName},
                      {"swf", movie->path},
                      {"sha256", QString::fromLatin1(movie->hash)},
                      {"tick", QString::number(tick)},
                      {"frame", QString::number(tick + 1)},
                      {"simulationFrameSequence", QString::number(simulationFrameSequence)},
                      {"fractional", fractional},
                      {"speed", speed},
                      {"width", resolution.width()},
                      {"height", resolution.height()},
                      {"focused", focused},
                      {"pointerPressed", pointerPressed},
                      {"pressedButtonTarget", int(pressedButtonTarget)},
                      {"pressedButtonParentPath", pressedButtonParentPath},
                      {"paused", paused}};
    state.insert("avm1ElapsedMs", QString::number(savedWallClockMs));
    state.insert("wallClockMs", QString::number(savedWallClockMs));
    state.insert("avm1RandomSeed", QString::number(avm1RandomSeed));
    state.insert("avm1RandomDrawCount", QString::number(avm1RandomDrawCount));
    state.insert("stageQuality", movie->stageQuality->name());
    state.insert("qualityReturnToBest", movie->stageQuality->returnMode == StageQuality::Best);
    auto savedReturnQuality = *movie->stageQuality;
    savedReturnQuality.mode = movie->stageQuality->returnMode;
    state.insert("qualityReturnMode", savedReturnQuality.token());
    QJsonArray inputState;
    for (const auto &event : input)
        inputState.append(QJsonObject{{"type", event.type}, {"x", event.x}, {"y", event.y},
                                      {"pressed", event.pressed}, {"modifiers", event.modifiers},
                                      {"textinput", event.hasTextInput}});
    state.insert("input", inputState);
    QJsonArray soundState;
    for (const auto &event : timelineSoundEvents)
        soundState.append(QJsonObject{{"action", event.action},
                                      {"asset", int(event.assetId)},
                                      {"stream", event.stream},
                                      {"streamStartFrame", event.streamStartFrame
                                                               ? QJsonValue(double(*event.streamStartFrame))
                                                               : QJsonValue(QJsonValue::Undefined)},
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
    state.insert("editableTextParentKey", focusedEditableTextParentKey);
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
void AvmSession::restore(const QString &path) {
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
    const int stateVersion = o["version"].toInt();
    if (o["format"] != "NativeSwfRunner.timeline-state" ||
        (stateVersion != 1 && stateVersion != 2))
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
    if (o.contains("frame")) {
        bool displayFrameOk = false;
        const auto displayFrame = o.value("frame").toString().toULongLong(&displayFrameOk);
        if (!displayFrameOk || displayFrame != frame + 1)
            fail("Invalid one-based frame in save state");
    }
    bool simulationFrameSequenceOk = true;
    const auto savedSimulationFrameSequence =
        o.value("simulationFrameSequence").isUndefined()
            ? frame
            : o.value("simulationFrameSequence").toString().toULongLong(
                  &simulationFrameSequenceOk);
    if (!simulationFrameSequenceOk || savedSimulationFrameSequence > 1000000000000ULL)
        fail("Invalid simulation-frame sequence in save state");
    auto swfPath = o["swf"].toString();
    if (!QFileInfo::exists(swfPath)) {
        const auto besideState = QFileInfo(path).dir().filePath(QFileInfo(swfPath).fileName());
        if (QFileInfo::exists(besideState))
            swfPath = besideState;
    }
    if (!QFileInfo::exists(swfPath))
        fail("The original SWF is missing; place it beside the saved runnable/state.");
    AvmSession restored;
    restored.open(swfPath);
    if (QString::fromLatin1(restored.movie->hash) != o["sha256"].toString())
        fail("The SWF has changed; this state belongs to a different file.");
    bool avm1ElapsedOk = true;
    const auto wallClockValue = o.value("wallClockMs").isUndefined()
                                    ? o.value("avm1ElapsedMs")
                                    : o.value("wallClockMs");
    const auto avm1ElapsedOffset = wallClockValue.isUndefined()
                                       ? uint64_t(0)
                                       : wallClockValue.toString().toULongLong(&avm1ElapsedOk);
    if (!avm1ElapsedOk)
        fail("Invalid AVM1 elapsed-time save-state field");
    restored.avm1ElapsedBaseMs = avm1ElapsedOffset;
    restored.avm1ClockStart = std::chrono::steady_clock::now();
    if (o.contains("stageQuality")) {
        const auto mode = StageQuality::parse(o.value("stageQuality").toString());
        if (!mode)
            fail("Invalid stage quality in save state");
        auto &quality = *restored.movie->stageQuality;
        quality.set(*mode);
        if (o.contains("qualityReturnMode")) {
            const auto returnMode =
                StageQuality::parse(o.value("qualityReturnMode").toString());
            quality.returnMode = returnMode && *returnMode != StageQuality::Low
                                     ? *returnMode
                                     : StageQuality::High;
        } else if (*mode == StageQuality::Low) {
            quality.returnMode = o.value("qualityReturnToBest").toBool()
                                     ? StageQuality::Best
                                     : StageQuality::High;
        }
    }
    if (stateVersion >= 2) {
        bool seedOk = false;
        bool drawCountOk = false;
        const auto seed = o.value("avm1RandomSeed").toString().toULongLong(&seedOk);
        const auto drawCount =
            o.value("avm1RandomDrawCount").toString().toULongLong(&drawCountOk);
        if (!seedOk || seed == 0 || seed > 0xffffffffULL || !drawCountOk)
            fail("Invalid AVM1 RNG seed/draw-count save-state fields");
        restored.avm1RandomSeed = uint32_t(seed);
        restored.avm1RandomState = avm1RandomAdvance(restored.avm1RandomSeed, drawCount);
        restored.avm1RandomDrawCount = drawCount;
    } else if (!o.value("avm1RandomState").isUndefined()) {
        bool stateOk = false;
        const auto randomState = o.value("avm1RandomState").toString().toULongLong(&stateOk);
        if (!stateOk || randomState > 0xffffffffULL)
            fail("Invalid legacy AVM1 random-state save-state field");
        restored.avm1RandomState = uint32_t(randomState);
        restored.avm1RandomSeed = restored.avm1RandomState;
        restored.avm1RandomDrawCount = 0;
    }
    if (!restored.playable && runtimeState != "timeline")
        fail("This state requires a runtime snapshot that this build cannot restore.");
    restored.tick = frame;
    restored.simulationFrameSequence = savedSimulationFrameSequence;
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
    restored.focusedEditableTextParentKey =
        o.value("editableTextParentKey").toString();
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
        if (event.contains("streamStartFrame"))
            restoredEvent.streamStartFrame = uint64_t(event["streamStartFrame"].toDouble());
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
        restored.enqueueInput({event["type"].toString(), event["x"].toDouble(),
                               event["y"].toDouble(), event["pressed"].toBool(),
                               event["modifiers"].toInt(),
                               event.value("textinput").isUndefined()
                                   ? true
                                   : event.value("textinput").toBool()});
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
    waitForAvm1LevelLoadTasks();
    *this = std::move(restored);
}
} // namespace nsr
