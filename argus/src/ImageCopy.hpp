#pragma once

#include "Dmabuf.hpp"
#include "ext-image-capture-source-v1-client-protocol.h"
#include "ext-image-copy-capture-v1-client-protocol.h"

#include <Proxy.hpp>

#include <QImage>
#include <QSize>

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <vector>

class QScreen;

SHELL_PROXY(wl_shm, wl_shm_destroy);
SHELL_PROXY(wl_shm_pool, wl_shm_pool_destroy);
SHELL_PROXY(wl_buffer, wl_buffer_destroy);
SHELL_PROXY(ext_image_capture_source_v1, ext_image_capture_source_v1_destroy);
SHELL_PROXY(ext_output_image_capture_source_manager_v1, ext_output_image_capture_source_manager_v1_destroy);
SHELL_PROXY(ext_image_copy_capture_manager_v1, ext_image_copy_capture_manager_v1_destroy);
SHELL_PROXY(ext_image_copy_capture_session_v1, ext_image_copy_capture_session_v1_destroy);
SHELL_PROXY(ext_image_copy_capture_frame_v1, ext_image_copy_capture_frame_v1_destroy);

namespace argus {

using shell::Proxy;

class SharedMemory;

// A picture taken: in the processor's memory, or, copied over and over, in the graphics
// card's, where the next copies after the one after it go into it again.
struct Picture {
    QImage image {};
    std::shared_ptr<const DmaBuffer> buffer {};

    bool isNull() const { return image.isNull() && !buffer; }
    QSize size() const { return buffer ? buffer->size() : image.size(); }
};

// One copy of what a window or a screen shows, through ext-image-copy-capture. The session
// first says which buffers it takes, then a frame is copied into one. Either way `done` is
// called once, with the picture or a null one when it failed, as the last thing the copy does,
// so it may destroy the copy. With `repeat`, next() asks for another picture once the one
// before came, which the compositor sends when there is something new; `done` is called for
// each, and with a null one when it stops. Given `dmabufs`, repeated copies go into buffers in
// the graphics card's memory where the compositor takes those, sparing it reading each picture
// back and this program sending it to the card again.
class ImageCopy {
public:
    ImageCopy(wl_shm* shm, ext_image_copy_capture_manager_v1* copier, ext_image_capture_source_v1* source,
        std::function<void(Picture)> done, bool repeat = false, Dmabufs* dmabufs = nullptr);
    ~ImageCopy();

    void next();

    ImageCopy(const ImageCopy&) = delete;
    ImageCopy& operator=(const ImageCopy&) = delete;

private:
    // A buffer in the graphics card's memory, and the compositor's name for it once it took it.
    struct Slot {
        std::shared_ptr<const DmaBuffer> buffer;
        Proxy<zwp_linux_buffer_params_v1> params;
        Proxy<wl_buffer> wayland;
    };

    void constraint();
    void constrained();
    void copy();
    // Copies into the graphics card's memory, if both sides can: false when they cannot.
    bool copyToCard();
    void slotMade(zwp_linux_buffer_params_v1* params, wl_buffer* buffer);
    void cardFailed();
    void ready();
    void failed(uint32_t reason);
    void finish(Picture picture);

    wl_shm* m_shm;
    std::function<void(Picture)> m_done;
    Dmabufs* m_dmabufs;
    Proxy<ext_image_capture_source_v1> m_source;
    Proxy<ext_image_copy_capture_session_v1> m_session;
    Proxy<ext_image_copy_capture_frame_v1> m_frame;
    Proxy<wl_buffer> m_buffer;
    std::unique_ptr<SharedMemory> m_memory;
    QSize m_size;
    std::optional<uint32_t> m_format;
    QSize m_bufferSize; // of the buffer made, which a new size needs another of
    uint32_t m_bufferFormat = 0;
    bool m_repeat = false;
    bool m_constrained = false; // told which buffers it takes
    bool m_newConstraints = true; // the next constraint starts them over
    int m_failures = 0; // in a row

    // The compositor's card and the layouts it takes, by format, for buffers in its memory.
    dev_t m_device = 0;
    std::map<uint32_t, std::vector<uint64_t>> m_offered;
    bool m_cardFailed = false; // the compositor refused a buffer: shared memory from then on
    std::array<Slot, 2> m_slots; // taking turns, so the picture shown is not copied into
    QSize m_slotSize;
    uint32_t m_slotFormat = 0;
    int m_next = 0; // the slot copied into next
    int m_copying = -1; // the slot being copied into, or -1 for shared memory
    bool m_awaitingSlots = false; // a copy waits for the compositor to take the buffers
};

// Copies what the screens show.
class ScreenCapture {
public:
    ScreenCapture();
    ~ScreenCapture();

    ScreenCapture(const ScreenCapture&) = delete;
    ScreenCapture& operator=(const ScreenCapture&) = delete;

    // False when the compositor does not let programs copy screens.
    bool isSupported() const { return m_shm && m_copier && m_sources; }

    // Copies what `screen` shows, in its own pixels; `done` as for ImageCopy. Null when screens
    // cannot be copied.
    std::unique_ptr<ImageCopy> capture(QScreen* screen, std::function<void(QImage)> done);

private:
    static void global(void* data, wl_registry* registry, uint32_t name, const char* interface, uint32_t version);

    Proxy<wl_registry> m_registry;
    Proxy<wl_shm> m_shm;
    Proxy<ext_image_copy_capture_manager_v1> m_copier;
    Proxy<ext_output_image_capture_source_manager_v1> m_sources;
};

// Sends what was asked of the compositor on its way.
void flushRequests();

} // namespace argus
