#pragma once

#include "avm_value.h"
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

namespace nsr {

/** Source front end that lowered an instruction into the portable VM layer. */
enum class VmSource : uint8_t { Avm1, Abc };

/** Canonical operations shared across bytecode front ends. */
enum class VmOpcode : uint8_t {
    SourceSpecific,
    Pop,
    Duplicate,
    Swap,
    PushLiteral,
    PushValues,
    ClearLocal,
    LoadLocal,
    StoreLocal,
    UpdateLocal,
    LoadScope,
    LoadGlobalScope,
    PushScope,
    PushWith,
    PopScope,
    ConstructArray,
    ConstructObject,
    InitArray,
    InitObject,
    LoadVariable,
    StoreVariable,
    DefineVariable,
    DefineVariableIfAbsent,
    EnumerateVariable,
    EnumerateValue,
    GetMember,
    SetMember,
    ReadDisplayProperty,
    WriteDisplayProperty,
    DeleteMember,
    DeleteProperty,
    ReadProperty,
    ReadNamedProperty,
    WriteNamedProperty,
    WriteProperty,
    ReturnValue,
    ReturnVoid,
    ReadSlot,
    WriteSlot,
    ReadGlobalSlot,
    WriteGlobalSlot,
    StoreRegister,
    LoadConstantPool,
    TimelineOperation,
    NavigationOperation,
    OfflineRequest,
    TraceOperation,
    RandomNumberOperation,
    ReadClock,
    WaitForFrame,
    WaitForFrame2,
    AudioOperation,
    UnaryOperation,
    BinaryOperation,
    TernaryOperation,
    BinaryExpansion,
    Jump,
    BranchIf,
    BranchIfTrue,
    BranchIfFalse,
    BranchTable,
};

/** Result of resolving a relative source branch against a decoded program. */
enum class VmBranchTarget : uint8_t { None, Instruction, End, Invalid, BeforeStart };
/** Outcome when applying a pre-resolved canonical instruction branch. */
enum class VmBranchResult : uint8_t { NotResolved, Taken, End, Invalid };
/** Outcome when dispatching canonical branch control flow. */
enum class VmControlFlowResult : uint8_t { NotApplicable, NotTaken, Taken, Failed };
/** Outcome when dispatching an instruction through the shared VM subset. */
enum class VmExecutionResult : uint8_t {
    SourceSpecific,
    Executed,
    ControlFlow,
    ReturnedValue,
    ReturnedVoid,
    Failed
};
/** Source operands resolved when pushed by the shared VM. */
enum class VmOperandKind : uint8_t { Literal, Register, Constant };

/** Decoded ActionPush item; dynamic register/pool lookups remain VM operands. */
struct VmOperand {
    VmOperandKind kind = VmOperandKind::Literal;
    AvmValue literal;
    uint16_t index = 0;
};

/** Canonical operation plus the bytecode location that produced it. */
struct VmInstruction {
    VmInstruction() = default;
    VmInstruction(VmOpcode opcodeValue, VmSource sourceValue, uint8_t versionValue,
                  uint8_t sourceOpcodeValue, uint32_t sourceOffsetValue)
        : opcode(opcodeValue), source(sourceValue), sourceVersion(versionValue),
          sourceOpcode(sourceOpcodeValue), sourceOffset(sourceOffsetValue) {}

    VmOpcode opcode = VmOpcode::SourceSpecific;
    VmSource source = VmSource::Avm1;
    uint8_t sourceVersion = 0;
    uint8_t sourceOpcode = 0;
    uint32_t sourceOffset = 0;
    VmBranchTarget branchTarget = VmBranchTarget::None;
    uint32_t branchTargetIndex = 0;
    /** Resolved ABC byte offset while dispatch still advances by byte offset. */
    uint32_t branchTargetOffset = 0;
    std::vector<VmOperand> operands;
    /** Front-end-resolved immediate used by canonical operand-bearing ops. */
    uint32_t immediate = 0;
    /** Small source-encoded operands retained by the immutable ABC stream. */
    std::array<uint32_t, 4> sourceOperands{};
    uint8_t sourceOperandCount = 0;
};

/** One immutable decoded instruction and its source-byte operand boundaries. */
struct VmInstructionSpan {
    VmInstruction instruction;
    uint32_t operandOffset = 0;
    uint32_t nextOffset = 0;
    uint32_t branchTableOffset = 0;
    uint32_t branchTableCount = 0;
};

/** Apply a validated instruction-index branch without decoding source offsets. */
inline VmBranchResult applyVmBranchTarget(const VmInstruction &instruction,
                                          std::size_t instructionCount,
                                          std::size_t &instructionIndex) {
    if (instruction.branchTarget == VmBranchTarget::End) {
        instructionIndex = instructionCount;
        return VmBranchResult::End;
    }
    if (instruction.branchTarget != VmBranchTarget::Instruction)
        return VmBranchResult::NotResolved;
    if (instruction.branchTargetIndex >= instructionCount)
        return VmBranchResult::Invalid;
    instructionIndex = instruction.branchTargetIndex;
    return VmBranchResult::Taken;
}

/** Decide whether a canonical conditional branch accepts its source condition. */
inline bool vmBranchConditionMet(VmOpcode opcode, bool condition) {
    switch (opcode) {
    case VmOpcode::BranchIf:
    case VmOpcode::BranchIfTrue:
        return condition;
    case VmOpcode::BranchIfFalse:
        return !condition;
    case VmOpcode::SourceSpecific:
    case VmOpcode::Pop:
    case VmOpcode::Duplicate:
    case VmOpcode::Swap:
    case VmOpcode::PushValues:
    case VmOpcode::PushLiteral:
    case VmOpcode::UnaryOperation:
    case VmOpcode::BinaryOperation:
    case VmOpcode::TernaryOperation:
    case VmOpcode::BinaryExpansion:
    case VmOpcode::ClearLocal:
    case VmOpcode::LoadLocal:
    case VmOpcode::StoreLocal:
    case VmOpcode::UpdateLocal:
    case VmOpcode::LoadScope:
    case VmOpcode::LoadGlobalScope:
    case VmOpcode::PushScope:
    case VmOpcode::PushWith:
    case VmOpcode::PopScope:
    case VmOpcode::ConstructArray:
    case VmOpcode::ConstructObject:
    case VmOpcode::InitArray:
    case VmOpcode::InitObject:
    case VmOpcode::LoadVariable:
    case VmOpcode::StoreVariable:
    case VmOpcode::DefineVariable:
    case VmOpcode::DefineVariableIfAbsent:
    case VmOpcode::EnumerateVariable:
    case VmOpcode::EnumerateValue:
    case VmOpcode::GetMember:
    case VmOpcode::SetMember:
    case VmOpcode::ReadDisplayProperty:
    case VmOpcode::WriteDisplayProperty:
    case VmOpcode::DeleteMember:
    case VmOpcode::DeleteProperty:
    case VmOpcode::ReadProperty:
    case VmOpcode::ReadNamedProperty:
    case VmOpcode::WriteNamedProperty:
    case VmOpcode::WriteProperty:
    case VmOpcode::ReturnValue:
    case VmOpcode::ReturnVoid:
    case VmOpcode::ReadSlot:
    case VmOpcode::WriteSlot:
    case VmOpcode::ReadGlobalSlot:
    case VmOpcode::WriteGlobalSlot:
    case VmOpcode::StoreRegister:
    case VmOpcode::LoadConstantPool:
    case VmOpcode::TimelineOperation:
    case VmOpcode::NavigationOperation:
    case VmOpcode::OfflineRequest:
    case VmOpcode::TraceOperation:
    case VmOpcode::RandomNumberOperation:
    case VmOpcode::ReadClock:
    case VmOpcode::WaitForFrame:
    case VmOpcode::WaitForFrame2:
    case VmOpcode::AudioOperation:
    case VmOpcode::Jump:
        return false;
    case VmOpcode::BranchTable:
        return false;
    }
    return false;
}

/** Apply canonical branch polarity, delegating target resolution to the front end. */
template <typename ApplyBranch>
inline VmControlFlowResult executeVmControlFlow(const VmInstruction &instruction,
                                               bool condition,
                                               ApplyBranch &&applyBranch) {
    switch (instruction.opcode) {
    case VmOpcode::Jump:
        return applyBranch(instruction) ? VmControlFlowResult::Taken
                                        : VmControlFlowResult::Failed;
    case VmOpcode::BranchIf:
    case VmOpcode::BranchIfTrue:
    case VmOpcode::BranchIfFalse:
        if (!vmBranchConditionMet(instruction.opcode, condition))
            return VmControlFlowResult::NotTaken;
        return applyBranch(instruction) ? VmControlFlowResult::Taken
                                        : VmControlFlowResult::Failed;
    case VmOpcode::SourceSpecific:
    case VmOpcode::Pop:
    case VmOpcode::Duplicate:
    case VmOpcode::Swap:
    case VmOpcode::PushLiteral:
    case VmOpcode::PushValues:
    case VmOpcode::UnaryOperation:
    case VmOpcode::BinaryOperation:
    case VmOpcode::TernaryOperation:
    case VmOpcode::BinaryExpansion:
    case VmOpcode::BranchTable:
    case VmOpcode::ClearLocal:
    case VmOpcode::LoadLocal:
    case VmOpcode::StoreLocal:
    case VmOpcode::UpdateLocal:
    case VmOpcode::LoadScope:
    case VmOpcode::LoadGlobalScope:
    case VmOpcode::PushScope:
    case VmOpcode::PushWith:
    case VmOpcode::PopScope:
    case VmOpcode::ConstructArray:
    case VmOpcode::ConstructObject:
    case VmOpcode::InitArray:
    case VmOpcode::InitObject:
    case VmOpcode::LoadVariable:
    case VmOpcode::StoreVariable:
    case VmOpcode::DefineVariable:
    case VmOpcode::DefineVariableIfAbsent:
    case VmOpcode::EnumerateVariable:
    case VmOpcode::EnumerateValue:
    case VmOpcode::GetMember:
    case VmOpcode::SetMember:
    case VmOpcode::ReadDisplayProperty:
    case VmOpcode::WriteDisplayProperty:
    case VmOpcode::DeleteMember:
    case VmOpcode::DeleteProperty:
    case VmOpcode::ReadProperty:
    case VmOpcode::ReadNamedProperty:
    case VmOpcode::WriteNamedProperty:
    case VmOpcode::WriteProperty:
    case VmOpcode::ReturnValue:
    case VmOpcode::ReturnVoid:
    case VmOpcode::ReadSlot:
    case VmOpcode::WriteSlot:
    case VmOpcode::ReadGlobalSlot:
    case VmOpcode::WriteGlobalSlot:
    case VmOpcode::StoreRegister:
    case VmOpcode::LoadConstantPool:
    case VmOpcode::TimelineOperation:
    case VmOpcode::NavigationOperation:
    case VmOpcode::OfflineRequest:
    case VmOpcode::TraceOperation:
    case VmOpcode::RandomNumberOperation:
    case VmOpcode::ReadClock:
    case VmOpcode::WaitForFrame:
    case VmOpcode::WaitForFrame2:
    case VmOpcode::AudioOperation:
        return VmControlFlowResult::NotApplicable;
    }
    return VmControlFlowResult::NotApplicable;
}

/** Lower the current shared AVM1 subset into canonical VM operations. */
inline VmInstruction lowerAvm1Action(uint8_t opcode, uint8_t swfVersion,
                                     uint32_t offset) {
    VmOpcode lowered = VmOpcode::SourceSpecific;
    switch (opcode) {
    case 0x26:
        lowered = VmOpcode::TraceOperation;
        break;
    case 0x30:
        lowered = VmOpcode::RandomNumberOperation;
        break;
    case 0x34:
        lowered = VmOpcode::ReadClock;
        break;
    case 0x8a:
        lowered = VmOpcode::WaitForFrame;
        break;
    case 0x8d:
        lowered = VmOpcode::WaitForFrame2;
        break;
    case 0x09:
        lowered = VmOpcode::AudioOperation;
        break;
    case 0x22:
        lowered = VmOpcode::ReadDisplayProperty;
        break;
    case 0x23:
        lowered = VmOpcode::WriteDisplayProperty;
        break;
    case 0x1c:
        lowered = VmOpcode::LoadVariable;
        break;
    case 0x1d:
        lowered = VmOpcode::StoreVariable;
        break;
    case 0x3c:
        lowered = VmOpcode::DefineVariable;
        break;
    case 0x41:
        lowered = VmOpcode::DefineVariableIfAbsent;
        break;
    case 0x46:
        lowered = VmOpcode::EnumerateVariable;
        break;
    case 0x55:
        lowered = VmOpcode::EnumerateValue;
        break;
    case 0x3e:
        lowered = VmOpcode::ReturnValue;
        break;
    case 0x42:
        lowered = VmOpcode::InitArray;
        break;
    case 0x43:
        lowered = VmOpcode::InitObject;
        break;
    case 0x4e:
        lowered = VmOpcode::GetMember;
        break;
    case 0x4f:
        lowered = VmOpcode::SetMember;
        break;
    case 0x9f:
        lowered = VmOpcode::NavigationOperation;
        break;
    case 0x9a:
        lowered = VmOpcode::OfflineRequest;
        break;
    case 0x04:
    case 0x05:
    case 0x06:
    case 0x07:
        lowered = VmOpcode::TimelineOperation;
        break;
    case 0x0a:
    case 0x0b:
    case 0x0c:
    case 0x0d:
    case 0x0e:
    case 0x0f:
    case 0x10:
    case 0x11:
    case 0x13:
    case 0x21:
    case 0x29:
    case 0x3f:
    case 0x47:
    case 0x48:
    case 0x49:
    case 0x60:
    case 0x61:
    case 0x62:
    case 0x63:
    case 0x64:
    case 0x65:
    case 0x66:
    case 0x67:
    case 0x68:
        lowered = VmOpcode::BinaryOperation;
        break;
    case 0x12:
    case 0x18:
    case 0x14:
    case 0x31:
    case 0x44:
    case 0x4a:
    case 0x4b:
    case 0x50:
    case 0x51:
        lowered = VmOpcode::UnaryOperation;
        break;
    case 0x15:
    case 0x35:
        lowered = VmOpcode::TernaryOperation;
        break;
    case 0x17: lowered = VmOpcode::Pop; break;
    case 0x87: lowered = VmOpcode::StoreRegister; break;
    case 0x4c: lowered = VmOpcode::Duplicate; break;
    case 0x4d: lowered = VmOpcode::Swap; break;
    case 0x99: lowered = VmOpcode::Jump; break;
    case 0x9d: lowered = VmOpcode::BranchIf; break;
    default: break;
    }
    return {lowered, VmSource::Avm1, swfVersion, opcode, offset};
}

/** Lower one ABC literal value to a canonical inline PushLiteral instruction. */
inline VmInstruction lowerAbcLiteralPush(uint8_t opcode, uint32_t offset) {
    return {VmOpcode::PushLiteral, VmSource::Abc, 0, opcode, offset};
}

/** Classify an ABC opcode without constructing per-instruction operand storage. */
inline VmOpcode lowerAbcOpcode(uint8_t opcode) {
    switch (opcode) {
    case 0x20:
    case 0x21:
    case 0x22:
    case 0x24:
    case 0x25:
    case 0x26:
    case 0x27:
    case 0x28:
    case 0x2c:
    case 0x2d:
    case 0x2e:
    case 0x2f:
    case 0x31:
    case 0x33:
    case 0x34:
    case 0x54:
        return VmOpcode::PushLiteral;
    default: break;
    }
    VmOpcode lowered = VmOpcode::SourceSpecific;
    switch (opcode) {
    case 0x04:
        lowered = VmOpcode::ReadNamedProperty;
        break;
    case 0x05:
        lowered = VmOpcode::WriteNamedProperty;
        break;
    case 0x61:
    case 0x68:
        lowered = VmOpcode::WriteProperty;
        break;
    case 0x66:
        lowered = VmOpcode::ReadProperty;
        break;
    case 0x47:
        lowered = VmOpcode::ReturnVoid;
        break;
    case 0x48:
        lowered = VmOpcode::ReturnValue;
        break;
    case 0x50:
    case 0x51:
    case 0x52:
    case 0x70:
    case 0x71:
    case 0x72:
    case 0x73:
    case 0x74:
    case 0x75:
    case 0x76:
    case 0x79:
    case 0x7a:
    case 0x7b:
    case 0x81:
    case 0x83:
    case 0x84:
    case 0x85:
    case 0x88:
    case 0x95:
    case 0x8f:
    case 0x90:
    case 0x91:
    case 0x93:
    case 0x96:
    case 0x97:
    case 0xc0:
    case 0xc1:
    case 0xc4:
    case 0xb2:
    case 0xdf:
    case 0xe0:
    case 0xe1:
    case 0xe2:
    case 0xe3:
    case 0xe4:
    case 0xe5:
    case 0xe8:
        lowered = VmOpcode::UnaryOperation;
        break;
    case 0x08:
        lowered = VmOpcode::ClearLocal;
        break;
    case 0x42:
        lowered = VmOpcode::InitArray;
        break;
    case 0x43:
        lowered = VmOpcode::InitObject;
        break;
    case 0x6c:
    case 0xdb:
        lowered = VmOpcode::ReadSlot;
        break;
    case 0x6d:
    case 0xdc:
        lowered = VmOpcode::WriteSlot;
        break;
    case 0x69:
        lowered = VmOpcode::SetMember;
        break;
    case 0x6b:
        lowered = VmOpcode::DeleteMember;
        break;
    case 0x6a:
        lowered = VmOpcode::DeleteProperty;
        break;
    case 0x6e:
    case 0xdd:
        lowered = VmOpcode::ReadGlobalSlot;
        break;
    case 0x6f:
    case 0xde:
        lowered = VmOpcode::WriteGlobalSlot;
        break;
    case 0x56:
        lowered = VmOpcode::ConstructArray;
        break;
    case 0x55:
        lowered = VmOpcode::ConstructObject;
        break;
    case 0x1c:
        lowered = VmOpcode::PushWith;
        break;
    case 0x1d:
        lowered = VmOpcode::PopScope;
        break;
    case 0x30:
        lowered = VmOpcode::PushScope;
        break;
    case 0x65:
    case 0x67:
    case 0xd9:
        lowered = VmOpcode::LoadScope;
        break;
    case 0x64:
    case 0xd8:
        lowered = VmOpcode::LoadGlobalScope;
        break;
    case 0x62:
    case 0xd0:
    case 0xd1:
    case 0xd2:
    case 0xd3:
        lowered = VmOpcode::LoadLocal;
        break;
    case 0x92:
    case 0x94:
    case 0xc2:
    case 0xc3:
    case 0xeb:
    case 0xed:
        lowered = VmOpcode::UpdateLocal;
        break;
    case 0x63:
    case 0xd4:
    case 0xd5:
    case 0xd6:
    case 0xd7:
        lowered = VmOpcode::StoreLocal;
        break;
    case 0x9a:
    case 0x9b:
    case 0x9c:
    case 0x9d:
    case 0x9e:
    case 0x9f:
    case 0xa0:
    case 0xa1:
    case 0xa2:
    case 0xa3:
    case 0xa4:
    case 0xa5:
    case 0xa6:
    case 0xa7:
    case 0xa8:
    case 0xa9:
    case 0xaa:
    case 0xab:
    case 0xac:
    case 0xad:
    case 0xae:
    case 0xaf:
    case 0xb0:
    case 0xb1:
    case 0xb3:
    case 0xb4:
    case 0x1e:
    case 0x23:
    case 0x98:
    case 0x87:
    case 0xb5:
    case 0xb6:
    case 0xb7:
    case 0xb8:
    case 0xb9:
    case 0xc5:
    case 0xc6:
    case 0xc7:
    case 0xe9:
    case 0xea:
        lowered = VmOpcode::BinaryOperation;
        break;
    case 0x1f: lowered = VmOpcode::BinaryExpansion; break;
    case 0x29: lowered = VmOpcode::Pop; break;
    case 0x2a: lowered = VmOpcode::Duplicate; break;
    case 0x2b: lowered = VmOpcode::Swap; break;
    case 0x10: lowered = VmOpcode::Jump; break;
    case 0x11: lowered = VmOpcode::BranchIfTrue; break;
    case 0x12: lowered = VmOpcode::BranchIfFalse; break;
    case 0x0c:
    case 0x0d:
    case 0x0e:
    case 0x0f:
    case 0x13:
    case 0x14:
    case 0x15:
    case 0x16:
    case 0x17:
    case 0x18:
    case 0x19:
    case 0x1a:
        lowered = VmOpcode::BranchIf;
        break;
    case 0x1b: lowered = VmOpcode::BranchTable; break;
    default: break;
    }
    return lowered;
}

/** Identify an ABC compact getlocal/setlocal opcode. */
inline bool isAbcCompactLocalOpcode(uint8_t opcode) {
    return (opcode >= 0xd0 && opcode <= 0xd7);
}

/** Return the local index encoded by a compact local opcode. */
inline uint32_t abcCompactLocalIndex(uint8_t opcode) {
    return opcode <= 0xd3 ? uint32_t(opcode - 0xd0)
                          : uint32_t(opcode - 0xd4);
}

/** Lower the audited ABC stack subset and retain the bytecode source location. */
inline VmInstruction lowerAbcInstruction(uint8_t opcode, uint32_t offset) {
    VmInstruction instruction{lowerAbcOpcode(opcode), VmSource::Abc, 0, opcode, offset};
    if (isAbcCompactLocalOpcode(opcode))
        instruction.immediate = abcCompactLocalIndex(opcode);
    return instruction;
}

/**
 * Preclassify ABC byte values by byte offset for immutable per-method dispatch
 * metadata. Front ends may read this table only after establishing that an
 * offset is an instruction start; bytes inside operands are deliberately not
 * decoded here.
 */
inline std::vector<VmOpcode> lowerAbcOpcodeTable(const uint8_t *code,
                                                std::size_t size) {
    std::vector<VmOpcode> opcodes(size, VmOpcode::SourceSpecific);
    if (!code)
        return opcodes;
    for (std::size_t offset = 0; offset < size; ++offset)
        opcodes[offset] = lowerAbcOpcode(code[offset]);
    return opcodes;
}

/** Rebuild a canonical instruction from immutable classification and source location. */
inline VmInstruction lowerAbcInstruction(VmOpcode opcode, uint8_t sourceOpcode,
                                         uint32_t offset) {
    VmInstruction instruction{opcode, VmSource::Abc, 0, sourceOpcode, offset};
    if (isAbcCompactLocalOpcode(sourceOpcode))
        instruction.immediate = abcCompactLocalIndex(sourceOpcode);
    return instruction;
}

/** Select the default or indexed case entry for a canonical branch table. */
inline std::optional<std::size_t> vmBranchTableEntry(
    const VmInstruction &instruction, int64_t selector, std::size_t caseCount) {
    if (instruction.opcode != VmOpcode::BranchTable)
        return {};
    if (selector < 0 || uint64_t(selector) > caseCount ||
        uint64_t(selector) >= std::numeric_limits<std::size_t>::max())
        return std::size_t(0);
    return std::size_t(selector) + 1;
}

/** Execute one portable stack operation; false indicates underflow or a non-stack opcode. */
inline bool executeVmStackOperation(VmOpcode opcode, std::vector<AvmValue> &stack,
                                    bool duplicateEmptyAsUndefined = false) {
    switch (opcode) {
    case VmOpcode::Pop:
        if (stack.empty())
            return false;
        stack.pop_back();
        return true;
    case VmOpcode::Duplicate:
        if (stack.empty()) {
            if (!duplicateEmptyAsUndefined)
                return false;
            stack.emplace_back(std::monostate{});
            stack.emplace_back(std::monostate{});
            return true;
        }
        stack.push_back(stack.back());
        return true;
    case VmOpcode::Swap:
        if (stack.size() < 2)
            return false;
        std::iter_swap(stack.end() - 1, stack.end() - 2);
        return true;
    case VmOpcode::SourceSpecific:
    case VmOpcode::PushLiteral:
    case VmOpcode::UnaryOperation:
    case VmOpcode::BinaryOperation:
    case VmOpcode::TernaryOperation:
    case VmOpcode::BinaryExpansion:
    case VmOpcode::ClearLocal:
    case VmOpcode::LoadLocal:
    case VmOpcode::StoreLocal:
    case VmOpcode::UpdateLocal:
    case VmOpcode::LoadScope:
    case VmOpcode::LoadGlobalScope:
    case VmOpcode::PushScope:
    case VmOpcode::PushWith:
    case VmOpcode::PopScope:
    case VmOpcode::ConstructArray:
    case VmOpcode::ConstructObject:
    case VmOpcode::InitArray:
    case VmOpcode::InitObject:
    case VmOpcode::LoadVariable:
    case VmOpcode::StoreVariable:
    case VmOpcode::DefineVariable:
    case VmOpcode::DefineVariableIfAbsent:
    case VmOpcode::EnumerateVariable:
    case VmOpcode::EnumerateValue:
    case VmOpcode::GetMember:
    case VmOpcode::SetMember:
    case VmOpcode::ReadDisplayProperty:
    case VmOpcode::WriteDisplayProperty:
    case VmOpcode::DeleteMember:
    case VmOpcode::DeleteProperty:
    case VmOpcode::ReadProperty:
    case VmOpcode::ReadNamedProperty:
    case VmOpcode::WriteNamedProperty:
    case VmOpcode::WriteProperty:
    case VmOpcode::ReturnValue:
    case VmOpcode::ReturnVoid:
    case VmOpcode::ReadSlot:
    case VmOpcode::WriteSlot:
    case VmOpcode::ReadGlobalSlot:
    case VmOpcode::WriteGlobalSlot:
    case VmOpcode::StoreRegister:
    case VmOpcode::LoadConstantPool:
    case VmOpcode::TimelineOperation:
    case VmOpcode::NavigationOperation:
    case VmOpcode::OfflineRequest:
    case VmOpcode::TraceOperation:
    case VmOpcode::RandomNumberOperation:
    case VmOpcode::ReadClock:
    case VmOpcode::WaitForFrame:
    case VmOpcode::WaitForFrame2:
    case VmOpcode::AudioOperation:
    case VmOpcode::PushValues:
    case VmOpcode::Jump:
    case VmOpcode::BranchIf:
    case VmOpcode::BranchIfTrue:
    case VmOpcode::BranchIfFalse:
    case VmOpcode::BranchTable:
        return false;
    }
    return false;
}

/** Pop binary operands in source order and evaluate them with dialect policy. */
template <typename Pop, typename Evaluate>
inline decltype(auto) executeVmBinaryOperation(Pop &&pop, Evaluate &&evaluate) {
    auto right = pop();
    auto left = pop();
    return evaluate(std::move(left), std::move(right));
}

/** Pop three source-ordered operands and evaluate a shared ternary operation. */
template <typename Pop, typename Evaluate>
inline decltype(auto) executeVmTernaryOperation(Pop &&pop, Evaluate &&evaluate) {
    auto third = pop();
    auto second = pop();
    auto first = pop();
    return evaluate(std::move(first), std::move(second), std::move(third));
}

/** Pop two operands and push three results for canonical expanding operations. */
template <typename Pop, typename Evaluate>
inline bool executeVmBinaryExpansion(const VmInstruction &instruction,
                                     std::vector<AvmValue> &stack, Pop &&pop,
                                     Evaluate &&evaluate) {
    if (instruction.opcode != VmOpcode::BinaryExpansion)
        return false;
    auto right = pop();
    auto left = pop();
    auto results = evaluate(instruction, std::move(left), std::move(right));
    for (auto &result : results)
        stack.push_back(std::move(result));
    return true;
}

/** Pop a counted operand sequence directly into a source-created array value. */
template <typename Pop, typename Create, typename SetElement, typename Finish>
inline bool executeVmArrayConstruction(const VmInstruction &instruction,
                                       std::vector<AvmValue> &stack, Pop &&pop,
                                       Create &&create, SetElement &&setElement,
                                       Finish &&finish) {
    if (instruction.opcode != VmOpcode::ConstructArray)
        return false;
    auto array = create(instruction);
    for (uint32_t index = 0; index < instruction.immediate; ++index)
        setElement(array, index, instruction.immediate, pop());
    stack.push_back(finish(std::move(array), instruction.immediate));
    return true;
}

/** Pop counted name/value pairs and delegate source-specific object creation. */
template <typename Pop, typename Create, typename SetProperty, typename Finish>
inline bool executeVmObjectConstruction(const VmInstruction &instruction,
                                        std::vector<AvmValue> &stack, Pop &&pop,
                                        Create &&create, SetProperty &&setProperty,
                                        Finish &&finish) {
    if (instruction.opcode != VmOpcode::ConstructObject)
        return false;
    auto object = create(instruction);
    for (uint32_t index = 0; index < instruction.immediate; ++index) {
        auto value = pop();
        auto name = pop();
        setProperty(object, index, std::move(name), std::move(value));
    }
    stack.push_back(finish(std::move(object), instruction.immediate));
    return true;
}

/** Pop a counted call-argument sequence while restoring source argument order. */
template <typename Pop>
inline std::vector<AvmValue> popVmArguments(uint32_t count, Pop &&pop) {
    std::vector<AvmValue> arguments(count);
    for (auto it = arguments.rbegin(); it != arguments.rend(); ++it)
        *it = pop();
    return arguments;
}

/** Pop counted arguments in AVM1's existing top-of-stack-first order. */
template <typename Pop>
inline std::vector<AvmValue> popVmArgumentsInPopOrder(uint32_t count, Pop &&pop) {
    std::vector<AvmValue> arguments;
    arguments.reserve(count);
    for (uint32_t index = 0; index < count; ++index)
        arguments.push_back(pop());
    return arguments;
}

/** Apply local stack effects while the dialect owns local storage. */
template <typename LoadLocal, typename StoreLocal, typename ClearLocal>
inline bool executeVmLocalOperation(const VmInstruction &instruction,
                                    std::vector<AvmValue> &stack,
                                    LoadLocal &&loadLocal,
                                    StoreLocal &&storeLocal,
                                    ClearLocal &&clearLocal) {
    switch (instruction.opcode) {
    case VmOpcode::ClearLocal:
        return clearLocal(instruction.immediate);
    case VmOpcode::LoadLocal: {
        auto value = loadLocal(instruction.immediate);
        if (!value)
            return false;
        stack.push_back(std::move(*value));
        return true;
    }
    case VmOpcode::StoreLocal:
        if (stack.empty() ||
            !storeLocal(instruction.immediate, std::move(stack.back())))
            return false;
        stack.pop_back();
        return true;
    default:
        return false;
    }
}

/** Share dynamic member stack order while front ends retain name/object policy. */
template <typename Pop, typename ToName, typename GetMember, typename SetMember>
inline bool executeVmMemberOperation(const VmInstruction &instruction,
                                     std::vector<AvmValue> &stack, Pop &&pop,
                                     ToName &&toName, GetMember &&getMember,
                                     SetMember &&setMember) {
    switch (instruction.opcode) {
    case VmOpcode::GetMember: {
        auto name = toName(pop());
        auto target = pop();
        stack.push_back(getMember(std::move(target), name));
        return true;
    }
    case VmOpcode::SetMember: {
        auto value = pop();
        auto name = toName(pop());
        auto target = pop();
        setMember(std::move(target), name, std::move(value));
        return true;
    }
    default:
        return false;
    }
}

/** Share late-bound delete stack order while retaining host removal policy. */
template <typename Pop, typename ToName, typename DeleteMember>
inline bool executeVmDeleteMember(const VmInstruction &instruction,
                                  std::vector<AvmValue> &stack, Pop &&pop,
                                  ToName &&toName, DeleteMember &&deleteMember) {
    if (instruction.opcode != VmOpcode::DeleteMember)
        return false;
    auto key = pop();
    auto name = toName(key);
    auto target = pop();
    stack.push_back(deleteMember(std::move(target), key, name));
    return true;
}

/** Share receiver extraction and Boolean result placement for named deletion. */
template <typename Pop, typename DeleteProperty>
inline bool executeVmDeleteProperty(const VmInstruction &instruction,
                                    std::vector<AvmValue> &stack, Pop &&pop,
                                    DeleteProperty &&deleteProperty) {
    if (instruction.opcode != VmOpcode::DeleteProperty)
        return false;
    auto receiver = pop();
    stack.push_back(deleteProperty(std::move(receiver), instruction.immediate));
    return true;
}

/** Share stack order for indexed named-property reads and writes. */
template <typename Pop, typename ReadProperty, typename WriteProperty>
inline bool executeVmNamedPropertyOperation(const VmInstruction &instruction,
                                            std::vector<AvmValue> &stack,
                                            Pop &&pop, ReadProperty &&readProperty,
                                            WriteProperty &&writeProperty) {
    switch (instruction.opcode) {
    case VmOpcode::ReadNamedProperty: {
        auto receiver = pop();
        stack.push_back(readProperty(std::move(receiver), instruction.immediate));
        return true;
    }
    case VmOpcode::WriteNamedProperty: {
        auto value = pop();
        auto receiver = pop();
        writeProperty(std::move(receiver), instruction.immediate, std::move(value));
        return true;
    }
    default:
        return false;
    }
}

/** Share named-property write order and preserve source-supplied empty-stack defaults. */
template <typename Pop, typename EmptyValue, typename EmptyReceiver,
          typename WriteProperty>
inline bool executeVmPropertyWrite(const VmInstruction &instruction,
                                   std::vector<AvmValue> &stack, Pop &&pop,
                                   EmptyValue &&emptyValue,
                                   EmptyReceiver &&emptyReceiver,
                                   WriteProperty &&writeProperty) {
    if (instruction.opcode != VmOpcode::WriteProperty)
        return false;
    auto value = stack.empty() ? emptyValue() : pop();
    auto receiver = stack.empty() ? emptyReceiver() : pop();
    writeProperty(std::move(receiver), instruction.immediate, std::move(value));
    return true;
}

/** Share indexed-property read order while keeping AVM2 lookup policy in its host. */
template <typename Pop, typename ReadProperty>
inline bool executeVmPropertyRead(const VmInstruction &instruction,
                                  std::vector<AvmValue> &stack, Pop &&pop,
                                  ReadProperty &&readProperty) {
    if (instruction.opcode != VmOpcode::ReadProperty)
        return false;
    auto receiver = pop();
    auto result = readProperty(std::move(receiver), instruction.immediate);
    stack.push_back(std::move(result));
    return true;
}

/** Share AVM1 indexed display-property stack order while retaining host policy. */
template <typename Pop, typename ReadProperty, typename WriteProperty>
inline bool executeVmDisplayPropertyOperation(const VmInstruction &instruction,
                                              std::vector<AvmValue> &stack,
                                              Pop &&pop,
                                              ReadProperty &&readProperty,
                                              WriteProperty &&writeProperty) {
    switch (instruction.opcode) {
    case VmOpcode::ReadDisplayProperty: {
        auto index = pop();
        auto target = pop();
        stack.push_back(readProperty(std::move(target), std::move(index)));
        return true;
    }
    case VmOpcode::WriteDisplayProperty: {
        auto value = pop();
        auto index = pop();
        auto target = pop();
        writeProperty(std::move(target), std::move(index), std::move(value));
        return true;
    }
    default:
        return false;
    }
}

/** Share AVM1 local-definition pop order while leaving scope policy to its host. */
template <typename Pop, typename Define, typename DefineIfAbsent>
inline bool executeVmLocalDefinition(const VmInstruction &instruction, Pop &&pop,
                                     Define &&define,
                                     DefineIfAbsent &&defineIfAbsent) {
    switch (instruction.opcode) {
    case VmOpcode::DefineVariable: {
        auto value = pop();
        auto name = pop();
        define(std::move(name), std::move(value));
        return true;
    }
    case VmOpcode::DefineVariableIfAbsent:
        defineIfAbsent(pop());
        return true;
    default:
        return false;
    }
}

/** Share AVM1 enumeration operand selection while leaving lookup/filtering to its host. */
template <typename Pop, typename ResolveVariable, typename Enumerate>
inline bool executeVmEnumeration(const VmInstruction &instruction, Pop &&pop,
                                 ResolveVariable &&resolveVariable,
                                 Enumerate &&enumerate) {
    switch (instruction.opcode) {
    case VmOpcode::EnumerateVariable: {
        auto name = pop();
        enumerate(resolveVariable(std::move(name)));
        return true;
    }
    case VmOpcode::EnumerateValue:
        enumerate(pop());
        return true;
    default:
        return false;
    }
}

/** Push a host-provided clock value for the shared AVM1 GetTime operation. */
template <typename ReadClock>
inline bool executeVmReadClock(const VmInstruction &instruction,
                               std::vector<AvmValue> &stack,
                               ReadClock &&readClock) {
    if (instruction.opcode != VmOpcode::ReadClock)
        return false;
    stack.push_back(readClock());
    return true;
}

/** Share AVM1 WaitForFrame stack effects while the host reports frame readiness. */
template <typename Pop, typename FrameReady>
inline bool executeVmWaitForFrame(const VmInstruction &instruction, Pop &&pop,
                                  FrameReady &&frameReady) {
    switch (instruction.opcode) {
    case VmOpcode::WaitForFrame:
        frameReady(instruction);
        return true;
    case VmOpcode::WaitForFrame2:
        (void)pop();
        frameReady(instruction);
        return true;
    default:
        return false;
    }
}

/** Pop the dynamic operand for AVM1 navigation actions before host resolution. */
template <typename Pop, typename ApplyNavigation>
inline bool executeVmNavigationOperand(const VmInstruction &instruction,
                                       Pop &&pop,
                                       ApplyNavigation &&applyNavigation) {
    if (instruction.opcode != VmOpcode::NavigationOperation ||
        (instruction.sourceOpcode != 0x20 && instruction.sourceOpcode != 0x9f))
        return false;
    auto operand = pop();
    applyNavigation(instruction, std::move(operand));
    return true;
}

/** Pop AVM1 GetURL2's URL/target operands before handing the offline policy over. */
template <typename Pop, typename IgnoreRequest>
inline bool executeVmOfflineRequest(const VmInstruction &instruction, Pop &&pop,
                                    IgnoreRequest &&ignoreRequest) {
    if (instruction.opcode != VmOpcode::OfflineRequest ||
        instruction.sourceOpcode != 0x9a)
        return false;
    auto target = pop();
    auto url = pop();
    ignoreRequest(instruction, std::move(url), std::move(target));
    return true;
}

/** Apply an indexed increment/decrement while retaining source numeric policy. */
template <typename LoadLocal, typename StoreLocal, typename ToNumber,
          typename ToInt32, typename Int32Result>
inline bool executeVmLocalUpdate(const VmInstruction &instruction,
                                 LoadLocal &&loadLocal, StoreLocal &&storeLocal,
                                 ToNumber &&toNumber, ToInt32 &&toInt32,
                                 Int32Result &&int32Result) {
    if (instruction.opcode != VmOpcode::UpdateLocal)
        return false;
    auto value = loadLocal(instruction.immediate);
    if (!value)
        return false;

    const auto number = toNumber(*value);
    const auto integer = instruction.sourceOpcode == 0xeb ||
                         instruction.sourceOpcode == 0xc2 ||
                         instruction.sourceOpcode == 0xc3;
    const auto increment = instruction.sourceOpcode == 0x92 ||
                           instruction.sourceOpcode == 0xc2;
    if (integer) {
        const auto bits = uint32_t(toInt32(number));
        return storeLocal(instruction.immediate,
                          int32Result(increment ? bits + 1u : bits - 1u));
    }
    return storeLocal(instruction.immediate, number + (increment ? 1. : -1.));
}

/** Share operand order for source operations that address a resolved slot index. */
template <typename Pop, typename ReadSlot, typename WriteSlot,
          typename ReadGlobalSlot, typename WriteGlobalSlot>
inline bool executeVmSlotOperation(const VmInstruction &instruction,
                                   std::vector<AvmValue> &stack, Pop &&pop,
                                   ReadSlot &&readSlot, WriteSlot &&writeSlot,
                                   ReadGlobalSlot &&readGlobalSlot,
                                   WriteGlobalSlot &&writeGlobalSlot) {
    switch (instruction.opcode) {
    case VmOpcode::ReadSlot: {
        auto receiver = pop();
        stack.push_back(readSlot(receiver, instruction.immediate));
        return true;
    }
    case VmOpcode::WriteSlot: {
        auto value = pop();
        auto receiver = pop();
        writeSlot(receiver, instruction.immediate, std::move(value));
        return true;
    }
    case VmOpcode::ReadGlobalSlot:
        stack.push_back(readGlobalSlot(instruction.immediate));
        return true;
    case VmOpcode::WriteGlobalSlot:
        writeGlobalSlot(instruction.immediate, pop());
        return true;
    default:
        return false;
    }
}

/** Push a dialect-owned indexed scope object or global-scope value. */
template <typename LoadScope>
inline bool executeVmScopeLoad(const VmInstruction &instruction,
                               std::vector<AvmValue> &stack,
                               LoadScope &&loadScope) {
    switch (instruction.opcode) {
    case VmOpcode::LoadScope:
    case VmOpcode::LoadGlobalScope: {
        auto value = loadScope(instruction.immediate);
        if (!value)
            return false;
        stack.push_back(std::move(*value));
        return true;
    }
    default:
        return false;
    }
}

/** Pop one operand and evaluate it with dialect-specific unary semantics. */
template <typename Pop, typename Evaluate>
inline decltype(auto) executeVmUnaryOperation(Pop &&pop, Evaluate &&evaluate) {
    auto value = pop();
    return evaluate(std::move(value));
}

/** Execute a canonical unary or binary value operation on the shared stack. */
template <typename Pop, typename EvaluateUnary, typename EvaluateBinary>
inline bool executeVmValueOperation(const VmInstruction &instruction,
                                    std::vector<AvmValue> &stack, Pop &&pop,
                                    EvaluateUnary &&evaluateUnary,
                                    EvaluateBinary &&evaluateBinary) {
    switch (instruction.opcode) {
    case VmOpcode::UnaryOperation: {
        auto result = executeVmUnaryOperation(
            std::forward<Pop>(pop), [&](AvmValue value) {
                return evaluateUnary(instruction, std::move(value));
            });
        stack.push_back(std::move(result));
        return true;
    }
    case VmOpcode::BinaryOperation: {
        auto result = executeVmBinaryOperation(
            std::forward<Pop>(pop), [&](AvmValue left, AvmValue right) {
                return evaluateBinary(instruction, std::move(left), std::move(right));
            });
        stack.push_back(std::move(result));
        return true;
    }
    default:
        return false;
    }
}

/** Execute a decoded Push operation using source-runtime register and constant-pool lookups. */
template <typename RegisterLookup, typename ConstantLookup>
inline bool executeVmPushValues(const VmInstruction &instruction,
                                std::vector<AvmValue> &stack,
                                RegisterLookup &&loadRegister,
                                ConstantLookup &&loadConstant) {
    if (instruction.opcode != VmOpcode::PushValues)
        return false;
    for (const auto &operand : instruction.operands) {
        if (operand.kind == VmOperandKind::Literal) {
            stack.push_back(operand.literal);
            continue;
        }
        auto value = operand.kind == VmOperandKind::Register
                         ? loadRegister(operand.index)
                         : loadConstant(operand.index);
        if (!value)
            return false;
        stack.push_back(std::move(*value));
    }
    return true;
}

/** End the current VM frame, preserving a return value for its host caller. */
template <typename StackError>
inline VmExecutionResult executeVmReturn(const VmInstruction &instruction,
                                         std::vector<AvmValue> &stack,
                                         StackError &&stackError) {
    switch (instruction.opcode) {
    case VmOpcode::ReturnValue: {
        if (stack.empty()) {
            stackError(instruction.opcode);
            return VmExecutionResult::Failed;
        }
        auto value = std::move(stack.back());
        stack.clear();
        stack.push_back(std::move(value));
        return VmExecutionResult::ReturnedValue;
    }
    case VmOpcode::ReturnVoid:
        stack.clear();
        return VmExecutionResult::ReturnedVoid;
    default:
        return VmExecutionResult::SourceSpecific;
    }
}

/** Execute canonical VM operations while delegating dialect policy to the front end. */
template <typename RegisterLookup, typename ConstantLookup, typename Branch,
          typename ConditionalCondition, typename StackError,
          typename ValueOperation, typename RuntimeOperation>
inline VmExecutionResult executeVmInstruction(
    const VmInstruction &instruction, std::vector<AvmValue> &stack,
    RegisterLookup &&loadRegister, ConstantLookup &&loadConstant, Branch &&branch,
    ConditionalCondition &&conditionalCondition, StackError &&stackError,
    ValueOperation &&valueOperation, RuntimeOperation &&runtimeOperation) {
    switch (instruction.opcode) {
    case VmOpcode::ReturnValue:
    case VmOpcode::ReturnVoid:
        return executeVmReturn(instruction, stack, stackError);
    case VmOpcode::Pop:
    case VmOpcode::Duplicate:
    case VmOpcode::Swap:
        if (!executeVmStackOperation(
                instruction.opcode, stack,
                instruction.source == VmSource::Abc)) {
            stackError(instruction.opcode);
            return VmExecutionResult::Failed;
        }
        return VmExecutionResult::Executed;
    case VmOpcode::PushValues:
        return executeVmPushValues(instruction, stack, loadRegister, loadConstant)
                   ? VmExecutionResult::Executed
                   : VmExecutionResult::Failed;
    case VmOpcode::Jump: {
        const auto outcome = executeVmControlFlow(instruction, true, branch);
        return outcome == VmControlFlowResult::Taken ? VmExecutionResult::ControlFlow
             : outcome == VmControlFlowResult::Failed ? VmExecutionResult::Failed
                                                       : VmExecutionResult::SourceSpecific;
    }
    case VmOpcode::BranchIf:
    case VmOpcode::BranchIfTrue:
    case VmOpcode::BranchIfFalse: {
        const auto conditionValue = conditionalCondition(instruction);
        std::optional<bool> condition;
        if constexpr (std::is_same_v<std::decay_t<decltype(conditionValue)>,
                                     std::optional<bool>>)
            condition = conditionValue;
        else
            condition = bool(conditionValue);
        if (!condition.has_value())
            return VmExecutionResult::Failed;
        const auto outcome = executeVmControlFlow(instruction, *condition, branch);
        if (outcome == VmControlFlowResult::NotTaken)
            return VmExecutionResult::Executed;
        return outcome == VmControlFlowResult::Taken ? VmExecutionResult::ControlFlow
             : outcome == VmControlFlowResult::Failed ? VmExecutionResult::Failed
                                                       : VmExecutionResult::SourceSpecific;
    }
    case VmOpcode::UnaryOperation:
    case VmOpcode::BinaryOperation:
    case VmOpcode::TernaryOperation:
    case VmOpcode::BinaryExpansion:
        if constexpr (!std::is_same_v<std::decay_t<ValueOperation>, std::nullptr_t>)
            return valueOperation(instruction) ? VmExecutionResult::Executed
                                               : VmExecutionResult::Failed;
        return VmExecutionResult::SourceSpecific;
    case VmOpcode::ClearLocal:
    case VmOpcode::LoadLocal:
    case VmOpcode::StoreLocal:
    case VmOpcode::UpdateLocal:
    case VmOpcode::LoadScope:
    case VmOpcode::LoadGlobalScope:
    case VmOpcode::PushScope:
    case VmOpcode::PushWith:
    case VmOpcode::PopScope:
    case VmOpcode::ConstructArray:
    case VmOpcode::ConstructObject:
    case VmOpcode::InitArray:
    case VmOpcode::InitObject:
    case VmOpcode::LoadVariable:
    case VmOpcode::StoreVariable:
    case VmOpcode::DefineVariable:
    case VmOpcode::DefineVariableIfAbsent:
    case VmOpcode::EnumerateVariable:
    case VmOpcode::EnumerateValue:
    case VmOpcode::GetMember:
    case VmOpcode::SetMember:
    case VmOpcode::ReadDisplayProperty:
    case VmOpcode::WriteDisplayProperty:
    case VmOpcode::DeleteMember:
    case VmOpcode::DeleteProperty:
    case VmOpcode::ReadProperty:
    case VmOpcode::ReadNamedProperty:
    case VmOpcode::WriteNamedProperty:
    case VmOpcode::WriteProperty:
    case VmOpcode::ReadSlot:
    case VmOpcode::WriteSlot:
    case VmOpcode::ReadGlobalSlot:
    case VmOpcode::WriteGlobalSlot:
    case VmOpcode::StoreRegister:
    case VmOpcode::LoadConstantPool:
    case VmOpcode::TimelineOperation:
    case VmOpcode::NavigationOperation:
    case VmOpcode::OfflineRequest:
    case VmOpcode::TraceOperation:
    case VmOpcode::RandomNumberOperation:
    case VmOpcode::ReadClock:
    case VmOpcode::WaitForFrame:
    case VmOpcode::WaitForFrame2:
    case VmOpcode::AudioOperation:
    case VmOpcode::PushLiteral:
        if constexpr (!std::is_same_v<std::decay_t<RuntimeOperation>, std::nullptr_t>)
            return runtimeOperation(instruction) ? VmExecutionResult::Executed
                                                 : VmExecutionResult::Failed;
        return VmExecutionResult::SourceSpecific;
    case VmOpcode::SourceSpecific:
    case VmOpcode::BranchTable:
        return VmExecutionResult::SourceSpecific;
    }
    return VmExecutionResult::SourceSpecific;
}

/** Preserve the dispatcher API for callers without runtime-policy callbacks. */
template <typename RegisterLookup, typename ConstantLookup, typename Branch,
          typename ConditionalCondition, typename StackError,
          typename ValueOperation>
inline VmExecutionResult executeVmInstruction(
    const VmInstruction &instruction, std::vector<AvmValue> &stack,
    RegisterLookup &&loadRegister, ConstantLookup &&loadConstant, Branch &&branch,
    ConditionalCondition &&conditionalCondition, StackError &&stackError,
    ValueOperation &&valueOperation) {
    return executeVmInstruction(
        instruction, stack, std::forward<RegisterLookup>(loadRegister),
        std::forward<ConstantLookup>(loadConstant), std::forward<Branch>(branch),
        std::forward<ConditionalCondition>(conditionalCondition),
        std::forward<StackError>(stackError), std::forward<ValueOperation>(valueOperation),
        std::nullptr_t{});
}

/** Execute shared VM operations that do not supply a value-operation policy. */
template <typename RegisterLookup, typename ConstantLookup, typename Branch,
          typename ConditionalCondition, typename StackError>
inline VmExecutionResult executeVmInstruction(
    const VmInstruction &instruction, std::vector<AvmValue> &stack,
    RegisterLookup &&loadRegister, ConstantLookup &&loadConstant, Branch &&branch,
    ConditionalCondition &&conditionalCondition, StackError &&stackError) {
    return executeVmInstruction(
        instruction, stack, std::forward<RegisterLookup>(loadRegister),
        std::forward<ConstantLookup>(loadConstant), std::forward<Branch>(branch),
        std::forward<ConditionalCondition>(conditionalCondition),
        std::forward<StackError>(stackError), std::nullptr_t{});
}

/** Execute one source-decoded literal through the canonical VM Push operation. */
inline bool executeVmPushLiteral(const VmInstruction &instruction,
                                 std::vector<AvmValue> &stack, AvmValue literal) {
    if (instruction.opcode != VmOpcode::PushLiteral)
        return false;
    stack.push_back(std::move(literal));
    return true;
}

} // namespace nsr
