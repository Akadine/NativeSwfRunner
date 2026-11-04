#pragma once

#include <QColor>
#include <QImage>

namespace nsr {

QImage renderBlurFilter(const QImage &source, int radius);
QImage renderGlowFilter(const QImage &source, QColor color, int radius);
QImage renderDropShadowFilter(const QImage &source, QColor color, int distance, int radius);

} // namespace nsr
