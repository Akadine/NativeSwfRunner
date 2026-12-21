#pragma once

#include <QPointF>
#include <QSize>
#include <QString>
#include <algorithm>
#include <cmath>
#include <limits>

namespace nsr {

inline constexpr double workerDefaultScaleFactor = 2.25;

/** Parses the optional physical-pixel scale, falling back to the desktop default. */
inline double workerScaleFactorFromValue(const QString &value) {
    bool ok = false;
    const auto scaleFactor = value.toDouble(&ok);
    return ok && std::isfinite(scaleFactor) && scaleFactor > 0.
               ? scaleFactor
               : workerDefaultScaleFactor;
}

/** Use the live display's pixel density without scaling up to the full widget size. */
inline double workerGuiScaleFactor(double devicePixelRatio) {
    return std::isfinite(devicePixelRatio) && devicePixelRatio > 0.
               ? std::min(devicePixelRatio, workerDefaultScaleFactor)
               : 1.;
}

/** Converts a logical worker viewport to rounded physical-pixel dimensions. */
inline QSize workerViewportForScale(QSize logicalSize, double scaleFactor) {
    if (logicalSize.width() < 1 || logicalSize.height() < 1 ||
        !std::isfinite(scaleFactor) || scaleFactor <= 0.)
        return {};
    const auto scaledDimension = [scaleFactor](int dimension) {
        const auto rounded = std::round(double(dimension) * scaleFactor);
        if (!std::isfinite(rounded) || rounded > std::numeric_limits<int>::max())
            return 0;
        return std::max(1, int(rounded));
    };
    const auto width = scaledDimension(logicalSize.width());
    const auto height = scaledDimension(logicalSize.height());
    return width > 0 && height > 0 ? QSize(width, height) : QSize();
}

/** Maps stage-space input coordinates into the worker's physical viewport. */
inline QPointF workerInputPointForScale(QPointF logicalPoint, double scaleFactor) {
    return {logicalPoint.x() * scaleFactor, logicalPoint.y() * scaleFactor};
}

} // namespace nsr
