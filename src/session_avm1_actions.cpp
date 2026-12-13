/**
 * AVM1 action execution: the action-record host split out of the session runtime. The
 * member stays whole here because it is one member whose switch already dispatches to
 * the shared VM handlers, so this unit is sized by the host rather than cut around it.
 * The helpers it calls live in session_helpers.h, which the playhead and the tag side
 * share.
 */

#include "session.h"
#include "asset_resolver.h"
#include "artifact.h"
#include "audio.h"
#include "avm2.h"
#include "avm1_vm_ops.h"
#include "logger.h"
#include <QDir>
#include <cstring>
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
#include "session_helpers.h"

namespace nsr {
void Session::flushDeferredTraceLines() {
    for (const auto &line : avm1DeferredTraceLines)
        Logger::global().scoped("avm1.step").debug(line.toStdString());
    avm1DeferredTraceLines.clear();
}

void Session::drainDeferredFrameScripts() {
    if (avm1DrainingDeferredFrameScripts)
        return;
    avm1DrainingDeferredFrameScripts = true;
    // Both families run at the END of the seeking action-record sequence, in the
    // order their gotos were authored. A single shared FIFO fixes leo56's exit
    // click: the child `bl` goto is queued before the root goto, so its frame-1
    // stops must run before the root's frame-112 Leo animation.
    // The reference drains its action queue until empty; there is no fixed frame-
    // entry budget (the SWF ScriptLimits recursion default is 256 FUNCTION calls,
    // not queued frame scripts). Real titles can queue well over a thousand leaf
    // child entries from one display-list rebuild, so do not truncate the FIFO.
    while (!avm1DeferredFrameScripts.isEmpty()) {
        const auto entry = avm1DeferredFrameScripts.takeFirst();
        if (qEnvironmentVariableIsSet("NSR_TRACE_AVM1_ENTRY_QUEUE") && entry.kind == DeferredFrameScript::Kind::Clip)
            Logger::global().scoped("avm1.queue").debug(
                "drain order=" + std::to_string(entry.order) +
                " frame=" + std::to_string(entry.frameIndex + 1) +
                " key=" + avmString(entry.target->get("__timelineInstanceKey")).toStdString());
        if (entry.kind == DeferredFrameScript::Kind::Level) {
            auto loaded = avm1LoadedLevels.find(entry.levelId);
            if (loaded == avm1LoadedLevels.end() || !loaded->session)
                continue;
            // The queued frame script is the level's entry for this host frame.
            // Keep this separate from lastHostSequence, which tracks frame credit.
            const auto levelEntryFromLoad = entry.fromLoad;
            if (levelEntryFromLoad)
                loaded->lastNavigationEntryHostSequence = simulationFrameSequence;
            // The navigation itself records the level's entry (`movie_clip.rs:1427` runs the destination
            // frame through run_goto), so it counts even if a Stop later in the same host block cleared
            // the level's `playing` flag (`activation.rs:336-341 target_clip()` resolves that Stop to t
            // he level; `debug-tmp/lvl-audit/` and `debug-tmp/extra-nav-audit4` measure 1 vs NSR's 0).
            if (levelEntryFromLoad)
                loaded->session->avm1ForcedFrameEntry = true;
            if (qEnvironmentVariableIsSet("NSR_TRACE_AVM1_ENTRY_QUEUE"))
                Logger::global().scoped("avm1.queue").debug(
                    "drain source=level level=" + std::to_string(entry.levelId));
            loaded->session->runFrameScript(0);
            loaded->session->avm1ForcedFrameEntry = false;
            continue;
        }
        if (entry.kind == DeferredFrameScript::Kind::Root) {
            ++avm1NavigationDepth;
            const bool entered = runFrameScript(entry.rootFrame, false);
            --avm1NavigationDepth;
            if (!entered) {
                paused = true;
                pauseReason = PauseReason::Unsupported;
            }
            continue;
        }
        if (!entry.targetSession || !entry.target)
            continue;
        const auto owner = uint16_t(std::clamp(
            avmNumber(entry.target->get("characterId")), 0., 65535.));
        const auto sprite = entry.targetSession->movie->sprites.constFind(owner);
        if (sprite == entry.targetSession->movie->sprites.cend())
            continue;
        if (qEnvironmentVariableIsSet("NSR_TRACE_AVM1_TIMELINE_SCRIPTS"))
            Logger::global().scoped("avm1.timeline").debug(
                "deferred entry drain: key=" +
                avmString(entry.target->get("__timelineInstanceKey")).toStdString() +
                " frame=" + std::to_string(entry.frameIndex + 1) +
                " scripts=" + std::to_string(sprite->frameScripts.value(entry.frameIndex).size()));
        // Running a queued entry is entering that frame, exactly like the
        // destination of a goto or a normal refresh. Record it before the
        // scripts execute: a placement found by the same refresh must not
        // re-enter the frame and duplicate its Stop (leo56's `a.a` ran the
        // frame-1 Stop twice at the frame-202 room change). The marker is
        // also the dedup token for a later placement in this same sequence.
        entry.target->set(QStringLiteral("__lastAvm1FrameScript"),
                          QString::number(entry.frameIndex));
        entry.target->set(QStringLiteral("__timelineEntryMarkerSequence"),
                          QString::number(entry.targetSession->avm1ActionSequenceId));
        const auto previousDrainSource = avm1TimelineScriptSource;
        avm1TimelineScriptSource = true;
        const auto scripts = sprite->frameScripts.value(entry.frameIndex);
        for (const auto &bytes : scripts) {
            std::shared_ptr<const Avm1Program> program;
            try {
                program = entry.targetSession->movie->avm1Program(bytes);
            } catch (const std::exception &error) {
                entry.targetSession->paused = true;
                entry.targetSession->pauseReason = PauseReason::Unsupported;
                break;
            }
            if (!entry.targetSession->executeActionRecords(program->instructions,
                                                           {}, entry.target)) {
                Logger::global().scoped("avm1.timeline").debug(
                    "deferred entry action records stopped: key=" +
                    avmString(entry.target->get("__timelineInstanceKey")).toStdString() +
                    " frame=" + std::to_string(entry.frameIndex + 1));
                entry.targetSession->paused = true;
                entry.targetSession->pauseReason = PauseReason::Unsupported;
                break;
            }
        }
        avm1TimelineScriptSource = previousDrainSource;
    }
    avm1DrainingDeferredFrameScripts = false;
}

bool Session::executeActionRecords(const QVector<ActionRecord> &records,
                                  std::vector<AvmValue> inheritedConstantPool,
                                  AvmObjectPtr target,
                                  std::vector<AvmValue> *sharedStack,
                                  std::vector<AvmValue> *sharedRegisters,
                                  std::vector<AvmValue> *sharedConstantPool,
                                  unsigned callDepth) {
    if (avm1ActionExecutionDepth == 0) {
        ++avm1ActionSequenceId;
        // Per action-block state: a level seek anywhere in this block (the `0x8b SetTarget` + `0x81 GotoFrame`
        // + `0x06 Play` group) changes what a later `Stop` in the SAME block acts on, so the flag resets once
        // per top-level block, not per record (`host-extra-stop-after-nav-demo`, tests/make_fixtures.py:4986).
        avm1LevelNavigatedInBlock = false;
    }
    ++avm1ActionExecutionDepth;
    struct ActionExecutionGuard {
        std::function<void()> finish;
        ~ActionExecutionGuard() { finish(); }
    } actionExecution{[this] {
        if (avm1ActionExecutionDepth > 0)
            --avm1ActionExecutionDepth;
        if (avm1ActionExecutionDepth != 0 || avm1DeferFrameScriptDrain ||
            avm1DrainingDeferredFrameScripts)
            return;
        drainDeferredFrameScripts();
        // The buffered host Stop belongs right after the child blocks this drain just emitted, before th
        // e loaded-level credit walk logs the reloads (reference has `_root 0x07` at duel index 39).
        flushDeferredTraceLines();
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
    const auto currentAvm1Target = [this, &findAvm1LevelSession]() {
        static const QRegularExpression levelPath(
            QStringLiteral("^_level([0-9]+)$"),
            QRegularExpression::CaseInsensitiveOption);
        const auto match = levelPath.match(avm1TargetPath);
        if (match.hasMatch()) {
            bool ok = false;
            const auto levelId = match.captured(1).toInt(&ok);
            auto *level = ok ? findAvm1LevelSession(levelId) : nullptr;
            if (level && level->avm1Root)
                return level->avm1Root;
        }
        return avm1ExecutionTarget;
    };
    qsizetype index = 0;
    uint8_t currentOpcode = 0;
    uint32_t currentOffset = 0;
    std::vector<AvmValue> ownedStack;
    auto &stack = sharedStack ? *sharedStack : ownedStack;
    std::vector<AvmValue> ownedRegisters(256);
    auto &registers = sharedRegisters ? *sharedRegisters : ownedRegisters;
    std::vector<AvmValue> ownedConstantPool = std::move(inheritedConstantPool);
    auto &constantPool = sharedConstantPool ? *sharedConstantPool : ownedConstantPool;
    const bool traceAvm1 = qEnvironmentVariableIsSet("NSR_TRACE_AVM1");
    const bool traceOpcodes = qEnvironmentVariableIsSet("NSR_TRACE_AVM1_OPCODES") || avm1TraceOpcodesRuntime;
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
    const auto traceVarMatch = [this](const QString &name) {
        if (!qEnvironmentVariableIsSet("NSR_TRACE_VAR"))
            return false;
        const auto list = qEnvironmentVariable("NSR_TRACE_VAR").split(',', Qt::SkipEmptyParts);
        for (const auto &needle : list)
            if (name.contains(needle.trimmed(), Qt::CaseInsensitive))
                return true;
        return false;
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
        case VmBranchTarget::BeforeStart:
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
        const bool reuseBoundFrames =
            timelineGotoBindEquivalent(movie->timeline, tick, *destination);
        const auto gotoFromTick = tick;
        bool levelAlreadyEnteredThisHostFrame = false;
        if (levelSession && avm1ParentSession) {
            auto *host = avm1ParentSession;
            for (const auto &level : host->avm1LoadedLevels) {
                if (level.session.get() != this)
                    continue;
                levelAlreadyEnteredThisHostFrame =
                    level.lastHostSequence >= host->simulationFrameSequence ||
                    level.lastNavigationEntryHostSequence == host->simulationFrameSequence;
                break;
            }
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
        bool rootEntryQueued = false;
        if (avm1ActionExecutionDepth > 0 && !levelAlreadyEnteredThisHostFrame) {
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
            deferred.rootFrame = tick;
            // Queue the root destination entry BEFORE the refresh below: the reference's
            // goto queues the destination frame's DoAction before the frame scripts of
            // children placed on that frame, even though the display list is built first.
            if (qEnvironmentVariableIsSet("NSR_TRACE_AVM1_ENTRY_QUEUE"))
                Logger::global().scoped("avm1.queue").debug(
                    "push order=" + std::to_string(deferred.order) +
                    " source=root-goto frame=" + std::to_string(tick + 1));
            avm1DeferredFrameScripts.push_back(deferred);
            rootEntryQueued = true;
        }
        const auto refreshBeforeNavigation = metrics.fullTimelineRefreshNanoseconds;
        // Child frame entries discovered while building the destination display list
        // belong to the same action queue as the root entry above, not to this goto.
        if (reuseBoundFrames) {
            ++metrics.timelineBindSkips;
            if (qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE_BIND_SKIP"))
                Logger::global().scoped("session.timeline").debug(
                    "root bind skipped to frame " + std::to_string(tick + 1));
        } else {
            refreshBoundTimeline(tick, true, {}, false, true, gotoFromTick);
        }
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
    };
    const auto childNavigation = [this, &findAvm1LevelSession, &findAvm1TargetSession,
                                  &avm1BaseExecutionTarget](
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
                    levelMatch.captured(0).toStdString());
                return false;
            }
            // A resolved seek into the level is the host telling the level to play;
            // that is the only event that lets its artwork composite (vanilla keeps a
            // loaded level at frame 0 until such a navigation).
            if (auto levelIt = avm1LoadedLevels.find(levelId); levelIt != avm1LoadedLevels.end())
                levelIt->navigated = true;
            avm1LevelNavigatedInBlock = true;
            if (qEnvironmentVariableIsSet("NSR_PROFILE_AVM1_OPCODE_COSTS"))
                Logger::global().scoped("avm1.navigation.profile").debug(
                    "level target=" + targetPath.toStdString() +
                    " from=" + std::to_string(loaded.tick + 1) +
                    " to=" + std::to_string(*destination + 1) +
                    " play=" + std::to_string(play));
            if (!loaded.movie->actionScript3 && loaded.tick == *destination) {
                // A seek whose destination IS the level's stored tick is still a RESOLVED navigation:
                // the reference's goto path runs that frame's placement commands even when the playhead
                // does not move (`../RuffleTrace core/src/avm1/activation.rs:1480-1496 ActionGotoFrame`
                // -> `core/src/display_object/movie_clip.rs:903-950` goto runs the placements), so the
                // level's display list binds here and its content answers in this host frame -
                // `host-regeturl-level-playing-demo.swf` answers `avm1.clip._level3.width`/`height` 40
                // with `_level3.currentFrame` 1 at the first host tick while NSR answered 0/0 (debug-tmp
                // /sweep-levelids4.txt). Only the display list binds: the frame's ACTIONS stay in the
                // deferred Level entry queued by `loadAvm1Level`, which is that level's sole entry.
                loaded.refreshBoundTimeline(loaded.tick, false);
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
        bool destinationClamped = false;
        if (const auto label = std::get_if<QString>(&frameValue)) {
            destination = sprite->frameIndexForLabel(
                *label, !targetSession->movie->actionScript3);
        } else {
            const auto frame = int64_t(std::trunc(avmNumber(frameValue)));
            if (frame <= 1) {
                destination = 0;
            } else {
                const auto requested = uint64_t(frame - 1);
                destination = std::min(requested, sprite->frames.size() - 1);
                // The reference parks an out-of-range goto on the last authored frame but
                // deliberately skips that frame's DoAction (`hit_target_frame` is false in
                // MovieClip::run_goto). Keeping the playhead move without the entry is the
                // distinction between a clamped seek and an ordinary last-frame seek.
                destinationClamped = requested >= sprite->frames.size();
            }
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
        const auto sourceFrame = uint64_t(std::clamp(
            avmNumber(target->get("currentFrame")) - 1., 0.,
            double(sprite->frames.size() - 1)));
        const auto foldFromFrame = avmNumber(target->get("currentFrame")) <= 0.
                                       ? uint64_t(1) : sourceFrame;
        const bool reuseBoundFrames = targetSession->timelineGotoBindEquivalent(
            *sprite, sourceFrame, *destination);
        target->set("currentFrame", double(*destination + 1));
        target->set("playing", play);
        target->set("__timelineExplicitFrame", true);
        // The seek's own tick is the child's last advanced tick: the seeking
        // clip's descent at the same session tick sees sessionTick == lastTick
        // and does not advance again, while the child's NEXT tick advances
        // normally (a +1 here froze one tick of every seeked clip's playback,
        // the depth-71 one-number shift behind leo56's frozen removes).
        target->set("__timelineLastSessionTick", double(targetSession->avm1Clock));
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
        // A goto authored by an ANCESTOR clip only moves the child's playhead:
        // the reference runs the destination frame's entry AFTER the seeking
        // DoAction finishes, in the regular descent -- leo56's container frame
        // 66 seeks its stopped `a` back to frame 1 (GotoFrame 0) and the same
        // DoAction then seeks `bl` and Plays it; the reference's stream runs
        // `a`'s frame-1 Stop only after the `bl` Play (ruffle-d42 lines 597-604,
        // and the cf8 fixture reads the shared clip `c` at 3, the entry's seek
        // running last, against our old inline 5). The earlier "hunger flash"
        // rationale was a hack: what must not reach the renderer raw is the
        // destination frame's PLACEMENTS (the refresh installs them below), not
        // its entry script. A self-goto -- the navigating clip acting on ITSELF,
        // before any SetTarget moved the execution target onto a seeked child --
        // enters inline only when no action records are running.
        // Script-authored self-gotos join the same deferred queue as the child
        // seeks and root gotos, preserving their goto order.
        const bool selfNavigation = target == avm1BaseExecutionTarget;
        const bool selfNavigationInline =
            selfNavigation && avm1ActionExecutionDepth == 0 && !destinationClamped;
        // The dedup marker covers both paths: the self-goto runs the entry inline below and
        // the ancestor seek queues it for the end of the seeking action sequence; either way
        // the regular descent of the SAME refresh must not re-enter the destination frame.
        target->set(QStringLiteral("__lastAvm1FrameScript"),
                    QString::number(*destination));
        target->set(QStringLiteral("__timelineEntryMarkerSequence"),
                    QString::number(avm1ActionSequenceId));
        if (!destinationScripts.isEmpty()
            && qEnvironmentVariableIsSet("NSR_TRACE_AVM1_TIMELINE_SCRIPTS"))
            Logger::global().scoped("avm1.timeline").debug(
                "sprite=" + std::to_string(characterId) +
                " key=" + avmString(target->get("__timelineInstanceKey")).toStdString() +
                " frame=" + std::to_string(*destination + 1) +
                " scripts=" + std::to_string(destinationScripts.size()));
        // A self-goto entered from AVM1 records is queued too: the reference's
        // `MovieClip::goto_frame` only moves the playhead and queues the destination
        // DoAction on the player action queue, so a button's final Play runs before
        // the script. Running it inline here made leo56's exit click play the room's
        // frame-112 Leo animation before `bl`'s frame-1 stops. Playhead-driven
        // self-gotos (no action sequence) still enter inline with their placements.
        // Queue BEFORE the display-list bind: the reference runs children first placed on
        // intermediate frames, then the destination frame's DoAction, then children first
        // placed ON the destination frame (movie_clip.rs run_goto). The bind queue below
        // inserts the latter two groups around this entry by placement-frame birth.
        uint64_t destinationEntryOrder = 0;
        if (!destinationClamped && !selfNavigationInline && !destinationScripts.isEmpty()) {
            DeferredFrameScript deferred;
            deferred.kind = DeferredFrameScript::Kind::Clip;
            deferred.order = ++targetSession->avm1DeferredFrameScriptOrder;
            destinationEntryOrder = deferred.order;
            deferred.targetSession = targetSession;
            deferred.target = target;
            deferred.frameIndex = uint32_t(*destination);
            if (qEnvironmentVariableIsSet("NSR_TRACE_AVM1_ENTRY_QUEUE"))
                Logger::global().scoped("avm1.queue").debug(
                    "push order=" + std::to_string(deferred.order) +
                    " source=clip-goto key=" +
                    avmString(target->get("__timelineInstanceKey")).toStdString() +
                    " frame=" + std::to_string(*destination + 1));
            targetSession->avm1DeferredFrameScripts.push_back(deferred);
        }
        // A goto bind must queue frame-1 entries for clips whose playheads start in the
        // destination frame when the seek came from a timeline script. Button seeks must
        // not pull age-based manager DoActions from the room the button navigates into (the
        // room-manager fixture pins that: `rope`'s frame-1 leak must stay unset).
        const bool timelineAuthoredSeek = avm1CurrentActionIsRoot ||
            avm1TimelineScriptSource || avm1DeferFrameScriptDrain;
        const bool previousGotoBindQueue = targetSession->avm1GotoBindEntryQueue;
        targetSession->avm1GotoBindEntryQueue = previousGotoBindQueue || timelineAuthoredSeek;
        if (reuseBoundFrames) {
            ++targetSession->metrics.timelineBindSkips;
            if (qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE_BIND_SKIP"))
                Logger::global().scoped("session.timeline").debug(
                    "child bind skipped id=" + std::to_string(characterId) +
                    " to frame " + std::to_string(*destination + 1));
        } else {
            targetSession->refreshBoundTimeline(targetSession->avm1Clock, false, target,
                                                true, false, foldFromFrame);
        }
        targetSession->avm1GotoBindEntryQueue = previousGotoBindQueue;
        if (destinationEntryOrder) {
            // The seeked-placement entries queued by the bind carry their placement birth.
            // Move only those born before the destination ahead of this frame entry; entries
            // from gotos authored earlier, and children born on the destination frame, stay
            // on their original side. d58/d62/d64 pinned the placement-entry gate itself.
            auto &queue = targetSession->avm1DeferredFrameScripts;
            qsizetype destinationIndex = -1;
            for (qsizetype index = 0; index < queue.size(); ++index) {
                if (queue[index].order == destinationEntryOrder) {
                    destinationIndex = index;
                    break;
                }
            }
            if (destinationIndex >= 0) {
                QVector<DeferredFrameScript> reordered;
                reordered.reserve(queue.size() - destinationIndex);
                auto bornBeforeDestination = [destination, target](const DeferredFrameScript &entry) {
                    // Only births in the seeked clip's OWN timeline are comparable with
                    // the destination frame. A nested child's placement birth is local
                    // to its placing sprite (SnakeMania's head/body are born on snake1
                    // frame 1, not game frame 1), so it keeps its FIFO position after
                    // the destination entry and after its placing parent's entry.
                    return entry.hasPlacementBirth &&
                           entry.placementOwner == target &&
                           entry.placementBirth < destination;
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
        }
        if (selfNavigationInline) {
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
        // Adobe SWF v19 uses ':' as the target-path/variable separator wherever
        // ActionGetVariable exists. The target side is an ordinary relative path,
        // so `/clip:var`, `clip:var` and `../clip:var` address a movie clip without
        // a leading slash. Keep '.' out of this legacy path: existing fixtures use
        // dotted names as ordinary globals, and changing that is a separate audit.
        const auto separator = name.lastIndexOf(QLatin1Char(':'));
        if (separator <= 0 || separator + 1 >= name.size())
            return {};
        const auto targetPath = name.left(separator);
        const auto context = avm1ExecutionTarget ? avm1ExecutionTarget : avm1Root;
        const auto target = resolveAvm1Target(targetPath, context);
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
    resolveAvm1Target = [this](const AvmValue &target,
                               const AvmObjectPtr &contextTarget) {
        return resolveAvm1TargetObject(target, contextTarget);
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
        QString transform;
        if (lower == "_x") {
            object->set("x", avmNumber(value));
            transform = QStringLiteral("x");
        }
        else if (lower == "_y") {
            object->set("y", avmNumber(value));
            transform = QStringLiteral("y");
        }
        else if (lower == "_xscale") {
            object->set("scaleX", avmNumber(value) / 100.);
            transform = QStringLiteral("scaleX");
        }
        else if (lower == "_yscale") {
            object->set("scaleY", avmNumber(value) / 100.);
            transform = QStringLiteral("scaleY");
        }
        else if (lower == "_alpha")
            object->set("alpha", avmNumber(value) / 100.);
        else if (lower == "_visible") {
            if (const auto visible = avm1VisibleFlag(value))
                object->set("visible", *visible);
        }
        else if (lower == "_rotation") {
            object->set("rotation", avmNumber(value));
            transform = QStringLiteral("rotation");
        }
        else if (lower == "_width")
            object->set("width", avmNumber(value));
        else if (lower == "_height")
            object->set("height", avmNumber(value));
        else
            object->set(name, value);
        // The reference's setters mutate the instance's one authoritative matrix,
        // so the placement cache the bounds chain walks has to follow the write.
        if (!transform.isEmpty())
            syncDisplayMatrixCache(object, transform);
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
        const bool bufferedStop = avm1DeferStopTrace && avm1CurrentActionIsRoot && opcode == 0x07 &&
            avm1TargetPath == QStringLiteral("_root");
        if (traceOpcodes && !bufferedStop)
            Logger::global().scoped("avm1.step").debug(
                "offset=" + std::to_string(currentOffset) + " opcode=0x" +
                QString::number(opcode, 16).toStdString() + " stack=" +
                std::to_string(stack.size()) + " functionDepth=" +
                std::to_string(avm1FunctionReturns.size()) + " target=" +
                avm1TargetPath.toStdString() + " root=" +
                std::to_string(avm1CurrentActionIsRoot));
        if (bufferedStop) {
            avm1DeferredTraceLines.append(QString::fromStdString(
                "offset=" + std::to_string(currentOffset) + " opcode=0x" +
                QString::number(opcode, 16).toStdString() + " stack=" +
                std::to_string(stack.size()) + " functionDepth=" +
                std::to_string(avm1FunctionReturns.size()) + " target=" +
                avm1TargetPath.toStdString() + " root=" +
                std::to_string(avm1CurrentActionIsRoot)));
        }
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
                                return double(avm1RandomDraw() % uint32_t(maximum));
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
                                    avm1ReadClockMilliseconds())));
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
                                    // Diagnostic only: the reference's decision for the same wait, published under
                                    // the same keys the instrumented reference answers so the duel can compare the
                                    // decision itself (docs/swf-spec-19.txt:1832-1838 UI16 exprIndex then UI8 skip,
                                    // ../RuffleTrace core/src/avm1/activation.rs:2381-2399 compares frames_loaded >=
                                    // min(exprIndex, header_frames) with exprIndex 1-based). Emulation is unchanged.
                                    const auto headerFrames = movie ? uint16_t(movie->swf.frames) : uint16_t(0);
                                    const auto loadedFrames = movie ? movie->timeline.frames.size() : size_t(0);
                                    avm1WaitRan = true;
                                    avm1WaitSatisfied = frame <= 16000 &&
                                        loadedFrames >= std::min<uint16_t>(frame, headerFrames);
                                    avm1WaitFrameArg = frame;
                                    avm1WaitFramesLoaded = loadedFrames;
                                    avm1WaitHeaderFrames = headerFrames;
                                    avm1WaitSkipped = avm1WaitSatisfied ? 0 : uint16_t(uint8_t(payload[2]));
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
                        case 0x8a: { // waitForFrame: the block continues (the reference's stream shows it
                            // reaching the same block's Push/Less in both the fixture and the game, and the
                            // clock hold for an unsatisfied wait is the playhead's, not the block's).
                            if (instruction.operands.size() < 1)
                                return false;
                            break;
                        }
                        case 0x81: {
                            const auto frame = instruction.immediate;
                            // A goto/Play acts on the pool's CURRENT target; if that target is a loaded
                            // level's root clip, the destination frame belongs to the LEVEL's activation,
                            // whose `target_clip` defaults to the level's base clip (`../RuffleTrace core/
                            // src/avm1/activation.rs:312-336`, `:2131-2142 action_stop`, `:3091-3101 ta
                            // rget_clip`): rabbitkiller's Stop inside a level then lands on `_level3.time
                            // r` at offset 98 rather than stopping the stage at offset 0, which is why t
                            // he reference holds `avm1.clip._level2.frameEntries` at 4-8 while NSR drove
                            // it to 88-90 and left `[framecmp g1]` at 38,432 of 428,000 pixels.
                            if (avm1CurrentActionIsRoot &&
                                !isLoadedLevelTarget(currentAvm1Target())) {
                                if (!rootNavigation(double(frame + 1), {}, false))
                                    Logger::global().scoped("avm1.timeline").debug(
                                        "ignored unresolved root GotoFrame target " +
                                        std::to_string(frame));
                            } else if (const auto selectedTarget = currentAvm1Target()) {
                                childNavigation(selectedTarget, double(frame + 1), false);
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
                                // The reference's NextFrame is a goto on the current
                                // target: bind the destination frame now and queue its
                                // DoAction in authored order with the clip's other gotos.
                                const auto current = std::max(
                                    1., avmNumber(avm1ExecutionTarget->get("currentFrame")));
                                const auto total = std::max(
                                    1., avmNumber(avm1ExecutionTarget->get("totalFrames")));
                                if (current < total)
                                    childNavigation(avm1ExecutionTarget, current + 1., false);
                            }
                            return true;
                        }
                        case 0x05:
                            if (avm1CurrentActionIsRoot) {
                                if (tick > 0)
                                    rootNavigation(double(tick), {}, false);
                            } else if (avm1ExecutionTarget) {
                                const auto current = std::max(
                                    1., avmNumber(avm1ExecutionTarget->get("currentFrame")));
                                if (current > 1.)
                                    childNavigation(avm1ExecutionTarget, current - 1., false);
                            }
                            return true;
                        case 0x06:
                            if (avm1CurrentActionIsRoot &&
                                !isLoadedLevelTarget(currentAvm1Target())) {
                                resumeFromAuthoredStop();
                                if (avm1Root)
                                    avm1Root->set("playing", true);
                            } else if (const auto selectedTarget = currentAvm1Target()) {
                                selectedTarget->set("playing", true);
                                if (auto *owner = findAvm1TargetSession(selectedTarget);
                                    owner && owner != this && owner->avm1Root == selectedTarget) {
                                    owner->resumeFromAuthoredStop();
                                    owner->paused = false;
                                    owner->pauseReason = PauseReason::Runner;
                                }
                            }
                            return true;
                        case 0x07:
                            // The reference resolves a Stop against `target_clip()` (`../RuffleTrace core/src/avm1/
                            // activation.rs:2131-2142`), which is the CURRENT TARGET and defaults to the clip whose
                            // action stream is running (`execution.rs` carries the clip's own default target), NOT
                            // the stage. rabbitkiller proves the cost of defaulting to the stage: NSR recorded `off
                            // set=0 opcode=0x07 target=_root` at trace index 27 where the reference has `_root.schil
                            // d 0x96` and its own Stop lands on `_level3.timer`, freezing the level animations (it
                            // answers `avm1.clip._level2.frameEntries` 4-8 where NSR drew 88).
                            {
                            // The Stop belongs to the RUNNING action stream, so it acts on that stream's
                            // target clip (`../RuffleTrace core/src/avm1/activation.rs:2131-2142 action_s
                            // top` resolves `target_clip()`, which defaults to the clip whose stream is
                            // running, `execution.rs`), not on the stage. rabbitkiller's own Stop lands on
                            // `_level3.timer` while NSR stopped the stage at trace index 27 (`offset=0 o
                            // pcode=0x07 target=_root`), freezing the level animations.
                            // `target_clip()` defaults to the clip whose action stream is running, so when
                            // the RUNNING session is one of the host's loaded levels the Stop belongs to
                            // that level, not the stage (`../RuffleTrace core/src/avm1/activation.rs:2131
                            // -2142`, `execution.rs` carries the clip's own default target): rabbitkiller
                            // records `offset=0 opcode=0x07 target=_root` at index 27 while the reference
                            // stops inside the level, freezing its animations.
                            auto *stopHost = this;
                            while (stopHost->avm1ParentSession)
                                stopHost = stopHost->avm1ParentSession;
                            auto stopLevel = stopHost->avm1LoadedLevels.end();
                            for (auto stopIt = stopHost->avm1LoadedLevels.begin();
                                 stopIt != stopHost->avm1LoadedLevels.end(); ++stopIt)
                                if (stopIt->session.get() == this)
                                    stopLevel = stopIt;
                            if (stopLevel != stopHost->avm1LoadedLevels.end()) {
                                if (stopLevel->session->avm1Root)
                                    stopLevel->session->avm1Root->set("playing", false);
                                stopLevel->session->paused = true;
                                stopLevel->session->pauseReason = PauseReason::Game;
                                stopLevel->lastNavigationEntryHostSequence =
                                    stopHost->simulationFrameSequence;
                            } else if (avm1CurrentActionIsRoot && !avm1LevelNavigatedInBlock) {
                                paused = true;
                                pauseReason = PauseReason::Game;
                                if (avm1Root)
                                    avm1Root->set("playing", false);
                                // The reference keeps stopped levels in the host's clip_exec_list (`movie_clip.rs:1589-1632` re-runs, `run_goto:1744-1796`); the queue itself is at the end of the visit.
                                avm1LevelsReenterNext = true;
                            } else if (const auto selectedTarget = currentAvm1Target()) {
                                selectedTarget->set("playing", false);
                                if (auto *owner = findAvm1TargetSession(selectedTarget);
                                    owner && owner != this && owner->avm1Root == selectedTarget) {
                                    owner->paused = true;
                                    owner->pauseReason = PauseReason::Game;
                                }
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
                                QString transform;
                                switch (index) {
                                case 0:
                                    object->set(QStringLiteral("x"), avmNumber(value));
                                    transform = QStringLiteral("x");
                                    break;
                                case 1:
                                    object->set(QStringLiteral("y"), avmNumber(value));
                                    transform = QStringLiteral("y");
                                    break;
                                case 2:
                                    object->set(QStringLiteral("scaleX"),
                                                avmNumber(value) / 100.);
                                    transform = QStringLiteral("scaleX");
                                    break;
                                case 3:
                                    object->set(QStringLiteral("scaleY"),
                                                avmNumber(value) / 100.);
                                    transform = QStringLiteral("scaleY");
                                    break;
                                case 6:
                                    object->set(QStringLiteral("alpha"),
                                                avmNumber(value) / 100.);
                                    break;
                                case 7:
                                    // A display-property boolean is coerced with the
                                    // reference's AVM1 `set_visible`: the value becomes
                                    // a NUMBER, and Undefined/Null/NaN leave the flag
                                    // untouched, so SnakeMania's `body._visible = "0"`
                                    // hides the clip while `"false"` would not.
                                    if (const auto visible = avm1VisibleFlag(value))
                                        object->set(QStringLiteral("visible"), *visible);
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
                                    transform = QStringLiteral("rotation");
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
                                // The reference's setters mutate the instance's one
                                // authoritative matrix, so the placement cache the bounds
                                // chain walks has to follow the write.
                                if (!transform.isEmpty())
                                    syncDisplayMatrixCache(object, transform);
                                if (qEnvironmentVariableIsSet(
                                        "NSR_TRACE_AVM1_DISPLAY")) {
                                    const auto path = avmString(
                                        object->get("__timelineTargetPath"));
                                    Logger::global().scoped("avm1.display").debug(
                                        "SetProperty target=" + path.toStdString() +
                                        " instance=" +
                                        avmString(object->get("__timelineInstanceKey"))
                                            .toStdString() +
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
                                if (traceVarMatch(name))
                                    Logger::global().scoped("avm1.var").debug(
                                        "offset=" + std::to_string(currentOffset) +
                                        " read=" + name.toStdString() + " value=" +
                                        avmString(value).toStdString() + " in=" +
                                        (avm1ExecutionTarget
                                             ? avmString(avm1ExecutionTarget->get(
                                                   "__timelineTargetPath"))
                                                   .toStdString()
                                             : std::string("undefined")));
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
                                if (traceVarMatch(name))
                                    Logger::global().scoped("avm1.var").debug(
                                        "offset=" + std::to_string(currentOffset) +
                                        " write=" + name.toStdString() + " value=" +
                                        avmString(value).toStdString() + " in=" +
                                        (avm1ExecutionTarget
                                             ? avmString(avm1ExecutionTarget->get(
                                                   "__timelineTargetPath"))
                                                   .toStdString()
                                             : std::string("undefined")));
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
                const auto current = std::max(
                    1., avmNumber(avm1ExecutionTarget->get("currentFrame")));
                const auto total = std::max(
                    1., avmNumber(avm1ExecutionTarget->get("totalFrames")));
                if (current < total)
                    childNavigation(avm1ExecutionTarget, current + 1., false);
            }
            break; // nextFrame
        case 0x05:
            if (avm1CurrentActionIsRoot) {
                if (tick > 0)
                    rootNavigation(double(tick), {}, false);
            } else if (avm1ExecutionTarget) {
                const auto current = std::max(
                    1., avmNumber(avm1ExecutionTarget->get("currentFrame")));
                if (current > 1.)
                    childNavigation(avm1ExecutionTarget, current - 1., false);
            }
            break; // prevFrame
        case 0x06:
            if (avm1CurrentActionIsRoot) {
                resumeFromAuthoredStop();
                if (avm1Root)
                    avm1Root->set("playing", true);
            } else if (const auto selectedTarget = currentAvm1Target()) {
                selectedTarget->set("playing", true);
                if (auto *owner = findAvm1TargetSession(selectedTarget);
                    owner && owner != this && owner->avm1Root == selectedTarget)
                    owner->resumeFromAuthoredStop();
            }
            break; // play
        case 0x07:
            {
            auto *srcStopHost = this;
            while (srcStopHost->avm1ParentSession)
                srcStopHost = srcStopHost->avm1ParentSession;
            auto srcStopLevel = srcStopHost->avm1LoadedLevels.end();
            for (auto srcIt = srcStopHost->avm1LoadedLevels.begin();
                 srcIt != srcStopHost->avm1LoadedLevels.end(); ++srcIt)
                if (srcIt->session.get() == this)
                    srcStopLevel = srcIt;
            if (srcStopLevel != srcStopHost->avm1LoadedLevels.end()) {
                if (srcStopLevel->session->avm1Root)
                    srcStopLevel->session->avm1Root->set("playing", false);
                srcStopLevel->session->paused = true;
                srcStopLevel->session->pauseReason = PauseReason::Game;
                srcStopLevel->lastNavigationEntryHostSequence =
                    srcStopHost->simulationFrameSequence;
            } else if (avm1CurrentActionIsRoot) {
                paused = true;
                pauseReason = PauseReason::Game;
                if (avm1Root)
                    avm1Root->set("playing", false);
            } else if (const auto selectedTarget = currentAvm1Target()) {
                selectedTarget->set("playing", false);
                if (auto *owner = findAvm1TargetSession(selectedTarget);
                    owner && owner != this && owner->avm1Root == selectedTarget) {
                    owner->paused = true;
                    owner->pauseReason = PauseReason::Game;
                }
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
            // The reference's cloneSprite copies only the display matrix and the
            // color transform (RuffleTrace movie_clip.rs:1008/1009: set_matrix,
            // set_color_transform), so _visible is never inherited: a duplicate
            // of a hidden authoring template, like SnakeMania's offscreen snake
            // "body", paints with the default visible flag while parked and all.
            clone->set(QStringLiteral("rotation"),
                       sourceProperty(QStringLiteral("rotation"), 0.));
            clone->set(QStringLiteral("__timelineSkew"),
                       sourceProperty(QStringLiteral("__timelineSkew"), 0.));
            clone->set(QStringLiteral("__timelineColorMulR"),
                       sourceProperty(QStringLiteral("__timelineColorMulR"), 1.));
            clone->set(QStringLiteral("__timelineColorMulG"),
                       sourceProperty(QStringLiteral("__timelineColorMulG"), 1.));
            clone->set(QStringLiteral("__timelineColorMulB"),
                       sourceProperty(QStringLiteral("__timelineColorMulB"), 1.));
            clone->set(QStringLiteral("__timelineColorAddR"),
                       sourceProperty(QStringLiteral("__timelineColorAddR"), 0.));
            clone->set(QStringLiteral("__timelineColorAddG"),
                       sourceProperty(QStringLiteral("__timelineColorAddG"), 0.));
            clone->set(QStringLiteral("__timelineColorAddB"),
                       sourceProperty(QStringLiteral("__timelineColorAddB"), 0.));
            clone->set(QStringLiteral("__runtimeCreatedDisplayObject"), true);
            clone->set(QStringLiteral("__timelineDynamicClone"), true);
            clone->set(QStringLiteral("__timelineDepth"), double(cloneDepth));
            clone->set(QStringLiteral("__timelineLastSessionTick"), double(avm1Clock));
            clone->set(QStringLiteral("__timelinePlayheadStarted"), true);
            // The clone's authored SUBTREE (its sprite's placements) is not an AVM
            // child list NSR can bind, so refresh publishes its playhead as frame
            // overrides keyed under the clone's render-path prefix; the age since
            // THIS creation is what the reference's clip list advances for a fresh
            // instantiation - SnakeMania duplicates its body every frame and each
            // duplicate's segment starts its own walk at frame 1.
            clone->set(QStringLiteral("__runtimeSubtreeSequence"),
                       double(simulationFrameSequence));
            avm1DynamicClones.push_back(clone);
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
                    " parent=" + avmString(parent->get("__timelineTargetPath")).toStdString() +
                    " seq=" + std::to_string(simulationFrameSequence));
            if (const auto sprite = movie->sprites.constFind(character);
                sprite != movie->sprites.cend() && !sprite->frames.empty()) {
                const auto scripts = sprite->frameScripts.value(0);
                if (!scripts.isEmpty()) {
                    DeferredFrameScript deferred;
                    deferred.kind = DeferredFrameScript::Kind::Clip;
                    deferred.order = ++avm1DeferredFrameScriptOrder;
                    deferred.targetSession = this;
                    deferred.target = clone;
                    deferred.frameIndex = 0;
                    deferred.hasPlacementBirth = false;
                    deferred.placementOwner = nullptr;
                    if (qEnvironmentVariableIsSet("NSR_TRACE_AVM1_ENTRY_QUEUE"))
                        Logger::global().scoped("avm1.queue").debug(
                            "push order=" + std::to_string(deferred.order) +
                            " source=clone key=" +
                            avmString(clone->get("__timelineInstanceKey")).toStdString() +
                            " frame=1");
                    avm1DeferredFrameScripts.push_back(deferred);
                }
            }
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
            const auto readString = [&payload, &cursor, swfVersion = record.swfVersion]() {
                const auto end = payload.indexOf('\0', cursor);
                if (end < 0)
                    throw std::runtime_error("Malformed AVM1 function string");
                const auto result = decodeSwfText(payload.constData() + cursor,
                                                  end - cursor, swfVersion);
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
            const auto readString = [&payload, &cursor, swfVersion = record.swfVersion]() {
                const auto end = payload.indexOf('\0', cursor);
                if (end < 0)
                    throw std::runtime_error("Malformed AVM1 Function2 string");
                const auto result = decodeSwfText(payload.constData() + cursor,
                                                  end - cursor, swfVersion);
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
            if (maximum > 0)
                stack.push_back(double(avm1RandomDraw() % uint32_t(maximum)));
            else
                stack.push_back(0.);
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
                    stack.push_back(decodeSwfText(payload.constData() + pos, end - pos, record.swfVersion));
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
            std::vector<AvmValue> nextPool;
            nextPool.reserve(count);
            const auto isMarker = [](uint8_t marker) {
                return marker == 0 || marker == 2 || marker == 5 || marker == 6 || marker == 8 || marker == 9;
            };
            bool typed = true;
            bool sawDouble = false;
            for (uint16_t item = 0; item < count && typed; ++item) {
                if (pos >= payload.size() || !isMarker(uint8_t(payload[pos]))) {
                    typed = false;
                    break;
                }
                if (uint8_t(payload[pos]) == 0) {
                    if (pos + 9 > payload.size()) {
                        typed = false;
                        break;
                    }
                    double value = 0.;
                    std::memcpy(&value, payload.constData() + pos + 1, sizeof(double));
                    nextPool.push_back(AvmValue(value));
                    sawDouble = true;
                    pos += 9;
                    continue;
                }
                const auto end = payload.indexOf('\0', pos + 1);
                if (end < 0) {
                    typed = false;
                    break;
                }
                nextPool.push_back(AvmValue(decodeSwfText(payload.constData() + pos + 1,
                                                              end - pos - 1, record.swfVersion)));
                pos = end + 1;
            }
            if (!(typed && sawDouble && pos == payload.size())) {
                // Legacy marker-less pool: every constant is a NUL-terminated string.
                nextPool.clear();
                pos = 2;
                for (uint16_t item = 0; item < count; ++item) {
                    const auto end = payload.indexOf('\0', pos);
                    if (end < 0)
                        return false;
                    nextPool.push_back(AvmValue(decodeSwfText(payload.constData() + pos,
                                                                  end - pos, record.swfVersion)));
                    pos = end + 1;
                }
                if (pos != payload.size())
                    return false;
            }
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
            const auto url = decodeSwfText(payload.constData(), urlEnd, record.swfVersion);
            const auto target = decodeSwfText(payload.constData() + urlEnd + 1,
                                              targetEnd - urlEnd - 1, record.swfVersion);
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
        case 0x8a: { // waitForFrame: skip the following action records only if the frame is not loaded
            // SWF spec 19 `DoAction.WaitForFrame`: Ruffle checks the requested frame against the CLIP's
            // loaded frames (`../RuffleTrace core/src/avm1/activation.rs:2376-2398`) and, when the frame
            // is not loaded, skips the argCount following action records and keeps going; an unsatisfied
            // wait does NOT stop the clip and does not credit or pin the playhead by itself. rabbitkiller's
            // `maske.swf` frame 1 (`0x8a 0x03`, debug-tmp/maske-walk.txt) and `tests/fixtures/level-nav-
            // continues-playing.swf` both have the frame loaded by the time the block runs, so the group
            // executes and its trailing `0x81 GotoFrame 0`/`0x06 Play` re-pins the clock - the reference
            // emits exactly that group every visit (debug-tmp/duel-audit/rabbitkiller/ruffle-noentry-t1
            // .normalized.log lines 44-62), which an earlier park-on-unmet version suppressed.
            if (payload.isEmpty())
                return false;
            const auto want = uint16_t(uint8_t(payload[0]));
            const auto loadedFrames = movie ? movie->timeline.frames.size() : size_t(0);
            // Diagnostic only: publish the reference's own decision for this wait, whose operand layout the
            // spec fixes as UI16 exprIndex then UI8 skip count (docs/swf-spec-19.txt:1832-1838, read by
            // ../RuffleTrace swf/src/avm1/read.rs:396-401) and whose test is frames_loaded >= min(exprIndex,
            // header_frames) with exprIndex 1-based (core/src/avm1/activation.rs:2381-2399). Emulation below
            // keeps today's rule; the keys let the duel compare the two engines' decisions side by side.
            if (payload.size() >= 3) {
                const auto exprIndex = uint16_t(uint8_t(payload[0]) | (uint16_t(uint8_t(payload[1])) << 8));
                const auto headerFrames = movie ? uint16_t(movie->swf.frames) : uint16_t(0);
                const auto referenceSatisfied = exprIndex <= 16000 &&
                    loadedFrames >= std::min<uint16_t>(exprIndex, headerFrames);
                avm1WaitRan = true;
                avm1WaitSatisfied = referenceSatisfied;
                avm1WaitFrameArg = exprIndex;
                avm1WaitFramesLoaded = loadedFrames;
                avm1WaitHeaderFrames = headerFrames;
                avm1WaitSkipped = referenceSatisfied ? 0 : uint16_t(uint8_t(payload[2]));
            }
            if (want + 1 > loadedFrames) {
                // Frame not loaded yet: skip the action records this wait covers, then continue.
                const auto skip = payload.size() > 1 ? uint16_t(uint8_t(payload[1])) : uint16_t(0);
                for (uint16_t item = 0; item < skip; ++item) {
                    if (index + 1 >= records.size())
                        break;
                    ++index;
                }
            }
            break;
        }
        case 0x8b: { // setTarget
            const auto end = payload.indexOf('\0');
            if (end < 0 || end != payload.size() - 1)
                return false;
            const auto targetPath = decodeSwfText(payload.constData(), end, record.swfVersion);
            setAvm1Target(targetPath);
            if (qEnvironmentVariableIsSet("NSR_TRACE_INPUT"))
                Logger::global().scoped("avm1.target").debug(
                    "SetTarget " + targetPath.toStdString() +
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
            const auto label = decodeSwfText(payload.constData(), labelEnd, record.swfVersion);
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
                                        avm1Input.isDown(int(std::trunc(code))));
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
        case 0x9e: { // ActionCall runs a frame's DoAction as a subroutine.
            if (!payload.isEmpty()) {
                Logger::global().scoped("avm1").debug(
                    "malformed ActionCall has a nonempty payload");
                return false;
            }
            if (callDepth >= 32) {
                if (traceAvm1)
                    Logger::global().scoped("avm1").debug(
                        "bounded ActionCall recursion at depth " + std::to_string(callDepth));
                break;
            }
            const auto argument = pop();
            AvmObjectPtr callTarget = avm1ExecutionTarget ? avm1ExecutionTarget : avm1Root;
            QString frameText;
            if (const auto text = std::get_if<QString>(&argument)) {
                // The optional clip path precedes the frame number/label, separated
                // by the right-most ':' or '.', matching AVM1 variable paths.
                const auto separator = std::max(text->lastIndexOf(QLatin1Char(':')),
                                                text->lastIndexOf(QLatin1Char('.')));
                if (separator >= 0) {
                    frameText = text->mid(separator + 1);
                    const auto targetPath = text->left(separator);
                    if (!targetPath.isEmpty())
                        callTarget = resolveAvm1TargetObject(targetPath, callTarget);
                } else {
                    frameText = *text;
                }
            }
            if (!callTarget)
                break;
            auto *callSession = findAvm1TargetSession(callTarget);
            if (!callSession)
                callSession = this;
            if (!callSession->movie)
                break;
            const Timeline *timeline = nullptr;
            if (callTarget == callSession->avm1Root) {
                timeline = &callSession->movie->timeline;
            } else {
                const auto characterId = uint16_t(std::clamp(
                    avmNumber(callTarget->get("characterId")), 0., 65535.));
                const auto sprite = callSession->movie->sprites.constFind(characterId);
                if (sprite != callSession->movie->sprites.cend())
                    timeline = &sprite.value();
            }
            if (!timeline)
                break;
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
                frameIndex = timeline->frameIndexForLabel(frameText);
            }
            if (!frameIndex)
                break;
            const auto scripts = timeline->frameScripts.value(*frameIndex);
            if (scripts.isEmpty())
                break;
            if (traceAvm1)
                Logger::global().scoped("avm1").debug(
                    "ActionCall frame " + std::to_string(*frameIndex + 1) +
                    " on " + avmString(callTarget->get("__timelineTargetPath")).toStdString());
            struct TimelineSourceGuard {
                bool &flag;
                bool previous;
                ~TimelineSourceGuard() { flag = previous; }
            } timelineSource{avm1TimelineScriptSource, avm1TimelineScriptSource};
            avm1TimelineScriptSource = true;
            for (const auto &bytes : scripts) {
                std::shared_ptr<const Avm1Program> program;
                try {
                    program = callSession->movie->avm1Program(bytes);
                } catch (const std::exception &error) {
                    Logger::global().scoped("avm1").debug(
                        std::string("rejected ActionCall frame script: ") + error.what());
                    return false;
                }
                if (!callSession->executeActionRecords(program->instructions, {}, callTarget,
                                                       nullptr, nullptr, &constantPool,
                                                       callDepth + 1))
                    return false;
            }
            break;
        }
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
    if (traceOpcodes) {
        const auto endOffset = records.isEmpty()
                                   ? 0u
                                   : records.back().offset +
                                         uint32_t(records.back().opcode >= 0x80
                                                      ? 3 + records.back().payload.size()
                                                      : 1);
        Logger::global().scoped("avm1.step").debug(
            "offset=" + std::to_string(endOffset) + " opcode=0x0 stack=" +
            std::to_string(stack.size()) + " functionDepth=" +
            std::to_string(avm1FunctionReturns.size()) + " target=" +
            avm1TargetPath.toStdString() + " root=" +
            std::to_string(avm1CurrentActionIsRoot));
    }
    return true;
}
} // namespace nsr
