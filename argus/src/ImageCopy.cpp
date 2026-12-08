#include "ImageCopy.hpp"

#include <QGuiApplication>
#include <QLoggingCategory>
#include <QScreen>

#include <drm_fourcc.h>

#include <algorithm>
#include <cstring>

#include <sys/mman.h>
#include <unistd.h>

Q_LOGGING_CATEGORY(lcCapture, "tde.argus.capture")

namespace argus {

// Memory shared with the compositor, which copies a picture into it.
class SharedMemory {
public:
    explicit SharedMemory(size_t size)
        : m_size(size)
    {
        m_fd = memfd_create("tde-argus", MFD_CLOEXEC);
        if (m_fd < 0 || ftruncate(m_fd, static_cast<off_t>(size)) < 0)
            return;
        void* data = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, m_fd, 0);
        if (data != MAP_FAILED)
            m_data = data;
    }
    ~SharedMemory()
    {
        if (m_data)
            munmap(m_data, m_size);
        if (m_fd >= 0)
            ::close(m_fd);
    }
    SharedMemory(const SharedMemory&) = delete;
    SharedMemory& operator=(const SharedMemory&) = delete;

    bool isValid() const { return m_data != nullptr; }
    int fd() const { return m_fd; }
    const uchar* data() const { return static_cast<const uchar*>(m_data); }

private:
    size_t m_size = 0;
    int m_fd = -1;
    void* m_data = nullptr;
};

namespace {

// The QImage format with the same layout in memory, for the formats the compositor may copy
// pictures in. Some drivers (NVIDIA's) copy screens only without the alpha byte.
std::optional<QImage::Format> imageFormat(uint32_t format)
{
    switch (format) {
    case WL_SHM_FORMAT_XRGB8888:
        return QImage::Format_RGB32;
    case WL_SHM_FORMAT_ARGB8888:
        return QImage::Format_ARGB32_Premultiplied;
    case WL_SHM_FORMAT_XBGR8888:
        return QImage::Format_RGBX8888;
    case WL_SHM_FORMAT_ABGR8888:
        return QImage::Format_RGBA8888_Premultiplied;
    case WL_SHM_FORMAT_BGR888:
        return QImage::Format_RGB888;
    case WL_SHM_FORMAT_RGB888:
        return QImage::Format_BGR888;
    default:
        return std::nullopt;
    }
}

// Bytes from one row of a picture in `format` to the next, kept to whole words.
int bytesPerLine(int width, uint32_t format)
{
    return (width * QImage(1, 1, *imageFormat(format)).depth() / 8 + 3) / 4 * 4;
}

} // namespace

void flushRequests()
{
    if (auto* wayland = qGuiApp->nativeInterface<QNativeInterface::QWaylandApplication>())
        wl_display_flush(wayland->display());
}

// ImageCopy -------------------------------------------------------------------------------

ImageCopy::ImageCopy(wl_shm* shm, ext_image_copy_capture_manager_v1* copier, ext_image_capture_source_v1* source,
    std::function<void(Picture)> done, bool repeat, Dmabufs* dmabufs)
    : m_shm(shm)
    , m_done(std::move(done))
    , m_dmabufs(repeat && dmabufs && dmabufs->isUsable() ? dmabufs : nullptr)
    , m_source(source)
    , m_session(ext_image_copy_capture_manager_v1_create_session(copier, source, 0))
    , m_repeat(repeat)
{
    static const ext_image_copy_capture_session_v1_listener listener {
        .buffer_size =
            [](void* data, ext_image_copy_capture_session_v1*, uint32_t width, uint32_t height) {
                auto* self = static_cast<ImageCopy*>(data);
                self->constraint();
                self->m_size = QSize(int(width), int(height));
            },
        .shm_format =
            [](void* data, ext_image_copy_capture_session_v1*, uint32_t format) {
                auto* self = static_cast<ImageCopy*>(data);
                self->constraint();
                const auto image = imageFormat(format);
                // Formats with alpha keep rounded corners and the like see-through.
                if (image && (!self->m_format || QImage(1, 1, *image).hasAlphaChannel()))
                    self->m_format = format;
            },
        .dmabuf_device =
            [](void* data, ext_image_copy_capture_session_v1*, wl_array* device) {
                auto* self = static_cast<ImageCopy*>(data);
                self->constraint();
                if (device->size >= sizeof(dev_t))
                    std::memcpy(&self->m_device, device->data, sizeof(dev_t));
            },
        .dmabuf_format =
            [](void* data, ext_image_copy_capture_session_v1*, uint32_t format, wl_array* modifiers) {
                auto* self = static_cast<ImageCopy*>(data);
                self->constraint();
                const auto* first = static_cast<const uint64_t*>(modifiers->data);
                self->m_offered[format].assign(first, first + modifiers->size / sizeof(uint64_t));
            },
        .done = [](void* data, ext_image_copy_capture_session_v1*) { static_cast<ImageCopy*>(data)->constrained(); },
        .stopped = [](void* data, ext_image_copy_capture_session_v1*) { static_cast<ImageCopy*>(data)->finish({}); },
    };
    ext_image_copy_capture_session_v1_add_listener(m_session.get(), &listener, this);
    flushRequests();
}

ImageCopy::~ImageCopy() = default;

void ImageCopy::constraint()
{
    // The first of a new set: the buffers taken before may no longer be.
    if (m_newConstraints) {
        m_newConstraints = false;
        m_offered.clear();
        m_device = 0;
    }
}

void ImageCopy::constrained()
{
    m_constrained = true;
    m_newConstraints = true;
    // The constraints changed while copying: the copy still fits, or fails and is made again.
    if (!m_frame)
        copy();
}

void ImageCopy::next()
{
    if (m_constrained && !m_frame)
        copy();
}

void ImageCopy::copy()
{
    if (m_size.isEmpty()) {
        finish({});
        return;
    }
    if (copyToCard())
        return;
    if (!m_format) {
        finish({});
        return;
    }
    const int stride = bytesPerLine(m_size.width(), *m_format);
    if (!m_buffer || m_bufferSize != m_size || m_bufferFormat != *m_format) {
        m_buffer.reset();
        m_memory = std::make_unique<SharedMemory>(size_t(stride) * size_t(m_size.height()));
        if (!m_memory->isValid()) {
            finish({});
            return;
        }
        Proxy<wl_shm_pool> pool(wl_shm_create_pool(m_shm, m_memory->fd(), stride * m_size.height()));
        m_buffer.reset(wl_shm_pool_create_buffer(pool.get(), 0, m_size.width(), m_size.height(), stride, *m_format));
        m_bufferSize = m_size;
        m_bufferFormat = *m_format;
    }

    static const ext_image_copy_capture_frame_v1_listener listener {
        .transform = [](void*, ext_image_copy_capture_frame_v1*, uint32_t) { },
        .damage = [](void*, ext_image_copy_capture_frame_v1*, int32_t, int32_t, int32_t, int32_t) { },
        .presentation_time = [](void*, ext_image_copy_capture_frame_v1*, uint32_t, uint32_t, uint32_t) { },
        .ready = [](void* data, ext_image_copy_capture_frame_v1*) { static_cast<ImageCopy*>(data)->ready(); },
        .failed = [](void* data, ext_image_copy_capture_frame_v1*,
                      uint32_t reason) { static_cast<ImageCopy*>(data)->failed(reason); },
    };
    m_frame.reset(ext_image_copy_capture_session_v1_create_frame(m_session.get()));
    ext_image_copy_capture_frame_v1_add_listener(m_frame.get(), &listener, this);
    ext_image_copy_capture_frame_v1_attach_buffer(m_frame.get(), m_buffer.get());
    ext_image_copy_capture_frame_v1_damage_buffer(m_frame.get(), 0, 0, m_size.width(), m_size.height());
    ext_image_copy_capture_frame_v1_capture(m_frame.get());
    flushRequests();
}

bool ImageCopy::copyToCard()
{
    m_copying = -1;
    if (!m_dmabufs || m_cardFailed)
        return false;
    // With see-through corners if the compositor takes those.
    uint32_t format = 0;
    std::vector<uint64_t> modifiers;
    for (const uint32_t wanted : {DRM_FORMAT_ARGB8888, DRM_FORMAT_XRGB8888}) {
        if (const auto offered = m_offered.find(wanted); offered != m_offered.end()) {
            modifiers = m_dmabufs->usable(m_device, wanted, offered->second);
            if (!modifiers.empty()) {
                format = wanted;
                break;
            }
        }
    }
    if (modifiers.empty()) {
        if (!m_offered.empty()) {
            qCDebug(lcCapture) << "the compositor's buffers on card" << Qt::hex << m_device << "in" << m_offered.size()
                               << "formats are none this program reads; shared memory instead";
        }
        return false;
    }

    if (m_slotSize != m_size || m_slotFormat != format || !m_slots[0].buffer) {
        static const zwp_linux_buffer_params_v1_listener listener {
            .created = [](void* data, zwp_linux_buffer_params_v1* params,
                           wl_buffer* buffer) { static_cast<ImageCopy*>(data)->slotMade(params, buffer); },
            .failed = [](void* data, zwp_linux_buffer_params_v1*) { static_cast<ImageCopy*>(data)->cardFailed(); },
        };
        m_slotSize = m_size;
        m_slotFormat = format;
        m_next = 0;
        for (Slot& slot : m_slots) {
            slot = {};
            slot.buffer = m_dmabufs->create(m_size, format, modifiers);
            if (!slot.buffer) {
                m_cardFailed = true;
                m_slots = {};
                return false;
            }
            // The compositor is told where the buffer is and how it is laid out, and answers
            // with its name for it, or that it cannot take it.
            slot.params.reset(zwp_linux_dmabuf_v1_create_params(m_dmabufs->protocol()));
            const uint64_t modifier = slot.buffer->modifier();
            for (size_t i = 0; i < slot.buffer->planes().size(); ++i) {
                const DmaBuffer::Plane& plane = slot.buffer->planes()[i];
                zwp_linux_buffer_params_v1_add(slot.params.get(), plane.fd, uint32_t(i), plane.offset, plane.stride,
                    uint32_t(modifier >> 32), uint32_t(modifier & 0xffffffff));
            }
            zwp_linux_buffer_params_v1_add_listener(slot.params.get(), &listener, this);
            zwp_linux_buffer_params_v1_create(slot.params.get(), m_size.width(), m_size.height(), format, 0);
        }
        flushRequests();
    }
    m_awaitingSlots = std::ranges::any_of(m_slots, [](const Slot& slot) { return !slot.wayland; });
    if (m_awaitingSlots)
        return true;

    m_copying = m_next;
    static const ext_image_copy_capture_frame_v1_listener listener {
        .transform = [](void*, ext_image_copy_capture_frame_v1*, uint32_t) { },
        .damage = [](void*, ext_image_copy_capture_frame_v1*, int32_t, int32_t, int32_t, int32_t) { },
        .presentation_time = [](void*, ext_image_copy_capture_frame_v1*, uint32_t, uint32_t, uint32_t) { },
        .ready = [](void* data, ext_image_copy_capture_frame_v1*) { static_cast<ImageCopy*>(data)->ready(); },
        .failed = [](void* data, ext_image_copy_capture_frame_v1*,
                      uint32_t reason) { static_cast<ImageCopy*>(data)->failed(reason); },
    };
    m_frame.reset(ext_image_copy_capture_session_v1_create_frame(m_session.get()));
    ext_image_copy_capture_frame_v1_add_listener(m_frame.get(), &listener, this);
    ext_image_copy_capture_frame_v1_attach_buffer(m_frame.get(), m_slots[size_t(m_copying)].wayland.get());
    ext_image_copy_capture_frame_v1_damage_buffer(m_frame.get(), 0, 0, m_size.width(), m_size.height());
    ext_image_copy_capture_frame_v1_capture(m_frame.get());
    flushRequests();
    return true;
}

void ImageCopy::slotMade(zwp_linux_buffer_params_v1* params, wl_buffer* buffer)
{
    const auto slot = std::ranges::find_if(m_slots, [params](const Slot& slot) { return slot.params.get() == params; });
    if (slot == m_slots.end()) {
        // Asked for before the size changed, and no longer wanted.
        wl_buffer_destroy(buffer);
        return;
    }
    slot->wayland.reset(buffer);
    slot->params.reset();
    if (m_awaitingSlots && !m_frame && std::ranges::all_of(m_slots, [](const Slot& s) { return bool(s.wayland); }))
        copy();
}

void ImageCopy::cardFailed()
{
    qCDebug(lcCapture) << "the compositor took no buffer of the graphics card; shared memory instead";
    m_cardFailed = true;
    m_slots = {};
    if (m_awaitingSlots && !m_frame) {
        m_awaitingSlots = false;
        copy();
    }
}

void ImageCopy::ready()
{
    m_frame.reset();
    m_failures = 0;
    if (m_copying >= 0) {
        const auto buffer = m_slots[size_t(m_copying)].buffer;
        m_next = 1 - m_copying;
        m_copying = -1;
        finish({.buffer = buffer});
        return;
    }
    const QImage view(m_memory->data(), m_bufferSize.width(), m_bufferSize.height(),
        bytesPerLine(m_bufferSize.width(), m_bufferFormat), *imageFormat(m_bufferFormat));
    finish({.image = view.copy()});
}

void ImageCopy::failed(uint32_t reason)
{
    qCDebug(lcCapture) << "capture failed, reason" << reason;
    m_frame.reset();
    m_copying = -1;
    // Copied over and over, a window that changed size goes on in its new size, which the
    // session told before.
    if (m_repeat && reason == EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS && ++m_failures < 3) {
        copy();
        return;
    }
    finish({});
}

void ImageCopy::finish(Picture picture)
{
    // Held here, as calling it may destroy this copy.
    const auto done = m_repeat ? m_done : std::move(m_done);
    if (done)
        done(std::move(picture));
}

// ScreenCapture ---------------------------------------------------------------------------

ScreenCapture::ScreenCapture()
{
    auto* wayland = qGuiApp->nativeInterface<QNativeInterface::QWaylandApplication>();
    if (!wayland)
        return;
    static const wl_registry_listener listener {
        .global = global,
        .global_remove = [](void*, wl_registry*, uint32_t) { },
    };
    m_registry.reset(wl_display_get_registry(wayland->display()));
    wl_registry_add_listener(m_registry.get(), &listener, this);
    wl_display_roundtrip(wayland->display());
}

ScreenCapture::~ScreenCapture() = default;

void ScreenCapture::global(void* data, wl_registry* registry, uint32_t name, const char* interface, uint32_t version)
{
    auto* self = static_cast<ScreenCapture*>(data);
    const auto bind = [&]<typename T>(const wl_interface& wanted) {
        return static_cast<T*>(wl_registry_bind(registry, name, &wanted, std::min(version, 1U)));
    };
    if (std::strcmp(interface, wl_shm_interface.name) == 0)
        self->m_shm.reset(bind.operator()<wl_shm>(wl_shm_interface));
    else if (std::strcmp(interface, ext_image_copy_capture_manager_v1_interface.name) == 0)
        self->m_copier.reset(
            bind.operator()<ext_image_copy_capture_manager_v1>(ext_image_copy_capture_manager_v1_interface));
    else if (std::strcmp(interface, ext_output_image_capture_source_manager_v1_interface.name) == 0)
        self->m_sources.reset(bind.operator()<ext_output_image_capture_source_manager_v1>(
            ext_output_image_capture_source_manager_v1_interface));
}

std::unique_ptr<ImageCopy> ScreenCapture::capture(QScreen* screen, std::function<void(QImage)> done)
{
    auto* wayland = screen ? screen->nativeInterface<QNativeInterface::QWaylandScreen>() : nullptr;
    if (!isSupported() || !wayland || !wayland->output())
        return nullptr;
    auto* source = ext_output_image_capture_source_manager_v1_create_source(m_sources.get(), wayland->output());
    return std::make_unique<ImageCopy>(
        m_shm.get(), m_copier.get(), source, [done = std::move(done)](Picture picture) { done(picture.image); });
}

} // namespace argus
