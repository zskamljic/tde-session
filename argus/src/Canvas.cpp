#include "Canvas.hpp"

#include "Dmabuf.hpp"

#include <QLoggingCategory>
#include <QOpenGLBuffer>
#include <QOpenGLContext>
#include <QOpenGLFunctions>
#include <QOpenGLShaderProgram>
#include <QOpenGLVertexArrayObject>
#include <QSurfaceFormat>
#include <qopenglcontext_platform.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <drm_fourcc.h>

#include <algorithm>
#include <array>
#include <unordered_map>

Q_LOGGING_CATEGORY(lcCanvas, "tde.argus.canvas")

namespace argus {
namespace {

// Corners in pixels of the screen, from its top left.
// glEGLImageTargetTexture2DOES, from OES_EGL_image, whose header does not go with Qt's.
using ImageTextureFunction = void (*)(GLenum target, void* image);

const char* const VertexShader = R"(
attribute vec2 position;
uniform vec2 viewport;
uniform vec2 centre;
varying vec2 local;
void main()
{
    local = position - centre;
    gl_Position = vec4(position.x / viewport.x * 2.0 - 1.0, 1.0 - position.y / viewport.y * 2.0, 0.0, 1.0);
}
)";

// How far each pixel is from the edge of the shape tells how much of it the shape covers.
const char* const FragmentShader = R"(
#ifdef GL_ES
#ifdef GL_FRAGMENT_PRECISION_HIGH
precision highp float;
#else
precision mediump float;
#endif
#endif
varying vec2 local;
uniform vec2 halfSize;
uniform float radius;
uniform float border;
uniform vec4 fill;
uniform vec4 edge;
uniform float textured;
uniform sampler2D image;
uniform float opacity;
void main()
{
    vec2 q = abs(local) - halfSize + radius;
    float d = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - radius;
    float covered = clamp(0.5 - d, 0.0, 1.0);
    vec4 body = fill;
    if (textured > 0.5) {
        vec4 picture = texture2D(image, (local + halfSize) / (2.0 * halfSize));
        body = picture + body * (1.0 - picture.a);
    }
    if (border > 0.0)
        body = mix(edge, body, clamp(0.5 - (d + border), 0.0, 1.0));
    gl_FragColor = body * (covered * opacity);
}
)";

std::array<float, 4> premultiplied(const QColor& color)
{
    const float alpha = float(color.alphaF());
    return {float(color.redF()) * alpha, float(color.greenF()) * alpha, float(color.blueF()) * alpha, alpha};
}

} // namespace

struct Canvas::Gl : QOpenGLFunctions {
    struct Texture {
        GLuint id = 0;
        EGLImageKHR image = EGL_NO_IMAGE_KHR; // for buffers of the graphics card
        int idle = 0; // frames drawn without it
    };
    // Pictures not drawn for this many frames are let go of. Live pictures take turns in two
    // buffers, each drawn every other frame.
    static constexpr int Patience = 3;

    QOpenGLShaderProgram program;
    QOpenGLBuffer corners {QOpenGLBuffer::VertexBuffer};
    QOpenGLVertexArrayObject layout;
    bool valid = false;
    // The pictures drawn, by their cacheKey, kept from one frame to the next while drawn.
    std::unordered_map<qint64, Texture> textures;
    // Buffers of the graphics card, by their id: the texture reads the buffer itself, so
    // what is copied into it later shows without anything done here.
    std::unordered_map<quint64, Texture> buffers;
    EGLDisplay display = EGL_NO_DISPLAY;
    PFNEGLCREATEIMAGEKHRPROC createImage = nullptr;
    PFNEGLDESTROYIMAGEKHRPROC destroyImage = nullptr;
    ImageTextureFunction imageTexture = nullptr;

    explicit Gl(QOpenGLContext* context)
    {
        initializeOpenGLFunctions();
        if (auto* egl = context->nativeInterface<QNativeInterface::QEGLContext>()) {
            display = egl->display();
            createImage = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(eglGetProcAddress("eglCreateImageKHR"));
            destroyImage = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(eglGetProcAddress("eglDestroyImageKHR"));
            imageTexture = reinterpret_cast<ImageTextureFunction>(eglGetProcAddress("glEGLImageTargetTexture2DOES"));
        }
        valid = program.addShaderFromSourceCode(QOpenGLShader::Vertex, VertexShader)
            && program.addShaderFromSourceCode(QOpenGLShader::Fragment, FragmentShader)
            && (program.bindAttributeLocation("position", 0), program.link());
        if (!valid)
            qCWarning(lcCanvas) << "cannot draw round shapes:" << program.log();
        corners.create();
        layout.create();
    }

    ~Gl()
    {
        for (auto& [key, texture] : textures)
            forget(texture);
        for (auto& [key, texture] : buffers)
            forget(texture);
    }

    void forget(Texture& texture)
    {
        glDeleteTextures(1, &texture.id);
        if (texture.image != EGL_NO_IMAGE_KHR && destroyImage)
            destroyImage(display, texture.image);
    }

    static void setFiltering(QOpenGLFunctions& gl)
    {
        gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }

    // 0 when the buffer cannot be read.
    GLuint texture(const DmaBuffer& buffer)
    {
        auto [it, added] = buffers.try_emplace(buffer.id());
        it->second.idle = 0;
        if (!added || !createImage || !imageTexture)
            return it->second.id;
        std::vector<EGLint> attributes {EGL_WIDTH, buffer.size().width(), EGL_HEIGHT, buffer.size().height(),
            EGL_LINUX_DRM_FOURCC_EXT, EGLint(buffer.format())};
        static constexpr std::array<std::array<EGLint, 5>, 4> PlaneKeys {{
            {EGL_DMA_BUF_PLANE0_FD_EXT, EGL_DMA_BUF_PLANE0_OFFSET_EXT, EGL_DMA_BUF_PLANE0_PITCH_EXT,
                EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT},
            {EGL_DMA_BUF_PLANE1_FD_EXT, EGL_DMA_BUF_PLANE1_OFFSET_EXT, EGL_DMA_BUF_PLANE1_PITCH_EXT,
                EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT},
            {EGL_DMA_BUF_PLANE2_FD_EXT, EGL_DMA_BUF_PLANE2_OFFSET_EXT, EGL_DMA_BUF_PLANE2_PITCH_EXT,
                EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT},
            {EGL_DMA_BUF_PLANE3_FD_EXT, EGL_DMA_BUF_PLANE3_OFFSET_EXT, EGL_DMA_BUF_PLANE3_PITCH_EXT,
                EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT},
        }};
        const uint64_t modifier = buffer.modifier();
        for (size_t i = 0; i < std::min(buffer.planes().size(), PlaneKeys.size()); ++i) {
            const DmaBuffer::Plane& plane = buffer.planes()[i];
            attributes.insert(attributes.end(),
                {PlaneKeys[i][0], plane.fd, PlaneKeys[i][1], EGLint(plane.offset), PlaneKeys[i][2],
                    EGLint(plane.stride)});
            if (modifier != DRM_FORMAT_MOD_INVALID) {
                attributes.insert(attributes.end(),
                    {PlaneKeys[i][3], EGLint(modifier & 0xffffffff), PlaneKeys[i][4], EGLint(modifier >> 32)});
            }
        }
        attributes.push_back(EGL_NONE);
        it->second.image = createImage(display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attributes.data());
        if (it->second.image == EGL_NO_IMAGE_KHR) {
            qCWarning(lcCanvas) << "cannot read a buffer of the graphics card, error" << Qt::hex << eglGetError();
            return 0;
        }
        glGenTextures(1, &it->second.id);
        glBindTexture(GL_TEXTURE_2D, it->second.id);
        setFiltering(*this);
        imageTexture(GL_TEXTURE_2D, it->second.image);
        qCDebug(lcCanvas) << "drawing from a buffer of the graphics card of" << buffer.size();
        return it->second.id;
    }

    GLuint texture(const QImage& image)
    {
        auto [it, added] = textures.try_emplace(image.cacheKey());
        it->second.idle = 0;
        if (!added)
            return it->second.id;
        // In the order the graphics card reads, the colours already weighed by how opaque they
        // are, as they are blended.
        const QImage pixels = image.convertToFormat(QImage::Format_RGBA8888_Premultiplied);
        glGenTextures(1, &it->second.id);
        glBindTexture(GL_TEXTURE_2D, it->second.id);
        setFiltering(*this);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, pixels.width(), pixels.height(), 0, GL_RGBA, GL_UNSIGNED_BYTE,
            pixels.constBits());
        return it->second.id;
    }

    // Lets go of the pictures not drawn for a while.
    void sweep()
    {
        const auto stale = [this](auto& entry) {
            if (++entry.second.idle <= Patience)
                return false;
            forget(entry.second);
            return true;
        };
        std::erase_if(textures, stale);
        std::erase_if(buffers, stale);
    }
};

Canvas::Canvas(QWidget* parent, std::function<void(QPainter&)> paint, int samples)
    : QOpenGLWidget(parent)
    , m_paint(std::move(paint))
{
    QSurfaceFormat format = QSurfaceFormat::defaultFormat();
    format.setAlphaBufferSize(8);
    format.setSamples(samples);
    setFormat(format);
    setAttribute(Qt::WA_TransparentForMouseEvents);
    lower();
}

Canvas::~Canvas()
{
    if (!context())
        return;
    // The context outlives this part of the widget by a little; it must not call back.
    disconnect(context(), nullptr, this, nullptr);
    if (m_gl) {
        makeCurrent();
        m_gl.reset();
        doneCurrent();
    }
}

void Canvas::release()
{
    // The context goes, and what was made in it with it; it is made again for the next frame.
    makeCurrent();
    m_gl.reset();
    doneCurrent();
}

void Canvas::paintGL()
{
    QPainter painter(this);
    painter.setCompositionMode(QPainter::CompositionMode_Source);
    painter.fillRect(rect(), Qt::transparent);
    painter.setCompositionMode(QPainter::CompositionMode_SourceOver);
    m_paint(painter);
    painter.end();
    if (m_gl)
        m_gl->sweep();
}

void Canvas::drawRounded(QPainter& painter, const Rounded& shape)
{
    const QTransform transform = painter.deviceTransform();
    const QRectF rect = transform.mapRect(shape.rect);
    if (rect.isEmpty())
        return;
    const double scale = transform.m11();
    const double radius = std::clamp(shape.radius * scale, 0.0, std::min(rect.width(), rect.height()) / 2);

    painter.beginNativePainting();
    if (!m_gl) {
        m_gl = std::make_unique<Gl>(context());
        connect(context(), &QOpenGLContext::aboutToBeDestroyed, this, &Canvas::release, Qt::UniqueConnection);
    }
    Gl& gl = *m_gl;
    if (gl.valid) {
        GLint viewport[4] {};
        gl.glGetIntegerv(GL_VIEWPORT, viewport);
        // A pixel more all round, for the edge to fade over.
        const QRectF area = rect.adjusted(-1, -1, 1, 1);
        const std::array<float, 8> corners {float(area.left()), float(area.top()), float(area.right()),
            float(area.top()), float(area.left()), float(area.bottom()), float(area.right()), float(area.bottom())};

        QOpenGLVertexArrayObject::Binder binder(&gl.layout);
        gl.corners.bind();
        gl.corners.allocate(corners.data(), int(sizeof(corners)));
        gl.glEnableVertexAttribArray(0);
        gl.glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);

        gl.program.bind();
        gl.program.setUniformValue("viewport", float(viewport[2]), float(viewport[3]));
        gl.program.setUniformValue("centre", rect.center());
        gl.program.setUniformValue("halfSize", rect.size() / 2);
        gl.program.setUniformValue("radius", float(radius));
        gl.program.setUniformValue("border", float(shape.borderWidth * scale));
        const auto fill = premultiplied(shape.fill);
        const auto edge = premultiplied(shape.border);
        gl.program.setUniformValue("fill", fill[0], fill[1], fill[2], fill[3]);
        gl.program.setUniformValue("edge", edge[0], edge[1], edge[2], edge[3]);
        gl.program.setUniformValue("opacity", float(painter.opacity()));
        GLuint texture = 0;
        if (shape.buffer)
            texture = gl.texture(*shape.buffer);
        else if (shape.image && !shape.image->isNull())
            texture = gl.texture(*shape.image);
        gl.program.setUniformValue("textured", texture ? 1.0f : 0.0f);
        gl.glActiveTexture(GL_TEXTURE0);
        gl.glBindTexture(GL_TEXTURE_2D, texture);
        gl.program.setUniformValue("image", 0);

        gl.glEnable(GL_BLEND);
        gl.glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        gl.glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

        gl.glDisableVertexAttribArray(0);
        gl.program.release();
        gl.corners.release();
    }
    painter.endNativePainting();
}

} // namespace argus
