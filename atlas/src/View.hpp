#pragma once

#include "Decoration.hpp"
#include "Server.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

namespace atlas {

class SlicedPicture;
class WindowCapture;

// An application window, of a Wayland program or an X11 one. This part decides where windows
// go and what state they are in; the kinds of windows below tell their program about it.
class View : public NodeOwner {
public:
    explicit View(Server& server);
    ~View() override;

    View(const View&) = delete;
    View& operator=(const View&) = delete;

    virtual wlr_surface* surface() const = 0;
    virtual std::string title() const = 0;
    virtual std::string appId() const = 0;
    // The window this one is a dialog of, if any.
    virtual View* parentView() const = 0;
    virtual int minimumWidth() const { return 1; }
    virtual int minimumHeight() const { return 1; }
    virtual void close() = 0;

    // The window without its shadow, and with the title bar drawn for it, in layout
    // coordinates; what is placed, tiled and moved.
    wlr_box geometry() const;
    // The program's own part of the window, below any title bar drawn for it.
    wlr_box contentGeometry() const;
    void moveTo(int x, int y);
    // Asks the window to take this geometry; it moves at once and resizes when it can.
    void setGeometry(const wlr_box& box);
    // A size asked for that the window has not taken up yet; another asked meanwhile would only
    // make it fall further behind, drawing stretched pictures of the sizes it passed.
    virtual bool sizePending() const { return false; }
    // Being resized by the user, which the window may draw differently.
    virtual void setResizing(bool) { }
    // As setGeometry(), with a picture of the window going from where it was to there
    // meanwhile, until the window drew itself in its new size.
    void animateTo(const wlr_box& box);

    void setActivated(bool activated);
    // With `animate`, it goes there as animateTo() has it: for tiles the user asked for. It
    // tiles within what is free of the screen under its middle, or within `within`: the free part
    // of the screen a drag let go on.
    void setTile(Tile tile, bool animate = false, std::optional<wlr_box> within = std::nullopt);
    void setFullscreen(bool fullscreen);
    void setMinimized(bool minimized);

    bool isTiled() const { return tile != Tile::None; }

    // Whether the compositor draws the title bar, for programs that do not.
    void setDecorated(bool decorated);
    // Title bars took another height; `content` is where the program's part was before.
    void titleBarResized(const wlr_box& content);
    Decoration* decoration() const { return m_decoration.get(); }
    int decorationHeight() const;
    // Lays out and draws the title bar again after the window changed.
    void updateFrame();
    // The output is going away; the window is no longer said to be on it.
    void forgetOutput(wlr_output* output)
    {
        if (m_foreignOutput == output)
            m_foreignOutput = nullptr;
    }

    // The window alone, to take pictures of: the main scene would show whatever overlaps it.
    wlr_scene_node* captureNode() const { return &m_captureTree->node; }
    wlr_scene_tree* captureTree() const { return m_captureTree; }
    // What copies of the window alone are taken from, made the first time one is asked for.
    wlr_ext_image_capture_source_v1* captureSource();
    // The window committed, maybe drawing something new, which copies waiting for it get.
    void damaged();

    Server& server;
    wlr_scene_tree* tree = nullptr; // where the window is, title bar and all
    bool mapped = false;
    bool activated = false;
    bool minimized = false;
    bool fullscreen = false;
    Tile tile = Tile::None;
    wlr_box restore {}; // the geometry to return to from a tile or full screen
    bool handled = false; // moved or resized by the user since it was placed
    // Whether it is a main window of its program, the kind whose place is kept for the next
    // one, rather than a splash screen, a toolbox or the like that X11 tells apart.
    virtual bool isMainWindow() const { return true; }
    // Whether the program keeps the window at one size, as with an updater's progress, which
    // is then no main window: it takes neither the place nor the tile its application had.
    virtual bool fixedSize() const { return false; }

protected:
    virtual wlr_box size() const = 0; // width and height; x and y are ignored
    virtual void moved() { }
    virtual void requestSize(int width, int height) = 0;
    virtual void sendActivated(bool activated) = 0;
    // Activated once more, for windows that may have lost it without being told.
    virtual void sendReactivated() { }
    virtual void sendTiled(Tile tile) = 0;
    virtual void sendFullscreen(bool fullscreen) = 0;
    virtual void sendMinimized(bool) { }
    // Where the program would have the window, if it says; full screen, it fills the output there.
    virtual std::optional<wlr_box> askedPlace() const { return std::nullopt; }
    // Whether the window is put where it asked to be rather than placed, as a program's own
    // popups are that X11 manages, such as a field to rename something in.
    virtual bool keepsAskedPlace() const { return false; }

    void onMapped();
    void onUnmapped();
    // Whether the window showed a moment ago and was left where it was put.
    bool placedRecently() const;
    // The window's size changed: right after it showed, it is placed again.
    void sizeCommitted();
    void updatePublished();
    void updateOutput();

    Tile m_rememberedTile = Tile::None; // to go into once shown, as the last window of its kind was
    wlr_scene_tree* m_content = nullptr; // the program's surfaces, in the tree
    wlr_scene* m_captureScene;
    wlr_scene_tree* m_captureTree = nullptr;
    wlr_scene_tree* m_captureContent = nullptr;

private:
    WindowCapture& capture();
    void stepMorph();
    void endMorph();
    void place();
    void publish();
    void unpublish();

    // The pictures standing in for the window while it moves to a tile: of how it was, and of
    // how it is once it drew itself in its new size, which the first fades into.
    std::unique_ptr<SlicedPicture> m_morphOld;
    std::unique_ptr<SlicedPicture> m_morphNew;
    EventSource m_morphTimer;
    wlr_box m_morphFrom {};
    wlr_box m_morphTo {};
    uint64_t m_morphStart = 0;
    uint64_t m_morphNewAt = 0; // when the window drew itself in its new size
    uint64_t m_placedAt = 0;
    wlr_box m_placedSize {};
    std::unique_ptr<Decoration> m_decoration;
    std::unique_ptr<WindowCapture> m_capture;
    wlr_foreign_toplevel_handle_v1* m_foreign = nullptr;
    wlr_output* m_foreignOutput = nullptr; // the one the handle says the window is on
    wlr_ext_foreign_toplevel_handle_v1* m_listed = nullptr;
    Listener m_foreignActivate;
    Listener m_foreignClose;
    Listener m_foreignMinimize;
    Listener m_foreignMaximize;
    Listener m_foreignFullscreen;
};

// A window of xdg-shell, the Wayland way.
class XdgView : public View {
public:
    XdgView(Server& server, wlr_xdg_toplevel* toplevel);

    wlr_surface* surface() const override { return toplevel->base->surface; }
    std::string title() const override;
    std::string appId() const override;
    View* parentView() const override;
    int minimumWidth() const override;
    int minimumHeight() const override;
    bool fixedSize() const override;
    void close() override;

    // The window's say in who draws its title bar, through xdg-decoration.
    void setDecorationObject(wlr_xdg_toplevel_decoration_v1* object);

    wlr_xdg_toplevel* toplevel;

    bool sizePending() const override;
    void setResizing(bool resizing) override;

protected:
    wlr_box size() const override { return toplevel->base->geometry; }
    void requestSize(int width, int height) override;
    void sendActivated(bool activated) override;
    void sendTiled(Tile tile) override;
    void sendFullscreen(bool fullscreen) override;

private:
    void commit();
    void applyDecorationMode();

    wlr_xdg_toplevel_decoration_v1* m_decorationObject = nullptr;
    uint32_t m_sizeSerial = 0; // of the configure that asked for the last size
    uint64_t m_sizeAsked = 0; // ms, of the monotonic clock
    Listener m_decorationRequest;
    Listener m_decorationDestroy;
    Listener m_map;
    Listener m_unmap;
    Listener m_commit;
    Listener m_destroy;
    Listener m_requestMove;
    Listener m_requestResize;
    Listener m_requestMaximize;
    Listener m_requestFullscreen;
    Listener m_requestMinimize;
    Listener m_setTitle;
    Listener m_setAppId;
};

// A window of an X11 program, through Xwayland.
class XwaylandView : public View {
public:
    XwaylandView(Server& server, wlr_xwayland_surface* surface);

    wlr_surface* surface() const override { return xsurface->surface; }
    std::string title() const override;
    std::string appId() const override;
    View* parentView() const override;
    int minimumWidth() const override;
    int minimumHeight() const override;
    bool fixedSize() const override;
    void close() override;

    wlr_xwayland_surface* xsurface;

protected:
    wlr_box size() const override { return {0, 0, xsurface->width, xsurface->height}; }
    void moved() override;
    void requestSize(int width, int height) override;
    void sendActivated(bool activated) override;
    void sendReactivated() override;
    void sendTiled(Tile tile) override;
    void sendFullscreen(bool fullscreen) override;
    void sendMinimized(bool minimized) override;
    std::optional<wlr_box> askedPlace() const override { return m_asked; }
    bool keepsAskedPlace() const override;
    bool isMainWindow() const override;

private:
    void associate();
    void dissociate();
    // Where X11 is told the window is, which is where it shows but for a game's, see m_heldAt.
    wlr_box placeInX() const;

    std::optional<wlr_box> m_asked;
    // Where a fullscreen window that asked for the whole of a display stays in X11, wherever it
    // is shown: a game under Wine aims the pointer by the place it believes its window has.
    std::optional<wlr_box> m_heldAt;

    Listener m_destroy;
    Listener m_associate;
    Listener m_dissociate;
    Listener m_map;
    Listener m_unmap;
    Listener m_requestConfigure;
    Listener m_requestMove;
    Listener m_requestResize;
    Listener m_requestMaximize;
    Listener m_requestFullscreen;
    Listener m_requestMinimize;
    Listener m_requestActivate;
    Listener m_setTitle;
    Listener m_setClass;
    Listener m_setDecorations;
    Listener m_commit;
};

// A menu, tooltip or the like of an X11 program, which places itself and is no window of its own;
// also the fullscreen windows of games under Wine.
class Unmanaged : public NodeOwner {
public:
    Unmanaged(Server& server, wlr_xwayland_surface* surface);

    // Gives it the keyboard, if it is one that takes it.
    void focus();

    wlr_xwayland_surface* xsurface;

private:
    void map();
    void unmap();

    Server& m_server;
    wlr_scene_tree* m_tree = nullptr;
    Listener m_destroy;
    Listener m_associate;
    Listener m_dissociate;
    Listener m_map;
    Listener m_unmap;
    Listener m_setGeometry;
    Listener m_requestConfigure;
};

} // namespace atlas
