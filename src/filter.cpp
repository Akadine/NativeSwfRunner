#include "filter.h"

#include <QPainter>

namespace nsr {

QImage renderBlurFilter(const QImage &source, int radius) {
    if (source.isNull() || radius <= 0)
        return source;
    const auto factor = std::max(1, radius / 2);
    const auto reduced = source.scaled(std::max(1, source.width() / factor),
                                       std::max(1, source.height() / factor), Qt::IgnoreAspectRatio,
                                       Qt::SmoothTransformation);
    return reduced.scaled(source.size(), Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
}

QImage renderGlowFilter(const QImage &source, QColor color, int radius) {
    if (source.isNull())
        return source;
    auto result = renderBlurFilter(source, radius);
    QImage tint(result.size(), QImage::Format_ARGB32_Premultiplied);
    tint.fill(Qt::transparent);
    for (int y = 0; y < tint.height(); ++y)
        for (int x = 0; x < tint.width(); ++x) {
            auto pixel = color;
            pixel.setAlphaF(result.pixelColor(x, y).alphaF() * color.alphaF());
            tint.setPixelColor(x, y, pixel);
        }
    QPainter painter(&result);
    painter.setCompositionMode(QPainter::CompositionMode_SourceOver);
    painter.setOpacity(color.alphaF());
    painter.drawImage(0, 0, tint);
    painter.drawImage(0, 0, source);
    return result;
}

QImage renderDropShadowFilter(const QImage &source, QColor color, int distance, int radius) {
    if (source.isNull())
        return source;
    auto result = renderBlurFilter(source, radius);
    QImage shadow(result.size(), QImage::Format_ARGB32_Premultiplied);
    shadow.fill(Qt::transparent);
    QPainter shadowPainter(&shadow);
    shadowPainter.setCompositionMode(QPainter::CompositionMode_Source);
    shadowPainter.setOpacity(color.alphaF());
    shadowPainter.drawImage(distance, distance, result);
    QPainter painter(&result);
    painter.setCompositionMode(QPainter::CompositionMode_DestinationOver);
    painter.drawImage(0, 0, shadow);
    painter.drawImage(0, 0, source);
    return result;
}

} // namespace nsr
