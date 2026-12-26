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

namespace {

void initializeAvm1DynamicCloneFrameAndDisplayState(
    const AvmObjectPtr &source, const AvmObjectPtr &clone) {
    const auto sourceProperty = [&source](const QString &name,
                                           AvmValue fallback) {
        const auto value = source->get(name);
        return std::holds_alternative<std::monostate>(value)
                   ? std::move(fallback)
                   : value;
    };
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
    clone->set(QStringLiteral("__timelineAlphaAdd"),
               sourceProperty(QStringLiteral("__timelineAlphaAdd"), 0.));
}

} // namespace

AvmObjectPtr AvmSession::createAvm1DynamicClone(
    const AvmObjectPtr &source, const AvmObjectPtr &parent,
    uint16_t character, const QString &instanceName, int32_t cloneDepth) {
    // CloneSprite inserts a new instance beside the source, copying
    // its character and current display properties. RabbitKiller's
    // SWF4 spawner relies on this to create its moving targets.
    auto clone = std::make_shared<AvmObject>();
    clone->set(QStringLiteral("characterId"), double(character));
    clone->set(QStringLiteral("name"), instanceName);
    clone->set(QStringLiteral("__timelineInstanceName"), instanceName);
    auto parentTargetPath = avmString(parent->get("__timelineTargetPath"));
    if (parentTargetPath.isEmpty())
        parentTargetPath = parent == avm1Root ? QStringLiteral("_root")
                                              : QString();
    clone->set(QStringLiteral("__timelineTargetPath"),
               parentTargetPath + QLatin1Char('.') + instanceName);
    clone->set(QStringLiteral("__timelineInstanceHandle"), instanceName);
    const auto parentUniquePath = avmString(parent->get("__timelineUniquePath"));
    clone->set(QStringLiteral("__timelineUniquePath"),
               (parentUniquePath.isEmpty() ? avmString(parent->get("__timelineTargetPath"))
                                           : parentUniquePath) +
                   QLatin1Char('.') + instanceName + QLatin1Char('#') +
                   QString::number(cloneDepth));
    clone->set(QStringLiteral("currentFrame"), 1.);
    initializeAvm1DynamicCloneFrameAndDisplayState(source, clone);
    clone->set(QStringLiteral("__runtimeCreatedDisplayObject"), true);
    clone->set(QStringLiteral("__timelineDynamicClone"), true);
    clone->set(QStringLiteral("__timelineDepth"), double(cloneDepth));
    // Keep timeline refresh's child overrides on the same prefix that Movie::render
    // uses when it enters this runtime-created clip. Without this, nested authored
    // clips share the empty key and the renderer falls back to their template frame.
    clone->set(QStringLiteral("__timelineInstanceKey"),
               QStringLiteral("runtime:%1:%2:%3:%4")
                   .arg(avmString(parent->get("__timelineInstanceKey")))
                   .arg(character).arg(cloneDepth).arg(++avm1DynamicCloneOrder));
    clone->set(QStringLiteral("__timelineLastSessionTick"), double(avm1Clock));
    clone->set(QStringLiteral("__timelinePlayheadStarted"), true);
    clone->set(QStringLiteral("__avm1ClipExecutionSequence"),
               double(nextAvm1ClipExecutionSequence()));
    clone->set(QStringLiteral("__avm1ClipFrameEntries"), 1.);
    clone->set(QStringLiteral("__timelineLastFrameSequence"),
               double(simulationFrameSequence));
    // Register the fresh clip at its creation sequence. Its first frame is
    // already entered; later player passes advance it from this point and
    // enqueue the authored frame actions for the frame it enters.
    clone->set(QStringLiteral("__runtimeSubtreeSequence"),
               double(simulationFrameSequence));
    avm1DynamicClones.push_back(clone);
    return clone;
}

void AvmSession::insertAvm1DynamicCloneAtDepth(
    const AvmObjectPtr &parent, const AvmObjectPtr &clone,
    const QString &instanceName, int32_t cloneDepth) {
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
}

void AvmSession::queueAvm1DynamicCloneInitialFrameScript(
    const AvmObjectPtr &clone, uint16_t character, AvmSession *cloneOwner) {
    AvmSession *targetSession = cloneOwner ? cloneOwner : this;
    if (!targetSession->movie)
        return;
    if (const auto sprite = targetSession->movie->sprites.constFind(character);
        sprite != targetSession->movie->sprites.cend() && !sprite->frames.empty()) {
        const auto scripts = sprite->frameScripts.value(0);
        if (!scripts.isEmpty()) {
            clone->set(QStringLiteral("__lastAvm1FrameScript"), QStringLiteral("0"));
            clone->set(QStringLiteral("__timelineEntryMarkerSequence"),
                       QString::number(avm1ActionSequenceId));
            clone->set(QStringLiteral("__timelineCloneEntryFrameSequence"),
                       double(simulationFrameSequence));
            AvmSession *queueSession = this;
            const bool levelPassAlreadyDeferred =
                avm1ParentSession && avm1DeferLoadedLevelFrameScriptsToHostPass;
            if (avm1ParentSession && !levelPassAlreadyDeferred)
                queueSession = avm1ParentSession;
            DeferredFrameScript deferred;
            deferred.kind = DeferredFrameScript::Kind::Clip;
            deferred.order = ++queueSession->avm1DeferredFrameScriptOrder;
            deferred.targetSession = targetSession;
            deferred.target = clone;
            deferred.frameIndex = 0;
            // A loaded level participates in the host player's action queue.
            // Keep CloneSprite's first-frame action there too: draining it in
            // the level AvmSession would let it overtake child entries already
            // queued by the same player pass.
            deferred.afterPlayerPass = queueSession != this ||
                                       avm1DeferLoadedLevelFrameScriptsToHostPass;
            deferred.deferToHostPlayerQueue = levelPassAlreadyDeferred;
            deferred.hasPlacementBirth = false;
            deferred.placementOwner = nullptr;
            if (NSR_TRACE_ENABLED("NSR_TRACE_AVM1_ENTRY_QUEUE"))
                Logger::global().scoped("avm1.queue").debug(
                    "push order=" + std::to_string(deferred.order) +
                    " source=clone key=" +
                    avmString(clone->get("__timelineInstanceKey")).toStdString() +
                    " frame=1");
            queueSession->avm1DeferredFrameScripts.push_back(deferred);
        }
    }
}

avm1_action_helpers::Avm1ActionGroupResult AvmSession::executeAvm1CloneSpriteFallback(
    const QByteArray &payload, std::vector<AvmValue> &stack,
    const std::function<AvmValue()> &pop,
    const std::function<AvmObjectPtr(const AvmValue &, const AvmObjectPtr &)> &resolveTarget) {
    using avm1_action_helpers::Avm1ActionGroupResult;
 // cloneSprite (SWF4+)
    if (payload.size() != 0 || stack.size() < 3)
        return Avm1ActionGroupResult::Fail;
    const auto depthValue = avmNumber(pop());
    const auto instanceName = avmString(pop());
    const auto sourceValue = pop();
    const auto source = resolveTarget(sourceValue, avm1ExecutionTarget);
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
        return Avm1ActionGroupResult::Continue;
    auto *cloneOwner = findAvm1TargetSession(source);
    if (!cloneOwner)
        cloneOwner = this;
    auto clone = cloneOwner->createAvm1DynamicClone(
        source, parent, character, instanceName, cloneDepth);
    cloneOwner->insertAvm1DynamicCloneAtDepth(parent, clone, instanceName,
                                               cloneDepth);
    cloneOwner->instantiateAvm1DynamicCloneSubtree(clone, character);
    if (NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE"))
        Logger::global().scoped("avm1.clone").debug(
            "cloned character=" + std::to_string(character) + " name=" +
            instanceName.toStdString() + " depth=" + std::to_string(cloneDepth) +
            " parent=" + avmString(parent->get("__timelineTargetPath")).toStdString() +
            " seq=" + std::to_string(simulationFrameSequence));
    queueAvm1DynamicCloneInitialFrameScript(clone, character, cloneOwner);
    return Avm1ActionGroupResult::Continue;

}

avm1_action_helpers::Avm1ActionGroupResult AvmSession::executeAvm1RemoveSpriteFallback(
    const QByteArray &payload, std::vector<AvmValue> &stack,
    const std::function<AvmValue()> &pop,
    const std::function<AvmObjectPtr(const AvmValue &, const AvmObjectPtr &)> &resolveTarget) {
    using avm1_action_helpers::Avm1ActionGroupResult;
 // removeSprite (SWF4+)
    if (!payload.isEmpty() || stack.size() < 1)
        return Avm1ActionGroupResult::Fail;
    const auto target = resolveTarget(pop(), avm1ExecutionTarget);
    if (!target || !avmTruthy(target->get(QStringLiteral("__timelineDynamicClone"))))
        return Avm1ActionGroupResult::Continue;
    const auto parentValue = target->get(QStringLiteral("parent"));
    const auto parentPtr = std::get_if<AvmObjectPtr>(&parentValue);
    if (parentPtr && *parentPtr) {
        (*parentPtr)->remove(avmString(target->get(QStringLiteral("name"))));
        (*parentPtr)->removeChild(target);
    }
    return Avm1ActionGroupResult::Continue;

}

avm1_action_helpers::Avm1ActionGroupResult AvmSession::executeAvm1TimelineControlFallbackGroup(
    uint8_t opcode, uint64_t actionTick, bool currentActionIsRoot,
    const std::function<AvmObjectPtr()> &currentTarget,
    const std::function<AvmSession *(const AvmObjectPtr &)> &findTargetSession,
    const std::function<bool(const AvmValue &, const std::vector<AvmValue> &, bool)> &rootNavigation,
    const std::function<bool(const AvmObjectPtr &, const AvmValue &, bool)> &childNavigation) {
    using avm1_action_helpers::Avm1ActionGroupResult;
    if (opcode == 0x04) {
        if (currentActionIsRoot) {
            const auto total = movie ? movie->timeline.frames.size() : 0;
            if (actionTick + 1 < total)
                rootNavigation(double(actionTick + 2), {}, false);
        } else if (avm1ExecutionTarget) {
            const auto current = std::max(1., avmNumber(avm1ExecutionTarget->get("currentFrame")));
            const auto total = std::max(1., avmNumber(avm1ExecutionTarget->get("totalFrames")));
            if (current < total)
                childNavigation(avm1ExecutionTarget, current + 1., false);
        }
        return Avm1ActionGroupResult::Continue;
    }
    if (opcode == 0x05) {
        if (currentActionIsRoot) {
            if (actionTick > 0)
                rootNavigation(double(actionTick), {}, false);
        } else if (avm1ExecutionTarget) {
            const auto current = std::max(1., avmNumber(avm1ExecutionTarget->get("currentFrame")));
            if (current > 1.)
                childNavigation(avm1ExecutionTarget, current - 1., false);
        }
        return Avm1ActionGroupResult::Continue;
    }
    if (opcode == 0x06) {
        const auto selectedTarget = currentTarget();
        if (selectedTarget) {
            selectedTarget->set("playing", true);
            if (auto *owner = findTargetSession(selectedTarget);
                owner && owner->avm1Root == selectedTarget) {
                owner->resumeFromAuthoredStop();
                owner->paused = false;
                owner->pauseReason = PauseReason::Runner;
            }
        } else if (currentActionIsRoot) {
            // A movie-less session has no root target, but Play still clears its authored pause.
            resumeFromAuthoredStop();
        }
        return Avm1ActionGroupResult::Continue;
    }
    if (opcode != 0x07)
        return Avm1ActionGroupResult::Unhandled;
    if (const auto selectedTarget = currentTarget()) {
        selectedTarget->set("playing", false);
        if (auto *owner = findTargetSession(selectedTarget);
            owner && owner->avm1Root == selectedTarget) {
            owner->paused = true;
            owner->pauseReason = PauseReason::Game;
        }
    }
    return Avm1ActionGroupResult::Continue;
}

} // namespace nsr
