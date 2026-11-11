#include "movie.h"
#include "filter.h"
#include "logger.h"
#include <QBuffer>
#include <QCryptographicHash>
#include <QFile>
#include <QFileInfo>
#include <QImageReader>
#include <QFont>
#include <QLinearGradient>
#include <QRadialGradient>
#include <algorithm>
#include <cmath>
#include <functional>
namespace nsr {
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
    buttonVisualStates.insert(buttonId, stateMask & 0x07u);
    invalidatePlacementCache();
}

void Movie::setAllButtonVisualStates(uint8_t stateMask) const {
    for (const auto buttonId : buttonAssets)
        setButtonVisualState(buttonId, stateMask);
}

uint16_t Movie::buttonAtPoint(uint64_t tick, QPointF point, QSize size) const {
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
    std::function<uint16_t(const Timeline &, uint64_t, QPointF, unsigned, const QTransform &)> hit =
        [&](const Timeline &timeline, uint64_t frameTick, QPointF query, unsigned depth,
            const QTransform &world) {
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
            if (qEnvironmentVariableIsSet("NSR_TRACE_INPUT") && depth <= 2) {
                QStringList placementIds;
                for (auto it = frame.cbegin(); it != frame.cend() && placementIds.size() < 32; ++it)
                    placementIds << (QString::number(it.key()) +
                                     (buttonAssets.contains(it->id) ? QStringLiteral("[button]")
                                                                     : QString()));
                Logger::global().scoped("movie.button").debug(
                    "timeline depth=" + std::to_string(depth) +
                    " frame=" + std::to_string(frameIndex) +
                    " placements=" + placementIds.join(',').toStdString());
            }
            for (auto it = frame.cend(); it != frame.cbegin();) {
                --it;
                if (!it->visible)
                    continue;
                if (buttonAssets.contains(it->id)) {
                    const auto hitId = buttonHitCharacter(it->id);
                    const auto shape = shapes.constFind(hitId);
                    if (shape != shapes.cend()) {
                        const auto hitBounds = it->matrix.mapRect(shape->bounds);
                        if (qEnvironmentVariableIsSet("NSR_TRACE_INPUT"))
                            {
                                const auto globalBounds = world.mapRect(it->matrix.mapRect(shape->bounds));
                                const QRectF stageBounds(swf.x, swf.y, swf.width, swf.height);
                                Logger::global().scoped("movie.button").debug(
                                    "hit probe button=" + std::to_string(it->id) +
                                    " character=" + std::to_string(hitId) + " bounds=" +
                                    std::to_string(hitBounds.x()) + "," + std::to_string(hitBounds.y()) +
                                    "," + std::to_string(hitBounds.width()) + "," +
                                    std::to_string(hitBounds.height()) + " global=" +
                                    std::to_string(globalBounds.x()) + "," +
                                    std::to_string(globalBounds.y()) + "," +
                                    std::to_string(globalBounds.width()) + "," +
                                    std::to_string(globalBounds.height()) +
                                    " offstage=" + std::to_string(stageBounds.intersects(globalBounds) ? 0 : 1));
                            }
                        if (hitBounds.contains(query))
                            return it->id;
                    }
                }
                const auto sprite = sprites.constFind(it->id);
                if (sprite == sprites.cend())
                    continue;
                bool invertible = false;
                const auto childQuery = it->matrix.inverted(&invertible).map(query);
                if (!invertible)
                    continue;
                const auto age = frameTick >= it->birth ? frameTick - it->birth : 0;
                if (const auto nested = hit(*sprite, age, childQuery, depth + 1,
                                            world * it->matrix))
                    return nested;
            }
            return uint16_t(0);
        };
    return hit(timeline, tick, localPoint, 0, QTransform());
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

QVector<ActionRecord> Movie::decodeActionRecords(const QByteArray &bytes) {
    QVector<ActionRecord> records;
    qsizetype pos = 0;
    while (pos < bytes.size()) {
        const auto offset = uint32_t(pos);
        const auto opcode = uint8_t(bytes[pos++]);
        if (!opcode)
            break;
        qsizetype length = 0;
        if (opcode >= 0x80) {
            if (pos + 2 > bytes.size())
                fail("Truncated ActionScript action length");
            length = uint8_t(bytes[pos]) | (qsizetype(uint8_t(bytes[pos + 1])) << 8);
            pos += 2;
        }
        if (length < 0 || pos + length > bytes.size())
            fail("Truncated ActionScript action payload");
        records.push_back({opcode, bytes.mid(pos, length), offset});
        pos += length;
    }
    return records;
}
static QByteArray recoverActionSuffix(const QByteArray &bytes) {
    for (qsizetype start = 0; start < bytes.size(); ++start) {
        try {
            const auto records = Movie::decodeActionRecords(bytes.mid(start));
            if (!records.isEmpty())
                return bytes.mid(start);
        } catch (...) {
        }
    }
    return bytes;
}
static QVector<ClipActionSet> decodeClipActionSets(const QByteArray &bytes) {
    if (bytes.size() < 6)
        return {};
    const auto decode = [&bytes](bool shortFlags) {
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
            sets.push_back({flags, keyCode, 0, Movie::decodeActionRecords(actionBytes)});
        }
        if (sets.size() == 256 && r.remaining() >= (shortFlags ? 2 : 4))
            fail("ClipAction record limit exceeded");
        return sets;
    };
    try {
        auto sets = decode(false);
        if (!sets.isEmpty() && std::any_of(sets.cbegin(), sets.cend(),
                                           [](const ClipActionSet &set) {
                                               return !set.records.isEmpty();
                                           }))
            return sets;
    } catch (...) {
    }
    return decode(true);
}
static QVector<ClipActionSet> decodeButtonActionSets(const QByteArray &bytes, bool button2) {
    QVector<ClipActionSet> sets;
    if (!button2 || bytes.size() < 5)
        return sets;
    Reader r(bytes);
    r.u8();
    const auto offset = r.u16();
    const auto parseAt = [&bytes](qsizetype start) {
        QVector<ClipActionSet> parsed;
        if (start < 3 || start >= bytes.size())
            return parsed;
        Reader actions(bytes.mid(start));
        while (actions.remaining() >= 2 && parsed.size() < 256) {
        const auto size = actions.u16();
        if (!size)
            break;
        if (size < 2)
            break;
        if (size > uint16_t(actions.remaining()))
            break;
        const auto condition = actions.u16();
        auto payload = actions.take(size - 2);
        int keyCode = -1;
        if (condition & 0xff00)
            if (!payload.isEmpty())
                {
                    keyCode = uint8_t(payload.front());
                    payload.remove(0, 1); // keyPress condition carries a key code.
                }
        uint32_t mask = 0;
        // Button2 stores a key-press code in the high byte of the condition;
        // retain the key-down dispatch mask after removing that code.
        if (condition & 0xff00)
            mask |= 2u;
        if (condition & (0x0001 | 0x0080))
            mask |= 16u; // idle/over-up -> over-up/out-down (roll-over)
        if (condition & (0x0002 | 0x0010 | 0x0020 | 0x0100))
            mask |= 32u; // over -> idle/out (roll-out)
        if (condition & (0x0001 | 0x0004))
            mask |= 8u; // over-up -> over-down (press)
        if (condition & 0x0008)
            mask |= 4u; // over-down -> over-up (release over the button)
        if (condition & 0x0040)
            mask |= 128u; // out-down -> idle (release outside the button)
        if (!mask)
            mask = 4u;
        try {
            parsed.push_back({mask, keyCode, condition, Movie::decodeActionRecords(payload)});
        } catch (...) {
        }
        }
        return parsed;
    };
    // The offset is defined relative to the button-record header, but a few
    // exporters count from the first record or from the end of the offset
    // field. Try those bounded interpretations and retain the richest parse.
    const QVector<qsizetype> starts = {3 + qsizetype(offset), 5 + qsizetype(offset),
                                       qsizetype(offset)};
    for (const auto start : starts) {
        const auto candidate = parseAt(start);
        if (candidate.size() > sets.size())
            sets = candidate;
    }
    return sets;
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
                if (actionOffset > uint16_t(r.remaining()))
                    return {};
                r = Reader(r.take(actionOffset));
            }
        }
        while (r.remaining()) {
            const auto flags = r.u8();
            if (!flags) {
                if (actionStart)
                    *actionStart = button2 ? (3 + qsizetype(actionOffset)) : r.pos;
                return records;
            }
            if (r.remaining() < 4)
                return records;
            ButtonRecord record;
            record.stateFlags = flags;
            record.characterId = r.u16();
            record.depth = r.u16();
            record.matrix = r.matrix();
            if (button2 && (flags & 0x20))
                record.blendMode = r.u8();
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
                        bytes = 25; // drop shadow
                    else if (kind == 1 || kind == 2)
                        bytes = kind == 1 ? 9 : 17; // blur / glow
                    else if (kind == 3)
                        bytes = 29; // bevel
                    else if (kind == 4 || kind == 5) {
                        const auto colors = r.u8();
                        if (colors > 32) {
                            Logger::global().scoped("movie.button").debug(
                                "button filter color count exceeds bound; retaining opaque tail");
                            records.push_back(record);
                            return records;
                        }
                        bytes = 22 + qsizetype(colors) * 5;
                    } else if (kind == 6) {
                        const auto columns = r.u8();
                        const auto rows = r.u8();
                        if (!columns || !rows || columns > 16 || rows > 16) {
                            Logger::global().scoped("movie.button").debug(
                                "button convolution dimensions exceed bound; retaining opaque tail");
                            records.push_back(record);
                            return records;
                        }
                        bytes = 15 + qsizetype(columns) * rows * 4;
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
                records.push_back(record);
                if (opaqueFilterTail)
                    return records;
                continue;
            }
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
static QVector<QPointF> parseMorphEdges(Reader &r, QVector<uint32_t> *styles = nullptr) {
    QVector<QPointF> points;
    QVector<uint32_t> *edgeStyles = styles;
    uint32_t fillStyle = 0;
    const auto fillBits = r.ub(4);
    const auto lineBits = r.ub(4);
    QPointF point;
    while (r.remaining() > 0) {
        if (!r.ub(1)) {
            const auto flags = r.ub(5);
            if (!flags)
                break;
            if (flags & 1) {
                const auto n = r.ub(5);
                point = {double(r.sb(n)), double(r.sb(n))};
                points.push_back(point);
            }
            if (flags & 2) fillStyle = fillBits ? r.ub(fillBits) : 0;
            if (flags & 4) {
                const auto other = fillBits ? r.ub(fillBits) : 0;
                if (!(flags & 2))
                    fillStyle = other;
            }
            if (flags & 8) r.ub(lineBits);
            if (flags & 16) {
                r.align();
                break;
            }
            continue;
        }
        if (!r.ub(1))
            break;
        const auto n = r.ub(4) + 2;
        const auto general = r.ub(1);
        int dx = 0, dy = 0;
        if (general) {
            dx = r.sb(n); dy = r.sb(n);
        } else if (r.ub(1)) {
            dy = r.sb(n);
        } else {
            dx = r.sb(n);
        }
        point += QPointF(dx, dy);
        points.push_back(point);
        if (edgeStyles)
            edgeStyles->push_back(fillStyle);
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
                                          QVector<uint32_t> *styles = nullptr) {
    if (start < 0 || start >= data.size())
        return {};
    const auto limit = std::min(data.size(), start + qsizetype(64));
    for (auto scan = start; scan + 2 < limit; ++scan) {
        QVector<uint32_t> candidateStyles;
        Reader candidate(data.mid(scan, limit - scan));
        auto recovered = parseMorphEdges(candidate, &candidateStyles);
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
static QPainterPath connectEdges(std::vector<Edge> edges) {
    QPainterPath p;
    p.setFillRule(Qt::OddEvenFill);
    // Index endpoints once; avoid quadratic contour stitching on complex assets.
    std::map<std::pair<double, double>, std::vector<size_t>> starts;
    for (size_t i = 0; i < edges.size(); ++i)
        starts[{edges[i].from.x(), edges[i].from.y()}].push_back(i);
    std::vector<bool> used(edges.size());
    for (size_t i = 0; i < edges.size(); ++i) {
        if (used[i])
            continue;
        auto start = edges[i].from;
        p.moveTo(start / 20.);
        size_t at = i;
        while (true) {
            auto &e = edges[at];
            used[at] = true;
            if (e.curve)
                p.quadTo(e.control / 20., e.to / 20.);
            else
                p.lineTo(e.to / 20.);
            if (e.to == start) {
                p.closeSubpath();
                break;
            }
            auto &candidates = starts[{e.to.x(), e.to.y()}];
            while (!candidates.empty() && used[candidates.back()])
                candidates.pop_back();
            if (candidates.empty())
                break;
            at = candidates.back();
        }
    }
    return p;
}
static QPainterPath parseGlyphPath(Reader &r) {
    const auto fillBits = r.ub(4);
    const auto lineBits = r.ub(4);
    std::vector<Edge> edges;
    QPointF point;
    while (r.remaining()) {
        if (!r.ub(1)) {
            const auto flags = r.ub(5);
            if (!flags)
                break;
            if (flags & 1) {
                const auto n = r.ub(5);
                point = {double(r.sb(n)), double(r.sb(n))};
            }
            if (flags & 2) r.ub(fillBits);
            if (flags & 4) r.ub(fillBits);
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
            point = edge.control + QPointF(r.sb(n), r.sb(n));
            edge.curve = true;
        }
        edge.to = point;
        edges.push_back(edge);
    }
    r.align();
    return connectEdges(std::move(edges));
}
Shape Movie::parseShape(Reader &r, int version) {
    Shape shape;
    shape.bounds = r.rect();
    if (version == 4) {
        r.rect();
        r.u8();
    }
    std::vector<Fill> fills(1);
    std::vector<QPen> lines(1);
    std::vector<Fill> lineFills(1);
    std::vector<std::vector<Edge>> filled(1), stroked(1);
    auto styles = [&]() {
        auto n = r.u8();
        unsigned count = n == 255 ? r.u16() : n;
        for (unsigned i = 0; i < count; ++i)
            fills.push_back(parseFill(r, version));
        filled.resize(fills.size());
        n = r.u8();
        count = n == 255 ? r.u16() : n;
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
                auto n = r.ub(5);
                auto x = r.sb(n), y = r.sb(n);
                point = {double(x), double(y)};
            }
            if (flags & 2) {
                auto i = r.ub(fb);
                f0 = i ? fillBase + i : 0;
            }
            if (flags & 4) {
                auto i = r.ub(fb);
                f1 = i ? fillBase + i : 0;
            }
            if (flags & 8) {
                auto i = r.ub(lb);
                line = i ? lineBase + i : 0;
            }
            if (flags & 16) {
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
        if (f0)
            filled[f0].push_back(e);
        if (f1) {
            auto reverse = e;
            std::swap(reverse.from, reverse.to);
            filled[f1].push_back(reverse);
        }
        if (line)
            stroked[line].push_back(e);
    }
    r.align();
    // Keep endpoint arithmetic in integer twips while stitching contours.
    for (size_t i = 1; i < fills.size(); ++i)
        if (!filled[i].empty()) {
            Layer l;
            l.fill = fills[i];
            l.path = connectEdges(std::move(filled[i]));
            shape.layers.push_back(std::move(l));
        }
    for (size_t i = 1; i < lines.size(); ++i)
        if (!stroked[i].empty()) {
            Layer l;
            l.pen = lines[i];
            if (i < lineFills.size())
                l.strokeFill = lineFills[i];
            l.stroke = true;
            for (auto &e : stroked[i]) {
                if (l.path.isEmpty() || l.path.currentPosition() != e.from / 20.)
                    l.path.moveTo(e.from / 20.);
                if (e.curve)
                    l.path.quadTo(e.control / 20., e.to / 20.);
                else
                    l.path.lineTo(e.to / 20.);
            }
            shape.layers.push_back(std::move(l));
        }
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
    // DefineText may legally precede DefineFontInfo or a font definition in
    // an otherwise valid tag stream.  Rebuild its character text after all
    // tags have been parsed so the fallback renderer does not permanently
    // retain replacement squares simply because metadata arrived later.
    for (auto it = textGlyphs.cbegin(); it != textGlyphs.cend(); ++it) {
        const auto fontId = textFontIds.value(it.key(), 0);
        const auto codes = fontGlyphCodes.value(fontId);
        if (fontId != 0) {
            auto &paths = fontGlyphPaths[fontId];
            for (const auto glyph : it.value()) {
                if (glyph > 10000)
                    continue;
                if (paths.size() <= glyph)
                    paths.resize(int(glyph) + 1);
                if (paths[int(glyph)].isEmpty())
                    paths[int(glyph)].addRect(QRectF(0, -800, 500, 800));
            }
        }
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

Timeline Movie::parseTags(Reader &r, unsigned recursion) {
    if (recursion > 64)
        fail("Sprite nesting limit exceeded");
    Timeline timeline;
    Frame frame;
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
            const auto label = t.cstring();
            if (!label.isEmpty()) {
                timeline.labels.insert(uint64_t(timeline.frames.size()), label);
                if (!recursion)
                    frameLabels.insert(uint64_t(timeline.frames.size()), label);
                if (t.remaining() && t.u8()) {
                    timeline.anchors.insert(uint64_t(timeline.frames.size()));
                    if (!recursion)
                        frameAnchors.insert(uint64_t(timeline.frames.size()));
                }
            }
            continue;
        }
        if (code == 69) {
            // FileAttributes chooses the VM version; it does not prove that a
            // movie actually contains executable scripts.
            t.u32();
            continue;
        }
        if (code == 12 || code == 59) {
            scripts = true;
            if (code == 12) {
                timeline.frameScripts.insert(uint64_t(timeline.frames.size()), t.data);
                if (!recursion)
                    frameScripts.insert(uint64_t(timeline.frames.size()), t.data);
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
        if (code == 57) { // ImportAssets2: retain local linkage metadata
            const auto url = t.cstring();
            if (t.remaining() < 4)
                fail("Truncated ImportAssets2");
            t.u16(); // reserved
            const auto count = t.u16();
            auto &entries = imports[url];
            for (uint16_t i = 0; i < count; ++i) {
                if (t.remaining() < 2)
                    fail("Truncated ImportAssets2 character ID");
                const auto id = t.u16();
                const auto name = t.cstring();
                if (id && !name.isEmpty())
                    entries.insert(id, name);
            }
            assets.push_back({0, "ImportAssets2",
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
                if (code == 70 && ((extendedFlags & 0x02) ||
                                   ((extendedFlags & 0x01) && (flags & 2))))
                    className = t.cstring();
                if (flags & 2)
                    id = t.u16();
            }
            Placement p = move ? frame.value(depth) : Placement{};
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
                if (p.id && (textAssets.value(p.id) == "MorphShape"))
                    morphRatios[p.id] = p.morphRatio;
                if (p.morphRatio > 0 && !placeholders.contains(p.id))
                    warning("Morph-shape placement references an undecoded morph asset");
            }
            if (flags & 32)
                p.instanceName = t.cstring();
            if (flags & 64) {
                p.clipDepth = t.u16();
            }
            if (code == 70 && extendedFlags) {
                // Preserve the advanced metadata that can be decoded without
                // coupling placement to a renderer. Some producers append
                // these fields after the base placement record.
                if (extendedFlags & 0x01)
                    p.image = true;
                if (extendedFlags & 0x04)
                    p.cacheAsBitmap = t.u8() != 0;
                if (extendedFlags & 0x08)
                    p.blendMode = t.u8();
                if (extendedFlags & 0x10) {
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
                if (extendedFlags & 0x20)
                    p.surface = t.u8() != 0;
                if (extendedFlags & 0x40)
                    p.visible = t.u8() != 0;
                if (extendedFlags & 0x80)
                    warning("Unknown PlaceObject3 advanced flags are not implemented");
            }
            if (flags & 128) {
                scripts = true;
                clipActions.insert(depth, t.take(t.remaining()));
                try {
                    auto decodedSets = decodeClipActionSets(clipActions.value(depth));
                    QVector<ActionRecord> records;
                    try {
                        records = decodeActionRecords(clipActions.value(depth));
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
                    clipActionSets.insert(depth, std::move(decodedSets));
                } catch (const std::exception &e) {
                    warning(QString("Clip action decode failed: %1").arg(e.what()));
                }
            }
            if (!p.id)
                warning("Placement references an empty depth");
            frame[depth] = p;
            continue;
        }
        if (code == 5) {
            t.u16();
            frame.remove(t.u16());
            continue;
        }
        if (code == 28) {
            frame.remove(t.u16());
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
                if (encoded.startsWith(QByteArray::fromHex("ffd9ffd8")))
                    encoded.remove(0, 2);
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
                s.data.remove(0, 2);
            }
            sounds[id] = s;
            assets.push_back(
                {id, "Sound",
                 QString("%1 · %2 s").arg(s.format).arg(s.samples / s.rate, 0, 'f', 2)});
            continue;
        }
        if (code == 15) { // StartSound
            const auto id = t.u16();
            if (id && sounds.contains(id))
                frameSounds[uint64_t(timeline.frames.size())].push_back(id);
            else if (id)
                warning(QString("StartSound references undefined sound %1").arg(id));
            // SOUNDINFO is intentionally retained as timeline metadata only;
            // playback scheduling belongs to Session/audio backends.
            continue;
        }
        if (code == 17) { // DefineButtonSound
            const auto buttonId = t.u16();
            QVector<uint16_t> transitions;
            transitions.reserve(4);
            try {
                for (int state = 0; state < 4; ++state) {
                    const auto soundId = t.u16();
                    transitions.push_back(soundId);
                    if (!soundId)
                        continue;
                    if (!sounds.contains(soundId))
                        warning(QString("DefineButtonSound references undefined sound %1").arg(soundId));
                    if (!t.remaining())
                        fail("Truncated DefineButtonSound SoundInfo");
                    const auto flags = t.u8();
                    if (flags & 0x01) t.u32(); // inPoint
                    if (flags & 0x02) t.u32(); // outPoint
                    if (flags & 0x04) t.u16(); // loopCount
                    if (flags & 0x08) {
                        const auto envelopeCount = t.u8();
                        if (envelopeCount > 32)
                            fail("DefineButtonSound envelope count exceeds limit");
                        for (uint8_t i = 0; i < envelopeCount; ++i) {
                            t.u32(); // envelope position
                            t.u8();  // left level
                            t.u8();  // right level
                        }
                    }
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
            stream.rate = 5512.5 * (1 << ((streamFlags >> 2) & 3));
            stream.bits = (streamFlags & 2) ? 16 : 8;
            stream.channels = (streamFlags & 1) ? 2 : 1;
            const auto format = streamFlags >> 4;
            stream.format = soundFormatName(format);
            if (format == 2 && t.remaining() >= 2)
                t.u16(); // latency seek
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
                    // Each MP3 stream block begins with SampleCount; it is
                    // container metadata, not part of the MP3 frame bytes.
                    streamSound->samples = uint16_t(uint8_t(t.data[0])) |
                                           (uint16_t(uint8_t(t.data[1])) << 8);
                    streamSound->data.append(t.data.mid(2));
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
            scalingGrids.insert(id, grid);
            assets.push_back({id, "ScalingGrid", "nine-slice bounds"});
            continue;
        }
        if (code == 77) { // Metadata
            metadata = QString::fromUtf8(t.data);
            assets.push_back({0, "Metadata", QString("%1 bytes").arg(t.data.size())});
            continue;
        }
        if (code == 86) { // DefineSceneAndFrameLabelData
            try {
                const auto scenes = t.var();
                if (scenes > 10000)
                    fail("Unreasonable scene count");
                for (uint32_t i = 0; i < scenes; ++i) {
                    t.var();
                    t.string();
                }
                const auto labels = t.var();
                if (labels > 100000)
                    fail("Unreasonable frame-label count");
                for (uint32_t i = 0; i < labels; ++i) {
                    const auto frame = t.var();
                    const auto label = t.string();
                    if (!label.isEmpty() && frame < 1000000000u)
                        frameLabels.insert(frame, label);
                }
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
            // CFF/embedded font bytes are intentionally opaque here. Text
            // layout can use the existing glyph fallback while loaders retain
            // the original payload for a future CFF renderer.
            font4Data.insert(id, t.take(t.remaining()));
            assets.push_back({id, "Font4", "embedded CFF font"});
            continue;
        }
        if (code == 46 || code == 84) {
            auto id = t.u16();
            claim(id);
            try {
                const auto start = t.rect();
                const auto end = t.rect();
                morphBounds.insert(id, {start, end});
                const auto offset = t.u32();
                const auto edgeBase = t.pos;
                QColor startFill, endFill;
                const auto fillCount = t.u8();
                QVector<QColor> startPalette;
                QVector<QColor> endPalette;
                startPalette.reserve(fillCount);
                endPalette.reserve(fillCount);
                for (uint8_t fillIndex = 0; fillIndex < fillCount; ++fillIndex) {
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
                            t.u8();
                            const auto a = color(t, true);
                            const auto b = color(t, true);
                            if (!stop) {
                                firstStart = a;
                                firstEnd = b;
                            }
                        }
                        if (fillType == 0x13)
                            t.u16();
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
                const auto lineCount = t.u8();
                MorphLineStyle lineStyle;
                // Skip morph line styles when present. This keeps the edge
                // stream aligned for solid-fill shapes while bounding malformed
                // authoring-tool output.
                for (uint8_t i = 0; i < lineCount; ++i) {
                    const auto startWidth = t.u16();
                    const auto endWidth = t.u16();
                    const auto startColor = color(t, true);
                    const auto endColor = color(t, true);
                    if (!i) {
                        lineStyle.startWidth = startWidth / 20.;
                        lineStyle.endWidth = endWidth / 20.;
                        lineStyle.startColor = startColor;
                        lineStyle.endColor = endColor;
                    }
                }
                if (lineCount)
                    morphLineStyles.insert(id, lineStyle);
                QVector<uint32_t> startStyles;
                auto startEdges = parseMorphEdges(t, &startStyles);
                if (startEdges.size() < 3) {
                    startEdges = recoverMorphEdges(t.data, t.pos, &startStyles);
                }
                const auto endPos = edgeBase + offset;
                if (endPos >= 0 && endPos < t.data.size()) {
                    Reader endReader(t.data.mid(endPos));
                    QVector<uint32_t> endStyles;
                    auto endEdges = parseMorphEdges(endReader, &endStyles);
                    if (endEdges.size() < 3) {
                        endEdges = recoverMorphEdges(t.data, endPos, &endStyles);
                    }
                    if (startEdges.size() >= 3 && endEdges.size() >= 3) {
                        const auto count = std::max(startEdges.size(), endEdges.size());
                        const auto closed = [](const QVector<QPointF> &path) {
                            return path.size() > 2 && path.front() == path.back();
                        };
                        morphEdges.insert(id, {resampleMorphPath(startEdges, count, closed(startEdges)),
                                               resampleMorphPath(endEdges, count, closed(endEdges))});
                        morphEdgeStyles.insert(id, {resampleMorphStyles(startStyles, count),
                                                    resampleMorphStyles(endStyles, count)});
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
                t.rect();
                t.matrix();
                const auto glyphBits = t.u8();
                const auto advanceBits = t.u8();
                uint16_t fontId = 0;
                QString content;
                QColor textColor(230, 210, 255);
                bool hasTextColor = false;
                double fontHeight = 11.;
                bool hasFontHeight = false;
                QPointF textOffset;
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
                        textColor = color(t, true);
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
                        fontHeight = std::max(1., double(t.u16()) / 20.);
                        hasFontHeight = true;
                    }
                    const auto count = t.u8();
                    const auto codes = fontGlyphCodes.value(fontId);
                    for (uint8_t i = 0; i < count; ++i) {
                        const auto glyph = t.ub(glyphBits);
                        const auto advance = t.sb(advanceBits);
                        glyphs.push_back(uint16_t(glyph));
                        advances.push_back(advance);
                        if (glyph < codes.size())
                            content.append(QChar(codes[int(glyph)]));
                        else
                            content.append(QChar(0x25A1));
                    }
                    t.align();
                }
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
                    textFontHeights.insert(id, fontHeight);
                if (hasTextOffset)
                    textOffsets.insert(id, textOffset);
            } catch (const std::exception &e) {
                Logger::global().scoped("movie.text").warn(
                    "DefineText " + std::to_string(id) + " decode failed: " +
                    std::string(e.what()));
            }
            assets.push_back({id, "Text", textContent.value(id)});
            // Missing embedded outlines receive bounded deterministic paths in
            // resolveStaticTextGlyphs; malformed font/tag payloads retain their
            // parser diagnostics.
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
                editableTextAssets.insert(id);
                uint16_t editFlags = 0;
                try {
                    if (t.remaining() >= 2)
                        editableTextBounds.insert(id, t.rect());
                    if (t.remaining() >= 2)
                        editFlags = t.u16();
                } catch (const std::exception &e) {
                    warning(QString("EditText %1 bounds decode failed: %2").arg(id).arg(e.what()));
                }
                editableTextMultiline.insert(id, (editFlags & (0x0004u | 0x20u)) != 0);
                editableTextReadOnly.insert(id, (editFlags & 0x0010u) != 0);
                editableTextPassword.insert(id, (editFlags & 0x0008u) != 0);
                if ((editFlags & 0x0040u) != 0 && t.remaining() >= 2)
                    editableTextMaxLength.insert(id, t.u16());
                // DefineEditText stores its optional initial text as a
                // NUL-terminated UTF-8 string near the end of the tag. Keep
                // printable candidates so editable fields render useful
                // content even when font metadata is unavailable.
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
                if (!states.isEmpty())
                    buttonRecords.insert(id, states);
                const auto rawActions = code == 34
                                            ? buttonBody
                                            : (actionStart >= 0 && actionStart <= buttonBody.size()
                                            ? buttonBody.mid(actionStart)
                                            : buttonBody);
                buttonActions.insert(id, recoverActionSuffix(rawActions));
                try {
                    auto conditioned = decodeButtonActionSets(rawActions, code == 34);
                    QVector<ActionRecord> records;
                    try {
                        records = decodeActionRecords(buttonActions.value(id));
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
            const auto flags = t.u8();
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
            const auto codeOffset = t.u32();
            const auto shapeBase = t.pos;
            const auto codeTableA = offsetTableStart + qsizetype(codeOffset);
            QVector<QPainterPath> paths;
            paths.reserve(glyphCount);
            for (uint16_t i = 0; i < glyphCount; ++i) {
                const auto begin = shapeBase + qsizetype(offsets[i]);
                const auto next = i + 1 < glyphCount ? shapeBase + qsizetype(offsets[i + 1])
                                                     : (codeTableA <= t.data.size() ? codeTableA : t.data.size());
                if (begin < shapeBase || begin > next || next > t.data.size()) {
                    const auto alternateBegin = offsetTableStart + qsizetype(offsets[i]);
                    const auto alternateNext = i + 1 < glyphCount
                                                   ? offsetTableStart + qsizetype(offsets[i + 1])
                                                   : codeTableA;
                    if (alternateBegin >= shapeBase && alternateBegin <= alternateNext &&
                        alternateNext <= t.data.size()) {
                        try {
                            Reader alternate(t.data.mid(alternateBegin,
                                                         alternateNext - alternateBegin));
                            paths.push_back(parseGlyphPath(alternate));
                            continue;
                        } catch (...) {
                        }
                    }
                    warning(QString("Font %1 glyph %2 has invalid outline offset").arg(id).arg(i));
                    paths.push_back({});
                    continue;
                }
                try {
                    Reader glyphReader(t.data.mid(begin, next - begin));
                    auto path = parseGlyphPath(glyphReader);
                    if (path.isEmpty()) {
                        const auto alternateBegin = offsetTableStart + qsizetype(offsets[i]);
                        const auto alternateNext = i + 1 < glyphCount
                                                       ? offsetTableStart + qsizetype(offsets[i + 1])
                                                       : codeTableA;
                        if (alternateBegin >= shapeBase && alternateBegin <= alternateNext &&
                            alternateNext <= t.data.size()) {
                            Reader alternate(t.data.mid(alternateBegin,
                                                         alternateNext - alternateBegin));
                            auto alternatePath = parseGlyphPath(alternate);
                            if (!alternatePath.isEmpty())
                                path = std::move(alternatePath);
                        }
                    }
                    paths.push_back(std::move(path));
                } catch (const std::exception &e) {
                    // A few exporters encode glyph offsets relative to the
                    // offset-table start instead of the shape-table start.
                    // Retry that bounded compatibility form before reporting
                    // the outline as malformed.
                    const auto alternateBegin = offsetTableStart + qsizetype(offsets[i]);
                    const auto alternateNext = i + 1 < glyphCount
                                                   ? offsetTableStart + qsizetype(offsets[i + 1])
                                                   : codeTableA;
                    if (alternateBegin >= shapeBase && alternateBegin <= alternateNext &&
                        alternateNext <= t.data.size()) {
                        try {
                            Reader alternate(t.data.mid(alternateBegin,
                                                         alternateNext - alternateBegin));
                            paths.push_back(parseGlyphPath(alternate));
                            continue;
                        } catch (...) {
                        }
                    }
                    warning(QString("Font %1 glyph %2 outline decode failed: %3")
                                .arg(id).arg(i).arg(e.what()));
                    paths.push_back({});
                }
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
            productInfo = t.data;
            assets.push_back({0, "ProductInfo", QString("%1 bytes").arg(t.data.size())});
            break;
        case 63: // DebugID: UUID assigned by the compiler/debugger
            debugId = t.data;
            assets.push_back({0, "DebugID", QString("%1 bytes").arg(t.data.size())});
            break;
        case 24:
        case 25: // PathsArePostScript: legacy producer metadata
        case 43:
        case 58:
        case 64:
        case 65:
        case 66:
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
                          const QString &instancePath) const {
    if (recursion > 64 || !renderBudget)
        return;
    --renderBudget;
    if (buttonAssets.contains(id)) {
        const auto stateId = buttonStateCharacter(id, buttonVisualStates.value(id, 1));
        if (stateId && stateId != id) {
            drawCharacter(p, stateId, tick, recursion + 1, colorMul, colorAdd,
                          frameOverrides, instancePath);
            return;
        }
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
    else if (placeholders.contains(id)) {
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
        fallbackFont.setStyleHint(QFont::SansSerif);
        p.setFont(fallbackFont);
        if (isText)
            p.setPen(textColors.value(id, QColor(230, 210, 255)));
        auto morph = morphBounds.constFind(id);
        if (morph != morphBounds.cend()) {
            const auto ratio = std::clamp(morphRatios.value(id, 0.), 0., 1.);
            const auto edges = morphEdges.constFind(id);
            if (edges != morphEdges.cend()) {
                QPolygonF polygon;
                for (int i = 0; i < edges->first.size(); ++i) {
                    const auto a = edges->first[i];
                    const auto b = edges->second[i];
                    polygon << QPointF((a.x() + (b.x() - a.x()) * ratio) / 20.,
                                       (a.y() + (b.y() - a.y()) * ratio) / 20.);
                }
                auto fill = QColor(120, 80, 180, 180);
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
                    selected = std::clamp(selected, 0,
                                          std::max(0, int(palettes.first.size()) - 1));
                    const auto colors = qMakePair(palettes.first.value(selected),
                                                  palettes.second.value(selected));
                    auto mix = [ratio](int a, int b) { return int(std::round(a + (b - a) * ratio)); };
                    fill = QColor(mix(colors.first.red(), colors.second.red()),
                                  mix(colors.first.green(), colors.second.green()),
                                  mix(colors.first.blue(), colors.second.blue()),
                                  mix(colors.first.alpha(), colors.second.alpha()));
                }
                MorphBitmapStyle bitmapStyle;
                bool haveBitmapStyle = false;
                if (morphBitmapPalettes.contains(id) &&
                    morphBitmapPalettes.value(id).contains(uint32_t(selected))) {
                    bitmapStyle = morphBitmapPalettes.value(id).value(uint32_t(selected));
                    haveBitmapStyle = true;
                } else if (morphBitmapStyles.contains(id)) {
                    bitmapStyle = morphBitmapStyles.value(id);
                    haveBitmapStyle = true;
                }
                if (haveBitmapStyle && images.contains(bitmapStyle.bitmap)) {
                    const auto style = bitmapStyle;
                    const auto image = images.value(style.bitmap);
                    QBrush bitmapBrush(image);
                    const auto ratio = std::clamp(morphRatios.value(id, 0.), 0., 1.);
                    const auto &a = style.start;
                    const auto &b = style.end;
                    QTransform transform(a.m11() + (b.m11() - a.m11()) * ratio,
                                         a.m12() + (b.m12() - a.m12()) * ratio,
                                         a.m21() + (b.m21() - a.m21()) * ratio,
                                         a.m22() + (b.m22() - a.m22()) * ratio,
                                         a.dx() + (b.dx() - a.dx()) * ratio,
                                         a.dy() + (b.dy() - a.dy()) * ratio);
                    bitmapBrush.setTransform(transform);
                    p.setBrush(bitmapBrush);
                } else {
                    p.setBrush(fill);
                }
                if (morphLineStyles.contains(id)) {
                    const auto style = morphLineStyles.value(id);
                    const auto ratio = std::clamp(morphRatios.value(id, 0.), 0., 1.);
                    auto mix = [ratio](int a, int b) { return int(std::round(a + (b - a) * ratio)); };
                    QPen pen(QColor(mix(style.startColor.red(), style.endColor.red()),
                                    mix(style.startColor.green(), style.endColor.green()),
                                    mix(style.startColor.blue(), style.endColor.blue()),
                                    mix(style.startColor.alpha(), style.endColor.alpha())));
                    pen.setWidthF(style.startWidth + (style.endWidth - style.startWidth) * ratio);
                    p.setPen(pen);
                    p.drawPolyline(polygon);
                }
                p.drawPolygon(polygon);
            }
            const auto &a = morph->first;
            const auto &b = morph->second;
            const auto rect = QRectF(a.left() + (b.left() - a.left()) * ratio,
                                     a.top() + (b.top() - a.top()) * ratio,
                                     a.width() + (b.width() - a.width()) * ratio,
                                     a.height() + (b.height() - a.height()) * ratio);
            p.setBrush(QColor(120, 80, 180, 180));
            const auto local = rect.normalized();
            p.drawRect(QRectF(0, 0, std::max(1., local.width() / 20.),
                              std::max(1., local.height() / 20.)));
        } else {
            p.drawRect(QRectF(0, 0, 240, isText ? 56 : 32));
        }
        const auto content = textContent.value(id);
        const auto ratio = morphRatios.value(id, -1.);
        const auto fallback = ratio >= 0.
                                  ? QStringLiteral("MorphShape %1%2")
                                        .arg(id)
                                        .arg(int(std::round(ratio * 100.)))
                                  : QStringLiteral("%1 %2")
                                        .arg(kind.isEmpty() ? QStringLiteral("Flash asset") : kind)
                                        .arg(id);
        const auto editableDisplay = kind == QStringLiteral("EditText")
                                          ? editableTextDisplayValue(id)
                                          : content;
        const auto displayText = editableDisplay.isEmpty() ? fallback : editableDisplay;
        const auto embeddedPaths = fontGlyphPaths.value(fontId);
        const auto embeddedGlyphs = textGlyphs.value(id);
        if (isText && !embeddedGlyphs.isEmpty() && !embeddedPaths.isEmpty()) {
            // DefineText positions glyphs in twips. The path parser retains
            // those coordinates and this transform places the run in the
            // same local fallback box used by the display renderer.
            QPainterPath glyphRun;
            qreal penX = 6 + textOffsets.value(id).x();
            const qreal baseline = 18 + textOffsets.value(id).y();
            const auto advances = textAdvances.value(id);
            const auto contentChars = content;
            for (int i = 0; i < embeddedGlyphs.size(); ++i) {
                const auto glyph = embeddedGlyphs[i];
                if (glyph < embeddedPaths.size() && !embeddedPaths[int(glyph)].isEmpty()) {
                    QTransform transform;
                    transform.translate(penX, baseline);
                    transform.scale(1.0, 1.0);
                    glyphRun.addPath(transform.map(embeddedPaths[int(glyph)]));
                } else if (i < contentChars.size()) {
                    // Preserve the run position with a bounded outline when
                    // one glyph is absent from an otherwise usable embedded
                    // font. This keeps rendering deterministic across hosts;
                    // the normal system-font path remains available when no
                    // embedded glyph table exists at all.
                    const auto advance = i < advances.size() ? std::abs(advances[i] / 20.0) : 8.;
                    const auto outlineHeight = std::clamp(declaredHeight, 6., 96.);
                    glyphRun.addRect(QRectF(penX, baseline - outlineHeight,
                                            std::max(2., advance * .7), outlineHeight));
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
        } else {
            p.drawText(QRectF(6, 4, 228, isText ? 48 : 24),
                       Qt::AlignLeft | Qt::AlignVCenter | Qt::TextWordWrap, displayText);
        }
        if (kind == QStringLiteral("EditText") && editableTextTarget == id &&
            editableTextEditors.contains(id)) {
            const auto cursor = editableTextEditors.value(id).cursor();
            const auto prefix = content.left(std::clamp(cursor, 0, int(content.size())));
            const auto x = 6. + QFontMetricsF(fallbackFont).horizontalAdvance(prefix);
            p.setPen(QPen(QColor(255, 240, 120), 1.5));
            p.drawLine(QPointF(x, 5), QPointF(x, 25));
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
    if (qEnvironmentVariableIsSet("NSR_TRACE_TIMELINE") &&
        (instancePath == QStringLiteral("root") || instancePath.contains(":1982:") ||
         instancePath.contains(":451:") || instancePath.contains(":450:"))) {
        QStringList ids;
        for (auto it = frame.cbegin(); it != frame.cend() && ids.size() < 12; ++it) {
            const auto kind = shapes.contains(it->id) ? QStringLiteral("shape")
                              : sprites.contains(it->id) ? QStringLiteral("sprite")
                              : images.contains(it->id) ? QStringLiteral("bitmap")
                              : textAssets.contains(it->id) ? textAssets.value(it->id)
                                                            : QStringLiteral("unknown");
            ids << QStringLiteral("%1=%2[%6]@%3,%4 a=%5")
                       .arg(it.key())
                       .arg(it->id)
                       .arg(it->matrix.dx())
                       .arg(it->matrix.dy())
                       .arg(it->alpha)
                       .arg(kind);
        }
        Logger::global().scoped("movie.timeline").debug(
            instancePath.toStdString() + " tick=" + std::to_string(tick) +
            " frame=" + std::to_string(index) + " placements=" + ids.join(',').toStdString());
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
        if (qEnvironmentVariableIsSet("NSR_TRACE_INPUT") && buttonAssets.contains(placement.id)) {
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
                                  combinedMul, combinedAdd, frameOverrides, instanceKey);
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
                              combinedMul, combinedAdd, frameOverrides, instanceKey);
            }
        }
        p.restore();
    }
}
QImage Movie::render(uint64_t tick, QSize size, int asset,
                     const QHash<QString, TimelineRenderOverride> *frameOverrides,
                     const QVector<RuntimeRenderItem> &runtimeItems) const {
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
    image.fill(asset < 0 ? frameBackground : QColor("#151d2c"));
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
    if (asset < 0)
        drawTimeline(p, timeline, tick, 0, {1, 1, 1}, {0, 0, 0},
                     frameOverrides, QStringLiteral("root"));
    else
        drawCharacter(p, asset, tick);
    if (asset < 0) {
        for (const auto &item : runtimeItems) {
            if (!item.characterId || item.alpha <= 0.)
                continue;
            p.save();
            p.setOpacity(p.opacity() * std::clamp(item.alpha, 0., 1.));
            p.setTransform(item.matrix, true);
            drawCharacter(p, item.characterId, item.frame);
            p.restore();
        }
    }
    return image;
}
std::optional<uint64_t> Movie::frameForLabel(const QString &label) const {
    return timeline.frameForLabel(label);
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
            scriptsAt.push_back(script.value());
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
std::optional<uint64_t> Timeline::frameForLabel(const QString &label) const {
    if (label.isEmpty())
        return std::nullopt;
    for (auto it = labels.cbegin(); it != labels.cend(); ++it)
        if (it.value() == label)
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
