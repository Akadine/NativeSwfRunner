/**
 * AVM1 action execution: the action-record host split out of the session runtime. The
 * member stays whole here because it is one member whose switch already dispatches to
 * the shared VM handlers, so this unit is sized by the host rather than cut around it.
 * The helpers it calls live in avm_session_helpers.h, which the playhead and the tag side
 * share.
 */

#include "avm_session.h"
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
#include "avm_session_helpers.h"
#include "session_avm1_actions_helpers.h"

namespace nsr {

void AvmSession::drainDeferredFrameScripts(bool includePostPlayerEntries,
                                        bool includeAfterChildPassEntries,
                                        uint64_t beforeRootTagOrder,
                                        bool loadedLevelEntriesOnly,
                                        bool playerExecutionPass) {
    if (avm1DrainingDeferredFrameScripts)
        return;
    avm1DrainingDeferredFrameScripts = true;
    const auto collectLoadedSessionEntries = [this](AvmSession &loadedSession,
                                                     bool afterPlayerPass) {
        for (auto childEntry = loadedSession.avm1DeferredFrameScripts.begin();
             childEntry != loadedSession.avm1DeferredFrameScripts.end();) {
            if (childEntry->kind != DeferredFrameScript::Kind::Clip &&
                childEntry->kind != DeferredFrameScript::Kind::Level) {
                ++childEntry;
                continue;
            }
            if (!childEntry->afterPlayerPass && !childEntry->afterChildPass) {
                ++childEntry;
                continue;
            }
            if (childEntry->kind == DeferredFrameScript::Kind::Clip)
                childEntry->targetSession = &loadedSession;
            if (NSR_TRACE_ENABLED("NSR_TRACE_AVM1_ENTRY_QUEUE"))
                Logger::global().scoped("avm1.queue").debug(
                    "drain-transfer kind=" + std::string(childEntry->kind == DeferredFrameScript::Kind::Clip ? "clip" : "level") +
                    " key=" + (childEntry->target
                                    ? avmString(childEntry->target->get(QStringLiteral("__timelineInstanceKey"))).toStdString()
                                    : std::string("level" + std::to_string(childEntry->levelId))) +
                    " execSequence=" + std::to_string(childEntry->executionSequence) +
                    " execPass=" + std::to_string(childEntry->playerExecutionPass ? 1 : 0) +
                    " from=" + std::to_string(reinterpret_cast<uintptr_t>(&loadedSession)) +
                    " into=" + std::to_string(reinterpret_cast<uintptr_t>(this)));
            childEntry->order = ++avm1DeferredFrameScriptOrder;
            childEntry->afterPlayerPass = afterPlayerPass;
            avm1DeferredFrameScripts.push_back(*childEntry);
            childEntry = loadedSession.avm1DeferredFrameScripts.erase(childEntry);
        }
    };
    // Both families run at the END of the seeking action-record sequence, in the
    // order their gotos were authored. A single shared FIFO fixes leo56's exit
    // click: the child `bl` goto is queued before the root goto, so its frame-1
    // stops must run before the root's frame-112 Leo animation.
    // The reference drains its action queue until empty; there is no fixed frame-
    // entry budget (the SWF ScriptLimits recursion default is 256 FUNCTION calls,
    // not queued frame scripts). Real titles can queue well over a thousand leaf
    // child entries from one display-list rebuild, so do not truncate the FIFO.
    while (!avm1DeferredFrameScripts.isEmpty()) {
        const auto eligibleEntry =
            [this, includePostPlayerEntries, includeAfterChildPassEntries,
             beforeRootTagOrder, loadedLevelEntriesOnly, playerExecutionPass](
                const DeferredFrameScript &entry) {
                // A root GotoFrame from a button event queues its destination action
                // behind the rest of that button action. Binding the destination can
                // enter nested timelines that request a drain before the action reaches
                // Play (Bomberman's Exit path); keep only that root entry queued until
                // executeActionRecords finishes. Child bind entries retain their existing
                // eligibility and single-handler navigation behavior.
                if (entry.kind == DeferredFrameScript::Kind::Root &&
                    avm1ActionExecutionDepth > 0)
                    return false;
                if (entry.kind == DeferredFrameScript::Kind::Clip &&
                    entry.rootPlacementTagOrder != 0) {
                    const auto earlierRootEntry = std::find_if(
                        avm1DeferredFrameScripts.cbegin(),
                        avm1DeferredFrameScripts.cend(),
                        [&entry](const DeferredFrameScript &pending) {
                            return pending.kind == DeferredFrameScript::Kind::Root &&
                                   pending.rootFrame == entry.rootPlacementBirth &&
                                   pending.rootFrameActionTagOrder != 0 &&
                                   pending.rootFrameActionTagOrder <
                                       entry.rootPlacementTagOrder;
                        });
                    if (earlierRootEntry != avm1DeferredFrameScripts.cend())
                        return false;
                }
                if (entry.deferToHostPlayerQueue && avm1ParentSession)
                    return false;
                if (avm1CollectingPlayerPassEntries && !playerExecutionPass &&
                    entry.playerExecutionPass)
                    return false;
                if (playerExecutionPass) {
                    if (!entry.playerExecutionPass || entry.afterChildPass)
                        return false;
                    if (beforeRootTagOrder != UINT64_MAX &&
                        entry.kind == DeferredFrameScript::Kind::Clip &&
                        entry.targetSession == this &&
                        entry.frameTagOrder != 0 &&
                        entry.frameTagOrder >= beforeRootTagOrder)
                        return false;
                    return entry.kind == DeferredFrameScript::Kind::Level ||
                           (entry.kind == DeferredFrameScript::Kind::Clip &&
                            entry.targetSession);
                }
                const bool eligible = includePostPlayerEntries
                    ? (!loadedLevelEntriesOnly ||
                       (entry.afterPlayerPass &&
                        (entry.kind == DeferredFrameScript::Kind::Level ||
                         (entry.kind == DeferredFrameScript::Kind::Clip &&
                          entry.targetSession && entry.targetSession != this)))) &&
                          !(avm1DeferLoadedLevelFrameScriptsToHostPass &&
                            entry.afterChildPass && entry.kind ==
                                DeferredFrameScript::Kind::Clip &&
                            entry.target && entry.target != avm1Root) &&
                          (includeAfterChildPassEntries || !entry.afterChildPass) &&
                          (beforeRootTagOrder == UINT64_MAX ||
                           (entry.frameTagOrder != 0 &&
                            entry.frameTagOrder < beforeRootTagOrder))
                    : !entry.afterPlayerPass &&
                          (includeAfterChildPassEntries || !entry.afterChildPass);
                if (!eligible)
                    return false;
                return true;
            };
        const auto precedesPlayerEntry = [this](
            const DeferredFrameScript &entry,
            const DeferredFrameScript &current) {
            if (entry.playerPassDestinationParentOrder == current.order)
                return entry.playerPassDestinationChildBeforeParent;
            if (current.playerPassDestinationParentOrder == entry.order)
                return !current.playerPassDestinationChildBeforeParent;
            if (entry.playerPassDestinationParentOrder &&
                entry.playerPassDestinationParentOrder ==
                    current.playerPassDestinationParentOrder) {
                if (entry.playerPassDestinationPlacementPath !=
                    current.playerPassDestinationPlacementPath)
                    return std::lexicographical_compare(
                        entry.playerPassDestinationPlacementPath.cbegin(),
                        entry.playerPassDestinationPlacementPath.cend(),
                        current.playerPassDestinationPlacementPath.cbegin(),
                        current.playerPassDestinationPlacementPath.cend());
                return entry.order < current.order;
            }
            if (entry.playerPassDestinationEntry !=
                current.playerPassDestinationEntry)
                return !entry.playerPassDestinationEntry;
            if (entry.playerPassDestinationEntry)
                return entry.order < current.order;
            if (entry.navigationActionSource &&
                entry.navigationActionSource == current.navigationActionSource)
                return entry.order < current.order;
            if (entry.executionSequence != current.executionSequence)
                return entry.executionSequence > current.executionSequence;
            const DeferredFrameScript *levelEntry = nullptr;
            const DeferredFrameScript *childEntry = nullptr;
            if (entry.kind == DeferredFrameScript::Kind::Level &&
                current.kind == DeferredFrameScript::Kind::Clip) {
                levelEntry = &entry;
                childEntry = &current;
            } else if (current.kind == DeferredFrameScript::Kind::Level &&
                       entry.kind == DeferredFrameScript::Kind::Clip) {
                levelEntry = &current;
                childEntry = &entry;
            }
            if (levelEntry && childEntry && childEntry->targetSession &&
                levelEntry->frameTagOrder != 0 &&
                childEntry->frameTagOrder != 0) {
                const auto loaded = avm1LoadedLevels.constFind(levelEntry->levelId);
                if (loaded != avm1LoadedLevels.cend() &&
                    loaded->session.get() == childEntry->targetSession) {
                    return entry.frameTagOrder < current.frameTagOrder;
                }
            }
            return entry.order < current.order;
        };
        const auto firstPlayerQueueEntry = [&]() {
            auto selected = avm1DeferredFrameScripts.end();
            for (auto it = avm1DeferredFrameScripts.begin();
                 it != avm1DeferredFrameScripts.end(); ++it) {
                if (!eligibleEntry(*it) || !it->playerExecutionPass)
                    continue;
                if (selected == avm1DeferredFrameScripts.end() ||
                    precedesPlayerEntry(*it, *selected))
                    selected = it;
            }
            return selected;
        };
        auto nextEntry = avm1DeferredFrameScripts.end();
        if (playerExecutionPass) {
            nextEntry = firstPlayerQueueEntry();
        } else {
            nextEntry = firstPlayerQueueEntry();
            if (nextEntry == avm1DeferredFrameScripts.end())
                nextEntry = std::find_if(avm1DeferredFrameScripts.begin(),
                                         avm1DeferredFrameScripts.end(), eligibleEntry);
        }
        // A loaded root's DoAction is interleaved with children instantiated by
        // that root frame. Existing child entries stay ahead in the queue; when
        // the next child was placed after the root's DoAction tag, run the root
        // entry first so the child's frame-1 action follows it.
        if (nextEntry != avm1DeferredFrameScripts.end() && nextEntry->afterPlayerPass &&
            nextEntry->kind == DeferredFrameScript::Kind::Clip && nextEntry->target &&
            nextEntry->targetSession && nextEntry->targetSession != this &&
            nextEntry->frameTagOrder != 0) {
            const auto childBirth = uint64_t(std::max(
                0., avmNumber(nextEntry->target->get("__timelinePlacementBirth"))));
            const auto childTagOrder = nextEntry->frameTagOrder;
            const auto childSession = nextEntry->targetSession;
            const auto rootEntry = std::find_if(
                avm1DeferredFrameScripts.begin(), avm1DeferredFrameScripts.end(),
                [this, childBirth, childTagOrder, childSession](
                    const DeferredFrameScript &entry) {
                    if (!entry.afterPlayerPass ||
                        entry.kind != DeferredFrameScript::Kind::Level ||
                        entry.frameTagOrder == 0 || entry.rootFrame != childBirth ||
                        entry.frameTagOrder >= childTagOrder)
                        return false;
                    const auto loaded = avm1LoadedLevels.constFind(entry.levelId);
                    return loaded != avm1LoadedLevels.cend() && loaded->session.get() == childSession;
                });
            if (rootEntry != avm1DeferredFrameScripts.end())
                nextEntry = rootEntry;
        }
        if (nextEntry == avm1DeferredFrameScripts.end())
            break;
        const auto entry = *nextEntry;
        avm1DeferredFrameScripts.erase(nextEntry);
        if (NSR_TRACE_ENABLED("NSR_TRACE_AVM1_ENTRY_QUEUE") && entry.kind == DeferredFrameScript::Kind::Clip)
            Logger::global().scoped("avm1.queue").debug(
                "drain order=" + std::to_string(entry.order) +
                " sim=" + std::to_string(simulationFrameSequence) +
                " frame=" + std::to_string(entry.frameIndex + 1) +
                " afterChild=" + std::to_string(entry.afterChildPass) +
                " afterPlayer=" + std::to_string(entry.afterPlayerPass) +
                " execSequence=" + std::to_string(entry.executionSequence) +
                " sourceAction=" +
                    (entry.navigationActionSource
                         ? avmString(entry.navigationActionSource->get(
                               QStringLiteral("__timelineInstanceKey"))).toStdString()
                         : std::string("<none>")) +
                " sourceSequence=" +
                    std::to_string(uint64_t(std::max(
                        0., entry.navigationActionSource
                                ? avmNumber(entry.navigationActionSource->get(
                                      QStringLiteral("__avm1ClipExecutionSequence")))
                                : 0.))) +
                " clipSequence=" + std::to_string(uint64_t(std::max(
                    0., avmNumber(entry.target->get("__avm1ClipExecutionSequence"))))) +
                " playerPassDestination=" +
                    std::to_string(entry.playerPassDestinationEntry ? 1 : 0) +
                " execPass=" + std::to_string(entry.playerExecutionPass ? 1 : 0) +
                " drainMode=" + std::to_string(playerExecutionPass ? 1 : 0) +
                " queue=" + std::to_string(reinterpret_cast<uintptr_t>(this)) +
                " key=" + avmString(entry.target->get("__timelineInstanceKey")).toStdString());
        if (entry.kind == DeferredFrameScript::Kind::Level) {
            auto loaded = avm1LoadedLevels.find(entry.levelId);
            if (loaded == avm1LoadedLevels.end() || !loaded->session)
                continue;
            if (NSR_TRACE_ENABLED("NSR_TRACE_AVM1_ENTRY_QUEUE"))
                Logger::global().scoped("avm1.queue").debug(
                    "drain source=level level=" + std::to_string(entry.levelId) +
                    " afterChild=" + std::to_string(entry.afterChildPass) +
                    " afterPlayer=" + std::to_string(entry.afterPlayerPass) +
                    " execSequence=" + std::to_string(entry.executionSequence) +
                    " execPass=" + std::to_string(entry.playerExecutionPass ? 1 : 0) +
                    " drainMode=" + std::to_string(playerExecutionPass ? 1 : 0) +
                    " queue=" + std::to_string(reinterpret_cast<uintptr_t>(this)));
            auto &loadedSession = *loaded->session;
            const auto previousPlayerPassEntry =
                loadedSession.avm1ExecutingPlayerPassEntry;
            loadedSession.avm1ExecutingPlayerPassEntry =
                entry.playerExecutionPass;
            const auto previousDeferLoadedEntries =
                loadedSession.avm1DeferLoadedLevelFrameScriptsToHostPass;
            const auto previousDeferredRootFrame =
                loadedSession.avm1ExecutingDeferredLoadedLevelRootFrame;
            loadedSession.avm1DeferLoadedLevelFrameScriptsToHostPass = true;
            loadedSession.avm1ExecutingDeferredLoadedLevelRootFrame = true;
            loadedSession.runFrameScript(entry.rootFrame,
                                         entry.countPlayerFrameEntry);
            loadedSession.avm1ExecutingDeferredLoadedLevelRootFrame =
                previousDeferredRootFrame;
            loadedSession.avm1DeferLoadedLevelFrameScriptsToHostPass =
                previousDeferLoadedEntries;
            loadedSession.avm1ExecutingPlayerPassEntry = previousPlayerPassEntry;
            collectLoadedSessionEntries(loadedSession, true);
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
        // Ruffle discards frame actions when their clip was removed after the
        // action was queued. The queued clip can remain locally marked placed
        // after an ancestor Goto removes the subtree, so validate its full
        // timeline-owned chain before running the stale destination.
        if (entry.target->contains(QStringLiteral("__timelineOwner")) &&
            !entry.targetSession->timelineClipReachableFromRoot(
                entry.target, entry.targetSession->avm1Root))
            continue;
        const auto owner = uint16_t(std::clamp(
            avmNumber(entry.target->get("characterId")), 0., 65535.));
        const auto sprite = entry.targetSession->movie->sprites.constFind(owner);
        if (sprite == entry.targetSession->movie->sprites.cend())
            continue;
        if (NSR_TRACE_ENABLED("NSR_TRACE_AVM1_TIMELINE_SCRIPTS"))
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
        const auto previousPlayerPassEntry =
            entry.targetSession->avm1ExecutingPlayerPassEntry;
        entry.targetSession->avm1ExecutingPlayerPassEntry =
            entry.playerExecutionPass;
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
        entry.targetSession->avm1ExecutingPlayerPassEntry = previousPlayerPassEntry;
        avm1TimelineScriptSource = previousDrainSource;
        if (entry.targetSession != this)
            collectLoadedSessionEntries(*entry.targetSession,
                                        !(paused && pauseReason == PauseReason::Game));
    }
    avm1DrainingDeferredFrameScripts = false;
}

bool AvmSession::executeActionRecords(const QVector<ActionRecord> &records,
                                  std::vector<AvmValue> inheritedConstantPool,
                                  AvmObjectPtr target,
                                  std::vector<AvmValue> *sharedStack,
                                  std::vector<AvmValue> *sharedRegisters,
                                  std::vector<AvmValue> *sharedConstantPool,
                                  unsigned callDepth) {
    if (avm1ActionExecutionDepth == 0) {
        ++avm1ActionSequenceId;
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
    const auto findAvm1TargetSession = [this](const AvmObjectPtr &object) {
        return this->findAvm1TargetSession(object);
    };
    const auto currentAvm1Target = [this] { return this->currentAvm1Target(); };
    qsizetype index = 0;
    uint8_t currentOpcode = 0;
    uint32_t currentOffset = 0;
    std::vector<AvmValue> ownedStack;
    auto &stack = sharedStack ? *sharedStack : ownedStack;
    std::vector<AvmValue> ownedRegisters(256);
    auto &registers = sharedRegisters ? *sharedRegisters : ownedRegisters;
    std::vector<AvmValue> ownedConstantPool = std::move(inheritedConstantPool);
    auto &constantPool = sharedConstantPool ? *sharedConstantPool : ownedConstantPool;
    const bool traceAvm1 = NSR_TRACE_ENABLED("NSR_TRACE_AVM1");
    const bool traceOpcodes = NSR_TRACE_ENABLED("NSR_TRACE_AVM1_OPCODES") || avm1TraceOpcodesRuntime;
    const bool profileOpcodeCosts =
        NSR_TIMING_ENABLED("NSR_PROFILE_AVM1_OPCODE_COSTS");
    const auto pop = [this, &stack, &currentOpcode, &currentOffset]() {
        return avm1_action_helpers::popAvm1StackValue(
            stack, currentOpcode, currentOffset, movie.get());
    };
    const auto reportUnsupportedAction = [this, &currentOpcode, &currentOffset]() {
        avm1_action_helpers::reportUnsupportedAvm1Action(
            movie.get(), currentOpcode, currentOffset);
    };
    const auto branch = [&records, &index](const ActionRecord &record) {
        return avm1_action_helpers::applyAvm1ActionBranch(records, index, record);
    };
    const auto rootNavigation = [this](const AvmValue &frameValue,
                                       const std::vector<AvmValue> &arguments,
                                       bool play) {
        return navigateAvm1Root(frameValue, arguments, play);
    };
    const auto childNavigation = [this, &avm1BaseExecutionTarget](
                                    const AvmObjectPtr &target,
                                    const AvmValue &frameValue, bool play) {
        return navigateAvm1Child(target, frameValue, play,
                                 avm1BaseExecutionTarget);
    };
    const auto resolveAvm1Target = [this](const AvmValue &target,
                                          const AvmObjectPtr &contextTarget) {
        return resolveAvm1TargetObject(target, contextTarget);
    };
    const auto storeAvm1Variable = [this](const QString &name,
                                          const AvmValue &value) {
        this->storeAvm1Variable(name, value);
    };
    const auto readAvm1Variable = [this](const QString &name) {
        return this->readAvm1Variable(name);
    };
    const auto setAvm1Target = [this, &avm1BaseExecutionTarget](
                                   const AvmValue &target) {
        setAvm1ActionTarget(target, avm1BaseExecutionTarget);
    };
    const auto getAvm1Member = [this](const AvmObjectPtr &object,
                                      const QString &name) {
        return this->getAvm1Member(object, name);
    };
    const auto setAvm1Member = [this](const AvmObjectPtr &object,
                                      const QString &name,
                                      const AvmValue &value) {
        this->setAvm1Member(object, name, value);
    };
    const auto resolveActionProgram = [this](const QByteArray &source,
                                             uint8_t version) {
        return resolveAvm1ActionProgram(source, version);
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
        if (NSR_TRACE_ENABLED("NSR_TRACE_AVM1_LEVEL_PROPERTIES") &&
            avm1CurrentActionIsRoot && currentOffset < 600 && opcode == 0x96) {
            QStringList pushed;
            for (const auto &operand : instruction.operands)
                pushed.push_back(avmString(operand.literal));
            Logger::global().scoped("avm1.level.value").debug(
                "offset=" + std::to_string(currentOffset) +
                " pushed=" + pushed.join(QLatin1Char('|')).toStdString());
        }
        if (!avm1_action_helpers::validateAvm1ActionRecord(
                record, reportUnsupportedAction))
            return false;
        if (metrics.enabled)
            ++metrics.avm1ActionDispatches;
        if (instruction.opcode == VmOpcode::ReturnValue &&
            avm1FunctionReturns.empty())
            return false;
        if (instruction.opcode != VmOpcode::SourceSpecific) {
            const auto vmResult = executeAvm1VmInstruction(
                instruction, record, payload, opcode, currentOffset,
                avm1BaseExecutionTarget, records, index, stack, registers,
                constantPool);
            switch (vmResult) {
            case VmExecutionResult::Executed:
                ++index;
                // `ActionWaitForFrame` whose frame is not loaded discards its UI8 skip count of FOLLOWING
                // records from the same DoAction stream (docs/swf-spec-19.txt:1832-1838, applied by the
                // reference at ../RuffleTrace core/src/avm1/activation.rs:2376-2399). The handler cannot
                // move the cursor itself, so it reported the count and this loop owns the advance.
                for (uint16_t item = 0; item < avm1PendingWaitSkips; ++item) {
                    if (index >= records.size())
                        break;
                    ++index;
                }
                avm1PendingWaitSkips = 0;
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
        const auto stackValueResult = avm1_action_helpers::executeAvm1StackValueActionGroup(
            record, opcode, currentOffset, stack, registers, constantPool, pop,
            [this] { return avm1RandomDraw(); });
        if (stackValueResult == avm1_action_helpers::Avm1ActionGroupResult::Continue) {
            ++index;
            continue;
        }
        if (stackValueResult == avm1_action_helpers::Avm1ActionGroupResult::Fail)
            return false;
        const auto storageResult = avm1_action_helpers::executeAvm1StorageActionGroup(
            record, opcode, stack, registers, constantPool);
        if (storageResult == avm1_action_helpers::Avm1ActionGroupResult::Continue) {
            ++index;
            continue;
        }
        if (storageResult == avm1_action_helpers::Avm1ActionGroupResult::Fail)
            return false;
        const auto variableResult = avm1_action_helpers::executeAvm1VariableActionGroup(
            opcode, stack, pop,
            [&readAvm1Variable](const QString &name) { return readAvm1Variable(name); },
            [&storeAvm1Variable](const QString &name, const AvmValue &value) {
                storeAvm1Variable(name, value);
            });
        if (variableResult == avm1_action_helpers::Avm1ActionGroupResult::Continue) {
            ++index;
            continue;
        }
        if (variableResult == avm1_action_helpers::Avm1ActionGroupResult::Fail)
            return false;
        const auto deleteVariableResult =
            avm1_action_helpers::executeAvm1DeleteVariableActionGroup(
                opcode, stack, pop, avm1Globals, avm1LocalScopes, avm1WithScopes,
                avm1ExecutionTarget, avm1Root);
        if (deleteVariableResult == avm1_action_helpers::Avm1ActionGroupResult::Continue) {
            ++index;
            continue;
        }
        if (deleteVariableResult == avm1_action_helpers::Avm1ActionGroupResult::Fail)
            return false;
        const auto dragResult = avm1_action_helpers::executeAvm1DragActionGroup(
            opcode, payload, stack, pop, avm1ExecutionTarget,
            hasPointerStagePosition, pointerStagePosition, avm1DraggedObject, dragOffset,
            dragConstrained, dragBounds,
            [&resolveAvm1Target](const AvmValue &value, const AvmObjectPtr &target) {
                return resolveAvm1Target(value, target);
            },
            [this](const AvmObjectPtr &target, const QPointF &point) {
                return avm1PointerInParentSpace(target, point);
            },
            [this] { updateAvm1DraggedObject(); });
        if (dragResult == avm1_action_helpers::Avm1ActionGroupResult::Continue) {
            ++index;
            continue;
        }
        if (dragResult == avm1_action_helpers::Avm1ActionGroupResult::Fail)
            return false;
        const auto frameNavigationResult =
            avm1_action_helpers::executeAvm1FrameNavigationFallbackGroup(
                opcode, payload, pop, avm1CurrentActionIsRoot, avm1TargetPath,
                avm1ExecutionTarget, rootNavigation, childNavigation);
        if (frameNavigationResult == avm1_action_helpers::Avm1ActionGroupResult::Continue) {
            ++index;
            continue;
        }
        if (frameNavigationResult == avm1_action_helpers::Avm1ActionGroupResult::Fail)
            return false;
        const auto targetLabelResult =
            avm1_action_helpers::executeAvm1TargetLabelFallbackGroup(
                record, opcode, payload, pop, avm1CurrentActionIsRoot,
                avm1ExecutionTarget, avm1TargetPath,
                [&setAvm1Target](const AvmValue &target) { setAvm1Target(target); },
                [&setAvm1Target](const QString &target) { setAvm1Target(target); },
                rootNavigation, childNavigation);
        if (targetLabelResult == avm1_action_helpers::Avm1ActionGroupResult::Continue) {
            ++index;
            continue;
        }
        if (targetLabelResult == avm1_action_helpers::Avm1ActionGroupResult::Fail)
            return false;
        const auto memberResult = avm1_action_helpers::executeAvm1MemberActionGroup(
            opcode, stack, pop,
            [&getAvm1Member](const AvmObjectPtr &object, const QString &name) {
                return getAvm1Member(object, name);
            },
            [&setAvm1Member](const AvmObjectPtr &object, const QString &name,
                             const AvmValue &value) {
                setAvm1Member(object, name, value);
            });
        if (memberResult == avm1_action_helpers::Avm1ActionGroupResult::Continue) {
            ++index;
            continue;
        }
        if (memberResult == avm1_action_helpers::Avm1ActionGroupResult::Fail)
            return false;
        const auto timelineControlResult = executeAvm1TimelineControlFallbackGroup(
            opcode, tick, avm1CurrentActionIsRoot, currentAvm1Target,
            findAvm1TargetSession, rootNavigation, childNavigation);
        if (timelineControlResult == avm1_action_helpers::Avm1ActionGroupResult::Continue) {
            ++index;
            continue;
        }
        if (timelineControlResult == avm1_action_helpers::Avm1ActionGroupResult::Fail)
            return false;
        const auto displayListResult = executeAvm1DisplayListFallbackGroup(
            opcode, payload, stack, pop, resolveAvm1Target);
        if (displayListResult == avm1_action_helpers::Avm1ActionGroupResult::Continue) {
            ++index;
            continue;
        }
        if (displayListResult == avm1_action_helpers::Avm1ActionGroupResult::Fail)
            return false;
        const auto withResult = executeAvm1WithFallbackGroup(
            record, payload, stack, registers, constantPool, avm1ExecutionTarget,
            pop, resolveActionProgram);
        if (withResult == avm1_action_helpers::Avm1ActionGroupResult::Continue) {
            ++index;
            continue;
        }
        if (withResult == avm1_action_helpers::Avm1ActionGroupResult::Fail)
            return false;
        const auto functionDefinitionResult = executeAvm1FunctionDefinitionFallbackGroup(
            record, payload, stack, constantPool, avm1ExecutionTarget,
            resolveActionProgram,
            [&storeAvm1Variable](const QString &name, const AvmValue &value) {
                storeAvm1Variable(name, value);
            });
        if (functionDefinitionResult == avm1_action_helpers::Avm1ActionGroupResult::Continue) {
            ++index;
            continue;
        }
        if (functionDefinitionResult == avm1_action_helpers::Avm1ActionGroupResult::Fail)
            return false;
        const auto functionCallResult = executeAvm1FunctionCallFallbackGroup(
            opcode, stack, pop, traceAvm1,
            [&readAvm1Variable](const QString &name) { return readAvm1Variable(name); });
        if (functionCallResult == avm1_action_helpers::Avm1ActionGroupResult::Continue) {
            ++index;
            continue;
        }
        if (functionCallResult == avm1_action_helpers::Avm1ActionGroupResult::Fail)
            return false;
        const auto waitForFrameResult = executeAvm1WaitForFrameFallbackGroup(
            opcode, payload, records, index);
        if (waitForFrameResult == avm1_action_helpers::Avm1ActionGroupResult::Continue) {
            ++index;
            continue;
        }
        if (waitForFrameResult == avm1_action_helpers::Avm1ActionGroupResult::Fail)
            return false;
        const auto methodCallResult = executeAvm1MethodCallFallbackGroup(
            opcode, stack, pop, traceAvm1, rootNavigation, childNavigation);
        if (methodCallResult == avm1_action_helpers::Avm1ActionGroupResult::Continue) {
            ++index;
            continue;
        }
        if (methodCallResult == avm1_action_helpers::Avm1ActionGroupResult::Fail)
            return false;
        const auto actionCallResult = executeAvm1ActionCallFallbackGroup(
            opcode, payload, constantPool, callDepth, traceAvm1, pop,
            [this](const QString &target, const AvmObjectPtr &context) {
                return resolveAvm1TargetObject(target, context);
            },
            findAvm1TargetSession);
        if (actionCallResult == avm1_action_helpers::Avm1ActionGroupResult::Continue) {
            ++index;
            continue;
        }
        if (actionCallResult == avm1_action_helpers::Avm1ActionGroupResult::Fail)
            return false;
        const auto hostResult = executeAvm1HostFallbackGroup(
            record, payload, pop, branch);
        if (hostResult == avm1_action_helpers::Avm1ActionGroupResult::Continue) {
            ++index;
            continue;
        }
        if (hostResult == avm1_action_helpers::Avm1ActionGroupResult::Branch)
            continue;
        if (hostResult == avm1_action_helpers::Avm1ActionGroupResult::Fail)
            return false;
        switch (opcode) {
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
