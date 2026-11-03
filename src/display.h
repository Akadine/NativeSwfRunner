#pragma once

#include <QImage>
#include <QWidget>
#include <functional>

namespace nsr {

// The runner talks to the game screen through this small surface contract.
// A nested canvas, terminal renderer, or remote view can replace the Qt
// implementation without changing Movie or Session.
class DisplaySurface {
  public:
    virtual ~DisplaySurface() = default;
    virtual void present(const QImage &frame) = 0;
    virtual void showMessage(const QString &message) = 0;
    virtual void setInputHandler(std::function<void(const QString &, int, int, bool)> handler) = 0;
};

class QtDisplaySurface final : public QWidget, public DisplaySurface {
  public:
    explicit QtDisplaySurface(QWidget *parent = nullptr);
    void present(const QImage &frame) override;
    void showMessage(const QString &message) override;
    void setInputHandler(std::function<void(const QString &, int, int, bool)> handler) override;
    QPoint framePoint(const QPoint &widgetPoint) const;

  protected:
    void paintEvent(QPaintEvent *) override;
    void mousePressEvent(QMouseEvent *) override;
    void mouseReleaseEvent(QMouseEvent *) override;
    void mouseMoveEvent(QMouseEvent *) override;
    void keyPressEvent(QKeyEvent *) override;
    void keyReleaseEvent(QKeyEvent *) override;

  private:
    QImage frame;
    QString message = "Open a SWF to begin";
    std::function<void(const QString &, int, int, bool)> inputHandler;
};

} // namespace nsr
