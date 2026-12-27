#include "display.h"

#include <QKeyEvent>
#include <QFocusEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <algorithm>
#include <cmath>

namespace nsr {

QRectF displayTargetRect(QSizeF stageSize, QSizeF viewportSize, DisplayScaleMode mode) {
    if (stageSize.width() <= 0. || stageSize.height() <= 0. ||
        viewportSize.width() <= 0. || viewportSize.height() <= 0.)
        return {};
    if (mode == DisplayScaleMode::StretchToFit)
        return QRectF(QPointF(0, 0), viewportSize);
    const auto scale = mode == DisplayScaleMode::Unscaled
                           ? 1.
                           : mode == DisplayScaleMode::CropToFit
                                 ? std::max(viewportSize.width() / stageSize.width(),
                                            viewportSize.height() / stageSize.height())
                                 : std::min(viewportSize.width() / stageSize.width(),
                                            viewportSize.height() / stageSize.height());
    const QSizeF targetSize(stageSize.width() * scale, stageSize.height() * scale);
    return QRectF(QPointF((viewportSize.width() - targetSize.width()) / 2.,
                          (viewportSize.height() - targetSize.height()) / 2.),
                  targetSize);
}

/**
 * Preserve the character a physical key event typed for Flash `keyPress`
 * conditions, which are case-sensitive. Qt's `key()` is an identity code and
 * reports letters uppercase even when `text()` is lowercase. Special keys do
 * not have printable text, so keep their numeric Qt identity for the shared
 * host-key decoder. Space uses its named token because a literal blank would
 * be trimmed before the shared decoder could map Flash key code 32.
 * @param event Physical Qt keyboard event.
 * @return A portable typed-character token or a numeric Qt key token.
 */
static QString keyInputToken(const QKeyEvent &event) {
    if (event.key() == Qt::Key_Space)
        return QStringLiteral("SPACE");
    const auto text = event.text();
    if (text.size() == 1 && text.front().unicode() >= 0x20 &&
        text.front().unicode() <= 0x7e)
        return text;
    return QString::number(event.key());
}

/**
 * Decide whether a Qt key press also carries actual text for an EditText.
 * Control/Alt/Meta shortcuts are not text; AltGr remains eligible so layouts
 * that use it to type a printable character continue to work.
 * @param event Physical Qt keyboard event.
 * @return True when a separate `text:` input should be sent.
 */
static bool hasPrintableTextInput(const QKeyEvent &event) {
    const auto modifiers = event.modifiers();
    const bool groupSwitch = modifiers.testFlag(Qt::GroupSwitchModifier);
    if (!groupSwitch &&
        int(modifiers & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier)) != 0)
        return false;
    const auto text = event.text();
    return !text.isEmpty() &&
           std::all_of(text.cbegin(), text.cend(), [](QChar character) {
               return character.isPrint();
           });
}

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
            inputHandler("mousemove", point.x(), point.y(), false, 0);
    });
}

void QtDisplaySurface::setInputHandler(
    std::function<void(const QString &, int, int, bool, int)> handler) {
    inputHandler = std::move(handler);
}

void QtDisplaySurface::setFocusHandler(std::function<void(bool)> handler) {
    focusHandler = std::move(handler);
}

QPoint QtDisplaySurface::framePoint(const QPoint &widgetPoint) const {
    if (frame.isNull() || width() <= 0 || height() <= 0)
        return widgetPoint;
    const auto target = displayTargetRect(frame.size(), size(), scaleMode);
    if (target.isEmpty())
        return widgetPoint;
    const auto sourceX = std::floor((widgetPoint.x() - target.left()) * frame.width() /
                                    target.width());
    const auto sourceY = std::floor((widgetPoint.y() - target.top()) * frame.height() /
                                    target.height());
    return QPoint(std::clamp(int(sourceX), 0, frame.width() - 1),
                  std::clamp(int(sourceY), 0, frame.height() - 1));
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

void QtDisplaySurface::setInteractivePointer(bool interactive) {
    if (interactive)
        setCursor(Qt::PointingHandCursor);
    else
        unsetCursor();
}

void QtDisplaySurface::setScaleMode(DisplayScaleMode mode) {
    if (scaleMode == mode)
        return;
    scaleMode = mode;
    update();
}

void QtDisplaySurface::setLetterbox(bool enabled) {
    if (letterbox == enabled)
        return;
    letterbox = enabled;
    update();
}

void QtDisplaySurface::setStageBackgroundColor(const QColor &color) {
    if (stageBackground == color)
        return;
    stageBackground = color;
    update();
}

void QtDisplaySurface::paintEvent(QPaintEvent *) {
    QPainter painter(this);
    painter.fillRect(rect(), letterbox ? Qt::black : stageBackground);
    if (frame.isNull()) {
        painter.setPen(QColor("#9facbf"));
        auto textFont = font();
        textFont.setPointSize(17);
        painter.setFont(textFont);
        painter.drawText(rect().adjusted(28, 28, -28, -28), Qt::AlignCenter | Qt::TextWordWrap,
                         message);
        return;
    }
    const auto target = displayTargetRect(frame.size(), size(), scaleMode);
    // Scale the already-rendered stage with filtered sampling. Nearest-neighbor
    // presentation made fractional window/HiDPI scaling visibly blocky; this is
    // a display transform only and does not change SWF StageQuality rendering.
    painter.setRenderHint(QPainter::SmoothPixmapTransform, true);
    painter.drawImage(target, frame);
    if (pausedOverlay) {
        auto textFont = font();
        textFont.setBold(true);
        textFont.setPixelSize(std::clamp(int(target.height() / 9.), 28, 72));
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
        inputHandler("mouse", event->position().x(), event->position().y(), true, 0);
}

void QtDisplaySurface::mouseReleaseEvent(QMouseEvent *event) {
    if (inputHandler)
        inputHandler("mouse", event->position().x(), event->position().y(), false, 0);
}

void QtDisplaySurface::mouseMoveEvent(QMouseEvent *event) {
    const QPoint point(event->position().x(), event->position().y());
    if (mouseMoveThrottle.isActive()) {
        pendingMouseMove = point;
        hasPendingMouseMove = true;
        return;
    }
    if (inputHandler)
        inputHandler("mousemove", point.x(), point.y(), false, 0);
    mouseMoveThrottle.start();
}

void QtDisplaySurface::keyPressEvent(QKeyEvent *event) {
    if (inputHandler) {
        // Forward OS repeats as key transitions too, matching Ruffle's desktop
        // frontend. EditText still receives printable text as a separate event.
        inputHandler("key:" + keyInputToken(*event), 0, 0, true,
                     int(event->modifiers()));
        if (hasPrintableTextInput(*event))
            inputHandler("text:" + event->text(), 0, 0, true,
                         int(event->modifiers()));
    }
    event->accept();
}

void QtDisplaySurface::keyReleaseEvent(QKeyEvent *event) {
    if (inputHandler)
        inputHandler("key:" + keyInputToken(*event), 0, 0, false,
                     int(event->modifiers()));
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
