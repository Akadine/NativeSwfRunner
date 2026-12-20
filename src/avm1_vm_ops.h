#pragma once

#include "vm_instruction.h"
#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace nsr {
double avmNumber(const AvmValue &value);
bool avm1ConditionTruthy(const AvmValue &value, uint8_t swfVersion);
QString avmString(const AvmValue &value);

namespace avm1vm {

QString avm1String(const AvmValue &value);

double stringNumber(const QString &value, uint8_t swfVersion);
AvmValue numericPrimitive(const AvmValue &value);
bool isDisplayValue(const AvmValue &value);

/** SWF 4 string parse failures become zero. Numeric NaNs remain NaN. */
inline double legacyNumber(const AvmValue &value, uint8_t swfVersion) {
    if (!swfVersion)
        return avmNumber(value);
    if (const auto number = std::get_if<double>(&value))
        return *number;
    if (const auto string = std::get_if<QString>(&value))
        return stringNumber(*string, swfVersion);
    if (std::holds_alternative<AvmObjectPtr>(value)) {
        const auto primitive = numericPrimitive(value);
        if (std::holds_alternative<AvmObjectPtr>(primitive))
            return swfVersion < 5 ? 0. : std::numeric_limits<double>::quiet_NaN();
        return legacyNumber(primitive, swfVersion);
    }
    if (std::holds_alternative<std::monostate>(value) ||
        std::holds_alternative<std::nullptr_t>(value))
        return swfVersion < 7 ? 0. : std::numeric_limits<double>::quiet_NaN();
    return avmNumber(value);
}

/** Convert an AVM1 integer operand with its source SWF version's coercion. */
inline int32_t toInt32(const AvmValue &value, uint8_t swfVersion) {
    const auto number = legacyNumber(value, swfVersion);
    if (!std::isfinite(number) || number == 0.)
        return 0;
    constexpr double modulus = 4294967296.;
    auto wrapped = std::fmod(std::trunc(number), modulus);
    if (wrapped < 0.)
        wrapped += modulus;
    const auto unsignedValue = uint32_t(wrapped);
    const auto signedValue = unsignedValue < 0x80000000u
                                 ? int64_t(unsignedValue)
                                 : int64_t(unsignedValue) - int64_t(0x100000000ull);
    return int32_t(signedValue);
}

/** SWF 4 keeps Boolean values internally and renders them as 1 or 0. */
inline QString legacyString(const AvmValue &value, uint8_t swfVersion) {
    if (swfVersion && swfVersion < 7 && std::holds_alternative<std::monostate>(value))
        return {};
    if (swfVersion && swfVersion < 5) {
        if (const auto boolean = std::get_if<bool>(&value))
            return *boolean ? QStringLiteral("1") : QStringLiteral("0");
    }
    if (swfVersion && swfVersion <= 5 &&
        std::holds_alternative<AvmObjectPtr>(value)) {
        const auto primitive = numericPrimitive(value);
        if (!std::holds_alternative<AvmObjectPtr>(primitive))
            return legacyString(primitive, swfVersion);
    }
    return avm1String(value);
}

/** ActionTrace spells undefined explicitly at every version. */
inline QString traceString(const AvmValue &value, uint8_t swfVersion) {
    if (std::holds_alternative<std::monostate>(value))
        return QStringLiteral("undefined");
    if (std::holds_alternative<AvmObjectPtr>(value))
        return avm1String(value);
    return legacyString(value, swfVersion);
}

/** Compare AVM1 primitives, leaving unordered numeric comparisons undefined. */
inline std::optional<bool> abstractLess(const AvmValue &leftValue,
                                        const AvmValue &rightValue, uint8_t version) {
    const auto left = numericPrimitive(leftValue);
    if (std::holds_alternative<AvmObjectPtr>(left) && !isDisplayValue(left))
        return false;
    const auto right = numericPrimitive(rightValue);
    if (std::holds_alternative<AvmObjectPtr>(right) && !isDisplayValue(right))
        return false;
    if (isDisplayValue(left) || isDisplayValue(right))
        return {};
    if (const auto leftString = std::get_if<QString>(&left);
        leftString && std::holds_alternative<QString>(right))
        return *leftString < std::get<QString>(right);
    const auto lhs = legacyNumber(left, version);
    const auto rhs = legacyNumber(right, version);
    if (std::isnan(lhs) || std::isnan(rhs))
        return {};
    return lhs < rhs;
}

/** Apply AVM1 abstract equality to primitive and object values. */
inline bool abstractPrimitiveEquals(const AvmValue &leftValue, const AvmValue &rightValue,
                                    uint8_t version) {
    if (const auto leftObject = std::get_if<AvmObjectPtr>(&leftValue)) {
        if (const auto rightObject = std::get_if<AvmObjectPtr>(&rightValue))
            return *leftObject == *rightObject;
    }
    if ((std::holds_alternative<std::monostate>(leftValue) &&
         std::holds_alternative<std::nullptr_t>(rightValue)) ||
        (std::holds_alternative<std::nullptr_t>(leftValue) &&
         std::holds_alternative<std::monostate>(rightValue)))
        return true;
    if (leftValue.index() == rightValue.index()) {
        if (std::holds_alternative<std::monostate>(leftValue) ||
            std::holds_alternative<std::nullptr_t>(leftValue))
            return true;
        if (const auto left = std::get_if<bool>(&leftValue))
            return *left == std::get<bool>(rightValue);
        if (const auto left = std::get_if<double>(&leftValue)) {
            const auto right = std::get<double>(rightValue);
            return *left == right || (std::isnan(*left) && std::isnan(right));
        }
        if (const auto left = std::get_if<QString>(&leftValue))
            return *left == std::get<QString>(rightValue);
    }
    if (std::holds_alternative<AvmObjectPtr>(leftValue)) {
        const auto primitive = numericPrimitive(leftValue);
        return !std::holds_alternative<AvmObjectPtr>(primitive) &&
               abstractPrimitiveEquals(primitive, rightValue, version);
    }
    if (std::holds_alternative<AvmObjectPtr>(rightValue)) {
        const auto primitive = numericPrimitive(rightValue);
        return !std::holds_alternative<AvmObjectPtr>(primitive) &&
               abstractPrimitiveEquals(leftValue, primitive, version);
    }
    if (const auto boolean = std::get_if<bool>(&leftValue))
        return abstractPrimitiveEquals(AvmValue(*boolean ? 1. : 0.), rightValue, version);
    if (const auto boolean = std::get_if<bool>(&rightValue))
        return abstractPrimitiveEquals(leftValue, AvmValue(*boolean ? 1. : 0.), version);
    if ((std::holds_alternative<double>(leftValue) &&
         std::holds_alternative<QString>(rightValue)) ||
        (std::holds_alternative<QString>(leftValue) &&
         std::holds_alternative<double>(rightValue))) {
        const auto left = legacyNumber(leftValue, version);
        const auto right = legacyNumber(rightValue, version);
        return !std::isnan(left) && !std::isnan(right) && left == right;
    }
    return false;
}

/** SWF 5 calls valueOf even when both operands are objects. */
inline bool abstractEquals(const AvmValue &left, const AvmValue &right, uint8_t version) {
    if (version && version <= 5) {
        const auto lhs = numericPrimitive(left);
        const auto rhs = numericPrimitive(right);
        return abstractPrimitiveEquals(lhs, rhs, version);
    }
    return abstractPrimitiveEquals(left, right, version);
}

/** Apply the same-type equality used by AVM1 StrictEquals. */
inline bool strictEquals(const AvmValue &left, const AvmValue &right) {
    if (left.index() != right.index())
        return false;
    if (std::holds_alternative<std::monostate>(left) ||
        std::holds_alternative<std::nullptr_t>(left))
        return true;
    if (const auto lhs = std::get_if<double>(&left)) {
        const auto rhs = std::get<double>(right);
        return !std::isnan(*lhs) && !std::isnan(rhs) && *lhs == rhs;
    }
    if (const auto lhs = std::get_if<bool>(&left))
        return *lhs == std::get<bool>(right);
    if (const auto lhs = std::get_if<QString>(&left))
        return *lhs == std::get<QString>(right);
    if (const auto lhs = std::get_if<AvmObjectPtr>(&left))
        return *lhs == std::get<AvmObjectPtr>(right);
    if (const auto lhs = std::get_if<AvmCallablePtr>(&left))
        return *lhs == std::get<AvmCallablePtr>(right);
    return false;
}

/** Evaluate one supported AVM1 unary action using runtime object classification. */
template <typename IsMovieClip>
inline AvmValue evaluateUnary(const VmInstruction &instruction, AvmValue value,
                              IsMovieClip &&isMovieClip) {
    switch (instruction.sourceOpcode) {
    case 0x12:
        return !avm1ConditionTruthy(value, instruction.sourceVersion);
    case 0x18: {
        const auto number = legacyNumber(value, instruction.sourceVersion);
        return std::isfinite(number) ? std::trunc(number) : 0.;
    }
    case 0x14:
    case 0x31:
        return double(legacyString(value, instruction.sourceVersion).size());
    case 0x44:
        if (std::holds_alternative<std::monostate>(value))
            return QStringLiteral("undefined");
        if (std::holds_alternative<std::nullptr_t>(value))
            return QStringLiteral("object");
        if (std::holds_alternative<double>(value))
            return QStringLiteral("number");
        if (std::holds_alternative<bool>(value))
            return QStringLiteral("boolean");
        if (std::holds_alternative<QString>(value))
            return QStringLiteral("string");
        if (const auto object = std::get_if<AvmObjectPtr>(&value))
            return isMovieClip(*object) ? QStringLiteral("movieclip")
                                        : QStringLiteral("object");
        return QStringLiteral("function");
    case 0x4a:
        return legacyNumber(value, instruction.sourceVersion);
    case 0x4b:
        return legacyString(value, instruction.sourceVersion);
    case 0x50:
        return legacyNumber(value, instruction.sourceVersion) + 1.;
    case 0x51:
        return legacyNumber(value, instruction.sourceVersion) - 1.;
    default:
        return std::monostate{};
    }
}

/** Evaluate one supported AVM1 binary action using AVM1's left/right order. */
inline AvmValue evaluateBinary(const VmInstruction &instruction, AvmValue left,
                               AvmValue right) {
    switch (instruction.sourceOpcode) {
    case 0x0a:
        return legacyNumber(left, instruction.sourceVersion) +
               legacyNumber(right, instruction.sourceVersion);
    case 0x0b:
        return legacyNumber(left, instruction.sourceVersion) -
               legacyNumber(right, instruction.sourceVersion);
    case 0x0c:
        return legacyNumber(left, instruction.sourceVersion) *
               legacyNumber(right, instruction.sourceVersion);
    case 0x0d: {
        const auto first = legacyNumber(left, instruction.sourceVersion);
        const auto second = legacyNumber(right, instruction.sourceVersion);
        if (second == 0. && instruction.sourceVersion > 0 &&
            instruction.sourceVersion < 5)
            return QStringLiteral("#ERROR#");
        return first / second;
    }
    case 0x3f:
        return std::fmod(avmNumber(left), avmNumber(right));
    case 0x47: {
        const auto add2Primitive = [](const AvmValue &value) -> AvmValue {
            if (!std::holds_alternative<AvmObjectPtr>(value))
                return value;
            const auto primitive = numericPrimitive(value);
            return std::holds_alternative<AvmObjectPtr>(primitive)
                       ? AvmValue(avm1String(value))
                       : primitive;
        };
        const auto leftValue = add2Primitive(left);
        const auto rightValue = add2Primitive(right);
        if (std::holds_alternative<QString>(leftValue) ||
            std::holds_alternative<QString>(rightValue))
            return legacyString(leftValue, instruction.sourceVersion) +
                   legacyString(rightValue, instruction.sourceVersion);
        return legacyNumber(leftValue, instruction.sourceVersion) +
               legacyNumber(rightValue, instruction.sourceVersion);
    }
    case 0x60:
    case 0x61:
    case 0x62:
    case 0x63:
    case 0x64:
    case 0x65: {
        const auto lhs = uint32_t(toInt32(left, instruction.sourceVersion));
        const auto rhs = uint32_t(toInt32(right, instruction.sourceVersion));
        uint32_t bits = 0;
        const auto shift = rhs & 31u;
        switch (instruction.sourceOpcode) {
        case 0x60: bits = lhs & rhs; break;
        case 0x61: bits = lhs | rhs; break;
        case 0x62: bits = lhs ^ rhs; break;
        case 0x63: bits = lhs << shift; break;
        case 0x64:
            bits = lhs >> shift;
            if (shift && (lhs & 0x80000000u))
                bits |= UINT32_MAX << (32u - shift);
            break;
        case 0x65: return double(lhs >> shift);
        }
        const auto signedValue = bits < 0x80000000u
                                     ? int64_t(bits)
                                     : int64_t(bits) - int64_t(0x100000000ull);
        return double(signedValue);
    }
    case 0x21:
        return legacyString(left, instruction.sourceVersion) +
               legacyString(right, instruction.sourceVersion);
    case 0x0e: {
        // ActionEquals coerces the right operand first. ActionLess starts
        // with the left operand. User-defined valueOf observes this order.
        const auto rhs = legacyNumber(right, instruction.sourceVersion);
        return legacyNumber(left, instruction.sourceVersion) == rhs;
    }
    case 0x0f: {
        const auto lhs = legacyNumber(left, instruction.sourceVersion);
        return lhs < legacyNumber(right, instruction.sourceVersion);
    }
    case 0x10:
    case 0x11: {
        const bool lhs = avm1ConditionTruthy(left, instruction.sourceVersion);
        const bool rhs = avm1ConditionTruthy(right, instruction.sourceVersion);
        return instruction.sourceOpcode == 0x10 ? lhs && rhs : lhs || rhs;
    }
    case 0x13:
        return legacyString(left, instruction.sourceVersion) ==
               legacyString(right, instruction.sourceVersion);
    case 0x29:
        return legacyString(left, instruction.sourceVersion) <
               legacyString(right, instruction.sourceVersion);
    case 0x48: {
        const auto result = abstractLess(left, right, instruction.sourceVersion);
        return result ? AvmValue(*result) : AvmValue(std::monostate{});
    }
    case 0x49:
        return abstractEquals(left, right, instruction.sourceVersion);
    case 0x66:
        return strictEquals(left, right);
    case 0x67: {
        const auto result = abstractLess(right, left, instruction.sourceVersion);
        return result ? AvmValue(*result) : AvmValue(std::monostate{});
    }
    case 0x68:
        return legacyString(left, instruction.sourceVersion) >
               legacyString(right, instruction.sourceVersion);
    default:
        return std::monostate{};
    }
}

/** Evaluate AVM1 StringExtract while preserving its stack order and index rules. */
inline AvmValue evaluateTernary(const VmInstruction &instruction, AvmValue sourceValue,
                                AvmValue startValue, AvmValue countValue) {
    if (instruction.sourceOpcode != 0x15 && instruction.sourceOpcode != 0x35)
        return std::monostate{};
    const auto count = toInt32(countValue, instruction.sourceVersion);
    const auto oneBasedStart = toInt32(startValue, instruction.sourceVersion);
    const auto source = legacyString(sourceValue, instruction.sourceVersion);
    const auto start = std::clamp<qint64>(qint64(oneBasedStart) - 1, 0,
                                          source.size());
    const auto end = count < 0
                         ? qint64(source.size())
                         : std::min<qint64>(source.size(), start + qint64(count));
    return source.mid(qsizetype(start), qsizetype(end - start));
}

/** Execute a lowered AVM1 value action with shared stack effects. */
template <typename Pop, typename IsMovieClip>
inline bool executeValueOperation(const VmInstruction &instruction,
                                  std::vector<AvmValue> &stack, Pop &&pop,
                                  IsMovieClip &&isMovieClip) {
    if (instruction.source != VmSource::Avm1)
        return false;
    if (instruction.opcode == VmOpcode::TernaryOperation) {
        auto result = executeVmTernaryOperation(
            std::forward<Pop>(pop), [&](AvmValue source, AvmValue start, AvmValue count) {
                return evaluateTernary(instruction, std::move(source),
                                       std::move(start), std::move(count));
            });
        stack.push_back(std::move(result));
        return true;
    }
    if (instruction.opcode != VmOpcode::UnaryOperation &&
        instruction.opcode != VmOpcode::BinaryOperation)
        return false;
    const auto evaluateUnaryWithHost = [&](const VmInstruction &lowered,
                                           AvmValue value) {
        return evaluateUnary(lowered, std::move(value), isMovieClip);
    };
    return executeVmValueOperation(instruction, stack, std::forward<Pop>(pop),
                                   evaluateUnaryWithHost, evaluateBinary);
}

template <typename Pop>
inline bool executeValueOperation(const VmInstruction &instruction,
                                  std::vector<AvmValue> &stack, Pop &&pop) {
    return executeValueOperation(instruction, stack, std::forward<Pop>(pop),
                                 [](const AvmObjectPtr &) { return false; });
}

/** Lower and execute a source-specific fallback action through the same policy path. */
template <typename Pop, typename IsMovieClip>
inline bool executeValueOperation(uint8_t sourceOpcode, uint8_t sourceVersion,
                                  uint32_t sourceOffset,
                                  std::vector<AvmValue> &stack, Pop &&pop,
                                  IsMovieClip &&isMovieClip) {
    return executeValueOperation(
        lowerAvm1Action(sourceOpcode, sourceVersion, sourceOffset), stack,
        std::forward<Pop>(pop), std::forward<IsMovieClip>(isMovieClip));
}

template <typename Pop>
inline bool executeValueOperation(uint8_t sourceOpcode, uint8_t sourceVersion,
                                  uint32_t sourceOffset,
                                  std::vector<AvmValue> &stack, Pop &&pop) {
    return executeValueOperation(
        lowerAvm1Action(sourceOpcode, sourceVersion, sourceOffset), stack,
        std::forward<Pop>(pop));
}

/** Execute AVM1 variable stack effects while the runtime owns name resolution. */
template <typename Pop, typename LoadVariable, typename StoreVariable>
inline bool executeVariableOperation(const VmInstruction &instruction,
                                     std::vector<AvmValue> &stack, Pop &&pop,
                                     LoadVariable &&loadVariable,
                                     StoreVariable &&storeVariable) {
    if (instruction.source != VmSource::Avm1)
        return false;
    if (instruction.opcode == VmOpcode::LoadVariable) {
        auto name = legacyString(pop(), instruction.sourceVersion);
        stack.push_back(loadVariable(name));
        return true;
    }
    if (instruction.opcode == VmOpcode::StoreVariable) {
        auto value = pop();
        auto name = legacyString(pop(), instruction.sourceVersion);
        storeVariable(name, value);
        return true;
    }
    return false;
}

/** Execute AVM1 member stack effects while the runtime owns object behavior. */
template <typename Pop, typename GetMember, typename SetMember>
inline bool executeMemberOperation(const VmInstruction &instruction,
                                   std::vector<AvmValue> &stack, Pop &&pop,
                                   GetMember &&getMember,
                                   SetMember &&setMember) {
    if (instruction.source != VmSource::Avm1)
        return false;
    return nsr::executeVmMemberOperation(
        instruction, stack, std::forward<Pop>(pop),
        [&instruction](const AvmValue &value) {
            return legacyString(value, instruction.sourceVersion);
        },
        std::forward<GetMember>(getMember), std::forward<SetMember>(setMember));
}

/** Store the stack top in an AVM1 register without consuming it. */
template <typename Registers>
inline bool executeRegisterOperation(const VmInstruction &instruction,
                                     const std::vector<AvmValue> &stack,
                                     Registers &registers) {
    if (instruction.source != VmSource::Avm1 ||
        instruction.opcode != VmOpcode::StoreRegister)
        return false;
    if (stack.empty() || instruction.immediate >= registers.size())
        return false;
    registers[instruction.immediate] = stack.back();
    return true;
}

/** Pop the AVM1 random bound, push its result, and delegate PRNG state to the host. */
template <typename Pop, typename Generate>
inline bool executeRandomNumberOperation(const VmInstruction &instruction,
                                         std::vector<AvmValue> &stack, Pop &&pop,
                                         Generate &&generate) {
    if (instruction.source != VmSource::Avm1 ||
        instruction.opcode != VmOpcode::RandomNumberOperation)
        return false;
    const auto maximum = avmNumber(pop());
    stack.push_back(generate(maximum));
    return true;
}

/** Replace an AVM1 constant pool with strings decoded by the action front end. */
inline bool executeConstantPoolOperation(const VmInstruction &instruction,
                                         std::vector<AvmValue> &constantPool) {
    if (instruction.source != VmSource::Avm1 ||
        instruction.opcode != VmOpcode::LoadConstantPool)
        return false;
    constantPool.clear();
    constantPool.reserve(instruction.operands.size());
    for (const auto &operand : instruction.operands) {
        if (operand.kind != VmOperandKind::Literal) {
            constantPool.clear();
            return false;
        }
        if (const auto text = std::get_if<QString>(&operand.literal))
            constantPool.push_back(AvmValue(*text));
        else if (const auto number = std::get_if<double>(&operand.literal))
            constantPool.push_back(AvmValue(*number));
        else {
            constantPool.clear();
            return false;
        }
    }
    return true;
}

/** Execute AVM1 counted array/object initializers with shared operand order. */
template <typename Pop, typename NormalizeCount, typename Underflow,
          typename Create, typename SetElement, typename SetProperty, typename Finish>
inline bool executeLiteralInitializer(
    const VmInstruction &instruction, std::vector<AvmValue> &stack, Pop &&pop,
    NormalizeCount &&normalizeCount, Underflow &&underflow, Create &&create,
    SetElement &&setElement, SetProperty &&setProperty, Finish &&finish) {
    if (instruction.source != VmSource::Avm1 ||
        (instruction.opcode != VmOpcode::InitArray &&
         instruction.opcode != VmOpcode::InitObject))
        return false;
    const bool isArray = instruction.opcode == VmOpcode::InitArray;
    const auto count = normalizeCount(pop());
    if (!count) {
        stack.emplace_back(std::monostate{});
        return true;
    }
    if ((isArray && *count > stack.size()) ||
        (!isArray && *count > stack.size() / 2)) {
        underflow();
        return true;
    }
    auto target = create(instruction);
    if (isArray) {
        for (uint32_t index = 0; index < *count; ++index)
            setElement(target, index, pop());
    } else {
        for (uint32_t index = 0; index < *count; ++index) {
            auto value = pop();
            auto name = pop();
            setProperty(target, index, std::move(name), std::move(value));
        }
    }
    stack.push_back(finish(std::move(target), *count, isArray));
    return true;
}

} // namespace avm1vm
} // namespace nsr
