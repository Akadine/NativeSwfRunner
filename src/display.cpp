#include "display.h"

#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <algorithm>

namespace nsr {

QtDisplaySurface::QtDisplaySurface(QWidget *parent) : QWidget(parent) {
    setMinimumSize(320, 240);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    setFocusPolicy(Qt::StrongFocus);
}

void QtDisplaySurface::setInputHandler(
    std::function<void(const QString &, int, int, bool)> handler) {
    inputHandler = std::move(handler);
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

void QtDisplaySurface::paintEvent(QPaintEvent *) {
    QPainter painter(this);
    painter.fillRect(rect(), QColor("#0c1019"));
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
    painter.setRenderHint(QPainter::SmoothPixmapTransform);
    painter.drawImage(target, frame);
}

void QtDisplaySurface::mousePressEvent(QMouseEvent *event) {
    setFocus();
    if (inputHandler)
        inputHandler("mouse", event->position().x(), event->position().y(), true);
}

void QtDisplaySurface::mouseReleaseEvent(QMouseEvent *event) {
    if (inputHandler)
        inputHandler("mouse", event->position().x(), event->position().y(), false);
}

void QtDisplaySurface::mouseMoveEvent(QMouseEvent *event) {
    if (inputHandler)
        inputHandler("mousemove", event->position().x(), event->position().y(), false);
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

} // namespace nsr
