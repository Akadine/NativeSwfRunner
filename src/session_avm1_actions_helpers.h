#pragma once

#include "movie.h"
#include <functional>

namespace nsr::avm1_action_helpers {

enum class Avm1ActionGroupResult {
    Unhandled,
    Continue,
    Fail,
};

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

} // namespace nsr::avm1_action_helpers
