#pragma once

#include <QColor>
#include <QImage>
#include <QOpenGLWidget>
#include <QPainter>
#include <QRectF>

#include <functional>
#include <memory>

namespace argus {

class DmaBuffer;

// A rectangle with round corners, as Canvas::drawRounded draws it.
struct Rounded {
    QRectF rect;
    double radius = 0;
    QColor fill = Qt::transparent;
    // Stretched over the whole rectangle, over the fill; none if null. A buffer in the
    // graphics card's memory is drawn from where it is.
    const QImage* image = nullptr;
    const DmaBuffer* buffer = nullptr;
    // Along the inside of the edge; none if 0 wide.
    QColor border = Qt::transparent;
    double borderWidth = 0;
};

// Where something covering a whole screen, moving with every frame, is drawn: with OpenGL, by
// the graphics card, as the processor alone is too slow for it on large screens. It fills
// the widget it belongs to, under its other children, and leaves the pointer to it. What is
// drawn comes from `paint`, as a paintEvent would draw it, over nothing.
//
// With `samples`, every pixel is worked out that many times, which smooths the edges of
// whatever is drawn, at that many times the cost: on a small graphics chip with large screens,
// more than it can give. With none, edges are left sharp, and shapes with round corners are
// smooth only when drawRounded draws them.
class Canvas : public QOpenGLWidget {
public:
    Canvas(QWidget* parent, std::function<void(QPainter&)> paint, int samples = 4);
    ~Canvas() override;

    // Draws `shape` with `painter`, from within `paint`, each pixel at the edge taking as much
    // of it as covers the pixel. The painter's opacity applies; it may move and scale, but not
    // turn.
    void drawRounded(QPainter& painter, const Rounded& shape);

protected:
    void paintGL() override;

private:
    struct Gl; // the program and pictures on the graphics card
    void release();

    std::function<void(QPainter&)> m_paint;
    std::unique_ptr<Gl> m_gl;
};

} // namespace argus
