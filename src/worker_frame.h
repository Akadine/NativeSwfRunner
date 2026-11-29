#pragma once

#include <QByteArray>
#include <QImage>
#include <QString>

namespace nsr {

/** Legacy frame format: a @FRAME payload containing a PNG image. */
inline constexpr const char *workerPngFrameFormat = "png-binary";

/**
 * Fast frame format: a @FRAME payload containing tightly packed RGBA8888 pixels.
 * @remarks PNG compression costs tens of milliseconds per movie frame at desktop sizes. Raw
 *          pixels keep the GUI protocol bounded by the pipe and the canvas paint instead, so a
 *          26 FPS movie can present each simulated frame. The worker and client ship in one binary.
 */
inline constexpr const char *workerRawFrameFormat = "raw-rgba8888";

enum class WorkerFrameFormat {
    Png,
    RawRgba8888,
};

/**
 * Resolve a negotiated frame-format name.
 * @param name Protocol name from `negotiate` or `frame`.
 * @param format Destination for the resolved format.
 * @return Whether the name is supported.
 */
inline bool workerFrameFormatFromName(const QString &name, WorkerFrameFormat &format) {
    if (name == QLatin1String(workerPngFrameFormat)) {
        format = WorkerFrameFormat::Png;
        return true;
    }
    if (name == QLatin1String(workerRawFrameFormat)) {
        format = WorkerFrameFormat::RawRgba8888;
        return true;
    }
    return false;
}

/**
 * Get the protocol name for a frame format.
 * @param format Frame format to name.
 * @return The name understood by both ends of the worker protocol.
 */
inline const char *workerFrameFormatName(WorkerFrameFormat format) {
    return format == WorkerFrameFormat::RawRgba8888 ? workerRawFrameFormat
                                                     : workerPngFrameFormat;
}

/**
 * Calculate the payload size of a raw frame.
 * @param width Image width in pixels.
 * @param height Image height in pixels.
 * @return Byte count, or zero when the dimensions are invalid or too large.
 */
inline qsizetype workerRawFrameByteCount(int width, int height) {
    if (width <= 0 || height <= 0 || width > 4096 || height > 4096)
        return 0;
    return qsizetype(width) * qsizetype(height) * 4;
}

struct WorkerRawFrame {
    QByteArray bytes;
    int width = 0;
    int height = 0;
};

/**
 * Convert a rendered image into the raw worker payload.
 * @param image Rendered frame in any Qt pixel format.
 * @return Tightly packed RGBA8888 bytes and their dimensions.
 */
inline WorkerRawFrame workerEncodeRawFrame(const QImage &image) {
    const auto rgba = image.convertToFormat(QImage::Format_RGBA8888);
    return {QByteArray(reinterpret_cast<const char *>(rgba.constBits()), rgba.sizeInBytes()),
            rgba.width(), rgba.height()};
}

/**
 * Reconstruct a deep-copy image from a raw worker payload.
 * @param bytes RGBA8888 payload.
 * @param width Image width in pixels.
 * @param height Image height in pixels.
 * @return Owned image, or a null image when the payload size does not match the dimensions.
 */
inline QImage workerDecodeRawFrame(const QByteArray &bytes, int width, int height) {
    if (workerRawFrameByteCount(width, height) != bytes.size())
        return {};
    const QImage image(reinterpret_cast<const uchar *>(bytes.constData()), width, height,
                       qsizetype(width) * 4, QImage::Format_RGBA8888);
    return image.copy();
}

/**
 * Decode a worker frame payload.
 * @param bytes @FRAME payload.
 * @param format Format declared by the worker.
 * @param width Image width in pixels, used only by raw frames.
 * @param height Image height in pixels, used only by raw frames.
 * @return Owned image, or a null image when decoding fails.
 */
inline QImage workerDecodeFrame(const QByteArray &bytes, WorkerFrameFormat format, int width,
                                int height) {
    if (format == WorkerFrameFormat::RawRgba8888)
        return workerDecodeRawFrame(bytes, width, height);
    return QImage::fromData(bytes, "PNG");
}

} // namespace nsr
