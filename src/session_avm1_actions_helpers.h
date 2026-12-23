#pragma once

#include "movie.h"
#include "avm2.h"
#include "vm_instruction.h"
#include <QPointF>
#include <QRectF>
#include <functional>

namespace nsr::avm1_action_helpers {

enum class Avm1ActionGroupResult {
    Unhandled,
    Continue,
    Branch,
    Fail,
};

struct Avm1FrameDestination {
    std::optional<uint64_t> index;
    bool clamped = false;
};

bool applyAvm1ActionBranch(const QVector<ActionRecord> &records,
                           qsizetype &index, const ActionRecord &record);
bool shouldTraceAvm1LevelVariable(const QString &name, bool currentActionIsRoot,
                                  uint32_t currentOffset);
bool shouldTraceAvm1CollisionVariable(const QString &name);
bool matchesAvm1TraceVariable(const QString &name);
AvmValue popAvm1StackValue(std::vector<AvmValue> &stack, uint8_t currentOpcode,
                           uint32_t currentOffset, const Movie *movie);
void reportUnsupportedAvm1Action(Movie *movie, uint8_t currentOpcode,
                                 uint32_t currentOffset);
bool validateAvm1ActionRecord(
    const ActionRecord &record,
    const std::function<void()> &reportUnsupportedAction);
Avm1FrameDestination resolveAvm1SpriteDestination(
    const Timeline &sprite, const AvmValue &frameValue, bool actionScript3);

Avm1ActionGroupResult executeAvm1TargetLabelFallbackGroup(
    const ActionRecord &record, uint8_t opcode, const QByteArray &payload,
    const std::function<AvmValue()> &pop, bool currentActionIsRoot,
    const AvmObjectPtr &executionTarget, QString &targetPath,
    const std::function<void(const AvmValue &)> &setTargetValue,
    const std::function<void(const QString &)> &setTargetPath,
    const std::function<bool(const AvmValue &, const std::vector<AvmValue> &, bool)> &rootNavigation,
    const std::function<bool(const AvmObjectPtr &, const AvmValue &, bool)> &childNavigation);

Avm1ActionGroupResult executeAvm1FrameNavigationFallbackGroup(
    uint8_t opcode, const QByteArray &payload,
    const std::function<AvmValue()> &pop, bool currentActionIsRoot,
    const QString &targetPath, const AvmObjectPtr &executionTarget,
    const std::function<bool(const AvmValue &, const std::vector<AvmValue> &, bool)> &rootNavigation,
    const std::function<bool(const AvmObjectPtr &, const AvmValue &, bool)> &childNavigation);

Avm1ActionGroupResult executeAvm1DragActionGroup(
    uint8_t opcode, const QByteArray &payload, std::vector<AvmValue> &stack,
    const std::function<AvmValue()> &pop,
    const AvmObjectPtr &executionTarget, bool hasPointerStagePosition,
    const QPointF &pointerStagePosition, AvmObjectPtr &draggedObject,
    QPointF &dragOffset, bool &dragConstrained, QRectF &dragBounds,
    const std::function<AvmObjectPtr(const AvmValue &, const AvmObjectPtr &)> &resolveTarget,
    const std::function<QPointF(const AvmObjectPtr &, const QPointF &)> &pointerInParentSpace,
    const std::function<void()> &updateDraggedObject);

Avm1ActionGroupResult executeAvm1DeleteVariableActionGroup(
    uint8_t opcode, std::vector<AvmValue> &stack,
    const std::function<AvmValue()> &pop,
    QHash<QString, AvmValue> &globals,
    std::vector<QHash<QString, AvmValue>> &localScopes,
    std::vector<AvmObjectPtr> &withScopes,
    const AvmObjectPtr &executionTarget, const AvmObjectPtr &root);

Avm1ActionGroupResult executeAvm1MemberActionGroup(
    uint8_t opcode, std::vector<AvmValue> &stack,
    const std::function<AvmValue()> &pop,
    const std::function<AvmValue(const AvmObjectPtr &, const QString &)> &getMember,
    const std::function<void(const AvmObjectPtr &, const QString &, const AvmValue &)> &setMember);

Avm1ActionGroupResult executeAvm1VariableActionGroup(
    uint8_t opcode, std::vector<AvmValue> &stack,
    const std::function<AvmValue()> &pop,
    const std::function<AvmValue(const QString &)> &readVariable,
    const std::function<void(const QString &, const AvmValue &)> &storeVariable);

Avm1ActionGroupResult executeAvm1StorageActionGroup(
    const ActionRecord &record, uint8_t opcode,
    const std::vector<AvmValue> &stack, std::vector<AvmValue> &registers,
    std::vector<AvmValue> &constantPool);

Avm1ActionGroupResult executeAvm1StackValueActionGroup(
    const ActionRecord &record, uint8_t opcode, uint32_t currentOffset,
    std::vector<AvmValue> &stack, std::vector<AvmValue> &registers,
    const std::vector<AvmValue> &constantPool,
    const std::function<AvmValue()> &pop,
    const std::function<uint32_t()> &randomDraw);
Avm1ActionGroupResult executeAvm1PushValueAction(
    const ActionRecord &record, std::vector<AvmValue> &stack,
    std::vector<AvmValue> &registers,
    const std::vector<AvmValue> &constantPool);
Avm1ActionGroupResult executeAvm1ValueOperationFallbackGroup(
    const ActionRecord &record, uint8_t opcode, uint32_t currentOffset,
    std::vector<AvmValue> &stack,
    const std::function<AvmValue()> &pop,
    const std::function<uint32_t()> &randomDraw);
Avm1ActionGroupResult executeAvm1HitTestMethod(
    const AvmValue &receiver, const std::vector<AvmValue> &arguments,
    std::vector<AvmValue> &stack);

Avm1ActionGroupResult executeAvm1AudioTraceRuntimeGroup(
    const VmInstruction &instruction,
    const std::function<AvmValue()> &pop,
    std::vector<SoundEvent> &timelineSoundEvents);

Avm1ActionGroupResult executeAvm1RandomClockRuntimeGroup(
    const VmInstruction &instruction, std::vector<AvmValue> &stack,
    const std::function<AvmValue()> &pop,
    const std::function<uint32_t()> &randomDraw,
    const std::function<uint32_t()> &readClockMilliseconds);

bool executeAvm1LiteralInitializerRuntimeGroup(
    const VmInstruction &instruction, std::vector<AvmValue> &stack,
    const std::function<AvmValue()> &pop);

} // namespace nsr::avm1_action_helpers
