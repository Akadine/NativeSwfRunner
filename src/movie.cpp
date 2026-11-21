#include "movie.h"
#include "filter.h"
#include "logger.h"
#include <QBuffer>
#include <QCryptographicHash>
#include <QFile>
#include <QFileInfo>
#include <QFontMetricsF>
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
/**
 * Consume one SWF SOUNDINFO record and validate every conditional field
 * against the enclosing tag's already bounded payload.
 */
static SoundInfo readSoundInfo(Reader &reader) {
    const auto flags = reader.u8();
    SoundInfo info;
    info.syncStop = (flags & 0x20) != 0;
    info.syncNoMultiple = (flags & 0x10) != 0;
    if (flags & 0x01)
        info.inPoint = reader.u32();
    if (flags & 0x02)
        info.outPoint = reader.u32();
    if (flags & 0x04)
        info.loopCount = reader.u16();
    if (flags & 0x08) {
        const auto envelopeCount = reader.u8();
        info.envelope.reserve(envelopeCount);
        for (uint16_t i = 0; i < envelopeCount; ++i)
            info.envelope.push_back({reader.u32(), reader.u16(), reader.u16()});
    }
    return info;
}

uint16_t Movie::buttonStateCharacter(uint16_t buttonId, uint8_t stateMask) const {
    const auto records = buttonRecords.value(buttonId);
    if (records.isEmpty())
        return 0;
    for (const auto &record : records)
        if ((record.stateFlags & stateMask) && record.characterId)
            return record.characterId;
    if (stateMask != 1)
        for (const auto &record : records)
            if ((record.stateFlags & 1u) && record.characterId)
                return record.characterId;
    return records.front().characterId;
}

uint16_t Movie::buttonHitCharacter(uint16_t buttonId) const {
    const auto records = buttonRecords.value(buttonId);
    for (const auto &record : records)
        if ((record.stateFlags & 8u) && record.characterId)
            return record.characterId;
    return 0;
}

void Movie::setButtonVisualState(uint16_t buttonId, uint8_t stateMask) const {
    if (!buttonAssets.contains(buttonId))
        return;
    if (!(stateMask & 0x07u))
        stateMask = 1;
    stateMask &= 0x07u;
    const auto previousState = buttonVisualStates.value(buttonId, 1);
    if (previousState != stateMask) {
        if (stateMask == 1)
            buttonVisualFrameTicks.remove(buttonId);
        else
            buttonVisualFrameTicks.insert(buttonId, 0);
    }
    buttonVisualStates.insert(buttonId, stateMask);
    invalidatePlacementCache();
}

void Movie::setAllButtonVisualStates(uint8_t stateMask) const {
    for (const auto buttonId : buttonAssets)
        setButtonVisualState(buttonId, stateMask);
}

void Movie::advanceButtonVisualStates() const {
    for (auto it = buttonVisualFrameTicks.begin(); it != buttonVisualFrameTicks.end(); ++it)
        if (it.value() < std::numeric_limits<uint64_t>::max())
            ++it.value();
}

uint16_t Movie::buttonAtPoint(
    uint64_t tick, QPointF point, QSize size,
    const QHash<QString, TimelineRenderOverride> *frameOverrides, bool traceInput,
    QString *parentInstancePath) const {
    if (size.width() < 1 || size.height() < 1 || timeline.frames.empty())
        return 0;
    const QRectF bounds(swf.x, swf.y, swf.width, swf.height);
    if (bounds.isEmpty())
        return 0;
    const auto scale = std::min(size.width() / bounds.width(), size.height() / bounds.height());
    QTransform view;
    view.translate((size.width() - bounds.width() * scale) / 2,
                   (size.height() - bounds.height() * scale) / 2);
    view.scale(scale, scale);
    view.translate(-bounds.left(), -bounds.top());
    bool valid = false;
    const auto localPoint = view.inverted(&valid).map(point);
    if (!valid)
        return 0;
    std::function<uint16_t(const Timeline &, uint64_t, QPointF, unsigned, const QTransform &,
                           const QString &)> hit =
        [&](const Timeline &timeline, uint64_t frameTick, QPointF query, unsigned depth,
            const QTransform &world, const QString &instancePath) {
            if (depth > 32 || timeline.frames.empty())
                return uint16_t(0);
            auto frameIndex = size_t(frameTick % timeline.frames.size());
            // Some producers emit an empty first root frame and place the
            // interactive content on the first populated frame. Root AVM2
            // binding already follows that convention; button hit testing
            // must use the same frame or clicks can never reach the menu.
            if (depth == 0 && timeline.frames[frameIndex].isEmpty()) {
                const auto populated = std::find_if(
                    timeline.frames.cbegin(), timeline.frames.cend(),
                    [](const auto &placements) { return !placements.isEmpty(); });
                if (populated != timeline.frames.cend())
                    frameIndex = size_t(std::distance(timeline.frames.cbegin(), populated));
            }
            const auto &frame = timeline.frames[frameIndex];
            if (traceInput && depth <= 8) {
                QStringList placementIds;
                for (auto it = frame.cbegin(); it != frame.cend() && placementIds.size() < 32; ++it)
                    placementIds << (QString::number(it.key()) + QStringLiteral("->") +
                                     QString::number(it->id) +
                                     (buttonAssets.contains(it->id) ? QStringLiteral("[button]")
                                                                     : QString()) +
                                     (it->visible ? QStringLiteral("[visible]")
                                                  : QStringLiteral("[hidden]")));
                Logger::global().scoped("movie.button").debug(
                    "timeline depth=" + std::to_string(depth) +
                    " path=" + instancePath.toStdString() +
                    " frame=" + std::to_string(frameIndex) +
                    " placements=" + placementIds.join(',').toStdString());
            }
            for (auto it = frame.cend(); it != frame.cbegin();) {
                --it;
                const auto instanceKey = timelineInstanceKey(instancePath, it.key(), it.value());
                const auto overrideIt = frameOverrides
                                            ? frameOverrides->constFind(instanceKey)
                                            : QHash<QString, TimelineRenderOverride>::const_iterator{};
                const bool hasOverride = frameOverrides && overrideIt != frameOverrides->cend();
                if (!it->visible || (hasOverride && overrideIt->visible &&
                                     !*overrideIt->visible))
                    continue;
                const auto &placementMatrix = hasOverride && overrideIt->matrix
                                                  ? *overrideIt->matrix
                                                  : it->matrix;
                const auto childTick = hasOverride && overrideIt->frame
                                           ? *overrideIt->frame
                                           : frameTick >= it->birth ? frameTick - it->birth : 0;
            if (it->id == 71 &&
                (it->instanceName.startsWith(QStringLiteral("hase_")) ||
                 instancePath.contains(QStringLiteral("hase_"))) &&
                qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE_RABBIT")) {
                Logger::global().scoped("movie.rabbit").debug(
                    "timeline=" +
                    instancePath.toStdString() + " depth=" + std::to_string(it.key()) +
                    " instance=" + it->instanceName.toStdString() +
                    " tick=" + std::to_string(childTick) +
                    " frameCount=" + std::to_string(sprites.contains(it->id)
                        ? sprites.value(it->id).frames.size() : size_t(0)) +
                    " local=" + std::to_string(placementMatrix.dx()) + "," +
                    std::to_string(placementMatrix.dy()) +
                    " bounds=" + std::to_string(characterBounds(it->id, childTick).width()) +
                    "x" + std::to_string(characterBounds(it->id, childTick).height()));
            }
                if (buttonAssets.contains(it->id)) {
                    const auto records = buttonRecords.value(it->id);
                    bool hasHitState = false;
                    for (const auto &hitRecord : records) {
                        if (!(hitRecord.stateFlags & 8u) || !hitRecord.characterId)
                            continue;
                        hasHitState = true;
                        const auto localBounds = characterBounds(hitRecord.characterId);
                        if (localBounds.isEmpty()) {
                            if (traceInput)
                                Logger::global().scoped("movie.button").debug(
                                    "hit state has empty bounds button=" +
                                    std::to_string(it->id) + " character=" +
                                    std::to_string(hitRecord.characterId));
                            continue;
                        }
                        const auto hitBounds = placementMatrix.mapRect(
                            hitRecord.matrix.mapRect(localBounds));
                        if (traceInput) {
                            const auto globalBounds = world.mapRect(hitBounds);
                            const QRectF stageBounds(swf.x, swf.y, swf.width, swf.height);
                            Logger::global().scoped("movie.button").debug(
                                "hit probe button=" + std::to_string(it->id) +
                                " character=" + std::to_string(hitRecord.characterId) + " bounds=" +
                                std::to_string(hitBounds.x()) + "," + std::to_string(hitBounds.y()) +
                                "," + std::to_string(hitBounds.width()) + "," +
                                std::to_string(hitBounds.height()) + " global=" +
                                std::to_string(globalBounds.x()) + "," +
                                std::to_string(globalBounds.y()) + "," +
                                std::to_string(globalBounds.width()) + "," +
                                std::to_string(globalBounds.height()) +
                                " offstage=" + std::to_string(stageBounds.intersects(globalBounds) ? 0 : 1));
                        }
                        bool placementInvertible = false;
                        bool recordInvertible = false;
                        const auto placementPoint = placementMatrix.inverted(&placementInvertible)
                                                        .map(query);
                        const auto characterPoint = hitRecord.matrix
                                                        .inverted(&recordInvertible)
                                                        .map(placementPoint);
                        if (placementInvertible && recordInvertible &&
                            hitBounds.contains(query) &&
                            characterContains(hitRecord.characterId, 0, characterPoint)) {
                            if (parentInstancePath)
                                *parentInstancePath = instancePath;
                            return it->id;
                        }
                    }
                    if (!hasHitState && traceInput) {
                        Logger::global().scoped("movie.button").debug(
                            "button has no hit state button=" + std::to_string(it->id) +
                            " records=" + std::to_string(records.size()));
                    }
                }
                const auto sprite = sprites.constFind(it->id);
                if (sprite == sprites.cend())
                    continue;
                bool invertible = false;
                const auto childQuery = placementMatrix.inverted(&invertible).map(query);
                if (!invertible)
                    continue;
                if (const auto nested = hit(*sprite, childTick, childQuery, depth + 1,
                                            world * placementMatrix, instanceKey))
                    return nested;
            }
            return uint16_t(0);
        };
    return hit(timeline, tick, localPoint, 0, QTransform(), QStringLiteral("root"));
}

QVector<ClipActionSet> Movie::clipActionsAtPoint(uint64_t tick, QPointF point,
                                                 QSize size) const {
    if (size.width() < 1 || size.height() < 1 || timeline.frames.empty())
        return {};
    const QRectF bounds(swf.x, swf.y, swf.width, swf.height);
    if (bounds.isEmpty())
        return {};
    const auto scale = std::min(size.width() / bounds.width(), size.height() / bounds.height());
    QTransform view;
    view.translate((size.width() - bounds.width() * scale) / 2,
                   (size.height() - bounds.height() * scale) / 2);
    view.scale(scale, scale);
    view.translate(-bounds.left(), -bounds.top());
    bool valid = false;
    const auto localPoint = view.inverted(&valid).map(point);
    if (!valid)
        return {};

    std::function<QVector<ClipActionSet>(const Timeline &, uint64_t, QPointF, unsigned)> hit =
        [&](const Timeline &current, uint64_t frameTick, QPointF query, unsigned depth) {
            if (depth > 32 || current.frames.empty())
                return QVector<ClipActionSet>{};
            auto frameIndex = size_t(frameTick % current.frames.size());
            if (depth == 0 && current.frames[frameIndex].isEmpty()) {
                const auto populated = std::find_if(
                    current.frames.cbegin(), current.frames.cend(),
                    [](const auto &placements) { return !placements.isEmpty(); });
                if (populated != current.frames.cend())
                    frameIndex = size_t(std::distance(current.frames.cbegin(), populated));
            }
            const auto &frame = current.frames[frameIndex];
            auto it = frame.cend();
            while (it != frame.cbegin()) {
                --it;
                const auto &placement = it.value();
                if (!placement.visible || !placement.id)
                    continue;
                bool invertible = false;
                const auto childQuery = placement.matrix.inverted(&invertible).map(query);
                if (!invertible)
                    continue;
                const auto age = frameTick >= placement.birth ? frameTick - placement.birth : 0;
                if (const auto sprite = sprites.constFind(placement.id);
                    sprite != sprites.cend()) {
                    auto nested = hit(*sprite, age, childQuery, depth + 1);
                    if (!nested.isEmpty())
                        return nested;
                }
                if (!placement.clipActions.isEmpty() &&
                    characterContains(placement.id, age, childQuery))
                    return placement.clipActions;
            }
            return QVector<ClipActionSet>{};
        };
    return hit(timeline, tick, localPoint, 0);
}

QRectF Movie::characterBounds(uint16_t id, uint64_t tick) const {
    std::function<QRectF(uint16_t, uint64_t, unsigned)> boundsFor =
        [&](uint16_t character, uint64_t frameTick, unsigned depth) -> QRectF {
        if (!character || depth > 32)
            return {};
        if (const auto shape = shapes.constFind(character); shape != shapes.cend())
            return shape->bounds;
        if (const auto image = images.constFind(character); image != images.cend())
            return QRectF(0, 0, image->width(), image->height());
        if (const auto text = editableTextBounds.constFind(character);
            text != editableTextBounds.cend())
            return text.value();
        const auto sprite = sprites.constFind(character);
        if (sprite == sprites.cend() || sprite->frames.empty())
            return {};
        const auto frame = size_t(frameTick % sprite->frames.size());
        QRectF result;
        for (const auto &placement : sprite->frames[frame]) {
            if (!placement.visible || !placement.id)
                continue;
            const auto child = boundsFor(placement.id,
                                         frameTick >= placement.birth ? frameTick - placement.birth : 0,
                                         depth + 1);
            if (!child.isEmpty())
                result = result.isEmpty() ? placement.matrix.mapRect(child)
                                         : result.united(placement.matrix.mapRect(child));
        }
        return result;
    };
    return boundsFor(id, tick, 0);
}

bool Movie::characterContains(uint16_t id, uint64_t tick, QPointF point,
                              unsigned recursion) const {
    if (!id || recursion > 32)
        return false;
    if (const auto shape = shapes.constFind(id); shape != shapes.cend()) {
        for (const auto &layer : shape->layers) {
            if (layer.stroke) {
                QPainterPathStroker stroker;
                stroker.setWidth(std::max(1., layer.pen.widthF()));
                if (stroker.createStroke(layer.path).contains(point))
                    return true;
            } else if (layer.path.contains(point)) {
                return true;
            }
        }
        return false;
    }
    if (const auto image = images.constFind(id); image != images.cend())
        return QRectF(0, 0, image->width(), image->height()).contains(point);
    if (const auto text = editableTextBounds.constFind(id);
        text != editableTextBounds.cend())
        return text.value().contains(point);
    const auto sprite = sprites.constFind(id);
    if (sprite == sprites.cend() || sprite->frames.empty())
        return characterBounds(id, tick).contains(point);
    const auto frame = size_t(tick % sprite->frames.size());
    const auto &placements = sprite->frames[frame];
    auto it = placements.cend();
    while (it != placements.cbegin()) {
        --it;
        const auto &placement = it.value();
        if (!placement.visible || !placement.id)
            continue;
        bool invertible = false;
        const auto childPoint = placement.matrix.inverted(&invertible).map(point);
        if (!invertible)
            continue;
        const auto age = tick >= placement.birth ? tick - placement.birth : 0;
        if (characterContains(placement.id, age, childPoint, recursion + 1))
            return true;
    }
    return false;
}

static QString soundFormatName(uint8_t format) {
    switch (format) {
    case 0: return QStringLiteral("PCM LE");
    case 1: return QStringLiteral("ADPCM");
    case 2: return QStringLiteral("MP3");
    case 3: return QStringLiteral("PCM LE");
    case 6: return QStringLiteral("Nellymoser 16k");
    case 7: return QStringLiteral("Nellymoser 8k");
    case 11: return QStringLiteral("Speex");
    default: return QStringLiteral("codec %1").arg(format);
    }
}

/** Remove obsolete EOI/SOI separators before the JPEG frame header in SWF data. */
static QByteArray normalizeSwfJpeg(QByteArray encoded) {
    const auto isStartOfFrame = [](uint8_t marker) {
        return marker == 0xc0 || marker == 0xc1 || marker == 0xc2 || marker == 0xc3 ||
               marker == 0xc5 || marker == 0xc6 || marker == 0xc7 || marker == 0xc9 ||
               marker == 0xca || marker == 0xcb || marker == 0xcd || marker == 0xce ||
               marker == 0xcf;
    };
    const auto isStandalone = [](uint8_t marker) {
        return marker == 0x01 || marker == 0xd8 || marker == 0xd9 ||
               (marker >= 0xd0 && marker <= 0xd7);
    };

    qsizetype position = 0;
    while (position + 1 < encoded.size()) {
        if (uint8_t(encoded[position]) != 0xff)
            return encoded;
        while (position + 1 < encoded.size() && uint8_t(encoded[position + 1]) == 0xff)
            ++position;
        if (position + 1 >= encoded.size())
            return encoded;

        const auto marker = uint8_t(encoded[position + 1]);
        if (marker == 0xd9 && position + 3 < encoded.size() &&
            uint8_t(encoded[position + 2]) == 0xff &&
            uint8_t(encoded[position + 3]) == 0xd8) {
            encoded.remove(position, 4);
            continue;
        }
        if (isStartOfFrame(marker) || marker == 0xda || marker == 0x00)
            return encoded;
        if (isStandalone(marker)) {
            position += 2;
            continue;
        }
        if (position + 3 >= encoded.size())
            return encoded;
        const auto segmentLength = (uint16_t(uint8_t(encoded[position + 2])) << 8) |
                                   uint8_t(encoded[position + 3]);
        if (segmentLength < 2 || position + 2 + segmentLength > encoded.size())
            return encoded;
        position += 2 + segmentLength;
    }
    return encoded;
}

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
            operand.literal = QString::fromUtf8(payload.constData() + position,
                                                 end - position);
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
    for (uint16_t item = 0; item < count; ++item) {
        const auto end = payload.indexOf('\0', position);
        if (end < position)
            return false;
        VmOperand operand;
        operand.literal = QString::fromUtf8(payload.constData() + position,
                                             end - position);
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
    case 0x8b:
    case 0x8c: {
        const auto stringEnd = record.payload.indexOf('\0');
        if (stringEnd < 0 || stringEnd != record.payload.size() - 1)
            return false;
        VmOperand operand;
        operand.literal = QString::fromUtf8(record.payload.constData(), stringEnd);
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
                            definition.available, bool(schema)};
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
        instruction.branchTarget = target < 0 || target >= codeEnd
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

static QByteArray recoverActionSuffix(const QByteArray &bytes, uint8_t swfVersion) {
    for (qsizetype start = 0; start < bytes.size(); ++start) {
        try {
            const auto records = Movie::decodeActionRecords(bytes.mid(start), swfVersion);
            if (!records.isEmpty())
                return bytes.mid(start);
        } catch (...) {
        }
    }
    return bytes;
}
static QVector<ClipActionSet> decodeClipActionSets(const QByteArray &bytes,
                                                  uint8_t swfVersion) {
    if (bytes.size() < 6)
        return {};
    const auto decode = [&bytes, swfVersion](bool shortFlags) {
        QVector<ClipActionSet> sets;
        Reader r(bytes);
        r.u16();
        if (shortFlags)
            r.u16();
        else
            r.u32();
        while (r.remaining() >= (shortFlags ? 2 : 4) && sets.size() < 256) {
            const auto flags = shortFlags ? uint32_t(r.u16()) : r.u32();
            if (!flags)
                break;
            if (r.remaining() < 4)
                break;
            const auto size = r.u32();
            if (size > uint32_t(r.remaining()))
                break; // retain valid handlers decoded before a bad tail
            auto actionBytes = r.take(size);
            const auto keyPress = shortFlags ? 0x80u : (1u << 8);
            int keyCode = -1;
            if (flags & keyPress) {
                if (actionBytes.isEmpty())
                    continue;
                keyCode = uint8_t(actionBytes.front());
                actionBytes.remove(0, 1);
            }
            sets.push_back({flags, keyCode, 0,
                            Movie::decodeActionRecords(actionBytes, swfVersion)});
        }
        if (sets.size() == 256 && r.remaining() >= (shortFlags ? 2 : 4))
            fail("ClipAction record limit exceeded");
        return sets;
    };
    try {
        auto sets = decode(swfVersion < 6);
        if (!sets.isEmpty() && std::any_of(sets.cbegin(), sets.cend(),
                                           [](const ClipActionSet &set) {
                                               return !set.records.isEmpty();
                                           }))
            return sets;
    } catch (...) {
    }
    return decode(swfVersion >= 6);
}
static QVector<ClipActionSet> decodeButtonActionSets(const QByteArray &bytes, bool button2,
                                                    uint8_t swfVersion) {
    QVector<ClipActionSet> sets;
    if (!button2 || bytes.size() < 5)
        return sets;
    Reader r(bytes);
    r.u8();
    const auto offset = r.u16();
    const auto parseAt = [&bytes, swfVersion](qsizetype start) {
        QVector<ClipActionSet> parsed;
        if (start < 3 || start >= bytes.size())
            return parsed;
        Reader actions(bytes.mid(start));
        while (actions.remaining() >= 2 && parsed.size() < 256) {
            const auto size = actions.u16();
            uint16_t condition = 0;
            QByteArray payload;
            if (!size) {
                // The final BUTTONCONDACTION has a zero size, followed by its
                // condition flags and action stream through the enclosing tag.
                if (actions.remaining() < 2)
                    break;
                condition = actions.u16();
                payload = actions.take(actions.remaining());
            } else {
                // CondActionSize counts itself, the condition flags, and actions.
                if (size < 4 || size - 2 > uint16_t(actions.remaining()))
                    break;
                condition = actions.u16();
                payload = actions.take(size - 4);
            }
            const int keyCode = (condition & 0xfe00u)
                                    ? int((condition >> 9) & 0x7fu)
                                    : -1;
            uint32_t mask = 0;
            if (keyCode >= 0)
                mask |= 2u;
            // These raw flags follow the packed SWF bit-field layout and agree
            // with Ruffle's ButtonActionCondition values.
            if (condition & (0x0001u | 0x0020u))
                mask |= 16u; // idle-to-over-up / out-down-to-over-down
            if (condition & (0x0002u | 0x0010u | 0x0100u))
                mask |= 32u; // over-up/down to idle/out
            if (condition & (0x0004u | 0x0080u))
                mask |= 8u; // over-up/idle to over-down
            if (condition & 0x0008u)
                mask |= 4u; // over-down to over-up (release over the button)
            if (condition & 0x0040u)
                mask |= 128u; // out-down to idle (release outside the button)
            try {
                parsed.push_back({mask, keyCode, condition,
                                  Movie::decodeActionRecords(payload, swfVersion)});
            } catch (...) {
            }
            if (!size)
                break;
        }
        return parsed;
    };
    // ActionOffset is measured from the start of its UI16 field at byte 1 in
    // rawActions (after TrackAsMenu/reserved). Retain bounded producer bases.
    const QVector<qsizetype> starts = {1 + qsizetype(offset), 3 + qsizetype(offset),
                                       qsizetype(offset)};
    size_t bestAvailableRecordCount = 0;
    for (const auto start : starts) {
        const auto candidate = parseAt(start);
        size_t availableRecordCount = 0;
        for (const auto &set : candidate)
            for (const auto &record : set.records) {
                if (record.available && record.operandsValid)
                    ++availableRecordCount;
            }
        // Prefer interpretations that decode known, valid AVM1 actions. A
        // shifted candidate can otherwise win by treating a stray byte from
        // the condition header as an extra unknown action; on ties, retain
        // the spec's ActionOffset base tried first.
        const bool canonicalStart = start == starts.front();
        const bool betterRecovery = !sets.isEmpty() && bestAvailableRecordCount == 0 &&
                                    availableRecordCount > bestAvailableRecordCount;
        if ((canonicalStart && !candidate.isEmpty()) || betterRecovery ||
            (sets.isEmpty() && !candidate.isEmpty())) {
            sets = candidate;
            bestAvailableRecordCount = availableRecordCount;
        }
    }
    if (qEnvironmentVariableIsSet("NSR_TRACE_BUTTON_SCAN") && !sets.isEmpty()) {
        QStringList summary;
        for (const auto &set : sets)
            summary << (QString::number(set.conditionFlags) + QStringLiteral(":") +
                        QString::number(set.eventFlags) + QStringLiteral(":") +
                        QString::number(set.keyCode) + QStringLiteral(":") +
                        QString::number(set.records.size()));
        Logger::global().scoped("movie.button").debug(
            "selected Button2 actions offset=" + std::to_string(offset) +
            " records=" + summary.join(',').toStdString());
    }
    return sets;
}
static void skipButtonColorTransform(Reader &r) {
    const auto hasAdd = r.ub(1);
    const auto hasMult = r.ub(1);
    const auto bits = r.ub(4);
    for (int pass = 0; pass < 2; ++pass) {
        if (!(pass ? hasAdd : hasMult))
            continue;
        for (int channel = 0; channel < 4; ++channel)
            r.sb(bits);
    }
    r.align();
}
static QVector<ButtonRecord> decodeButtonRecords(const QByteArray &bytes, bool button2,
                                                 qsizetype *actionStart) {
    QVector<ButtonRecord> records;
    uint16_t actionOffset = 0;
    if (actionStart)
        *actionStart = -1;
    try {
        Reader r(bytes);
        if (button2) {
            if (r.remaining() < 3)
                return records;
            r.u8(); // reserved/trackAsMenu
            actionOffset = r.u16();
            if (!actionOffset) {
                // A number of exporters encode the record list immediately
                // after the offset field and leave the offset as zero. Parse
                // that bounded remainder instead of discarding the button.
                if (actionStart)
                    *actionStart = 3;
                r = Reader(bytes.mid(3));
            } else {
                if (actionOffset < 2 || actionOffset - 2 > uint16_t(r.remaining()))
                    return {};
                r = Reader(r.take(actionOffset - 2));
            }
        }
        while (r.remaining()) {
            const auto flags = r.u8();
            if (!flags) {
                if (actionStart)
                    *actionStart = button2 ? (1 + qsizetype(actionOffset)) : r.pos;
                return records;
            }
            if (r.remaining() < 4)
                return records;
            ButtonRecord record;
            record.stateFlags = flags;
            record.characterId = r.u16();
            record.depth = r.u16();
            record.matrix = r.matrix();
            if (button2)
                skipButtonColorTransform(r);
            if (button2 && (flags & 0x10)) {
                // ButtonRecord2 filter lists use the same bounded filter
                // payloads as PlaceObject3. Consume known records so the
                // state record remains usable even when the renderer does
                // not apply the filter to the button artwork.
                const auto count = r.u8();
                if (count > 32) {
                    Logger::global().scoped("movie.button").debug(
                        "button filter list exceeds bound; retaining opaque tail");
                    records.push_back(record);
                    return records;
                }
                bool opaqueFilterTail = false;
                for (uint8_t filter = 0; filter < count; ++filter) {
                    const auto kind = r.u8();
                    qsizetype bytes = 0;
                    if (kind == 0)
                        bytes = 23; // drop shadow
                    else if (kind == 1 || kind == 2)
                        bytes = kind == 1 ? 9 : 15; // blur / glow
                    else if (kind == 3)
                        bytes = 27; // bevel
                    else if (kind == 4 || kind == 5) {
                        const auto colors = r.u8();
                        if (colors > 32) {
                            Logger::global().scoped("movie.button").debug(
                                "button filter color count exceeds bound; retaining opaque tail");
                            records.push_back(record);
                            return records;
                        }
                        bytes = 19 + qsizetype(colors) * 5;
                    } else if (kind == 6) {
                        const auto columns = r.u8();
                        const auto rows = r.u8();
                        if (!columns || !rows || columns > 16 || rows > 16) {
                            Logger::global().scoped("movie.button").debug(
                                "button convolution dimensions exceed bound; retaining opaque tail");
                            records.push_back(record);
                            return records;
                        }
                        bytes = 13 + qsizetype(columns) * rows * 4;
                    } else if (kind == 7)
                        bytes = 80; // color matrix
                    else {
                        Logger::global().scoped("movie.button").debug(
                            "unsupported button filter kind retained as opaque tail");
                        opaqueFilterTail = true;
                        break;
                    }
                    if (bytes > r.remaining()) {
                        Logger::global().scoped("movie.button").debug(
                            "button filter payload truncated; retaining opaque tail");
                        records.push_back(record);
                        return records;
                    }
                    r.take(bytes);
                }
                if (opaqueFilterTail) {
                    records.push_back(record);
                    return records;
                }
            }
            // In BUTTONRECORD2, BlendMode follows the FilterList.
            if (button2 && (flags & 0x20))
                record.blendMode = r.u8();
            records.push_back(record);
            if (records.size() >= 256)
                return records;
        }
    } catch (const std::exception &error) {
        Logger::global().scoped("movie.button").warn(
            std::string("button record decode rejected: ") + error.what());
        // If filter-list decoding failed after a valid state header, preserve
        // that state with its transform and leave the optional filter payload
        // opaque. This keeps the button usable while the renderer safely
        // ignores producer-specific filter bytes.
        if (button2 && records.isEmpty() && bytes.size() >= 5) {
            try {
                Reader fallback(bytes.mid(5));
                const auto flags = fallback.u8();
                if (flags) {
                    ButtonRecord record;
                    record.stateFlags = flags;
                    record.characterId = fallback.u16();
                    record.depth = fallback.u16();
                    try {
                        record.matrix = fallback.matrix();
                        skipButtonColorTransform(fallback);
                    } catch (...) {
                        // Keep the decoded state usable with an identity
                        // transform when only the producer's matrix tail is
                        // truncated; all reads remain within the tag.
                        record.matrix = QTransform();
                    }
                    if (record.characterId && record.depth)
                        records.push_back(record);
                }
            } catch (...) {
            }
        }
        // A few exporters under-report the record region in Button2. If the
        // first record failed before anything was recovered, retry once with
        // the bounded remainder as the record region. The guard prevents a
        // same-size recursive retry and keeps malformed input bounded.
        if (button2 && records.isEmpty() && actionOffset > 0 &&
            actionOffset < uint16_t(bytes.size() - 5)) {
            auto retry = bytes;
            const auto length = uint16_t(bytes.size() - 5);
            retry[3] = char(length & 0xff);
            retry[4] = char((length >> 8) & 0xff);
            return decodeButtonRecords(retry, true, actionStart);
        }
        return records;
    }
    // Some legacy producers omit the zero record terminator when the tag
    // ends immediately after the final state. Preserve the records already
    // decoded instead of discarding the whole button. For a zero-offset
    // Button2, require a hit-test state before accepting the bounded fallback;
    // action-only payloads otherwise resemble a malformed record header.
    if (button2 && actionOffset == 0 &&
        !std::any_of(records.cbegin(), records.cend(), [](const ButtonRecord &record) {
            return (record.stateFlags & 8u) != 0;
        }))
        return {};
    return records;
}
/** Skip a shape style set embedded in a StateNewStyles morph edge record. */
static QColor color(Reader &r, bool alpha);

static uint32_t skipMorphEdgeStyles(Reader &r, int version) {
    const auto count = [&r, version]() {
        const auto narrow = r.u8();
        return uint32_t(version >= 2 && narrow == 0xff ? r.u16() : narrow);
    };
    const auto fillCount = count();
    for (uint32_t i = 0; i < fillCount; ++i) {
        const auto type = r.u8();
        if (type == 0) {
            color(r, version >= 3);
        } else if (type == 0x10 || type == 0x12 || type == 0x13) {
            r.matrix();
            const auto flags = r.u8();
            const auto stops = flags & 15;
            for (uint8_t stop = 0; stop < stops; ++stop) {
                r.u8();
                color(r, version >= 3);
            }
            if (type == 0x13)
                r.u16();
        } else if (type >= 0x40 && type <= 0x43) {
            r.u16();
            r.matrix();
        } else {
            fail("Unsupported fill in morph edge style set");
        }
    }

    const auto lineCount = count();
    for (uint32_t i = 0; i < lineCount; ++i) {
        r.u16();
        color(r, version >= 3);
    }
    Q_UNUSED(lineCount);
    return fillCount;
}

struct MorphContour {
    uint32_t fillStyle = 0;
    uint32_t lineStyle = 0;
    bool strokeOnly = false;
    QVector<QPointF> points;
};

/** Decode morph edge records into flattened endpoints for ratio interpolation. */
static QVector<QPointF> parseMorphEdges(Reader &r, QVector<uint32_t> *styles = nullptr,
                                        int version = 1,
                                        QVector<MorphContour> *contours = nullptr,
                                        bool captureUnstyled = false) {
    QVector<QPointF> points;
    QVector<uint32_t> *edgeStyles = styles;
    uint32_t fill0 = 0, fill1 = 0;
    uint32_t lineStyle = 0;
    const auto fillBits = r.ub(4);
    auto currentFillBits = fillBits;
    auto currentLineBits = r.ub(4);
    QPointF point;
    uint32_t fillBase = 0;
    unsigned records = 0;
    bool contourBreak = true;
    QHash<uint32_t, int> activeContours;
    const auto addContourPoints = [&](uint32_t style, const QVector<QPointF> &edge,
                                      bool strokeOnly = false) {
        if (!contours || edge.isEmpty())
            return;
        if (!style && captureUnstyled && !strokeOnly)
            style = 1;
        if (!style)
            return;
        const auto contourKey = strokeOnly ? (style | 0x80000000u) : style;
        auto index = activeContours.value(contourKey, -1);
        if (contourBreak || index < 0 || index >= contours->size() ||
            contours->at(index).points.isEmpty()) {
            contours->push_back({strokeOnly ? 0u : style,
                                 strokeOnly ? style : 0u,
                                 strokeOnly,
                                 {edge.front()}});
            index = contours->size() - 1;
            activeContours.insert(contourKey, index);
        }
        auto &path = (*contours)[index].points;
        if (path.back() == edge.front()) {
            for (qsizetype i = 1; i < edge.size(); ++i)
                path.push_back(edge[i]);
            return;
        }
        if (path.front() == edge.back()) {
            for (qsizetype i = edge.size() - 2; i >= 0; --i)
                path.prepend(edge[i]);
            return;
        }
        // The next edge can begin a separate contour for the same fill.
        contours->push_back({strokeOnly ? 0u : style,
                             strokeOnly ? style : 0u,
                             strokeOnly,
                             edge});
        activeContours.insert(contourKey, contours->size() - 1);
    };
    while (r.remaining() > 0) {
        if (++records > 1000000)
            fail("Too many morph edge records");
        if (!r.ub(1)) {
            const auto flags = r.ub(5);
            if (!flags)
                break;
            if (flags & 1) {
                const auto n = r.ub(5);
                point = {double(r.sb(n)), double(r.sb(n))};
                points.push_back(point);
                contourBreak = true;
                activeContours.clear();
            }
            if (flags & 2) {
                const auto index = currentFillBits ? r.ub(currentFillBits) : 0;
                fill0 = index ? fillBase + index : 0;
                contourBreak = true;
                activeContours.clear();
            }
            if (flags & 4) {
                const auto index = currentFillBits ? r.ub(currentFillBits) : 0;
                fill1 = index ? fillBase + index : 0;
                contourBreak = true;
                activeContours.clear();
            }
            if (flags & 8) {
                lineStyle = currentLineBits ? r.ub(currentLineBits) : 0;
                contourBreak = true;
                activeContours.clear();
            }
            if (flags & 16) {
                r.align();
                fillBase += skipMorphEdgeStyles(r, version);
                currentFillBits = r.ub(4);
                currentLineBits = r.ub(4);
                contourBreak = true;
                activeContours.clear();
            }
            continue;
        }
        const auto straight = r.ub(1);
        const auto n = r.ub(4) + 2;
        if (straight) {
            const auto general = r.ub(1);
            int dx = 0, dy = 0;
            if (general) {
                dx = r.sb(n); dy = r.sb(n);
            } else if (r.ub(1)) {
                dy = r.sb(n);
            } else {
                dx = r.sb(n);
            }
            const auto start = point;
            point += QPointF(dx, dy);
            const QVector<QPointF> edge{start, point};
            points.push_back(point);
            if (edgeStyles)
                edgeStyles->push_back(fill1 ? fill1 : fill0);
            if (fill0)
                addContourPoints(fill0, {edge.back(), edge.front()});
            if (fill1)
                addContourPoints(fill1, edge);
            if (lineStyle)
                addContourPoints(lineStyle, edge, true);
            if (!fill0 && !fill1 && !lineStyle && captureUnstyled)
                addContourPoints(1, edge);
            contourBreak = false;
            continue;
        }

        const QPointF start = point;
        const auto controlX = r.sb(n);
        const auto controlY = r.sb(n);
        const QPointF control = start + QPointF(controlX, controlY);
        const auto anchorX = r.sb(n);
        const auto anchorY = r.sb(n);
        const QPointF end = control + QPointF(anchorX, anchorY);
        constexpr int curveSegments = 8;
        QVector<QPointF> edge{start};
        edge.reserve(curveSegments + 1);
        for (int segment = 1; segment <= curveSegments; ++segment) {
            const auto t = double(segment) / curveSegments;
            const auto inverse = 1. - t;
            point = inverse * inverse * start + 2. * inverse * t * control + t * t * end;
            edge.push_back(point);
            points.push_back(point);
            if (edgeStyles)
                edgeStyles->push_back(fill1 ? fill1 : fill0);
        }
        if (fill0) {
            auto reversed = edge;
            std::reverse(reversed.begin(), reversed.end());
            addContourPoints(fill0, reversed);
        }
        if (fill1)
            addContourPoints(fill1, edge);
        if (lineStyle)
            addContourPoints(lineStyle, edge, true);
        if (!fill0 && !fill1 && !lineStyle && captureUnstyled)
            addContourPoints(1, edge);
        contourBreak = false;
    }
    r.align();
    return points;
}
static QVector<uint32_t> resampleMorphStyles(const QVector<uint32_t> &styles, int count) {
    QVector<uint32_t> result;
    if (count <= 0)
        return result;
    result.reserve(count);
    if (styles.isEmpty()) {
        result.fill(0, count);
        return result;
    }
    for (int i = 0; i < count; ++i) {
        const auto index = std::min(int(styles.size()) - 1,
                                    int((qint64(i) * styles.size()) / count));
        result.push_back(styles[index]);
    }
    return result;
}
static QVector<QPointF> recoverMorphEdges(const QByteArray &data, qsizetype start,
                                          QVector<uint32_t> *styles = nullptr, int version = 1) {
    if (start < 0 || start >= data.size())
        return {};
    const auto limit = std::min(data.size(), start + qsizetype(64));
    for (auto scan = start; scan + 2 < limit; ++scan) {
        QVector<uint32_t> candidateStyles;
        Reader candidate(data.mid(scan, limit - scan));
        auto recovered = parseMorphEdges(candidate, &candidateStyles, version);
        if (recovered.size() >= 3) {
            if (styles)
                *styles = std::move(candidateStyles);
            return recovered;
        }
    }
    return {};
}
static QVector<QPointF> resampleMorphPath(const QVector<QPointF> &path, int count, bool closed) {
    if (path.isEmpty() || count <= 0 || path.size() == count)
        return path;
    QVector<QPointF> result;
    result.reserve(count);
    if (path.size() == 1 || count == 1) {
        result.fill(path.front(), count);
        return result;
    }
    QVector<double> lengths(path.size());
    double total = 0.;
    for (int i = 1; i < path.size(); ++i) {
        total += QLineF(path[i - 1], path[i]).length();
        lengths[i] = total;
    }
    if (closed)
        total += QLineF(path.back(), path.front()).length();
    if (total <= 0.) {
        result.fill(path.front(), count);
        return result;
    }
    for (int i = 0; i < count; ++i) {
        const auto distance = closed ? total * i / count : total * i / (count - 1);
        int segment = 1;
        while (segment < lengths.size() && lengths[segment] < distance)
            ++segment;
        if (segment == lengths.size() && closed) {
            const auto segmentLength = total - lengths.back();
            const auto fraction = segmentLength > 0. ? (distance - lengths.back()) / segmentLength : 0.;
            result.push_back(path.back() + (path.front() - path.back()) * fraction);
        } else if (segment == lengths.size()) {
            result.push_back(path.back());
        } else {
            const auto segmentLength = lengths[segment] - lengths[segment - 1];
            const auto fraction = segmentLength > 0.
                                      ? (distance - lengths[segment - 1]) / segmentLength
                                      : 0.;
            result.push_back(path[segment - 1] + (path[segment] - path[segment - 1]) * fraction);
        }
    }
    return result;
}
static QColor color(Reader &r, bool alpha) {
    auto red = r.u8(), green = r.u8(), blue = r.u8();
    return {red, green, blue, alpha ? r.u8() : 255};
}
static QByteArray inflateBytes(const QByteArray &data, size_t size) {
    auto b = flashlite::inflateZlib(
        std::span(reinterpret_cast<const uint8_t *>(data.constData()), size_t(data.size())), size);
    return QByteArray(reinterpret_cast<const char *>(b.data()), b.size());
}
struct Cxform {
    double alpha = 1;
    QVector3D mul{1, 1, 1};
    QVector3D add{0, 0, 0};
};
static Cxform cxform(Reader &r, bool alpha) {
    auto add = r.ub(1), mul = r.ub(1), n = r.ub(4);
    Cxform result;
    for (unsigned i = 0; i < (alpha ? 4 : 3); ++i)
        if (mul) {
            auto v = r.sb(n);
            if (i == 3)
                result.alpha = v / 256.;
            else
                result.mul[int(i)] = float(v / 256.);
        }
    if (add) {
        for (unsigned i = 0; i < (alpha ? 4 : 3); ++i)
            if (i < 3)
                result.add[int(i)] = float(r.sb(n));
            else
                r.sb(n);
    }
    r.align();
    return result;
}
Fill Movie::parseFill(Reader &r, int v) {
    Fill f;
    auto type = r.u8();
    if (type == 0) {
        f.brush = color(r, v >= 3);
        return f;
    }
    if (type >= 0x40 && type <= 0x43) {
        f.bitmap = r.u16();
        auto m = r.matrix();
        f.transform = {m.m11() / 20., m.m12() / 20., m.m21() / 20., m.m22() / 20., m.dx(), m.dy()};
        return f;
    }
    if (type == 0x10 || type == 0x12 || type == 0x13) {
        auto matrix = r.matrix();
        auto flags = r.u8();
        auto count = flags & 15;
        QGradientStops stops;
        for (int i = 0; i < count; ++i) {
            auto ratio = r.u8();
            auto c = color(r, v >= 3);
            stops << QGradientStop(ratio / 255., c);
        }
        double focal = type == 0x13 ? int16_t(r.u16()) / 256. : 0;
        if (type == 0x10) {
            QLinearGradient g(-819.2, 0, 819.2, 0);
            g.setStops(stops);
            g.setSpread((flags >> 6) == 1   ? QGradient::ReflectSpread
                        : (flags >> 6) == 2 ? QGradient::RepeatSpread
                                            : QGradient::PadSpread);
            f.brush = QBrush(g);
        } else {
            QRadialGradient g(QPointF(0, 0), 819.2, QPointF(focal * 819.2, 0));
            g.setStops(stops);
            g.setSpread((flags >> 6) == 1   ? QGradient::ReflectSpread
                        : (flags >> 6) == 2 ? QGradient::RepeatSpread
                                            : QGradient::PadSpread);
            f.brush = QBrush(g);
        }
        f.brush.setTransform(matrix);
        return f;
    }
    fail("Unsupported fill type");
    return f;
}
struct Edge {
    QPointF from, to, control;
    bool curve = false;
};
using EdgeSegment = std::deque<Edge>;

static QPainterPath connectEdgeSegments(std::vector<std::vector<Edge>> segments) {
    QPainterPath p;
    p.setFillRule(Qt::OddEvenFill);
    // Segment order follows MoveTo records, but neighboring pieces of a fill
    // may still be emitted out of contour order. Keep directed starts/ends
    // indexed so pieces can be joined at either end without scanning the full
    // edge list for every glyph contour.
    using Endpoint = std::pair<double, double>;
    const auto endpoint = [](QPointF point) { return Endpoint{point.x(), point.y()}; };
    struct PendingSegment {
        EdgeSegment edges;
        bool active = true;
    };
    std::vector<PendingSegment> pending;
    std::map<Endpoint, std::vector<size_t>> starts;
    std::map<Endpoint, std::vector<size_t>> ends;
    const auto firstActive = [&pending](const auto &index, Endpoint point,
                                        size_t minimum) -> std::optional<size_t> {
        const auto found = index.find(point);
        if (found == index.end())
            return std::nullopt;
        for (const auto indexValue : found->second)
            if (indexValue >= minimum && pending[indexValue].active)
                return indexValue;
        return std::nullopt;
    };
    for (auto &input : segments) {
        if (input.empty())
            continue;
        EdgeSegment current(input.begin(), input.end());
        while (current.front().from != current.back().to) {
            std::optional<size_t> before;
            std::optional<size_t> after;
            if (const auto candidate = firstActive(ends, endpoint(current.front().from), 0)) {
                if (pending[*candidate].edges.back().to == current.front().from)
                    before = candidate;
            }
            if (const auto candidate = firstActive(starts, endpoint(current.back().to), 0)) {
                if (pending[*candidate].edges.front().from == current.back().to)
                    after = candidate;
            }
            if (!before && !after)
                break;
            const bool appendBefore = before && (!after || *before < *after);
            const auto matched = appendBefore ? *before : *after;
            if (appendBefore) {
                EdgeSegment joined = std::move(pending[matched].edges);
                joined.insert(joined.end(), current.begin(), current.end());
                current = std::move(joined);
            } else {
                current.insert(current.end(), pending[matched].edges.begin(),
                               pending[matched].edges.end());
            }
            pending[matched].active = false;
        }
        const auto index = pending.size();
        starts[endpoint(current.front().from)].push_back(index);
        ends[endpoint(current.back().to)].push_back(index);
        pending.push_back({std::move(current), true});
    }
    for (const auto &segment : pending) {
        if (!segment.active || segment.edges.empty())
            continue;
        p.moveTo(segment.edges.front().from / 20.);
        for (const auto &edge : segment.edges) {
            if (edge.curve)
                p.quadTo(edge.control / 20., edge.to / 20.);
            else
                p.lineTo(edge.to / 20.);
        }
        if (segment.edges.front().from == segment.edges.back().to)
            p.closeSubpath();
    }
    return p;
}

static QPainterPath connectEdges(std::vector<Edge> edges) {
    std::vector<std::vector<Edge>> segments;
    segments.reserve(edges.size());
    for (auto &edge : edges)
        segments.push_back({std::move(edge)});
    return connectEdgeSegments(std::move(segments));
}
static QPainterPath parseGlyphPath(Reader &r) {
    const auto fillBits = r.ub(4);
    const auto lineBits = r.ub(4);
    QMap<uint32_t, std::vector<Edge>> filledEdges;
    QPointF point;
    uint32_t fill0 = 0;
    uint32_t fill1 = 0;
    while (r.remaining()) {
        if (!r.ub(1)) {
            const auto flags = r.ub(5);
            if (!flags)
                break;
            if (flags & 1) {
                const auto n = r.ub(5);
                point = {double(r.sb(n)), double(r.sb(n))};
            }
            if (flags & 2) fill0 = r.ub(fillBits);
            if (flags & 4) fill1 = r.ub(fillBits);
            if (flags & 8) r.ub(lineBits);
            if (flags & 16) { r.align(); break; }
            continue;
        }
        Edge edge;
        edge.from = point;
        const auto straight = r.ub(1);
        const auto n = r.ub(4) + 2;
        if (straight) {
            int x = 0, y = 0;
            if (r.ub(1)) { x = r.sb(n); y = r.sb(n); }
            else if (r.ub(1)) y = r.sb(n);
            else x = r.sb(n);
            point += QPointF(x, y);
        } else {
            const auto cx = r.sb(n), cy = r.sb(n);
            edge.control = point + QPointF(cx, cy);
            const auto anchorX = r.sb(n);
            const auto anchorY = r.sb(n);
            point = edge.control + QPointF(anchorX, anchorY);
            edge.curve = true;
        }
        edge.to = point;
        if (fill0) {
            auto reversed = edge;
            std::swap(reversed.from, reversed.to);
            filledEdges[fill0].push_back(reversed);
        }
        if (fill1)
            filledEdges[fill1].push_back(edge);
    }
    r.align();
    QPainterPath path;
    for (auto it = filledEdges.begin(); it != filledEdges.end(); ++it)
        path.addPath(connectEdges(std::move(it.value())));
    // addPath may import a source path's fill rule; reassert the glyph shape's
    // nonzero rule after combining the per-style contours.
    path.setFillRule(Qt::WindingFill);
    return path;
}
Shape Movie::parseShape(Reader &r, int version) {
    Shape shape;
    shape.bounds = r.rect();
    if (version == 4) {
        r.rect();
        const auto flags = r.u8();
        if (flags & 0x04)
            shape.fillRule = Qt::WindingFill;
    }
    std::vector<Fill> fills(1);
    std::vector<QPen> lines(1);
    std::vector<Fill> lineFills(1);
    std::vector<std::vector<std::vector<Edge>>> filled(1);
    std::vector<std::vector<Edge>> activeFill0(1), activeFill1(1), stroked(1);
    const auto flushFill0 = [&filled, &activeFill0](unsigned style) {
        if (style && style < activeFill0.size() && !activeFill0[style].empty()) {
            auto segment = std::move(activeFill0[style]);
            std::reverse(segment.begin(), segment.end());
            for (auto &edge : segment)
                std::swap(edge.from, edge.to);
            filled[style].push_back(std::move(segment));
            activeFill0[style].clear();
        }
    };
    const auto flushFill1 = [&filled, &activeFill1](unsigned style) {
        if (style && style < activeFill1.size() && !activeFill1[style].empty()) {
            filled[style].push_back(std::move(activeFill1[style]));
            activeFill1[style].clear();
        }
    };
    const auto flushFills = [&fills, &flushFill0, &flushFill1]() {
        for (unsigned style = 1; style < fills.size(); ++style) {
            flushFill0(style);
            flushFill1(style);
        }
    };
    auto styles = [&]() {
        auto n = r.u8();
        unsigned count = version >= 2 && n == 255 ? r.u16() : n;
        for (unsigned i = 0; i < count; ++i)
            fills.push_back(parseFill(r, version));
        filled.resize(fills.size());
        activeFill0.resize(fills.size());
        activeFill1.resize(fills.size());
        n = r.u8();
        count = version >= 2 && n == 255 ? r.u16() : n;
        for (unsigned i = 0; i < count; ++i) {
            double width = r.u16() / 20.;
            QPen pen;
            pen.setWidthF(width);
            pen.setCapStyle(Qt::RoundCap);
            pen.setJoinStyle(Qt::RoundJoin);
            if (version == 4) {
                auto cap = r.ub(2), join = r.ub(2), hasFill = r.ub(1);
                auto noH = r.ub(1), noV = r.ub(1);
                r.ub(1);
                r.ub(5);
                r.ub(1);
                auto endCap = r.ub(2);
                r.align();
                if (noH || noV || cap != endCap)
                    warning("Some advanced stroke scaling/caps are approximated");
                pen.setCapStyle(cap == 1 ? Qt::FlatCap : cap == 2 ? Qt::SquareCap : Qt::RoundCap);
                pen.setJoinStyle(join == 1   ? Qt::BevelJoin
                                 : join == 2 ? Qt::MiterJoin
                                             : Qt::RoundJoin);
                if (join == 2)
                    pen.setMiterLimit(r.u16() / 256.);
                if (hasFill) {
                    auto fill = parseFill(r, version);
                    pen.setBrush(fill.brush);
                    lineFills.push_back(fill);
                } else
                {
                    pen.setColor(color(r, true));
                    lineFills.push_back({});
                }
            } else
            {
                pen.setColor(color(r, version >= 3));
                lineFills.push_back({});
            }
            lines.push_back(pen);
        }
        stroked.resize(lines.size());
    };
    styles();
    size_t fillLayerStart = 0;
    size_t lineLayerStart = 0;
    const auto flushPaintLayer = [&]() {
        // A StateNewStyles record starts a new shape-rendering layer. Within
        // each layer, SWF renderers paint fills in style-table order, then
        // strokes in line-style order. Flattening all tables across that
        // boundary moves outlines across later fills.
        for (size_t i = fillLayerStart + 1; i < fills.size(); ++i)
            if (!filled[i].empty()) {
                Layer layer;
                layer.fill = fills[i];
                layer.path = connectEdgeSegments(std::move(filled[i]));
                layer.path.setFillRule(shape.fillRule);
                shape.layers.push_back(std::move(layer));
            }
        for (size_t i = lineLayerStart + 1; i < lines.size(); ++i)
            if (!stroked[i].empty()) {
                Layer layer;
                layer.pen = lines[i];
                if (i < lineFills.size())
                    layer.strokeFill = lineFills[i];
                layer.stroke = true;
                for (auto &edge : stroked[i]) {
                    if (layer.path.isEmpty() || layer.path.currentPosition() != edge.from / 20.)
                        layer.path.moveTo(edge.from / 20.);
                    if (edge.curve)
                        layer.path.quadTo(edge.control / 20., edge.to / 20.);
                    else
                        layer.path.lineTo(edge.to / 20.);
                }
                shape.layers.push_back(std::move(layer));
            }
        fillLayerStart = fills.size() - 1;
        lineLayerStart = lines.size() - 1;
    };
    unsigned fb = r.ub(4), lb = r.ub(4), f0 = 0, f1 = 0, line = 0, fillBase = 0, lineBase = 0;
    QPointF point(0, 0);
    unsigned records = 0;
    while (true) {
        if (++records > 1000000 || ++geometryRecords > 1000000)
            fail("Too many shape records");
        if (!r.ub(1)) {
            auto flags = r.ub(5);
            if (!flags)
                break;
            if (flags & 1) {
                flushFills();
                auto n = r.ub(5);
                auto x = r.sb(n), y = r.sb(n);
                point = {double(x), double(y)};
            }
            if (flags & 2) {
                flushFill0(f0);
                auto i = r.ub(fb);
                f0 = i ? fillBase + i : 0;
            }
            if (flags & 4) {
                flushFill1(f1);
                auto i = r.ub(fb);
                f1 = i ? fillBase + i : 0;
            }
            if (flags & 8) {
                auto i = r.ub(lb);
                line = i ? lineBase + i : 0;
            }
            if (flags & 16) {
                flushFills();
                flushPaintLayer();
                r.align();
                fillBase = fills.size() - 1;
                lineBase = lines.size() - 1;
                styles();
                fb = r.ub(4);
                lb = r.ub(4);
            }
            continue;
        }
        Edge e;
        e.from = point;
        auto straight = r.ub(1);
        auto n = r.ub(4) + 2;
        if (straight) {
            int x = 0, y = 0;
            if (r.ub(1)) {
                x = r.sb(n);
                y = r.sb(n);
            } else if (r.ub(1))
                y = r.sb(n);
            else
                x = r.sb(n);
            point += QPointF(x, y);
        } else {
            auto x = r.sb(n), y = r.sb(n);
            e.control = point + QPointF(x, y);
            x = r.sb(n);
            y = r.sb(n);
            point = e.control + QPointF(x, y);
            e.curve = true;
        }
        e.to = point;
        if (f0 >= fills.size() || f1 >= fills.size() || line >= lines.size())
            fail("Shape style index out of bounds");
        if (f0) {
            activeFill0[f0].push_back(e);
        }
        if (f1)
            activeFill1[f1].push_back(e);
        if (line)
            stroked[line].push_back(e);
    }
    r.align();
    flushFills();
    flushPaintLayer();
    return shape;
}
std::unique_ptr<Movie> Movie::load(const QString &path) {
    auto logger = Logger::global().scoped("movie");
    logger.debug("loading " + path.toStdString());
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        fail(f.errorString());
    if (f.size() > 256 * 1024 * 1024)
        fail("SWF exceeds 256 MiB input limit");
    return loadBytes(f.readAll(), QFileInfo(path).absoluteFilePath());
}

std::unique_ptr<Movie> Movie::loadBytes(const QByteArray &bytes, QString virtualPath) {
    auto logger = Logger::global().scoped("movie");
    if (bytes.size() > 256 * 1024 * 1024)
        fail("SWF exceeds 256 MiB input limit");
    auto movie = std::make_unique<Movie>();
    movie->path = std::move(virtualPath);
    movie->hash = QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex();
    movie->swf = flashlite::Swf::parse(
        std::span(reinterpret_cast<const uint8_t *>(bytes.constData()), size_t(bytes.size())));
    auto &swf = movie->swf;
    Reader r(QByteArray(reinterpret_cast<const char *>(swf.body.data()), swf.body.size()));
    r.rect();
    r.u16();
    r.u16();
    logger.debug("timeline tag stream starts at byte " + std::to_string(r.pos) +
                 " of " + std::to_string(r.data.size()));
    try {
        movie->timeline = movie->parseTags(r, 0);
    } catch (const std::exception &e) {
        // A few large archival exports contain a corrupt optional root tag
        // after substantial assets have already decoded. Preserve those
        // assets behind an empty timeline only for bounded large inputs;
        // compact malformed fixtures remain strict parse failures.
        if (swf.body.size() < kDegradedRecoveryBytes)
            throw;
        movie->warning(QString("Root timeline decode failed: %1").arg(e.what()));
        movie->timeline.frames.push_back({});
        Logger::global().scoped("movie.timeline").warn(
            "large movie root timeline recovery: " + std::string(e.what()));
    }
    movie->resolveStaticTextGlyphs();
    movie->validateReferences();
    if (movie->timeline.frames.size() != swf.frames)
        movie->warning("Root frame count differs from the SWF header");
    logger.info("loaded " + movie->summary().toStdString());
    return movie;
}

void Movie::resolveStaticTextGlyphs() {
    // DefineText may precede its font metadata. Resolve each retained run
    // after the full tag stream so font changes and advances remain intact.
    for (auto it = staticTexts.begin(); it != staticTexts.end(); ++it) {
        QString content;
        for (auto &run : it->runs) {
            const auto codes = fontGlyphCodes.value(run.fontId);
            run.text.clear();
            run.text.reserve(run.glyphs.size());
            for (const auto &glyph : run.glyphs)
                run.text.append(glyph.index < codes.size()
                                    ? QChar(codes[int(glyph.index)])
                                    : QChar(0x25a1));
            content += run.text;
        }
        if (!content.isEmpty())
            textContent.insert(it.key(), content);
    }
    // Keep compatibility metadata for recovered text records that could not
    // be parsed into the structured representation.
    for (auto it = textGlyphs.cbegin(); it != textGlyphs.cend(); ++it) {
        if (staticTexts.contains(it.key()))
            continue;
        const auto fontId = textFontIds.value(it.key(), 0);
        const auto codes = fontGlyphCodes.value(fontId);
        if (codes.isEmpty())
            continue;
        QString content;
        content.reserve(it.value().size());
        for (const auto glyph : it.value())
            content.append(glyph < codes.size() ? QChar(codes[int(glyph)]) : QChar(0x25A1));
        if (!content.isEmpty())
            textContent.insert(it.key(), content);
    }
}

QVector<TextRenderCommand> Movie::buildTextCommands(uint16_t textId) const {
    QVector<TextRenderCommand> commands;
    const auto definition = staticTexts.constFind(textId);
    if (definition == staticTexts.cend())
        return commands;
    commands.reserve(definition->runs.size());
    for (const auto &run : definition->runs) {
        if (run.glyphs.isEmpty())
            continue;
        const auto paths = fontGlyphPaths.value(run.fontId);
        const auto codes = fontGlyphCodes.value(run.fontId);
        const auto hasOutline = [&paths, &codes](const TextGlyph &glyph) {
            if (glyph.index >= paths.size() || glyph.index >= codes.size())
                return false;
            if (!paths[int(glyph.index)].isEmpty())
                return true;
            // A space has no contour by design. Its authored advance still
            // positions the following glyph, so it must not force the whole
            // DefineText run onto a host-font substitute.
            return QChar(codes[int(glyph.index)]).isSpace();
        };
        const bool complete = std::all_of(
            run.glyphs.cbegin(), run.glyphs.cend(), hasOutline);
        const bool embeddedOutlinesRequested =
            qEnvironmentVariableIsSet("NSR_USE_EMBEDDED_TEXT_OUTLINES");
        const bool useEmbeddedOutlines = complete && embeddedOutlinesRequested;
        QPainterPath path;
        if (useEmbeddedOutlines) {
            qreal penX = run.offset.x();
            for (const auto &glyph : run.glyphs) {
                if (paths[int(glyph.index)].isEmpty()) {
                    penX += double(glyph.advance) / 20.;
                    continue;
                }
                QTransform glyphTransform;
                glyphTransform.translate(penX, run.offset.y());
                // Glyph coordinates use a font-version-specific em square.
                // parseGlyphPath already converts the outline from twips to
                // pixels, so apply the authored TextHeight relative to that
                // em square before the display transform.
                const auto emScale = fontGlyphEmScales.value(run.fontId, 1024.);
                const auto glyphScale = double(run.fontHeight) / emScale;
                glyphTransform.scale(glyphScale, glyphScale);
                auto glyphPath = glyphTransform.map(paths[int(glyph.index)]);
                glyphPath.setFillRule(paths[int(glyph.index)].fillRule());
                path.addPath(glyphPath);
                penX += double(glyph.advance) / 20.;
            }
            path.setFillRule(Qt::WindingFill);
        } else if (!run.text.isEmpty()) {
            const auto family = fontNames.value(run.fontId, QStringLiteral("Sans Serif"));
            QFont font(family);
            font.setStyleHint(QFont::SansSerif);
            font.setBold(fontBold.value(run.fontId, false));
            font.setItalic(fontItalic.value(run.fontId, false));
            font.setPixelSize(std::clamp(int(std::lround(double(run.fontHeight) / 20.)), 6, 96));
            const auto codes = fontGlyphCodes.value(run.fontId);
            const bool haveCodes = std::all_of(
                run.glyphs.cbegin(), run.glyphs.cend(), [&codes](const TextGlyph &glyph) {
                    return glyph.index < codes.size();
                });
            if (haveCodes) {
                // DefineText carries an advance for each glyph. Host font
                // metrics can differ from the embedded font, so place fallback
                // outlines at the SWF advances instead of letting QFont reflow
                // the run and crowd neighboring glyphs.
                auto penX = run.offset.x();
                for (const auto &glyph : run.glyphs) {
                    const auto character = QString(QChar(codes[int(glyph.index)]));
                    QPainterPath glyphPath;
                    glyphPath.addText(QPointF(0, 0), font, character);
                    const auto naturalAdvance = QFontMetricsF(font).horizontalAdvance(character);
                    const auto authoredAdvance = double(glyph.advance) / 20.;
                    QTransform glyphTransform;
                    glyphTransform.translate(penX, run.offset.y());
                    if (authoredAdvance > 0. && naturalAdvance > authoredAdvance)
                        glyphTransform.scale(authoredAdvance / naturalAdvance, 1.);
                    path.addPath(glyphTransform.map(glyphPath));
                    penX += authoredAdvance;
                }
            } else {
                path.addText(run.offset, font, run.text);
            }
        }
        if (path.isEmpty())
            continue;
        if (qEnvironmentVariableIsSet("NSR_TRACE_TEXT")) {
            std::string glyphDetails;
            for (const auto &glyph : run.glyphs) {
                const auto bounds = glyph.index < paths.size()
                                        ? paths[int(glyph.index)].boundingRect()
                                        : QRectF{};
                if (!glyphDetails.empty())
                    glyphDetails += ";";
                glyphDetails += std::to_string(glyph.index) + ":" +
                                std::to_string(glyph.advance) + "@" +
                                std::to_string(bounds.x()) + "," +
                                std::to_string(bounds.y()) + "," +
                                std::to_string(bounds.width()) + "," +
                                std::to_string(bounds.height());
            }
            Logger::global().scoped("movie.text").debug(
                "command id=" + std::to_string(textId) + " font=" +
                std::to_string(run.fontId) + " sizeTwips=" +
                std::to_string(run.fontHeight) + " offset=" +
                std::to_string(run.offset.x()) + "," + std::to_string(run.offset.y()) +
                " family=" + fontNames.value(run.fontId, QStringLiteral("Sans Serif")).toStdString() +
                " outlinesComplete=" + (complete ? "yes" : "no") +
                " outlineMode=" + (useEmbeddedOutlines ? "embedded"
                                    : complete ? "host-fallback:outlines-disabled"
                                               : "host-fallback:missing-glyph-outline") +
                " color=" + run.color.name(QColor::HexArgb).toStdString() +
                " matrix=" + std::to_string(definition->matrix.m11()) + "," +
                std::to_string(definition->matrix.m12()) + "," +
                std::to_string(definition->matrix.m21()) + "," +
                std::to_string(definition->matrix.m22()) + "," +
                std::to_string(definition->matrix.dx()) + "," +
                std::to_string(definition->matrix.dy()) + " glyphs=" +
                std::to_string(run.glyphs.size()) + " text=" + run.text.toStdString() +
                " glyphData=" + glyphDetails +
                " pathBounds=" + std::to_string(path.boundingRect().x()) + "," +
                std::to_string(path.boundingRect().y()) + "," +
                std::to_string(path.boundingRect().width()) + "," +
                std::to_string(path.boundingRect().height()));
        }
        auto transformedPath = definition->matrix.map(path);
        transformedPath.setFillRule(path.fillRule());
        commands.push_back({std::move(transformedPath), run.color});
    }
    return commands;
}

unsigned Movie::missingTextGlyphCount(uint16_t textId) const {
    const auto glyphs = textGlyphs.value(textId);
    const auto paths = fontGlyphPaths.value(textFontIds.value(textId));
    unsigned missing = glyphs.isEmpty() ? 1u : 0u;
    for (const auto glyph : glyphs)
        if (glyph >= paths.size() || paths.value(int(glyph)).isEmpty())
            ++missing;
    return missing;
}

bool Movie::applyEditableKey(int key, int modifiers) {
    Q_UNUSED(modifiers);
    if (editableTextAssets.isEmpty())
        return false;
    const auto id = editableTextTarget && editableTextAssets.contains(editableTextTarget)
                        ? editableTextTarget
                        : *editableTextAssets.cbegin();
    if (editableTextReadOnly.value(id, false))
        return false;
    auto editor = editableTextEditors.find(id);
    if (editor == editableTextEditors.end())
        return false;
    if (!editor->handleKey(key, modifiers))
        return false;
    textContent.insert(id, editor->value());
    invalidatePlacementCache();
    return true;
}

bool Movie::applyEditableText(const QString &value) {
    if (editableTextAssets.isEmpty())
        return false;
    const auto id = editableTextTarget && editableTextAssets.contains(editableTextTarget)
                        ? editableTextTarget
                        : *editableTextAssets.cbegin();
    if (editableTextReadOnly.value(id, false))
        return false;
    auto editor = editableTextEditors.find(id);
    if (editor == editableTextEditors.end() || !editor->insertText(value))
        return false;
    textContent.insert(id, editor->value());
    invalidatePlacementCache();
    return true;
}

QString Movie::takeEditableSubmission() {
    if (editableTextAssets.isEmpty())
        return {};
    const auto id = editableTextTarget && editableTextAssets.contains(editableTextTarget)
                        ? editableTextTarget
                        : *editableTextAssets.cbegin();
    const auto editor = editableTextEditors.find(id);
    if (editor == editableTextEditors.end())
        return {};
    return editor->takeSubmission();
}

QJsonObject Movie::editableTextState() const {
    QJsonObject state;
    for (auto it = editableTextEditors.cbegin(); it != editableTextEditors.cend(); ++it)
        state.insert(QString::number(it.key()), it.value().state());
    return state;
}

void Movie::restoreEditableTextState(const QJsonObject &state) {
    for (auto it = state.begin(); it != state.end(); ++it) {
        bool ok = false;
        const auto id = it.key().toUShort(&ok);
        if (!ok || !editableTextEditors.contains(id))
            continue;
        if (it.value().isString())
            editableTextEditors[id].setValue(it.value().toString());
        else if (it.value().isObject())
            editableTextEditors[id].restoreState(it.value().toObject());
        else
            continue;
        textContent.insert(id, editableTextEditors[id].value());
    }
}

uint16_t Movie::editableTextAtPoint(uint64_t tick, QPointF point, QSize size) const {
    if (size.isEmpty() || timeline.frames.empty())
        return 0;
    const QRectF bounds(swf.x, swf.y, swf.width, swf.height);
    const auto scale = std::min(size.width() / bounds.width(), size.height() / bounds.height());
    QTransform view;
    view.translate((size.width() - bounds.width() * scale) / 2,
                   (size.height() - bounds.height() * scale) / 2);
    view.scale(scale, scale);
    view.translate(-bounds.left(), -bounds.top());
    bool valid = false;
    const auto local = view.inverted(&valid).map(point);
    if (!valid)
        return 0;
    const auto &frame = timeline.frames[size_t(tick % timeline.frames.size())];
    for (auto it = frame.cend(); it != frame.cbegin();) {
        --it;
        if (!editableTextAssets.contains(it->id) || !editableTextBounds.contains(it->id))
            continue;
        if (it->matrix.mapRect(editableTextBounds.value(it->id)).contains(local))
            return it->id;
    }
    return 0;
}

bool Movie::focusEditableText(uint64_t tick, bool backwards) const {
    if (editableTextAssets.isEmpty())
        return false;
    QVector<uint16_t> order;
    if (!timeline.frames.empty()) {
        const auto &frame = timeline.frames[size_t(tick % timeline.frames.size())];
        for (auto it = frame.cbegin(); it != frame.cend(); ++it)
            if (editableTextAssets.contains(it->id) && !order.contains(it->id))
                order.push_back(it->id);
    }
    for (const auto id : editableTextAssets)
        if (!order.contains(id))
            order.push_back(id);
    if (order.isEmpty())
        return false;
    auto index = order.indexOf(editableTextTarget);
    if (index < 0)
        index = backwards ? 0 : -1;
    index = backwards ? (index - 1 + order.size()) % order.size()
                      : (index + 1) % order.size();
    editableTextTarget = order.at(index);
    return true;
}

QString Movie::editableTextDisplayValue(uint16_t id) const {
    const auto value = textContent.value(id);
    if (!editableTextPassword.value(id, false))
        return value;
    QString masked;
    masked.reserve(value.size());
    for (const auto ch : value)
        masked.append(ch == '\n' || ch == '\r' ? ch : QChar(0x2022));
    return masked;
}

/** Blend two affine SWF placement matrices component-wise by `weight` in [0,1].
 *  Only the six 2D terms are mixed: Qt6 keeps translation in dx()/dy(), so the
 *  m13()/m23() perspective slots must not be touched by a placement tween.
 *  @param from Start-of-tween matrix (weight 0).
 *  @param to   End-of-tween matrix (weight 1).
 *  @param weight Tween position between the two authored keyframes. */
static QTransform lerpMatrix(const QTransform &from, const QTransform &to, double weight) {
    const auto mix = [weight](double a, double b) { return a + (b - a) * weight; };
    return QTransform(mix(from.m11(), to.m11()), mix(from.m12(), to.m12()),
                      mix(from.m21(), to.m21()), mix(from.m22(), to.m22()),
                      mix(from.dx(), to.dx()), mix(from.dy(), to.dy()));
}

Timeline Movie::parseTags(Reader &r, unsigned recursion) {
    if (recursion > 64)
        fail("Sprite nesting limit exceeded");
    Timeline timeline;
    Frame frame;
    QMap<uint16_t, uint64_t> placementKeyframes;
    std::optional<Sound> streamSound;
    bool end = false;
    while (r.remaining()) {
        auto h = r.u16();
        unsigned code = h >> 6;
        uint32_t length = h & 63;
        if (length == 63)
            length = r.u32();
        Reader t(r.take(length));
        if (!code) {
            if (length)
                fail("Invalid End tag");
            end = true;
            break;
        }
        if (code == 1) {
            placements += frame.size();
            if (placements > 2000000 || timeline.frames.size() >= 65535)
                fail("Timeline resource limit exceeded");
            timeline.frames.push_back(frame);
            continue;
        }
        if (code == 9) {
            const auto value = color(t, false);
            if (recursion) {
                timeline.backgroundFrames.insert(uint64_t(timeline.frames.size()), value);
            } else {
                backgroundFrames.insert(uint64_t(timeline.frames.size()), value);
                if (timeline.frames.empty())
                    background = value;
            }
            continue;
        }
        if (code == 43) { // FrameLabel
            try {
                const auto label = t.cstring();
                bool anchor = false;
                if (swf.version >= 6 && t.remaining()) {
                    if (t.remaining() != 1)
                        fail("FrameLabel tag has trailing bytes after its anchor flag");
                    anchor = t.u8() != 0;
                }
                if (!label.isEmpty()) {
                    timeline.labels.insert(uint64_t(timeline.frames.size()), label);
                    if (!recursion)
                        frameLabels.insert(uint64_t(timeline.frames.size()), label);
                    if (anchor) {
                        timeline.anchors.insert(uint64_t(timeline.frames.size()));
                        if (!recursion)
                            frameAnchors.insert(uint64_t(timeline.frames.size()));
                    }
                }
            } catch (const std::exception &e) {
                warning(QString("FrameLabel tag decode failed: %1").arg(e.what()));
            }
            continue;
        }
        if (code == 69) {
            // FileAttributes chooses the VM version; it does not prove that a
            // movie actually contains executable scripts.
            if (t.remaining() != 4)
                fail("FileAttributes must contain exactly four flag bytes");
            const auto flags = t.u32();
            actionScript3 = (flags & (1u << 3)) != 0;
            continue;
        }
        if (code == 12 || code == 59) {
            scripts = true;
            if (code == 12) {
                timeline.frameScripts[uint64_t(timeline.frames.size())].push_back(t.data);
                if (!recursion)
                    frameScripts[uint64_t(timeline.frames.size())].push_back(t.data);
            } else {
                // DoInitAction begins with the target sprite character ID;
                // retain the bounded action payload for one-time startup
                // execution instead of misclassifying it as button behavior.
                if (t.remaining() < 2)
                    fail("Truncated DoInitAction");
                const auto target = t.u16();
                initActions.insert(target, t.take(t.remaining()));
            }
            continue;
        }
        if (code == 82 || code == 72) {
            scripts = true;
            QString name;
            if (code == 82) {
                t.u32();
                name = t.cstring();
            }
            try {
                abc.push_back(Abc::parse(t.take(t.remaining()), name));
            } catch (const std::exception &e) {
                warning("ABC parse failed: " + QString::fromUtf8(e.what()));
            }
            continue;
        }
        if (code == 60) { // DefineVideoStream
            if (t.remaining() < 10)
                fail("Truncated DefineVideoStream");
            VideoStream stream;
            stream.id = t.u16();
            stream.frames = t.u16();
            stream.width = t.u16();
            stream.height = t.u16();
            const auto flags = t.u8();
            stream.deblocking = flags & 0x07u;
            stream.smoothing = (flags & 0x08u) != 0;
            stream.codec = t.u8();
            if (!stream.id || stream.width > 8192 || stream.height > 8192)
                fail("Invalid DefineVideoStream metadata");
            claim(stream.id);
            videoStreams.insert(stream.id, stream);
            assets.push_back({stream.id, "VideoStream",
                              QString("%1x%2 · %3 frames · codec %4")
                                  .arg(stream.width).arg(stream.height)
                                  .arg(stream.frames).arg(stream.codec)});
            continue;
        }
        if (code == 57 || code == 71) {
            const bool importAssets2 = code == 71;
            const auto url = t.cstring();
            if (importAssets2) {
                if (t.remaining() < 4)
                    fail("Truncated ImportAssets2 header");
                const auto reserved1 = t.u8();
                const auto reserved2 = t.u8();
                if (reserved1 != 1 || reserved2 != 0)
                    warning("ImportAssets2 reserved bytes are not 1, 0");
            } else if (t.remaining() < 2) {
                fail("Truncated ImportAssets header");
            }
            const auto count = t.u16();
            auto &entries = imports[url];
            for (uint16_t i = 0; i < count; ++i) {
                if (t.remaining() < 2)
                    fail(importAssets2 ? "Truncated ImportAssets2 character ID"
                                       : "Truncated ImportAssets character ID");
                const auto id = t.u16();
                const auto name = t.cstring();
                if (id && !name.isEmpty())
                    entries.insert(id, name);
            }
            if (t.remaining())
                warning(QString("Tag %1 has %2 trailing import bytes")
                            .arg(code).arg(t.remaining()));
            assets.push_back({0, importAssets2 ? "ImportAssets2" : "ImportAssets",
                              QString("%1 symbols · %2").arg(entries.size()).arg(url)});
            continue;
        }
        if (code == 61) { // VideoFrame
            if (t.remaining() < 4)
                fail("Truncated VideoFrame");
            const auto streamId = t.u16();
            t.u16(); // frame number; ordering is retained by the vector
            auto &frames = videoFrames[streamId];
            if (frames.size() >= 100000)
                fail("VideoFrame resource limit exceeded");
            frames.push_back(t.take(t.remaining()));
            continue;
        }
        if (code == 4 || code == 26 || code == 70) {
            bool move = false;
            unsigned flags = 0;
            uint8_t extendedFlags = 0;
            uint16_t id = 0, depth = 0;
            QString className;
            if (code == 4) {
                id = t.u16();
                depth = t.u16();
                flags = 6;
            } else {
                flags = t.u8();
                if (code == 70)
                    extendedFlags = t.u8();
                depth = t.u16();
                move = flags & 1;
                if (code == 70 && ((extendedFlags & 0x08) ||
                                   ((extendedFlags & 0x10) && !(flags & 2))))
                    className = t.cstring();
                if (flags & 2)
                    id = t.u16();
            }
            Placement p = move ? frame.value(depth) : Placement{};
            const bool moved = move && frame.contains(depth) && frame.value(depth).id;
            const QTransform previousMatrix = p.matrix;
            p.className = className;
            if (flags & 2) {
                p.id = id;
                p.birth = timeline.frames.size();
            }
            if (flags & 4)
                p.matrix = t.matrix();
            if ((flags & 8) || (code == 4 && t.remaining())) {
                const auto transform = cxform(t, code != 4);
                p.alpha = std::clamp(transform.alpha, 0., 1.);
                p.colorMul = transform.mul;
                p.colorAdd = transform.add;
            }
            if (flags & 16) {
                p.morphRatio = std::clamp(t.u16() / 65535., 0., 1.);
                if (p.morphRatio.value_or(0.) > 0 && !placeholders.contains(p.id))
                    warning("Morph-shape placement references an undecoded morph asset");
            }
            if (flags & 32)
                p.instanceName = t.cstring();
            if (flags & 64) {
                p.clipDepth = t.u16();
            }
            if (code == 70 && extendedFlags) {
                // PlaceObject3 fields follow FILTERLIST, blend mode, cache,
                // visibility, and opaque background order in SWF 11+.
                if (extendedFlags & 0x10)
                    p.image = true;
                if (extendedFlags & 0x01) {
                    const auto filterStart = t.pos;
                    p.filterCount = t.u8();
                    for (unsigned filter = 0; filter < p.filterCount; ++filter) {
                        const auto type = t.u8();
                        qsizetype bytes = 0;
                        switch (type) {
                        case 0: // DropShadowFilter
                            bytes = 23;
                            break;
                        case 1: // BlurFilter
                            bytes = 9;
                            break;
                        case 2: // GlowFilter
                            bytes = 15;
                            break;
                        case 3: // BevelFilter
                            bytes = 27;
                            break;
                        case 4: // GradientGlowFilter
                        case 7: { // GradientBevelFilter
                            const auto colors = t.u8();
                            bytes = 19 + qsizetype(colors) * 5;
                            break;
                        }
                        case 5: { // ConvolutionFilter
                            const auto matrixX = t.u8();
                            const auto matrixY = t.u8();
                            // Reserved, Clamp, and PreserveAlpha share one byte.
                            bytes = 13 + qsizetype(matrixX) * matrixY * 4;
                            break;
                        }
                        case 6: // ColorMatrixFilter
                            bytes = 80;
                            break;
                        default:
                            warning(QString("Unsupported PlaceObject3 filter type %1")
                                        .arg(type));
                            filter = p.filterCount;
                            continue;
                        }
                        if (bytes > t.remaining()) {
                            warning("Truncated PlaceObject3 filter payload");
                            break;
                        }
                        t.take(bytes);
                    }
                    p.filterData = t.data.mid(filterStart, t.pos - filterStart);
                }
                if (extendedFlags & 0x02)
                    p.blendMode = t.u8();
                if (extendedFlags & 0x04)
                    p.cacheAsBitmap = t.u8() != 0;
                if (extendedFlags & 0x20)
                    p.visible = t.u8() != 0;
                if (extendedFlags & 0x80)
                    warning("PlaceObject3 reserved flag is nonzero");
                if (extendedFlags & 0x40)
                    p.opaqueBackground = color(t, true);
            }
            if (flags & 128) {
                scripts = true;
                clipActions.insert(depth, t.take(t.remaining()));
                try {
                    auto decodedSets = decodeClipActionSets(clipActions.value(depth), swf.version);
                    QVector<ActionRecord> records;
                    try {
                        records = decodeActionRecords(clipActions.value(depth), swf.version);
                    } catch (...) {
                        // CLIPACTIONS wraps the action stream in flags and
                        // record lengths; retain the decoded per-event body
                        // even when the wrapper is not directly executable.
                    }
                    if (!records.isEmpty())
                        clipActionRecords.insert(depth, records);
                    else if (!decodedSets.isEmpty())
                        clipActionRecords.insert(depth, decodedSets.front().records);
                    if (decodedSets.isEmpty())
                        decodedSets.push_back({64u, -1, 0, records});
                    p.clipActions = decodedSets;
                    clipActionSets.insert(depth, std::move(decodedSets));
                } catch (const std::exception &e) {
                    warning(QString("Clip action decode failed: %1").arg(e.what()));
                }
            }
            if (!p.id)
                warning("Placement references an empty depth");
            // An authored move re-key ends a matrix tween whose previous keyframe
            // is the last place/remove event at this depth, not merely the first
            // frame whose matrix happens to match; same-matrix re-keys in between
            // still bound the tween window so later frames blend from the newest
            // keyframe pose, matching what a real player draws. Scripted (DoAction)
            // payloads never reach this pass: tag 12/59 stores them as raw bytes
            // for the runtime VM, so runtime SetTarget jumps stay un-interpolated.
            const uint64_t keyframe = timeline.frames.size();
            if (moved && (flags & 4) && previousMatrix != p.matrix) {
                const uint64_t spanStart = placementKeyframes.contains(depth)
                                              ? placementKeyframes.value(depth)
                                              : keyframe;
                if (spanStart < keyframe) {
                    const auto span = double(keyframe - spanStart);
                    for (uint64_t index = spanStart; index < keyframe; ++index) {
                        auto &snapshot = timeline.frames[size_t(index)];
                        if (!snapshot.contains(depth))
                            continue;
                        snapshot[depth].matrix =
                            lerpMatrix(previousMatrix, p.matrix, double(index - spanStart) / span);
                    }
                }
            }
            placementKeyframes[depth] = keyframe;
            frame[depth] = p;
            continue;
        }
        if (code == 5) {
            t.u16();
            const auto removedDepth = t.u16();
            placementKeyframes[removedDepth] = timeline.frames.size();
            frame.remove(removedDepth);
            continue;
        }
        if (code == 28) {
            const auto removedDepth = t.u16();
            placementKeyframes[removedDepth] = timeline.frames.size();
            frame.remove(removedDepth);
            continue;
        }
        if (code == 39) {
            auto id = t.u16();
            claim(id);
            auto count = t.u16();
            Timeline sprite;
            bool spriteDecoded = true;
            try {
                sprite = parseTags(t, recursion + 1);
            } catch (const std::exception &e) {
                const auto error = QString::fromUtf8(e.what());
                if (error.contains("Sprite nesting limit exceeded") ||
                    (error.contains("Unterminated string") && swf.body.size() < kDegradedRecoveryBytes))
                    throw;
                // Keep the containing movie loadable when a producer emits a
                // malformed nested sprite. The tag payload is already
                // bounded, so dropping only this sprite cannot desynchronize
                // the parent timeline; retain a scoped diagnostic for repair.
                spriteDecoded = false;
                warning("Sprite " + QString::number(id) + " decode failed: " +
                        QString::fromUtf8(e.what()));
                Logger::global().scoped("movie.sprite").warn(
                    "sprite " + std::to_string(id) + " decode failed: " + e.what());
            }
            if (spriteDecoded && sprite.frames.size() != count)
                warning("Sprite frame count mismatch");
            if (id == 106 && qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE_RABBIT")) {
                for (size_t frameIndex = 0;
                     frameIndex < sprite.frames.size() && frameIndex < 4; ++frameIndex) {
                    QStringList placements;
                    for (auto it = sprite.frames[frameIndex].cbegin();
                         it != sprite.frames[frameIndex].cend(); ++it) {
                        const auto childBounds = characterBounds(
                            it->id, it->birth < frameIndex ? frameIndex - it->birth : 0);
                        placements << QString::number(it.key()) + QStringLiteral("->") +
                            QString::number(it->id) + QStringLiteral("@") +
                            QString::number(it->matrix.dx(), 'f', 2) + QLatin1Char(',') +
                            QString::number(it->matrix.dy(), 'f', 2) +
                            QStringLiteral("clip=") + QString::number(it->clipDepth) +
                            QStringLiteral("s=") + QString::number(it->matrix.m11(), 'f', 3) +
                            QLatin1Char(',') + QString::number(it->matrix.m22(), 'f', 3) +
                            QStringLiteral("b=") + QString::number(childBounds.x(), 'f', 1) +
                            QLatin1Char(',') + QString::number(childBounds.y(), 'f', 1) +
                            QLatin1Char(',') + QString::number(childBounds.width(), 'f', 1) +
                            QLatin1Char(',') + QString::number(childBounds.height(), 'f', 1);
                    }
                    Logger::global().scoped("movie.rabbit").debug(
                        "sprite106 frame=" + std::to_string(frameIndex) +
                        " placements=" + placements.join(';').toStdString());
                }
            }
            sprites[id] = std::move(sprite);
            assets.push_back({id, "Sprite", QString::number(count) + " frames"});
            continue;
        }
        if (code == 2 || code == 22 || code == 32 || code == 83) {
            auto id = t.u16();
            claim(id);
            try {
                auto shape = parseShape(t, code == 2 ? 1 : code == 22 ? 2 : code == 32 ? 3 : 4);
                assets.push_back({id, "Shape", QString::number(shape.layers.size()) + " layers"});
                if (qEnvironmentVariableIsSet("NSR_TRACE_SHAPE")) {
                    for (size_t layerIndex = 0; layerIndex < shape.layers.size(); ++layerIndex) {
                        const auto &layer = shape.layers[layerIndex];
                        const auto &path = layer.path;
                        int moves = 0;
                        for (int element = 0; element < path.elementCount(); ++element)
                            moves += path.elementAt(element).type == QPainterPath::MoveToElement;
                        const auto brushTransform = layer.fill.brush.transform();
                        Logger::global().scoped("movie.shape").debug(
                            "id=" + std::to_string(id) + " layer=" +
                            std::to_string(layerIndex) + " kind=" +
                            (layer.stroke ? "stroke" : "fill") + " color=" +
                            (layer.stroke ? layer.pen.color() : layer.fill.brush.color())
                                .name(QColor::HexArgb).toStdString() +
                            " brushStyle=" + std::to_string(layer.stroke
                                                                 ? layer.pen.brush().style()
                                                                 : layer.fill.brush.style()) +
                            " brushMatrix=" + std::to_string(brushTransform.m11()) + "," +
                            std::to_string(brushTransform.m12()) + "," +
                            std::to_string(brushTransform.m21()) + "," +
                            std::to_string(brushTransform.m22()) + "," +
                            std::to_string(brushTransform.dx()) + "," +
                            std::to_string(brushTransform.dy()) +
                            " elements=" + std::to_string(path.elementCount()) +
                            " subpaths=" + std::to_string(moves) + " bounds=" +
                            std::to_string(path.boundingRect().x()) + "," +
                            std::to_string(path.boundingRect().y()) + "," +
                            std::to_string(path.boundingRect().width()) + "," +
                            std::to_string(path.boundingRect().height()));
                    }
                }
                shapes[id] = std::move(shape);
            } catch (const std::exception &e) {
                warning(QString("Shape %1: %2").arg(id).arg(e.what()));
            }
            continue;
        }
        if (code == 8) { // JPEGTables
            jpegTables = t.data;
            assets.push_back({0, "JPEGTables", QString("%1 bytes").arg(t.data.size())});
            continue;
        }
        if (code == 6 || code == 21 || code == 35 || code == 90) {
            auto id = t.u16();
            claim(id);
            try {
                uint32_t imageLength = (code == 6 || code == 21) ? t.remaining() : t.u32();
                if (code == 90 && t.u16())
                    warning("JPEG deblocking is not implemented");
                auto encoded = t.take(imageLength);
                if (code == 6 && !jpegTables.isEmpty()) {
                    if (jpegTables.endsWith(QByteArray::fromHex("ffd9")))
                        jpegTables.chop(2);
                    if (encoded.startsWith(QByteArray::fromHex("ffd8")))
                        encoded.remove(0, 2);
                    encoded.prepend(jpegTables);
                }
                encoded = normalizeSwfJpeg(std::move(encoded));
                QBuffer buffer(&encoded);
                buffer.open(QIODevice::ReadOnly);
                QImageReader reader(&buffer);
                auto size = reader.size();
                if (!size.isValid() || int64_t(size.width()) * size.height() > 16000000)
                    fail("Invalid or oversized bitmap");
                decodedBytes += size_t(size.width()) * size.height() * 4;
                if (decodedBytes > 256 * 1024 * 1024)
                    fail("Decoded asset memory limit exceeded");
                auto image = reader.read().convertToFormat(QImage::Format_ARGB32);
                if (image.isNull())
                    fail(reader.errorString());
                if (code != 21 && t.remaining()) {
                    auto alpha =
                        inflateBytes(t.take(t.remaining()), size_t(image.width()) * image.height());
                    for (int y = 0; y < image.height(); ++y) {
                        auto row = reinterpret_cast<QRgb *>(image.scanLine(y));
                        for (int x = 0; x < image.width(); ++x)
                            row[x] = qRgba(qRed(row[x]), qGreen(row[x]), qBlue(row[x]),
                                           uint8_t(alpha[y * image.width() + x]));
                    }
                }
                images[id] = image;
                assets.push_back(
                    {id, "Bitmap", QString("%1 × %2").arg(image.width()).arg(image.height())});
            } catch (const std::exception &e) {
                if (code == 21)
                    fail(QString("Bitmap %1: %2").arg(id).arg(e.what()));
                warning(QString("Bitmap %1: %2").arg(id).arg(e.what()));
            }
            continue;
        }
        if (code == 20 || code == 36) {
            auto data = t.data;
            auto bitmap = flashlite::decodeLossless(
                std::span(reinterpret_cast<const uint8_t *>(data.constData()), size_t(data.size())),
                code == 36);
            claim(bitmap.id);
            decodedBytes += bitmap.rgba.size();
            if (decodedBytes > 256 * 1024 * 1024)
                fail("Decoded asset memory limit exceeded");
            QImage image(bitmap.rgba.data(), bitmap.width, bitmap.height, bitmap.width * 4,
                         QImage::Format_RGBA8888);
            images[bitmap.id] = image.copy();
            assets.push_back({bitmap.id, "Bitmap",
                              QString("%1 × %2 · lossless").arg(bitmap.width).arg(bitmap.height)});
            continue;
        }
        if (code == 14) {
            auto id = t.u16();
            claim(id);
            auto flags = t.u8();
            Sound s;
            s.samples = t.u32();
            s.rate = 5512.5 * (1 << ((flags >> 2) & 3));
            auto format = flags >> 4;
            s.bits = (flags & 2) ? 16 : 8;
            s.channels = (flags & 1) ? 2 : 1;
            s.data = t.take(t.remaining());
            s.format = soundFormatName(format);
            if (format == 2) {
                if (s.data.size() < 2)
                    fail("Truncated MP3 sound");
                s.latencySeek = int16_t(uint16_t(uint8_t(s.data[0])) |
                                        (uint16_t(uint8_t(s.data[1])) << 8));
                s.data.remove(0, 2);
            }
            sounds[id] = s;
            assets.push_back(
                {id, "Sound",
                 QString("%1 · %2 s").arg(s.format).arg(s.samples / s.rate, 0, 'f', 2)});
            continue;
        }
        if (code == 15) { // StartSound
            uint16_t id = 0;
            SoundInfo soundInfo;
            try {
                id = t.u16();
                soundInfo = readSoundInfo(t);
                if (t.remaining())
                    fail("Trailing StartSound SOUNDINFO bytes");
            } catch (const std::exception &e) {
                warning(QString("StartSound decode failed: %1").arg(e.what()));
                continue;
            }
            if (id && sounds.contains(id))
                timeline.frameSounds[uint64_t(timeline.frames.size())].push_back({id, soundInfo});
            else if (id)
                warning(QString("StartSound references undefined sound %1").arg(id));
            continue;
        }
        if (code == 17) { // DefineButtonSound
            const auto buttonId = t.u16();
            QVector<TimelineSoundCue> transitions;
            transitions.reserve(4);
            try {
                for (int state = 0; state < 4; ++state) {
                    const auto soundId = t.u16();
                    SoundInfo soundInfo;
                    if (soundId) {
                        if (!sounds.contains(soundId))
                            warning(QString("DefineButtonSound references undefined sound %1").arg(soundId));
                        soundInfo = readSoundInfo(t);
                    }
                    transitions.push_back({soundId, std::move(soundInfo)});
                }
                if (buttonId)
                    buttonSounds.insert(buttonId, std::move(transitions));
            } catch (const std::exception &e) {
                warning(QString("DefineButtonSound %1 decode failed: %2").arg(buttonId).arg(e.what()));
            }
            continue;
        }
        if (code == 56) { // ExportAssets
            const auto count = t.u16();
            for (uint16_t i = 0; i < count; ++i) {
                const auto id = t.u16();
                const auto name = t.cstring();
                if (id && !name.isEmpty())
                    exports.insert(id, name);
            }
            continue;
        }
        if (code == 18 || code == 45) { // SoundStreamHead / SoundStreamHead2
            // Keep stream headers loadable even when the platform decoder does
            // not support the codec. Blocks are collected in order below.
            if (t.remaining() < 4)
                fail("Truncated SoundStreamHead");
            t.u8(); // playback sound format/rate/size/type
            const auto streamFlags = t.u8();
            Sound stream;
            stream.samples = t.u16();
            stream.streamSampleCount = uint16_t(stream.samples);
            stream.rate = 5512.5 * (1 << ((streamFlags >> 2) & 3));
            stream.bits = (streamFlags & 2) ? 16 : 8;
            stream.channels = (streamFlags & 1) ? 2 : 1;
            const auto format = streamFlags >> 4;
            stream.format = soundFormatName(format);
            if (format == 2) {
                if (t.remaining() < 2)
                    fail("Truncated SoundStreamHead MP3 latency seek");
                stream.latencySeek = int16_t(t.u16());
            }
            streamSound = std::move(stream);
            continue;
        }
        if (code == 19) { // SoundStreamBlock
            // Preserve encoded blocks for the audio pipeline. The stream
            // decoder can later consume the exact concatenated payload.
            if (streamSound) {
                if (streamSound->format == "MP3") {
                    if (t.data.size() < 2) {
                        warning("SoundStreamBlock MP3 sample count is truncated");
                        continue;
                    }
                    if (t.data.size() < 4) {
                        warning("SoundStreamBlock MP3 seek samples are truncated");
                        continue;
                    }
                    Sound::StreamBlock block;
                    block.sampleCount = uint16_t(uint8_t(t.data[0])) |
                                        (uint16_t(uint8_t(t.data[1])) << 8);
                    const auto rawSeek = uint16_t(uint8_t(t.data[2])) |
                                         (uint16_t(uint8_t(t.data[3])) << 8);
                    block.seekSamples = int16_t(rawSeek);
                    block.data = t.data.mid(4);
                    streamSound->samples = block.sampleCount;
                    streamSound->data.append(block.data);
                    streamSound->streamBlocks.push_back(std::move(block));
                } else {
                    streamSound->data.append(t.data);
                }
            }
            continue;
        }
        if (code == 87) { // DefineBinaryData
            if (t.remaining() < 6)
                fail("Truncated DefineBinaryData");
            const auto id = t.u16();
            claim(id);
            t.u32(); // reserved
            binaryData.insert(id, t.take(t.remaining()));
            assets.push_back({id, "BinaryData", QString("%1 bytes").arg(binaryData[id].size())});
            continue;
        }
        if (code == 78) { // DefineScalingGrid
            if (t.remaining() < 2)
                fail("Truncated DefineScalingGrid");
            const auto id = t.u16();
            if (!defined.contains(id))
                warning(QString("Scaling grid references undefined character %1").arg(id));
            const auto grid = t.rect();
            if (t.remaining())
                fail("DefineScalingGrid has trailing bytes after its RECT");
            scalingGrids.insert(id, grid);
            assets.push_back({id, "ScalingGrid", "nine-slice bounds"});
            continue;
        }
        if (code == 77) { // Metadata
            metadata = t.cstring();
            if (t.remaining())
                fail("Metadata tag has trailing bytes after its STRING");
            assets.push_back({0, "Metadata", QString("%1 bytes").arg(t.data.size())});
            continue;
        }
        if (code == 86) { // DefineSceneAndFrameLabelData
            try {
                const auto scenes = t.var(32);
                if (scenes > 10000)
                    fail("Unreasonable scene count");
                for (uint32_t i = 0; i < scenes; ++i) {
                    const auto offset = t.var(32);
                    const auto name = t.cstring();
                    if (!recursion && !name.isEmpty())
                        this->scenes.push_back({name, offset});
                }
                const auto labels = t.var(32);
                if (labels > 100000)
                    fail("Unreasonable frame-label count");
                for (uint32_t i = 0; i < labels; ++i) {
                    const auto frame = t.var(32);
                    const auto label = t.cstring();
                    if (!label.isEmpty())
                        frameLabels.insert(frame, label);
                }
                if (t.remaining())
                    fail("Scene/frame label data has trailing bytes");
                assets.push_back({0, "SceneLabels", QString("%1 labels").arg(labels)});
            } catch (const std::exception &e) {
                warning(QString("Scene/frame label data decode failed: %1").arg(e.what()));
            }
            continue;
        }
        if (code == 88) { // DefineFontName
            if (t.remaining() < 2)
                fail("Truncated DefineFontName");
            const auto id = t.u16();
            const auto name = t.cstring();
            t.cstring(); // copyright information
            if (id && !name.isEmpty())
                fontNames.insert(id, name);
            assets.push_back({id, "FontName", name});
            continue;
        }
        if (code == 73) { // DefineFontAlignZones
            if (t.remaining() < 2)
                fail("Truncated DefineFontAlignZones");
            const auto id = t.u16();
            if (!defined.contains(id))
                warning(QString("Font align zones reference undefined character %1").arg(id));
            fontAlignZones.insert(id, t.take(t.remaining()));
            assets.push_back({id, "FontAlignZones", "font alignment metadata"});
            continue;
        }
        if (code == 74) { // CSMTextSettings
            if (t.remaining() < 2)
                fail("Truncated CSMTextSettings");
            const auto id = t.u16();
            if (!defined.contains(id))
                warning(QString("Text settings reference undefined character %1").arg(id));
            textSettings.insert(id, t.take(t.remaining()));
            assets.push_back({id, "TextSettings", "text rendering metadata"});
            continue;
        }
        if (code == 91) { // DefineFont4
            if (t.remaining() < 2) {
                warning("DefineFont4 is truncated");
                continue;
            }
            const auto id = t.u16();
            claim(id);
            const auto flags = t.u8();
            const auto name = t.cstring();
            if (!name.isEmpty())
                fontNames.insert(id, name);
            // CFF/embedded font bytes are intentionally opaque here. The tag
            // carries font data only when HasFontData is set.
            if (flags & 0x04)
                font4Data.insert(id, t.take(t.remaining()));
            else if (t.remaining())
                warning(QString("DefineFont4 %1 has data without HasFontData").arg(id));
            assets.push_back({id, "Font4", name});
            continue;
        }
        if (code == 46 || code == 84) {
            auto id = t.u16();
            claim(id);
            try {
                const auto start = t.rect();
                const auto end = t.rect();
                morphBounds.insert(id, {start, end});
                if (code == 84) {
                    // DefineMorphShape2 adds separate edge bounds and a flags
                    // byte between the shape bounds and the edge offset.
                    t.rect();
                    t.rect();
                    t.u8();
                }
                const auto offset = t.u32();
                const auto edgeBase = t.pos;
                QColor startFill, endFill;
                const auto readStyleCount = [&]() -> uint32_t {
                    const auto count = t.u8();
                    return code == 84 && count == 0xff ? t.u16() : count;
                };
                const auto skipMorphFillStyle = [&]() {
                    const auto type = t.u8();
                    if (type == 0) {
                        t.take(8);
                    } else if (type == 0x10 || type == 0x12 || type == 0x13) {
                        t.matrix();
                        t.matrix();
                        const auto stops = t.u8();
                        t.take(qsizetype(stops) * 10);
                        if (type == 0x13) {
                            t.u16();
                            t.u16();
                        }
                    } else if (type >= 0x40 && type <= 0x43) {
                        t.u16();
                        t.matrix();
                        t.matrix();
                    } else {
                        fail("Unsupported morph fill in morph line style");
                    }
                };
                const auto fillCount = readStyleCount();
                QVector<QColor> startPalette;
                QVector<QColor> endPalette;
                startPalette.reserve(fillCount);
                endPalette.reserve(fillCount);
                for (uint32_t fillIndex = 0; fillIndex < fillCount; ++fillIndex) {
                    const auto fillType = t.u8();
                    if (fillType == 0) {
                        const auto a = color(t, true);
                        const auto b = color(t, true);
                        startPalette.push_back(a);
                        endPalette.push_back(b);
                        if (!fillIndex) {
                            startFill = a;
                            endFill = b;
                            morphFillColors.insert(id, {startFill, endFill});
                        }
                    } else if (fillType == 0x10 || fillType == 0x12 || fillType == 0x13) {
                        const auto startMatrix = t.matrix();
                        const auto endMatrix = t.matrix();
                        const auto gradientCount = t.u8() & 15;
                        QColor firstStart, firstEnd;
                        for (uint8_t stop = 0; stop < gradientCount; ++stop) {
                            const auto startRatio = t.u8();
                            const auto a = color(t, true);
                            const auto endRatio = t.u8();
                            const auto b = color(t, true);
                            Q_UNUSED(startRatio);
                            Q_UNUSED(endRatio);
                            if (!stop) {
                                firstStart = a;
                                firstEnd = b;
                            }
                        }
                        if (fillType == 0x13) {
                            t.u16();
                            t.u16();
                        }
                        if (gradientCount && !fillIndex)
                            morphFillColors.insert(id, {firstStart, firstEnd});
                        startPalette.push_back(firstStart.isValid() ? firstStart : QColor(120, 80, 180, 180));
                        endPalette.push_back(firstEnd.isValid() ? firstEnd : QColor(120, 80, 180, 180));
                        Q_UNUSED(startMatrix);
                        Q_UNUSED(endMatrix);
                    } else if (fillType >= 0x40 && fillType <= 0x43) {
                        MorphBitmapStyle bitmap;
                        bitmap.bitmap = t.u16();
                        const auto a = t.matrix();
                        const auto b = t.matrix();
                        bitmap.start = a;
                        bitmap.end = b;
                        morphBitmapPalettes[id].insert(fillIndex, bitmap);
                        if (!fillIndex)
                            morphBitmapStyles.insert(id, bitmap);
                        startPalette.push_back(QColor(120, 80, 180, 180));
                        endPalette.push_back(QColor(120, 80, 180, 180));
                    } else {
                        // Preserve edge decoding for producer-specific fill
                        // styles. The renderer uses a deterministic solid
                        // fallback while the original style remains visible
                        // in the scoped diagnostic.
                        Logger::global().scoped("movie.morph").warn(
                            "morph shape " + std::to_string(id) +
                            " uses unsupported fill style " + std::to_string(fillType));
                        startPalette.push_back(QColor(120, 80, 180, 180));
                        endPalette.push_back(QColor(120, 80, 180, 180));
                    }
                }
                if (!startPalette.isEmpty())
                    morphFillPalettes.insert(id, {startPalette, endPalette});
                const auto lineCount = readStyleCount();
                MorphLineStyle lineStyle;
                // MorphShape2 uses variable MORPHLINESTYLE2 records; treating
                // them as old solid-color records shifts the edge offset.
                for (uint32_t i = 0; i < lineCount; ++i) {
                    const auto startWidth = t.u16();
                    const auto endWidth = t.u16();
                    QColor startColor, endColor;
                    if (code == 84) {
                        const auto capsAndJoin = t.u8();
                        const auto fillAndFlags = t.u8();
                        const auto joinStyle = (capsAndJoin >> 4) & 0x03;
                        const auto hasFill = (capsAndJoin & 0x08) != 0;
                        if (joinStyle == 2)
                            t.u16(); // MiterLimitFactor
                        if (hasFill) {
                            skipMorphFillStyle();
                        } else {
                            startColor = color(t, true);
                            endColor = color(t, true);
                        }
                        if (fillAndFlags & 0xf8)
                            warning("MorphLineStyle2 reserved bits are nonzero");
                    } else {
                        startColor = color(t, true);
                        endColor = color(t, true);
                    }
                    if (!i) {
                        lineStyle.startWidth = startWidth / 20.;
                        lineStyle.endWidth = endWidth / 20.;
                        lineStyle.startColor = startColor;
                        lineStyle.endColor = endColor;
                    }
                }
                if (lineCount)
                    morphLineStyles.insert(id, lineStyle);
                const auto endPos = edgeBase + offset;
                const auto startPos = t.pos;
                if (endPos <= startPos || endPos >= t.data.size())
                    fail("Morph shape offset does not point to EndEdges");
                auto startData = t.data.mid(startPos, endPos - startPos);
                Reader startReader(startData);
                QVector<uint32_t> startStyles;
                QVector<MorphContour> startContours;
                auto startEdges = parseMorphEdges(startReader, &startStyles, code == 84 ? 2 : 1,
                                                  &startContours);
                if (startEdges.size() < 3 || startReader.remaining())
                    startEdges = recoverMorphEdges(startData, 0, &startStyles,
                                                   code == 84 ? 2 : 1);
                if (endPos < t.data.size()) {
                    Reader endReader(t.data.mid(endPos));
                    QVector<uint32_t> endStyles;
                    QVector<MorphContour> endContours;
                    auto endEdges = parseMorphEdges(endReader, &endStyles, code == 84 ? 2 : 1,
                                                    &endContours, true);
                    if (endEdges.size() < 3 || endReader.remaining())
                        endEdges = recoverMorphEdges(endReader.data, 0, &endStyles,
                                                     code == 84 ? 2 : 1);
                    if (startEdges.size() >= 3 && endEdges.size() >= 3) {
                        const auto count = std::max(startEdges.size(), endEdges.size());
                        const auto closed = [](const QVector<QPointF> &path) {
                            return path.size() > 2 && path.front() == path.back();
                        };
                        morphEdges.insert(id, {resampleMorphPath(startEdges, count, closed(startEdges)),
                                               resampleMorphPath(endEdges, count, closed(endEdges))});
                        morphEdgeStyles.insert(id, {resampleMorphStyles(startStyles, count),
                                                    resampleMorphStyles(endStyles, count)});
                        const auto contourCount = std::min(startContours.size(), endContours.size());
                        QVector<MorphPath> paths;
                        paths.reserve(contourCount);
                        for (qsizetype contour = 0; contour < contourCount; ++contour) {
                            const auto &startPath = startContours[contour];
                            const auto &endPath = endContours[contour];
                            const auto minimumPoints = startPath.strokeOnly ? 2 : 3;
                            const auto endMinimumPoints = endPath.strokeOnly ? 2 : 3;
                            const auto sameStyleKind =
                                startPath.strokeOnly == endPath.strokeOnly;
                            if ((sameStyleKind &&
                                 (startPath.fillStyle != endPath.fillStyle ||
                                  startPath.lineStyle != endPath.lineStyle)) ||
                                startPath.points.size() < minimumPoints ||
                                endPath.points.size() < endMinimumPoints)
                                continue;
                            MorphPath path;
                            path.startFillStyle = startPath.fillStyle;
                            path.endFillStyle = endPath.fillStyle;
                            path.startLineStyle = startPath.lineStyle;
                            path.endLineStyle = endPath.lineStyle;
                            path.startStrokeOnly = startPath.strokeOnly;
                            path.endStrokeOnly = endPath.strokeOnly;
                            const auto pointCount = std::max(startPath.points.size(),
                                                             endPath.points.size());
                            const auto startClosed = startPath.points.size() > 2 &&
                                                     startPath.points.front() ==
                                                         startPath.points.back();
                            const auto endClosed = endPath.points.size() > 2 &&
                                                   endPath.points.front() ==
                                                       endPath.points.back();
                            path.start = resampleMorphPath(startPath.points, pointCount,
                                                           startClosed);
                            path.end = resampleMorphPath(endPath.points, pointCount, endClosed);
                            paths.push_back(std::move(path));
                        }
                        if (!paths.isEmpty())
                            morphPaths.insert(id, std::move(paths));
                        if (qEnvironmentVariableIsSet("NSR_TRACE_MORPH"))
                            Logger::global().scoped("movie.morph").debug(
                                "decoded id=" + std::to_string(id) +
                                " startRecords=" + std::to_string(startEdges.size()) +
                                " endRecords=" + std::to_string(endEdges.size()) +
                                " startContours=" + std::to_string(startContours.size()) +
                                " endContours=" + std::to_string(endContours.size()) +
                                " fillPaths=" + std::to_string(morphPaths.value(id).size()) +
                                (morphPaths.value(id).isEmpty()
                                     ? std::string()
                                     : " pathPoints=" + std::to_string(
                                           morphPaths.value(id).front().start.size()) +
                                           " first=" + std::to_string(
                                               morphPaths.value(id).front().start.front().x()) +
                                           "," + std::to_string(
                                               morphPaths.value(id).front().start.front().y()) +
                                           " last=" + std::to_string(
                                               morphPaths.value(id).front().start.back().x()) +
                                           "," + std::to_string(
                                               morphPaths.value(id).front().start.back().y())));
                    } else {
                        warning(QString("Morph shape %1 edge topology is incomplete at %2")
                                    .arg(id)
                                    .arg(t.pos));
                    }
                }
                placeholders.insert(id);
                textAssets.insert(id, QStringLiteral("MorphShape"));
                assets.push_back({id, "MorphShape", morphEdges.contains(id)
                                                   ? "interpolated styled edges"
                                                   : "interpolated bounds"});
                if (!morphEdges.contains(id))
                    warning("Morph-shape interpolation uses bounds fallback; edge interpolation remains limited");
            } catch (const std::exception &e) {
                // The bounds and character identity are still valid even
                // when one edge stream is malformed. Preserve a placeholder
                // asset so placements can render through the deterministic
                // bounds fallback while retaining the hard diagnostic.
                placeholders.insert(id);
                textAssets.insert(id, QStringLiteral("MorphShape"));
                assets.push_back({id, "MorphShape", "bounds fallback"});
                warning(QString("Morph-shape interpolation unavailable for %1: %2")
                            .arg(id)
                            .arg(e.what()));
            }
            continue;
        }
        if (code == 13 || code == 62) {
            const auto id = t.u16();
            const auto nameLength = t.u8();
            const auto name = QString::fromUtf8(t.take(nameLength));
            const auto flags = t.u8();
            if (code == 62)
                t.u8(); // DefineFontInfo2 language code precedes the code table.
            if (!name.isEmpty())
                fontNames.insert(id, name);
            QVector<uint16_t> codes;
            while (t.remaining())
                codes.push_back((flags & 1) ? t.u16() : t.u8());
            fontGlyphCodes.insert(id, std::move(codes));
            assets.push_back({id, "FontInfo", name});
            continue;
        }
        if (code == 11 || code == 33) {
            const auto id = t.u16();
            claim(id);
            placeholders.insert(id);
            textAssets.insert(id, QStringLiteral("Text"));
            QString printableCandidate;
            for (qsizetype start = 2; start < t.data.size();) {
                const auto end = t.data.indexOf('\0', start);
                if (end < 0)
                    break;
                const auto value = QString::fromUtf8(t.data.constData() + start, end - start);
                bool printable = !value.isEmpty();
                for (const auto ch : value)
                    printable &= ch.isPrint() || ch == '\n' || ch == '\r' || ch == '\t';
                if (printable && value.size() > printableCandidate.size())
                    printableCandidate = value;
                start = end + 1;
            }
            if (!printableCandidate.isEmpty())
                textContent.insert(id, printableCandidate);
            try {
                StaticText definition;
                definition.bounds = t.rect();
                definition.matrix = t.matrix();
                const auto glyphBits = t.u8();
                const auto advanceBits = t.u8();
                uint16_t fontId = 0;
                QString content;
                QColor textColor(230, 210, 255);
                bool hasTextColor = false;
                uint16_t fontHeight = 0;
                bool hasFontHeight = false;
                QPointF textOffset;
                QPointF firstTextOffset;
                bool hasFirstTextOffset = false;
                bool hasTextOffset = false;
                QVector<uint16_t> glyphs;
                QVector<int> advances;
                while (t.remaining()) {
                    const auto flags = t.u8();
                    if (!flags)
                        break;
                    if (flags & 8)
                        fontId = t.u16();
                    if (flags & 4) {
                        textColor = color(t, code == 33);
                        hasTextColor = true;
                    }
                    if (flags & 1) {
                        textOffset.setX(double(int16_t(t.u16())) / 20.);
                        hasTextOffset = true;
                    }
                    if (flags & 2) {
                        textOffset.setY(double(int16_t(t.u16())) / 20.);
                        hasTextOffset = true;
                    }
                    if (flags & 8) {
                        fontHeight = t.u16();
                        hasFontHeight = true;
                    }
                    const auto count = t.u8();
                    const auto codes = fontGlyphCodes.value(fontId);
                    TextRun run;
                    run.fontId = fontId;
                    run.fontHeight = fontHeight;
                    run.color = textColor;
                    run.offset = textOffset;
                    run.glyphs.reserve(count);
                    for (uint8_t i = 0; i < count; ++i) {
                        const auto glyph = t.ub(glyphBits);
                        const auto advance = t.sb(advanceBits);
                        glyphs.push_back(uint16_t(glyph));
                        advances.push_back(advance);
                        run.glyphs.push_back({uint16_t(glyph), advance});
                        if (glyph < codes.size())
                            run.text.append(QChar(codes[int(glyph)]));
                        else
                            run.text.append(QChar(0x25A1));
                    }
                    content += run.text;
                    if (!run.glyphs.isEmpty()) {
                        // A TextRecord without TextXOffset continues at the
                        // cursor left by the previous record. Color/font
                        // changes split runs but do not restart the text at
                        // the text object's origin.
                        if (!hasFirstTextOffset) {
                            firstTextOffset = textOffset;
                            hasFirstTextOffset = true;
                        }
                        definition.runs.push_back(std::move(run));
                        for (const auto &glyph : definition.runs.back().glyphs)
                            textOffset.rx() += double(glyph.advance) / 20.;
                    }
                    t.align();
                }
                staticTexts.insert(id, std::move(definition));
                if (!glyphs.isEmpty()) {
                    textGlyphs.insert(id, glyphs);
                    textAdvances.insert(id, advances);
                    textFontIds.insert(id, fontId);
                }
                if (!content.isEmpty())
                    textContent.insert(id, content);
                if (hasTextColor)
                    textColors.insert(id, textColor);
                if (hasFontHeight)
                    textFontHeights.insert(id, double(fontHeight) / 20.);
                if (hasTextOffset)
                    textOffsets.insert(id, hasFirstTextOffset ? firstTextOffset : textOffset);
            } catch (const std::exception &e) {
                Logger::global().scoped("movie.text").warn(
                    "DefineText " + std::to_string(id) + " decode failed: " +
                    std::string(e.what()));
            }
            assets.push_back({id, "Text", textContent.value(id)});
            // Preserve the authored text matrix and each TextRecord's font,
            // color, offset, glyph indices, and advances. The QImage backend
            // resolves glyph paths or falls back per run after all font tags
            // have been loaded.
            continue;
        }
        if (code == 7 || code == 34 || code == 11 || code == 33 || code == 37) {
            // Register character identity while the corresponding Flash
            // text/button/input classes are still being implemented.
            auto id = t.u16();
            claim(id);
            placeholders.insert(id);
            auto kind = code == 7 || code == 34    ? "Button"
                        : code == 37               ? "EditText"
                                                   : "Text";
            textAssets.insert(id, QString::fromLatin1(kind));
            if (code == 37) {
                constexpr uint16_t hasFont = 0x0001u;
                constexpr uint16_t hasMaxLength = 0x0002u;
                constexpr uint16_t hasTextColor = 0x0004u;
                constexpr uint16_t readOnly = 0x0008u;
                constexpr uint16_t password = 0x0010u;
                constexpr uint16_t multiline = 0x0020u;
                constexpr uint16_t hasText = 0x0080u;
                constexpr uint16_t border = 0x0800u;
                constexpr uint16_t hasLayout = 0x2000u;
                constexpr uint16_t hasFontClass = 0x8000u;
                editableTextAssets.insert(id);
                uint16_t editFlags = 0;
                QString candidate;
                try {
                    if (t.remaining() >= 2)
                        editableTextBounds.insert(id, t.rect());
                    if (t.remaining() >= 2)
                        editFlags = t.u16();
                    if (editFlags & hasFont)
                        textFontIds.insert(id, t.u16());
                    if (editFlags & hasFontClass)
                        t.cstring(); // FontClass
                    // Some producers include FontHeight with FontClass too;
                    // Ruffle reads it for either font selector.
                    if (editFlags & (hasFont | hasFontClass))
                        textFontHeights.insert(id, std::max(1., double(t.u16()) / 20.));
                    if (editFlags & hasTextColor)
                        textColors.insert(id, color(t, true));
                    if (editFlags & hasMaxLength)
                        editableTextMaxLength.insert(id, t.u16());
                    if (editFlags & hasLayout) {
                        EditableTextLayout layout;
                        layout.alignment = t.u8();
                        layout.leftMargin = t.u16();
                        layout.rightMargin = t.u16();
                        layout.indent = int16_t(t.u16());
                        layout.leading = int16_t(t.u16());
                        editableTextLayouts.insert(id, layout);
                    }
                    const auto variableName = t.cstring();
                    editableTextVariables.insert(id, variableName);
                    if (editFlags & hasText)
                        candidate = t.cstring();
                    if (qEnvironmentVariableIsSet("NSR_TRACE_TEXT"))
                        Logger::global().scoped("movie.text").debug(
                            "EditText id=" + std::to_string(id) + " flags=0x" +
                            QString::number(editFlags, 16).rightJustified(4, '0').toStdString() +
                            " variable=" +
                            variableName.toStdString() + " initial=" + candidate.toStdString());
                } catch (const std::exception &e) {
                    warning(QString("EditText %1 fields decode failed: %2").arg(id).arg(e.what()));
                }
                editableTextBorders.insert(id, (editFlags & border) != 0);
                editableTextMultiline.insert(id, (editFlags & multiline) != 0);
                editableTextReadOnly.insert(id, (editFlags & readOnly) != 0);
                editableTextPassword.insert(id, (editFlags & password) != 0);
                if (!candidate.isEmpty())
                    textContent.insert(id, candidate);
                editableTextEditors.insert(id, TextEditor(textContent.value(id)));
                editableTextEditors[id].setSubmitOnEnter(!editableTextMultiline.value(id));
                editableTextEditors[id].setMaxLength(editableTextMaxLength.value(id, -1));
            } else if (code == 11 || code == 33) {
                QString candidate;
                for (qsizetype start = 0; start < t.data.size();) {
                    const auto end = t.data.indexOf('\0', start);
                    if (end < 0)
                        break;
                    const auto value = QString::fromUtf8(t.data.constData() + start, end - start);
                    bool printable = !value.isEmpty();
                    for (const auto ch : value)
                        printable &= ch.isPrint() || ch == '\n' || ch == '\r' || ch == '\t';
                    if (printable && value.size() > candidate.size())
                        candidate = value;
                    start = end + 1;
                }
                // Some authoring tools serialize static text metadata as
                // little-endian UTF-16 instead of a C string. Recover that
                // content for the native fallback renderer as well.
                for (qsizetype start = 0; start + 3 < t.data.size(); start += 2) {
                    QString value;
                    for (qsizetype pos = start; pos + 1 < t.data.size(); pos += 2) {
                        const auto ch = ushort(uint8_t(t.data[pos])) |
                                         (ushort(uint8_t(t.data[pos + 1])) << 8);
                        if (!ch)
                            break;
                        value.append(QChar(ch));
                    }
                    bool printable = value.size() > 1;
                    for (const auto ch : value)
                        printable &= ch.isPrint() || ch == '\n' || ch == '\r' || ch == '\t';
                    if (printable && value.size() > candidate.size())
                        candidate = value;
                }
                if (!candidate.isEmpty())
                    textContent.insert(id, candidate);
            }
            if (code == 7 || code == 34)
                buttonAssets.insert(id);
            if (code == 7 || code == 34) {
                const auto buttonBody = t.take(t.remaining());
                qsizetype actionStart = -1;
                const auto states = decodeButtonRecords(buttonBody, code == 34, &actionStart);
                if (qEnvironmentVariableIsSet("NSR_TRACE_BUTTON_SCAN")) {
                    QStringList stateSummary;
                    for (const auto &state : states)
                        stateSummary << (QString::number(state.stateFlags) + QStringLiteral(":") +
                                         QString::number(state.characterId) + QStringLiteral("@") +
                                         QString::number(state.depth) + QStringLiteral(" m=") +
                                         QString::number(state.matrix.m11(), 'f', 3) + "," +
                                         QString::number(state.matrix.m12(), 'f', 3) + "," +
                                         QString::number(state.matrix.m21(), 'f', 3) + "," +
                                         QString::number(state.matrix.m22(), 'f', 3) + "," +
                                         QString::number(state.matrix.dx(), 'f', 3) + "," +
                                         QString::number(state.matrix.dy(), 'f', 3));
                    Logger::global().scoped("movie.button").debug(
                        "decoded button=" + std::to_string(id) +
                        " tag=" + std::to_string(code) +
                        " actionStart=" + std::to_string(actionStart) +
                        " states=" + stateSummary.join(',').toStdString());
                }
                if (!states.isEmpty())
                    buttonRecords.insert(id, states);
                const auto rawActions = code == 34
                                            ? buttonBody
                                            : (actionStart >= 0 && actionStart <= buttonBody.size()
                                            ? buttonBody.mid(actionStart)
                                            : buttonBody);
                buttonActions.insert(id, recoverActionSuffix(rawActions, swf.version));
                try {
                    auto conditioned = decodeButtonActionSets(rawActions, code == 34,
                                                              swf.version);
                    QVector<ActionRecord> records;
                    try {
                        records = decodeActionRecords(buttonActions.value(id), swf.version);
                    } catch (...) {
                    }
                    if (!records.isEmpty())
                        buttonActionRecords.insert(id, records);
                    else if (!conditioned.isEmpty())
                        buttonActionRecords.insert(id, conditioned.front().records);
                    if (conditioned.isEmpty())
                        conditioned.push_back({code == 34 ? 8u : 4u, -1, 0, records});
                    buttonActionSets.insert(id, std::move(conditioned));
                } catch (const std::exception &e) {
                    warning(QString("Button action decode failed: %1").arg(e.what()));
                }
                // Button records and action conditions are now retained and
                // dispatched by Session. Keep the capability warning only for
                // genuinely incomplete button payloads so archive diagnostics
                // distinguish unsupported behavior from ordinary buttons.
                const auto hasActionRecords = std::any_of(
                    buttonActionSets.value(id).cbegin(), buttonActionSets.value(id).cend(),
                    [](const ClipActionSet &set) { return !set.records.isEmpty(); });
                // Button2 permits an empty record/action body. Several
                // producers emit the four-byte header (reserved, zero action
                // offset, zero record terminator) for placeholder buttons.
                const auto emptyButton2 = code == 34 && buttonBody.size() == 4 &&
                                           buttonBody == QByteArray(4, '\0');
                if (states.isEmpty() && !emptyButton2 && (code == 7 || !hasActionRecords))
                    warning(QString("Button behavior is partially implemented (button %1, no recoverable state/action)")
                                .arg(id));
            }
            assets.push_back({id, kind,
                              code == 7 || code == 34 ? "button state character"
                              : code == 37             ? "editable text field"
                                                        : "static text field"});
            if (code == 37 && !editableTextBounds.contains(id))
                warning("EditText rendering and input are partially implemented");
            continue;
        }
        if (code == 48 || code == 75) {
            // DefineFont2/3 stores glyph shapes followed by a compact code
            // table. Keep the outlines in SWF twips so text can render
            // without substituting a host font.
            if (t.data.size() < 10) {
                warning(QString("Tag %1 font data is truncated").arg(code));
                continue;
            }
            const auto id = t.u16();
            claim(id);
            fontGlyphEmScales.insert(id, code == 75 ? 20480. : 1024.);
            const auto flags = t.u8();
            fontBold.insert(id, flags & 0x01);
            fontItalic.insert(id, flags & 0x02);
            t.u8(); // language code
            const auto nameLength = t.u8();
            const auto name = QString::fromUtf8(t.take(nameLength));
            const auto glyphCount = t.u16();
            if (glyphCount > 10000) {
                warning(QString("Font %1 has unreasonable glyph count").arg(id));
                continue;
            }
            const bool wideOffsets = flags & 0x08;
            const bool wideCodes = flags & 0x04;
            const auto offsetTableStart = t.pos;
            QVector<quint32> offsets;
            offsets.reserve(glyphCount);
            for (uint16_t i = 0; i < glyphCount; ++i)
                offsets.push_back(wideOffsets ? t.u32() : t.u16());
            const auto codeOffset = wideOffsets ? t.u32() : t.u16();
            const auto shapeBase = t.pos;
            const auto codeTableA = offsetTableStart + qsizetype(codeOffset);
            QVector<QPainterPath> paths;
            paths.reserve(glyphCount);
            for (uint16_t i = 0; i < glyphCount; ++i) {
                const auto tableBegin = offsetTableStart + qsizetype(offsets[i]);
                const auto tableNext = i + 1 < glyphCount
                                           ? offsetTableStart + qsizetype(offsets[i + 1])
                                           : (codeTableA <= t.data.size() ? codeTableA
                                                                          : t.data.size());
                const auto shapeBegin = shapeBase + qsizetype(offsets[i]);
                const auto shapeNext = i + 1 < glyphCount
                                           ? shapeBase + qsizetype(offsets[i + 1])
                                           : (codeTableA <= t.data.size() ? codeTableA
                                                                          : t.data.size());
                const auto validRange = [&](qsizetype begin, qsizetype next) {
                    return begin >= shapeBase && begin <= next && next <= t.data.size();
                };
                const auto parseCandidate = [&](qsizetype begin, qsizetype next) {
                    if (!validRange(begin, next))
                        return QPainterPath{};
                    try {
                        Reader glyphReader(t.data.mid(begin, next - begin));
                        return parseGlyphPath(glyphReader);
                    } catch (...) {
                        return QPainterPath{};
                    }
                };
                auto path = parseCandidate(tableBegin, tableNext);
                if (path.isEmpty())
                    path = parseCandidate(shapeBegin, shapeNext);
                if (!validRange(tableBegin, tableNext) &&
                    !validRange(shapeBegin, shapeNext))
                    warning(QString("Font %1 glyph %2 has invalid outline offset").arg(id).arg(i));
                paths.push_back(std::move(path));
            }
            // The code table offset is relative to the offset-table start in
            // the SWF format. A few exporters use the shape base instead;
            // accept that form when the canonical location is out of range.
            auto codePos = codeTableA;
            if (codePos < shapeBase || codePos + qsizetype(glyphCount) > t.data.size())
                codePos = shapeBase + qsizetype(codeOffset);
            if (codePos >= shapeBase && codePos + qsizetype(glyphCount) <= t.data.size()) {
                Reader codesReader(t.data.mid(codePos, qsizetype(glyphCount) * (wideCodes ? 2 : 1)));
                QVector<uint16_t> codes;
                codes.reserve(glyphCount);
                for (uint16_t i = 0; i < glyphCount; ++i)
                    codes.push_back(wideCodes ? codesReader.u16() : codesReader.u8());
                fontGlyphCodes.insert(id, std::move(codes));
            } else {
                warning(QString("Font %1 code table is truncated").arg(id));
            }
            fontGlyphPaths.insert(id, std::move(paths));
            if (!name.isEmpty())
                fontNames.insert(id, name);
            assets.push_back({id, "Font", name.isEmpty() ? "embedded font" : name});
            continue;
        }
        if (code == 10) {
            if (t.data.size() < 4) {
                warning(QString("Tag %1 font data is truncated").arg(code));
                continue;
            }
            const auto id = t.u16();
            claim(id);
            fontGlyphEmScales.insert(id, 1024.);
            const auto firstOffset = t.u16();
            if (!firstOffset || (firstOffset & 1) || firstOffset > uint16_t(t.remaining() + 2)) {
                warning(QString("Font %1 has an invalid DefineFont offset table").arg(id));
                assets.push_back({id, "Font", "malformed embedded font"});
                continue;
            }
            const auto glyphCount = firstOffset / 2;
            QVector<quint32> offsets;
            offsets.reserve(glyphCount);
            offsets.push_back(firstOffset);
            for (uint16_t i = 1; i < glyphCount; ++i)
                offsets.push_back(t.u16());
            const auto offsetBase = t.pos - firstOffset;
            QVector<QPainterPath> paths;
            paths.reserve(glyphCount);
            for (uint16_t i = 0; i < glyphCount; ++i) {
                const auto begin = offsetBase + qsizetype(offsets[i]);
                const auto next = i + 1 < glyphCount ? offsetBase + qsizetype(offsets[i + 1])
                                                     : t.data.size();
                if (begin < t.pos || begin > next || next > t.data.size()) {
                    warning(QString("Font %1 glyph %2 has invalid outline offset").arg(id).arg(i));
                    paths.push_back({});
                    continue;
                }
                try {
                    Reader glyphReader(t.data.mid(begin, next - begin));
                    paths.push_back(parseGlyphPath(glyphReader));
                } catch (const std::exception &e) {
                    warning(QString("Font %1 glyph %2 outline decode failed: %3")
                                .arg(id).arg(i).arg(e.what()));
                    paths.push_back({});
                }
            }
            fontGlyphPaths.insert(id, std::move(paths));
            assets.push_back({id, "Font", "legacy embedded font"});
            continue;
        }
        switch (code) {
        case 41: // ProductInfo: producer/version/timestamp metadata
            if (t.remaining() != 26)
                fail("Invalid ProductInfo tag length");
            productInfo = t.data;
            assets.push_back({0, "ProductInfo", QString("%1 bytes").arg(t.data.size())});
            break;
        case 63: // DebugID: UUID assigned by the compiler/debugger
            if (t.remaining() != 16)
                fail("Invalid DebugID tag length");
            debugId = t.data;
            assets.push_back({0, "DebugID", QString("%1 bytes").arg(t.data.size())});
            break;
        case 65: // ScriptLimits: two UI16 values
            if (t.remaining() != 4)
                fail("Invalid ScriptLimits tag length");
            break;
        case 66: // SetTabIndex: depth and tab index, both UI16
            if (t.remaining() != 4)
                fail("Invalid SetTabIndex tag length");
            break;
        case 24:
        case 25: // PathsArePostScript: legacy producer metadata
        case 43:
        case 58:
        case 64:
        case 73:
        case 74:
        case 77:
        case 86:
        case 88:
        case 93: // EnableTelemetry: optional producer/runtime metadata
        case 255:
            break;
        case 253:
        case 1002:
            if (t.data.size() <= 1024 * 1024) {
                opaqueTags[code].push_back(t.data);
                assets.push_back({0, QStringLiteral("OpaqueTag"),
                                  QStringLiteral("Tag %1 · %2 bytes").arg(code).arg(t.data.size())});
            } else {
                warning(QString("Tag %1 exceeds opaque metadata limit").arg(code));
            }
            break;
        case 76: { // SymbolClass
            const auto count = t.u16();
            for (uint16_t i = 0; i < count; ++i) {
                const auto character = t.u16();
                const auto name = t.cstring();
                if (character && !name.isEmpty())
                    symbolClasses.insert(character, name);
                if (character == 0 && !name.isEmpty())
                    documentClass = name;
            }
            break;
        }
        case 10:
        case 13:
        case 48:
        case 62:
        case 75:
        case 91:
            warning(QString("Tag %1 is not implemented").arg(code));
            break; // font data retained in source; text rendering not yet enabled
        default:
            warning(QString("Tag %1 is not implemented").arg(code));
            break;
        }
    }
    if (!end)
        fail("Missing nested End tag");
    if (streamSound) {
        timeline.streamSoundIndex = uint16_t(streamSounds.size());
        streamSounds.push_back(std::move(*streamSound));
        const auto &stream = streamSounds.back();
        assets.push_back({0, "SoundStream",
                          QString("%1 · %2 bytes").arg(stream.format).arg(stream.data.size())});
    }
    return timeline;
}
void Movie::validateReferences() {
    auto validate = [&](const Timeline &timeline) {
        for (auto &frame : timeline.frames)
            for (auto &p : frame) {
                if (!shapes.contains(p.id) && !images.contains(p.id) && !sprites.contains(p.id) &&
                    !placeholders.contains(p.id))
                    warning(QString("Unresolved display character %1").arg(p.id));
            }
    };
    validate(timeline);
    for (auto &t : sprites)
        validate(t);
    for (auto &shape : shapes)
        for (auto &layer : shape.layers)
            if (layer.fill.bitmap && !images.contains(layer.fill.bitmap))
                warning(QString("Unresolved bitmap %1").arg(layer.fill.bitmap));
    QSet<uint16_t> active, done;
    std::function<void(uint16_t, unsigned)> visit = [&](uint16_t id, unsigned depth) {
        if (active.contains(id) || depth > 64) {
            warning("Cyclic or excessively nested sprite graph");
            return;
        }
        if (done.contains(id) || !sprites.contains(id))
            return;
        active.insert(id);
        for (auto &frame : sprites[id].frames)
            for (auto &p : frame)
                visit(p.id, depth + 1);
        active.remove(id);
        done.insert(id);
    };
    for (auto id : sprites.keys())
        visit(id, 0);
}
static QColor transformedColor(const QColor &source, const QVector3D &mul, const QVector3D &add) {
    auto channel = [&](int value, int axis) {
        return std::clamp(int(std::lround(value * mul[axis] + add[axis])), 0, 255);
    };
    QColor result = source;
    result.setRed(channel(source.red(), 0));
    result.setGreen(channel(source.green(), 1));
    result.setBlue(channel(source.blue(), 2));
    return result;
}
static QPainter::CompositionMode blendMode(uint8_t mode) {
    switch (mode) {
    case 3: return QPainter::CompositionMode_Multiply;
    case 4: return QPainter::CompositionMode_Screen;
    case 5: return QPainter::CompositionMode_Lighten;
    case 6: return QPainter::CompositionMode_Darken;
    case 7: return QPainter::CompositionMode_Difference;
    case 8: return QPainter::CompositionMode_Plus;
    case 9: return QPainter::CompositionMode_Plus;
    case 10: return QPainter::CompositionMode_Exclusion;
    case 11: return QPainter::CompositionMode_DestinationIn;
    case 12: return QPainter::CompositionMode_DestinationOut;
    case 13: return QPainter::CompositionMode_Overlay;
    case 14: return QPainter::CompositionMode_HardLight;
    default: return QPainter::CompositionMode_SourceOver;
    }
}

void Movie::drawCharacter(QPainter &p, uint16_t id, uint64_t tick, unsigned recursion,
                          QVector3D colorMul, QVector3D colorAdd,
                          const QHash<QString, TimelineRenderOverride> *frameOverrides,
                          const QString &instancePath,
                          std::optional<double> morphRatio) const {
    if (recursion > 64 || !renderBudget)
        return;
    --renderBudget;
    if (buttonAssets.contains(id)) {
        const auto records = buttonRecords.value(id);
        const auto stateMask = buttonVisualStates.value(id, 1);
        QVector<ButtonRecord> visibleRecords;
        for (const auto &record : records)
            if ((record.stateFlags & stateMask) && record.characterId)
                visibleRecords.push_back(record);
        if (visibleRecords.isEmpty() && stateMask != 1)
            for (const auto &record : records)
                if ((record.stateFlags & 1u) && record.characterId)
                    visibleRecords.push_back(record);
        const auto traceInstance = qEnvironmentVariable("NSR_TRACE_TIMELINE_INSTANCE");
        if (qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE") &&
            !traceInstance.isEmpty() &&
            instancePath.contains(traceInstance, Qt::CaseInsensitive)) {
            QStringList selected;
            for (const auto &record : visibleRecords)
                selected << QString::number(record.characterId);
            Logger::global().scoped("movie.timeline").debug(
                "button id=" + std::to_string(id) + " tick=" +
                std::to_string(tick) + " state=" + std::to_string(stateMask) +
                " chars=" + selected.join(QStringLiteral(",")).toStdString());
        }
        std::stable_sort(visibleRecords.begin(), visibleRecords.end(),
                         [](const ButtonRecord &left, const ButtonRecord &right) {
                             return left.depth < right.depth;
                         });
        for (const auto &record : visibleRecords) {
            p.save();
            p.setTransform(record.matrix, true);
            drawCharacter(p, record.characterId,
                          buttonVisualFrameTicks.value(id, tick), recursion + 1,
                          colorMul, colorAdd,
                          frameOverrides, instancePath, morphRatio);
            p.restore();
        }
        return;
    }
    auto shape = shapes.constFind(id);
    auto bitmap = images.constFind(id);
    auto sprite = sprites.constFind(id);
    if (shape != shapes.cend()) {
        for (const auto &layer : shape->layers) {
            if (layer.stroke) {
                p.setBrush(Qt::NoBrush);
                auto pen = layer.pen;
                if (layer.strokeFill.bitmap && images.contains(layer.strokeFill.bitmap)) {
                    QBrush brush(images[layer.strokeFill.bitmap]);
                    brush.setTransform(layer.strokeFill.transform);
                    pen.setBrush(brush);
                }
                p.setPen(pen);
            } else {
                auto brush = layer.fill.brush;
                if (layer.fill.bitmap && images.contains(layer.fill.bitmap)) {
                    brush = QBrush(images[layer.fill.bitmap]);
                    brush.setTransform(layer.fill.transform);
                }
                if (brush.style() == Qt::SolidPattern)
                    brush.setColor(transformedColor(brush.color(), colorMul, colorAdd));
                p.setBrush(brush);
                p.setPen(Qt::NoPen);
            }
            p.drawPath(layer.path);
        }
    } else if (bitmap != images.cend()) {
        if (colorMul == QVector3D(1, 1, 1) && colorAdd == QVector3D(0, 0, 0)) {
            p.drawImage(QPointF(0, 0), *bitmap);
        } else {
            auto image = bitmap->convertToFormat(QImage::Format_ARGB32);
            for (int y = 0; y < image.height(); ++y)
                for (int x = 0; x < image.width(); ++x)
                    image.setPixelColor(x, y,
                                        transformedColor(image.pixelColor(x, y), colorMul, colorAdd));
            p.drawImage(QPointF(0, 0), image);
        }
    } else if (sprite != sprites.cend())
        drawTimeline(p, *sprite, tick, recursion + 1, colorMul, colorAdd,
                     frameOverrides, instancePath);
    else if (staticTexts.contains(id)) {
        // Text remains a typed run through layout; only its resolved glyph
        // paths/text fallback are submitted to the QImage painter here.
        if (qEnvironmentVariableIsSet("NSR_TRACE_TEXT")) {
            const auto transform = p.transform();
            Logger::global().scoped("movie.text").debug(
                "draw id=" + std::to_string(id) + " path=" + instancePath.toStdString() +
                " transform=" + std::to_string(transform.m11()) + "," +
                std::to_string(transform.m12()) + "," + std::to_string(transform.m21()) + "," +
                std::to_string(transform.m22()) + "," + std::to_string(transform.dx()) + "," +
                std::to_string(transform.dy()) + " colorMul=" +
                std::to_string(colorMul.x()) + "," + std::to_string(colorMul.y()) + "," +
                std::to_string(colorMul.z()) + " colorAdd=" + std::to_string(colorAdd.x()) + "," +
                std::to_string(colorAdd.y()) + "," + std::to_string(colorAdd.z()));
        }
        for (const auto &command : buildTextCommands(id)) {
            p.setBrush(command.color);
            p.setPen(Qt::NoPen);
            p.drawPath(command.glyphs);
        }
    }
    else if (placeholders.contains(id)) {
        if (qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE"))
            Logger::global().scoped("movie.timeline").debug(
                "runtime placeholder id=" + std::to_string(id) + " path=" +
                instancePath.toStdString() + " kind=" + textAssets.value(id).toStdString());
        // Keep text/button/edit fields visible at a deterministic fallback size
        // when the SWF's font glyph table is unavailable. This preserves the
        // content and multiline behavior while retaining a clear diagnostic for
        // assets that still need native glyph outlines.
        p.save();
        const auto kind = buttonAssets.contains(id) ? QStringLiteral("Button") : textAssets.value(id);
        const auto isText = kind == "Text" || kind == "EditText";
        p.setBrush(isText ? QColor(25, 35, 48, 235) : QColor(90, 45, 120, 180));
        p.setPen(QColor(230, 210, 255));
        const auto fontId = textFontIds.value(id, 0);
        const auto embeddedFont = fontNames.value(
            fontId, fontNames.isEmpty() ? QStringLiteral("Sans Serif") : fontNames.first());
        const auto declaredHeight = textFontHeights.value(id, isText ? 11. : 9.);
        QFont fallbackFont(embeddedFont,
                           std::clamp(int(std::lround(declaredHeight)), isText ? 6 : 7,
                                      isText ? 96 : 48));
        if (kind == QStringLiteral("EditText"))
            fallbackFont.setPixelSize(
                std::clamp(int(std::lround(declaredHeight)), 6, 96));
        fallbackFont.setStyleHint(QFont::SansSerif);
        p.setFont(fallbackFont);
        const auto textColor = textColors.value(id, QColor(230, 210, 255));
        if (isText) {
            // Static text and editable text render as filled glyph outlines;
            // stroking them with the text color around the fallback brush
            // made otherwise-correct glyph paths look hollow and doubled.
            p.setBrush(textColor);
            p.setPen(Qt::NoPen);
        }
        if (kind == QStringLiteral("EditText") && editableTextBorders.value(id, false) &&
            editableTextBounds.contains(id)) {
            p.setBrush(transformedColor(Qt::white, colorMul, colorAdd));
            QPen border(transformedColor(Qt::black, colorMul, colorAdd));
            border.setWidthF(1.);
            p.setPen(border);
            p.drawRect(editableTextBounds.value(id));
            p.setBrush(textColor);
            p.setPen(Qt::NoPen);
        }
        auto morph = morphBounds.constFind(id);
        if (morph != morphBounds.cend()) {
            const auto ratio = std::clamp(morphRatio.value_or(0.), 0., 1.);
            const auto edges = morphEdges.constFind(id);
            if (qEnvironmentVariableIsSet("NSR_TRACE_MORPH")) {
                const auto transform = p.transform();
                Logger::global().scoped("movie.morph").debug(
                    "render id=" + std::to_string(id) +
                    " path=" + instancePath.toStdString() + " transform=" +
                    std::to_string(transform.m11()) + "," + std::to_string(transform.m12()) + "," +
                    std::to_string(transform.m21()) + "," + std::to_string(transform.m22()) + "," +
                    std::to_string(transform.dx()) + "," + std::to_string(transform.dy()) +
                    " fillPaths=" + std::to_string(morphPaths.value(id).size()) +
                    " points=" + std::to_string(edges == morphEdges.cend()
                                                    ? 0
                                                    : edges->first.size()) +
                    " ratio=" + std::to_string(ratio));
            }
            auto fill = QColor(204, 204, 204, 0);
            int selected = 0;
            if (morphFillPalettes.contains(id)) {
                const auto palettes = morphFillPalettes.value(id);
                const auto selections = morphEdgeStyles.value(id).first;
                if (!selections.isEmpty()) {
                    QMap<uint32_t, int> counts;
                    for (const auto style : selections)
                        ++counts[style];
                    for (auto it = counts.cbegin(); it != counts.cend(); ++it)
                        if (it.value() > counts.value(uint32_t(selected)))
                            selected = int(it.key());
                }
                if (selected > 0)
                    --selected;
                selected = std::clamp(selected, 0,
                                      std::max(0, int(palettes.first.size()) - 1));
                const auto colors = qMakePair(palettes.first.value(selected),
                                              palettes.second.value(selected));
                auto mix = [ratio](int a, int b) { return int(std::round(a + (b - a) * ratio)); };
                fill = QColor(mix(colors.first.red(), colors.second.red()),
                              mix(colors.first.green(), colors.second.green()),
                              mix(colors.first.blue(), colors.second.blue()),
                              mix(colors.first.alpha(), colors.second.alpha()));
            } else if (morphFillColors.contains(id)) {
                const auto colors = morphFillColors.value(id);
                auto mix = [ratio](int a, int b) { return int(std::round(a + (b - a) * ratio)); };
                fill = QColor(mix(colors.first.red(), colors.second.red()),
                              mix(colors.first.green(), colors.second.green()),
                              mix(colors.first.blue(), colors.second.blue()),
                              mix(colors.first.alpha(), colors.second.alpha()));
            }
            if (edges != morphEdges.cend()) {
                const auto paths = morphPaths.value(id);
                if (!paths.isEmpty()) {
                    for (const auto &path : paths) {
                        if (path.start.size() < (path.startStrokeOnly ? 2 : 3) ||
                            path.end.size() < (path.endStrokeOnly ? 2 : 3) ||
                            path.start.size() != path.end.size())
                            continue;
                        const auto mixedStyle = path.startStrokeOnly != path.endStrokeOnly;
                        const auto fillStyleIndex = path.startFillStyle
                                                        ? path.startFillStyle
                                                        : path.endFillStyle;
                        int style = fillStyleIndex ? int(fillStyleIndex) - 1 : selected;
                        QColor pathFill = fill;
                        if (morphFillPalettes.contains(id)) {
                            const auto palettes = morphFillPalettes.value(id);
                            style = std::clamp(style, 0,
                                               std::max(0, int(palettes.first.size()) - 1));
                            const auto colors = qMakePair(palettes.first.value(style),
                                                          palettes.second.value(style));
                            auto mix = [ratio](int a, int b) {
                                return int(std::round(a + (b - a) * ratio));
                            };
                            pathFill = QColor(mix(colors.first.red(), colors.second.red()),
                                              mix(colors.first.green(), colors.second.green()),
                                              mix(colors.first.blue(), colors.second.blue()),
                                              mix(colors.first.alpha(), colors.second.alpha()));
                        }
                        QPolygonF contour;
                        contour.reserve(path.start.size());
                        for (int i = 0; i < path.start.size(); ++i) {
                            const auto a = path.start[i];
                            const auto b = path.end[i];
                            contour << QPointF((a.x() + (b.x() - a.x()) * ratio) / 20.,
                                               (a.y() + (b.y() - a.y()) * ratio) / 20.);
                        }
                        if (mixedStyle) {
                            const auto line = morphLineStyles.value(id);
                            auto mix = [ratio](int a, int b) {
                                return int(std::round(a + (b - a) * ratio));
                            };
                            const auto fadeAlpha = [](QColor color, double amount) {
                                color.setAlpha(int(std::round(color.alpha() *
                                                              std::clamp(amount, 0., 1.))));
                                return color;
                            };
                            const auto lineProgress = path.startStrokeOnly ? 1. - ratio : ratio;
                            const auto fillProgress = path.startStrokeOnly ? ratio : 1. - ratio;
                            if (lineProgress > 0. && line.startColor.isValid()) {
                                QPen pen(fadeAlpha(
                                    QColor(mix(line.startColor.red(), line.endColor.red()),
                                           mix(line.startColor.green(), line.endColor.green()),
                                           mix(line.startColor.blue(), line.endColor.blue()),
                                           mix(line.startColor.alpha(), line.endColor.alpha())),
                                    lineProgress));
                                pen.setWidthF(std::max(.25, (line.startWidth +
                                    (line.endWidth - line.startWidth) * ratio) / 20.));
                                p.setBrush(Qt::NoBrush);
                                p.setPen(pen);
                                p.drawPolyline(contour);
                            }
                            if (fillProgress > 0.) {
                                pathFill = fadeAlpha(pathFill, fillProgress);
                                p.setBrush(pathFill);
                                p.setPen(Qt::NoPen);
                                p.drawPolygon(contour);
                            }
                            continue;
                        }
                        if (path.startStrokeOnly) {
                            const auto style = morphLineStyles.value(id);
                            auto mix = [ratio](int a, int b) {
                                return int(std::round(a + (b - a) * ratio));
                            };
                            QPen pen(QColor(mix(style.startColor.red(), style.endColor.red()),
                                            mix(style.startColor.green(), style.endColor.green()),
                                            mix(style.startColor.blue(), style.endColor.blue()),
                                            mix(style.startColor.alpha(), style.endColor.alpha())));
                            pen.setWidthF(std::max(.25, (style.startWidth +
                                (style.endWidth - style.startWidth) * ratio) / 20.));
                            p.setBrush(Qt::NoBrush);
                            p.setPen(pen);
                            p.drawPolyline(contour);
                            continue;
                        }
                        if (morphBitmapPalettes.contains(id) &&
                            morphBitmapPalettes.value(id).contains(uint32_t(style))) {
                            const auto bitmapStyle = morphBitmapPalettes.value(id).value(uint32_t(style));
                            if (images.contains(bitmapStyle.bitmap)) {
                                QBrush bitmapBrush(images.value(bitmapStyle.bitmap));
                                const auto &a = bitmapStyle.start;
                                const auto &b = bitmapStyle.end;
                                bitmapBrush.setTransform(QTransform(
                                    a.m11() + (b.m11() - a.m11()) * ratio,
                                    a.m12() + (b.m12() - a.m12()) * ratio,
                                    a.m21() + (b.m21() - a.m21()) * ratio,
                                    a.m22() + (b.m22() - a.m22()) * ratio,
                                    a.dx() + (b.dx() - a.dx()) * ratio,
                                    a.dy() + (b.dy() - a.dy()) * ratio));
                                p.setBrush(bitmapBrush);
                            } else {
                                p.setBrush(pathFill);
                            }
                        } else {
                            p.setBrush(pathFill);
                        }
                        if (morphLineStyles.contains(id)) {
                            const auto style = morphLineStyles.value(id);
                            auto mix = [ratio](int a, int b) {
                                return int(std::round(a + (b - a) * ratio));
                            };
                            QPen pen(QColor(mix(style.startColor.red(), style.endColor.red()),
                                            mix(style.startColor.green(), style.endColor.green()),
                                            mix(style.startColor.blue(), style.endColor.blue()),
                                            mix(style.startColor.alpha(), style.endColor.alpha())));
                            pen.setWidthF(std::max(.25, (style.startWidth +
                                          (style.endWidth - style.startWidth) * ratio) / 20.));
                            p.setPen(pen);
                            p.drawPolyline(contour);
                        } else {
                            p.setPen(Qt::NoPen);
                        }
                        p.drawPolygon(contour);
                    }
                } else {
                    // Raw morph edge streams contain move/style records as well
                    // as contour points. Joining all of those endpoints into
                    // one polygon closes unrelated open contours with long
                    // chords (visible as oversized wedges on RabbitKiller).
                    // When the start/end contours cannot be paired, leave the
                    // fill empty instead of inventing geometry.
                }
            }
            const auto &a = morph->first;
            const auto &b = morph->second;
            const auto rect = QRectF(a.left() + (b.left() - a.left()) * ratio,
                                     a.top() + (b.top() - a.top()) * ratio,
                                     a.width() + (b.width() - a.width()) * ratio,
                                     a.height() + (b.height() - a.height()) * ratio);
            if (edges == morphEdges.cend()) {
                p.setBrush(fill);
                p.setPen(Qt::NoPen);
                const auto local = rect.normalized();
                p.drawRect(QRectF(0, 0, std::max(1., local.width()),
                                  std::max(1., local.height())));
            }
        } else if (!isText) {
            // DefineText carries glyphs, not a filled display rectangle.
            // Drawing a generic 240x56 box for every text placeholder made
            // nested menu labels overlap into broad dark bands in Squirrel1.
            p.drawRect(QRectF(0, 0, 240, 32));
        }
        const auto content = textContent.value(id);
        const auto ratio = morphRatio.value_or(-1.);
        const auto fallback = ratio >= 0.
                                  ? QStringLiteral("MorphShape %1%2")
                                        .arg(id)
                                        .arg(int(std::round(ratio * 100.)))
                                  : QStringLiteral("%1 %2")
                                        .arg(kind.isEmpty() ? QStringLiteral("Flash asset") : kind)
                                        .arg(id);
        auto editableDisplay = kind == QStringLiteral("EditText")
                                   ? editableTextDisplayValue(id)
                                   : content;
        if (kind == QStringLiteral("EditText") && frameOverrides) {
            const auto overrideIt = frameOverrides->constFind(instancePath);
            if (overrideIt != frameOverrides->cend() && overrideIt->text)
                editableDisplay = *overrideIt->text;
        }
        // Empty EditText fields are valid and should remain visually empty.
        // Showing labels such as "EditText 372" is an inspector aid, not
        // authored movie content, and covered Squirrel1's score fields.
        const auto displayText = isText ? editableDisplay : fallback;
        const auto embeddedPaths = fontGlyphPaths.value(fontId);
        const auto embeddedGlyphs = textGlyphs.value(id);
        const bool hasCompleteEmbeddedGlyphs =
            !embeddedGlyphs.isEmpty() && !embeddedPaths.isEmpty() &&
            missingTextGlyphCount(id) == 0;
        if (kind == QStringLiteral("EditText") && !editableDisplay.isEmpty()) {
            const auto bounds = editableTextBounds.value(id, QRectF(0, 0, 240, 32)).normalized();
            const auto layout = editableTextLayouts.value(id);
            if (qEnvironmentVariableIsSet("NSR_TRACE_TEXT")) {
                const auto metrics = QFontMetricsF(fallbackFont);
                Logger::global().scoped("movie.text").debug(
                    "edit field id=" + std::to_string(id) + " path=" +
                    instancePath.toStdString() + " text=" + editableDisplay.toStdString() +
                    " bounds=" + std::to_string(bounds.width()) + "x" +
                    std::to_string(bounds.height()) + " advance=" +
                    std::to_string(metrics.horizontalAdvance(editableDisplay)));
            }
            const qreal leftMargin = layout.leftMargin / 20.;
            const qreal rightMargin = layout.rightMargin / 20.;
            const auto metrics = QFontMetricsF(fallbackFont);
            const qreal fieldLeft = bounds.left() + 2. + leftMargin;
            const qreal fieldRight = bounds.right() - 2. - rightMargin;
            const auto lines = editableDisplay.split('\n');
            const qreal firstBaseline = bounds.top() + 2. + metrics.ascent();
            QPainterPath glyphs;
            p.save();
            p.setClipRect(bounds, Qt::IntersectClip);
            for (int line = 0; line < lines.size(); ++line) {
                const qreal indent = line == 0 ? layout.indent / 20. : 0.;
                const qreal lineLeft = fieldLeft + indent;
                const qreal availableWidth = std::max(0., fieldRight - lineLeft);
                const qreal textWidth = metrics.horizontalAdvance(lines[line]);
                const qreal horizontalFit = textWidth > availableWidth && textWidth > 0.
                                                ? availableWidth / textWidth
                                                : 1.;
                const qreal fittedTextWidth = textWidth * horizontalFit;
                qreal x = lineLeft;
                if (layout.alignment == 1) {
                    x = std::max(lineLeft, fieldRight - fittedTextWidth);
                } else if (layout.alignment == 2) {
                    x = lineLeft + std::max(0., availableWidth - fittedTextWidth) / 2.;
                }
                QPainterPath lineGlyphs;
                lineGlyphs.addText(
                    QPointF(x, firstBaseline +
                                   line * (metrics.height() + layout.leading / 20.)),
                    fallbackFont, lines[line]);
                if (horizontalFit < 1.) {
                    QTransform fitTransform;
                    fitTransform.translate(x, 0.);
                    fitTransform.scale(horizontalFit, 1.);
                    fitTransform.translate(-x, 0.);
                    glyphs.addPath(fitTransform.map(lineGlyphs));
                } else {
                    glyphs.addPath(lineGlyphs);
                }
            }
            p.drawPath(glyphs);
            p.restore();
        } else if (isText && hasCompleteEmbeddedGlyphs) {
            // DefineText positions glyphs in twips. The path parser retains
            // those coordinates and this transform places the run in the
            // same local fallback box used by the display renderer.
            QPainterPath glyphRun;
            qreal penX = 6 + textOffsets.value(id).x();
            const qreal baseline = 18 + textOffsets.value(id).y();
            const auto advances = textAdvances.value(id);
            for (int i = 0; i < embeddedGlyphs.size(); ++i) {
                const auto glyph = embeddedGlyphs[i];
                if (glyph < embeddedPaths.size() && !embeddedPaths[int(glyph)].isEmpty()) {
                    QTransform transform;
                    transform.translate(penX, baseline);
                    transform.scale(1.0, 1.0);
                    glyphRun.addPath(transform.map(embeddedPaths[int(glyph)]));
                }
                if (i < advances.size())
                    penX += advances[i] / 20.0;
            }
            p.drawPath(glyphRun);
        } else if (isText && !editableDisplay.isEmpty()) {
            QPainterPath glyphs;
            const auto lines = editableDisplay.split('\n');
            for (int line = 0; line < lines.size(); ++line)
                glyphs.addText(QPointF(6, 18 + line * 14), fallbackFont, lines[line]);
            p.drawPath(glyphs);
        } else if (!isText && kind != QStringLiteral("MorphShape")) {
            p.drawText(QRectF(6, 4, 228, isText ? 48 : 24),
                       Qt::AlignLeft | Qt::AlignVCenter | Qt::TextWordWrap, displayText);
        }
        if (kind == QStringLiteral("EditText") && editableTextTarget == id &&
            editableTextEditors.contains(id)) {
            const auto cursor = editableTextEditors.value(id).cursor();
            const auto prefix = editableDisplay.left(std::clamp(cursor, 0, int(editableDisplay.size())));
            const auto bounds = editableTextBounds.value(id, QRectF(0, 0, 240, 32)).normalized();
            const auto layout = editableTextLayouts.value(id);
            const auto metrics = QFontMetricsF(fallbackFont);
            const qreal left = bounds.left() + 2. + layout.leftMargin / 20.;
            const qreal right = bounds.right() - 2. - layout.rightMargin / 20.;
            const qreal textWidth = metrics.horizontalAdvance(editableDisplay);
            qreal textLeft = left;
            if (layout.alignment == 1)
                textLeft = std::max(left, right - textWidth);
            else if (layout.alignment == 2)
                textLeft = left + std::max(0., right - left - textWidth) / 2.;
            const qreal x = textLeft + metrics.horizontalAdvance(prefix);
            p.setPen(QPen(QColor(255, 240, 120), 1.5));
            p.save();
            p.setClipRect(bounds, Qt::IntersectClip);
            const qreal baseline = bounds.top() + 2. + metrics.ascent();
            p.drawLine(QPointF(x, baseline - metrics.ascent()),
                       QPointF(x, baseline + metrics.descent()));
            p.restore();
        }
        p.restore();
    }
}
void Movie::drawTimeline(QPainter &p, const Timeline &t, uint64_t tick, unsigned recursion,
                         QVector3D colorMul, QVector3D colorAdd,
                         const QHash<QString, TimelineRenderOverride> *frameOverrides,
                         const QString &instancePath) const {
    if (t.frames.empty() || recursion > 64)
        return;
    auto index = tick % t.frames.size();
    // Some exports reserve an empty frame zero for the document wrapper and
    // place the real root content on frame one. Only apply this fallback when
    // the initial frame is empty; later empty frames remain valid removals.
    if (recursion == 0 && index == 0 && t.frames.front().isEmpty()) {
        const auto populated = std::find_if(
            t.frames.cbegin(), t.frames.cend(),
            [](const auto &placements) { return !placements.isEmpty(); });
        if (populated != t.frames.cend())
            index = size_t(std::distance(t.frames.cbegin(), populated));
    }
    const auto &frame = t.frames[index];
    const auto traceInstance = qEnvironmentVariable("NSR_TRACE_TIMELINE_INSTANCE");
    if (qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE") &&
        (instancePath == QStringLiteral("root") || instancePath.contains(":1982:") ||
         instancePath.contains(":451:") || instancePath.contains(":450:") ||
         instancePath.contains(":105:") || instancePath.contains(":104:") ||
         instancePath.contains("asset:85") ||
         instancePath.contains("asset:1505") || instancePath.contains("asset:19") ||
         instancePath.contains("asset:107") ||
         (!traceInstance.isEmpty() && instancePath.contains(traceInstance, Qt::CaseInsensitive)))) {
        QStringList ids;
        for (auto it = frame.cbegin(); it != frame.cend() && ids.size() < 12; ++it) {
            const auto kind = shapes.contains(it->id) ? QStringLiteral("shape")
                              : sprites.contains(it->id) ? QStringLiteral("sprite")
                              : images.contains(it->id) ? QStringLiteral("bitmap")
                              : textAssets.contains(it->id) ? textAssets.value(it->id)
                                                            : QStringLiteral("unknown");
            ids << QStringLiteral("%1=%2[%6]@%3,%4 s=%7,%8 a=%5 clip=%9 blend=%10")
                       .arg(it.key())
                       .arg(it->id)
                       .arg(it->matrix.dx())
                       .arg(it->matrix.dy())
                       .arg(it->alpha)
                       .arg(kind)
                       .arg(it->matrix.m11())
                       .arg(it->matrix.m22())
                       .arg(it->clipDepth)
                       .arg(it->blendMode);
        }
        Logger::global().scoped("movie.timeline").debug(
            instancePath.toStdString() + " tick=" + std::to_string(tick) +
            " frame=" + std::to_string(index) + " placements=" + ids.join(',').toStdString());
    }
    if (qEnvironmentVariableIsSet("NSR_TRACE_MORPH")) {
        QStringList ratios;
        for (auto it = frame.cbegin(); it != frame.cend(); ++it) {
            if (!morphBounds.contains(it->id))
                continue;
            const auto ratio = it->morphRatio.value_or(-1.);
            ratios << QStringLiteral("%1=%2:ratio=%3")
                          .arg(it.key())
                          .arg(it->id)
                          .arg(ratio < 0 ? QStringLiteral("absent")
                                         : QString::number(ratio, 'f', 6));
        }
        if (!ratios.isEmpty())
            Logger::global().scoped("movie.timeline").debug(
                instancePath.toStdString() + " tick=" + std::to_string(tick) +
                " frame=" + std::to_string(index) + " morphs=" + ratios.join(',').toStdString());
    }
    for (auto it = frame.cbegin(); it != frame.cend(); ++it) {
        const auto &placement = it.value();
        if (!placement.visible)
            continue;
        p.save();
        p.setCompositionMode(blendMode(placement.blendMode));
        if (placement.clipDepth == 0) {
            for (auto mask = frame.cbegin(); mask != it; ++mask) {
                if (!mask->clipDepth || mask->clipDepth < it.key() || !shapes.contains(mask->id))
                    continue;
                QPainterPath clip;
                for (const auto &layer : shapes[mask->id].layers)
                    if (!layer.stroke)
                        clip.addPath(layer.path);
                clip.setFillRule(shapes[mask->id].fillRule);
                p.setClipPath(mask->matrix.map(clip), Qt::IntersectClip);
            }
        }
        const auto instanceKey = timelineInstanceKey(instancePath, it.key(), placement);
        const auto overrideIt = frameOverrides ? frameOverrides->constFind(instanceKey)
                                               : QHash<QString, TimelineRenderOverride>::const_iterator{};
        const auto hasOverride = frameOverrides && overrideIt != frameOverrides->cend();
        const auto localMatrix = hasOverride && overrideIt->matrix
                                     ? *overrideIt->matrix
                                     : placement.matrix;
        if (hasOverride && overrideIt->visible && !*overrideIt->visible) {
            p.restore();
            continue;
        }
        p.setTransform(localMatrix, true);
        if (qEnvironmentVariableIsSet("NSR_TRACE_BUTTON_RENDER") &&
            buttonAssets.contains(placement.id)) {
            const auto transform = p.transform();
            Logger::global().scoped("movie.button").debug(
                "render button=" + std::to_string(placement.id) + " tick=" +
                std::to_string(tick) + " transform=" + std::to_string(transform.m11()) + "," +
                std::to_string(transform.m12()) + "," + std::to_string(transform.m21()) + "," +
                std::to_string(transform.m22()) + "," + std::to_string(transform.dx()) + "," +
                std::to_string(transform.dy()));
        }
        p.setOpacity(p.opacity() *
                     (hasOverride && overrideIt->alpha ? *overrideIt->alpha : placement.alpha));
        const auto combinedMul = QVector3D(colorMul.x() * placement.colorMul.x(),
                                           colorMul.y() * placement.colorMul.y(),
                                           colorMul.z() * placement.colorMul.z());
        const auto combinedAdd = colorAdd + placement.colorAdd;
        // Child timelines continue advancing after placement. Using the
        // parent's modulo frame index here freezes long nested timelines when
        // the parent has only a short root timeline (Bubble Tanks reaches
        // Button 448 through sprite 450 frame 81).
        auto age = tick;
        if (!placement.clipDepth) {
            auto childTick = age >= placement.birth ? age - placement.birth : 0;
            if (hasOverride && overrideIt->frame)
                childTick = *overrideIt->frame;
            if ((placement.filterCount > 0 || placement.cacheAsBitmap) && p.device()) {
                const auto filterType = placement.filterData.size() >= 2
                                            ? uint8_t(placement.filterData.at(1))
                                            : uint8_t(255);
                const auto width = p.device()->width();
                const auto height = p.device()->height();
                const quint64 cacheKey = (quint64(it.key()) << 48) ^
                                         (quint64(placement.id) << 32) ^ childTick;
                const auto transformKey = qHash(QStringLiteral("%1,%2,%3,%4,%5,%6,%7")
                                                    .arg(p.transform().m11())
                                                    .arg(p.transform().m12())
                                                    .arg(p.transform().m21())
                                                    .arg(p.transform().m22())
                                                    .arg(p.transform().dx())
                                                    .arg(p.transform().dy())
                                                    .arg(p.opacity()));
                const auto keyedCache = cacheKey ^ (quint64(transformKey) << 1);
                QImage filtered;
                const auto cached = placement.cacheAsBitmap
                                        ? placementBitmapCache.constFind(keyedCache)
                                        : placementBitmapCache.cend();
                if (cached != placementBitmapCache.cend() &&
                    cached->size() == QSize(width, height)) {
                    filtered = *cached;
                } else {
                    QImage layer(QSize(width, height), QImage::Format_ARGB32_Premultiplied);
                    layer.fill(Qt::transparent);
                    QPainter layerPainter(&layer);
                    layerPainter.setRenderHint(QPainter::Antialiasing);
                    layerPainter.setRenderHint(QPainter::SmoothPixmapTransform);
                    layerPainter.setTransform(p.transform());
                    layerPainter.setOpacity(p.opacity());
                    drawCharacter(layerPainter, placement.id, childTick, recursion + 1,
                                  combinedMul, combinedAdd, frameOverrides, instanceKey,
                                  placement.morphRatio);
                    layerPainter.end();
                    filtered = layer;
                if (filterType == 1 && placement.filterData.size() >= 6) {
                    const auto blurX = uint32_t(uint8_t(placement.filterData.at(2))) |
                                       (uint32_t(uint8_t(placement.filterData.at(3))) << 8) |
                                       (uint32_t(uint8_t(placement.filterData.at(4))) << 16) |
                                       (uint32_t(uint8_t(placement.filterData.at(5))) << 24);
                    filtered = renderBlurFilter(layer, std::max(1, int(blurX / 65536u / 2u)));
                } else if (filterType == 2) {
                    filtered = renderGlowFilter(layer, QColor(255, 255, 255, 140), 4);
                } else if (filterType == 0) {
                    filtered = renderDropShadowFilter(layer, QColor(0, 0, 0, 160), 2, 4);
                } else if (filterType >= 4 && filterType <= 7) {
                    // Variable filters retain their full payload for future
                    // parameterized rendering; use a bounded blur fallback so
                    // they still affect the display instead of disappearing.
                    filtered = renderBlurFilter(layer, 4);
                }
                    if (placement.cacheAsBitmap) {
                        if (placementBitmapCache.size() >= 16)
                            placementBitmapCache.erase(placementBitmapCache.begin());
                        placementBitmapCache.insert(keyedCache, filtered);
                    }
                }
                p.resetTransform();
                p.setOpacity(1.0);
                p.drawImage(0, 0, filtered);
            } else {
                drawCharacter(p, placement.id, childTick, recursion + 1,
                              combinedMul, combinedAdd, frameOverrides, instanceKey,
                              placement.morphRatio);
            }
        }
        p.restore();
    }
}
QImage Movie::render(uint64_t tick, QSize size, int asset,
                     const QHash<QString, TimelineRenderOverride> *frameOverrides,
                     const QVector<RuntimeRenderItem> &runtimeItems,
                     bool transparentBackground) const {
    if (size.width() < 1 || size.height() < 1 || int64_t(size.width()) * size.height() > 16777216)
        fail("Invalid render resolution");
    if (placementCacheSourceHash != hash || placementCacheSize != size) {
        placementBitmapCache.clear();
        placementCacheSourceHash = hash;
        placementCacheSize = size;
    }
    renderBudget = 20000;
    QImage image(size, QImage::Format_ARGB32_Premultiplied);
    auto frameBackground = background;
    if (asset < 0 && !backgroundFrames.isEmpty()) {
        const auto frame = timeline.frames.empty() ? 0 : tick % timeline.frames.size();
        auto it = backgroundFrames.upperBound(frame);
        if (it != backgroundFrames.begin())
            frameBackground = (--it).value();
    }
    image.fill(transparentBackground ? QColor(Qt::transparent)
                                     : asset < 0 ? QColor(Qt::black) : QColor("#151d2c"));
    QPainter p(&image);
    p.setRenderHint(QPainter::Antialiasing);
    p.setRenderHint(QPainter::SmoothPixmapTransform);
    QRectF bounds(swf.x, swf.y, swf.width, swf.height);
    if (asset >= 0) {
        if (shapes.contains(asset))
            bounds = shapes[asset].bounds;
        else if (images.contains(asset))
            bounds = images[asset].rect();
    }
    if (bounds.isEmpty())
        return image;
    double scale = std::min(size.width() / bounds.width(), size.height() / bounds.height()) *
                   (asset >= 0 ? .85 : 1.);
    p.translate((size.width() - bounds.width() * scale) / 2,
                (size.height() - bounds.height() * scale) / 2);
    p.scale(scale, scale);
    p.translate(-bounds.topLeft());
    // Flash's stage is a hard viewport: timeline content may animate beyond
    // the SWF frame, but it must not paint into the letterbox around that
    // frame. Apply the clip after establishing the stage transform so it
    // follows the movie's own bounds, including loaded levels with different
    // stage dimensions.
    if (asset < 0)
        p.setClipRect(bounds, Qt::IntersectClip);
    if (asset < 0 && !transparentBackground)
        p.fillRect(bounds, frameBackground);
    if (asset < 0)
        drawTimeline(p, timeline, tick, 0, {1, 1, 1}, {0, 0, 0},
                     frameOverrides, QStringLiteral("root"));
    else
        drawCharacter(p, asset, tick, 0, {1, 1, 1}, {0, 0, 0}, nullptr,
                      QStringLiteral("asset:%1").arg(asset));
    if (asset < 0) {
        for (const auto &item : runtimeItems) {
            if (!item.characterId || item.alpha <= 0.)
                continue;
            if (qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE_RABBIT") &&
                (item.characterId == 71 || item.characterId == 106)) {
                const auto bounds = item.matrix.mapRect(characterBounds(item.characterId,
                                                                         item.frame));
                Logger::global().scoped("movie.rabbit").debug(
                    "runtime id=" + std::to_string(item.characterId) +
                    " name=" + item.instanceName.toStdString() +
                    " frame=" + std::to_string(item.frame) +
                    " transform=" + std::to_string(item.matrix.m11()) + "," +
                        std::to_string(item.matrix.m12()) + "," +
                        std::to_string(item.matrix.m21()) + "," +
                        std::to_string(item.matrix.m22()) + "," +
                        std::to_string(item.matrix.dx()) + "," +
                        std::to_string(item.matrix.dy()) +
                    " expected=" + std::to_string(p.transform().mapRect(bounds).x()) + "," +
                        std::to_string(p.transform().mapRect(bounds).y()) + "," +
                        std::to_string(p.transform().mapRect(bounds).width()) + "x" +
                        std::to_string(p.transform().mapRect(bounds).height()));
            }
            p.save();
            p.setOpacity(p.opacity() * std::clamp(item.alpha, 0., 1.));
            p.setTransform(item.matrix, true);
            if (qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE_RABBIT") &&
                (item.characterId == 71 || item.characterId == 106)) {
                const auto actual = p.transform().mapRect(characterBounds(item.characterId,
                                                                            item.frame));
                Logger::global().scoped("movie.rabbit").debug(
                    "runtime actual id=" + std::to_string(item.characterId) +
                    " name=" + item.instanceName.toStdString() + " mapped=" +
                    std::to_string(actual.x()) + "," + std::to_string(actual.y()) + "," +
                    std::to_string(actual.width()) + "x" + std::to_string(actual.height()));
            }
            drawCharacter(p, item.characterId, item.frame, 0, {1, 1, 1}, {0, 0, 0}, nullptr,
                          QStringLiteral("runtime:%1").arg(item.characterId));
            p.restore();
        }
    }
    return image;
}
std::optional<uint64_t> Movie::frameForLabel(const QString &label) const {
    return timeline.frameForLabel(label, !actionScript3);
}
QVector<QByteArray> Movie::frameScriptsAt(uint64_t frame) const {
    QVector<QByteArray> scriptsAt;
    std::function<void(const Timeline &, uint64_t)> collect = [&](const Timeline &timeline,
                                                                    uint64_t localFrame) {
        if (timeline.frames.empty())
            return;
        const auto index = localFrame % timeline.frames.size();
        if (const auto script = timeline.frameScripts.constFind(index);
            script != timeline.frameScripts.cend())
            scriptsAt += script.value();
        for (const auto &placement : timeline.frames[index]) {
            const auto sprite = sprites.constFind(placement.id);
            if (sprite == sprites.cend())
                continue;
            const auto age = localFrame >= placement.birth ? localFrame - placement.birth : 0;
            collect(sprite.value(), age);
        }
    };
    collect(timeline, frame);
    return scriptsAt;
}
std::optional<uint64_t> Timeline::frameForLabel(const QString &label,
                                                bool caseInsensitive) const {
    if (label.isEmpty())
        return std::nullopt;
    for (auto it = labels.cbegin(); it != labels.cend(); ++it)
        if (caseInsensitive ? it.value().compare(label, Qt::CaseInsensitive) == 0
                            : it.value() == label)
            return it.key();
    return std::nullopt;
}
QString Movie::summary() const {
    size_t methods = 0;
    for (auto &a : abc)
        methods += a.methods.size();
    const auto root = documentClass.isEmpty() ? QString("<timeline>") : documentClass;
    return QString("SWF %1 · %2 × %3 · %4 FPS\n%5 shapes · %6 bitmaps · %7 sprites · %8 sounds\n%9 "
                   "ABC blocks · %10 methods · root %11")
        .arg(swf.version)
        .arg(swf.width)
        .arg(swf.height)
        .arg(swf.fps)
        .arg(shapes.size())
        .arg(images.size())
        .arg(sprites.size())
        .arg(sounds.size())
        .arg(abc.size())
        .arg(methods)
        .arg(root);
}
} // namespace nsr
