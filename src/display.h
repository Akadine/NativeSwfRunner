#pragma once

#include <QImage>
#include <QColor>
#include <QRectF>
#include <QSizeF>
#include <QTimer>
#include <QWidget>
#include <functional>

namespace nsr {

/** The four desktop display transforms for a native-size SWF stage image. */
enum class DisplayScaleMode {
    Unscaled,
    ZoomToFit,
    StretchToFit,
    CropToFit,
};

/** Calculate the centered image rectangle used by both painting and hit mapping. */
QRectF displayTargetRect(QSizeF stageSize, QSizeF viewportSize, DisplayScaleMode mode);

// The runner talks to the game screen through this small surface contract.
// A nested canvas, terminal renderer, or remote view can replace the Qt
// implementation without changing Movie or AvmSession.
class DisplaySurface {
  public:
    virtual ~DisplaySurface() = default;
    virtual void present(const QImage &frame) = 0;
    virtual void showMessage(const QString &message) = 0;
    virtual void setInteractivePointer(bool interactive) = 0;
    virtual void setInputHandler(
        std::function<void(const QString &, int, int, bool, int)> handler) = 0;
    virtual void setFocusHandler(std::function<void(bool)> handler) = 0;
    virtual QPoint framePoint(const QPoint &widgetPoint) const = 0;
};

class QtDisplaySurface final : public QWidget, public DisplaySurface {
  public:
    explicit QtDisplaySurface(QWidget *parent = nullptr);
    void present(const QImage &frame) override;
    void showMessage(const QString &message) override;
    void setInteractivePointer(bool interactive) override;
    void setPausedOverlay(bool paused);
    void setScaleMode(DisplayScaleMode mode);
    void setLetterbox(bool enabled);
    void setStageBackgroundColor(const QColor &color);
    void setInputHandler(
        std::function<void(const QString &, int, int, bool, int)> handler) override;
    void setFocusHandler(std::function<void(bool)> handler) override;
    QPoint framePoint(const QPoint &widgetPoint) const override;

  protected:
    void paintEvent(QPaintEvent *) override;
    void mousePressEvent(QMouseEvent *) override;
    void mouseReleaseEvent(QMouseEvent *) override;
    void mouseMoveEvent(QMouseEvent *) override;
    void keyPressEvent(QKeyEvent *) override;
    void keyReleaseEvent(QKeyEvent *) override;
    void focusInEvent(QFocusEvent *) override;
    void focusOutEvent(QFocusEvent *) override;

  private:
    QImage frame;
    QString message = "Open a SWF to begin";
    bool pausedOverlay = false;
    DisplayScaleMode scaleMode = DisplayScaleMode::ZoomToFit;
    bool letterbox = true;
    QColor stageBackground = Qt::black;
    std::function<void(const QString &, int, int, bool, int)> inputHandler;
    std::function<void(bool)> focusHandler;
    QTimer mouseMoveThrottle;
    QPoint pendingMouseMove;
    bool hasPendingMouseMove = false;
};

} // namespace nsr
