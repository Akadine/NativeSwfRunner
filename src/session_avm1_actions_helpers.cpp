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

namespace nsr::avm1vm {

double stringNumber(const QString &value, uint8_t swfVersion) {
    // Early arithmetic accepts the leading decimal portion of a string.
    // Later versions require all characters after leading whitespace to parse.
    static const QRegularExpression decimal(
        QStringLiteral(R"(^\s*([+-]?(?:[0-9]+(?:\.[0-9]*)?|\.[0-9]+)(?:[eE][+-]?[0-9]+)?))"));
    const auto match = decimal.match(value);
    if (!match.hasMatch() || (swfVersion >= 5 && match.capturedEnd() != value.size()))
        return swfVersion < 5 ? 0. : std::numeric_limits<double>::quiet_NaN();
    return match.capturedView(1).toDouble();
}

bool isDisplayValue(const AvmValue &value) {
    const auto object = std::get_if<AvmObjectPtr>(&value);
    return object && *object && (*object)->contains("__timelineTargetPath");
}

AvmValue numericPrimitive(const AvmValue &value) {
    const auto object = std::get_if<AvmObjectPtr>(&value);
    if (!object || !*object || (*object)->contains("__timelineTargetPath"))
        return value;
    const auto method = (*object)->get("valueOf");
    if (const auto fn = std::get_if<AvmCallablePtr>(&method); fn && *fn)
        return (*fn)->call(*object, {});
    if ((*object)->contains("valueOf"))
        return std::monostate{};
    if ((*object)->contains("__avm1BoxedValue"))
        return (*object)->get("__avm1BoxedValue");
    if (avmTruthy((*object)->get("__avm1BareObject")))
        return std::monostate{};
    if ((*object)->contains("__proto__") &&
        !std::holds_alternative<AvmObjectPtr>((*object)->get("__proto__")))
        return std::monostate{};
    return value;
}

// AVM1 MovieClips coerce to their absolute target path. NSR stores the
// stage-root alias as `_root`; ActionScript string conversion exposes it as
// `_level0` instead.
QString avm1String(const AvmValue &value) {
    if (const auto number = std::get_if<double>(&value)) {
        if (std::isnan(*number))
            return QStringLiteral("NaN");
        if (std::isinf(*number))
            return *number < 0 ? QStringLiteral("-Infinity") : QStringLiteral("Infinity");
    }
    if (const auto object = std::get_if<AvmObjectPtr>(&value);
        object && *object && (*object)->contains("__timelineTargetPath")) {
        if (avmTruthy((*object)->get("__timelineIsButton"))) {
            const auto parentValue = (*object)->get("parent");
            if (const auto parent = std::get_if<AvmObjectPtr>(&parentValue);
                parent && *parent) {
                auto parentPath = avmString((*parent)->get("__timelineTargetPath"));
                if (parentPath == "_root")
                    return QStringLiteral("_level0");
                if (parentPath.startsWith("_root."))
                    parentPath.replace(0, 5, QStringLiteral("_level0"));
                return parentPath;
            }
        }
        auto targetPath = avmString((*object)->get("__timelineTargetPath"));
        if (targetPath == "_root")
            return QStringLiteral("_level0");
        if (targetPath.startsWith("_root."))
            targetPath.replace(0, 5, QStringLiteral("_level0"));
        return targetPath;
    }
    if (const auto object = std::get_if<AvmObjectPtr>(&value); object && *object) {
        const auto method = (*object)->get("toString");
        if (const auto callable = std::get_if<AvmCallablePtr>(&method); callable && *callable) {
            const auto result = (*callable)->call(*object, {});
            if (const auto string = std::get_if<QString>(&result))
                return *string;
            return QStringLiteral("[type Object]");
        }
        if ((*object)->contains("toString"))
            return QStringLiteral("[type Object]");
        if (avmTruthy((*object)->get("__avm1Array"))) {
            QStringList parts;
            const auto length = avmNumber((*object)->get("length"));
            const auto count = std::isfinite(length) ? qsizetype(std::clamp(length, 0., 4096.)) : 0;
            for (qsizetype i = 0; i < count; ++i)
                parts << avmString((*object)->get(QString::number(i)));
            return parts.join(',');
        }
    }
    return avmString(value);
}

} // namespace nsr::avm1vm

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
        if (NSR_TRACE_ENABLED("NSR_TRACE_AVM1_OPCODES"))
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
        if (NSR_TRACE_ENABLED("NSR_TRACE_AVM1_OPCODES"))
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
    if (!NSR_TRACE_ENABLED("NSR_TRACE_AVM1_LEVEL_PROPERTIES"))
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
    if (!NSR_TRACE_ENABLED("NSR_TRACE_AVM1_COLLISION"))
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
    if (!NSR_TRACE_ENABLED("NSR_TRACE_VAR"))
        return false;
    const auto list = NSR_TRACE_VALUE("NSR_TRACE_VAR").split(',', Qt::SkipEmptyParts);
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
    const auto setNumericDestination = [&](double value) {
        if (!std::isfinite(value) ||
            value < double(std::numeric_limits<int64_t>::min()) ||
            value >= double(std::numeric_limits<int64_t>::max()))
            return;
        const auto frame = int64_t(std::trunc(value));
        // MovieClip.gotoAndStop/Play treats frame numbers <= 0 as an
        // unsuccessful seek. ActionGotoFrame's zero-based operand is
        // converted to one-based before it reaches this resolver.
        if (frame <= 0)
            return;
        if (frame <= 1) {
            destination.index = 0;
        } else {
            const auto requested = uint64_t(frame - 1);
            destination.index = std::min(requested, sprite.frames.size() - 1);
            // An out-of-range goto parks on the last frame but skips its DoAction.
            destination.clamped = requested >= sprite.frames.size();
        }
    };
    if (const auto label = std::get_if<QString>(&frameValue)) {
        destination.index = sprite.frameIndexForLabel(*label, !actionScript3);
        if (!destination.index) {
            // Adobe specifies strings as labels. Preserve a real numeric label;
            // use a numeric string as a frame number only when no label matches.
            bool numeric = false;
            const auto frame = label->toDouble(&numeric);
            if (numeric)
                setNumericDestination(frame);
        }
    } else {
        setNumericDestination(avmNumber(frameValue));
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
        object->set(QStringLiteral("__avm1Array"), true);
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
    case 0x61: // bitOr
    case 0x62: // bitXor
    case 0x63: // bitLShift
    case 0x64: // bitRShift
    case 0x65: // bitURShift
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
        Logger::global().scoped("avm1.trace")
            .info(avm1vm::traceString(value, record.swfVersion).toStdString());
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
        if (NSR_TRACE_ENABLED("NSR_TRACE_INPUT"))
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
    if (NSR_TRACE_ENABLED("NSR_TRACE_AVM1_TARGET_CONTEXT"))
        Logger::global().scoped("avm1.target").debug(
            "GotoLabel context root=" + std::to_string(currentActionIsRoot) +
            " target=" + targetPath.toStdString() + " label=" + label.toStdString());
    if (currentActionIsRoot && !label.isEmpty()) {
        const auto navigated = rootNavigation(label, {}, false);
        if (NSR_TRACE_ENABLED("NSR_TRACE_INPUT"))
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
    const std::function<QPointF(const AvmObjectPtr &, const QPointF &)> &pointerInParentSpace,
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
            const auto parentPointer = pointerInParentSpace(target, pointerStagePosition);
            dragOffset = lockCenter
                             ? QPointF{}
                             : QPointF(
                                   std::round((avmNumber(target->get(QStringLiteral("x"))) -
                                               parentPointer.x()) * 20.) / 20.,
                                   std::round((avmNumber(target->get(QStringLiteral("y"))) -
                                               parentPointer.y()) * 20.) / 20.);
            dragConstrained = constrain;
            if (constrain) {
                if (xMax < xMin)
                    std::swap(xMin, xMax);
                if (yMax < yMin)
                    std::swap(yMin, yMax);
                dragBounds = QRectF(xMin, yMin, xMax - xMin, yMax - yMin);
            }
            if (NSR_TRACE_ENABLED("NSR_TRACE_INPUT"))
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
    if (opcode == 0x3a) {
        const auto name = avmString(pop());
        const auto target = pop();
        const auto object = std::get_if<AvmObjectPtr>(&target);
        stack.emplace_back(object && *object && (*object)->removeAvm1Property(name));
        return Avm1ActionGroupResult::Continue;
    }
    if (opcode != 0x3b)
        return Avm1ActionGroupResult::Unhandled;
    // Ruffle's AVM1 stack returns undefined on underflow. Some real SWF3 button
    // records end with Delete2 and have no stack operand.
    const auto name = avmString(stack.empty() ? AvmValue(std::monostate{}) : pop());
    bool removed = false;
    for (auto it = withScopes.rbegin(); it != withScopes.rend(); ++it) {
        if (*it && (*it)->hasAvm1Property(name)) {
            removed = (*it)->removeAvm1Property(name);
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
    if (!removed && executionTarget && executionTarget->hasAvm1Property(name)) {
        removed = executionTarget->removeAvm1Property(name);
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
            avm1vm::traceString(pop(), instruction.sourceVersion).toStdString());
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
            if (NSR_TRACE_ENABLED("NSR_TRACE_AVM1_HITTEST")) {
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
            if (isArray) {
                object->set(QStringLiteral("length"), double(count));
                object->set(QStringLiteral("__avm1Array"), true);
            }
            return AvmValue(std::move(object));
        });
}

} // namespace nsr::avm1_action_helpers
