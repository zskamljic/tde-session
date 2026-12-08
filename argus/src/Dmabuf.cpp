#include "Dmabuf.hpp"

#include <QLoggingCategory>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <drm_fourcc.h>
#include <gbm.h>

#include <algorithm>
#include <atomic>
#include <cstring>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

Q_LOGGING_CATEGORY(lcDmabuf, "tde.argus.dmabuf")

namespace argus {
namespace {

bool hasExtension(const char* extensions, const char* name)
{
    if (!extensions)
        return false;
    const size_t length = std::strlen(name);
    for (const char* at = extensions; (at = std::strstr(at, name)); at += length) {
        if ((at == extensions || at[-1] == ' ') && (at[length] == ' ' || at[length] == '\0'))
            return true;
    }
    return false;
}

template <typename F> F eglFunction(const char* name)
{
    return reinterpret_cast<F>(eglGetProcAddress(name));
}

} // namespace

DmaBuffer::~DmaBuffer()
{
    for (const Plane& plane : m_planes) {
        if (plane.fd >= 0)
            ::close(plane.fd);
    }
    if (m_bo)
        gbm_bo_destroy(m_bo);
}

Dmabufs::Dmabufs(zwp_linux_dmabuf_v1* dmabuf, wl_display* display)
    : m_dmabuf(dmabuf)
{
    // The graphics library Qt draws with, on the same connection, tells which card it draws
    // with and which layouts it reads. It is never let go of: Qt holds the same one.
    EGLDisplay egl = eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR, display, nullptr);
    if (egl == EGL_NO_DISPLAY || !eglInitialize(egl, nullptr, nullptr)) {
        qCInfo(lcDmabuf) << "no EGL; pictures go through shared memory";
        return;
    }
    const char* extensions = eglQueryString(egl, EGL_EXTENSIONS);
    const char* clientExtensions = eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS);
    if (!hasExtension(extensions, "EGL_EXT_image_dma_buf_import")
        || !hasExtension(extensions, "EGL_EXT_image_dma_buf_import_modifiers")
        || !hasExtension(clientExtensions, "EGL_EXT_device_query")) {
        qCInfo(lcDmabuf) << "EGL cannot read buffers of the graphics card; pictures go through shared memory";
        return;
    }

    const auto queryDisplay = eglFunction<PFNEGLQUERYDISPLAYATTRIBEXTPROC>("eglQueryDisplayAttribEXT");
    const auto queryDevice = eglFunction<PFNEGLQUERYDEVICESTRINGEXTPROC>("eglQueryDeviceStringEXT");
    const auto queryFormats = eglFunction<PFNEGLQUERYDMABUFFORMATSEXTPROC>("eglQueryDmaBufFormatsEXT");
    const auto queryModifiers = eglFunction<PFNEGLQUERYDMABUFMODIFIERSEXTPROC>("eglQueryDmaBufModifiersEXT");
    EGLAttrib device = 0;
    if (!queryDisplay || !queryDevice || !queryFormats || !queryModifiers
        || !queryDisplay(egl, EGL_DEVICE_EXT, &device)) {
        return;
    }
    const char* node = queryDevice(reinterpret_cast<EGLDeviceEXT>(device), EGL_DRM_RENDER_NODE_FILE_EXT);
    struct stat info {};
    if (!node || stat(node, &info) != 0) {
        qCInfo(lcDmabuf) << "the graphics card EGL draws with is not known; pictures go through shared memory";
        return;
    }

    for (const uint32_t format : {DRM_FORMAT_ARGB8888, DRM_FORMAT_XRGB8888}) {
        EGLint count = 0;
        if (!queryModifiers(egl, EGLint(format), 0, nullptr, nullptr, &count))
            continue;
        std::vector<EGLuint64KHR> modifiers(static_cast<size_t>(count));
        std::vector<EGLBoolean> externalOnly(static_cast<size_t>(count));
        queryModifiers(egl, EGLint(format), count, modifiers.data(), externalOnly.data(), &count);
        auto& readable = m_readable[format];
        for (EGLint i = 0; i < count; ++i) {
            // Those read only through a texture of another kind are left out.
            if (!externalOnly[size_t(i)])
                readable.push_back(modifiers[size_t(i)]);
        }
    }

    const int fd = ::open(node, O_RDWR | O_CLOEXEC);
    if (gbm_device* gbm = fd >= 0 ? gbm_create_device(fd) : nullptr) {
        m_gbm.reset(gbm, [fd](gbm_device* gbm) {
            gbm_device_destroy(gbm);
            ::close(fd);
        });
    } else if (fd >= 0) {
        ::close(fd);
    }
    if (!m_gbm) {
        qCInfo(lcDmabuf) << "cannot make buffers on" << node << "; pictures go through shared memory";
        return;
    }
    m_device = info.st_rdev;
    qCDebug(lcDmabuf) << "pictures of windows in the memory of" << node << Qt::hex << m_device << "in"
                      << m_readable[DRM_FORMAT_ARGB8888].size() << "layouts";
}

Dmabufs::~Dmabufs() = default;

std::vector<uint64_t> Dmabufs::usable(dev_t device, uint32_t format, const std::vector<uint64_t>& offered) const
{
    // A buffer made on another card than the compositor's would have to be copied between
    // them, which is what this is to spare.
    if (!m_gbm || device != m_device)
        return {};
    const auto readable = m_readable.find(format);
    std::vector<uint64_t> usable;
    for (const uint64_t modifier : offered) {
        // Without a layout named, the driver picks one both sides know.
        if (modifier == DRM_FORMAT_MOD_INVALID
            || (readable != m_readable.end() && std::ranges::contains(readable->second, modifier)))
            usable.push_back(modifier);
    }
    // A buffer is made either in a named layout or in none.
    if (usable.size() > 1)
        std::erase(usable, DRM_FORMAT_MOD_INVALID);
    return usable;
}

std::shared_ptr<const DmaBuffer> Dmabufs::create(QSize size, uint32_t format, const std::vector<uint64_t>& modifiers)
{
    if (!m_gbm || modifiers.empty() || size.isEmpty())
        return nullptr;
    static std::atomic<quint64> made = 0;
    std::shared_ptr<DmaBuffer> buffer(new DmaBuffer);
    buffer->m_id = ++made;
    buffer->m_device = m_gbm;
    buffer->m_size = size;
    buffer->m_format = format;
    const bool implicit = modifiers.front() == DRM_FORMAT_MOD_INVALID;
    buffer->m_bo = implicit
        ? gbm_bo_create(m_gbm.get(), uint32_t(size.width()), uint32_t(size.height()), format, GBM_BO_USE_RENDERING)
        : gbm_bo_create_with_modifiers2(m_gbm.get(), uint32_t(size.width()), uint32_t(size.height()), format,
              modifiers.data(), unsigned(modifiers.size()), GBM_BO_USE_RENDERING);
    if (!buffer->m_bo) {
        qCWarning(lcDmabuf) << "cannot make a buffer of" << size << "on the graphics card";
        return nullptr;
    }
    buffer->m_modifier = implicit ? DRM_FORMAT_MOD_INVALID : gbm_bo_get_modifier(buffer->m_bo);
    const int planes = gbm_bo_get_plane_count(buffer->m_bo);
    for (int i = 0; i < planes; ++i) {
        DmaBuffer::Plane plane {
            .fd = gbm_bo_get_fd_for_plane(buffer->m_bo, i),
            .offset = gbm_bo_get_offset(buffer->m_bo, i),
            .stride = gbm_bo_get_stride_for_plane(buffer->m_bo, i),
        };
        buffer->m_planes.push_back(plane);
        if (plane.fd < 0)
            return nullptr;
    }
    return buffer;
}

} // namespace argus
