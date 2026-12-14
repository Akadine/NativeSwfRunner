#include "session_avm1_actions_helpers.h"

#include "avm1_vm_ops.h"
#include "avm2.h"
#include "logger.h"
#include "reader.h"
#include "session.h"
#include "session_helpers.h"
#include <QFileInfo>
#include <QRegularExpression>
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <iterator>
#include <limits>
#include <stdexcept>

namespace nsr::avm1_action_helpers {

bool applyAvm1ActionBranch(const QVector<ActionRecord> &records,
                           qsizetype &index, const ActionRecord &record) {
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
}

bool shouldTraceAvm1LevelVariable(const QString &name, bool currentActionIsRoot,
                                  uint32_t currentOffset) {
    if (!qEnvironmentVariableIsSet("NSR_TRACE_AVM1_LEVEL_PROPERTIES"))
        return false;
    if (currentActionIsRoot && currentOffset < 600)
        return true;
    const auto lowerName = name.toLower();
    return lowerName.contains(QStringLiteral("punkte")) ||
           lowerName.endsWith(QStringLiteral("treffer")) ||
           lowerName.endsWith(QStringLiteral("shot")) ||
           lowerName.endsWith(QStringLiteral("ebene"));
}

bool shouldTraceAvm1CollisionVariable(const QString &name) {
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
}

bool matchesAvm1TraceVariable(const QString &name) {
    if (!qEnvironmentVariableIsSet("NSR_TRACE_VAR"))
        return false;
    const auto list = qEnvironmentVariable("NSR_TRACE_VAR").split(',', Qt::SkipEmptyParts);
    for (const auto &needle : list)
        if (name.contains(needle.trimmed(), Qt::CaseInsensitive))
            return true;
    return false;
}

AvmValue popAvm1StackValue(std::vector<AvmValue> &stack, uint8_t currentOpcode,
                           uint32_t currentOffset, const Movie *movie) {
    if (stack.empty())
        throw std::runtime_error(
            "AVM1 stack underflow at action 0x" +
            QString::number(currentOpcode, 16).toStdString() + " offset " +
            std::to_string(currentOffset) + " in " +
            (movie ? movie->path.toStdString() : std::string("no movie")));
    auto value = std::move(stack.back());
    stack.pop_back();
    return value;
}

void reportUnsupportedAvm1Action(Movie *movie, uint8_t currentOpcode,
                                 uint32_t currentOffset) {
    if (!movie)
        return;
    const auto warning = QStringLiteral("Unsupported AVM1 action 0x%1 at offset %2")
                             .arg(currentOpcode, 2, 16, QLatin1Char('0'))
                             .arg(currentOffset);
    if (!movie->warnings.contains(warning))
        movie->warnings.push_back(warning);
}

bool validateAvm1ActionRecord(
    const ActionRecord &record,
    const std::function<void()> &reportUnsupportedAction) {
    if (record.validation == Avm1RecordValidation::Valid)
        return true;
    switch (record.validation) {
    case Avm1RecordValidation::UnknownAction:
        reportUnsupportedAction();
        Logger::global().scoped("avm1").debug(
            "unknown action " + std::to_string(record.opcode) + " in SWF " +
            std::to_string(record.swfVersion));
        return false;
    case Avm1RecordValidation::Unavailable:
        Logger::global().scoped("avm1").debug(
            "action " + std::to_string(record.opcode) + " is unavailable in SWF " +
            std::to_string(record.swfVersion));
        return false;
    case Avm1RecordValidation::InvalidOperands:
        Logger::global().scoped("avm1").debug(
            "action " + std::to_string(record.opcode) +
            " violates its resolved operand shape");
        return false;
    case Avm1RecordValidation::Unchecked:
        if (record.schemaApplied && !record.schemaDefined) {
            reportUnsupportedAction();
            Logger::global().scoped("avm1").debug(
                "unknown action " + std::to_string(record.opcode) + " in SWF " +
                std::to_string(record.swfVersion));
            return false;
        }
        if (record.schemaDefined && !record.available) {
            Logger::global().scoped("avm1").debug(
                "action " + std::to_string(record.opcode) + " is unavailable in SWF " +
                std::to_string(record.swfVersion));
            return false;
        }
        if (record.schemaDefined && !record.operandsValid) {
            Logger::global().scoped("avm1").debug(
                "action " + std::to_string(record.opcode) +
                " violates its resolved operand shape");
            return false;
        }
        return true;
    case Avm1RecordValidation::Valid:
        return true;
    }
    return false;
}

Avm1FrameDestination resolveAvm1SpriteDestination(
    const Timeline &sprite, const AvmValue &frameValue, bool actionScript3) {
    Avm1FrameDestination destination;
    if (const auto label = std::get_if<QString>(&frameValue)) {
        destination.index = sprite.frameIndexForLabel(*label, !actionScript3);
    } else {
        const auto frame = int64_t(std::trunc(avmNumber(frameValue)));
        if (frame <= 1) {
            destination.index = 0;
        } else {
            const auto requested = uint64_t(frame - 1);
            destination.index = std::min(requested, sprite.frames.size() - 1);
            // An out-of-range goto parks on the last frame but skips its DoAction.
            destination.clamped = requested >= sprite.frames.size();
        }
    }
    return destination;
}

Avm1ActionGroupResult executeAvm1PushValueAction(
    const ActionRecord &record, std::vector<AvmValue> &stack,
    std::vector<AvmValue> &registers,
    const std::vector<AvmValue> &constantPool) {
    // AVM1 Push payload decoding.
    if (!record.schemaApplied && record.swfVersion && record.swfVersion < 4)
        return Avm1ActionGroupResult::Fail;
    qsizetype pos = 0;
    while (pos < record.payload.size()) {
        const auto type = uint8_t(record.payload[pos++]);
        if (!record.schemaApplied && record.swfVersion &&
            record.swfVersion < 5 && type >= 2)
            return Avm1ActionGroupResult::Fail;
        if (type == 0) {
            const auto end = record.payload.indexOf('\0', pos);
            if (end < 0)
                return Avm1ActionGroupResult::Fail;
            stack.push_back(decodeSwfText(record.payload.constData() + pos,
                                          end - pos, record.swfVersion));
            pos = end + 1;
        } else if (type == 2) {
            stack.push_back(nullptr);
        } else if (type == 3) {
            stack.push_back(std::monostate{});
        } else if (type == 5) {
            if (pos >= record.payload.size())
                return Avm1ActionGroupResult::Fail;
            stack.push_back(bool(record.payload[pos++] != 0));
        } else if (type == 1) {
            if (pos + 4 > record.payload.size())
                return Avm1ActionGroupResult::Fail;
            uint32_t bits = uint8_t(record.payload[pos]) |
                            (uint32_t(uint8_t(record.payload[pos + 1])) << 8) |
                            (uint32_t(uint8_t(record.payload[pos + 2])) << 16) |
                            (uint32_t(uint8_t(record.payload[pos + 3])) << 24);
            pos += 4;
            stack.push_back(double(std::bit_cast<float>(bits)));
        } else if (type == 7) {
            if (pos + 4 > record.payload.size())
                return Avm1ActionGroupResult::Fail;
            uint32_t value = uint8_t(record.payload[pos]) |
                             (uint32_t(uint8_t(record.payload[pos + 1])) << 8) |
                             (uint32_t(uint8_t(record.payload[pos + 2])) << 16) |
                             (uint32_t(uint8_t(record.payload[pos + 3])) << 24);
            pos += 4;
            stack.push_back(double(int32_t(value)));
        } else if (type == 6) {
            if (pos + 8 > record.payload.size())
                return Avm1ActionGroupResult::Fail;
            const auto readWord = [&record](qsizetype offset) {
                return uint32_t(uint8_t(record.payload[offset])) |
                       (uint32_t(uint8_t(record.payload[offset + 1])) << 8) |
                       (uint32_t(uint8_t(record.payload[offset + 2])) << 16) |
                       (uint32_t(uint8_t(record.payload[offset + 3])) << 24);
            };
            const auto lower = readWord(pos);
            const auto upper = readWord(pos + 4);
            pos += 8;
            // AVM1 DOUBLE stores its high 32-bit word before its low
            // word, with each word itself little-endian.
            const uint64_t bits = (uint64_t(lower) << 32) | upper;
            stack.push_back(std::bit_cast<double>(bits));
        } else if (type == 4) {
            if (pos >= record.payload.size())
                return Avm1ActionGroupResult::Fail;
            const auto registerIndex = uint8_t(record.payload[pos++]);
            if (registerIndex >= registers.size())
                return Avm1ActionGroupResult::Fail;
            stack.push_back(registers[registerIndex]);
        } else if (type == 8 || type == 9) {
            const auto width = type == 8 ? 1 : 2;
            if (pos + width > record.payload.size())
                return Avm1ActionGroupResult::Fail;
            const auto poolIndex = uint8_t(record.payload[pos]) |
                                   (width == 2
                                        ? uint16_t(uint8_t(record.payload[pos + 1])) << 8
                                        : 0);
            pos += width;
            if (size_t(poolIndex) >= constantPool.size())
                return Avm1ActionGroupResult::Fail;
            stack.push_back(constantPool[poolIndex]);
        } else {
            return Avm1ActionGroupResult::Fail;
        }
    }
    return Avm1ActionGroupResult::Continue;

}

Avm1ActionGroupResult executeAvm1LiteralInitializerFallback(
    uint8_t opcode, std::vector<AvmValue> &stack,
    const std::function<AvmValue()> &pop) {
    const auto countValue = avmNumber(pop());
    if (!std::isfinite(countValue) || countValue < 0. || countValue > 4096.) {
        stack.emplace_back(std::monostate{});
        return Avm1ActionGroupResult::Continue;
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
    return Avm1ActionGroupResult::Continue;
}

double avm1RandomNumberFromMaximum(
    double number, const std::function<uint32_t()> &randomDraw) {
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
    return maximum > 0
               ? double(randomDraw() % uint32_t(maximum))
               : 0.;
}

Avm1ActionGroupResult executeAvm1ValueOperationFallbackGroup(
    const ActionRecord &record, uint8_t opcode, uint32_t currentOffset,
    std::vector<AvmValue> &stack,
    const std::function<AvmValue()> &pop,
    const std::function<uint32_t()> &randomDraw) {
    switch (opcode) {
    case 0x0a: // add: numeric-only legacy addition
    case 0x0b: // subtract
    case 0x0c: // multiply
    case 0x0d: // divide
    case 0x3f: // modulo: arg2 % arg1
    case 0x60: // bitAnd
    case 0x62: // bitXor
    case 0x47: // add2: ECMA-262 addition with AVM1 operand ordering
    case 0x21: // stringAdd: SWF 4 string concatenation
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
    case 0x68: // stringGreater: string comparison
        if (!avm1vm::executeValueOperation(opcode, record.swfVersion,
                                           currentOffset, stack, pop))
            throw std::runtime_error(
                "unsupported AVM1 value-operation fallback");
        return Avm1ActionGroupResult::Continue;
    case 0x12: // not
        if (!avm1vm::executeValueOperation(opcode, record.swfVersion,
                                           currentOffset, stack, pop))
            throw std::runtime_error("unsupported AVM1 Not fallback");
        return Avm1ActionGroupResult::Continue;
    case 0x30: { // randomNumber
        const auto number = avmNumber(pop());
        stack.push_back(avm1RandomNumberFromMaximum(number, randomDraw));
        return Avm1ActionGroupResult::Continue;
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
            throw std::runtime_error(
                "unsupported AVM1 value-operation fallback");
        return Avm1ActionGroupResult::Continue;
    default:
        return Avm1ActionGroupResult::Unhandled;
    }
}

Avm1ActionGroupResult executeAvm1StackValueActionGroup(
    const ActionRecord &record, uint8_t opcode, uint32_t currentOffset,
    std::vector<AvmValue> &stack, std::vector<AvmValue> &registers,
    const std::vector<AvmValue> &constantPool,
    const std::function<AvmValue()> &pop,
    const std::function<uint32_t()> &randomDraw) {
    switch (opcode) {
    case 0x17: // Preserve hand-built ActionRecord vectors that have not been lowered.
        pop();
        return Avm1ActionGroupResult::Continue;
    case 0x26: { // trace: consume one value and expose it through the AVM1 trace log
        const auto value = pop();
        Logger::global().scoped("avm1.trace").info(avmString(value).toStdString());
        return Avm1ActionGroupResult::Continue;
    }
    case 0x42: // initArray
    case 0x43: // initObject
        return executeAvm1LiteralInitializerFallback(opcode, stack, pop);
    case 0x4c: { // PushDuplicate fallback for hand-built records
        const auto value = pop();
        stack.push_back(value);
        stack.push_back(value);
        return Avm1ActionGroupResult::Continue;
    }
    case 0x4d: // StackSwap fallback for hand-built records
        if (stack.size() < 2)
            throw std::runtime_error("AVM1 StackSwap needs two stack values");
        std::iter_swap(stack.end() - 1, stack.end() - 2);
        return Avm1ActionGroupResult::Continue;
    case 0x96:
        return executeAvm1PushValueAction(record, stack, registers,
                                          constantPool);

    default:
        return executeAvm1ValueOperationFallbackGroup(
            record, opcode, currentOffset, stack, pop, randomDraw);
    }
}


Avm1ActionGroupResult executeAvm1TargetLabelFallbackGroup(
    const ActionRecord &record, uint8_t opcode, const QByteArray &payload,
    const std::function<AvmValue()> &pop, bool currentActionIsRoot,
    const AvmObjectPtr &executionTarget, QString &targetPath,
    const std::function<void(const AvmValue &)> &setTargetValue,
    const std::function<void(const QString &)> &setTargetPath,
    const std::function<bool(const AvmValue &, const std::vector<AvmValue> &, bool)> &rootNavigation,
    const std::function<bool(const AvmObjectPtr &, const AvmValue &, bool)> &childNavigation) {
    if (opcode == 0x20) {
        if (!payload.isEmpty())
            return Avm1ActionGroupResult::Fail;
        setTargetValue(pop());
        return Avm1ActionGroupResult::Continue;
    }
    if (opcode == 0x8b) {
        const auto end = payload.indexOf('\0');
        if (end < 0 || end != payload.size() - 1)
            return Avm1ActionGroupResult::Fail;
        const auto path = decodeSwfText(payload.constData(), end, record.swfVersion);
        setTargetPath(path);
        if (qEnvironmentVariableIsSet("NSR_TRACE_INPUT"))
            Logger::global().scoped("avm1.target").debug(
                "SetTarget " + path.toStdString() + " resolved=" +
                targetPath.toStdString() + " character=" +
                std::to_string(executionTarget
                    ? uint16_t(std::clamp(avmNumber(executionTarget->get("characterId")),
                                          0., 65535.))
                    : 0));
        return Avm1ActionGroupResult::Continue;
    }
    if (opcode != 0x8c)
        return Avm1ActionGroupResult::Unhandled;
    const auto labelEnd = payload.indexOf('\0');
    if (labelEnd < 0 || labelEnd != payload.size() - 1)
        return Avm1ActionGroupResult::Fail;
    const auto label = decodeSwfText(payload.constData(), labelEnd, record.swfVersion);
    if (qEnvironmentVariableIsSet("NSR_TRACE_AVM1_TARGET_CONTEXT"))
        Logger::global().scoped("avm1.target").debug(
            "GotoLabel context root=" + std::to_string(currentActionIsRoot) +
            " target=" + targetPath.toStdString() + " label=" + label.toStdString());
    if (currentActionIsRoot && !label.isEmpty()) {
        const auto navigated = rootNavigation(label, {}, false);
        if (qEnvironmentVariableIsSet("NSR_TRACE_INPUT"))
            Logger::global().scoped("avm1.timeline").debug(
                "root GotoLabel " + label.toStdString() +
                (navigated ? " applied" : " unresolved"));
    } else if (!currentActionIsRoot && executionTarget && !label.isEmpty()) {
        if (!childNavigation(executionTarget, label, false))
            Logger::global().scoped("avm1.timeline").debug(
                "unresolved child-target GotoLabel " + label.toStdString() + " on " +
                targetPath.toStdString());
    }
    return Avm1ActionGroupResult::Continue;
}

Avm1ActionGroupResult executeAvm1FrameNavigationFallbackGroup(
    uint8_t opcode, const QByteArray &payload,
    const std::function<AvmValue()> &pop, bool currentActionIsRoot,
    const QString &targetPath, const AvmObjectPtr &executionTarget,
    const std::function<bool(const AvmValue &, const std::vector<AvmValue> &, bool)> &rootNavigation,
    const std::function<bool(const AvmObjectPtr &, const AvmValue &, bool)> &childNavigation) {
    if (opcode == 0x81) {
        if (payload.size() != 2)
            return Avm1ActionGroupResult::Fail;
        const auto frame = uint16_t(uint8_t(payload[0])) |
                           (uint16_t(uint8_t(payload[1])) << 8);
        if (currentActionIsRoot) {
            if (!rootNavigation(double(frame + 1), {}, false))
                Logger::global().scoped("avm1.timeline").debug(
                    "ignored unresolved root GotoFrame target " + std::to_string(frame));
        } else if (executionTarget) {
            childNavigation(executionTarget, double(frame + 1), false);
        }
        return Avm1ActionGroupResult::Continue;
    }
    if (opcode != 0x9f)
        return Avm1ActionGroupResult::Unhandled;
    if (payload.size() != 1 && payload.size() != 3)
        return Avm1ActionGroupResult::Fail;
    const auto flags = uint8_t(payload[0]);
    if (flags & ~uint8_t(3))
        return Avm1ActionGroupResult::Fail;
    uint16_t sceneOffset = 0;
    if (flags & 2) {
        if (payload.size() != 3)
            return Avm1ActionGroupResult::Fail;
        sceneOffset = uint16_t(uint8_t(payload[1])) |
                      (uint16_t(uint8_t(payload[2])) << 8);
    } else if (payload.size() != 1) {
        return Avm1ActionGroupResult::Fail;
    }
    const auto frame = pop();
    if (targetPath.isEmpty() || targetPath == QStringLiteral("_root")) {
        const auto number = int64_t(std::trunc(avmNumber(frame)));
        if (number > 0 && currentActionIsRoot)
            rootNavigation(double(number + sceneOffset), {}, flags & 1);
    } else {
        Logger::global().scoped("avm1.timeline").debug(
            "ignored target-frame navigation on " + targetPath.toStdString());
    }
    return Avm1ActionGroupResult::Continue;
}

Avm1ActionGroupResult executeAvm1DragActionGroup(
    uint8_t opcode, const QByteArray &payload, std::vector<AvmValue> &stack,
    const std::function<AvmValue()> &pop, const AvmObjectPtr &executionTarget,
    bool hasPointerStagePosition, const QPointF &pointerStagePosition,
    AvmObjectPtr &draggedObject, QPointF &dragOffset, bool &dragConstrained,
    QRectF &dragBounds,
    const std::function<AvmObjectPtr(const AvmValue &, const AvmObjectPtr &)> &resolveTarget,
    const std::function<void()> &updateDraggedObject) {
    switch (opcode) {
    case 0x27: { // startDrag
        if (!payload.isEmpty() || stack.size() < 3)
            return Avm1ActionGroupResult::Fail;
        const auto targetValue = pop();
        const bool lockCenter = avmNumber(pop()) == 1.;
        const bool constrain = avmNumber(pop()) == 1.;
        double xMin = 0., xMax = 0., yMin = 0., yMax = 0.;
        if (constrain) {
            if (stack.size() < 4)
                return Avm1ActionGroupResult::Fail;
            yMax = avmNumber(pop());
            xMax = avmNumber(pop());
            yMin = avmNumber(pop());
            xMin = avmNumber(pop());
        }
        const auto target = resolveTarget(targetValue, executionTarget);
        if (target && hasPointerStagePosition) {
            draggedObject = target;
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
        return Avm1ActionGroupResult::Continue;
    }
    case 0x28: // endDrag
        if (!payload.isEmpty())
            return Avm1ActionGroupResult::Fail;
        updateDraggedObject();
        draggedObject.reset();
        dragConstrained = false;
        return Avm1ActionGroupResult::Continue;
    default:
        return Avm1ActionGroupResult::Unhandled;
    }
}

Avm1ActionGroupResult executeAvm1DeleteVariableActionGroup(
    uint8_t opcode, std::vector<AvmValue> &stack,
    const std::function<AvmValue()> &pop, QHash<QString, AvmValue> &globals,
    std::vector<QHash<QString, AvmValue>> &localScopes,
    std::vector<AvmObjectPtr> &withScopes,
    const AvmObjectPtr &executionTarget, const AvmObjectPtr &root) {
    if (opcode != 0x3b)
        return Avm1ActionGroupResult::Unhandled;
    // Ruffle's AVM1 stack returns undefined on underflow. Some real SWF3 button
    // records end with Delete2 and have no stack operand.
    const auto name = avmString(stack.empty() ? AvmValue(std::monostate{}) : pop());
    bool removed = false;
    for (auto it = withScopes.rbegin(); it != withScopes.rend(); ++it) {
        if (*it && (*it)->contains(name)) {
            (*it)->remove(name);
            removed = true;
            break;
        }
    }
    if (!removed) {
        for (auto it = localScopes.rbegin(); it != localScopes.rend(); ++it) {
            if (it->remove(name) > 0) {
                removed = true;
                break;
            }
        }
    }
    if (!removed && executionTarget && executionTarget->contains(name)) {
        executionTarget->remove(name);
        removed = true;
    }
    if (globals.remove(name) > 0) {
        if (root)
            root->remove(name);
        removed = true;
    }
    stack.emplace_back(removed);
    return Avm1ActionGroupResult::Continue;
}

Avm1ActionGroupResult executeAvm1MemberActionGroup(
    uint8_t opcode, std::vector<AvmValue> &stack,
    const std::function<AvmValue()> &pop,
    const std::function<AvmValue(const AvmObjectPtr &, const QString &)> &getMember,
    const std::function<void(const AvmObjectPtr &, const QString &, const AvmValue &)> &setMember) {
    switch (opcode) {
    case 0x4e: { // getMember
        const auto name = avmString(pop());
        const auto object = pop();
        if (const auto instance = std::get_if<AvmObjectPtr>(&object); instance && *instance)
            stack.push_back(getMember(*instance, name));
        else
            stack.push_back(std::monostate{});
        return Avm1ActionGroupResult::Continue;
    }
    case 0x4f: { // setMember
        const auto value = pop();
        const auto name = avmString(pop());
        const auto object = pop();
        if (const auto instance = std::get_if<AvmObjectPtr>(&object); instance && *instance)
            setMember(*instance, name, value);
        return Avm1ActionGroupResult::Continue;
    }
    default:
        return Avm1ActionGroupResult::Unhandled;
    }
}

Avm1ActionGroupResult executeAvm1VariableActionGroup(
    uint8_t opcode, std::vector<AvmValue> &stack,
    const std::function<AvmValue()> &pop,
    const std::function<AvmValue(const QString &)> &readVariable,
    const std::function<void(const QString &, const AvmValue &)> &storeVariable) {
    switch (opcode) {
    case 0x1c: { // getVariable
        const auto name = avmString(pop());
        stack.push_back(readVariable(name));
        return Avm1ActionGroupResult::Continue;
    }
    case 0x1d: { // setVariable
        const auto value = pop();
        const auto name = avmString(pop());
        storeVariable(name, value);
        return Avm1ActionGroupResult::Continue;
    }
    default:
        return Avm1ActionGroupResult::Unhandled;
    }
}

Avm1ActionGroupResult executeAvm1StorageActionGroup(
    const ActionRecord &record, uint8_t opcode,
    const std::vector<AvmValue> &stack, std::vector<AvmValue> &registers,
    std::vector<AvmValue> &constantPool) {
    const auto &payload = record.payload;
    switch (opcode) {
    case 0x87: // storeRegister: retain the value on the stack per AVM1
        if (payload.size() != 1 || stack.empty() ||
            uint8_t(payload[0]) >= registers.size())
            return Avm1ActionGroupResult::Fail;
        registers[uint8_t(payload[0])] = stack.back();
        return Avm1ActionGroupResult::Continue;
    case 0x88: { // constantPool
        if (payload.size() < 2)
            return Avm1ActionGroupResult::Fail;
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
                    return Avm1ActionGroupResult::Fail;
                nextPool.push_back(AvmValue(decodeSwfText(payload.constData() + pos,
                                                          end - pos, record.swfVersion)));
                pos = end + 1;
            }
            if (pos != payload.size())
                return Avm1ActionGroupResult::Fail;
        }
        constantPool = std::move(nextPool);
        return Avm1ActionGroupResult::Continue;
    }
    default:
        return Avm1ActionGroupResult::Unhandled;
    }
}

Avm1ActionGroupResult executeAvm1AudioTraceRuntimeGroup(
    const VmInstruction &instruction,
    const std::function<AvmValue()> &pop,
    std::vector<SoundEvent> &timelineSoundEvents) {
    switch (instruction.opcode) {
    case VmOpcode::AudioOperation:
        if (instruction.sourceOpcode != 0x09)
            return Avm1ActionGroupResult::Unhandled;
        {
            SoundEvent event;
            event.action = QStringLiteral("stopAll");
            timelineSoundEvents.push_back(std::move(event));
        }
        return Avm1ActionGroupResult::Continue;
    case VmOpcode::TraceOperation:
        Logger::global().scoped("avm1.trace").info(
            avmString(pop()).toStdString());
        return Avm1ActionGroupResult::Continue;
    default:
        return Avm1ActionGroupResult::Unhandled;
    }
}

Avm1ActionGroupResult executeAvm1HitTestMethod(
    const AvmValue &receiver, const std::vector<AvmValue> &arguments,
    std::vector<AvmValue> &stack) {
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
            // MovieClip.hitTest returns false when its target argument
            // does not resolve to a display object.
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
    return Avm1ActionGroupResult::Continue;
}

Avm1ActionGroupResult executeAvm1RandomClockRuntimeGroup(
    const VmInstruction &instruction, std::vector<AvmValue> &stack,
    const std::function<AvmValue()> &pop,
    const std::function<uint32_t()> &randomDraw,
    const std::function<uint32_t()> &readClockMilliseconds) {
    if (instruction.opcode == VmOpcode::RandomNumberOperation) {
        const bool executed = avm1vm::executeRandomNumberOperation(
            instruction, stack, pop, [&](double number) {
                return avm1RandomNumberFromMaximum(number, randomDraw);
            });
        return executed ? Avm1ActionGroupResult::Continue
                        : Avm1ActionGroupResult::Fail;
    }
    if (instruction.opcode == VmOpcode::ReadClock) {
        const bool executed = executeVmReadClock(instruction, stack, [&] {
            return AvmValue(double(uint32_t(readClockMilliseconds())));
        });
        return executed ? Avm1ActionGroupResult::Continue
                        : Avm1ActionGroupResult::Fail;
    }
    return Avm1ActionGroupResult::Unhandled;
}

bool executeAvm1LiteralInitializerRuntimeGroup(
    const VmInstruction &instruction, std::vector<AvmValue> &stack,
    const std::function<AvmValue()> &pop) {
    return avm1vm::executeLiteralInitializer(
        instruction, stack, pop,
        [](AvmValue countValue) -> std::optional<uint32_t> {
            const auto value = avmNumber(countValue);
            if (!std::isfinite(value) || value < 0. || value > 4096.)
                return std::nullopt;
            return uint32_t(std::trunc(value));
        },
        [] {
            throw std::runtime_error("AVM1 literal initializer stack underflow");
        },
        [](const VmInstruction &) { return std::make_shared<AvmObject>(); },
        [](const AvmObjectPtr &object, uint32_t index, AvmValue value) {
            object->set(QString::number(index), std::move(value));
        },
        [](const AvmObjectPtr &object, uint32_t, AvmValue name, AvmValue value) {
            object->set(avmString(name), std::move(value));
        },
        [](AvmObjectPtr object, uint32_t count, bool isArray) {
            if (isArray)
                object->set(QStringLiteral("length"), double(count));
            return AvmValue(std::move(object));
        });
}

} // namespace nsr::avm1_action_helpers

namespace nsr {

VmExecutionResult Session::executeAvm1VmInstruction(
    const VmInstruction &instruction, const ActionRecord &record,
    const QByteArray &payload, uint8_t opcode, uint32_t currentOffset,
    const AvmObjectPtr &baseExecutionTarget,
    const QVector<ActionRecord> &records, qsizetype &index,
    std::vector<AvmValue> &stack, std::vector<AvmValue> &registers,
    std::vector<AvmValue> &constantPool) {
    const auto currentOpcode = opcode;
    const auto pop = [this, &stack, opcode, currentOffset]() {
        return avm1_action_helpers::popAvm1StackValue(
            stack, opcode, currentOffset, movie.get());
    };
    const auto branch = [&records, &index](const ActionRecord &action) {
        return avm1_action_helpers::applyAvm1ActionBranch(records, index, action);
    };
    return executeVmInstruction(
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
            [&](const VmInstruction &runtimeInstruction) {
                return executeAvm1VmRuntimeOperation(
                    runtimeInstruction, payload, currentOffset,
                    baseExecutionTarget, stack, registers, constantPool, pop);
            });

}

bool Session::executeAvm1VmRuntimeOperation(
    const VmInstruction &instruction, const QByteArray &payload,
    uint32_t currentOffset, const AvmObjectPtr &baseExecutionTarget,
    std::vector<AvmValue> &stack, std::vector<AvmValue> &registers,
    std::vector<AvmValue> &constantPool,
    const std::function<AvmValue()> &pop) {
    const auto rootNavigation = [this](const AvmValue &frameValue,
                                       const std::vector<AvmValue> &arguments,
                                       bool play) {
        return navigateAvm1Root(frameValue, arguments, play);
    };
    const auto childNavigation = [this, &baseExecutionTarget](
                                    const AvmObjectPtr &target,
                                    const AvmValue &frameValue, bool play) {
        return navigateAvm1Child(target, frameValue, play,
                                 baseExecutionTarget);
    };
    const auto findAvm1TargetSession = [this](const AvmObjectPtr &object) {
        return this->findAvm1TargetSession(object);
    };
    const auto currentAvm1Target = [this] { return this->currentAvm1Target(); };
    const auto setAvm1Target = [this, &baseExecutionTarget](
                                   const AvmValue &target) {
        setAvm1ActionTarget(target, baseExecutionTarget);
    };
    switch (instruction.opcode) {
    case VmOpcode::AudioOperation:
    case VmOpcode::TraceOperation: {
        const auto result =
            avm1_action_helpers::executeAvm1AudioTraceRuntimeGroup(
                instruction, pop, timelineSoundEvents);
        return result == avm1_action_helpers::Avm1ActionGroupResult::Continue;
    }
    case VmOpcode::RandomNumberOperation:
    case VmOpcode::ReadClock: {
        const auto result =
            avm1_action_helpers::executeAvm1RandomClockRuntimeGroup(
                instruction, stack, pop,
                [this] { return avm1RandomDraw(); },
                [this] { return avm1ReadClockMilliseconds(); });
        return result == avm1_action_helpers::Avm1ActionGroupResult::Continue;
    }
    case VmOpcode::WaitForFrame:
    case VmOpcode::WaitForFrame2:
        return executeAvm1WaitForFrameRuntimeGroup(
            instruction, payload, pop);
    case VmOpcode::OfflineRequest:
        return executeAvm1OfflineRequestRuntimeGroup(
            instruction, payload, pop);
    case VmOpcode::NavigationOperation:
        return executeAvm1NavigationRuntimeGroup(
            instruction, payload, pop,
            [&](const AvmValue &target) { setAvm1Target(target); },
            currentAvm1Target, rootNavigation, childNavigation);
    case VmOpcode::TimelineOperation:
        return executeAvm1TimelineRuntimeGroup(
            instruction, tick, currentAvm1Target,
            findAvm1TargetSession, rootNavigation, childNavigation);
    case VmOpcode::StoreRegister:
        return avm1vm::executeRegisterOperation(
            instruction, stack, registers);
    case VmOpcode::LoadConstantPool:
        return avm1vm::executeConstantPoolOperation(
            instruction, constantPool);
    case VmOpcode::LoadVariable:
    case VmOpcode::StoreVariable:
    case VmOpcode::DefineVariable:
    case VmOpcode::DefineVariableIfAbsent:
    case VmOpcode::EnumerateVariable:
    case VmOpcode::EnumerateValue:
        return executeAvm1VmVariableOperation(
            instruction, stack, pop, currentOffset);
    case VmOpcode::GetMember:
    case VmOpcode::SetMember:
    case VmOpcode::ReadDisplayProperty:
    case VmOpcode::WriteDisplayProperty:
        return executeAvm1VmObjectOperation(
            instruction, stack, pop, currentOffset);
    case VmOpcode::InitArray:
    case VmOpcode::InitObject:
        return avm1_action_helpers::
            executeAvm1LiteralInitializerRuntimeGroup(
                instruction, stack, pop);
    default:
        return false;
    }
}

bool Session::executeAvm1VmVariableOperation(
    const VmInstruction &instruction, std::vector<AvmValue> &stack,
    const std::function<AvmValue()> &pop, uint32_t currentOffset) {
    const auto storeVariable = [this](const QString &name,
                                      const AvmValue &value) {
        storeAvm1Variable(name, value);
    };
    const auto readVariable = [this](const QString &name) {
        return readAvm1Variable(name);
    };
    const auto traceCollisionVariable = [](const QString &name) {
        return avm1_action_helpers::shouldTraceAvm1CollisionVariable(name);
    };
    const auto traceLevelVariable = [this, currentOffset](const QString &name) {
        return avm1_action_helpers::shouldTraceAvm1LevelVariable(
            name, avm1CurrentActionIsRoot, currentOffset);
    };
    const auto traceVarMatch = [](const QString &name) {
        return avm1_action_helpers::matchesAvm1TraceVariable(name);
    };
    switch (instruction.opcode) {
    case VmOpcode::LoadVariable:
    case VmOpcode::StoreVariable:
        return executeAvm1VariableRuntimeGroup(
            instruction, stack, pop, currentOffset,
            readVariable, storeVariable, traceCollisionVariable,
            traceLevelVariable, traceVarMatch);
    case VmOpcode::DefineVariable:
    case VmOpcode::DefineVariableIfAbsent:
        return executeAvm1VariableDefinitionRuntimeGroup(
            instruction, pop, storeVariable);
    case VmOpcode::EnumerateVariable:
    case VmOpcode::EnumerateValue:
        return executeAvm1EnumerationRuntimeGroup(
            instruction, stack, pop, readVariable);
    default:
        return false;
    }
}

bool Session::executeAvm1VmObjectOperation(
    const VmInstruction &instruction, std::vector<AvmValue> &stack,
    const std::function<AvmValue()> &pop, uint32_t currentOffset) {
    const auto resolveTarget = [this](const AvmValue &target,
                                      const AvmObjectPtr &contextTarget) {
        return resolveAvm1TargetObject(target, contextTarget);
    };
    const auto getDisplayProperty = [this](const AvmObjectPtr &object,
                                           int propertyIndex) {
        return getAvm1DisplayProperty(object, propertyIndex);
    };
    const auto getMember = [this](const AvmObjectPtr &object,
                                  const QString &name) {
        return getAvm1Member(object, name);
    };
    const auto setMember = [this](const AvmObjectPtr &object,
                                  const QString &name,
                                  const AvmValue &value) {
        setAvm1Member(object, name, value);
    };
    switch (instruction.opcode) {
    case VmOpcode::GetMember:
    case VmOpcode::SetMember:
        return executeAvm1MemberRuntimeGroup(
            instruction, stack, pop, currentOffset, getMember, setMember);
    case VmOpcode::ReadDisplayProperty:
    case VmOpcode::WriteDisplayProperty:
        return executeAvm1DisplayPropertyRuntimeGroup(
            instruction, stack, pop, currentOffset, resolveTarget,
            getDisplayProperty);
    default:
        return false;
    }
}


Session *Session::findLoadedAvm1LevelSession(int levelId) {
    Session *host = this;
    while (host->avm1ParentSession)
        host = host->avm1ParentSession;
    if (levelId == 0)
        return host;
    const auto level = host->avm1LoadedLevels.constFind(levelId);
    return level != host->avm1LoadedLevels.cend() && level->session
               ? level->session.get()
               : nullptr;
}

Session *Session::findAvm1TargetSession(const AvmObjectPtr &object) {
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
}

AvmObjectPtr Session::currentAvm1Target() {
    static const QRegularExpression levelPath(
        QStringLiteral("^_level([0-9]+)$"),
        QRegularExpression::CaseInsensitiveOption);
    const auto match = levelPath.match(avm1TargetPath);
    if (match.hasMatch()) {
        bool ok = false;
        const auto levelId = match.captured(1).toInt(&ok);
        auto *level = ok ? findLoadedAvm1LevelSession(levelId) : nullptr;
        if (level && level->avm1Root)
            return level->avm1Root;
    }
    return avm1ExecutionTarget;
}

QPair<AvmObjectPtr, QString> Session::resolveAvm1PathVariable(
    const QString &name) {
    // Adobe SWF v19 uses ':' as the target-path/variable separator wherever
    // ActionGetVariable exists. Dotted names remain ordinary globals.
    const auto separator = name.lastIndexOf(QLatin1Char(':'));
    if (separator <= 0 || separator + 1 >= name.size())
        return {};
    const auto targetPath = name.left(separator);
    const auto context = avm1ExecutionTarget ? avm1ExecutionTarget : avm1Root;
    const auto target = resolveAvm1TargetObject(targetPath, context);
    return target ? qMakePair(target, name.mid(separator + 1))
                  : QPair<AvmObjectPtr, QString>{};
}

QPair<Session *, QString> Session::resolveAvm1RootVariable(
    const QString &name) {
    if (name.startsWith(QStringLiteral("/:")))
        return {this, name.mid(2)};
    static const QString levelZeroPrefix = QStringLiteral("_level0/:");
    if (name.startsWith(levelZeroPrefix, Qt::CaseInsensitive))
        return {avm1ParentSession ? avm1ParentSession : this,
                name.mid(levelZeroPrefix.size())};
    return {nullptr, {}};
}

void Session::storeAvm1Variable(const QString &name, const AvmValue &value) {
    const auto [rootSession, rootProperty] = resolveAvm1RootVariable(name);
    if (rootSession && rootSession->avm1Root) {
        rootSession->avm1Root->set(rootProperty, value);
        rootSession->avm1Globals.insert(rootProperty, value);
        return;
    }
    const auto [pathTarget, pathProperty] = resolveAvm1PathVariable(name);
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
}

AvmValue Session::readAvm1Variable(const QString &name) {
    const auto [rootSession, rootProperty] = resolveAvm1RootVariable(name);
    if (rootSession && rootSession->avm1Root)
        return rootSession->avm1Root->get(rootProperty);
    const auto [pathTarget, pathProperty] = resolveAvm1PathVariable(name);
    if (pathTarget)
        return pathTarget->get(pathProperty);
    for (auto it = avm1WithScopes.rbegin(); it != avm1WithScopes.rend(); ++it)
        if (*it && (*it)->contains(name))
            return (*it)->get(name);
    for (auto it = avm1LocalScopes.rbegin(); it != avm1LocalScopes.rend(); ++it)
        if (it->contains(name))
            return it->value(name);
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
}

void Session::setAvm1ActionTarget(const AvmValue &target,
                                  const AvmObjectPtr &baseExecutionTarget) {
    if (std::holds_alternative<std::monostate>(target)) {
        if (movie && movie->swf.version <= 6) {
            avm1ExecutionTarget = baseExecutionTarget;
            avm1TargetPath = avm1ExecutionTarget
                                 ? avmString(avm1ExecutionTarget->get("__timelineTargetPath"))
                                 : QString();
        } else {
            avm1ExecutionTarget.reset();
            avm1TargetPath.clear();
        }
    } else {
        const auto path = avmString(target).trimmed();
        // SetTarget paths in one DoAction use its original timeline as their base.
        const auto resolved = path.isEmpty()
                                  ? baseExecutionTarget
                                  : resolveAvm1TargetObject(target, baseExecutionTarget);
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
            "SetTarget context base=" + describe(baseExecutionTarget) +
            " selected=" + describe(avm1ExecutionTarget) +
            " targetType=" + std::to_string(target.index()));
    }
}

AvmValue Session::getAvm1DisplayProperty(const AvmObjectPtr &object, int index) {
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
    if (index <= 3 || index == 10)
        return getAvm1DisplayTransformProperty(object, index);
    if (index == 4 || index == 5 || index == 8 || index == 9 ||
        index == 11 || index == 12)
        return getAvm1DisplayTimelineProperty(object, index);
    return getAvm1DisplayMetadataProperty(object, index);
}

namespace {

AvmValue avm1DisplayMember(const AvmObjectPtr &object, const QString &name,
                           const AvmValue &fallback) {
    return object->contains(name) ? object->get(name) : fallback;
}

} // namespace

AvmValue Session::getAvm1DisplayTransformProperty(
    const AvmObjectPtr &object, int index) {
    switch (index) {
    case 0: return avm1DisplayMember(object, QStringLiteral("x"), 0.);
    case 1: return avm1DisplayMember(object, QStringLiteral("y"), 0.);
    case 2:
        return std::abs(avmNumber(avm1DisplayMember(
                   object, QStringLiteral("scaleX"), 1.))) * 100.;
    case 3:
        return std::abs(avmNumber(avm1DisplayMember(
                   object, QStringLiteral("scaleY"), 1.))) * 100.;
    case 10:
        return avm1DisplayMember(object, QStringLiteral("rotation"), 0.);
    default: return AvmValue(std::monostate{});
    }
}

AvmValue Session::getAvm1DisplayDimensionProperty(
    const AvmObjectPtr &object, int index) {
    QRectF bounds;
    if (movie && object->contains("__timelineOwner")) {
        const auto characterId = avmNumber(object->get("characterId"));
        const auto currentFrame = avmNumber(avm1DisplayMember(
            object, QStringLiteral("currentFrame"), 1.));
        if (std::isfinite(characterId) && characterId > 0. &&
            std::isfinite(currentFrame) && currentFrame >= 1.) {
            bounds = movie->characterBounds(
                uint16_t(std::clamp(characterId, 1., 65535.)),
                uint64_t(std::clamp(currentFrame - 1., 0.,
                                    double(UINT32_MAX))));
        }
    }
    if (!bounds.isEmpty()) {
        const auto scaleX = avmNumber(avm1DisplayMember(
            object, QStringLiteral("scaleX"), 1.));
        const auto scaleY = avmNumber(avm1DisplayMember(
            object, QStringLiteral("scaleY"), 1.));
        const auto rotation = avmNumber(avm1DisplayMember(
            object, QStringLiteral("rotation"), 0.));
        QTransform transform;
        transform.rotate(rotation);
        transform.scale(scaleX, scaleY);
        const auto displayedBounds = transform.mapRect(bounds);
        return index == 8 ? displayedBounds.width()
                          : displayedBounds.height();
    }
    return avm1DisplayMember(
        object, index == 8 ? QStringLiteral("width")
                           : QStringLiteral("height"),
        0.);
}

AvmValue Session::getAvm1DisplayTimelineProperty(
    const AvmObjectPtr &object, int index) {
    const auto rootTarget = object == avm1Root;
    switch (index) {
    case 4:
        return rootTarget
                   ? avm1DisplayMember(object, QStringLiteral("currentFrame"),
                                       double(tick + 1))
                   : avm1DisplayMember(object, QStringLiteral("currentFrame"),
                                       1.);
    case 5:
        return rootTarget && movie
                   ? AvmValue(double(movie->timeline.frames.size()))
                   : avm1DisplayMember(object, QStringLiteral("totalFrames"),
                                       1.);
    case 8:
    case 9:
        return getAvm1DisplayDimensionProperty(object, index);
    case 11:
        return avm1DisplayMember(object, QStringLiteral("target"),
                                 QStringLiteral("_root"));
    case 12:
        return rootTarget && movie
                   ? AvmValue(double(movie->timeline.frames.size()))
                   : avm1DisplayMember(object, QStringLiteral("framesLoaded"),
                                       1.);
    default: return AvmValue(std::monostate{});
    }
}

AvmValue Session::getAvm1DisplayMetadataProperty(
    const AvmObjectPtr &object, int index) {
    switch (index) {
    case 6:
        return avmNumber(avm1DisplayMember(
                   object, QStringLiteral("alpha"), 1.)) * 100.;
    case 7:
        return avm1DisplayMember(object, QStringLiteral("visible"), true);
    case 13:
        return avm1DisplayMember(object, QStringLiteral("name"), QString{});
    case 14:
        return avm1DisplayMember(object, QStringLiteral("dropTarget"),
                                 QString{});
    case 15: return movie ? AvmValue(movie->path) : AvmValue(QString{});
    case 16:
        return avm1DisplayMember(object, QStringLiteral("highQuality"), true);
    case 17:
        return avm1DisplayMember(object, QStringLiteral("focusRect"), true);
    case 18:
        return avm1DisplayMember(object, QStringLiteral("soundBufferTime"),
                                 5.);
    case 19:
        return avm1DisplayMember(object, QStringLiteral("quality"),
                                 QStringLiteral("HIGH"));
    case 20:
        return avm1DisplayMember(object, QStringLiteral("mouseX"), 0.);
    case 21:
        return avm1DisplayMember(object, QStringLiteral("mouseY"), 0.);
    default: return AvmValue(std::monostate{});
    }
}

namespace {

QString applyAvm1DisplayPropertyValue(
    const AvmObjectPtr &object, int index, const AvmValue &value) {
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
    return transform;
}

} // namespace

void Session::setAvm1DisplayProperty(
    const AvmValue &target, const AvmValue &indexValue,
    const AvmValue &value, const AvmObjectPtr &object,
    double propertyIndex) {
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
    const auto transform = applyAvm1DisplayPropertyValue(
        object, index, value);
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
}

AvmValue Session::getAvm1Member(const AvmObjectPtr &object,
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
}

void Session::setAvm1Member(const AvmObjectPtr &object, const QString &name,
                            const AvmValue &value) {
    if (!object)
        return;
    const auto lower = name.toLower();
    QString transform;
    if (lower == "_x") {
        object->set("x", avmNumber(value));
        transform = QStringLiteral("x");
    } else if (lower == "_y") {
        object->set("y", avmNumber(value));
        transform = QStringLiteral("y");
    } else if (lower == "_xscale") {
        object->set("scaleX", avmNumber(value) / 100.);
        transform = QStringLiteral("scaleX");
    } else if (lower == "_yscale") {
        object->set("scaleY", avmNumber(value) / 100.);
        transform = QStringLiteral("scaleY");
    } else if (lower == "_alpha") {
        object->set("alpha", avmNumber(value) / 100.);
    } else if (lower == "_visible") {
        if (const auto visible = avm1VisibleFlag(value))
            object->set("visible", *visible);
    } else if (lower == "_rotation") {
        object->set("rotation", avmNumber(value));
        transform = QStringLiteral("rotation");
    } else if (lower == "_width") {
        object->set("width", avmNumber(value));
    } else if (lower == "_height") {
        object->set("height", avmNumber(value));
    } else {
        object->set(name, value);
    }
    if (!transform.isEmpty())
        syncDisplayMatrixCache(object, transform);
}

std::shared_ptr<const Avm1Program> Session::resolveAvm1ActionProgram(
    const QByteArray &source, uint8_t version) {
    if (movie)
        return movie->avm1Program(source, version);
    auto program = std::make_shared<Avm1Program>();
    program->sourceBytes = source;
    program->swfVersion = version ? version : uint8_t(3);
    program->instructions = Movie::decodeActionRecords(source, program->swfVersion);
    return program;
}

avm1_action_helpers::Avm1ActionGroupResult Session::executeAvm1HostFallbackGroup(
    const ActionRecord &record, const QByteArray &payload,
    const std::function<AvmValue()> &pop,
    const std::function<bool(const ActionRecord &)> &branch) {
    using avm1_action_helpers::Avm1ActionGroupResult;
    switch (record.opcode) {
    case 0x01: // reserved/no-op action emitted by some button records
        return Avm1ActionGroupResult::Continue;
    case 0x08: // ToggleQuality has no effect in the fixed-quality renderer
        if (record.schemaDefined &&
            record.disposition != Avm1ActionDisposition::IgnoreAndContinue)
            return Avm1ActionGroupResult::Fail;
        return payload.isEmpty() ? Avm1ActionGroupResult::Continue
                                 : Avm1ActionGroupResult::Fail;
    case 0x09: // stopSounds
        {
            SoundEvent event;
            event.action = QStringLiteral("stopAll");
            timelineSoundEvents.push_back(std::move(event));
        }
        return Avm1ActionGroupResult::Continue;
    case 0x89: // strictMode: the bounded runtime does not apply its flag
        if (payload.size() != 1 ||
            (record.schemaDefined &&
             record.disposition != Avm1ActionDisposition::IgnoreAndContinue))
            return Avm1ActionGroupResult::Fail;
        Logger::global().scoped("avm1").debug(
            "ignored StrictMode flag " + std::to_string(uint8_t(payload[0])));
        return Avm1ActionGroupResult::Continue;
    case 0x83:
        return executeAvm1GetUrlFallback(record, payload);
    case 0x9d: // ActionIf fallback for hand-built records
        if (payload.size() != 2)
            return Avm1ActionGroupResult::Fail;
        if (avm1ConditionTruthy(pop(), record.swfVersion))
            return branch(record) ? Avm1ActionGroupResult::Branch
                                  : Avm1ActionGroupResult::Fail;
        return Avm1ActionGroupResult::Continue;
    case 0x99: // ActionJump fallback for hand-built records
        return branch(record) ? Avm1ActionGroupResult::Branch
                              : Avm1ActionGroupResult::Fail;
    default:
        return Avm1ActionGroupResult::Unhandled;
    }
}

avm1_action_helpers::Avm1ActionGroupResult Session::executeAvm1GetUrlFallback(
    const ActionRecord &record, const QByteArray &payload) {
    using avm1_action_helpers::Avm1ActionGroupResult;
    const auto urlEnd = payload.indexOf('\0');
    const auto targetEnd = urlEnd >= 0 ? payload.indexOf('\0', urlEnd + 1) : -1;
    if (urlEnd < 0 || targetEnd != payload.size() - 1)
        return Avm1ActionGroupResult::Fail;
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
        return Avm1ActionGroupResult::Continue;
    }
    Logger::global().scoped("avm1").debug(
        "ignored offline GetURL url=\"" + url.toStdString() +
        "\" target=\"" + target.toStdString() + "\"");
    return Avm1ActionGroupResult::Continue;
}

avm1_action_helpers::Avm1ActionGroupResult Session::executeAvm1WaitForFrameFallbackGroup(
    uint8_t opcode, const QByteArray &payload, const QVector<ActionRecord> &records,
    qsizetype &index) {
    using avm1_action_helpers::Avm1ActionGroupResult;
    switch (opcode) {
    case 0x8a: { // waitForFrame: skip following records only if the frame is not loaded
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
            return Avm1ActionGroupResult::Fail;
        const auto want = uint16_t(uint8_t(payload[0]));
        const auto loadedFrames = movie ? movie->timeline.frames.size() : size_t(0);
        // Diagnostic only: publish the reference's own decision for this wait, whose operand layout the
        // spec fixes as UI16 exprIndex then UI8 skip count (docs/swf-spec-19.txt:1832-1838, read by
        // ../RuffleTrace swf/src/avm1/read.rs:396-401) and whose test is frames_loaded >= min(exprIndex,
        // header_frames) with exprIndex 1-based (core/src/avm1/activation.rs:2381-2399). Emulation below
        // keeps today's rule; the keys let the duel compare the two engines' decisions side by side.
        if (payload.size() >= 3) {
            const auto exprIndex = uint16_t(uint8_t(payload[0]) | (uint16_t(uint8_t(payload[1])) << 8));
            recordAvm1WaitForFrameObservation(exprIndex,
                                              uint16_t(uint8_t(payload[2])));
        }
        if (size_t(want) + 1 > loadedFrames) {
            // Frame not loaded yet: skip the action records this wait covers, then continue.
            const auto skip = payload.size() > 1 ? uint16_t(uint8_t(payload[1])) : uint16_t(0);
            for (uint16_t item = 0; item < skip; ++item) {
                if (index + 1 >= records.size())
                    break;
                ++index;
            }
        }
        return Avm1ActionGroupResult::Continue;
    }
    default:
        return Avm1ActionGroupResult::Unhandled;
    }
}

void Session::recordAvm1WaitForFrameObservation(
    uint16_t expressionIndex, uint16_t skippedCount) {
    const auto headerFrames = movie ? uint16_t(movie->swf.frames) : uint16_t(0);
    const auto loadedFrames = movie ? movie->timeline.frames.size() : size_t(0);
    const auto referenceSatisfied = expressionIndex <= 16000 &&
        loadedFrames >= std::min<uint16_t>(expressionIndex, headerFrames);
    avm1WaitRan = true;
    avm1WaitSatisfied = referenceSatisfied;
    avm1WaitFrameArg = expressionIndex;
    avm1WaitFramesLoaded = loadedFrames;
    avm1WaitHeaderFrames = headerFrames;
    avm1WaitSkipped = referenceSatisfied ? 0 : skippedCount;
}

bool Session::executeAvm1DisplayPropertyRuntimeGroup(
    const VmInstruction &instruction, std::vector<AvmValue> &stack,
    const std::function<AvmValue()> &pop, uint32_t currentOffset,
    const std::function<AvmObjectPtr(const AvmValue &, const AvmObjectPtr &)> &resolveTarget,
    const std::function<AvmValue(const AvmObjectPtr &, int)> &getProperty) {
    if (instruction.source != VmSource::Avm1)
        return false;
    return executeVmDisplayPropertyOperation(
        instruction, stack, pop,
        [&](AvmValue target, AvmValue indexValue) {
            const auto propertyIndex = avmNumber(indexValue);
            const auto object = resolveTarget(
                target, avm1ExecutionTarget);
            if (!std::isfinite(propertyIndex) ||
                propertyIndex < 0. || propertyIndex >= 22.)
                return AvmValue(std::monostate{});
            const auto index = int(std::trunc(propertyIndex));
            const auto value = getProperty(object, index);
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
        [&](AvmValue target, AvmValue indexValue, AvmValue value) {
            const auto propertyIndex = avmNumber(indexValue);
            const auto object = resolveTarget(
                target, avm1ExecutionTarget);
            setAvm1DisplayProperty(target, indexValue, value, object,
                                   propertyIndex);
        });

}

bool Session::executeAvm1VariableRuntimeGroup(
    const VmInstruction &instruction, std::vector<AvmValue> &stack,
    const std::function<AvmValue()> &pop, uint32_t currentOffset,
    const std::function<AvmValue(const QString &)> &readVariable,
    const std::function<void(const QString &, const AvmValue &)> &storeVariable,
    const std::function<bool(const QString &)> &traceCollisionVariable,
    const std::function<bool(const QString &)> &traceLevelVariable,
    const std::function<bool(const QString &)> &traceVarMatch) {
    const auto traceVariableAccess = [&](const QString &name,
                                         const AvmValue &value,
                                         const char *operation) {
        const auto targetPath = [&] {
            return avm1ExecutionTarget
                       ? avmString(avm1ExecutionTarget->get(
                                       "__timelineTargetPath"))
                             .toStdString()
                       : std::string("undefined");
        };
        if (traceCollisionVariable(name))
            Logger::global().scoped("avm1.collision.variable").debug(
                "offset=" + std::to_string(currentOffset) + " " + operation +
                "=" + name.toStdString() + " value=" +
                avmString(value).toStdString() + " in=" + targetPath());
        if (traceLevelVariable(name))
            Logger::global().scoped("avm1.level.variable").debug(
                "offset=" + std::to_string(currentOffset) + " " + operation +
                "=" + name.toStdString() + " value=" +
                avmString(value).toStdString());
        if (traceVarMatch(name))
            Logger::global().scoped("avm1.var").debug(
                "offset=" + std::to_string(currentOffset) + " " + operation +
                "=" + name.toStdString() + " value=" +
                avmString(value).toStdString() + " in=" + targetPath());
    };
    return avm1vm::executeVariableOperation(
        instruction, stack, pop,
        [&](const QString &name) {
            const auto value = readVariable(name);
            traceVariableAccess(name, value, "read");
            return value;
        },
        [&](const QString &name, const AvmValue &value) {
            traceVariableAccess(name, value, "write");
            storeVariable(name, value);
        });
}

bool Session::executeAvm1VariableDefinitionRuntimeGroup(
    const VmInstruction &instruction, const std::function<AvmValue()> &pop,
    const std::function<void(const QString &, const AvmValue &)> &storeVariable) {
    return executeVmLocalDefinition(
        instruction, pop,
        [&](AvmValue nameValue, AvmValue value) {
            const auto name = avmString(nameValue);
            if (!avm1LocalScopes.empty())
                avm1LocalScopes.back().insert(name, std::move(value));
            else
                storeVariable(name, value);
        },
        [&](AvmValue nameValue) {
            const auto name = avmString(nameValue);
            if (!avm1LocalScopes.empty()) {
                if (!avm1LocalScopes.back().contains(name))
                    avm1LocalScopes.back().insert(name, std::monostate{});
            } else {
                const auto exists = avm1Globals.contains(name) ||
                                    (avm1Root && avm1Root->contains(name));
                if (!exists)
                    storeVariable(name, std::monostate{});
            }
        });
}

bool Session::executeAvm1EnumerationRuntimeGroup(
    const VmInstruction &instruction, std::vector<AvmValue> &stack,
    const std::function<AvmValue()> &pop,
    const std::function<AvmValue(const QString &)> &readVariable) {
    return executeVmEnumeration(
        instruction, pop,
        [&](AvmValue nameValue) { return readVariable(avmString(nameValue)); },
        [&](AvmValue value) { pushAvm1Enumeration(stack, value); });
}

void Session::pushAvm1Enumeration(std::vector<AvmValue> &stack,
                                  const AvmValue &value) const {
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
        // Keep internal timeline bookkeeping and MovieClip built-ins out of enumeration.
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
        names.erase(std::remove_if(names.begin(), names.end(),
                                   [&](const QString &name) {
                                       return name.startsWith(QStringLiteral("__")) ||
                                              builtInProperties.contains(name.toLower());
                                   }),
                    names.end());
    }
    names.sort(Qt::CaseSensitive);
    for (auto it = names.crbegin(); it != names.crend(); ++it)
        stack.emplace_back(*it);
}

bool Session::executeAvm1MemberRuntimeGroup(
    const VmInstruction &instruction, std::vector<AvmValue> &stack,
    const std::function<AvmValue()> &pop, uint32_t currentOffset,
    const std::function<AvmValue(const AvmObjectPtr &, const QString &)> &getMember,
    const std::function<void(const AvmObjectPtr &, const QString &, const AvmValue &)> &setMember) {
    return avm1vm::executeMemberOperation(
        instruction, stack, pop,
        [&](AvmValue target, const QString &name) {
            if (const auto object = std::get_if<AvmObjectPtr>(&target);
                object && *object) {
                const auto value = getMember(*object, name);
                if (qEnvironmentVariableIsSet("NSR_TRACE_AVM1_LEVEL_PROPERTIES") &&
                    avm1CurrentActionIsRoot && currentOffset < 600)
                    Logger::global().scoped("avm1.level.member").debug(
                        "offset=" + std::to_string(currentOffset) + " object=" +
                        avmString((*object)->get("__timelineTargetPath")).toStdString() +
                        " name=" + name.toStdString() + " value=" +
                        avmString(value).toStdString());
                return value;
            }
            if (qEnvironmentVariableIsSet("NSR_TRACE_AVM1_LEVEL_PROPERTIES") &&
                avm1CurrentActionIsRoot && currentOffset < 600)
                Logger::global().scoped("avm1.level.member").debug(
                    "offset=" + std::to_string(currentOffset) +
                    " object=undefined name=" + name.toStdString() +
                    " value=undefined");
            return AvmValue(std::monostate{});
        },
        [&](AvmValue target, const QString &name, AvmValue value) {
            if (const auto object = std::get_if<AvmObjectPtr>(&target);
                object && *object)
                setMember(*object, name, value);
        });
}

bool Session::executeAvm1OfflineRequestRuntimeGroup(
    const VmInstruction &instruction, const QByteArray &payload,
    const std::function<AvmValue()> &pop) {
    if (instruction.source != VmSource::Avm1 || payload.size() != 1)
        return false;
    return executeVmOfflineRequest(
        instruction, pop,
        [&](const VmInstruction &, AvmValue url, AvmValue target) {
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
}

bool Session::executeAvm1WaitForFrameRuntimeGroup(
    const VmInstruction &instruction, const QByteArray &payload,
    const std::function<AvmValue()> &pop) {
    if (instruction.source != VmSource::Avm1 ||
        payload.size() !=
            (instruction.opcode == VmOpcode::WaitForFrame ? 3 : 1))
        return false;
    return executeVmWaitForFrame(
        instruction, pop,
        [&](const VmInstruction &waitInstruction) {
            if (waitInstruction.opcode == VmOpcode::WaitForFrame) {
                const auto frame = uint16_t(uint8_t(payload[0])) |
                                   (uint16_t(uint8_t(payload[1])) << 8);
                // Diagnostic only: compare the reference's decision for this wait under the same keys
                // used by the instrumented reference (docs/swf-spec-19.txt:1832-1838 defines UI16
                // exprIndex then UI8 skip; ../RuffleTrace core/src/avm1/activation.rs:2381-2399
                // compares frames_loaded >= min(exprIndex, header_frames), with exprIndex 1-based).
                // Emulation is unchanged.
                recordAvm1WaitForFrameObservation(
                    frame, uint16_t(uint8_t(payload[2])));
                // Fix the documented simplification the audit found (docs/OPCODE_AUDIT_NAV.md): the reference
                // does NOT keep going - core/src/avm1/activation.rs:2376-2399 discards the UI8 skip count of
                // following action records from the SAME DoAction stream when frames_loaded < min(exprIndex,
                // header_frames). Hand the count to the action-record loop, which owns the record index.
                avm1PendingWaitSkips = avm1WaitSatisfied
                                       ? uint16_t(0)
                                       : avm1WaitSkipped;
                Logger::global().scoped("avm1").debug(
                    "waitForFrame frame=" + std::to_string(frame) +
                    " satisfied=" + std::to_string(avm1WaitSatisfied ? 1 : 0) +
                    " skipped=" + std::to_string(avm1WaitSkipped));
            } else {
                Logger::global().scoped("avm1").debug(
                    "satisfied offline WaitForFrame2 action");
            }
        });
}

bool Session::navigateAvm1LoadedLevel(
    Session &loaded, int levelId, const QString &levelName,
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

bool Session::enterAvm1LoadedLevelDestination(
    Session &loaded, int levelId, const QString &levelName,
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
        "level navigation " + levelName.toStdString() +
        " frame=" + std::to_string(loaded.tick + 1) +
        (play ? " playing" : " stopped"));
    return entered;
}

bool Session::navigateAvm1LoadedLevelAtCurrentFrame(
    Session &loaded, const AvmObjectPtr &target, bool play) {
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

bool Session::navigateAvm1Child(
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

void Session::reorderAvm1GotoBindEntries(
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

bool Session::navigateAvm1Sprite(
    Session *targetSession, const AvmObjectPtr &target,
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
    return targetSession->enterAvm1SpriteDestination(
        targetSession, *sprite, target, characterId, *destination,
        destinationClamped, reuseBoundFrames, foldFromFrame,
        baseExecutionTarget, play, targetPath);
}

bool Session::enterAvm1SpriteDestination(
    Session *targetSession, const Timeline &sprite,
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
        qEnvironmentVariableIsSet("NSR_TRACE_AVM1_TIMELINE_SCRIPTS"))
        Logger::global().scoped("avm1.timeline").debug(
            "sprite=" + std::to_string(characterId) +
            " key=" + avmString(target->get("__timelineInstanceKey")).toStdString() +
            " frame=" + std::to_string(destination + 1) +
            " scripts=" + std::to_string(destinationScripts.size()));
    // Queue before binding: intermediate-frame children run before the
    // destination entry, while destination-frame children run after it.
    const auto destinationEntryOrder =
        targetSession->queueAvm1SpriteDestinationScripts(
            target, destination, destinationClamped, selfNavigationInline,
            destinationScripts);
    const bool timelineAuthoredSeek = avm1CurrentActionIsRoot ||
        avm1TimelineScriptSource || avm1DeferFrameScriptDrain;
    targetSession->bindAvm1SpriteDestinationFrame(
        target, characterId, destination, reuseBoundFrames, foldFromFrame,
        timelineAuthoredSeek, destinationEntryOrder);
    if (selfNavigationInline)
        targetSession->executeAvm1SpriteDestinationScriptsInline(
            destinationScripts, target);
    --targetSession->avm1NavigationDepth;
    if (qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE"))
        Logger::global().scoped("session.timeline").debug(
            "child navigation to " + targetPath.toStdString() +
            " frame " + std::to_string(destination + 1) +
            (play ? " playing" : " stopped"));
    return true;
}

bool Session::beginAvm1SpriteFrameEntry() {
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

uint64_t Session::queueAvm1SpriteDestinationScripts(
    const AvmObjectPtr &target, uint64_t destination,
    bool destinationClamped, bool selfNavigationInline,
    const QVector<QByteArray> &destinationScripts) {
    if (destinationClamped || selfNavigationInline || destinationScripts.isEmpty())
        return 0;

    DeferredFrameScript deferred;
    deferred.kind = DeferredFrameScript::Kind::Clip;
    deferred.order = ++avm1DeferredFrameScriptOrder;
    deferred.targetSession = this;
    deferred.target = target;
    deferred.frameIndex = uint32_t(destination);
    if (qEnvironmentVariableIsSet("NSR_TRACE_AVM1_ENTRY_QUEUE"))
        Logger::global().scoped("avm1.queue").debug(
            "push order=" + std::to_string(deferred.order) +
            " source=clip-goto key=" +
            avmString(target->get("__timelineInstanceKey")).toStdString() +
            " frame=" + std::to_string(destination + 1));
    avm1DeferredFrameScripts.push_back(deferred);
    return deferred.order;
}

void Session::bindAvm1SpriteDestinationFrame(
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
        if (qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE_BIND_SKIP"))
            Logger::global().scoped("session.timeline").debug(
                "child bind skipped id=" +
                std::to_string(characterId) +
                " to frame " + std::to_string(destination + 1));
    } else {
        refreshBoundTimeline(avm1Clock, false, target, true, false, foldFromFrame);
    }
    avm1GotoBindEntryQueue = previousGotoBindQueue;
    if (destinationEntryOrder)
        reorderAvm1GotoBindEntries(avm1DeferredFrameScripts,
                                   destinationEntryOrder, destination, target);
}

void Session::executeAvm1SpriteDestinationScriptsInline(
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

std::optional<uint64_t> Session::resolveAvm1RootDestination(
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

bool Session::navigateAvm1Root(
    const AvmValue &frameValue, const std::vector<AvmValue> &arguments,
    bool play) {

    if (!movie)
        return false;
    if (qEnvironmentVariableIsSet("NSR_TRACE_AVM1_TARGET_CONTEXT"))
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
    if (avm1ActionExecutionDepth > 0 && !levelAlreadyEnteredThisHostFrame) {
        queueAvm1RootDestinationScript(tick);
        rootEntryQueued = true;
    }
    bindAvm1RootDestinationFrame(tick, reuseBoundFrames, gotoFromTick);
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

}

bool Session::avm1LoadedLevelAlreadyEnteredThisHostFrame() const {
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

void Session::queueAvm1RootDestinationScript(uint64_t destination) {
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
    // Queue the root destination entry BEFORE the refresh below: the reference's
    // goto queues the destination frame's DoAction before child frame scripts,
    // even though the destination display list is built first.
    if (qEnvironmentVariableIsSet("NSR_TRACE_AVM1_ENTRY_QUEUE"))
        Logger::global().scoped("avm1.queue").debug(
            "push order=" + std::to_string(deferred.order) +
            " source=root-goto frame=" + std::to_string(destination + 1));
    avm1DeferredFrameScripts.push_back(deferred);
}

void Session::bindAvm1RootDestinationFrame(
    uint64_t destination, bool reuseBoundFrames, uint64_t gotoFromTick) {
    const auto refreshBeforeNavigation = metrics.fullTimelineRefreshNanoseconds;
    // Child frame entries discovered while building the destination display list
    // belong to the same action queue as the root entry above, not to this goto.
    if (reuseBoundFrames) {
        ++metrics.timelineBindSkips;
        if (qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE_BIND_SKIP"))
            Logger::global().scoped("session.timeline").debug(
                "root bind skipped to frame " + std::to_string(destination + 1));
    } else {
        refreshBoundTimeline(destination, true, {}, false, true, gotoFromTick);
    }
    if (metrics.enabled) {
        metrics.rootNavigationRefreshNanoseconds +=
            metrics.fullTimelineRefreshNanoseconds - refreshBeforeNavigation;
        ++metrics.rootNavigationRefreshCalls;
    }
}

bool Session::executeAvm1TimelineRuntimeGroup(
    const VmInstruction &instruction, uint64_t actionTick,
    const std::function<AvmObjectPtr()> &currentTarget,
    const std::function<Session *(const AvmObjectPtr &)> &findTargetSession,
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

bool Session::executeAvm1FrameStepRuntimeOperation(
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

bool Session::executeAvm1StopRuntimeOperation(
    const std::function<AvmObjectPtr()> &currentTarget,
    const std::function<Session *(const AvmObjectPtr &)> &findTargetSession) {
    if (stopAvm1LoadedLevelForAction())
        return true;
    if (avm1CurrentActionIsRoot && !avm1LevelNavigatedInBlock) {
        paused = true;
        pauseReason = PauseReason::Game;
        if (avm1Root)
            avm1Root->set("playing", false);
        avm1LevelsReenterNext = true;
    } else if (const auto selectedTarget = currentTarget()) {
        selectedTarget->set("playing", false);
        if (auto *owner = findTargetSession(selectedTarget);
            owner && owner != this && owner->avm1Root == selectedTarget) {
            owner->paused = true;
            owner->pauseReason = PauseReason::Game;
        }
    }
    return true;
}

bool Session::executeAvm1PlayRuntimeOperation(
    const std::function<AvmObjectPtr()> &currentTarget,
    const std::function<Session *(const AvmObjectPtr &)> &findTargetSession) {
    if (avm1CurrentActionIsRoot &&
        !isLoadedLevelTarget(currentTarget())) {
        resumeFromAuthoredStop();
        if (avm1Root)
            avm1Root->set("playing", true);
    } else if (const auto selectedTarget = currentTarget()) {
        selectedTarget->set("playing", true);
        if (auto *owner = findTargetSession(selectedTarget);
            owner && owner != this && owner->avm1Root == selectedTarget) {
            owner->resumeFromAuthoredStop();
            owner->paused = false;
            owner->pauseReason = PauseReason::Runner;
        }
    }
    return true;
}

bool Session::stopAvm1LoadedLevelForAction() {
    // Stop resolves against the running stream's current target clip (RuffleTrace
    // core/src/avm1/activation.rs:2131-2142), which may be a loaded level rather than stage.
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
        return true;
    }
    return false;
}

bool Session::executeAvm1NavigationRuntimeGroup(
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

bool Session::executeAvm1GotoLabelRuntimeOperation(
    const VmInstruction &instruction,
    const std::function<bool(const AvmValue &, const std::vector<AvmValue> &, bool)> &rootNavigation,
    const std::function<bool(const AvmObjectPtr &, const AvmValue &, bool)> &childNavigation) {
    if (instruction.operands.empty())
        return false;
    const auto label = std::get_if<QString>(
        &instruction.operands.front().literal);
    if (!label)
        return false;
    if (qEnvironmentVariableIsSet("NSR_TRACE_AVM1_TARGET_CONTEXT"))
        Logger::global().scoped("avm1.target").debug(
            "GotoLabel context root=" +
            std::to_string(avm1CurrentActionIsRoot) + " target=" +
            avm1TargetPath.toStdString() + " label=" + label->toStdString());
    if (avm1CurrentActionIsRoot && movie && !label->isEmpty()) {
        const auto navigated = rootNavigation(*label, {}, false);
        if (qEnvironmentVariableIsSet("NSR_TRACE_INPUT"))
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

bool Session::executeAvm1SetTargetRuntimeOperation(
    const VmInstruction &instruction,
    const std::function<void(const AvmValue &)> &setTarget) {
    if (instruction.operands.empty())
        return false;
    const auto target = std::get_if<QString>(
        &instruction.operands.front().literal);
    if (!target)
        return false;
    setTarget(*target);
    if (qEnvironmentVariableIsSet("NSR_TRACE_INPUT"))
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

bool Session::executeAvm1GotoFrameRuntimeOperation(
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

bool Session::executeAvm1GotoFrame2RuntimeOperation(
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
                const auto number = int64_t(std::trunc(avmNumber(frame)));
                if (number > 0 && avm1CurrentActionIsRoot)
                    rootNavigation(double(number + operands->sceneOffset), {},
                                   operands->flags & 1);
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

avm1_action_helpers::Avm1ActionGroupResult Session::executeAvm1ActionCallFallbackGroup(
    uint8_t opcode, const QByteArray &payload, std::vector<AvmValue> &constantPool, unsigned callDepth, bool traceAvm1,
    const std::function<AvmValue()> &pop,
    const std::function<AvmObjectPtr(const QString &, const AvmObjectPtr &)> &resolveTarget,
    const std::function<Session *(const AvmObjectPtr &)> &findTargetSession) {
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

avm1_action_helpers::Avm1ActionGroupResult Session::executeAvm1ActionCallFrame(
    const AvmValue &argument, const QString &frameText,
    const AvmObjectPtr &callTarget,
    std::vector<AvmValue> &constantPool, unsigned callDepth,
    bool traceAvm1,
    const std::function<Session *(const AvmObjectPtr &)> &findTargetSession) {
    using avm1_action_helpers::Avm1ActionGroupResult;
    if (!callTarget)
        return Avm1ActionGroupResult::Continue;
    auto *callSession = findTargetSession(callTarget);
    if (!callSession)
        callSession = this;
    if (!callSession->movie)
        return Avm1ActionGroupResult::Continue;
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
        frameIndex = timeline->frameIndexForLabel(frameText);
    }
    if (!frameIndex)
        return Avm1ActionGroupResult::Continue;
    const auto scripts = timeline->frameScripts.value(*frameIndex);
    if (scripts.isEmpty())
        return Avm1ActionGroupResult::Continue;
    if (traceAvm1)
        Logger::global().scoped("avm1").debug(
            "ActionCall frame " + std::to_string(*frameIndex + 1) +
            " on " + avmString(callTarget->get("__timelineTargetPath")).toStdString());
    return executeAvm1ActionCallFrameScripts(
        *callSession, callTarget, scripts, constantPool, callDepth);
}

avm1_action_helpers::Avm1ActionGroupResult Session::executeAvm1ActionCallFrameScripts(
    Session &callSession, const AvmObjectPtr &callTarget,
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

avm1_action_helpers::Avm1ActionGroupResult Session::executeAvm1MethodCallFallbackGroup(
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

avm1_action_helpers::Avm1ActionGroupResult
Session::executeAvm1NonBuiltinMethodCall(
    const QString &method, const AvmValue &receiver,
    const std::vector<AvmValue> &arguments,
    std::vector<AvmValue> &stack,
    const std::function<bool(const AvmValue &,
                             const std::vector<AvmValue> &, bool)> &rootNavigation,
    const std::function<bool(const AvmObjectPtr &, const AvmValue &, bool)> &childNavigation) {
    using avm1_action_helpers::Avm1ActionGroupResult;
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
            return Avm1ActionGroupResult::Fail;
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
        return Avm1ActionGroupResult::Fail;
    }
    return Avm1ActionGroupResult::Continue;
}

namespace {

std::optional<avm1_action_helpers::Avm1ActionGroupResult>
executeAvm1StringBuiltinMethodCall(
    const QString &method, const AvmValue &receiver,
    const std::vector<AvmValue> &arguments, std::vector<AvmValue> &stack) {
    using avm1_action_helpers::Avm1ActionGroupResult;
    if (method.compare(QStringLiteral("substring"), Qt::CaseInsensitive) != 0 ||
        !std::holds_alternative<QString>(receiver))
        return std::nullopt;
    if (arguments.empty()) {
        stack.push_back(std::monostate{});
        return Avm1ActionGroupResult::Continue;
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
    return Avm1ActionGroupResult::Continue;
}

} // namespace

std::optional<avm1_action_helpers::Avm1ActionGroupResult>
Session::executeAvm1BuiltinMethodCall(
    const QString &method, const AvmValue &receiver,
    const std::vector<AvmValue> &arguments,
    std::vector<AvmValue> &stack) {
    using avm1_action_helpers::Avm1ActionGroupResult;
    if (const auto result = executeAvm1StringBuiltinMethodCall(
            method, receiver, arguments, stack))
        return result;
    if (const auto result = executeAvm1KeyIsDownMethodCall(
            method, receiver, arguments, stack))
        return result;
    if (const auto result = executeAvm1MathMethodCall(
            method, receiver, arguments, stack))
        return result;
    if (method.compare(QStringLiteral("hitTest"), Qt::CaseInsensitive) == 0)
        return avm1_action_helpers::executeAvm1HitTestMethod(
            receiver, arguments, stack);
    if (std::holds_alternative<std::monostate>(receiver) ||
        std::holds_alternative<std::nullptr_t>(receiver)) {
        // AVM1 CallMethod on null or undefined yields undefined and
        // continues; it does not reject the containing action block.
        stack.emplace_back(std::monostate{});
        return Avm1ActionGroupResult::Continue;
    }
    return std::nullopt;
}

std::optional<avm1_action_helpers::Avm1ActionGroupResult>
Session::executeAvm1KeyIsDownMethodCall(
    const QString &method, const AvmValue &receiver,
    const std::vector<AvmValue> &arguments,
    std::vector<AvmValue> &stack) {
    using avm1_action_helpers::Avm1ActionGroupResult;
    if (method.compare(QStringLiteral("isDown"), Qt::CaseInsensitive) != 0)
        return std::nullopt;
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
        return Avm1ActionGroupResult::Fail;
    }
    return Avm1ActionGroupResult::Continue;
}

std::optional<avm1_action_helpers::Avm1ActionGroupResult>
Session::executeAvm1MathMethodCall(
    const QString &method, const AvmValue &receiver,
    const std::vector<AvmValue> &arguments,
    std::vector<AvmValue> &stack) {
    using avm1_action_helpers::Avm1ActionGroupResult;
    const auto mathObject = std::get_if<AvmObjectPtr>(&receiver);
    if (!mathObject || !*mathObject || *mathObject != avm1MathObject)
        return std::nullopt;
    const auto result = avm1MathCall(method, arguments);
    if (!result) {
        Logger::global().scoped("avm1").debug(
            "unsupported Math method " + method.toStdString());
        return Avm1ActionGroupResult::Fail;
    }
    stack.push_back(*result);
    return Avm1ActionGroupResult::Continue;
}


avm1_action_helpers::Avm1ActionGroupResult Session::executeAvm1FunctionCallFallbackGroup(
    uint8_t opcode, std::vector<AvmValue> &stack,
    const std::function<AvmValue()> &pop, bool traceAvm1,
    const std::function<AvmValue(const QString &)> &readVariable) {
    using avm1_action_helpers::Avm1ActionGroupResult;
    if (opcode == 0x3d)
        return executeAvm1CallFunctionFallback(stack, pop, traceAvm1,
                                               readVariable);
    if (opcode == 0x40)
        return executeAvm1NewObjectFallback(stack, pop, readVariable);
    return Avm1ActionGroupResult::Unhandled;
}

namespace {

avm1_action_helpers::Avm1ActionGroupResult executeAvm1BuiltinFunctionCall(
    const QString &functionName, const std::vector<AvmValue> &arguments,
    std::vector<AvmValue> &stack,
    const std::function<AvmValue(const QString &)> &readVariable) {
    using avm1_action_helpers::Avm1ActionGroupResult;
    if (functionName.compare(QStringLiteral("eval"), Qt::CaseInsensitive) == 0) {
        if (arguments.empty()) {
            stack.emplace_back(std::monostate{});
            return Avm1ActionGroupResult::Continue;
        }
        const auto expression = avmString(arguments.front()).trimmed();
        bool numeric = false;
        const auto number = expression.toDouble(&numeric);
        if (numeric) {
            stack.push_back(number);
            return Avm1ActionGroupResult::Continue;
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
            return Avm1ActionGroupResult::Continue;
        }
        stack.push_back(readVariable(expression));
        return Avm1ActionGroupResult::Continue;
    }
    if (functionName.compare(QStringLiteral("int"), Qt::CaseInsensitive) == 0) {
        const auto value = arguments.empty() ? 0. : avmNumber(arguments.front());
        stack.push_back(std::isfinite(value) ? std::trunc(value) : 0.);
        return Avm1ActionGroupResult::Continue;
    }
    return Avm1ActionGroupResult::Unhandled;
}

} // namespace

avm1_action_helpers::Avm1ActionGroupResult Session::executeAvm1CallFunctionFallback(
    std::vector<AvmValue> &stack, const std::function<AvmValue()> &pop,
    bool traceAvm1,
    const std::function<AvmValue(const QString &)> &readVariable) {
    using avm1_action_helpers::Avm1ActionGroupResult;
    if (stack.size() < 2)
        throw std::runtime_error("AVM1 CallFunction needs a name and argument count");
    const auto functionName = avmString(pop());
    const auto argumentCount = int(std::clamp(avmNumber(pop()), 0., 256.));
    if (size_t(argumentCount) > stack.size())
        throw std::runtime_error("AVM1 CallFunction argument count exceeds stack depth");
    auto arguments = popVmArgumentsInPopOrder(uint32_t(argumentCount), pop);
    const auto builtinResult = executeAvm1BuiltinFunctionCall(
        functionName, arguments, stack, readVariable);
    if (builtinResult != Avm1ActionGroupResult::Unhandled)
        return builtinResult;
    const auto targetFunction = readVariable(functionName);
    if (const auto callable = std::get_if<AvmCallablePtr>(&targetFunction);
        callable && *callable) {
        avm1FunctionCallSucceeded = true;
        if (traceAvm1)
            Logger::global().scoped("avm1.function").debug(
                "call " + functionName.toStdString() + " arguments=" +
                std::to_string(arguments.size()));
        stack.push_back((**callable)(arguments));
        return avm1FunctionCallSucceeded ? Avm1ActionGroupResult::Continue
                                         : Avm1ActionGroupResult::Fail;
    }
    Logger::global().scoped("avm1").debug(
        "unsupported CallFunction " + functionName.toStdString());
    return Avm1ActionGroupResult::Fail;
}

avm1_action_helpers::Avm1ActionGroupResult Session::executeAvm1NewObjectFallback(
    std::vector<AvmValue> &stack, const std::function<AvmValue()> &pop,
    const std::function<AvmValue(const QString &)> &readVariable) {
    using avm1_action_helpers::Avm1ActionGroupResult;
    const auto functionName = avmString(pop());
    const auto rawArgumentCount = avmNumber(pop());
    if (!std::isfinite(rawArgumentCount) || rawArgumentCount < 0. ||
        rawArgumentCount > 256.)
        throw std::runtime_error("AVM1 NewObject argument count is outside the limit");
    const auto argumentCount = size_t(std::trunc(rawArgumentCount));
    if (argumentCount > stack.size())
        throw std::runtime_error("AVM1 NewObject argument count exceeds stack depth");
    auto arguments = popVmArgumentsInPopOrder(uint32_t(argumentCount), pop);
    const auto constructorValue = readVariable(functionName);
    const auto constructor = std::get_if<AvmCallablePtr>(&constructorValue);
    if (!constructor || !*constructor || !(*constructor)->constructible()) {
        Logger::global().scoped("avm1").debug(
            "unsupported NewObject constructor " + functionName.toStdString());
        return Avm1ActionGroupResult::Fail;
    }
    const auto instance = std::make_shared<AvmObject>();
    avm1FunctionCallSucceeded = true;
    stack.push_back((*constructor)->construct(arguments, instance));
    return avm1FunctionCallSucceeded ? Avm1ActionGroupResult::Continue
                                     : Avm1ActionGroupResult::Fail;
}

AvmValue Session::executeAvm1FunctionBody(
    const std::shared_ptr<const Avm1Program> &program,
    const std::vector<AvmValue> &constantPool,
    const AvmObjectPtr &target, std::vector<AvmValue> *registers,
    const AvmObjectPtr &constructedThis,
    const std::function<void()> &bindParameters) {
    avm1LocalScopes.emplace_back();
    if (constructedThis)
        avm1LocalScopes.back().insert(QStringLiteral("this"), constructedThis);
    bindParameters();
    avm1FunctionReturns.emplace_back();
    bool succeeded = false;
    try {
        succeeded = executeActionRecords(program->instructions, constantPool,
                                         target, nullptr, registers);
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
}

namespace {

using Avm1FunctionInvoker = std::function<AvmValue(
    const std::vector<AvmValue> &, const AvmObjectPtr &)>;

AvmCallablePtr makeAvm1FunctionCallable(Avm1FunctionInvoker invokeFunction) {
    return std::make_shared<AvmCallable>(
        [invokeFunction](const std::vector<AvmValue> &arguments) {
            return invokeFunction(arguments, {});
        },
        [invokeFunction](const std::vector<AvmValue> &arguments,
                         const AvmObjectPtr &constructedThis) {
            (void)invokeFunction(arguments, constructedThis);
            return AvmValue(constructedThis);
        });
}

} // namespace

void Session::registerAvm1Function(
    const QString &name, const AvmCallablePtr &callable,
    std::vector<AvmValue> &stack,
    const std::function<void(const QString &, const AvmValue &)> &storeVariable) {
    if (name.isEmpty()) {
        stack.emplace_back(callable);
    } else if (!avm1LocalScopes.empty()) {
        avm1LocalScopes.back().insert(name, callable);
    } else {
        storeVariable(name, callable);
    }
}

AvmCallablePtr Session::createAvm1DefinedFunction(
    const QString &name, const std::vector<AvmValue> &constantPool,
    QStringList parameters,
    std::shared_ptr<const Avm1Program> bodyProgram) {
    const auto invokeFunction =
        [this, functionName = name, functionConstantPool = constantPool,
         parameters = std::move(parameters), bodyProgram = std::move(bodyProgram)](
            const std::vector<AvmValue> &arguments,
            const AvmObjectPtr &constructedThis) -> AvmValue {
            if (qEnvironmentVariableIsSet("NSR_TRACE_AVM1"))
                Logger::global().scoped("avm1.function").debug(
                    "enter " + functionName.toStdString() + " arguments=" +
                    std::to_string(arguments.size()) + " actions=" +
                    std::to_string(bodyProgram->instructions.size()));
            return executeAvm1FunctionBody(
                bodyProgram, functionConstantPool, {}, nullptr, constructedThis,
                [&] {
                    for (qsizetype index = 0; index < parameters.size(); ++index)
                        avm1LocalScopes.back().insert(
                            parameters[index], size_t(index) < arguments.size()
                                                   ? arguments[size_t(index)]
                                                   : AvmValue(std::monostate{}));
                });
        };
    return makeAvm1FunctionCallable(invokeFunction);
}

AvmCallablePtr Session::createAvm1DefinedFunction2(
    const QString &name, const std::vector<AvmValue> &constantPool,
    const AvmObjectPtr &target, uint8_t registerCount, uint16_t flags,
    std::vector<QPair<uint8_t, QString>> parameters,
    std::shared_ptr<const Avm1Program> bodyProgram) {
    const auto invokeFunction =
        [this, functionName = name, functionConstantPool = constantPool, target,
         registerCount, flags, parameters = std::move(parameters),
         bodyProgram = std::move(bodyProgram)](
            const std::vector<AvmValue> &arguments,
            const AvmObjectPtr &constructedThis) -> AvmValue {
            std::vector<AvmValue> functionRegisters(registerCount);
            const auto result = executeAvm1FunctionBody(
                bodyProgram, functionConstantPool, target, &functionRegisters,
                constructedThis, [&] {
                    for (size_t index = 0; index < parameters.size(); ++index) {
                        const auto value = index < arguments.size()
                                               ? arguments[index]
                                               : AvmValue(std::monostate{});
                        const auto registerIndex = parameters[index].first;
                        if (registerIndex)
                            functionRegisters[registerIndex] = value;
                        else
                            avm1LocalScopes.back().insert(parameters[index].second,
                                                          value);
                    }
                    if (flags & 0x0040)
                        functionRegisters[1] = avm1Root
                                                   ? AvmValue(avm1Root)
                                                   : AvmValue(std::monostate{});
                });
            if (qEnvironmentVariableIsSet("NSR_TRACE_AVM1"))
                Logger::global().scoped("avm1.function").debug(
                    "returned from DefineFunction2 " +
                    functionName.toStdString() + " actions=" +
                    std::to_string(bodyProgram->instructions.size()));
            return result;
        };
    return makeAvm1FunctionCallable(invokeFunction);
}

avm1_action_helpers::Avm1ActionGroupResult Session::executeAvm1FunctionDefinitionFallbackGroup(
    const ActionRecord &record, const QByteArray &payload,
    std::vector<AvmValue> &stack, const std::vector<AvmValue> &constantPool,
    const AvmObjectPtr &executionTarget,
    const std::function<std::shared_ptr<const Avm1Program>(const QByteArray &, uint8_t)> &resolveProgram,
    const std::function<void(const QString &, const AvmValue &)> &storeVariable) {
    using avm1_action_helpers::Avm1ActionGroupResult;
    switch (record.opcode) {
    case 0x9b:
        return executeAvm1DefineFunctionFallback(
            record, payload, stack, constantPool,
            resolveProgram, storeVariable);
    case 0x8e:
        return executeAvm1DefineFunction2Fallback(
            record, payload, stack, constantPool, executionTarget,
            resolveProgram, storeVariable);
    default:
        return Avm1ActionGroupResult::Unhandled;
    }
}

namespace {

struct Avm1FunctionDefinition {
    QString name;
    QStringList parameters;
    QByteArray code;
};

std::optional<Avm1FunctionDefinition> parseAvm1FunctionDefinition(
    const QByteArray &payload, uint8_t swfVersion) {
    qsizetype cursor = 0;
    const auto readString = [&payload, &cursor, swfVersion]() {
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
    const auto name = readString();
    const auto parameterCount = readU16();
    QStringList parameters;
    parameters.reserve(parameterCount);
    for (uint16_t parameter = 0; parameter < parameterCount; ++parameter)
        parameters.push_back(readString());
    const auto codeSize = readU16();
    if (cursor + codeSize != payload.size())
        return std::nullopt;
    return Avm1FunctionDefinition{name, std::move(parameters),
                                  payload.mid(cursor, codeSize)};
}

} // namespace

avm1_action_helpers::Avm1ActionGroupResult Session::executeAvm1DefineFunctionFallback(
    const ActionRecord &record, const QByteArray &payload,
    std::vector<AvmValue> &stack, const std::vector<AvmValue> &constantPool,
    const std::function<std::shared_ptr<const Avm1Program>(const QByteArray &, uint8_t)> &resolveProgram,
    const std::function<void(const QString &, const AvmValue &)> &storeVariable) {
    using avm1_action_helpers::Avm1ActionGroupResult;
    // DefineFunction
    auto definition = parseAvm1FunctionDefinition(payload, record.swfVersion);
    if (!definition)
        return Avm1ActionGroupResult::Fail;
    std::shared_ptr<const Avm1Program> bodyProgram;
    try {
        bodyProgram = resolveProgram(definition->code, record.swfVersion);
    } catch (const std::exception &error) {
        Logger::global().scoped("avm1.function").debug(
            std::string("rejected DefineFunction body: ") + error.what());
        return Avm1ActionGroupResult::Fail;
    }
    if (qEnvironmentVariableIsSet("NSR_TRACE_AVM1"))
        Logger::global().scoped("avm1.function").debug(
            "defined " + definition->name.toStdString() + " parameters=" +
            std::to_string(definition->parameters.size()) + " actions=" +
            std::to_string(bodyProgram->instructions.size()) + " constants=" +
            std::to_string(constantPool.size()));
    const auto functionName = definition->name;
    const auto callable = createAvm1DefinedFunction(
        functionName, constantPool, std::move(definition->parameters),
        std::move(bodyProgram));
    registerAvm1Function(functionName, callable, stack, storeVariable);
    return Avm1ActionGroupResult::Continue;
}

namespace {

struct Avm1Function2Parameter {
    uint8_t registerIndex = 0;
    QString name;
};

struct Avm1Function2Definition {
    QString name;
    uint8_t registerCount = 0;
    uint16_t flags = 0;
    std::vector<Avm1Function2Parameter> parameters;
    QByteArray code;
};

std::optional<Avm1Function2Definition> parseAvm1Function2Definition(
    const QByteArray &payload, uint8_t swfVersion) {
    qsizetype cursor = 0;
    const auto readString = [&payload, &cursor, swfVersion]() {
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

    Avm1Function2Definition definition;
    definition.name = readString();
    const auto parameterCount = readU16();
    definition.registerCount = readU8();
    definition.flags = readU16();
    constexpr uint16_t preloadRootFlag = 0x0040;
    if (definition.flags & ~preloadRootFlag) {
        Logger::global().scoped("avm1.function").debug(
            "unsupported DefineFunction2 preload/suppress flags " +
            std::to_string(definition.flags));
        return std::nullopt;
    }
    if ((definition.flags & preloadRootFlag) && definition.registerCount < 2) {
        Logger::global().scoped("avm1.function").debug(
            "DefineFunction2 PreloadRootFlag needs register 1");
        return std::nullopt;
    }
    definition.parameters.reserve(parameterCount);
    for (uint16_t parameter = 0; parameter < parameterCount; ++parameter) {
        Avm1Function2Parameter entry;
        entry.registerIndex = readU8();
        entry.name = readString();
        if (entry.registerIndex && entry.registerIndex >= definition.registerCount) {
            Logger::global().scoped("avm1.function").debug(
                "DefineFunction2 parameter register exceeds RegisterCount");
            return std::nullopt;
        }
        definition.parameters.push_back(std::move(entry));
    }
    const auto codeSize = readU16();
    if (cursor + codeSize != payload.size())
        return std::nullopt;
    definition.code = payload.mid(cursor, codeSize);
    return definition;
}

} // namespace

avm1_action_helpers::Avm1ActionGroupResult Session::executeAvm1DefineFunction2Fallback(
    const ActionRecord &record, const QByteArray &payload,
    std::vector<AvmValue> &stack, const std::vector<AvmValue> &constantPool,
    const AvmObjectPtr &executionTarget,
    const std::function<std::shared_ptr<const Avm1Program>(const QByteArray &, uint8_t)> &resolveProgram,
    const std::function<void(const QString &, const AvmValue &)> &storeVariable) {
    using avm1_action_helpers::Avm1ActionGroupResult;
    auto definition = parseAvm1Function2Definition(payload, record.swfVersion);
    if (!definition)
        return Avm1ActionGroupResult::Fail;
    const auto functionName = definition->name;
    const auto registerCount = definition->registerCount;
    const auto flags = definition->flags;
    std::shared_ptr<const Avm1Program> bodyProgram;
    try {
        bodyProgram = resolveProgram(definition->code, record.swfVersion);
    } catch (const std::exception &error) {
        Logger::global().scoped("avm1.function").debug(
            std::string("rejected DefineFunction2 body: ") + error.what());
        return Avm1ActionGroupResult::Fail;
    }
    std::vector<QPair<uint8_t, QString>> parameters;
    parameters.reserve(definition->parameters.size());
    for (auto &parameter : definition->parameters)
        parameters.emplace_back(parameter.registerIndex,
                                std::move(parameter.name));
    const auto callable = createAvm1DefinedFunction2(
        functionName, constantPool, executionTarget, registerCount, flags,
        std::move(parameters), std::move(bodyProgram));
    registerAvm1Function(functionName, callable, stack, storeVariable);
    return Avm1ActionGroupResult::Continue;

}

avm1_action_helpers::Avm1ActionGroupResult Session::executeAvm1WithFallbackGroup(
    const ActionRecord &record, const QByteArray &payload,
    std::vector<AvmValue> &stack, std::vector<AvmValue> &registers,
    std::vector<AvmValue> &constantPool, const AvmObjectPtr &executionTarget,
    const std::function<AvmValue()> &pop,
    const std::function<std::shared_ptr<const Avm1Program>(const QByteArray &, uint8_t)> &resolveProgram) {
    using avm1_action_helpers::Avm1ActionGroupResult;
    if (record.opcode != 0x94)
        return Avm1ActionGroupResult::Unhandled;
    if (payload.size() < 2)
        return Avm1ActionGroupResult::Fail;
    const auto codeSize = uint16_t(uint8_t(payload[0])) |
                          (uint16_t(uint8_t(payload[1])) << 8);
    if (qsizetype(codeSize) + 2 != payload.size())
        return Avm1ActionGroupResult::Fail;
    const auto scopeValue = pop();
    if (std::holds_alternative<std::monostate>(scopeValue) ||
        std::holds_alternative<std::nullptr_t>(scopeValue))
        return Avm1ActionGroupResult::Continue;
    const auto scopeObject = std::get_if<AvmObjectPtr>(&scopeValue);
    AvmObjectPtr boxedScope = scopeObject && *scopeObject
                                  ? *scopeObject
                                  : std::make_shared<AvmObject>();
    std::shared_ptr<const Avm1Program> bodyProgram;
    try {
        bodyProgram = resolveProgram(payload.mid(2, codeSize), record.swfVersion);
    } catch (const std::exception &error) {
        Logger::global().scoped("avm1.with").debug(
            std::string("rejected ActionWith body: ") + error.what());
        return Avm1ActionGroupResult::Fail;
    }
    avm1WithScopes.push_back(std::move(boxedScope));
    bool succeeded = false;
    try {
        succeeded = executeActionRecords(bodyProgram->instructions, constantPool,
                                         executionTarget, &stack, &registers,
                                         &constantPool);
    } catch (...) {
        avm1WithScopes.pop_back();
        throw;
    }
    avm1WithScopes.pop_back();
    return succeeded ? Avm1ActionGroupResult::Continue
                     : Avm1ActionGroupResult::Fail;
}

avm1_action_helpers::Avm1ActionGroupResult Session::executeAvm1DisplayListFallbackGroup(
    uint8_t opcode, const QByteArray &payload, std::vector<AvmValue> &stack,
    const std::function<AvmValue()> &pop,
    const std::function<AvmObjectPtr(const AvmValue &, const AvmObjectPtr &)> &resolveTarget) {
    using avm1_action_helpers::Avm1ActionGroupResult;
    switch (opcode) {
    case 0x24:
        return executeAvm1CloneSpriteFallback(payload, stack, pop, resolveTarget);
    case 0x25:
        return executeAvm1RemoveSpriteFallback(payload, stack, pop, resolveTarget);
    default:
        return Avm1ActionGroupResult::Unhandled;
    }
}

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
}

} // namespace

AvmObjectPtr Session::createAvm1DynamicClone(
    const AvmObjectPtr &source, const AvmObjectPtr &parent,
    uint16_t character, const QString &instanceName, int32_t cloneDepth) {
    // CloneSprite inserts a new instance beside the source, copying
    // its character and current display properties. RabbitKiller's
    // SWF4 spawner relies on this to create its moving targets.
    auto clone = std::make_shared<AvmObject>();
    clone->set(QStringLiteral("characterId"), double(character));
    clone->set(QStringLiteral("name"), instanceName);
    clone->set(QStringLiteral("__timelineInstanceName"), instanceName);
    clone->set(QStringLiteral("__timelineTargetPath"),
               parent == avm1Root
                   ? QStringLiteral("_root.") + instanceName
                   : avmString(parent->get("__timelineTargetPath")) +
                         QLatin1Char('.') + instanceName);
    clone->set(QStringLiteral("currentFrame"), 1.);
    initializeAvm1DynamicCloneFrameAndDisplayState(source, clone);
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
    return clone;
}

void Session::insertAvm1DynamicCloneAtDepth(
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

void Session::queueAvm1DynamicCloneInitialFrameScript(
    const AvmObjectPtr &clone, uint16_t character) {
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
}

avm1_action_helpers::Avm1ActionGroupResult Session::executeAvm1CloneSpriteFallback(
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
    auto clone = createAvm1DynamicClone(
        source, parent, character, instanceName, cloneDepth);
    insertAvm1DynamicCloneAtDepth(parent, clone, instanceName, cloneDepth);
    if (qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE"))
        Logger::global().scoped("avm1.clone").debug(
            "cloned character=" + std::to_string(character) + " name=" +
            instanceName.toStdString() + " depth=" + std::to_string(cloneDepth) +
            " parent=" + avmString(parent->get("__timelineTargetPath")).toStdString() +
            " seq=" + std::to_string(simulationFrameSequence));
    queueAvm1DynamicCloneInitialFrameScript(clone, character);
    return Avm1ActionGroupResult::Continue;

}

avm1_action_helpers::Avm1ActionGroupResult Session::executeAvm1RemoveSpriteFallback(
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

avm1_action_helpers::Avm1ActionGroupResult Session::executeAvm1TimelineControlFallbackGroup(
    uint8_t opcode, uint64_t actionTick, bool currentActionIsRoot,
    const std::function<AvmObjectPtr()> &currentTarget,
    const std::function<Session *(const AvmObjectPtr &)> &findTargetSession,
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
        if (currentActionIsRoot) {
            resumeFromAuthoredStop();
            if (avm1Root)
                avm1Root->set("playing", true);
        } else if (const auto selectedTarget = currentTarget()) {
            selectedTarget->set("playing", true);
            if (auto *owner = findTargetSession(selectedTarget);
                owner && owner != this && owner->avm1Root == selectedTarget)
                owner->resumeFromAuthoredStop();
        }
        return Avm1ActionGroupResult::Continue;
    }
    if (opcode != 0x07)
        return Avm1ActionGroupResult::Unhandled;
    if (stopAvm1LoadedLevelForAction())
        return Avm1ActionGroupResult::Continue;
    if (currentActionIsRoot) {
        paused = true;
        pauseReason = PauseReason::Game;
        if (avm1Root)
            avm1Root->set("playing", false);
    } else if (const auto selectedTarget = currentTarget()) {
        selectedTarget->set("playing", false);
        if (auto *owner = findTargetSession(selectedTarget);
            owner && owner != this && owner->avm1Root == selectedTarget) {
            owner->paused = true;
            owner->pauseReason = PauseReason::Game;
        }
    }
    return Avm1ActionGroupResult::Continue;
}

} // namespace nsr
