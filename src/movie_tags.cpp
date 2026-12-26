/**
 * SWF tag stream: the tag decoder split out of the definition decoder, together with
 * the record helpers only it consults (sound format naming, JPEG normalization,
 * clip/button action and button record decoding, action suffix recovery). They stay
 * internal to this unit because nothing else calls them; the definition primitives
 * the decoder drives live in movie_shape.cpp behind movie_decode.h, which this unit
 * includes.
 */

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
#include "movie_decode.h"

namespace nsr {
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

/** Capture End-pen offsets used only when a later Start-only MoveTo is emitted. */
static QVector<QPointF> morphEndMoveOffsets(
    const QVector<MorphEdgeRecord> &startRecords,
    const QVector<MorphEdgeRecord> &endRecords) {
    QVector<QPointF> offsets;
    offsets.reserve(endRecords.size());
    QPointF endOffset;
    for (qsizetype i = 0; i < endRecords.size(); ++i) {
        const auto &end = endRecords.at(i);
        const auto hasStartRecord = i < startRecords.size();
        const auto startMove = hasStartRecord && startRecords.at(i).moveToBefore;
        QPointF moveOffset;
        if (end.moveToBefore && hasStartRecord) {
            // Ruffle's End-only MoveTo branch applies the current Start edge
            // delta to its End pen after emitting the move. That offset affects
            // a later Start-only MoveTo, but not this edge's authored geometry.
            endOffset = startMove
                            ? QPointF{}
                            : startRecords.at(i).end - startRecords.at(i).start;
        }
        if (startMove && !end.moveToBefore)
            moveOffset = endOffset;
        offsets.push_back(moveOffset);
    }
    return offsets;
}

/** Pair contour edges by their position in the authored shape-record streams,
 * as Ruffle does when it walks StartEdges and EndEdges in lockstep. */
static bool pairMorphContourRecords(const MorphContour &start,
                                    const QVector<MorphEdgeRecord> &startRecords,
                                    const QVector<MorphEdgeRecord> &endRecords,
                                    const QVector<QPointF> &endMoveOffsets,
                                    MorphPath &path) {
    path.start.clear();
    path.end.clear();
    path.startCurve.clear();
    path.endCurve.clear();
    path.moveTo.clear();
    if (start.segments.isEmpty())
        return false;
    bool reverseMovePending = false;
    for (const auto &segment : start.segments) {
        if (segment.recordIndex >= uint32_t(startRecords.size()))
            return false;
        if (segment.recordIndex >= uint32_t(endRecords.size()))
            continue; // Ruffle stops when either record stream is exhausted.
        const auto &a = startRecords.at(int(segment.recordIndex));
        const auto &b = endRecords.at(int(segment.recordIndex));
        const auto endOffset = a.moveToBefore && !b.moveToBefore &&
                                       segment.recordIndex < uint32_t(endMoveOffsets.size())
                                   ? endMoveOffsets.at(int(segment.recordIndex))
                                   : QPointF{};
        const auto endRecordStart = b.start + endOffset;
        const auto endRecordControl = b.control + endOffset;
        const auto endRecordEnd = b.end + endOffset;
        const auto startFrom = segment.reversed ? a.end : a.start;
        const auto startTo = segment.reversed ? a.start : a.end;
        const auto endFrom = segment.reversed ? endRecordEnd : endRecordStart;
        const auto endTo = segment.reversed ? endRecordStart : endRecordEnd;
        const bool curved = a.curved || b.curved;
        const auto startControl =
            a.curved ? a.start + (a.control - a.start) : (a.start + a.end) / 2.;
        const auto endControl =
            b.curved ? endRecordControl : (endRecordStart + endRecordEnd) / 2.;
        const bool recordMoveTo = a.moveToBefore || b.moveToBefore;
        // FillStyle0 contours are assembled in reverse edge order. A MoveTo
        // before raw edge N is therefore a boundary after N in this path and
        // must be applied before the next reversed edge, not before N itself.
        const bool reversedMoveTo = segment.reversed && reverseMovePending;
        reverseMovePending = segment.reversed && recordMoveTo;
        const bool moveTo = path.start.isEmpty() ||
                            (segment.reversed ? reversedMoveTo : recordMoveTo) ||
                            path.start.back() != startFrom || path.end.back() != endFrom;
        if (moveTo) {
            path.start.push_back(startFrom);
            path.end.push_back(endFrom);
            path.startCurve.push_back(0);
            path.endCurve.push_back(0);
            path.moveTo.push_back(1);
        }
        if (curved) {
            path.start.push_back(startControl);
            path.end.push_back(endControl);
            path.startCurve.push_back(1);
            path.endCurve.push_back(1);
            path.moveTo.push_back(0);
        }
        path.start.push_back(startTo);
        path.end.push_back(endTo);
        path.startCurve.push_back(0);
        path.endCurve.push_back(0);
        path.moveTo.push_back(0);
    }
    return true;
}

/** Legacy contour pairing used only when malformed edge recovery lost record IDs. */
static bool pairMorphContourPaths(const MorphContour &start, const MorphContour &end,
                                  MorphPath &path) {
    const auto segments = [](const MorphContour &contour,
                             QVector<MorphEdgeRecord> &result) {
        if (contour.points.size() < 2 || contour.curve.size() != contour.points.size())
            return false;
        auto point = contour.points.front();
        for (qsizetype i = 1; i < contour.points.size();) {
            if (contour.curve[i]) {
                if (i + 1 >= contour.points.size() || contour.curve[i + 1])
                    return false;
                result.push_back({point, contour.points[i], contour.points[i + 1], true});
                point = contour.points[i + 1];
                i += 2;
            } else {
                result.push_back({point, {}, contour.points[i], false});
                point = contour.points[i++];
            }
        }
        return true;
    };

    QVector<MorphEdgeRecord> startSegments;
    QVector<MorphEdgeRecord> endSegments;
    if (!segments(start, startSegments) || !segments(end, endSegments) ||
        startSegments.size() != endSegments.size())
        return false;

    path.start.clear();
    path.end.clear();
    path.startCurve.clear();
    path.endCurve.clear();
    path.moveTo.clear();
    path.start.push_back(start.points.front());
    path.end.push_back(end.points.front());
    path.startCurve.push_back(0);
    path.endCurve.push_back(0);
    path.moveTo.push_back(1);
    for (qsizetype i = 0; i < startSegments.size(); ++i) {
        const auto &a = startSegments[i];
        const auto &b = endSegments[i];
        if (a.curved || b.curved) {
            const auto startControl = a.curved ? a.control : (a.start + a.end) / 2.;
            const auto endControl = b.curved ? b.control : (b.start + b.end) / 2.;
            path.start.push_back(startControl);
            path.end.push_back(endControl);
            path.startCurve.push_back(1);
            path.endCurve.push_back(1);
            path.moveTo.push_back(0);
        }
        path.start.push_back(a.end);
        path.end.push_back(b.end);
        path.startCurve.push_back(0);
        path.endCurve.push_back(0);
        path.moveTo.push_back(0);
    }
    return true;
}

/** Whether StartEdges/EndEdges retain the same per-kind contour record counts. */
static bool sameMorphContourRecordCounts(const QVector<MorphContour> &start,
                                         const QVector<MorphContour> &end) {
    for (const bool strokeOnly : {false, true}) {
        QVector<const MorphContour *> a;
        QVector<const MorphContour *> b;
        for (const auto &contour : start)
            if (contour.strokeOnly == strokeOnly)
                a.push_back(&contour);
        for (const auto &contour : end)
            if (contour.strokeOnly == strokeOnly)
                b.push_back(&contour);
        if (a.size() != b.size())
            return false;
        for (qsizetype i = 0; i < a.size(); ++i)
            if (a[i]->segments.size() != b[i]->segments.size())
                return false;
    }
    return true;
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
    if (NSR_TRACE_ENABLED("NSR_TRACE_BUTTON_SCAN") && !sets.isEmpty()) {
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
static void readButtonColorTransform(Reader &r, ButtonRecord &record) {
    // DefineButton2 records carry a CXFORMWITHALPHA transform beside the
    // matrix: a hasAdd/hasMult header pair with a 4-bit channel width, then
    // the signed fixed-8.8 MULTIPLIER channels followed by the signed ADD
    // channels (swf/src/read.rs:679-701). The reference instantiates each
    // state child with this transform attached (avm1_button.rs:167/186), so
    // SnakeMania's solid-black menu chips recolour per state (gray idle,
    // blue hover, red press); keeping the channels is what paints them.
    record.colorMul = QVector3D(1, 1, 1);
    record.colorAdd = QVector3D(0, 0, 0);
    record.alpha = 1.;
    record.alphaAdd = 0.;
    const auto hasAdd = r.ub(1);
    const auto hasMult = r.ub(1);
    const auto bits = r.ub(4);
    float mul[4] = {1.f, 1.f, 1.f, 1.f};
    float add[4] = {0.f, 0.f, 0.f, 0.f};
    if (hasMult)
        for (int channel = 0; channel < 4; ++channel)
            mul[channel] = float(r.sb(bits)) / 256.f;
    if (hasAdd)
        for (int channel = 0; channel < 4; ++channel)
            add[channel] = float(r.sb(bits));
    record.colorMul = QVector3D(mul[0], mul[1], mul[2]);
    record.colorAdd = QVector3D(add[0], add[1], add[2]);
    record.alpha = mul[3];
    record.alphaAdd = add[3];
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
                readButtonColorTransform(r, record);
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
                    else if (kind == 4 || kind == 7) {
                        // GradientGlowFilter (4) / GradientBevelFilter (7): a color count,
                        // then one RGBA+ratio (5 bytes) per color plus 19 parameter bytes.
                        const auto colors = r.u8();
                        if (colors > 32) {
                            Logger::global().scoped("movie.button").debug(
                                "button filter color count exceeds bound; retaining opaque tail");
                            records.push_back(record);
                            return records;
                        }
                        bytes = 19 + qsizetype(colors) * 5;
                    } else if (kind == 5) {
                        // ConvolutionFilter (5): MatrixX/MatrixY then divisor, bias, the
                        // matrix floats and the default color plus the flags byte.
                        const auto columns = r.u8();
                        const auto rows = r.u8();
                        if (!columns || !rows || columns > 16 || rows > 16) {
                            Logger::global().scoped("movie.button").debug(
                                "button convolution dimensions exceed bound; retaining opaque tail");
                            records.push_back(record);
                            return records;
                        }
                        bytes = 13 + qsizetype(columns) * rows * 4;
                    } else if (kind == 6)
                        bytes = 80; // ColorMatrixFilter: twenty IEEE-754 floats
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
                        readButtonColorTransform(fallback, record);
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


Timeline Movie::parseTags(Reader &r, unsigned recursion) {
    if (recursion > 64)
        fail("Sprite nesting limit exceeded");
    Timeline timeline;
    Frame frame;
    // What stands at each depth when the tags of the frame being decoded run, i.e.
    // this timeline's display list carried across frame boundaries. The reference
    // tests that state when it applies a Modify or Replace tag
    // (core/src/display_object/movie_clip.rs:4525-4536 `if let Some(child) =
    // self.child_by_depth(place_object.depth.into())`), and a Replace whose depth
    // is empty applies nothing at all.
    Frame standing;
    std::optional<Sound> streamSound;
    uint64_t authoredOrderCounter = 0;
    uint64_t frameTagOrder = 0;
    uint64_t parsedTagCount = 0;
    bool end = false;
    // A movie-level refusal (as opposed to a per-tag warning) collected during
    // the tag walk; it is raised after the walk so the catch-all per-tag
    // handler cannot downgrade it to a warning.
    QString branchDomainRefusal;
    while (r.remaining()) {
        // The reference's decode_tags stops at a tag header or payload that
        // exceeds the remaining slice and keeps the decoded prefix
        // (../RuffleTrace/core/src/tag_utils.rs:74-80), so a truncated tail
        // must not throw out of the tag walk.
        if (r.remaining() < 2)
            break;
        auto h = r.u16();
        unsigned code = h >> 6;
        uint32_t length = h & 63;
        if (length == 63) {
            if (r.remaining() < 4)
                break;
            length = r.u32();
        }
        if (length > qsizetype(r.remaining()))
            break;
        Reader t(r.take(length));
        t.version = r.version;
        if (NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE_TAGS"))
            Logger::global().scoped("movie.tags").debug(
                "level=" + std::to_string(recursion) + " code=" + std::to_string(code) +
                " length=" + std::to_string(length));
        // The reference's decode_tags logs a tag whose CONTENT fails to parse and
        // continues with the next tag (../RuffleTrace/core/src/tag_utils.rs:86-90),
        // so a malformed tag degrades to a warning instead of failing the load.
        try {
        if (!code) {
            if (length)
                fail("Invalid End tag");
            end = true;
            timeline.hasEndTag = true;
            break;
        }
        ++parsedTagCount;
        if (code == 1) {
            placements += frame.size();
            if (placements > 2000000 || timeline.frames.size() >= 65535)
                fail("Timeline resource limit exceeded");
            timeline.frames.push_back(frame);
            timeline.frameTagEnds.push_back(parsedTagCount);
            for (auto it = frame.begin(); it != frame.end(); ++it)
                it->frameTagOrder = 0;
            frameTagOrder = 0;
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
            // movie actually contains executable scripts. The reference reads the flag
            // word when it is present and only warns on envelope length variance
            // (`../RuffleTrace/swf/src/read.rs:1828-1830` plus the tag-level
            // "Data remaining in buffer" warning at `:642`), so a short or trailing
            // envelope degrades to default flags instead of failing the load.
            if (t.remaining() >= 4) {
                const auto flags = t.u32();
                actionScript3 = (flags & (1u << 3)) != 0;
                if (t.remaining())
                    warning(QString("FileAttributes tag has %1 trailing bytes").arg(t.remaining()));
            } else {
                warning("FileAttributes tag is shorter than its four flag bytes");
            }
            continue;
        }
        if (code == 12 || code == 59) {
            scripts = true;
            if (code == 12) {
                const auto tagOrder = ++frameTagOrder;
                // A branch target before the action block start underflows the
                // reference's seek and crashes it (activation.rs:545 domain);
                // refuse the movie gracefully with a reason instead. Malformed
                // action content keeps its existing decode-time handling, so
                // only a decoded branch in the forbidden domain is a hard no.
                bool branchBeforeStart = false;
                try {
                    for (const auto &record : Movie::decodeActionRecords(t.data, swf.version))
                        if (record.vmInstruction.branchTarget == VmBranchTarget::BeforeStart) {
                            branchBeforeStart = true;
                            break;
                        }
                } catch (const std::exception &) {
                }
                if (branchBeforeStart)
                    branchDomainRefusal = "Branch before the action block start: the movie was refused";
                timeline.frameScripts[uint64_t(timeline.frames.size())].push_back(t.data);
                timeline.frameScriptTagOrders[uint64_t(timeline.frames.size())].push_back(tagOrder);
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
            // Adobe retires one half of the import pair per file format version:
            // docs/swf-spec-19.txt:1489-1491 states the ImportAssets tag "was deprecated in SWF 8;
            // Flash Player 8 or later ignores this tag. In SWF 8 or later, use the ImportAssets2
            // tag instead", and :1491 caps it at a minimum/maximum file format version of SWF 5-7,
            // while :1598 introduces ImportAssets2 as the replacement "for SWF 8 and later" and
            // :1606 gives it a minimum file format version of SWF 8. Ignored means no import entry
            // reaches the character dictionary at all (:1484/:1601 promise imported assets are
            // "added to the dictionary just like characters defined within a SWF file", and that
            // promise only holds for the half that is in force); the tag body is already framed by
            // its declared length above, so skipping the payload leaves every later tag aligned.
            // The other end of the range stays open: the dump gives no player behavior for a tag
            // its version table excludes, so tag 57 before SWF 5 and tag 71 before SWF 8 are still
            // parsed here.
            if (code == 57 && swf.version >= 8)
                continue;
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
            const auto framePlacementTagOrder = ++frameTagOrder;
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
            // Move without a character ID modifies the placement already at the
            // depth: it keeps that placement's identity, name and birth. Move
            // WITH a character ID (PlaceFlagMove + PlaceFlagHasCharacter,
            // swf-spec-19.txt:982-983 "the character at the specified Depth is
            // removed, and a new character ... is placed") removes it and places
            // a FRESH character: the reference's replace_with instantiates the
            // new character, so the tag's own Name is the only name and the
            // birth restarts. Inheriting the old placement's fields here hands
            // leo56's holo a phantom named child (id 185 answering `.a` at
            // depth 5 instead of the authored 131 at depth 15).
            // Move without a character ID modifies the placement already at the
            // depth: it keeps that placement's identity, name and birth. Move
            // WITH a character ID is PlaceObjectAction::Replace, which the
            // reference reads as three optional fields applied to whatever
            // stands at the depth: `swf/src/read.rs:1929-1938` classifies the
            // tag from the Move and HasCharacter bits, `movie_clip.rs:4530-4536`
            // applies Replace ONLY when `child_by_depth(depth)` answers (a
            // Replace at an empty depth applies nothing, so SnakeMania's and
            // leo56's Move + character tags cannot invent an instance), and
            // `apply_place_object` (display_object.rs:2554-2573) assigns the
            // matrix, color transform and ratio only when the tag carried them
            // while never touching name, clip depth or clip actions
            // ("Purposely omitted properties", :2598-2601). SnakeMania's pause
            // overlay is that tag verbatim: `PlaceObject2 (chid: 117, dpt: 3)`
            // with the 5-byte payload `03 03 00 75 00` after the 'pause' FrameLabel
            // of its per-player clips, no matrix and no name, so the reference
            // keeps the standing depth-3 child's transform and name and NSR
            // must not draw the glyph at the clip origin.
            const bool modifyOnly = move && !(flags & 2);
            const bool replace = move && (flags & 2);
            if (replace && !standing.contains(depth))
                continue;
            Placement p = (modifyOnly ? frame.value(depth)
                                      : (replace ? standing.value(depth) : Placement{}));
            // A modify-only tag keeps the placement's identity and therefore its authored
            // slot. A new character is a new instantiation and takes the next tag slot,
            // which is the order the reference's player-wide `instanceN` counter spends
            // when it walks this frame's PlaceObject tags.
            // A modify-only tag keeps the placement's identity and therefore its authored
            // slot, and a Replace keeps it too: the reference re-applies the tag to the
            // child that already stands at the depth instead of instantiating one, so it
            // spends no `instanceN` slot and the standing child keeps its authored name
            // even when the Replace tag carries a Name of its own.
            if (!modifyOnly && !replace)
                p.authoredOrder = ++authoredOrderCounter;
            p.frameTagOrder = framePlacementTagOrder;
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
                p.alphaAdd = transform.alphaAdd;
            }
            if (flags & 16) {
                p.morphRatio = std::clamp(t.u16() / 65535., 0., 1.);
                if (p.morphRatio.value_or(0.) > 0 && !placeholders.contains(p.id))
                    warning("Morph-shape placement references an undecoded morph asset");
            }
            if (flags & 32) {
                const auto name = t.cstring();
                // Name is set on the initial placement only
                // (core/src/display_object.rs:2598-2601 lists it among the
                // properties `apply_place_object` purposely omits), so a Replace
                // consumes the string without re-naming the standing child.
                if (!replace)
                    p.instanceName = name;
            }
            if (flags & 64) {
                p.clipDepth = t.u16();
                p.clipDepthFlag = true;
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
            frame[depth] = p;
            standing[depth] = p;
            continue;
        }
        if (code == 5) {
            t.u16();
            const auto depth = t.u16();
            frame.remove(depth);
            standing.remove(depth);
            timeline.removedDepths[uint64_t(timeline.frames.size())].insert(depth);
            continue;
        }
        if (code == 28) {
            const auto depth = t.u16();
            frame.remove(depth);
            standing.remove(depth);
            timeline.removedDepths[uint64_t(timeline.frames.size())].insert(depth);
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
                if (error.contains("Unterminated string") && swf.body.size() < kDegradedRecoveryBytes)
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
            if (id == 106 && NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE_RABBIT")) {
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
                if (NSR_TRACE_ENABLED("NSR_TRACE_SHAPE")) {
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
            // Retain frame locations and block boundaries so timeline stream
            // playback can restart after a reference-style buffer underrun.
            if (streamSound) {
                if (!streamSound->firstStreamBlockFrame)
                    streamSound->firstStreamBlockFrame = timeline.frames.size();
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
                    block.frame = timeline.frames.size();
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
                    Sound::StreamBlock block;
                    block.frame = timeline.frames.size();
                    block.data = t.data;
                    streamSound->streamBlocks.push_back(std::move(block));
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
                        MorphGradientStyle gradient;
                        gradient.kind = fillType == 0x10 ? 1 : fillType == 0x12 ? 2 : 3;
                        gradient.startMatrix = t.matrix();
                        gradient.endMatrix = t.matrix();
                        const auto flags = t.u8();
                        gradient.spread = flags >> 6;
                        gradient.interpolation = (flags >> 4) & 3;
                        const auto gradientCount = flags & 15;
                        QColor firstStart, firstEnd;
                        for (uint8_t stop = 0; stop < gradientCount; ++stop) {
                            const auto startRatio = t.u8();
                            const auto a = color(t, true);
                            const auto endRatio = t.u8();
                            const auto b = color(t, true);
                            gradient.startStops.push_back({startRatio, a});
                            gradient.endStops.push_back({endRatio, b});
                            if (!stop) {
                                firstStart = a;
                                firstEnd = b;
                            }
                        }
                        if (fillType == 0x13) {
                            gradient.startFocal = int16_t(t.u16()) / 256.;
                            gradient.endFocal = int16_t(t.u16()) / 256.;
                        }
                        morphGradientPalettes[id].insert(fillIndex, gradient);
                        if (gradientCount && !fillIndex)
                            morphFillColors.insert(id, {firstStart, firstEnd});
                        startPalette.push_back(firstStart.isValid() ? firstStart : QColor(120, 80, 180, 180));
                        endPalette.push_back(firstEnd.isValid() ? firstEnd : QColor(120, 80, 180, 180));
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
                QVector<MorphEdgeRecord> startRecordEdges;
                bool startTerminated = false;
                auto startEdges = parseMorphEdges(startReader, &startStyles, code == 84 ? 2 : 1,
                                                  &startContours, false, &startTerminated,
                                                  false, false, &startRecordEdges);
                if (startEdges.size() < 3 || !startTerminated)
                    startEdges = recoverMorphEdges(startData, 0, &startStyles,
                                                   code == 84 ? 2 : 1);
                if (endPos < t.data.size()) {
                    Reader endReader(t.data.mid(endPos));
                    QVector<uint32_t> endStyles;
                    QVector<MorphContour> endContours;
                    QVector<MorphEdgeRecord> endRecordEdges;
                    bool endTerminated = false;
                    // An unstyled EndEdges stream pairs against the StartEdges
                    // contours, and the reference stores those contours in the
                    // stream's own winding: fill styles are stored reversed
                    // while line styles keep the stream's order, so a morph
                    // whose StartEdges only select a line style (SnakeMania's
                    // eye) must be captured forward to keep the pair aligned.
                    bool startHasFillStyle = false;
                    bool startHasLineStyle = false;
                    for (const auto &contour : startContours) {
                        if (contour.strokeOnly)
                            startHasLineStyle = true;
                        else
                            startHasFillStyle = true;
                    }
                    auto endEdges = parseMorphEdges(endReader, &endStyles, code == 84 ? 2 : 1,
                                                    &endContours, true, &endTerminated,
                                                    startHasLineStyle && !startHasFillStyle,
                                                    startHasLineStyle && startHasFillStyle,
                                                    &endRecordEdges);
                    if (endEdges.size() < 3 || !endTerminated)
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
                        const bool startStreamFullyPaired =
                            startEdges.size() <= endEdges.size();
                        // Matching contour record counts retain the existing
                        // contour-level curve/style pairing (including authored
                        // EndEdges moves). When either the total or per-contour
                        // edge counts differ, Ruffle pairs the two shape-record
                        // iterators in lockstep and stops at the shorter stream.
                        const bool recordOrderAvailable =
                            startTerminated && endTerminated &&
                            (startRecordEdges.size() != endRecordEdges.size() ||
                             !sameMorphContourRecordCounts(startContours, endContours));
                        const auto endMoveOffsets = morphEndMoveOffsets(
                            startRecordEdges, endRecordEdges);
                        QVector<MorphPath> paths;
                        paths.reserve(startContours.size());
                        // The reference interpolates records, while the NSR
                        // contour decoder can emit an adjacent fill contour
                        // and stroke-only contour for the same outline. Pair
                        // those two streams independently so the stroke does
                        // not consume the next fill contour's EndEdges path.
                        QVector<const MorphContour *> endFillContours;
                        QVector<const MorphContour *> endStrokeContours;
                        for (const auto &contour : endContours) {
                            if (contour.strokeOnly)
                                endStrokeContours.push_back(&contour);
                            else
                                endFillContours.push_back(&contour);
                        }
                        qsizetype fillContour = 0;
                        qsizetype strokeContour = 0;
                        for (const auto &startPath : startContours) {
                            const auto &endCandidates = startPath.strokeOnly
                                                            ? endStrokeContours
                                                            : endFillContours;
                            const auto endIndex = startPath.strokeOnly
                                                      ? strokeContour++
                                                      : fillContour++;
                            const MorphContour *endPathPtr =
                                endIndex < endCandidates.size()
                                    ? endCandidates[endIndex]
                                    : nullptr;
                            // Authored EndEdges can carry their own style changes. When
                            // that stream has no matching contour kind, preserve the
                            // existing cross-style pairing used for line-to-fill morphs.
                            if (!endPathPtr && endIndex < endContours.size())
                                endPathPtr = &endContours[endIndex];
                            const bool hasEndContour = endPathPtr != nullptr;
                            // If StartEdges is longer, unmatched stroke paths
                            // beyond the EndEdges prefix are not emitted by
                            // Ruffle. Unmatched fills are retained because
                            // fill/stroke contour counts are not one-to-one.
                            if (!recordOrderAvailable && !hasEndContour &&
                                !startStreamFullyPaired &&
                                startPath.strokeOnly)
                                continue;
                            const auto &endPath = hasEndContour ? *endPathPtr : startPath;
                            const auto minimumPoints = startPath.strokeOnly ? 2 : 3;
                            const auto endMinimumPoints = endPath.strokeOnly ? 2 : 3;
                            if (!recordOrderAvailable &&
                                (startPath.points.size() < minimumPoints ||
                                 endPath.points.size() < endMinimumPoints))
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
                            // Pairing follows the reference's edge-to-edge lerp:
                            // when both contours carry the same control/anchor
                            // structure, keep the control points so the
                            // renderer tessellates after the placement matrix.
                            // Otherwise flatten both and resample the dense
                            // polylines, the old approximation.
                            if (recordOrderAvailable) {
                                if (!pairMorphContourRecords(startPath, startRecordEdges,
                                                             endRecordEdges, endMoveOffsets,
                                                             path))
                                    continue;
                                if (path.start.isEmpty())
                                    continue;
                            } else if (pairMorphContourPaths(startPath, endPath, path)) {
                                // The contour parser can recover useful geometry
                                // from an otherwise malformed edge stream, but it
                                // no longer knows the global source-record indices.
                            } else {
                                path.start = resampleMorphPath(flattenMorphContour(
                                                                   startPath.points, startPath.curve),
                                                               pointCount, startClosed);
                                path.end = resampleMorphPath(flattenMorphContour(
                                                                 endPath.points, endPath.curve),
                                                             pointCount, endClosed);
                                path.startCurve.fill(0, path.start.size());
                                path.endCurve.fill(0, path.end.size());
                                path.moveTo.fill(0, path.start.size());
                                if (!path.moveTo.isEmpty())
                                    path.moveTo[0] = 1;
                            }
                            paths.push_back(std::move(path));
                        }
                        if (!paths.isEmpty())
                            morphPaths.insert(id, std::move(paths));
                        if (NSR_TRACE_ENABLED("NSR_TRACE_MORPH"))
                            Logger::global().scoped("movie.morph").debug(
                                "decoded id=" + std::to_string(id) +
                                " startRecords=" + std::to_string(startEdges.size()) +
                                " endRecords=" + std::to_string(endEdges.size()) +
                                " startShapeEdges=" + std::to_string(startRecordEdges.size()) +
                                " endShapeEdges=" + std::to_string(endRecordEdges.size()) +
                                " startContours=" + std::to_string(startContours.size()) +
                                " endContours=" + std::to_string(endContours.size()) +
                                " startContour=" +
                                    std::to_string(startContours.isEmpty()
                                                       ? 0
                                                       : startContours.first().points.size()) +
                                " endContour=" +
                                    std::to_string(endContours.isEmpty()
                                                       ? 0
                                                       : endContours.first().points.size()) +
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
                        if (NSR_TRACE_ENABLED("NSR_TRACE_MORPH")) {
                            const auto describeContours = [](const QVector<MorphContour> &items) {
                                std::string summary;
                                for (qsizetype index = 0; index < items.size(); ++index) {
                                    const auto &item = items[index];
                                    double left = 0, right = 0, top = 0, bottom = 0;
                                    if (!item.points.isEmpty()) {
                                        left = right = item.points.front().x();
                                        top = bottom = item.points.front().y();
                                        for (const auto &point : item.points) {
                                            left = std::min(left, point.x());
                                            right = std::max(right, point.x());
                                            top = std::min(top, point.y());
                                            bottom = std::max(bottom, point.y());
                                        }
                                    }
                                    if (!summary.empty())
                                        summary += ';';
                                    summary += std::to_string(index) + ":f" +
                                        std::to_string(item.fillStyle) + ":l" +
                                        std::to_string(item.lineStyle) + ":s" +
                                        std::to_string(item.strokeOnly) + ":n" +
                                        std::to_string(item.points.size()) + ":b" +
                                        std::to_string(left) + "," + std::to_string(top) +
                                        "," + std::to_string(right) + "," +
                                        std::to_string(bottom);
                                }
                                return summary;
                            };
                            Logger::global().scoped("movie.morph").debug(
                                "contours id=" + std::to_string(id) + " start=" +
                                describeContours(startContours) + " end=" +
                                describeContours(endContours));
                        }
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
            const auto name = decodeSwfText(t.take(nameLength), t.version);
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
                constexpr uint16_t wordWrap = 0x0040u;
                constexpr uint16_t hasText = 0x0080u;
                constexpr uint16_t useOutlines = 0x0100u;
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
                    editableTextInitialValues.insert(id, candidate);
                    if (NSR_TRACE_ENABLED("NSR_TRACE_TEXT"))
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
                editableTextWordWrap.insert(id, (editFlags & wordWrap) != 0);
                editableTextReadOnly.insert(id, (editFlags & readOnly) != 0);
                editableTextPassword.insert(id, (editFlags & password) != 0);
                editableTextUseOutlines.insert(id, (editFlags & useOutlines) != 0);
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
                if (NSR_TRACE_ENABLED("NSR_TRACE_BUTTON_SCAN")) {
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
                    if (code == 7) {
                        try {
                            records = decodeActionRecords(buttonActions.value(id), swf.version);
                        } catch (...) {
                        }
                    }
                    if (!records.isEmpty())
                        buttonActionRecords.insert(id, records);
                    else if (!conditioned.isEmpty())
                        buttonActionRecords.insert(id, conditioned.front().records);
                    // DefineButton (tag 7) stores a legacy unconditioned action
                    // block after its button records. DefineButton2 (tag 34)
                    // stores only BUTTONCONDACTION records; recovering an
                    // action suffix from its button-record bytes can turn the
                    // Up|Over|Down|Hit flag 0x0F into a standalone Less opcode.
                    // A missing/invalid Button2 action list therefore has no
                    // handlers instead of an unconditional release fallback.
                    if (conditioned.isEmpty() && code == 7)
                        conditioned.push_back({4u, -1, 0, records});
                    buttonActionSets.insert(id, std::move(conditioned));
                } catch (const std::exception &e) {
                    warning(QString("Button action decode failed: %1").arg(e.what()));
                }
                // Button records and action conditions are now retained and
                // dispatched by AvmSession. Keep the capability warning only for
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
            const auto name = decodeSwfText(t.take(nameLength), t.version);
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
            const auto codeWidth = wideCodes ? 2 : 1;
            const auto layoutPos = codePos + qsizetype(glyphCount) * codeWidth;
            if ((flags & 0x80) && layoutPos >= shapeBase && layoutPos <= t.data.size()) {
                try {
                    Reader layoutReader(t.data.mid(layoutPos));
                    fontGlyphAscents.insert(id, layoutReader.u16());
                    layoutReader.u16(); // FontDescent
                    layoutReader.u16(); // FontLeading
                    QVector<int> advances;
                    advances.reserve(glyphCount);
                    for (uint16_t i = 0; i < glyphCount; ++i)
                        advances.push_back(int16_t(layoutReader.u16()));
                    fontGlyphAdvances.insert(id, std::move(advances));
                } catch (const std::exception &e) {
                    warning(QString("Font %1 layout decode failed: %2").arg(id).arg(e.what()));
                }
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
        } catch (const std::exception &e) {
            const auto message = QString("Tag %1 decode failed: %2").arg(code).arg(e.what());
            // Optional embedded font data is not required to execute a movie's
            // timelines or AVM1 actions. Keep a malformed font diagnostic, but
            // do not let it suppress otherwise valid startup frame scripts.
            if (code == 48 || code == 75) {
                if (!warnings.contains(message) && warnings.size() < 150)
                    warnings << message;
            } else {
                warning(message);
            }
            Logger::global().scoped("movie.tags").warn(
                "tag " + std::to_string(code) + " decode failed: " + e.what());
            continue;
        }
    }
    if (!branchDomainRefusal.isEmpty())
        fail(branchDomainRefusal);
    if (!end) {
        // A DefineSprite has its own bounded payload. Complete ShowFrames
        // remain usable even when there is no explicit End before that
        // boundary. Never consume tags from the enclosing timeline here.
        warning(recursion ? "Sprite body ended without an End tag"
                          : "SWF body ended without an End tag");
    }
    if (streamSound) {
        const auto appendStreamSegment = [&](Sound segment) {
            if (streamSounds.size() > std::numeric_limits<uint16_t>::max())
                fail("Too many streamed audio segments");
            const auto streamId = uint16_t(streamSounds.size());
            timeline.streamSoundIndices.push_back(streamId);
            streamSounds.push_back(std::move(segment));
            const auto &stored = streamSounds.back();
            for (const auto &block : stored.streamBlocks) {
                auto &frameStreams = timeline.streamBlockSoundIndices[block.frame];
                if (!frameStreams.contains(streamId))
                    frameStreams.push_back(streamId);
            }
            assets.push_back({0, "SoundStream",
                              QString("%1 · %2 bytes · frame %3")
                                  .arg(stored.format).arg(stored.data.size())
                                  .arg(stored.firstStreamBlockFrame
                                           ? *stored.firstStreamBlockFrame + 1 : 0)});
        };

        if (streamSound->streamBlocks.isEmpty()) {
            appendStreamSegment(std::move(*streamSound));
        } else {
            const auto isMp3 = streamSound->format == "MP3";
            bool active = false;
            int64_t mp3SamplesBuffered = 0;
            uint64_t previousBlockFrame = 0;
            qsizetype blockIndex = 0;
            Sound segment = *streamSound;
            segment.data.clear();
            segment.streamBlocks.clear();

            const auto finishSegment = [&] {
                if (active && !segment.streamBlocks.isEmpty()) {
                    appendStreamSegment(std::move(segment));
                }
                active = false;
                segment = *streamSound;
                segment.data.clear();
                segment.streamBlocks.clear();
            };

            while (blockIndex < streamSound->streamBlocks.size()) {
                const auto frame = streamSound->streamBlocks[blockIndex].frame;
                if (active && frame > previousBlockFrame + 1) {
                    for (auto missingFrame = previousBlockFrame + 1;
                         missingFrame < frame && active; ++missingFrame) {
                        if (!isMp3) {
                            finishSegment();
                            break;
                        }
                        mp3SamplesBuffered -= streamSound->streamSampleCount;
                        if (mp3SamplesBuffered <= -int64_t(streamSound->streamSampleCount))
                            finishSegment();
                    }
                }

                if (!active) {
                    active = true;
                    mp3SamplesBuffered = 0;
                    segment.firstStreamBlockFrame = frame;
                }

                while (blockIndex < streamSound->streamBlocks.size() &&
                       streamSound->streamBlocks[blockIndex].frame == frame) {
                    const auto &block = streamSound->streamBlocks[blockIndex++];
                    segment.streamBlocks.push_back(block);
                    segment.data.append(block.data);
                    if (isMp3)
                        mp3SamplesBuffered += block.sampleCount;
                    segment.samples = block.sampleCount;
                }

                if (isMp3)
                    mp3SamplesBuffered -= streamSound->streamSampleCount;
                previousBlockFrame = frame;
            }
            for (auto missingFrame = previousBlockFrame + 1;
                 missingFrame < timeline.frames.size() && active; ++missingFrame) {
                if (!isMp3) {
                    finishSegment();
                    break;
                }
                mp3SamplesBuffered -= streamSound->streamSampleCount;
                if (mp3SamplesBuffered <= -int64_t(streamSound->streamSampleCount))
                    finishSegment();
            }
            if (active)
                finishSegment();
        }
    }
    return timeline;
}

/** @return The catalog name an AVM1 opcode carries in the version's schema. */
static QString dumpActionName(uint8_t opcode, uint8_t swfVersion) {
    const auto schema = Avm1ActionSchema::forSwfVersion(swfVersion ? swfVersion : uint8_t(1));
    const auto &definition = schema->actions[opcode];
    return definition.defined ? definition.name : QStringLiteral("?");
}

/**
 * Render one decoded AVM1 action record as a single dump line: byte offset,
 * opcode, catalog name, payload hex and any NUL-terminated printable strings
 * the payload carries, which is what makes authored instance names and literal
 * operands readable.
 * @param record The decoded record.
 * @param swfVersion The authoring SWF version, which selects the opcode table.
 * @return The rendered line.
 */
static QString dumpActionRecord(const ActionRecord &record, uint8_t swfVersion) {
    QString hex;
    const auto shown = qMin(record.payload.size(), qsizetype(96));
    for (qsizetype i = 0; i < shown; ++i)
        hex += QString(" %1").arg(uint8_t(record.payload[i]), 2, 16, QLatin1Char('0'));
    if (record.payload.size() > shown)
        hex += " ...";
    // NUL-terminated printable runs are the record's strings: instance names,
    // variable names and literal operands.
    QStringList strings;
    for (qsizetype i = 0; i < record.payload.size();) {
        qsizetype end = i;
        while (end < record.payload.size() && record.payload[end] != 0 &&
               record.payload[end] >= 0x20 && record.payload[end] <= 0x7e)
            ++end;
        if (end > i && (end == record.payload.size() || record.payload[end] == 0))
            strings << QString::fromLatin1(record.payload.constData() + i, int(end - i));
        i = end + 1;
    }
    return QString("  offset=%1 opcode=0x%2 %3 length=%4 payload=%5 strings=%6")
        .arg(record.offset)
        .arg(record.opcode, 2, 16, QLatin1Char('0'))
        .arg(dumpActionName(record.opcode, swfVersion))
        .arg(record.payload.size())
        .arg(hex)
        .arg(strings.join("|"));
}

/**
 * Serialize the whole decoded structure of a loaded movie: header fields, the
 * asset inventory, then every timeline (the root and each DefineSprite) with
 * its frames' placements and the AVM1 action blocks attached to those frames,
 * plus each character's clip actions. The dump is the debug-tool counterpart
 * of the tag walk and describes the file format only, so it stays useful for
 * any authored movie.
 * @return The dump text.
 */
QString Movie::structureDump() const {
    QString out;
    const auto line = [&out](const QString &text) { out += text; out += '\n'; };
    line("NativeSwfRunner SWF structure dump");
    line("path=" + path);
    line(QString("header version=%1 frames=%2 fps=%3 width=%4 height=%5 bodyBytes=%6")
             .arg(swf.version)
             .arg(swf.frames)
             .arg(swf.fps)
             .arg(swf.width)
             .arg(swf.height)
             .arg(swf.body.size()));
    line(QString("assets shapes=%1 images=%2 sprites=%3 sounds=%4 streams=%5 texts=%6 "
                 "buttons=%7 clips=%8 abcBlocks=%9 placeholders=%10")
             .arg(shapes.size())
             .arg(images.size())
             .arg(sprites.size())
             .arg(sounds.size())
             .arg(streamSounds.size())
             .arg(staticTexts.size())
             .arg(buttonRecords.size())
             .arg(clipActionSets.size())
             .arg(abc.size())
             .arg(placeholders.size()));
    line(QString("documentClass=%1 actionScript3=%2 rootFrameLabels=%3")
             .arg(documentClass)
             .arg(actionScript3 ? "yes" : "no")
             .arg(frameLabels.size()));

    const auto dumpTimeline = [&line, &out, this](const Timeline &value, const QString &name) {
        line("timeline " + name + " frames=" + QString::number(int(value.frames.size())) +
             " scripts=" + QString::number(int(value.frameScripts.size())) +
             " labels=" + QString::number(int(value.labels.size())));
        for (size_t f = 0; f < value.frames.size(); ++f) {
            const auto &frame = value.frames[f];
            for (auto it = frame.cbegin(); it != frame.cend(); ++it) {
                const auto &p = it.value();
                line(QString("  %1 frame=%2 depth=%3 char=%4 name=%5 class=%6 alpha=%7 visible=%8 "
                             "clipDepth=%9 clipDepthFlag=%10 morphRatio=%11 birth=%12 order=%13 "
                             "clipActions=%14 matrix=%15,%16,%17,%18,%19,%20 mul=%21,%22,%23 add=%24,%25,%26 alphaAdd=%27")
                         .arg(name)
                         .arg(f)
                         .arg(it.key())
                         .arg(p.id)
                         .arg(p.instanceName)
                         .arg(p.className)
                         .arg(p.alpha)
                         .arg(p.visible ? "yes" : "no")
                         .arg(p.clipDepth)
                         .arg(p.clipDepthFlag ? "yes" : "no")
                         .arg(p.morphRatio.has_value() ? QString::number(*p.morphRatio) : QStringLiteral("-"))
                         .arg(p.birth)
                         .arg(p.authoredOrder)
                         .arg(p.clipActions.size())
                         .arg(p.matrix.m11())
                         .arg(p.matrix.m12())
                         .arg(p.matrix.m21())
                         .arg(p.matrix.m22())
                         .arg(p.matrix.m31())
                         .arg(p.matrix.m32())
                         .arg(double(p.colorMul.x()))
                         .arg(double(p.colorMul.y()))
                         .arg(double(p.colorMul.z()))
                         .arg(double(p.colorAdd.x()))
                         .arg(double(p.colorAdd.y()))
                         .arg(double(p.colorAdd.z()))
                         .arg(p.alphaAdd));
            }
        }
        for (auto it = value.frameScripts.cbegin(); it != value.frameScripts.cend(); ++it) {
            line(QString("  %1 frame=%2 actionBlocks=%3").arg(name).arg(it.key()).arg(it->size()));
            for (const auto &bytes : *it) {
                line(QString("  %1 frame=%2 actionBlock bytes=%3").arg(name).arg(it.key()).arg(bytes.size()));
                QVector<ActionRecord> records;
                try {
                    records = Movie::decodeActionRecords(bytes, swf.version);
                } catch (const std::exception &e) {
                    line(QString("  action block decode failed: %1").arg(e.what()));
                    continue;
                }
                for (const auto &record : records)
                    line(dumpActionRecord(record, swf.version));
            }
        }
    };
    dumpTimeline(timeline, QStringLiteral("root"));
    for (auto it = sprites.cbegin(); it != sprites.cend(); ++it)
        dumpTimeline(it.value(), QStringLiteral("s%1").arg(it.key()));
    for (auto it = clipActionSets.cbegin(); it != clipActionSets.cend(); ++it) {
        line(QString("clipActions character=%1 sets=%2").arg(it.key()).arg(it->size()));
        for (const auto &set : *it) {
            line(QString("  events=0x%1 keyCode=%2 records=%3")
                     .arg(set.eventFlags, 8, 16, QLatin1Char('0'))
                     .arg(set.keyCode)
                     .arg(set.records.size()));
            for (const auto &record : set.records)
                line(dumpActionRecord(record, swf.version));
        }
    }
    // Button states and conditioned action streams: the only place AVM1 sees
    // on(press)/on(release) and keyPress handlers, which carry a keyCode.
    QSet<uint16_t> dumpedButtons;
    for (auto it = buttonActionSets.cbegin(); it != buttonActionSets.cend(); ++it)
        dumpedButtons.insert(it.key());
    for (auto it = buttonRecords.cbegin(); it != buttonRecords.cend(); ++it)
        dumpedButtons.insert(it.key());
    for (const auto id: dumpedButtons) {
        const auto states = buttonRecords.value(id);
        const auto sets = buttonActionSets.value(id);
        line(QString("button character=%1 states=%2 sets=%3")
                 .arg(id)
                 .arg(states.size())
                 .arg(sets.size()));
        for (const auto &state : states)
            line(QString("  state flags=0x%1 char=%2 depth=%3 matrix=%4,%5,%6,%7,%8,%9")
                     .arg(state.stateFlags, 2, 16, QLatin1Char('0'))
                     .arg(state.characterId)
                     .arg(state.depth)
                     .arg(state.matrix.m11())
                     .arg(state.matrix.m12())
                     .arg(state.matrix.m21())
                     .arg(state.matrix.m22())
                     .arg(state.matrix.m31())
                     .arg(state.matrix.m32()));
        for (const auto &set : sets) {
            line(QString("  events=0x%1 keyCode=%2 condition=0x%3 records=%4")
                     .arg(set.eventFlags, 8, 16, QLatin1Char('0'))
                     .arg(set.keyCode)
                     .arg(set.conditionFlags, 4, 16, QLatin1Char('0'))
                     .arg(set.records.size()));
            for (const auto &record : set.records)
                line(dumpActionRecord(record, swf.version));
        }
    }
    return out;
}
} // namespace nsr
