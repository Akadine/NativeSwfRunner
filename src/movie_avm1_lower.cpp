/**
 * AVM1 action lowering and program caching: ActionPush, constant-pool and navigation
 * operands resolve once into VM instructions, and frame/clip action payloads decode
 * through the same path the program cache reuses. Split out of the tag decoder so no
 * unit in the core grows past the file ceiling; movie.h stays the contract.
 */

#include "movie.h"
#include "filter.h"
#include "logger.h"
#include <QBuffer>
#include <QCryptographicHash>
#include <QFile>
#include <QFileInfo>
#include <QFontMetricsF>
#include <cstring>
#include <QImageReader>
#include <QFont>
#include <QPainterPathStroker>
#include <QLinearGradient>
#include <QRadialGradient>
#include <algorithm>
#include <bit>
#include <cmath>
#include <deque>
#include <functional>
#include <limits>
namespace nsr {
/** Decode stable ActionPush operands once while retaining dynamic register/pool references. */
static bool lowerAvm1Push(ActionRecord &record) {
    const auto &payload = record.payload;
    std::vector<VmOperand> operands;
    qsizetype position = 0;
    const auto readWord = [&payload](qsizetype offset) {
        return uint32_t(uint8_t(payload[offset])) |
               (uint32_t(uint8_t(payload[offset + 1])) << 8) |
               (uint32_t(uint8_t(payload[offset + 2])) << 16) |
               (uint32_t(uint8_t(payload[offset + 3])) << 24);
    };
    while (position < payload.size()) {
        const auto type = uint8_t(payload[position++]);
        VmOperand operand;
        switch (type) {
        case 0: {
            const auto end = payload.indexOf('\0', position);
            if (end < position)
                return false;
            operand.literal = decodeSwfText(payload.constData() + position,
                                            end - position, record.swfVersion);
            position = end + 1;
            break;
        }
        case 1: {
            if (position + 4 > payload.size())
                return false;
            operand.literal = double(std::bit_cast<float>(readWord(position)));
            position += 4;
            break;
        }
        case 2:
            operand.literal = nullptr;
            break;
        case 3:
            operand.literal = std::monostate{};
            break;
        case 4:
            if (position >= payload.size())
                return false;
            operand.kind = VmOperandKind::Register;
            operand.index = uint8_t(payload[position++]);
            break;
        case 5:
            if (position >= payload.size())
                return false;
            operand.literal = bool(payload[position++] != 0);
            break;
        case 6: {
            if (position + 8 > payload.size())
                return false;
            const auto bits = (uint64_t(readWord(position)) << 32) |
                              readWord(position + 4);
            operand.literal = std::bit_cast<double>(bits);
            position += 8;
            break;
        }
        case 7:
            if (position + 4 > payload.size())
                return false;
            operand.literal = double(int32_t(readWord(position)));
            position += 4;
            break;
        case 8:
            if (position >= payload.size())
                return false;
            operand.kind = VmOperandKind::Constant;
            operand.index = uint8_t(payload[position++]);
            break;
        case 9:
            if (position + 2 > payload.size())
                return false;
            operand.kind = VmOperandKind::Constant;
            operand.index = uint16_t(uint8_t(payload[position])) |
                            (uint16_t(uint8_t(payload[position + 1])) << 8);
            position += 2;
            break;
        default:
            return false;
        }
        operands.push_back(std::move(operand));
    }
    record.vmInstruction.opcode = VmOpcode::PushValues;
    record.vmInstruction.operands = std::move(operands);
    return true;
}

/** Decode an AVM1 constant-pool payload once into immutable VM operands. */
static bool lowerAvm1ConstantPool(ActionRecord &record) {
    const auto &payload = record.payload;
    if (payload.size() < 2)
        return false;
    const auto count = uint16_t(uint8_t(payload[0])) |
                       (uint16_t(uint8_t(payload[1])) << 8);
    if (count > payload.size() - 2)
        return false;
    qsizetype position = 2;
    std::vector<VmOperand> operands;
    operands.reserve(count);
    // Tag-8 pools from SWF v4+ producers prefix every constant with a type marker: 0 is the
    // 8-byte double, the Push value-type codes (docs/swf-spec-19.txt:1932-1937) are NUL-terminated
    // text. Producers that predate the marker, whose shape the bundled table documents at
    // docs/swf-spec-19.txt:2532 and which every corpus fixture emits, are only read as text, so
    // the typed reading requires marker bytes at every entry plus at least one double.
    const auto isPoolMarker = [](uint8_t marker) {
        return marker == 0 || marker == 2 || marker == 5 || marker == 6 || marker == 8 || marker == 9;
    };
    bool typed = true;
    bool sawDouble = false;
    for (uint16_t item = 0; item < count && typed; ++item) {
        if (position >= payload.size()) {
            typed = false;
            break;
        }
        const auto marker = uint8_t(payload[position]);
        if (!isPoolMarker(marker)) {
            typed = false;
            break;
        }
        if (marker == 0) {
            if (position + 9 > payload.size()) {
                typed = false;
                break;
            }
            double value = 0.;
            std::memcpy(&value, payload.constData() + position + 1, sizeof(double));
            VmOperand operand;
            operand.literal = value;
            operands.push_back(std::move(operand));
            sawDouble = true;
            position += 9;
            continue;
        }
        const auto end = payload.indexOf('\0', position + 1);
        if (end < 0) {
            typed = false;
            break;
        }
        VmOperand operand;
        operand.literal = decodeSwfText(payload.constData() + position + 1,
                                        end - position - 1, record.swfVersion);
        operands.push_back(std::move(operand));
        position = end + 1;
    }
    if (typed && sawDouble && position == payload.size()) {
        record.vmInstruction.opcode = VmOpcode::LoadConstantPool;
        record.vmInstruction.operands = std::move(operands);
        return true;
    }
    // Legacy marker-less pool: every constant is a NUL-terminated string.
    position = 2;
    operands.clear();
    operands.reserve(count);
    for (uint16_t item = 0; item < count; ++item) {
        const auto end = payload.indexOf('\0', position);
        if (end < position)
            return false;
        VmOperand operand;
        operand.literal = decodeSwfText(payload.constData() + position,
                                        end - position, record.swfVersion);
        operands.push_back(std::move(operand));
        position = end + 1;
    }
    if (position != payload.size())
        return false;
    record.vmInstruction.opcode = VmOpcode::LoadConstantPool;
    record.vmInstruction.operands = std::move(operands);
    return true;
}

/** Decode AVM1 frame destinations and static target/label strings once. */
static bool lowerAvm1Navigation(ActionRecord &record) {
    switch (record.opcode) {
    case 0x20:
        if (!record.payload.isEmpty())
            return false;
        break;
    case 0x81:
        if (record.payload.size() != 2)
            return false;
        record.vmInstruction.immediate =
            uint16_t(uint8_t(record.payload[0])) |
            (uint16_t(uint8_t(record.payload[1])) << 8);
        break;
    case 0x8a: {
        // ActionWaitForFrame is SWF3 (docs/AVM1_AVM2.md:77, docs/avm1-action-catalog.json:2127): a U16LE
        // frame then the U8 skip flag. rabbitkiller's levels and our `level-nav-continues.swf` start their
        // frame-1 block with it (`debug-tmp/maske-walk.txt` tag #00003, `debug-tmp/navlevel-walk.txt` tag
        // #00002, both `8a 03 00 02 …`), and leaving it unlowered is what made the level session's frame
        // script emit nothing at all while the reference emitted its whole group (`nsr-tzf-t1.normalized.log
        //` vs `ruffle-tzf-t1.normalized.log` in debug-tmp/duel-audit/navlevel, first_div 0).
        if (record.payload.size() != 3)
            return false;
        record.vmInstruction.immediate =
            uint16_t(uint8_t(record.payload[0])) |
            (uint16_t(uint8_t(record.payload[1])) << 8);
        VmOperand waitFlag;
        waitFlag.literal = double(uint8_t(record.payload[2]));
        record.vmInstruction.operands.push_back(std::move(waitFlag));
        break;
    }
    case 0x8b:
    case 0x8c: {
        const auto stringEnd = record.payload.indexOf('\0');
        if (stringEnd < 0 || stringEnd != record.payload.size() - 1)
            return false;
        VmOperand operand;
        operand.literal = decodeSwfText(record.payload.constData(), stringEnd, record.swfVersion);
        record.vmInstruction.operands.push_back(std::move(operand));
        break;
    }
    default:
        return false;
    }
    record.vmInstruction.opcode = VmOpcode::NavigationOperation;
    return true;
}

QVector<ActionRecord> Movie::decodeActionRecords(const QByteArray &bytes, uint8_t swfVersion) {
    QVector<ActionRecord> records;
    const auto effectiveVersion = swfVersion ? swfVersion : uint8_t(3);
    const auto schema = effectiveVersion <= 7
                            ? Avm1ActionSchema::forSwfVersion(effectiveVersion)
                            : std::shared_ptr<const Avm1ActionSchema>{};
    qsizetype pos = 0;
    while (pos < bytes.size()) {
        const auto offset = uint32_t(pos);
        const auto opcode = uint8_t(bytes[pos++]);
        if (!opcode)
            break;
        Avm1ActionDefinition legacyDefinition;
        if (!schema) {
            if (opcode == 0x9b)
                legacyDefinition.recordLayout = Avm1RecordLayout::DefineFunction;
            else if (opcode == 0x8e)
                legacyDefinition.recordLayout = Avm1RecordLayout::DefineFunction2;
            else if (opcode == 0x94)
                legacyDefinition.recordLayout = Avm1RecordLayout::With;
            else if (opcode == 0x8f)
                legacyDefinition.recordLayout = Avm1RecordLayout::Try;
        }
        auto definition = schema ? schema->actions[opcode] : legacyDefinition;
        // Ruffle decodes known AVM1 opcodes without gating the action table by
        // the SWF header version. Keep the movie's declared version for runtime
        // coercion, but use the complete known-action catalog for decoding so
        // producer/version mismatches do not make an otherwise valid action
        // block unavailable.
        if (schema && (!definition.defined || !definition.available)) {
            const auto compatibilitySchema = Avm1ActionSchema::forSwfVersion(7);
            const auto &compatibilityDefinition = compatibilitySchema->actions[opcode];
            if (compatibilityDefinition.defined && compatibilityDefinition.available) {
                definition = compatibilityDefinition;
                definition.available = true;
            }
        }
        qsizetype length = 0;
        if (opcode >= 0x80) {
            if (pos + 2 > bytes.size())
                fail("Truncated ActionScript action length");
            length = uint8_t(bytes[pos]) | (qsizetype(uint8_t(bytes[pos + 1])) << 8);
            pos += 2;
        }
        if (length < 0 || pos + length > bytes.size())
            fail(QStringLiteral("Truncated ActionScript action payload at offset %1 "
                                "(opcode %2, declared %3, available %4)")
                     .arg(offset)
                     .arg(opcode)
                     .arg(length)
                     .arg(bytes.size() - pos));
        if (opcode == 0x9e && length != 0)
            fail("AVM1 ActionCall must have a zero-length payload");
        qsizetype totalLength = length;
        const auto payloadStart = pos;
        const auto payloadEnd = payloadStart + length;
        if (definition.recordLayout == Avm1RecordLayout::DefineFunction ||
            definition.recordLayout == Avm1RecordLayout::DefineFunction2) {
            // DefineFunction and DefineFunction2 keep CodeSize inside the
            // declared action payload, but the function bytecode follows that
            // payload without being counted by ActionLength. Include it in
            // this record so it cannot be mistaken for neighboring actions.
            auto cursor = payloadStart;
            const auto readString = [&bytes, payloadEnd, &cursor]() {
                const auto end = bytes.indexOf('\0', cursor);
                if (end < 0 || end >= payloadEnd)
                    fail("Malformed AVM1 function name or parameter");
                const auto value = bytes.mid(cursor, end - cursor);
                cursor = end + 1;
                return value;
            };
            const auto readU8 = [&bytes, payloadEnd, &cursor]() {
                if (cursor >= payloadEnd)
                    fail("Truncated AVM1 function metadata");
                return uint8_t(bytes[cursor++]);
            };
            const auto readU16 = [&bytes, payloadEnd, &cursor]() {
                if (cursor + 2 > payloadEnd)
                    fail("Truncated AVM1 function metadata");
                const auto value = uint16_t(uint8_t(bytes[cursor])) |
                                   (uint16_t(uint8_t(bytes[cursor + 1])) << 8);
                cursor += 2;
                return value;
            };
            readString(); // FunctionName
            const auto parameterCount = readU16();
            if (definition.recordLayout == Avm1RecordLayout::DefineFunction2) {
                readU8();  // RegisterCount
                readU16(); // packed function flags
                for (uint16_t parameter = 0; parameter < parameterCount; ++parameter) {
                    readU8();
                    readString();
                }
            } else {
                for (uint16_t parameter = 0; parameter < parameterCount; ++parameter)
                    readString();
            }
            const auto codeSize = readU16();
            if (cursor != payloadEnd)
                fail("AVM1 function metadata does not match ActionLength");
            if (codeSize > bytes.size() - payloadEnd)
                fail("Truncated AVM1 function body");
            totalLength += codeSize;
        } else if (definition.recordLayout == Avm1RecordLayout::With) {
            // ActionWith's Size field is in ActionLength, but its action body
            // follows the declared payload and is not included in that length.
            if (length != 2)
                fail("Malformed AVM1 ActionWith metadata length");
            const auto codeSize = uint16_t(uint8_t(bytes[payloadStart])) |
                                  (uint16_t(uint8_t(bytes[payloadStart + 1])) << 8);
            if (codeSize > bytes.size() - payloadEnd)
                fail("Truncated AVM1 ActionWith body");
            totalLength += codeSize;
        } else if (definition.recordLayout == Avm1RecordLayout::Try) {
            // ActionTry stores its block lengths and catch destination in the
            // declared payload; the try/catch/finally bytecode follows it.
            auto cursor = pos;
            const auto readU8 = [&bytes, payloadEnd, &cursor]() {
                if (cursor >= payloadEnd)
                    fail("Truncated AVM1 ActionTry metadata");
                return uint8_t(bytes[cursor++]);
            };
            const auto readU16 = [&bytes, payloadEnd, &cursor]() {
                if (cursor + 2 > payloadEnd)
                    fail("Truncated AVM1 ActionTry metadata");
                const auto value = uint16_t(uint8_t(bytes[cursor])) |
                                   (uint16_t(uint8_t(bytes[cursor + 1])) << 8);
                cursor += 2;
                return value;
            };
            if (length < 8)
                fail("Truncated AVM1 ActionTry metadata");
            const auto flags = readU8();
            const auto trySize = readU16();
            const auto catchSize = readU16();
            const auto finallySize = readU16();
            if (flags & 0x04) {
                readU8(); // catch register
            } else {
                const auto end = bytes.indexOf('\0', cursor);
                if (end < 0 || end >= payloadEnd)
                    fail("Malformed AVM1 ActionTry catch name");
                cursor = end + 1;
            }
            if (cursor != payloadEnd)
                fail("AVM1 ActionTry metadata does not match ActionLength");
            const auto bodySize = uint64_t(trySize) + uint64_t(catchSize) +
                                  uint64_t(finallySize);
            if (bodySize > uint64_t(bytes.size() - payloadEnd))
                fail("Truncated AVM1 ActionTry body");
            totalLength += qsizetype(bodySize);
        }
        ActionRecord record{opcode, bytes.mid(pos, totalLength), offset, effectiveVersion,
                            definition.disposition, definition.defined,
                            definition.available, bool(schema), true, {}, {}};
        record.vmInstruction = lowerAvm1Action(opcode, effectiveVersion, offset);
        if (opcode == 0x87 && record.payload.size() == 1)
            record.vmInstruction.immediate = uint8_t(record.payload[0]);
        if (schema && definition.defined)
            record.operandsValid = validateAvm1Operands(
                definition.operandShape, record.payload, 7);
        if (schema) {
            if (!definition.defined)
                record.validation = Avm1RecordValidation::UnknownAction;
            else if (!definition.available)
                record.validation = Avm1RecordValidation::Unavailable;
            else if (!record.operandsValid)
                record.validation = Avm1RecordValidation::InvalidOperands;
            else
                record.validation = Avm1RecordValidation::Valid;
        }
        if (opcode == 0x96 && record.operandsValid &&
            (!schema || (definition.defined && definition.available)))
            lowerAvm1Push(record);
        if (opcode == 0x88 && record.operandsValid &&
            (!schema || (definition.defined && definition.available)))
            lowerAvm1ConstantPool(record);
        if ((opcode == 0x20 || opcode == 0x81 || opcode == 0x8b ||
             opcode == 0x8c) &&
            record.operandsValid &&
            (!schema || (definition.defined && definition.available)))
            lowerAvm1Navigation(record);
        records.push_back(std::move(record));
        pos += totalLength;
    }
    const auto hasBranch = std::any_of(records.cbegin(), records.cend(),
                                       [](const ActionRecord &record) {
                                           return record.vmInstruction.opcode == VmOpcode::Jump ||
                                                  record.vmInstruction.opcode == VmOpcode::BranchIf;
                                       });
    if (!hasBranch)
        return records;
    // Keep the common branch-free path allocation-free and compile branch
    // boundaries once so runtime conditionals do not rescan the action block.
    // Decoder order already sorts records by byte offset, enabling binary lookup.
    const auto codeEnd = records.isEmpty()
                             ? int64_t(0)
                             : int64_t(records.back().offset) + 1 +
                                   (records.back().opcode >= 0x80
                                        ? 2 + records.back().payload.size()
                                        : 0);
    for (auto &record : records) {
        auto &instruction = record.vmInstruction;
        if (instruction.opcode != VmOpcode::Jump &&
            instruction.opcode != VmOpcode::BranchIf)
            continue;
        if (record.payload.size() != 2)
            continue;
        const auto displacement = int16_t(uint16_t(uint8_t(record.payload[0])) |
                                          (uint16_t(uint8_t(record.payload[1])) << 8));
        const auto target = int64_t(record.offset) + 3 + record.payload.size() + displacement;
        const auto found = std::lower_bound(
            records.cbegin(), records.cend(), target,
            [](const ActionRecord &candidate, int64_t offset) {
                return int64_t(candidate.offset) < offset;
            });
        if (found != records.cend() && int64_t(found->offset) == target) {
            instruction.branchTarget = VmBranchTarget::Instruction;
            instruction.branchTargetIndex = uint32_t(std::distance(records.cbegin(), found));
            continue;
        }
        // Adobe defines ActionJump/ActionIf as "adds BranchOffset bytes to the
        // instruction pointer" (swf-spec-19.txt:2195-2197). A target at or past
        // the block end is the terminate idiom: the reference reads past the end
        // as an implicit return (activation.rs:545), so NSR ends the block. A
        // target before the block start underflows the reference's seek and
        // crashes it, so NSR refuses the movie instead of running garbage.
        instruction.branchTarget = target < 0
                                       ? VmBranchTarget::BeforeStart
                                       : target >= codeEnd
                                             ? VmBranchTarget::End
                                             : VmBranchTarget::Invalid;
    }
    return records;
}

std::shared_ptr<const Avm1Program> Movie::avm1Program(const QByteArray &bytes,
                                                     uint8_t swfVersion) const {
    constexpr qsizetype maxCacheBytes = 16 * 1024 * 1024;
    constexpr qsizetype maxCacheEntries = 4096;
    const auto effectiveVersion = swfVersion ? swfVersion
                                 : swf.version ? swf.version
                                               : uint8_t(3);
    const auto *sourceData = bytes.constData();
    constexpr size_t hotCacheSize = 16;
    const auto hotIndex = (reinterpret_cast<std::uintptr_t>(sourceData) >> 4) &
                          (hotCacheSize - 1);
    auto &hotEntry = avm1ProgramHotCache[hotIndex];
    if (hotEntry.sourceData == sourceData && hotEntry.swfVersion == effectiveVersion &&
        hotEntry.program && hotEntry.program->sourceBytes == bytes)
        return hotEntry.program;
    const auto rememberHot = [&](const std::shared_ptr<const Avm1Program> &program) {
        if (!program || program->sourceBytes.constData() != sourceData)
            return;
        hotEntry = {sourceData, effectiveVersion, program};
    };
    QByteArray key;
    const auto contentHash = qHash(bytes);
    key.reserve(qsizetype(sizeof(contentHash)) + 1);
    key.append(char(effectiveVersion));
    for (size_t shift = 0; shift < sizeof(contentHash); ++shift)
        key.append(char(contentHash >> (shift * 8)));
    const auto found = avm1Programs.constFind(key);
    if (found != avm1Programs.cend() && found.value()->sourceBytes == bytes) {
        rememberHot(found.value());
        return found.value();
    }

    auto program = std::make_shared<Avm1Program>();
    program->swfVersion = effectiveVersion;
    program->instructions = decodeActionRecords(bytes, effectiveVersion);
    qsizetype retainedBytes = qsizetype(sizeof(Avm1Program)) + key.size() +
                              bytes.size() +
                              program->instructions.capacity() *
                                  qsizetype(sizeof(ActionRecord));
    for (const auto &instruction : program->instructions) {
        retainedBytes += instruction.payload.size();
        retainedBytes += qsizetype(instruction.vmInstruction.operands.capacity()) *
                         qsizetype(sizeof(VmOperand));
        for (const auto &operand : instruction.vmInstruction.operands)
            if (const auto string = std::get_if<QString>(&operand.literal))
                retainedBytes += string->size() * qsizetype(sizeof(QChar));
    }
    if (found == avm1Programs.cend() &&
        retainedBytes <= maxCacheBytes - avm1ProgramCacheBytes &&
        avm1Programs.size() < maxCacheEntries) {
        avm1ProgramCacheBytes += retainedBytes;
        program->sourceBytes = bytes;
        avm1Programs.insert(std::move(key), program);
        rememberHot(program);
    }
    return program;
}

} // namespace nsr
