#include "display.h"

#include <QKeyEvent>
#include <QFocusEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <algorithm>

namespace nsr {

QtDisplaySurface::QtDisplaySurface(QWidget *parent) : QWidget(parent) {
    setMinimumSize(320, 240);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    setFocusPolicy(Qt::StrongFocus);
    setMouseTracking(true);
    mouseMoveThrottle.setSingleShot(true);
    mouseMoveThrottle.setInterval(16);
    connect(&mouseMoveThrottle, &QTimer::timeout, this, [this] {
        if (!hasPendingMouseMove)
            return;
        const auto point = pendingMouseMove;
        hasPendingMouseMove = false;
        if (inputHandler)
            inputHandler("mousemove", point.x(), point.y(), false);
    });
}

void QtDisplaySurface::setInputHandler(
    std::function<void(const QString &, int, int, bool)> handler) {
    inputHandler = std::move(handler);
}

void QtDisplaySurface::setFocusHandler(std::function<void(bool)> handler) {
    focusHandler = std::move(handler);
}

QPoint QtDisplaySurface::framePoint(const QPoint &widgetPoint) const {
    if (frame.isNull() || width() <= 0 || height() <= 0)
        return widgetPoint;
    const auto targetSize = frame.size().scaled(size(), Qt::KeepAspectRatio);
    const QRect target(
        QPoint((width() - targetSize.width()) / 2, (height() - targetSize.height()) / 2),
        targetSize);
    return QPoint(std::clamp(widgetPoint.x() - target.left(), 0, target.width() - 1) *
                      frame.width() / std::max(1, target.width()),
                  std::clamp(widgetPoint.y() - target.top(), 0, target.height() - 1) *
                      frame.height() / std::max(1, target.height()));
}

void QtDisplaySurface::present(const QImage &nextFrame) {
    frame = nextFrame;
    update();
}

void QtDisplaySurface::showMessage(const QString &nextMessage) {
    message = nextMessage;
    frame = {};
    update();
}

void QtDisplaySurface::setPausedOverlay(bool paused) {
    if (pausedOverlay == paused)
        return;
    pausedOverlay = paused;
    update();
}

void QtDisplaySurface::setDisplayAntiAliasing(bool enabled) {
    if (displayAntiAliasing == enabled)
        return;
    displayAntiAliasing = enabled;
    update();
}

void QtDisplaySurface::paintEvent(QPaintEvent *) {
    QPainter painter(this);
    painter.fillRect(rect(), Qt::black);
    if (frame.isNull()) {
        painter.setPen(QColor("#9facbf"));
        auto textFont = font();
        textFont.setPointSize(17);
        painter.setFont(textFont);
        painter.drawText(rect().adjusted(28, 28, -28, -28), Qt::AlignCenter | Qt::TextWordWrap,
                         message);
        return;
    }
    auto targetSize = frame.size().scaled(this->size(), Qt::KeepAspectRatio);
    QRect target(QPoint((width() - targetSize.width()) / 2, (height() - targetSize.height()) / 2),
                 targetSize);
    painter.setRenderHint(QPainter::SmoothPixmapTransform, displayAntiAliasing);
    painter.drawImage(target, frame);
    if (pausedOverlay) {
        auto textFont = font();
        textFont.setBold(true);
        textFont.setPixelSize(std::clamp(target.height() / 9, 28, 72));
        const QString label = "NSR PAUSED";
        QFontMetrics metrics(textFont);
        const QRect textRect = metrics.boundingRect(label);
        const QPoint origin(target.center().x() - textRect.width() / 2,
                            target.center().y() + textRect.height() / 3);
        QPainterPath path;
        path.addText(origin, textFont, label);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(QPen(Qt::white, std::max(3, textFont.pixelSize() / 12),
                            Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        painter.setBrush(QColor("#0878ff"));
        painter.drawPath(path);
    }
}

void QtDisplaySurface::mousePressEvent(QMouseEvent *event) {
    setFocus();
    // setFocus() emits no FocusIn event when the widget already owns Qt's
    // child focus but the session lost application focus. Reconcile session
    // input state on the actual canvas press before dispatching the click.
    if (focusHandler)
        focusHandler(true);
    if (inputHandler)
        inputHandler("mouse", event->position().x(), event->position().y(), true);
}

void QtDisplaySurface::mouseReleaseEvent(QMouseEvent *event) {
    if (inputHandler)
        inputHandler("mouse", event->position().x(), event->position().y(), false);
}

void QtDisplaySurface::mouseMoveEvent(QMouseEvent *event) {
    const QPoint point(event->position().x(), event->position().y());
    if (mouseMoveThrottle.isActive()) {
        pendingMouseMove = point;
        hasPendingMouseMove = true;
        return;
    }
    if (inputHandler)
        inputHandler("mousemove", point.x(), point.y(), false);
    mouseMoveThrottle.start();
}

void QtDisplaySurface::keyPressEvent(QKeyEvent *event) {
    if (inputHandler)
        inputHandler("key:" + QString::number(event->key()), 0, 0, true);
    event->accept();
}

void QtDisplaySurface::keyReleaseEvent(QKeyEvent *event) {
    if (inputHandler)
        inputHandler("key:" + QString::number(event->key()), 0, 0, false);
    event->accept();
}

void QtDisplaySurface::focusInEvent(QFocusEvent *event) {
    QWidget::focusInEvent(event);
    if (focusHandler)
        focusHandler(true);
}

void QtDisplaySurface::focusOutEvent(QFocusEvent *event) {
    QWidget::focusOutEvent(event);
    if (focusHandler)
        focusHandler(false);
}

} // namespace nsr
