/**
 * Decode helpers the SWF tag stream decoder shares with the definition units split
 * out of it. This is an internal contract, not part of the public movie.h surface:
 * it exists so a shape, glyph or morph handler can live in its own translation unit
 * without giving the primitives external linkage by accident.
 */
#pragma once

#include "movie.h"
#include "reader.h"
#include <deque>
#include <vector>

namespace nsr {
struct MorphContour {
    uint32_t fillStyle = 0;
    uint32_t lineStyle = 0;
    bool strokeOnly = false;
    QVector<QPointF> points;
    /** Parallel to points: nonzero marks a quadratic control point, kept
     * unflattened so ratio interpolation matches the reference's
     * CurvedEdge control-point lerp rather than pre-subdivided chords. */
    QVector<uint8_t> curve;
    /** Source edge records in contour order. A fill edge can be reversed while
     * the parser joins it to its contour, so retain that orientation as well. */
    struct Segment {
        uint32_t recordIndex = 0;
        bool reversed = false;
    };
    QVector<Segment> segments;
};

/** One authored edge in a morph's StartEdges or EndEdges record stream. */
struct MorphEdgeRecord {
    QPointF start;
    QPointF control;
    QPointF end;
    bool curved = false;
    bool moveToBefore = false;
};

struct Edge {
    QPointF from, to, control;
    bool curve = false;
};
using EdgeSegment = std::deque<Edge>;

struct Cxform {
    double alpha = 1;
    double alphaAdd = 0;
    QVector3D mul{1, 1, 1};
    QVector3D add{0, 0, 0};
};

uint32_t skipMorphEdgeStyles(Reader &r, int version);
QVector<QPointF> parseMorphEdges(Reader &r, QVector<uint32_t> *styles = nullptr,
                                 int version = 1,
                                 QVector<MorphContour> *contours = nullptr,
                                 bool captureUnstyled = false,
                                 bool *terminated = nullptr,
                                 bool unstyledForward = false,
                                 bool captureUnstyledStrokes = false,
                                 QVector<MorphEdgeRecord> *edgeRecords = nullptr);
QVector<uint32_t> resampleMorphStyles(const QVector<uint32_t> &styles, int count);
/** Evaluate a control-flagged morph contour into a dense polyline, for the
 * fallback path where the start/end contour shapes cannot be paired. */
QVector<QPointF> flattenMorphContour(const QVector<QPointF> &points,
                                     const QVector<uint8_t> &curve);
QVector<QPointF> recoverMorphEdges(const QByteArray &data, qsizetype start,
                                   QVector<uint32_t> *styles = nullptr, int version = 1);
QVector<QPointF> resampleMorphPath(const QVector<QPointF> &path, int count, bool closed);
QColor color(Reader &r, bool alpha);
QByteArray inflateBytes(const QByteArray &data, size_t size);
Cxform cxform(Reader &r, bool alpha);
QPainterPath connectEdgeSegments(std::vector<std::vector<Edge>> segments);
QPainterPath connectEdges(std::vector<Edge> edges);
QPainterPath parseGlyphPath(Reader &r);
} // namespace nsr
