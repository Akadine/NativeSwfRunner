/**
 * SWF display surface: character and timeline painting, placement composition and the
 * frame render entry points split out of the tag/definition decoder so each unit stays
 * under the core-file ceiling. Members only, so movie.h remains the sole contract.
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
#include <QPainterPath>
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
static int transformedChannel(int value, double mul, double add) {
    return std::clamp(int(std::lround(value * mul + add)), 0, 255);
}
static QColor transformedColor(const QColor &source, const QVector3D &mul, const QVector3D &add,
                               double alphaMul = 1., double alphaAdd = 0.) {
    QColor result = source;
    result.setRed(transformedChannel(source.red(), mul.x(), add.x()));
    result.setGreen(transformedChannel(source.green(), mul.y(), add.y()));
    result.setBlue(transformedChannel(source.blue(), mul.z(), add.z()));
    result.setAlpha(transformedChannel(source.alpha(), alphaMul, alphaAdd));
    return result;
}
/** Device pixels per shape pixel for the placement a painter is currently at.
 *
 * The reference derives the same factor from the world matrix before it tessellates a
 * shape (core/src/display_object/graphic.rs `current_scale = ((|a+c|^2 + |b+d|^2)/2)^.5`
 * feeding `register_shape_with_scale`), and render/src/tessellator.rs then floors every
 * stroke at `width.max(1.0/scale)`, i.e. one DEVICE pixel at the placement's scale.
 * One shared helper keeps the shape-layer and morph-line pens under the same rule.
 */
static double deviceScale(const QPainter &p) {
    const auto world = p.transform();
    const auto scaleX = std::abs(world.m11() + world.m21());
    const auto scaleY = std::abs(world.m12() + world.m22());
    return std::sqrt((scaleX * scaleX + scaleY * scaleY) / 2.);
}
static void floorPenToOneDevicePixel(const QPainter &p, QPen &pen) {
    const auto scale = deviceScale(p);
    if (scale > 1e-6)
        pen.setWidthF(std::max(1. / scale, pen.widthF()));
}
template <typename Measure>
static QStringList editableTextLines(const QString &source, bool wordWrap, qreal maxWidth,
                                     Measure measure) {
    auto normalized = source;
    normalized.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
    normalized.replace(QLatin1Char('\r'), QLatin1Char('\n'));
    const auto paragraphs = normalized.split(QLatin1Char('\n'), Qt::KeepEmptyParts);
    if (!wordWrap)
        return paragraphs;

    QStringList lines;
    for (const auto &paragraph : paragraphs) {
        if (paragraph.isEmpty()) {
            lines.push_back(QString());
            continue;
        }
        const auto length = int(paragraph.size());
        int start = 0;
        while (start < length) {
            int end = start;
            int lastSpace = -1;
            while (end < length) {
                const auto next = end + 1;
                if (measure(paragraph.mid(start, next - start)) > maxWidth) {
                    if (end == start)
                        end = next; // Keep a single over-wide glyph visible.
                    break;
                }
                if (paragraph.at(end).isSpace())
                    lastSpace = end;
                end = next;
            }
            if (end >= length) {
                lines.push_back(paragraph.mid(start));
                break;
            }
            auto lineEnd = lastSpace > start ? lastSpace : end;
            if (lineEnd <= start)
                lineEnd = std::min(start + 1, length);
            lines.push_back(paragraph.mid(start, lineEnd - start));
            start = lineEnd;
            while (start < length && paragraph.at(start).isSpace())
                ++start;
        }
    }
    return lines;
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
static QSize stageSampleGrid(const StageQuality &quality, bool forcePointSampling) {
    if (forcePointSampling)
        return {1, 1};
    switch (quality.samples()) {
    case 2: return {2, 1};
    case 4: return {2, 2};
    case 8: return {4, 2};
    case 16: return {4, 4};
    default: return {1, 1};
    }
}
static double srgbToLinear(double value) {
    return value <= 0.04045 ? value / 12.92
                            : std::pow((value + 0.055) / 1.055, 2.4);
}

static double linearToSrgb(double value) {
    value = std::clamp(value, 0., 1.);
    return value < 0.0031308 ? value * 12.92
                             : 1.055 * std::pow(value, 1. / 2.4) - 0.055;
}

static QImage resolveStageSamples(const QImage &surface, QSize outputSize, QSize grid,
                                  bool linear) {
    if (grid.width() == 1 && grid.height() == 1)
        return surface;
    QImage output(outputSize, QImage::Format_ARGB32_Premultiplied);
    const int sampleCount = grid.width() * grid.height();
    for (int y = 0; y < outputSize.height(); ++y) {
        auto *destination = reinterpret_cast<QRgb *>(output.scanLine(y));
        for (int x = 0; x < outputSize.width(); ++x) {
            int red = 0, green = 0, blue = 0, alpha = 0;
            double linearRed = 0., linearGreen = 0., linearBlue = 0.;
            for (int sampleY = 0; sampleY < grid.height(); ++sampleY) {
                const auto *source = reinterpret_cast<const QRgb *>(
                    surface.constScanLine(y * grid.height() + sampleY));
                for (int sampleX = 0; sampleX < grid.width(); ++sampleX) {
                    const auto pixel = source[x * grid.width() + sampleX];
                    const auto pixelAlpha = qAlpha(pixel);
                    alpha += pixelAlpha;
                    if (!linear) {
                        red += qRed(pixel);
                        green += qGreen(pixel);
                        blue += qBlue(pixel);
                        continue;
                    }
                    if (!pixelAlpha)
                        continue;
                    const auto alphaFactor = double(pixelAlpha) / 255.;
                    const auto unpremultiply = [alphaFactor](int channel) {
                        return std::clamp(double(channel) / (255. * alphaFactor), 0., 1.);
                    };
                    linearRed += srgbToLinear(unpremultiply(qRed(pixel))) * alphaFactor;
                    linearGreen += srgbToLinear(unpremultiply(qGreen(pixel))) * alphaFactor;
                    linearBlue += srgbToLinear(unpremultiply(qBlue(pixel))) * alphaFactor;
                }
            }
            const auto averagedAlpha = (alpha + sampleCount / 2) / sampleCount;
            if (!linear || alpha == 0) {
                destination[x] = qRgba((red + sampleCount / 2) / sampleCount,
                                       (green + sampleCount / 2) / sampleCount,
                                       (blue + sampleCount / 2) / sampleCount,
                                       averagedAlpha);
                continue;
            }
            const auto unpremultiplyLinear = [alpha](double channel) {
                return channel / (double(alpha) / 255.);
            };
            const auto premultiply = [averagedAlpha](double channel) {
                return qRound(linearToSrgb(channel) * double(averagedAlpha));
            };
            destination[x] = qRgba(premultiply(unpremultiplyLinear(linearRed)),
                                   premultiply(unpremultiplyLinear(linearGreen)),
                                   premultiply(unpremultiplyLinear(linearBlue)),
                                   averagedAlpha);
        }
    }
    return output;
}

void Movie::drawCharacter(QPainter &p, uint16_t id, uint64_t tick, unsigned recursion,
                          QVector3D colorMul, QVector3D colorAdd,
                          const QHash<QString, TimelineRenderOverride> *frameOverrides,
                          const QString &instancePath,
                          std::optional<double> morphRatio,
                          double alphaMul, double alphaAdd) const {
    if (recursion > 64 || !renderBudget)
        return;
    --renderBudget;
    if (buttonAssets.contains(id)) {
        const auto records = buttonRecords.value(id);
        const auto stateMask = buttonInstanceVisualStates.value(
            instancePath, buttonVisualStates.value(id, 1));
        const auto visualTick = buttonInstanceVisualFrameTicks.value(
            instancePath, buttonVisualFrameTicks.value(id, tick));
        QVector<ButtonRecord> visibleRecords;
        for (const auto &record : records)
            if ((record.stateFlags & stateMask) && record.characterId)
                visibleRecords.push_back(record);
        if (visibleRecords.isEmpty() && stateMask != 1)
            for (const auto &record : records)
                if ((record.stateFlags & 1u) && record.characterId)
                    visibleRecords.push_back(record);
        const auto traceInstance = NSR_TRACE_VALUE("NSR_TRACE_TIMELINE_INSTANCE");
        if (NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE") &&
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
            // The reference instantiates each state child with the record's
            // color transform composed onto the button's inherited one
            // (avm1_button.rs:167/186 then the standard Flash pair
            // concatenation), so a solid-black chip recolours per menu
            // state while plain-CT label text keeps the parent colour.
            const auto childMul = colorMul * record.colorMul;
            const auto childAdd = colorAdd * record.colorMul + record.colorAdd;
            const auto childAlphaMul = alphaMul * record.alpha;
            const auto childAlphaAdd = alphaAdd + alphaMul * record.alphaAdd;
            drawCharacter(p, record.characterId,
                          visualTick, recursion + 1,
                          childMul, childAdd,
                          frameOverrides, instancePath, morphRatio,
                          childAlphaMul, childAlphaAdd);
            p.restore();
        }
        return;
    }
    auto shape = shapes.constFind(id);
    auto bitmap = images.constFind(id);
    auto sprite = sprites.constFind(id);
    if (shape != shapes.cend()) {
        if (NSR_TRACE_ENABLED("NSR_TRACE_DRAW")) {
            const QTransform world = p.transform();
            for (size_t layerIndex = 0; layerIndex < shape->layers.size(); ++layerIndex) {
                const auto &layer = shape->layers[layerIndex];
                const QRectF local = layer.path.boundingRect();
                if (local.isNull())
                    continue;
                const QPointF corners[4] = {
                    world.map(QPointF(local.left(), local.top())),
                    world.map(QPointF(local.right(), local.top())),
                    world.map(QPointF(local.left(), local.bottom())),
                    world.map(QPointF(local.right(), local.bottom()))};
                double x0 = 1e9, y0 = 1e9, x1 = -1e9, y1 = -1e9;
                for (const auto &corner : corners) {
                    x0 = std::min(x0, corner.x());
                    x1 = std::max(x1, corner.x());
                    y0 = std::min(y0, corner.y());
                    y1 = std::max(y1, corner.y());
                }
                const auto pen = layer.pen;
                Logger::global().scoped("movie.draw").debug(
                    "shape id=" + std::to_string(id) + " layer=" + std::to_string(layerIndex) +
                    " stroke=" + std::to_string(int(layer.stroke)) +
                    " color=" + pen.color().name().toStdString() +
                    " penWidth=" + std::to_string(pen.widthF()) +
                    " local=" + std::to_string(local.x()) + "," + std::to_string(local.y()) + "," +
                    std::to_string(local.width()) + "," + std::to_string(local.height()) +
                    " world=" + std::to_string(x0) + "," + std::to_string(y0) + "," +
                    std::to_string(x1) + "," + std::to_string(y1));
            }
        }
        for (auto &layer : shape->layers) {
            if (layer.stroke) {
                p.setBrush(Qt::NoBrush);
                auto pen = layer.pen;
                // The node's color transform composes into EVERY paint style,
                // stroke pens included: the reference's line draws carry the
                // transformed vertex color (render/src/tessellator.rs `RuffleVertexCtor`
                // and render/src/lines.rs `emulate_line` take the style color under the
                // node's transform). SnakeMania proves it on the eye: shape 26's
                // 1-twip white line[0] (dumpshape: `line[0] LineStyle { width:
                // Twips(1), fill_style: Color(0xffffffff) }`, selected by the eye's
                // edge records) lands on the (255,102,102) ring under the head
                // placement's ct=0.398+0.600,0,0 — white × 0.398 + 153 — not the
                // authored pure white.
                pen.setColor(transformedColor(pen.color(), colorMul, colorAdd, alphaMul, alphaAdd));
                if (layer.strokeFill.bitmap && images.contains(layer.strokeFill.bitmap)) {
                    QBrush brush(images[layer.strokeFill.bitmap]);
                    brush.setTransform(layer.strokeFill.transform);
                    pen.setBrush(brush);
                }
                // The reference floors every stroke, hairline or not, at one DEVICE pixel
                // at the placement's scale (render/src/tessellator.rs width.max(1.0/scale)
                // with the scale read off the world matrix), so a thin outline stays one
                // pixel wide at any zoom: the scorebar's dark digits keep their stems and
                // the snakes keep their eyes.
                floorPenToOneDevicePixel(p, pen);
                p.setPen(pen);
            } else {
                auto brush = layer.fill.brush;
                if (layer.fill.bitmap && images.contains(layer.fill.bitmap)) {
                    brush = QBrush(images[layer.fill.bitmap]);
                    brush.setTransform(layer.fill.transform);
                    // The reference composes the node's color transform into
                    // every paint style, bitmap texels included (SnakeMania
                    // never tints its field, so the identity guard keeps the
                    // huge background free of a per-texel pass).
                    if (colorMul != QVector3D(1, 1, 1) || colorAdd != QVector3D(0, 0, 0) ||
                        alphaMul != 1. || alphaAdd != 0.) {
                        const auto transformKey =
                            QStringLiteral("%1:%2:%3:%4:%5:%6:%7:%8:%9")
                                .arg(layer.fill.bitmap)
                                .arg(colorMul.x(), 0, 'g', 17)
                                .arg(colorMul.y(), 0, 'g', 17)
                                .arg(colorMul.z(), 0, 'g', 17)
                                .arg(colorAdd.x(), 0, 'g', 17)
                                .arg(colorAdd.y(), 0, 'g', 17)
                                .arg(colorAdd.z(), 0, 'g', 17)
                                .arg(alphaMul, 0, 'g', 17)
                                .arg(alphaAdd, 0, 'g', 17);
                        auto transformed = transformedBitmapCache.constFind(transformKey);
                        if (transformed == transformedBitmapCache.cend()) {
                            auto image = images[layer.fill.bitmap].convertToFormat(
                                QImage::Format_ARGB32);
                            for (int y = 0; y < image.height(); ++y) {
                                auto *pixels = reinterpret_cast<QRgb *>(image.scanLine(y));
                                for (int x = 0; x < image.width(); ++x) {
                                    const auto source = pixels[x];
                                    pixels[x] = qRgba(
                                        transformedChannel(qRed(source), colorMul.x(), colorAdd.x()),
                                        transformedChannel(qGreen(source), colorMul.y(), colorAdd.y()),
                                        transformedChannel(qBlue(source), colorMul.z(), colorAdd.z()),
                                        transformedChannel(qAlpha(source), alphaMul, alphaAdd));
                                }
                            }
                            constexpr qsizetype cacheLimitBytes = 32 * 1024 * 1024;
                            const auto imageBytes = image.sizeInBytes();
                            if (imageBytes <= cacheLimitBytes) {
                                while (!transformedBitmapCacheOrder.isEmpty() &&
                                       (transformedBitmapCache.size() >= 16 ||
                                        transformedBitmapCacheBytes + imageBytes >
                                            cacheLimitBytes)) {
                                    const auto evictedKey =
                                        transformedBitmapCacheOrder.takeFirst();
                                    const auto evicted =
                                        transformedBitmapCache.find(evictedKey);
                                    if (evicted != transformedBitmapCache.end()) {
                                        transformedBitmapCacheBytes -= evicted->sizeInBytes();
                                        transformedBitmapCache.erase(evicted);
                                    }
                                }
                                transformedBitmapCache.insert(transformKey, image);
                                transformedBitmapCacheOrder.push_back(transformKey);
                                transformedBitmapCacheBytes += imageBytes;
                            }
                            brush = QBrush(image);
                        } else {
                            brush = QBrush(transformed.value());
                        }
                        brush.setTransform(layer.fill.transform);
                    }
                }
                if (brush.style() == Qt::SolidPattern)
                    brush.setColor(transformedColor(brush.color(), colorMul, colorAdd,
                                                    alphaMul, alphaAdd));
                else if ((layer.fill.style == 1 || layer.fill.style == 2) &&
                         (colorMul != QVector3D(1, 1, 1) || colorAdd != QVector3D(0, 0, 0) ||
                          alphaMul != 1. || alphaAdd != 0.)) {
                    // Gradient fills take the transform per stop, rebuilt from
                    // the authored fill table beside the brush: one shape
                    // (SnakeMania's egg shape 19, a white->black radial
                    // gradient) is shared across the red/yellow/white eggs,
                    // so editing the stored brush's stops in place would
                    // bleed one tint into every instance.
                    QGradientStops gs;
                    for (const auto &stop : layer.fill.stops)
                        gs << QGradientStop(stop.ratio / 255.,
                                            transformedColor(stop.color, colorMul, colorAdd,
                                                             alphaMul, alphaAdd));
                    const auto spread = layer.fill.spread == 1   ? QGradient::ReflectSpread
                                        : layer.fill.spread == 2 ? QGradient::RepeatSpread
                                                                 : QGradient::PadSpread;
                    QBrush tinted;
                    if (layer.fill.style == 1) {
                        QLinearGradient g(-819.2, 0, 819.2, 0);
                        g.setStops(gs);
                        g.setSpread(spread);
                        tinted = QBrush(g);
                    } else {
                        QRadialGradient g(QPointF(0, 0), 819.2, QPointF(0, 0));
                        g.setStops(gs);
                        g.setSpread(spread);
                        tinted = QBrush(g);
                    }
                    tinted.setTransform(layer.fill.styleMatrix);
                    brush = tinted;
                }
                p.setBrush(brush);
                p.setPen(Qt::NoPen);
            }
            p.drawPath(layer.path);
        }
    } else if (bitmap != images.cend()) {
        if (colorMul == QVector3D(1, 1, 1) && colorAdd == QVector3D(0, 0, 0) &&
            alphaMul == 1. && alphaAdd == 0.) {
            p.drawImage(QPointF(0, 0), *bitmap);
        } else {
            auto image = bitmap->convertToFormat(QImage::Format_ARGB32);
            for (int y = 0; y < image.height(); ++y)
                for (int x = 0; x < image.width(); ++x)
                    image.setPixelColor(x, y,
                                        transformedColor(image.pixelColor(x, y), colorMul, colorAdd,
                                                         alphaMul, alphaAdd));
            p.drawImage(QPointF(0, 0), image);
        }
    } else if (sprite != sprites.cend())
        drawTimeline(p, *sprite, tick, recursion + 1, colorMul, colorAdd,
                     frameOverrides, instancePath, alphaMul, alphaAdd);
    else if (staticTexts.contains(id)) {
        // Text remains a typed run through layout; only its resolved glyph
        // paths/text fallback are submitted to the QImage painter here.
        if (NSR_TRACE_ENABLED("NSR_TRACE_TEXT")) {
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
            // The reference composes the node's color transform into text runs
            // as well (Ruffle paints glyph fills through the world transform),
            // so SnakeMania's black-authored title and score runs answer their
            // placement's tint -- exactly as the solid-fill branch above does.
            p.setBrush(transformedColor(command.color, colorMul, colorAdd, alphaMul, alphaAdd));
            p.setPen(Qt::NoPen);
            p.drawPath(command.glyphs);
        }
    }
    else if (placeholders.contains(id)) {
        if (NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE"))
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
        const auto placeholderColor =
            isText ? QColor(25, 35, 48, 235) : QColor(90, 45, 120, 180);
        p.setBrush(transformedColor(placeholderColor, colorMul, colorAdd, alphaMul, alphaAdd));
        p.setPen(transformedColor(QColor(230, 210, 255), colorMul, colorAdd,
                                  alphaMul, alphaAdd));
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
        const auto textColor = transformedColor(textColors.value(id, QColor(230, 210, 255)),
                                                colorMul, colorAdd, alphaMul, alphaAdd);
        if (isText) {
            // Static text and editable text render as filled glyph outlines;
            // stroking them with the text color around the fallback brush
            // made otherwise-correct glyph paths look hollow and doubled.
            p.setBrush(textColor);
            p.setPen(Qt::NoPen);
        }
        if (kind == QStringLiteral("EditText") && editableTextBorders.value(id, false) &&
            editableTextBounds.contains(id)) {
            // The reference forces HAS_BACKGROUND alongside the BORDER flag
            // (edit_text.rs:303-306) and paints the bounds as a solid fill plus
            // a ONE-DEVICE-PIXEL outline: draw_text_box:2955 draw_line_rect
            // offsets its edges by Twips::ONE_PX after the world transform, so
            // a cosmetic (unscaled) pen matches a 2x-scaled placement.
            // The reference paints the bounds fill and a device-space ONE-PIXEL
            // outline (draw_text_box:2944-2956: the box is pixel-snapped and
            // draw_line_rect centers 1px lines on the box edges, so the outline
            // is inclusive of the snapped edges). Reproduce that crisp ring by
            // drawing snapped rectangles in device space.
            const auto bounds = editableTextBounds.value(id).normalized();
            const auto transform = p.transform();
            const auto snapped = [bounds, transform](double &x0, double &y0, double &x1, double &y1) {
                const QPointF corners[4] = {
                    transform.map(QPointF(bounds.left(), bounds.top())),
                    transform.map(QPointF(bounds.right(), bounds.top())),
                    transform.map(QPointF(bounds.left(), bounds.bottom())),
                    transform.map(QPointF(bounds.right(), bounds.bottom()))};
                x0 = y0 = std::numeric_limits<double>::max();
                x1 = y1 = std::numeric_limits<double>::lowest();
                for (const auto &corner : corners) {
                    x0 = std::min(x0, corner.x());
                    x1 = std::max(x1, corner.x());
                    y0 = std::min(y0, corner.y());
                    y1 = std::max(y1, corner.y());
                }
            };
            double bx0 = 0., by0 = 0., bx1 = 0., by1 = 0.;
            snapped(bx0, by0, bx1, by1);
            const auto x0 = qRound(bx0);
            const auto y0 = qRound(by0);
            const auto x1 = qRound(bx1);
            const auto y1 = qRound(by1);
            p.save();
            p.setTransform(QTransform());
            p.setPen(Qt::NoPen);
            p.setBrush(transformedColor(Qt::white, colorMul, colorAdd, alphaMul, alphaAdd));
            p.drawRect(QRect(x0, y0, x1 - x0 + 1, y1 - y0 + 1));
            p.setBrush(transformedColor(Qt::black, colorMul, colorAdd, alphaMul, alphaAdd));
            p.drawRect(QRect(x0, y0, x1 - x0 + 1, 1));
            p.drawRect(QRect(x0, y1, x1 - x0 + 1, 1));
            p.drawRect(QRect(x0, y0, 1, y1 - y0 + 1));
            p.drawRect(QRect(x1, y0, 1, y1 - y0 + 1));
            p.restore();
            p.setBrush(textColor);
            p.setPen(Qt::NoPen);
        }
        auto morph = morphBounds.constFind(id);
        if (morph != morphBounds.cend()) {
            const auto ratio = std::clamp(morphRatio.value_or(0.), 0., 1.);
            const auto edges = morphEdges.constFind(id);
            if (NSR_TRACE_ENABLED("NSR_TRACE_MORPH")) {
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
                    QMap<int, QPainterPath> compoundFillPaths;
                    QMap<int, QBrush> compoundFillBrushes;
                    QVector<QPair<QPainterPath, QPen>> deferredStrokes;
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
                        // Flash composes the placement's color transform over the
                        // interpolated morph fill, which is how SnakeMania tints
                        // every cloned body segment with its per-player addend.
                        pathFill = transformedColor(pathFill, colorMul, colorAdd,
                                                    alphaMul, alphaAdd);
                        QPainterPath contour;
                        QPointF controlPoint;
                        bool pendingControl = false;
                        // The reference re-quantizes every morph control point before placement:
                        // `morph_shape.rs:419 lerp_twips` lerps in f32 with weights a=1-b,
                        // b=ratio u16/65535 (`(start.get() as f32 * a + end.get() as f32 * b)
                        // .round() as i32`). Replicate it bit-for-bit: recover the u16 ratio,
                        // keep f32 precision, and round to whole twips. The volatile stores
                        // keep the multiply/add split from FMA fusion, which Rust also has.
                        const auto ratioU16 = int(std::lround(ratio * 65535.));
                        const float bWeight = float(ratioU16) / 65535.0f;
                        const float aWeight = 1.0f - bWeight;
                        auto lerpTwips = [aWeight, bWeight](qreal from, qreal to) {
                            volatile float first = aWeight * float(from);
                            volatile float second = bWeight * float(to);
                            return double(std::round(first + second));
                        };
                        for (int i = 0; i < path.start.size(); ++i) {
                            const auto a = path.start[i];
                            const auto b = path.end[i];
                            const QPointF point(lerpTwips(a.x(), b.x()) / 20.,
                                                lerpTwips(a.y(), b.y()) / 20.);
                            if (i == 0 ||
                                (i < path.moveTo.size() && path.moveTo[i])) {
                                contour.moveTo(point);
                                pendingControl = false;
                                continue;
                            }
                            const bool isControl = i < path.startCurve.size() &&
                                                   path.startCurve[i];
                            if (isControl) {
                                controlPoint = point;
                                pendingControl = true;
                            } else if (pendingControl) {
                                contour.quadTo(controlPoint, point);
                                pendingControl = false;
                            } else {
                                contour.lineTo(point);
                            }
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
                                    transformedColor(QColor(mix(line.startColor.red(), line.endColor.red()),
                                           mix(line.startColor.green(), line.endColor.green()),
                                           mix(line.startColor.blue(), line.endColor.blue()),
                                           mix(line.startColor.alpha(), line.endColor.alpha())),
                                                      colorMul, colorAdd, alphaMul, alphaAdd),
                                    lineProgress));
                                pen.setWidthF(std::max(.25, (line.startWidth +
                                    (line.endWidth - line.startWidth) * ratio)));
                                p.setBrush(Qt::NoBrush);
                                p.setPen(pen);
                                p.drawPath(contour);
                            }
                            if (fillProgress > 0.) {
                                pathFill = fadeAlpha(pathFill, fillProgress);
                                p.setBrush(pathFill);
                                p.setPen(Qt::NoPen);
                                p.drawPath(contour);
                            }
                            continue;
                        }
                        if (path.startStrokeOnly) {
                            const auto style = morphLineStyles.value(id);
                            auto mix = [ratio](int a, int b) {
                                return int(std::round(a + (b - a) * ratio));
                            };
                            QPen pen(transformedColor(QColor(mix(style.startColor.red(), style.endColor.red()),
                                            mix(style.startColor.green(), style.endColor.green()),
                                            mix(style.startColor.blue(), style.endColor.blue()),
                                            mix(style.startColor.alpha(), style.endColor.alpha())),
                                            colorMul, colorAdd, alphaMul, alphaAdd));
                            pen.setWidthF(std::max(.25, (style.startWidth +
                                (style.endWidth - style.startWidth) * ratio)));
                            floorPenToOneDevicePixel(p, pen);
                            deferredStrokes.push_back({contour, pen});
                            continue;
                        }
                        if (morphGradientPalettes.contains(id) &&
                            morphGradientPalettes.value(id).contains(uint32_t(style))) {
                            const auto gradient = morphGradientPalettes.value(id).value(uint32_t(style));
                            const auto ratioU16 = int(std::lround(ratio * 65535.));
                            const float bWeight = float(ratioU16) / 65535.f;
                            const float aWeight = 1.f - bWeight;
                            const auto lerp = [aWeight, bWeight](double a, double b) {
                                volatile float first = float(a) * aWeight;
                                volatile float second = float(b) * bWeight;
                                return double(first + second);
                            };
                            const auto lerpTwips = [&lerp](double a, double b) {
                                return std::round(lerp(a * 20., b * 20.)) / 20.;
                            };
                            const auto &a = gradient.startMatrix;
                            const auto &b = gradient.endMatrix;
                            QTransform matrix(lerp(a.m11(), b.m11()), lerp(a.m12(), b.m12()),
                                              lerp(a.m21(), b.m21()), lerp(a.m22(), b.m22()),
                                              lerpTwips(a.dx(), b.dx()), lerpTwips(a.dy(), b.dy()));
                            QGradientStops stops;
                            const auto count = std::min(gradient.startStops.size(),
                                                        gradient.endStops.size());
                            for (int i = 0; i < count; ++i) {
                                const auto &from = gradient.startStops[i];
                                const auto &to = gradient.endStops[i];
                                auto channel = [&lerp](int x, int y) {
                                    return std::clamp(int(lerp(x, y)), 0, 255);
                                };
                                QColor c(channel(from.color.red(), to.color.red()),
                                         channel(from.color.green(), to.color.green()),
                                         channel(from.color.blue(), to.color.blue()),
                                         channel(from.color.alpha(), to.color.alpha()));
                                c = transformedColor(c, colorMul, colorAdd, alphaMul, alphaAdd);
                                stops << QGradientStop(lerp(from.ratio, to.ratio) / 255., c);
                            }
                            const auto spread = gradient.spread == 1 ? QGradient::ReflectSpread
                                              : gradient.spread == 2 ? QGradient::RepeatSpread
                                                                     : QGradient::PadSpread;
                            if (gradient.kind == 1) {
                                QLinearGradient g(-819.2, 0, 819.2, 0);
                                g.setStops(stops); g.setSpread(spread);
                                QBrush brush(g);
                                brush.setTransform(matrix);
                                p.setBrush(brush);
                            } else {
                                const auto focal = lerp(gradient.startFocal,
                                                        gradient.endFocal) * 819.2;
                                QRadialGradient g(QPointF(0, 0), 819.2,
                                                  QPointF(focal, 0));
                                g.setStops(stops); g.setSpread(spread);
                                QBrush brush(g);
                                brush.setTransform(matrix);
                                p.setBrush(brush);
                            }
                        } else if (morphBitmapPalettes.contains(id) &&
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
                        if (morphLineStyles.contains(id) &&
                            (path.startLineStyle != 0 || path.endLineStyle != 0)) {
                            const auto style = morphLineStyles.value(id);
                            auto mix = [ratio](int a, int b) {
                                return int(std::round(a + (b - a) * ratio));
                            };
                            QPen pen(transformedColor(QColor(mix(style.startColor.red(), style.endColor.red()),
                                            mix(style.startColor.green(), style.endColor.green()),
                                            mix(style.startColor.blue(), style.endColor.blue()),
                                            mix(style.startColor.alpha(), style.endColor.alpha())),
                                            colorMul, colorAdd, alphaMul, alphaAdd));
                            pen.setWidthF(std::max(1., (style.startWidth +
                                          (style.endWidth - style.startWidth) * ratio) / 20.));
                            // The reference's morph mesh includes the outline,
                            // floored at 1 pixel of SHAPE space because the mesh
                            // is built with scale 1.0
                            // (render/src/tessellator.rs:179-186
                            // `min_screen_width = 1.0 / scale`) and the placement
                            // matrix is applied when painting. So an invisible
                            // line style still fattens the silhouette by half a
                            // shape pixel on every side, in the FILL's own color
                            // (SnakeMania's id=28/29 body segments and the
                            // fixture's 8x placement: +4 device px per side).
                            if (pen.color().alpha() == 0)
                                pen.setColor(pathFill);
                            deferredStrokes.push_back({contour, pen});
                        }
                        compoundFillPaths[style].addPath(contour);
                        compoundFillPaths[style].setFillRule(Qt::OddEvenFill);
                        compoundFillBrushes.insert(style, p.brush());
                    }
                    // Morph contours sharing a fill style form one even-odd
                    // compound path; painting each independently fills counters.
                    for (auto it = compoundFillPaths.cbegin();
                         it != compoundFillPaths.cend(); ++it) {
                        p.setBrush(compoundFillBrushes.value(it.key()));
                        p.setPen(Qt::NoPen);
                        p.drawPath(it.value());
                    }
                    for (const auto &stroke : deferredStrokes) {
                        p.setBrush(Qt::NoBrush);
                        p.setPen(stroke.second);
                        p.drawPath(stroke.first);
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
            if (overrideIt != frameOverrides->cend()) {
                if (overrideIt->text)
                    editableDisplay = *overrideIt->text;
                else if (overrideIt->nestedEditText.contains(id))
                    editableDisplay = overrideIt->nestedEditText.value(id);
            }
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
        const auto embeddedCodes = fontGlyphCodes.value(fontId);
        const auto editGlyphIndex = [&embeddedCodes, &embeddedPaths](QChar character) -> int {
            const auto index = embeddedCodes.indexOf(character.unicode());
            if (index < 0 || index >= embeddedPaths.size() ||
                (embeddedPaths[index].isEmpty() && !character.isSpace()))
                return -1;
            return int(index);
        };
        const bool hasEditTextOutlines =
            kind == QStringLiteral("EditText") &&
            editableTextUseOutlines.value(id, false) && !editableDisplay.isEmpty() &&
            std::all_of(editableDisplay.cbegin(), editableDisplay.cend(),
                        [&editGlyphIndex](QChar character) {
                            return character == QLatin1Char('\r') ||
                                   character == QLatin1Char('\n') ||
                                   editGlyphIndex(character) >= 0;
                        });
        if (kind == QStringLiteral("EditText") && !editableDisplay.isEmpty() &&
            !hasEditTextOutlines) {
            const auto bounds = editableTextBounds.value(id, QRectF(0, 0, 240, 32)).normalized();
            const auto layout = editableTextLayouts.value(id);
            if (NSR_TRACE_ENABLED("NSR_TRACE_TEXT")) {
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
            const auto lines = editableTextLines(
                editableDisplay, editableTextWordWrap.value(id, false),
                std::max(0., fieldRight - fieldLeft),
                [&metrics](const QString &line) { return metrics.horizontalAdvance(line); });
            const qreal firstBaseline = bounds.top() + 2. + metrics.ascent();
            const qreal lineHeight =
                textFontHeights.value(id, metrics.height()) + layout.leading / 20.;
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
                    QPointF(x, firstBaseline + line * lineHeight),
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
        } else if (hasEditTextOutlines) {
            const auto bounds = editableTextBounds.value(id, QRectF(0, 0, 240, 32)).normalized();
            const auto layout = editableTextLayouts.value(id);
            const auto emScale = fontGlyphEmScales.value(fontId, 1024.);
            const auto fontHeightTwips = textFontHeights.value(id, 11.) * 20.;
            const auto glyphScale = fontHeightTwips / std::max(1., emScale);
            const auto ascent = fontGlyphAscents.value(fontId, int(fontHeightTwips * 0.8));
            const auto advances = fontGlyphAdvances.value(fontId);
            constexpr qreal deviceInset = 2.;
            const qreal fieldLeft = bounds.left() + deviceInset + layout.leftMargin / 20.;
            const qreal fieldRight = bounds.right() - deviceInset - layout.rightMargin / 20.;
            const auto lines = editableTextLines(
                editableDisplay, editableTextWordWrap.value(id, false),
                std::max(0., fieldRight - fieldLeft),
                [&editGlyphIndex, &advances, &embeddedPaths, glyphScale](const QString &line) {
                    qreal width = 0.;
                    for (const auto character : line) {
                        const auto glyph = editGlyphIndex(character);
                        if (glyph < 0)
                            continue;
                        const auto advance = glyph < advances.size()
                                                 ? advances[glyph]
                                                 : embeddedPaths[glyph].boundingRect().width();
                        width += advance * glyphScale / 20.;
                    }
                    return width;
                });
            p.save();
            p.setClipRect(bounds, Qt::IntersectClip);
            for (int line = 0; line < lines.size(); ++line) {
                qreal textWidth = 0.;
                for (const auto character : lines[line]) {
                    const auto glyph = editGlyphIndex(character);
                    if (glyph < 0)
                        continue;
                    const auto advance = glyph < advances.size()
                                             ? advances[glyph]
                                             : embeddedPaths[glyph].boundingRect().width();
                    textWidth += advance * glyphScale / 20.;
                }
                const qreal indent = line == 0 ? layout.indent / 20. : 0.;
                const qreal lineLeft = fieldLeft + indent;
                const qreal lineAvailable = std::max(0., fieldRight - lineLeft);
                const qreal horizontalFit = textWidth > lineAvailable && textWidth > 0.
                                                ? lineAvailable / textWidth
                                                : 1.;
                qreal x = lineLeft;
                if (layout.alignment == 1)
                    x = std::max(lineLeft, fieldRight - textWidth * horizontalFit);
                else if (layout.alignment == 2)
                    x = lineLeft + std::max(0., lineAvailable - textWidth * horizontalFit) / 2.;
                qreal baseline = bounds.top() + deviceInset + ascent * glyphScale / 20.;
                baseline += line * (fontHeightTwips + layout.leading) / 20.;
                for (const auto character : lines[line]) {
                    const auto glyph = editGlyphIndex(character);
                    if (glyph < 0)
                        continue;
                    if (!embeddedPaths[glyph].isEmpty()) {
                        QTransform glyphTransform;
                        glyphTransform.translate(x, baseline);
                        glyphTransform.scale(glyphScale * horizontalFit, glyphScale);
                        p.drawPath(glyphTransform.map(embeddedPaths[glyph]));
                    }
                    const auto advance = glyph < advances.size()
                                             ? advances[glyph]
                                             : embeddedPaths[glyph].boundingRect().width();
                    x += advance * glyphScale * horizontalFit / 20.;
                }
            }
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
            p.setPen(QPen(transformedColor(QColor(255, 240, 120), colorMul, colorAdd,
                                           alphaMul, alphaAdd), 1.5));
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
                         const QString &instancePath,
                         double alphaMul, double alphaAdd) const {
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
    const auto traceInstance = NSR_TRACE_VALUE("NSR_TRACE_TIMELINE_INSTANCE");
    if (NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE") &&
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
    if (NSR_TRACE_ENABLED("NSR_TRACE_MORPH")) {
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
        if (NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE")) {
            const auto composed = p.transform();
            Logger::global().scoped("movie.draw").debug(
                "placement id=" + std::to_string(placement.id) +
                " depth=" + std::to_string(it.key()) +
                " key=" + instanceKey.toStdString() +
                " override=" + (hasOverride && overrideIt->matrix ? "y" : "n") +
                " local=" + std::to_string(localMatrix.dx()) + "," +
                std::to_string(localMatrix.dy()) +
                " composed=" + std::to_string(composed.dx()) + "," +
                std::to_string(composed.dy()) +
                " inherited=" + std::to_string(colorMul.x()) + "," +
                std::to_string(colorMul.y()) + "," + std::to_string(colorMul.z()) +
                "," + std::to_string(colorAdd.x()) + "," + std::to_string(colorAdd.y()) +
                "," + std::to_string(colorAdd.z()) +
                " own=" + std::to_string(placement.colorMul.x()) + "," +
                std::to_string(placement.colorMul.y()) + "," +
                std::to_string(placement.colorMul.z()) +
                "," + std::to_string(placement.colorAdd.x()) + "," +
                std::to_string(placement.colorAdd.y()) +
                "," + std::to_string(placement.colorAdd.z()));
        }
        if (NSR_TRACE_ENABLED("NSR_TRACE_BUTTON_RENDER") &&
            buttonAssets.contains(placement.id)) {
            const auto transform = p.transform();
            Logger::global().scoped("movie.button").debug(
                "render button=" + std::to_string(placement.id) + " tick=" +
                std::to_string(tick) + " transform=" + std::to_string(transform.m11()) + "," +
                std::to_string(transform.m12()) + "," + std::to_string(transform.m21()) + "," +
                std::to_string(transform.m22()) + "," + std::to_string(transform.dx()) + "," +
                std::to_string(transform.dy()));
        }
        const auto localAlphaMul = hasOverride && overrideIt->alpha
                                       ? *overrideIt->alpha
                                       : placement.alpha;
        const auto combinedMul = QVector3D(colorMul.x() * placement.colorMul.x(),
                                           colorMul.y() * placement.colorMul.y(),
                                           colorMul.z() * placement.colorMul.z());
        const auto combinedAdd = colorAdd + placement.colorAdd;
        const auto combinedAlphaMul = alphaMul * localAlphaMul;
        const auto combinedAlphaAdd = alphaAdd + alphaMul * placement.alphaAdd;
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
                const auto transformKey = qHash(QStringLiteral("%1,%2,%3,%4,%5,%6,%7,%8,%9")
                                                    .arg(p.transform().m11())
                                                    .arg(p.transform().m12())
                                                    .arg(p.transform().m21())
                                                    .arg(p.transform().m22())
                                                    .arg(p.transform().dx())
                                                    .arg(p.transform().dy())
                                                    .arg(p.opacity())
                                                    .arg(combinedAlphaMul)
                                                    .arg(combinedAlphaAdd));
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
                    layerPainter.setRenderHints(p.renderHints());
                    layerPainter.setRenderHint(QPainter::TextAntialiasing,
                                               p.testRenderHint(QPainter::TextAntialiasing));
                    layerPainter.setTransform(p.combinedTransform());
                    layerPainter.setOpacity(p.opacity());
                    drawCharacter(layerPainter, placement.id, childTick, recursion + 1,
                                  combinedMul, combinedAdd, frameOverrides, instanceKey,
                                  placement.morphRatio, combinedAlphaMul, combinedAlphaAdd);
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
                p.drawImage(QRectF(p.window()), filtered);
            } else {
                drawCharacter(p, placement.id, childTick, recursion + 1,
                              combinedMul, combinedAdd, frameOverrides, instanceKey,
                              placement.morphRatio, combinedAlphaMul, combinedAlphaAdd);
            }
        }
        p.restore();
    }
}
QImage Movie::render(uint64_t tick, QSize size, int asset,
                     const QHash<QString, TimelineRenderOverride> *frameOverrides,
                     const QVector<RuntimeRenderItem> &runtimeItems,
                     bool transparentBackground) const {
    if (size.width() < 1 || size.height() < 1)
        fail("Invalid render resolution");
    // StageQuality still controls coverage when the caller requests a high-DPI
    // output. Fall back to Qt vector coverage only when the requested sample
    // surface would exceed the bounded scratch-image budget.
    constexpr int64_t maxSampleSurfacePixels = 33554432;
    const auto requestedGrid = stageSampleGrid(*stageQuality, forcePointSampling);
    const auto requestedSurfacePixels = int64_t(size.width()) * requestedGrid.width() *
                                        size.height() * requestedGrid.height();
    const bool directAntialias = !forcePointSampling && stageQuality->samples() >= 4 &&
                                 requestedSurfacePixels > maxSampleSurfacePixels;
    const auto sampleGrid = directAntialias ? QSize(1, 1) : requestedGrid;
    const auto surfacePixels = int64_t(size.width()) * sampleGrid.width() *
                               size.height() * sampleGrid.height();
    if (surfacePixels > maxSampleSurfacePixels)
        fail("Invalid sampled render resolution");
    if (placementCacheSourceHash != hash || placementCacheSize != size ||
        placementCacheQuality != stageQuality->mode) {
        placementBitmapCache.clear();
        transformedBitmapCache.clear();
        transformedBitmapCacheOrder.clear();
        transformedBitmapCacheBytes = 0;
        placementCacheSourceHash = hash;
        placementCacheSize = size;
        placementCacheQuality = stageQuality->mode;
    }
    renderBudget = 20000;
    const QSize surfaceSize(size.width() * sampleGrid.width(),
                            size.height() * sampleGrid.height());
    QImage image(surfaceSize, QImage::Format_ARGB32_Premultiplied);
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
    p.setWindow(QRect(QPoint(0, 0), size));
    p.setViewport(QRect(QPoint(0, 0), surfaceSize));
    // Stage quality selects coverage and bitmap filtering before presentation.
    const bool smooth = stageQuality->smoothBitmaps();
    // Each supersample is a point; resolve the grid once after the full scene is drawn.
    p.setRenderHint(QPainter::Antialiasing, directAntialias);
    // SWF text glyphs use binary pixel-center coverage; keep Qt's glyph hint
    // separate from vector-edge antialiasing on high-density output.
    p.setRenderHint(QPainter::TextAntialiasing, false);
    p.setRenderHint(QPainter::SmoothPixmapTransform, smooth);
    QRectF bounds(swf.x, swf.y, swf.width, swf.height);
    if (asset >= 0) {
        if (shapes.contains(asset))
            bounds = shapes[asset].bounds;
        else if (images.contains(asset))
            bounds = images[asset].rect();
    }
    if (bounds.isEmpty()) {
        p.end();
        return resolveStageSamples(image, size, sampleGrid, stageQuality->linear());
    }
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
            if (NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE_RABBIT") &&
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
            p.setTransform(item.matrix, true);
            if (NSR_TRACE_ENABLED("NSR_TRACE_TIMELINE_RABBIT") &&
                (item.characterId == 71 || item.characterId == 106)) {
                const auto actual = p.transform().mapRect(characterBounds(item.characterId,
                                                                            item.frame));
                Logger::global().scoped("movie.rabbit").debug(
                    "runtime actual id=" + std::to_string(item.characterId) +
                    " name=" + item.instanceName.toStdString() + " mapped=" +
                    std::to_string(actual.x()) + "," + std::to_string(actual.y()) + "," +
                    std::to_string(actual.width()) + "x" + std::to_string(actual.height()));
            }
            drawCharacter(p, item.characterId, item.frame, 0, item.colorMul, item.colorAdd,
                          frameOverrides,
                          item.renderPath.isEmpty()
                              ? QStringLiteral("runtime:%1").arg(item.characterId)
                              : item.renderPath,
                          std::nullopt, item.alpha, item.alphaAdd);
            p.restore();
        }
    }
    p.end();
    return resolveStageSamples(image, size, sampleGrid, stageQuality->linear());
}
std::optional<uint64_t> Movie::frameIndexForLabel(const QString &label) const {
    return timeline.frameIndexForLabel(label, !actionScript3);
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
std::optional<uint64_t> Timeline::frameIndexForLabel(const QString &label,
                                                     bool caseInsensitive) const {
    if (label.isEmpty())
        return std::nullopt;
    for (auto it = labels.cbegin(); it != labels.cend(); ++it)
        if (caseInsensitive ? it.value().compare(label, Qt::CaseInsensitive) == 0
                            : it.value() == label)
            return it.key();
    return std::nullopt;
}
std::optional<uint64_t> Timeline::frameForLabel(const QString &label,
                                                bool caseInsensitive) const {
    const auto index = frameIndexForLabel(label, caseInsensitive);
    if (!index)
        return std::nullopt;
    return *index + 1;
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
