/**
 * SWF shape grammar: fill and shape decoding, morph edge contours and ratio
 * resampling, and the edge/glyph path connectors split out of the tag stream
 * decoder. The tag decoder drives these through movie_decode.h, which keeps the
 * shared helpers and their types in one place while movie.h stays the public
 * contract.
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
#include <cstring>
#include <deque>
#include <functional>
#include <limits>
#include "movie_decode.h"

namespace nsr {
/** Skip a shape style set embedded in a StateNewStyles morph edge record. */
uint32_t skipMorphEdgeStyles(Reader &r, int version) {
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


/** Decode morph edge records into flattened endpoints for ratio interpolation. */
QVector<QPointF> parseMorphEdges(Reader &r, QVector<uint32_t> *styles,
                                        int version,
                                        QVector<MorphContour> *contours,
                                        bool captureUnstyled,
                                        bool *terminated,
                                        bool unstyledForward,
                                        bool captureUnstyledStrokes,
                                        QVector<MorphEdgeRecord> *edgeRecords) {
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
    uint32_t edgeRecordIndex = 0;
    bool moveToBefore = false;
    bool contourBreak = true;
    QHash<uint32_t, int> activeContours;
    const auto addContourPoints = [&](uint32_t style, const QVector<QPointF> &edge,
                                      const QVector<uint8_t> &flags,
                                      bool strokeOnly,
                                      uint32_t recordIndex,
                                      bool reversed) {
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
                                 {edge.front()},
                                 {flags.front()},
                                 {}});
            index = contours->size() - 1;
            activeContours.insert(contourKey, index);
        }
        auto &path = (*contours)[index].points;
        auto &pathFlags = (*contours)[index].curve;
        auto &segments = (*contours)[index].segments;
        if (path.back() == edge.front()) {
            for (qsizetype i = 1; i < edge.size(); ++i) {
                path.push_back(edge[i]);
                pathFlags.push_back(flags[i]);
            }
            segments.push_back({recordIndex, reversed});
            return;
        }
        if (path.front() == edge.back()) {
            for (qsizetype i = edge.size() - 2; i >= 0; --i) {
                path.prepend(edge[i]);
                pathFlags.prepend(flags[i]);
            }
            // Prepending changes the segment's position in the contour, not
            // its direction: the edge is already ordered for traversal,
            // including any fill0 reversal.
            segments.prepend({recordIndex, reversed});
            return;
        }
        // The next edge can begin a separate contour for the same fill.
        contours->push_back({strokeOnly ? 0u : style,
                             strokeOnly ? style : 0u,
                             strokeOnly,
                             edge,
                             flags,
                             {{recordIndex, reversed}}});
        activeContours.insert(contourKey, contours->size() - 1);
    };
    while (r.remaining() > 0) {
        if (++records > 1000000)
            fail("Too many morph edge records");
        if (!r.ub(1)) {
            const auto flags = r.ub(5);
            if (!flags) {
                if (terminated)
                    *terminated = true;
                break;
            }
            if (flags & 1) {
                const auto n = r.ub(5);
                point = {double(r.sb(n)), double(r.sb(n))};
                points.push_back(point);
                moveToBefore = true;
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
            const auto recordIndex = edgeRecordIndex++;
            if (edgeRecords)
                edgeRecords->push_back({start, {}, point, false, moveToBefore});
            moveToBefore = false;
            const QVector<QPointF> edge{start, point};
            points.push_back(point);
            if (edgeStyles)
                edgeStyles->push_back(fill1 ? fill1 : fill0);
            if (fill0)
                addContourPoints(fill0, {edge.back(), edge.front()}, {0, 0}, false,
                                 recordIndex, true);
            if (fill1)
                addContourPoints(fill1, edge, {0, 0}, false, recordIndex, false);
            if (lineStyle)
                addContourPoints(lineStyle, edge, {0, 0}, true, recordIndex, false);
            if (!fill0 && !fill1 && !lineStyle && captureUnstyled) {
                // EndEdges carry no style bits, but they interpolate point-by-
                // point against the StartEdges edges; the reference keeps that
                // pairing in one orientation, and a single-fill StartEdges
                // stream uses fill0, whose contours are stored reversed. A
                // stroke-only StartEdges stream stores its contour forward and
                // stays a LINE style, so `unstyledForward` mirrors that
                // orientation and style kind.
                addContourPoints(1, unstyledForward
                                     ? edge
                                     : QVector<QPointF>{edge.back(), edge.front()},
                                 {0, 0}, unstyledForward, recordIndex,
                                 !unstyledForward);
                if (captureUnstyledStrokes)
                    addContourPoints(1, edge, {0, 0}, true, recordIndex, false);
            }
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
        // Keep the curve's control point unflattened in the contour: the
        // reference lerps CurvedEdge control points and the rasterizer
        // tessellates the result after the placement matrix, so subdividing
        // here (in authored twip space) would bow-tie scaled placements.
        // The flattened stream still evaluates the quadratic so the decoded
        // edge surface keeps its per-segment style records.
        point = end;
        const auto recordIndex = edgeRecordIndex++;
        if (edgeRecords)
            edgeRecords->push_back({start, control, end, true, moveToBefore});
        moveToBefore = false;
        const auto span = qMax(qMax(qAbs(end.x() - start.x()), qAbs(control.x() - start.x())),
                               qMax(qAbs(end.y() - start.y()), qAbs(control.y() - start.y())));
        const int curveSegments = qBound(8, int(std::ceil(span / 10.)), 128);
        for (int segment = 1; segment <= curveSegments; ++segment) {
            const auto t = double(segment) / curveSegments;
            const auto inverse = 1. - t;
            const QPointF onCurve = inverse * inverse * start + 2. * inverse * t * control + t * t * end;
            points.push_back(onCurve);
            if (edgeStyles)
                edgeStyles->push_back(fill1 ? fill1 : fill0);
        }
        const QVector<QPointF> edge{start, control, end};
        if (fill0) {
            auto reversed = edge;
            std::reverse(reversed.begin(), reversed.end());
            addContourPoints(fill0, reversed, {0, 1, 0}, false, recordIndex, true);
        }
        if (fill1)
            addContourPoints(fill1, edge, {0, 1, 0}, false, recordIndex, false);
        if (lineStyle)
            addContourPoints(lineStyle, edge, {0, 1, 0}, true, recordIndex, false);
        if (!fill0 && !fill1 && !lineStyle && captureUnstyled) {
            auto unstyled = edge;
            if (!unstyledForward)
                std::reverse(unstyled.begin(), unstyled.end());
            addContourPoints(1, unstyled, {0, 1, 0}, unstyledForward,
                             recordIndex, !unstyledForward);
            if (captureUnstyledStrokes)
                addContourPoints(1, edge, {0, 1, 0}, true, recordIndex, false);
        }
        contourBreak = false;
    }
    r.align();
    return points;
}
QVector<uint32_t> resampleMorphStyles(const QVector<uint32_t> &styles, int count) {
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
QVector<QPointF> recoverMorphEdges(const QByteArray &data, qsizetype start,
                                          QVector<uint32_t> *styles, int version) {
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
/** Evaluate a control-flagged morph contour into a dense polyline: each
 * control point is replaced by quadratic samples, matching the pen path. */
QVector<QPointF> flattenMorphContour(const QVector<QPointF> &points,
                                     const QVector<uint8_t> &curve) {
    QVector<QPointF> result;
    if (points.isEmpty())
        return result;
    result.reserve(points.size());
    auto emit = [&result](const QPointF &p) { result.push_back(p); };
    emit(points.front());
    QPointF pendingControl;
    bool hasControl = false;
    for (qsizetype i = 1; i < points.size(); ++i) {
        if (i < curve.size() && curve[i]) {
            pendingControl = points[i];
            hasControl = true;
            continue;
        }
        if (hasControl) {
            const auto start = result.back();
            const auto end = points[i];
            const auto span = qMax(qMax(qAbs(end.x() - start.x()), qAbs(pendingControl.x() - start.x())),
                                   qMax(qAbs(end.y() - start.y()), qAbs(pendingControl.y() - start.y())));
            const int segments = qBound(8, int(std::ceil(span / 10.)), 128);
            for (int segment = 1; segment <= segments; ++segment) {
                const auto t = double(segment) / segments;
                const auto inverse = 1. - t;
                emit(inverse * inverse * start + 2. * inverse * t * pendingControl + t * t * end);
            }
            hasControl = false;
        } else {
            emit(points[i]);
        }
    }
    return result;
}
/**
 * Memoized wrapper over the pure edge-to-point resample below. AVM1 morph definitions are re-parsed every
 * time a level clip is re-instantiated (`AvmSession::loadAvm1Level` unloads and reloads the level on each host
 * frame that aims a `GetURL` at its `_levelN`), and rabbitkiller's `maske.swf` expands one morph to 4,753
 * points, so parsing dominated the frame cost: gdb sample stacks (debug-tmp/stacks.txt) put this call inside
 * `Movie::parseTags` under `AvmSession::loadAvm1Level` on most samples, and `--benchmark rabbitkiller.swf 200`
 * reported `advance_ms=9941.74 render_ms=1789.76` before this cache. A hit compares the stored input points
 * exactly, so it returns bit-identical output and the drawn surface cannot change.
 */
static QVector<QPointF> resampleMorphPathUncached(const QVector<QPointF> &path, int count, bool closed);

QVector<QPointF> resampleMorphPath(const QVector<QPointF> &path, int count, bool closed) {
    static constexpr int kMaxMorphResamplePoints = 4 << 20;
    static QHash<quint64, QPair<QVector<QPointF>, QVector<QPointF>>> morphResampleCache;
    static std::deque<quint64> morphResampleOrder;
    static int morphResamplePoints = 0;
    quint64 hash = 0xcbf29ce484222325ULL;
    const auto mixValue = [&hash](quint64 value) {
        hash ^= value + 0x9e3779b97f4a7c15ULL;
        hash = ((hash << 27) | (hash >> 37)) * 0x94d049bb133111ebULL;
    };
    mixValue((quint64(count) << 1) | (closed ? 1 : 0));
    mixValue(quint64(path.size()));
    for (const auto &point : path) {
        const auto x = point.x();
        const auto y = point.y();
        quint64 xBits = 0;
        quint64 yBits = 0;
        std::memcpy(&xBits, &x, sizeof(double));
        std::memcpy(&yBits, &y, sizeof(double));
        mixValue(xBits);
        mixValue(yBits);
    }
    if (const auto hit = morphResampleCache.constFind(hash);
        hit != morphResampleCache.cend() && hit->first == path)
        return hit->second;
    const auto result = resampleMorphPathUncached(path, count, closed);
    // Keep only the expansions worth caching, and evict oldest first against a point budget so a
    // long level reload does not thrash the cache (clearing wholesale re-parsed every frame).
    if (result.size() >= 128) {
        morphResamplePoints += result.size() + path.size();
        morphResampleCache.insert(hash, QPair<QVector<QPointF>, QVector<QPointF>>(path, result));
        morphResampleOrder.push_back(hash);
        while (morphResamplePoints > kMaxMorphResamplePoints && !morphResampleOrder.empty()) {
            const auto evict = morphResampleCache.take(morphResampleOrder.front());
            morphResamplePoints -= evict.second.size() + evict.first.size();
            morphResampleOrder.pop_front();
        }
    }
    return result;
}
static QVector<QPointF> resampleMorphPathUncached(const QVector<QPointF> &path, int count, bool closed) {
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
QColor color(Reader &r, bool alpha) {
    auto red = r.u8(), green = r.u8(), blue = r.u8();
    return {red, green, blue, alpha ? r.u8() : 255};
}
QByteArray inflateBytes(const QByteArray &data, size_t size) {
    auto b = flashlite::inflateZlib(
        std::span(reinterpret_cast<const uint8_t *>(data.constData()), size_t(data.size())), size);
    return QByteArray(reinterpret_cast<const char *>(b.data()), b.size());
}
Cxform cxform(Reader &r, bool alpha) {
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
                result.alphaAdd = r.sb(n);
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
        f.styleMatrix = m;
        f.style = 4;
        // The reference reads the two low bits of the fill type inverted and gates smoothing
        // on the FILE version, not the shape version (`swf/src/read.rs:1629-1635`), so the
        // debug surface answers the same pair.
        f.smoothed = swf.version >= 8 && (type & 0b10) == 0;
        f.repeating = (type & 0b01) == 0;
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
            f.stops << GradientStop{ratio, c};
        }
        double focal = type == 0x13 ? int16_t(r.u16()) / 256. : 0;
        f.styleMatrix = matrix;
        f.style = type == 0x10 ? 1 : type == 0x12 ? 2 : 3;
        f.spread = flags >> 6;
        f.interpolation = (flags >> 4) & 3;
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

QPainterPath connectEdgeSegments(std::vector<std::vector<Edge>> segments) {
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

QPainterPath connectEdges(std::vector<Edge> edges) {
    std::vector<std::vector<Edge>> segments;
    segments.reserve(edges.size());
    for (auto &edge : edges)
        segments.push_back({std::move(edge)});
    return connectEdgeSegments(std::move(segments));
}
QPainterPath connectGlyphSegments(std::vector<std::vector<Edge>> segments) {
    auto path = connectEdgeSegments(std::move(segments));
    // Glyph fill contours use the nonzero rule even though ordinary shapes use
    // the even-odd fallback in connectEdgeSegments.
    path.setFillRule(Qt::WindingFill);
    return path;
}
QPainterPath parseGlyphPath(Reader &r) {
    const auto fillBits = r.ub(4);
    const auto lineBits = r.ub(4);
    QMap<uint32_t, std::vector<std::vector<Edge>>> filledSegments;
    std::map<uint32_t, std::vector<Edge>> activeFill0;
    std::map<uint32_t, std::vector<Edge>> activeFill1;
    QPointF point;
    uint32_t fill0 = 0;
    uint32_t fill1 = 0;
    const auto flushFill0 = [&filledSegments, &activeFill0](uint32_t style) {
        const auto active = activeFill0.find(style);
        if (!style || active == activeFill0.end() || active->second.empty())
            return;
        auto segment = std::move(active->second);
        active->second.clear();
        std::reverse(segment.begin(), segment.end());
        for (auto &edge : segment)
            std::swap(edge.from, edge.to);
        filledSegments[style].push_back(std::move(segment));
    };
    const auto flushFill1 = [&filledSegments, &activeFill1](uint32_t style) {
        const auto active = activeFill1.find(style);
        if (!style || active == activeFill1.end() || active->second.empty())
            return;
        auto segment = std::move(active->second);
        active->second.clear();
        filledSegments[style].push_back(std::move(segment));
    };
    const auto flushFills = [&activeFill0, &activeFill1, &flushFill0, &flushFill1]() {
        for (const auto &[style, segment] : activeFill0) {
            Q_UNUSED(segment);
            flushFill0(style);
        }
        for (const auto &[style, segment] : activeFill1) {
            Q_UNUSED(segment);
            flushFill1(style);
        }
    };
    while (r.remaining()) {
        if (!r.ub(1)) {
            const auto flags = r.ub(5);
            if (!flags) {
                flushFills();
                break;
            }
            if (flags & 1) {
                flushFills();
                const auto n = r.ub(5);
                point = {double(r.sb(n)), double(r.sb(n))};
            }
            if (flags & 2) {
                flushFill0(fill0);
                fill0 = r.ub(fillBits);
            }
            if (flags & 4) {
                flushFill1(fill1);
                fill1 = r.ub(fillBits);
            }
            if (flags & 8) r.ub(lineBits);
            if (flags & 16) {
                flushFills();
                r.align();
                break;
            }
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
        // FillStyle0 contours are reversed once when flushed, matching the
        // regular shape parser. Keep the glyph edges in authored order here.
        if (fill0)
            activeFill0[fill0].push_back(edge);
        if (fill1)
            activeFill1[fill1].push_back(edge);
    }
    r.align();
    flushFills();
    QPainterPath path;
    for (auto it = filledSegments.begin(); it != filledSegments.end(); ++it)
        path.addPath(connectGlyphSegments(std::move(it.value())));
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
    // A StateNewStyles record later in the edge stream extends the style table
    // renderers paint with, but the authored table the reference keeps in
    // `ShapeStyles.fill_styles` (`../RuffleTrace/swf/src/read.rs:1555 read_shape_styles`
    // reads one header set and `:1484 read_define_shape` returns that vector at `:1509`)
    // is only what the header declared, so remember its size before the record loop grows
    // `fills` and the debug surface counts mid-shape style sets as extra fills
    // (rabbitkiller's `Schädel` clip shapes answer nsr=11 against the reference's 4).
    const size_t authoredFillCount = fills.size() - 1;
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
    // `fills[0]` is NSR's style-index-0 sentinel; authored styles start at 1. The debug
    // surface mirrors the reference's `ShapeStyles::fill_styles`, which starts at the
    // first authored style, so keep the parsed table beside the tessellated layers.
    for (size_t i = 1; i <= authoredFillCount; ++i)
        shape.fillStyles.push_back(fills[i]);
    return shape;
}
} // namespace nsr
