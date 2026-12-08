#include "View.hpp"

#include "Animation.hpp"
#include "Capture.hpp"
#include "Morph.hpp"
#include "Parts.hpp"
#include "Placement.hpp"

#include <algorithm>
#include <cmath>
#include <vector>

namespace atlas {

// View ------------------------------------------------------------------------------------

View::View(Server& server)
    : NodeOwner(Kind::View)
    , server(server)
    , m_captureScene(wlr_scene_create())
{
    tree = wlr_scene_tree_create(server.layers.views);
    tree->node.data = static_cast<NodeOwner*>(this);
    m_captureTree = wlr_scene_tree_create(&m_captureScene->tree);
}

View::~View()
{
    endMorph();
    unpublish();
    m_capture.reset();
    m_decoration.reset();
    wlr_scene_node_destroy(&tree->node);
    wlr_scene_node_destroy(&m_captureScene->tree.node);
}

void View::onMapped()
{
    place();
    mapped = true;
    publish();
    server.viewMapped(*this);
    if (const Tile kept = std::exchange(m_rememberedTile, Tile::None); kept != Tile::None)
        setTile(kept, false);
}

void View::onUnmapped()
{
    server.rememberPlace(*this);
    endMorph();
    mapped = false;
    unpublish();
    server.viewUnmapped(*this);
}

WindowCapture& View::capture()
{
    if (!m_capture)
        m_capture = std::make_unique<WindowCapture>(*this);
    return *m_capture;
}

wlr_ext_image_capture_source_v1* View::captureSource()
{
    return capture().source();
}

void View::damaged()
{
    if (!m_capture)
        return;
    // A commit that changed nothing to see (some programs commit only to be told when to
    // draw next) takes no new picture. Surfaces within the window may bring theirs along with
    // a commit that changed nothing of its own, which cannot be told from here: a window with
    // any takes one with every commit.
    const wlr_surface* root = surface();
    const bool unchanged = root && !pixman_region32_not_empty(&root->buffer_damage)
        && wl_list_empty(&root->current.subsurfaces_below) && wl_list_empty(&root->current.subsurfaces_above);
    if (!unchanged)
        m_capture->damage();
}

void View::place()
{
    // A popup of the program's own goes where it asked, as long as that is on a screen.
    if (const std::optional<wlr_box> asked = askedPlace();
        asked && keepsAskedPlace() && server.outputAt(asked->x + asked->width / 2.0, asked->y + asked->height / 2.0)) {
        moveTo(asked->x, asked->y - decorationHeight());
        m_placedAt = monotonicMs();
        m_placedSize = size();
        return;
    }
    // Where the last window of the application was, on the same display, when it is there.
    if (const RememberedWindow* kept = server.rememberedPlace(*this)) {
        const wlr_box display = *server.displayBox(kept->display);
        const wlr_box usable = server.usableArea(display.x + display.width / 2.0, display.y + display.height / 2.0);
        const wlr_box own = size();
        const int height = own.height + decorationHeight();
        moveTo(std::max(std::min(display.x + kept->x, usable.x + usable.width - own.width), usable.x),
            std::max(std::min(display.y + kept->y, usable.y + usable.height - height), usable.y));
        m_rememberedTile = static_cast<Tile>(kept->tile);
        m_placedAt = monotonicMs();
        m_placedSize = size();
        return;
    }
    // Dialogs over their parent, those another program shows for a window, such as a portal's
    // file picker, over that window, and everything else in the middle of the screen.
    wlr_box ownSize = size();
    ownSize.height += decorationHeight();
    wlr_box area = server.usableArea(server.cursor->x, server.cursor->y);
    View* parent = parentView();
    if (!parent)
        parent = server.importedParent(*this);
    if (parent)
        area = parent->geometry();
    int x = area.x + (area.width - ownSize.width) / 2;
    int y = area.y + (area.height - ownSize.height) / 2;
    const wlr_box usable = server.usableArea(area.x + area.width / 2.0, area.y + area.height / 2.0);
    // On the screen even when the parent is partly off it, the top left showing when it is too big.
    x = std::max(std::min(x, usable.x + usable.width - ownSize.width), usable.x);
    y = std::max(std::min(y, usable.y + usable.height - ownSize.height), usable.y);

    if (!parent) {
        // A step aside from a window already there, so both can be told apart.
        std::vector<Rect> others;
        for (View* other : server.stackingOrder()) {
            if (other == this || !other->mapped || other->minimized)
                continue;
            const wlr_box box = other->geometry();
            others.push_back({box.x, box.y, box.width, box.height});
        }
        const Rect placed
            = placeWindow(ownSize.width, ownSize.height, {usable.x, usable.y, usable.width, usable.height}, others);
        x = placed.x;
        y = placed.y;
    }
    moveTo(x, y);
    m_placedAt = monotonicMs();
    m_placedSize = size();
}

bool View::placedRecently() const
{
    // Programs that read their settings once shown take a moment for it.
    constexpr uint64_t Moment = 1500; // ms
    return mapped && !handled && !isTiled() && !fullscreen && monotonicMs() - m_placedAt < Moment;
}

void View::sizeCommitted()
{
    // A window taking another size right after it showed, as some do once they read what
    // size they had last time, is placed again with it, so it is in the middle all the same.
    const wlr_box current = size();
    if (current.width == m_placedSize.width && current.height == m_placedSize.height)
        return;
    if (placedRecently())
        place();
}

// The scene tree starts where the window does; shadows drawn by the window lie outside it.
wlr_box View::geometry() const
{
    const wlr_box ownSize = size();
    return {tree->node.x, tree->node.y, ownSize.width, ownSize.height + decorationHeight()};
}

wlr_box View::contentGeometry() const
{
    const wlr_box ownSize = size();
    return {tree->node.x, tree->node.y + decorationHeight(), ownSize.width, ownSize.height};
}

int View::decorationHeight() const
{
    return m_decoration && !fullscreen ? Decoration::titleHeight(server.desktop) : 0;
}

void View::setDecorated(bool decorated)
{
    if (decorated == bool(m_decoration))
        return;
    const wlr_box content = contentGeometry();
    if (decorated)
        m_decoration = std::make_unique<Decoration>(*this);
    else
        m_decoration.reset();
    updateFrame();
    if (!mapped || fullscreen)
        return;
    // The program's part stays where it is, the title bar coming or going above it.
    if (isTiled())
        setTile(tile);
    else
        moveTo(content.x, content.y - decorationHeight());
}

void View::titleBarResized(const wlr_box& content)
{
    updateFrame();
    if (!mapped || fullscreen)
        return;
    // As when the title bar comes or goes, the program's part stays where it was.
    if (isTiled())
        setTile(tile);
    else
        moveTo(content.x, content.y - decorationHeight());
}

void View::updateFrame()
{
    const int top = decorationHeight();
    if (m_content)
        wlr_scene_node_set_position(&m_content->node, 0, top);
    if (m_captureContent)
        wlr_scene_node_set_position(&m_captureContent->node, 0, top);
    if (m_decoration) {
        m_decoration->setVisible(!fullscreen);
        m_decoration->update();
    }
}

void View::moveTo(int x, int y)
{
    wlr_scene_node_set_position(&tree->node, x, y);
    moved();
    updateOutput();
}

void View::setGeometry(const wlr_box& box)
{
    wlr_scene_node_set_position(&tree->node, box.x, box.y);
    requestSize(box.width, std::max(1, box.height - decorationHeight()));
    updateOutput();
}

void View::animateTo(const wlr_box& box)
{
    endMorph();
    const wlr_box from = geometry();
    wlr_box extents {};
    const LockedBuffer picture = server.windowAnimationTime > 0 && mapped && !minimized && !wlr_box_empty(&from)
        ? capture().snapshot(extents)
        : nullptr;
    setGeometry(box);
    if (!picture)
        return;
    // In the window's place in the stack, which hides meanwhile; the scene holds on to the picture.
    m_morphOld = std::make_unique<SlicedPicture>(tree->node.parent, picture.get(), extents, from.width, from.height);
    wlr_scene_node_place_above(m_morphOld->node(), &tree->node);
    wlr_scene_node_set_enabled(&tree->node, false);
    m_morphFrom = from;
    m_morphTo = box;
    m_morphStart = monotonicMs();
    m_morphTimer = addTimer<&View::stepMorph>(server.eventLoop, this);
    stepMorph();
}

void View::stepMorph()
{
    constexpr uint64_t Patience = 300; // ms the window may take to draw itself once there
    const uint64_t now = monotonicMs();
    const uint64_t elapsed = now - m_morphStart;
    const int duration = server.windowAnimationTime;
    const int fadeTime = std::clamp(duration / 2, 1, 150);

    // Once the window drew itself in its new size, a picture of that comes in below the
    // first, which fades away; neither is stretched where it shows its title and buttons.
    const wlr_box arrived = geometry();
    const bool resized = arrived.width != m_morphFrom.width || arrived.height != m_morphFrom.height;
    if (!m_morphNew && (resized || (arrived.width == m_morphTo.width && arrived.height == m_morphTo.height))) {
        wlr_box extents {};
        if (const LockedBuffer picture = capture().snapshot(extents)) {
            m_morphNew = std::make_unique<SlicedPicture>(
                tree->node.parent, picture.get(), extents, arrived.width, arrived.height);
            wlr_scene_node_place_below(m_morphNew->node(), m_morphOld->node());
            m_morphNewAt = now;
        }
    }
    // Towards the size it took, which may be another than asked for.
    const wlr_box to = m_morphNew ? wlr_box {m_morphTo.x, m_morphTo.y, arrived.width, arrived.height} : m_morphTo;
    const double t = progress(elapsed, duration);
    const wlr_box box {
        int(std::lround(between(m_morphFrom.x, to.x, t))),
        int(std::lround(between(m_morphFrom.y, to.y, t))),
        std::max(1, int(std::lround(between(m_morphFrom.width, to.width, t)))),
        std::max(1, int(std::lround(between(m_morphFrom.height, to.height, t)))),
    };
    m_morphOld->place(box);
    double faded = 0;
    if (m_morphNew) {
        m_morphNew->place(box);
        faded = progress(now - m_morphNewAt, fadeTime);
        m_morphOld->setOpacity(float(1 - faded));
    }
    // There, it shows the window once that drew itself and the first picture is gone, or when
    // it has taken too long.
    if (t >= 1 && (faded >= 1 || elapsed > uint64_t(duration) + Patience)) {
        endMorph();
        return;
    }
    wl_event_source_timer_update(m_morphTimer.get(), FrameInterval);
}

void View::endMorph()
{
    m_morphTimer.reset();
    if (!m_morphOld)
        return;
    m_morphOld.reset();
    m_morphNew.reset();
    wlr_scene_node_set_enabled(&tree->node, mapped && !minimized);
}

void View::setActivated(bool activated)
{
    // Focus is given again on every click and activation request; the window only hears of a
    // change, as programs such as Chromium redraw and lay out again on each configure.
    if (activated == this->activated) {
        if (activated)
            sendReactivated();
        return;
    }
    this->activated = activated;
    updateFrame();
    sendActivated(activated);
    if (m_foreign)
        wlr_foreign_toplevel_handle_v1_set_activated(m_foreign, activated);
}

wlr_box tileBox(Tile tile, const wlr_box& area)
{
    wlr_box box = area;
    const bool left = tile == Tile::Left || tile == Tile::TopLeft || tile == Tile::BottomLeft;
    const bool right = tile == Tile::Right || tile == Tile::TopRight || tile == Tile::BottomRight;
    const bool top = tile == Tile::TopLeft || tile == Tile::TopRight;
    const bool bottom = tile == Tile::BottomLeft || tile == Tile::BottomRight;
    // An odd size gives its extra pixel to the right or the bottom, so the halves meet.
    if (left)
        box.width = area.width / 2;
    if (right) {
        box.x += area.width / 2;
        box.width = area.width - area.width / 2;
    }
    if (top)
        box.height = area.height / 2;
    if (bottom) {
        box.y += area.height / 2;
        box.height = area.height - area.height / 2;
    }
    return box;
}

void View::setTile(Tile wanted, bool animate, std::optional<wlr_box> within)
{
    if (fullscreen)
        return;
    // Not tiled already: nothing to restore, the program only hears so.
    if (wanted == Tile::None && tile == Tile::None) {
        sendTiled(Tile::None);
        return;
    }
    const wlr_box current = geometry();
    if (wanted != Tile::None && tile == Tile::None)
        restore = current;

    const wlr_box area
        = within.value_or(server.usableArea(current.x + current.width / 2.0, current.y + current.height / 2.0));
    const wlr_box box = wanted == Tile::None ? (wlr_box_empty(&restore) ? current : restore) : tileBox(wanted, area);
    tile = wanted;
    sendTiled(wanted);
    if (animate)
        animateTo(box);
    else
        setGeometry(box);
    server.rememberPlace(*this, wanted == Tile::None ? std::optional(box) : std::nullopt);
    updateFrame();
    if (m_foreign)
        wlr_foreign_toplevel_handle_v1_set_maximized(m_foreign, wanted == Tile::Maximized);
}

void View::setFullscreen(bool wanted)
{
    if (wanted == fullscreen) {
        sendFullscreen(wanted);
        return;
    }
    endMorph();
    const wlr_box current = geometry();
    fullscreen = wanted;
    updateFrame();
    sendFullscreen(wanted);
    if (wanted) {
        if (tile == Tile::None)
            restore = current;
        // A game under Wine asks for the whole of the display it believes it is on, and aims the
        // pointer by it; any other window fills the one it is on.
        Output* output = nullptr;
        if (const std::optional<wlr_box> asked = askedPlace()) {
            output = server.outputAt(asked->x + asked->width / 2.0, asked->y + asked->height / 2.0);
            if (output) {
                const wlr_box box = output->box();
                if (!wlr_box_equal(&box, &*asked))
                    output = nullptr;
            }
        }
        if (!output)
            output = server.outputAt(current.x + current.width / 2.0, current.y + current.height / 2.0);
        if (output)
            setGeometry(output->box());
        // Above the bars while it covers the screen.
        wlr_scene_node_reparent(&tree->node, server.layers.fullscreen);
    } else {
        wlr_scene_node_reparent(&tree->node, server.layers.views);
        if (tile != Tile::None)
            setTile(tile);
        else
            setGeometry(restore);
    }
    if (m_foreign)
        wlr_foreign_toplevel_handle_v1_set_fullscreen(m_foreign, wanted);
}

void View::setMinimized(bool wanted)
{
    if (wanted == minimized)
        return;
    endMorph();
    const bool wasFocused = server.focusedView() == this;
    minimized = wanted;
    wlr_scene_node_set_enabled(&tree->node, !wanted);
    sendMinimized(wanted);
    if (m_foreign)
        wlr_foreign_toplevel_handle_v1_set_minimized(m_foreign, wanted);
    if (wanted && wasFocused) {
        setActivated(false);
        server.focusTopmost();
    }
    server.updateIdleInhibition();
}

// Lists the window for taskbars and the overview, with handles to switch to it, close it,
// and take pictures of it.
void View::publish()
{
    m_foreign = wlr_foreign_toplevel_handle_v1_create(server.foreignToplevels);
    m_foreign->data = this;
    m_foreignActivate.connect(m_foreign->events.request_activate, [this] { server.focus(this); });
    m_foreignClose.connect(m_foreign->events.request_close, [this] { close(); });
    m_foreignMinimize.connect<wlr_foreign_toplevel_handle_v1_minimized_event>(
        m_foreign->events.request_minimize, [this](wlr_foreign_toplevel_handle_v1_minimized_event* event) {
            if (event->minimized)
                setMinimized(true);
            else
                server.focus(this);
        });
    m_foreignMaximize.connect<wlr_foreign_toplevel_handle_v1_maximized_event>(
        m_foreign->events.request_maximize, [this](wlr_foreign_toplevel_handle_v1_maximized_event* event) {
            setTile(event->maximized ? Tile::Maximized : Tile::None, true);
        });
    m_foreignFullscreen.connect<wlr_foreign_toplevel_handle_v1_fullscreen_event>(m_foreign->events.request_fullscreen,
        [this](wlr_foreign_toplevel_handle_v1_fullscreen_event* event) { setFullscreen(event->fullscreen); });

    const std::string ownTitle = title();
    const std::string ownAppId = appId();
    const wlr_ext_foreign_toplevel_handle_v1_state state {ownTitle.c_str(), ownAppId.c_str()};
    m_listed = wlr_ext_foreign_toplevel_handle_v1_create(server.toplevelList, &state);
    if (m_listed)
        m_listed->data = this;
    updatePublished();
}

void View::updatePublished()
{
    if (m_decoration)
        m_decoration->update();
    const std::string ownTitle = title();
    const std::string ownAppId = appId();
    if (m_foreign) {
        wlr_foreign_toplevel_handle_v1_set_title(m_foreign, ownTitle.c_str());
        wlr_foreign_toplevel_handle_v1_set_app_id(m_foreign, ownAppId.c_str());
        updateOutput();
    }
    if (m_listed) {
        const wlr_ext_foreign_toplevel_handle_v1_state state {ownTitle.c_str(), ownAppId.c_str()};
        wlr_ext_foreign_toplevel_handle_v1_update_state(m_listed, &state);
    }
}

// The output under the window's middle, for the window list, once the window got there.
void View::updateOutput()
{
    if (!m_foreign)
        return;
    const wlr_box box = geometry();
    const Output* output = server.outputAt(box.x + box.width / 2.0, box.y + box.height / 2.0);
    wlr_output* now = output ? output->output : nullptr;
    if (now == m_foreignOutput)
        return;
    if (m_foreignOutput)
        wlr_foreign_toplevel_handle_v1_output_leave(m_foreign, m_foreignOutput);
    if (now)
        wlr_foreign_toplevel_handle_v1_output_enter(m_foreign, now);
    m_foreignOutput = now;
}

void View::unpublish()
{
    m_foreignActivate.disconnect();
    m_foreignClose.disconnect();
    m_foreignMinimize.disconnect();
    m_foreignMaximize.disconnect();
    m_foreignFullscreen.disconnect();
    if (m_foreign) {
        wlr_foreign_toplevel_handle_v1_destroy(m_foreign);
        m_foreign = nullptr;
        m_foreignOutput = nullptr;
    }
    if (m_listed) {
        wlr_ext_foreign_toplevel_handle_v1_destroy(m_listed);
        m_listed = nullptr;
    }
}

// XdgView ---------------------------------------------------------------------------------

XdgView::XdgView(Server& server, wlr_xdg_toplevel* toplevel)
    : View(server)
    , toplevel(toplevel)
{
    m_content = wlr_scene_xdg_surface_create(tree, toplevel->base);
    // Popups go under the surface they belong to.
    toplevel->base->data = m_content;
    m_captureContent = wlr_scene_xdg_surface_create(m_captureTree, toplevel->base);

    wlr_surface* surface = toplevel->base->surface;
    m_map.connect(surface->events.map, [this] {
        onMapped();
        if (this->toplevel->requested.fullscreen)
            setFullscreen(true);
        else if (this->toplevel->requested.maximized)
            setTile(Tile::Maximized);
    });
    m_unmap.connect(surface->events.unmap, [this] { onUnmapped(); });
    m_commit.connect(surface->events.commit, [this] { commit(); });
    m_destroy.connect(toplevel->events.destroy, [this] { this->server.viewDestroyed(*this); });

    m_requestMove.connect(toplevel->events.request_move, [this] {
        if (mapped)
            this->server.beginMove(*this);
    });
    m_requestResize.connect<wlr_xdg_toplevel_resize_event>(
        toplevel->events.request_resize, [this](wlr_xdg_toplevel_resize_event* event) {
            if (mapped)
                this->server.beginResize(*this, event->edges);
        });
    m_requestMaximize.connect(toplevel->events.request_maximize, [this] {
        if (mapped)
            setTile(this->toplevel->requested.maximized ? Tile::Maximized : Tile::None, true);
        else if (this->toplevel->base->initialized)
            wlr_xdg_surface_schedule_configure(this->toplevel->base);
    });
    m_requestFullscreen.connect(toplevel->events.request_fullscreen, [this] {
        if (mapped)
            setFullscreen(this->toplevel->requested.fullscreen);
        else if (this->toplevel->base->initialized)
            wlr_xdg_surface_schedule_configure(this->toplevel->base);
    });
    m_requestMinimize.connect(toplevel->events.request_minimize, [this] {
        if (mapped)
            setMinimized(true);
    });
    m_setTitle.connect(toplevel->events.set_title, [this] { updatePublished(); });
    m_setAppId.connect(toplevel->events.set_app_id, [this] { updatePublished(); });
}

void XdgView::commit()
{
    if (toplevel->base->initial_commit) {
        // The window picks its own size, and learns what it may ask for.
        wlr_xdg_toplevel_set_wm_capabilities(toplevel,
            WLR_XDG_TOPLEVEL_WM_CAPABILITIES_MAXIMIZE | WLR_XDG_TOPLEVEL_WM_CAPABILITIES_MINIMIZE
                | WLR_XDG_TOPLEVEL_WM_CAPABILITIES_FULLSCREEN);
        // As large as the last window of the application, or as large as it likes.
        const RememberedWindow* kept = server.rememberedPlace(*this);
        wlr_xdg_toplevel_set_size(toplevel, kept ? kept->width : 0, kept ? kept->height : 0);
        applyDecorationMode();
    }
    if (mapped) {
        sizeCommitted();
        damaged();
        server.viewCommitted(*this);
    }
    // Pictures show the window without its shadow.
    wlr_scene_subsurface_tree_set_clip(&m_captureContent->node, &toplevel->base->geometry);
    if (decoration())
        decoration()->update();
}

void XdgView::setDecorationObject(wlr_xdg_toplevel_decoration_v1* object)
{
    m_decorationObject = object;
    m_decorationRequest.connect(object->events.request_mode, [this] { applyDecorationMode(); });
    m_decorationDestroy.connect(object->events.destroy, [this] {
        m_decorationRequest.disconnect();
        m_decorationDestroy.disconnect();
        m_decorationObject = nullptr;
        setDecorated(false);
    });
    applyDecorationMode();
}

void XdgView::applyDecorationMode()
{
    // Programs that draw their own title bar keep it; those that leave it to us, or have no
    // preference, get one. The mode can only be sent once the window is set up.
    if (!m_decorationObject || !toplevel->base->initialized)
        return;
    const bool clientSide = m_decorationObject->requested_mode == WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE;
    wlr_xdg_toplevel_decoration_v1_set_mode(m_decorationObject,
        clientSide ? WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE : WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    setDecorated(!clientSide);
}

std::string XdgView::title() const
{
    return toplevel->title ? toplevel->title : "";
}

std::string XdgView::appId() const
{
    return toplevel->app_id ? toplevel->app_id : "";
}

View* XdgView::parentView() const
{
    if (!toplevel->parent)
        return nullptr;
    for (View* other : server.stackingOrder()) {
        if (auto* xdg = dynamic_cast<XdgView*>(other); xdg && xdg->toplevel == toplevel->parent)
            return other;
    }
    return nullptr;
}

int XdgView::minimumWidth() const
{
    return std::max(toplevel->current.min_width, 1);
}

int XdgView::minimumHeight() const
{
    return std::max(toplevel->current.min_height, 1);
}

bool XdgView::fixedSize() const
{
    const wlr_xdg_toplevel_state& state = toplevel->current;
    return state.min_width > 0 && state.min_width == state.max_width && state.min_height > 0
        && state.min_height == state.max_height;
}

void XdgView::close()
{
    wlr_xdg_toplevel_send_close(toplevel);
}

void XdgView::requestSize(int width, int height)
{
    m_sizeSerial = wlr_xdg_toplevel_set_size(toplevel, width, height);
    m_sizeAsked = monotonicMs();
}

bool XdgView::sizePending() const
{
    // A window that does not answer is not waited for long.
    constexpr uint64_t Patience = 100; // ms
    const uint32_t taken = toplevel->base->current.configure_serial;
    return m_sizeSerial != 0 && int32_t(taken - m_sizeSerial) < 0 && monotonicMs() - m_sizeAsked < Patience;
}

void XdgView::setResizing(bool resizing)
{
    wlr_xdg_toplevel_set_resizing(toplevel, resizing);
}

void XdgView::sendActivated(bool activated)
{
    wlr_xdg_toplevel_set_activated(toplevel, activated);
}

void XdgView::sendTiled(Tile tile)
{
    uint32_t edges = WLR_EDGE_NONE;
    switch (tile) {
    case Tile::None:
        break;
    case Tile::Maximized:
        edges = WLR_EDGE_TOP | WLR_EDGE_BOTTOM | WLR_EDGE_LEFT | WLR_EDGE_RIGHT;
        break;
    case Tile::Left:
        edges = WLR_EDGE_TOP | WLR_EDGE_BOTTOM | WLR_EDGE_LEFT;
        break;
    case Tile::Right:
        edges = WLR_EDGE_TOP | WLR_EDGE_BOTTOM | WLR_EDGE_RIGHT;
        break;
    case Tile::TopLeft:
        edges = WLR_EDGE_TOP | WLR_EDGE_LEFT;
        break;
    case Tile::TopRight:
        edges = WLR_EDGE_TOP | WLR_EDGE_RIGHT;
        break;
    case Tile::BottomLeft:
        edges = WLR_EDGE_BOTTOM | WLR_EDGE_LEFT;
        break;
    case Tile::BottomRight:
        edges = WLR_EDGE_BOTTOM | WLR_EDGE_RIGHT;
        break;
    }
    wlr_xdg_toplevel_set_maximized(toplevel, tile == Tile::Maximized);
    wlr_xdg_toplevel_set_tiled(toplevel, edges);
}

void XdgView::sendFullscreen(bool fullscreen)
{
    wlr_xdg_toplevel_set_fullscreen(toplevel, fullscreen);
    wlr_xdg_surface_schedule_configure(toplevel->base);
}

// XwaylandView ----------------------------------------------------------------------------

XwaylandView::XwaylandView(Server& server, wlr_xwayland_surface* surface)
    : View(server)
    , xsurface(surface)
{
    wlr_scene_node_set_enabled(&tree->node, false);
    m_content = wlr_scene_tree_create(tree);
    m_captureContent = wlr_scene_tree_create(m_captureTree);

    m_destroy.connect(surface->events.destroy, [this] { this->server.viewDestroyed(*this); });
    m_associate.connect(surface->events.associate, [this] { associate(); });
    m_dissociate.connect(surface->events.dissociate, [this] { dissociate(); });

    // Before it is shown, a window may put itself where it likes; afterwards it is placed.
    m_requestConfigure.connect<wlr_xwayland_surface_configure_event>(
        surface->events.request_configure, [this](wlr_xwayland_surface_configure_event* event) {
            m_asked = wlr_box {event->x, event->y, event->width, event->height};
            if (placedRecently()) {
                // Just shown, it keeps the place it was given, whatever size it takes.
                const wlr_box place = placeInX();
                wlr_xwayland_surface_configure(xsurface, place.x, place.y, event->width, event->height);
                sizeCommitted();
            } else if (!mapped || (!isTiled() && !fullscreen)) {
                wlr_xwayland_surface_configure(xsurface, event->x, event->y, event->width, event->height);
                if (mapped) {
                    wlr_scene_node_set_position(&tree->node, event->x, event->y - decorationHeight());
                    updateOutput();
                }
            } else {
                const wlr_box box = placeInX();
                wlr_xwayland_surface_configure(xsurface, box.x, box.y, box.width, box.height);
            }
        });
    m_requestMove.connect(surface->events.request_move, [this] {
        if (mapped)
            this->server.beginMove(*this);
    });
    m_requestResize.connect<wlr_xwayland_resize_event>(
        surface->events.request_resize, [this](wlr_xwayland_resize_event* event) {
            if (mapped)
                this->server.beginResize(*this, event->edges);
        });
    m_requestMaximize.connect(surface->events.request_maximize, [this] {
        if (mapped)
            setTile(xsurface->maximized_horz && xsurface->maximized_vert ? Tile::Maximized : Tile::None, true);
    });
    m_requestFullscreen.connect(surface->events.request_fullscreen, [this] {
        if (mapped)
            setFullscreen(xsurface->fullscreen);
    });
    m_requestMinimize.connect<wlr_xwayland_minimize_event>(
        surface->events.request_minimize, [this](wlr_xwayland_minimize_event* event) {
            if (mapped)
                setMinimized(event->minimize);
        });
    m_requestActivate.connect(surface->events.request_activate, [this] {
        if (mapped)
            this->server.focus(this);
    });
    m_setTitle.connect(surface->events.set_title, [this] { updatePublished(); });
    m_setClass.connect(surface->events.set_class, [this] { updatePublished(); });
    m_setDecorations.connect(surface->events.set_decorations, [this] {
        if (mapped)
            setDecorated(xsurface->decorations == WLR_XWAYLAND_SURFACE_DECORATIONS_ALL);
    });
}

void XwaylandView::associate()
{
    // The X11 window got its Wayland surface; it is shown with it from now on.
    wlr_scene_subsurface_tree_create(m_content, xsurface->surface);
    wlr_scene_subsurface_tree_create(m_captureContent, xsurface->surface);
    m_commit.connect(xsurface->surface->events.commit, [this] {
        if (decoration())
            decoration()->update();
        damaged();
    });
    m_map.connect(xsurface->surface->events.map, [this] {
        // Programs that leave their frame to the window manager, as most X11 ones do, get a
        // title bar; those that draw their own say so in their Motif hints.
        setDecorated(xsurface->decorations == WLR_XWAYLAND_SURFACE_DECORATIONS_ALL);
        wlr_scene_node_set_enabled(&tree->node, true);
        m_asked = wlr_box {xsurface->x, xsurface->y, xsurface->width, xsurface->height};
        onMapped();
        if (xsurface->fullscreen)
            setFullscreen(true);
        else if (xsurface->maximized_horz && xsurface->maximized_vert)
            setTile(Tile::Maximized);
    });
    m_unmap.connect(xsurface->surface->events.unmap, [this] {
        wlr_scene_node_set_enabled(&tree->node, false);
        onUnmapped();
    });
}

void XwaylandView::dissociate()
{
    // The surface trees go with the surface.
    m_commit.disconnect();
    m_map.disconnect();
    m_unmap.disconnect();
}

std::string XwaylandView::title() const
{
    return xsurface->title ? xsurface->title : "";
}

std::string XwaylandView::appId() const
{
    return xsurface->class_ ? xsurface->class_ : "";
}

View* XwaylandView::parentView() const
{
    if (!xsurface->parent)
        return nullptr;
    for (View* other : server.stackingOrder()) {
        if (auto* x = dynamic_cast<XwaylandView*>(other); x && x->xsurface == xsurface->parent)
            return other;
    }
    return nullptr;
}

int XwaylandView::minimumWidth() const
{
    const xcb_size_hints_t* hints = xsurface->size_hints;
    return hints && (hints->flags & XCB_ICCCM_SIZE_HINT_P_MIN_SIZE) ? std::max(hints->min_width, 1) : 1;
}

int XwaylandView::minimumHeight() const
{
    const xcb_size_hints_t* hints = xsurface->size_hints;
    return hints && (hints->flags & XCB_ICCCM_SIZE_HINT_P_MIN_SIZE) ? std::max(hints->min_height, 1) : 1;
}

bool XwaylandView::fixedSize() const
{
    const xcb_size_hints_t* hints = xsurface->size_hints;
    constexpr uint32_t both = XCB_ICCCM_SIZE_HINT_P_MIN_SIZE | XCB_ICCCM_SIZE_HINT_P_MAX_SIZE;
    return hints && (hints->flags & both) == both && hints->min_width > 0 && hints->min_width == hints->max_width
        && hints->min_height > 0 && hints->min_height == hints->max_height;
}

void XwaylandView::close()
{
    wlr_xwayland_surface_close(xsurface);
}

void XwaylandView::moved()
{
    // X11 programs place their menus from where they believe their window is.
    const wlr_box place = placeInX();
    wlr_xwayland_surface_configure(xsurface, place.x, place.y, xsurface->width, xsurface->height);
}

void XwaylandView::requestSize(int width, int height)
{
    const wlr_box place = placeInX();
    wlr_xwayland_surface_configure(xsurface, place.x, place.y, width, height);
}

bool XwaylandView::keepsAskedPlace() const
{
    // Said in its hints and meant: many programs give a place of 0,0 they never meant. A main
    // window keeps its place only when the program chose it on purpose, as Java does for a
    // window it centres itself; one that merely mentions where it is, is placed all the same.
    const xcb_size_hints_t* hints = xsurface->size_hints;
    if (!hints || (xsurface->x == 0 && xsurface->y == 0))
        return false;
    if (hints->flags & XCB_ICCCM_SIZE_HINT_US_POSITION)
        return true;
    return (hints->flags & XCB_ICCCM_SIZE_HINT_P_POSITION)
        && (xsurface->parent
            || (xsurface->window_type_len > 0
                && !wlr_xwayland_surface_has_window_type(xsurface, WLR_XWAYLAND_NET_WM_WINDOW_TYPE_NORMAL)));
}

bool XwaylandView::isMainWindow() const
{
    // Without a type, a window is a normal one.
    return xsurface->window_type_len == 0
        || wlr_xwayland_surface_has_window_type(xsurface, WLR_XWAYLAND_NET_WM_WINDOW_TYPE_NORMAL);
}

wlr_box XwaylandView::placeInX() const
{
    wlr_box box = contentGeometry();
    if (fullscreen && m_heldAt) {
        box.x = m_heldAt->x;
        box.y = m_heldAt->y;
    }
    return box;
}

void XwaylandView::sendActivated(bool activated)
{
    wlr_xwayland_surface_activate(xsurface, activated);
    if (activated)
        wlr_xwayland_surface_restack(xsurface, nullptr, XCB_STACK_MODE_ABOVE);
}

void XwaylandView::sendReactivated()
{
    // X11 has one focus, which a window of a game or a menu that took it may still hold;
    // asking again costs nothing when it is already here.
    wlr_xwayland_surface_activate(xsurface, true);
}

void XwaylandView::sendTiled(Tile tile)
{
    // X has no tiles: a half is told as maximized from top to bottom, a quarter as nothing.
    const bool tall = tile == Tile::Maximized || tile == Tile::Left || tile == Tile::Right;
    wlr_xwayland_surface_set_maximized(xsurface, tile == Tile::Maximized, tall);
}

void XwaylandView::sendFullscreen(bool fullscreen)
{
    // A game under Wine takes the display it asked for to begin where that one does, and puts
    // the pointer back in the middle of its window by that; Xwayland lets it only within the
    // window. So moved to another display, the window stays where it was in X11, which places
    // the pointer from where X11 believes the window is and so keeps it in the game.
    if (!fullscreen) {
        m_heldAt.reset();
    } else if (!m_heldAt && m_asked) {
        const Output* output = server.outputAt(m_asked->x + m_asked->width / 2.0, m_asked->y + m_asked->height / 2.0);
        const wlr_box box = output ? output->box() : wlr_box {};
        if (output && wlr_box_equal(&box, &*m_asked))
            m_heldAt = box;
    }
    wlr_xwayland_surface_set_fullscreen(xsurface, fullscreen);
}

void XwaylandView::sendMinimized(bool minimized)
{
    wlr_xwayland_surface_set_minimized(xsurface, minimized);
}

// Unmanaged -------------------------------------------------------------------------------

Unmanaged::Unmanaged(Server& server, wlr_xwayland_surface* surface)
    : NodeOwner(Kind::Unmanaged)
    , xsurface(surface)
    , m_server(server)
{
    m_destroy.connect(surface->events.destroy, [this] { m_server.unmanagedDestroyed(*this); });
    m_associate.connect(surface->events.associate, [this] {
        m_map.connect(xsurface->surface->events.map, [this] { map(); });
        m_unmap.connect(xsurface->surface->events.unmap, [this] { unmap(); });
    });
    m_dissociate.connect(surface->events.dissociate, [this] {
        m_map.disconnect();
        m_unmap.disconnect();
    });
    m_requestConfigure.connect<wlr_xwayland_surface_configure_event>(
        surface->events.request_configure, [this](wlr_xwayland_surface_configure_event* event) {
            wlr_xwayland_surface_configure(xsurface, event->x, event->y, event->width, event->height);
        });
    m_setGeometry.connect(surface->events.set_geometry, [this] {
        if (m_tree)
            wlr_scene_node_set_position(&m_tree->node, xsurface->x, xsurface->y);
    });
}

void Unmanaged::map()
{
    m_tree = wlr_scene_tree_create(m_server.layers.unmanaged);
    m_tree->node.data = static_cast<NodeOwner*>(this);
    wlr_scene_subsurface_tree_create(m_tree, xsurface->surface);
    wlr_scene_node_set_position(&m_tree->node, xsurface->x, xsurface->y);
    // Menus take the keyboard, unless the overview or the like holds it.
    if (!m_server.keyboardHeldByLayer())
        focus();
}

void Unmanaged::focus()
{
    if (!wlr_xwayland_surface_override_redirect_wants_focus(xsurface))
        return;
    m_server.focusSurface(xsurface->surface);
    // X11 has to hear of it too: Wine's fullscreen games are windows of this kind, and only one
    // it believes is in front keeps the pointer in itself and reads how the mouse moves.
    wlr_xwayland_surface_activate(xsurface, true);
}

void Unmanaged::unmap()
{
    if (m_tree) {
        wlr_scene_node_destroy(&m_tree->node);
        m_tree = nullptr;
    }
    if (m_server.seat->keyboard_state.focused_surface == xsurface->surface)
        m_server.focusTopmost();
}

} // namespace atlas
