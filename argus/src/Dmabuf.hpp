#pragma once

#include "linux-dmabuf-v1-client-protocol.h"

#include <Proxy.hpp>

#include <QSize>

#include <cstdint>
#include <map>
#include <memory>
#include <vector>

#include <sys/types.h>

struct gbm_bo;
struct gbm_device;

SHELL_PROXY(zwp_linux_dmabuf_v1, zwp_linux_dmabuf_v1_destroy);
SHELL_PROXY(zwp_linux_buffer_params_v1, zwp_linux_buffer_params_v1_destroy);

namespace argus {

using shell::Proxy;

// A picture in the graphics card's memory, which the compositor copies a window into and the
// overview draws from, without it ever passing through the processor.
class DmaBuffer {
public:
    struct Plane {
        int fd = -1;
        uint32_t offset = 0;
        uint32_t stride = 0;
    };

    ~DmaBuffer();
    DmaBuffer(const DmaBuffer&) = delete;
    DmaBuffer& operator=(const DmaBuffer&) = delete;

    quint64 id() const { return m_id; } // never the same for two buffers
    QSize size() const { return m_size; }
    uint32_t format() const { return m_format; }
    uint64_t modifier() const { return m_modifier; }
    const std::vector<Plane>& planes() const { return m_planes; }

private:
    friend class Dmabufs;
    DmaBuffer() = default;

    quint64 m_id = 0;
    std::shared_ptr<gbm_device> m_device; // which the buffer must not outlive
    gbm_bo* m_bo = nullptr;
    QSize m_size;
    uint32_t m_format = 0;
    uint64_t m_modifier = 0;
    std::vector<Plane> m_planes;
};

// Where buffers in the graphics card's memory come from: the card the compositor draws with,
// as long as this program draws with the same one and can read its buffers. When it cannot,
// pictures go through shared memory instead.
class Dmabufs {
public:
    Dmabufs(zwp_linux_dmabuf_v1* dmabuf, wl_display* display);
    ~Dmabufs();
    Dmabufs(const Dmabufs&) = delete;
    Dmabufs& operator=(const Dmabufs&) = delete;

    bool isUsable() const { return m_gbm != nullptr; }
    zwp_linux_dmabuf_v1* protocol() const { return m_dmabuf.get(); }

    // Of the layouts in memory (`offered`) the compositor takes for pictures of `format` on
    // the card `device`, those this program can make buffers in and draw from.
    std::vector<uint64_t> usable(dev_t device, uint32_t format, const std::vector<uint64_t>& offered) const;
    // A buffer of `size` in one of the layouts `modifiers`, from usable(); null if it could
    // not be made.
    std::shared_ptr<const DmaBuffer> create(QSize size, uint32_t format, const std::vector<uint64_t>& modifiers);

private:
    Proxy<zwp_linux_dmabuf_v1> m_dmabuf;
    dev_t m_device = 0;
    std::shared_ptr<gbm_device> m_gbm; // closes the card once the last buffer is gone
    // By format, the layouts the graphics library reads as ordinary textures.
    std::map<uint32_t, std::vector<uint64_t>> m_readable;
};

} // namespace argus
