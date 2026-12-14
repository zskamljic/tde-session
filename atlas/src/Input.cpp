#include "Server.hpp"

#include "Animation.hpp"
#include "Lock.hpp"
#include "Parts.hpp"

#include <linux/input-event-codes.h>
#include <sys/inotify.h>
#include <unistd.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <format>
#include <fstream>
#include <limits>
#include <memory>
#include <regex>
#include <set>
#include <string_view>
#include <utility>

namespace atlas {
namespace {

constexpr uint32_t BindingModifiers = WLR_MODIFIER_SHIFT | WLR_MODIFIER_CTRL | WLR_MODIFIER_ALT | WLR_MODIFIER_LOGO;
constexpr int SnapEdge = 4; // pixels from the screen edge where a dragged window snaps

// How far behind its own serial a copy is remembered. A copy asked for with a serial older than
// the remembered one is dropped without a word to the one asking, which then believes the
// clipboard its own and pastes that old text for as long as it runs. A terminal copying for a
// program, well after the last key it was given, asks so; and a clipboard tool takes a serial
// newer than any key. With this much slack the copy that arrives last is the one kept.
constexpr uint32_t SelectionSerialSlack = 1u << 30;

// What changes to a watched folder are of interest: files written, moved in, made or removed.
constexpr uint32_t WatchedChanges = IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE | IN_DELETE;

// Reads what inotify told, which only says that something changed.
void drain(int fd)
{
    alignas(inotify_event) char events[4096];
    while (read(fd, events, sizeof events) > 0) { }
}

std::string environment(const char* name)
{
    const char* value = std::getenv(name);
    return value ? value : "";
}

// The keyboard layout: from XKB_DEFAULT_* when set, as for any wlroots compositor, otherwise
// the system one that localectl keeps for X11.
xkb_rule_names keyboardLayout(std::string& layout, std::string& variant, std::string& options)
{
    if (environment("XKB_DEFAULT_LAYOUT").empty()) {
        std::ifstream file("/etc/X11/xorg.conf.d/00-keyboard.conf");
        const std::regex option(R"re(Option\s+"(XkbLayout|XkbVariant|XkbOptions)"\s+"([^"]*)")re");
        std::string line;
        std::smatch match;
        while (std::getline(file, line)) {
            if (!std::regex_search(line, match, option))
                continue;
            if (match[1] == "XkbLayout")
                layout = match[2];
            else if (match[1] == "XkbVariant")
                variant = match[2];
            else
                options = match[2];
        }
    }
    xkb_rule_names names {};
    if (!layout.empty()) {
        names.layout = layout.c_str();
        names.variant = variant.empty() ? nullptr : variant.c_str();
        names.options = options.empty() ? nullptr : options.c_str();
    }
    return names;
}

// Gives a keyboard of the machine the layout the system has.
void setSystemKeymap(wlr_keyboard* keyboard)
{
    std::string layout, variant, options;
    const xkb_rule_names names = keyboardLayout(layout, variant, options);
    const std::unique_ptr<xkb_context, decltype(&xkb_context_unref)> context(
        xkb_context_new(XKB_CONTEXT_NO_FLAGS), &xkb_context_unref);
    std::unique_ptr<xkb_keymap, decltype(&xkb_keymap_unref)> keymap(
        xkb_keymap_new_from_names(context.get(), &names, XKB_KEYMAP_COMPILE_NO_FLAGS), &xkb_keymap_unref);
    // A layout xkbcommon does not know: its own default.
    if (!keymap)
        keymap.reset(xkb_keymap_new_from_names(context.get(), nullptr, XKB_KEYMAP_COMPILE_NO_FLAGS));
    wlr_keyboard_set_keymap(keyboard, keymap.get());
}

// The bit of Num Lock among the modifiers of the keyboard's keymap; 0 when it has none.
uint32_t numLockMask(const wlr_keyboard* keyboard)
{
    if (!keyboard->keymap)
        return 0;
    const xkb_mod_index_t index = xkb_keymap_mod_get_index(keyboard->keymap, XKB_MOD_NAME_NUM);
    return index == XKB_MOD_INVALID ? 0 : 1u << index;
}

// Turns Num Lock on or off on the keyboard, and its light with it.
void setNumLock(wlr_keyboard* keyboard, bool on)
{
    const uint32_t mask = numLockMask(keyboard);
    const wlr_keyboard_modifiers& now = keyboard->modifiers;
    const uint32_t locked = on ? now.locked | mask : now.locked & ~mask;
    if (mask && locked != now.locked)
        wlr_keyboard_notify_modifiers(keyboard, now.depressed, now.latched, locked, now.group);
}

bool isSuper(xkb_keysym_t sym)
{
    return sym == XKB_KEY_Super_L || sym == XKB_KEY_Super_R;
}

// Calls a method of a part of the shell over the session bus, or runs `otherwise` when that
// part is not there.
void callShell(std::string_view object, std::string_view call, std::string_view otherwise)
{
    Server::spawn(std::format("busctl --user call {} {} 2>/dev/null || {}", object, call, otherwise));
}

// Asks the bar to do `method`.
void hermes(std::string_view method, std::string_view otherwise)
{
    callShell("io.github.zskamljic.Hermes /io/github/zskamljic/Hermes",
        std::format("io.github.zskamljic.Hermes {}", method), otherwise);
}

// The window switcher of the overview that a modifier holds open: Flip 3D for Super, the
// switcher for Alt.
std::string_view pickerFor(uint32_t modifier)
{
    return modifier == WLR_MODIFIER_LOGO ? "Flip" : "Switcher";
}

// Asks the window switcher held open by `modifier` to do `call`.
void callPicker(uint32_t modifier, std::string_view call, std::string_view otherwise)
{
    const std::string_view picker = pickerFor(modifier);
    callShell(std::format("io.github.zskamljic.Argus /io/github/zskamljic/Argus/{}", picker),
        std::format("io.github.zskamljic.Argus.{} {}", picker, call), otherwise);
}

} // namespace

Keyboard::Keyboard(Server& server, wlr_keyboard* keyboard, bool virtualKeyboard)
    : keyboard(keyboard)
    , virtualKeyboard(virtualKeyboard)
    , m_server(server)
{
    m_key.connect<wlr_keyboard_key_event>(keyboard->events.key, [this](wlr_keyboard_key_event* event) {
        const bool pressed = event->state == WL_KEYBOARD_KEY_STATE_PRESSED;
        if (m_server.handleKey(*this, event->keycode, pressed))
            return;
        wlr_seat_set_keyboard(m_server.seat, this->keyboard);
        wlr_seat_keyboard_notify_key(m_server.seat, event->time_msec, event->keycode, event->state);
    });
    m_modifiers.connect(keyboard->events.modifiers, [this] {
        m_server.modifiersChanged(*this);
        wlr_seat_set_keyboard(m_server.seat, this->keyboard);
        wlr_seat_keyboard_notify_modifiers(m_server.seat, &this->keyboard->modifiers);
    });
    m_destroy.connect(keyboard->base.events.destroy, [this] { m_server.keyboardDestroyed(*this); });
}

void Server::setUpInput()
{
    cursor = wlr_cursor_create();
    wlr_cursor_attach_output_layout(cursor, outputLayout);
    loadCursorTheme();

    m_cursorMotion.connect<wlr_pointer_motion_event>(cursor->events.motion, [this](wlr_pointer_motion_event* event) {
        pointerMotion(&event->pointer->base, event->time_msec, event->delta_x, event->delta_y, event->unaccel_dx,
            event->unaccel_dy);
    });
    // Tablets and the pointer of a virtual machine say where it is; programs see how far that is.
    m_cursorMotionAbsolute.connect<wlr_pointer_motion_absolute_event>(
        cursor->events.motion_absolute, [this](wlr_pointer_motion_absolute_event* event) {
            double x = 0;
            double y = 0;
            wlr_cursor_absolute_to_layout_coords(cursor, &event->pointer->base, event->x, event->y, &x, &y);
            const double dx = x - cursor->x;
            const double dy = y - cursor->y;
            pointerMotion(&event->pointer->base, event->time_msec, dx, dy, dx, dy);
        });
    m_cursorButton.connect<wlr_pointer_button_event>(
        cursor->events.button, [this](wlr_pointer_button_event* event) { cursorButton(event); });
    m_cursorAxis.connect<wlr_pointer_axis_event>(cursor->events.axis, [this](wlr_pointer_axis_event* event) {
        wlr_idle_notifier_v1_notify_activity(idleNotifier, seat);
        // As far as the settings say for this kind of device; wheels in steps of their own.
        const auto pointer = std::ranges::find(m_pointers, &event->pointer->base, &Pointer::device);
        const bool touchpad = pointer != m_pointers.end() && (*pointer)->touchpad;
        const double factor = (touchpad ? m_settings.touchpad : m_settings.mouse).scrollSpeed / 100.0;
        wlr_seat_pointer_notify_axis(seat, event->time_msec, event->orientation, event->delta * factor,
            int32_t(std::lround(event->delta_discrete * factor)), event->source, event->relative_direction);
    });
    m_cursorFrame.connect(cursor->events.frame, [this] { wlr_seat_pointer_notify_frame(seat); });

    seat = wlr_seat_create(display, "seat0");
    m_relativePointers = wlr_relative_pointer_manager_v1_create(display);
    m_pointerConstraints = wlr_pointer_constraints_v1_create(display);
    m_newConstraint.connect(m_pointerConstraints->events.new_constraint, [this] { updateConstraint(); });
    m_pointerFocusChange.connect(seat->pointer_state.events.focus_change, [this] { updateConstraint(); });
    m_keyboardFocusChange.connect(seat->keyboard_state.events.focus_change, [this] { updateConstraint(); });
    m_newInput.connect<wlr_input_device>(
        backend->events.new_input, [this](wlr_input_device* device) { newInput(device); });
    watchKeyboardLayout();
    watchSettings();

    m_requestCursor.connect<wlr_seat_pointer_request_set_cursor_event>(
        seat->events.request_set_cursor, [this](wlr_seat_pointer_request_set_cursor_event* event) {
            if (m_cursorMode == CursorMode::Passthrough && event->seat_client == seat->pointer_state.focused_client)
                wlr_cursor_set_surface(cursor, event->surface, event->hotspot_x, event->hotspot_y);
        });
    auto* shapes = wlr_cursor_shape_manager_v1_create(display, 1);
    m_requestCursorShape.connect<wlr_cursor_shape_manager_v1_request_set_shape_event>(
        shapes->events.request_set_shape, [this](wlr_cursor_shape_manager_v1_request_set_shape_event* event) {
            if (m_cursorMode == CursorMode::Passthrough && event->seat_client == seat->pointer_state.focused_client)
                wlr_cursor_set_xcursor(cursor, xcursor, wlr_cursor_shape_v1_name(event->shape));
        });
    m_requestSelection.connect<wlr_seat_request_set_selection_event>(
        seat->events.request_set_selection, [this](wlr_seat_request_set_selection_event* event) {
            wlr_seat_set_selection(seat, event->source, event->serial - SelectionSerialSlack);
        });
    m_requestPrimarySelection.connect<wlr_seat_request_set_primary_selection_event>(
        seat->events.request_set_primary_selection, [this](wlr_seat_request_set_primary_selection_event* event) {
            wlr_seat_set_primary_selection(seat, event->source, event->serial - SelectionSerialSlack);
        });

    // Drag and drop between windows; the dragged icon follows the pointer.
    m_requestStartDrag.connect<wlr_seat_request_start_drag_event>(
        seat->events.request_start_drag, [this](wlr_seat_request_start_drag_event* event) {
            if (wlr_seat_validate_pointer_grab_serial(seat, event->origin, event->serial))
                wlr_seat_start_pointer_drag(seat, event->drag, event->serial);
            else
                wlr_data_source_destroy(event->drag->source);
        });
    m_startDrag.connect<wlr_drag>(seat->events.start_drag, [this](wlr_drag* drag) {
        if (!drag->icon)
            return;
        m_dragIcon = wlr_scene_drag_icon_create(layers.feedback, drag->icon);
        wlr_scene_node_set_position(&m_dragIcon->node, int(cursor->x), int(cursor->y));
        m_dragIconDestroy.connect(drag->icon->events.destroy, [this] {
            m_dragIcon = nullptr;
            m_dragIconDestroy.disconnect();
        });
    });

    // Programs that type or point, such as wtype and on-screen keyboards.
    auto* virtualKeyboards = wlr_virtual_keyboard_manager_v1_create(display);
    m_newVirtualKeyboard.connect<wlr_virtual_keyboard_v1>(virtualKeyboards->events.new_virtual_keyboard,
        [this](wlr_virtual_keyboard_v1* keyboard) { newKeyboard(&keyboard->keyboard, true); });
    auto* virtualPointers = wlr_virtual_pointer_manager_v1_create(display);
    m_newVirtualPointer.connect<wlr_virtual_pointer_v1_new_pointer_event>(
        virtualPointers->events.new_virtual_pointer, [this](wlr_virtual_pointer_v1_new_pointer_event* event) {
            wlr_cursor_attach_input_device(cursor, &event->new_pointer->pointer.base);
        });
}

void Server::newInput(wlr_input_device* device)
{
    switch (device->type) {
    case WLR_INPUT_DEVICE_KEYBOARD:
        newKeyboard(wlr_keyboard_from_input_device(device), false);
        break;
    // Touch screens and tablets wait until their events are handled.
    case WLR_INPUT_DEVICE_POINTER:
        wlr_cursor_attach_input_device(cursor, device);
        configurePointer(*m_pointers.emplace_back(std::make_unique<Pointer>(*this, device)));
        break;
    default:
        break;
    }
    updateCapabilities();
}

void Server::newKeyboard(wlr_keyboard* keyboard, bool virtualKeyboard)
{
    // Virtual keyboards bring the keymap of the program behind them.
    if (!virtualKeyboard)
        giveSystemKeymap(keyboard);
    wlr_keyboard_set_repeat_info(keyboard, 25, 600);
    m_keyboards.push_back(std::make_unique<Keyboard>(*this, keyboard, virtualKeyboard));
    wlr_seat_set_keyboard(seat, keyboard);
    updateCapabilities();
}

void Server::watchKeyboardLayout()
{
    // Set for the session, it stays as it is.
    if (!environment("XKB_DEFAULT_LAYOUT").empty())
        return;
    m_keyboardWatch = FileDescriptor(inotify_init1(IN_NONBLOCK | IN_CLOEXEC));
    if (!m_keyboardWatch)
        return;
    // localectl writes the file anew; the folder may not be there before it first does.
    for (const char* folder : {"/etc/X11", "/etc/X11/xorg.conf.d"})
        inotify_add_watch(m_keyboardWatch.get(), folder, WatchedChanges);
    m_keyboardWatchSource = addReader<&Server::keyboardLayoutChanged>(eventLoop, m_keyboardWatch.get(), this);
}

void Server::keyboardLayoutChanged()
{
    drain(m_keyboardWatch.get());
    // The folder made since starting is watched from now on.
    inotify_add_watch(m_keyboardWatch.get(), "/etc/X11/xorg.conf.d", WatchedChanges);
    for (const auto& keyboard : m_keyboards) {
        if (!keyboard->virtualKeyboard)
            giveSystemKeymap(keyboard->keyboard);
    }
}

void Server::giveSystemKeymap(wlr_keyboard* keyboard)
{
    // A new keymap starts with nothing locked; Num Lock is put back rather than followed.
    m_replacingKeymap = true;
    setSystemKeymap(keyboard);
    m_replacingKeymap = false;
    setNumLock(keyboard, m_numLock);
}

void Server::turnNumLock(bool on)
{
    m_numLock = on;
    for (const auto& keyboard : m_keyboards) {
        if (!keyboard->virtualKeyboard)
            setNumLock(keyboard->keyboard, on);
    }
}

void Server::pointerDestroyed(Pointer& pointer)
{
    std::erase_if(m_pointers, [&](const auto& p) { return p.get() == &pointer; });
}

void Server::configurePointer(const Pointer& pointer) const
{
    if (!wlr_input_device_is_libinput(pointer.device))
        return;
    libinput_device* device = wlr_libinput_get_device_handle(pointer.device);
    const PointerSettings& settings = pointer.touchpad ? m_settings.touchpad : m_settings.mouse;
    if (libinput_device_config_accel_is_available(device))
        libinput_device_config_accel_set_speed(device, settings.speed / 100.0);
    if (libinput_device_config_scroll_has_natural_scroll(device))
        libinput_device_config_scroll_set_natural_scroll_enabled(device, settings.naturalScroll);
    if (!pointer.touchpad)
        return;
    libinput_device_config_tap_set_enabled(
        device, settings.tapToClick ? LIBINPUT_CONFIG_TAP_ENABLED : LIBINPUT_CONFIG_TAP_DISABLED);
    if (libinput_device_config_dwt_is_available(device))
        libinput_device_config_dwt_set_enabled(
            device, settings.disableWhileTyping ? LIBINPUT_CONFIG_DWT_ENABLED : LIBINPUT_CONFIG_DWT_DISABLED);
}

void Server::watchSettings()
{
    m_settingsWatch = FileDescriptor(inotify_init1(IN_NONBLOCK | IN_CLOEXEC));
    if (m_settingsWatch)
        m_settingsWatchSource = addReader<&Server::applySettings>(eventLoop, m_settingsWatch.get(), this);
    applySettings();

    // Num Lock at login, as the settings say or as it was left; kept for Settings to show.
    const std::string state = numLockStatePath();
    switch (m_settings.numLock) {
    case NumLock::Last:
        turnNumLock(loadNumLockState(state));
        break;
    case NumLock::On:
        turnNumLock(true);
        break;
    case NumLock::Off:
        turnNumLock(false);
        break;
    }
    saveNumLockState(state, m_numLock);
}

void Server::applySettings()
{
    // The files' folders, or the nearest ones there are, to see them made; editors save by
    // replacing the file, so the folder is watched rather than the file.
    if (m_settingsWatch) {
        drain(m_settingsWatch.get());
        for (std::string folder : {settingsPath(), desktopSettingsPath(), numLockStatePath()}) {
            while (!folder.empty()) {
                folder.erase(folder.rfind('/'));
                if (inotify_add_watch(m_settingsWatch.get(), folder.empty() ? "/" : folder.c_str(), WatchedChanges)
                    >= 0)
                    break;
            }
        }
    }

    // Num Lock as Settings turns it, for keyboards without the key.
    if (const bool numLock = loadNumLockState(numLockStatePath()); numLock != m_numLock)
        turnNumLock(numLock);

    // The title bars drawn here and the pointer, as TDE's programs have them.
    if (DesktopSettings changed = loadDesktopSettings(desktopSettingsPath()); changed != desktop) {
        const bool cursorChanged
            = changed.cursorTheme != desktop.cursorTheme || changed.cursorSize != desktop.cursorSize;
        const bool resized = changed.compactTitleBars != desktop.compactTitleBars;
        std::vector<wlr_box> contents;
        for (const auto& view : m_views)
            contents.push_back(view->contentGeometry());
        desktop = std::move(changed);
        for (size_t i = 0; i < m_views.size(); ++i) {
            View& view = *m_views[i];
            if (!view.decoration())
                continue;
            if (resized)
                view.titleBarResized(contents[i]);
            else
                view.decoration()->update();
        }
        if (cursorChanged)
            loadCursorTheme();
    }

    Settings settings = loadSettings(settingsPath());
    if (settings == m_settings)
        return;
    m_settings = settings;
    windowAnimationTime = m_settings.windowAnimation;
    updatePrimaryOutput();
    for (const auto& pointer : m_pointers)
        configurePointer(*pointer);
}

void Server::loadCursorTheme()
{
    // The theme and size the desktop's config names, else those the session was started with,
    // else the usual ones. Programs started from now on are told them too.
    static const std::string sessionTheme = environment("XCURSOR_THEME");
    static const std::string sessionSize = environment("XCURSOR_SIZE");
    const std::string theme = desktop.cursorTheme.empty() ? sessionTheme : desktop.cursorTheme;
    unsigned size = unsigned(desktop.cursorSize);
    if (size == 0
        && (std::from_chars(sessionSize.data(), sessionSize.data() + sessionSize.size(), size).ec != std::errc {}
            || size == 0 || size > 256))
        size = 24;
    wlr_xcursor_manager* loaded = wlr_xcursor_manager_create(theme.empty() ? nullptr : theme.c_str(), size);
    if (!loaded)
        return;
    // The cursor lets go of the old one before it goes.
    wlr_cursor_set_xcursor(cursor, loaded, "default");
    wlr_xcursor_manager* old = std::exchange(xcursor, loaded);
    updateXwaylandCursor();
    // The first, at start, is what the session was started with already.
    if (!old)
        return;
    wlr_xcursor_manager_destroy(old);

    if (theme.empty())
        unsetenv("XCURSOR_THEME");
    else
        setenv("XCURSOR_THEME", theme.c_str(), true);
    setenv("XCURSOR_SIZE", std::to_string(size).c_str(), true);
    // At the login screen, nothing else starts that would want it.
    if (!greeter)
        spawn(theme.empty() ? "systemctl --user unset-environment XCURSOR_THEME; "
                              "dbus-update-activation-environment --systemd XCURSOR_SIZE"
                            : "dbus-update-activation-environment --systemd XCURSOR_THEME XCURSOR_SIZE");
    // Whatever is under the pointer sets its own again once the pointer enters it anew.
    if (idleNotifier && m_cursorMode == CursorMode::Passthrough && !m_locked)
        refreshPointerFocus();
}

void Server::refreshPointerFocus()
{
    wlr_seat_pointer_clear_focus(seat);
    timespec now {};
    clock_gettime(CLOCK_MONOTONIC, &now);
    cursorMotion(uint32_t(now.tv_sec * 1000 + now.tv_nsec / 1'000'000));
}

void Server::keyboardDestroyed(Keyboard& keyboard)
{
    const bool wasSeats = wlr_seat_get_keyboard(seat) == keyboard.keyboard;
    std::erase_if(m_keyboards, [&](const auto& k) { return k.get() == &keyboard; });
    // The seat goes on with another keyboard, such as the real one after a virtual one is gone:
    // without one, programs that start later get no keymap to read their keys with.
    if (wasSeats && !m_keyboards.empty())
        wlr_seat_set_keyboard(seat, m_keyboards.front()->keyboard);
    updateCapabilities();
}

void Server::updateCapabilities()
{
    uint32_t capabilities = WL_SEAT_CAPABILITY_POINTER;
    if (!m_keyboards.empty())
        capabilities |= WL_SEAT_CAPABILITY_KEYBOARD;
    wlr_seat_set_capabilities(seat, capabilities);
}

// Keyboard --------------------------------------------------------------------------------

bool Server::handleKey(Keyboard& keyboard, uint32_t keycode, bool pressed)
{
    wlr_idle_notifier_v1_notify_activity(idleNotifier, seat);

    // Bindings follow the keys as printed on the first layout, without Shift and the like.
    const xkb_keycode_t xkbKeycode = keycode + 8;
    xkb_state* state = keyboard.keyboard->xkb_state;
    const xkb_keysym_t* syms = nullptr;
    const int count = xkb_keymap_key_get_syms_by_level(
        keyboard.keyboard->keymap, xkbKeycode, xkb_state_key_get_layout(state, xkbKeycode), 0, &syms);
    const uint32_t modifiers = wlr_keyboard_get_modifiers(keyboard.keyboard) & BindingModifiers;

    if (!pressed)
        stopMediaRepeat(keycode);

    // Locked, the keys are the lock screen's; switching to another terminal stays, and the
    // volume, brightness and media keys. At the login screen too: nothing else may be started
    // there, as the greeter's user.
    if (m_locked || greeter) {
        m_superAlone = false;
        for (int i = 0; i < count && pressed; ++i) {
            if (modifiers == (WLR_MODIFIER_CTRL | WLR_MODIFIER_ALT) && syms[i] >= XKB_KEY_F1
                && syms[i] <= XKB_KEY_F12) {
                if (session)
                    wlr_session_change_vt(session, syms[i] - XKB_KEY_F1 + 1);
                m_consumedKeys.insert(keycode);
                return true;
            }
            if (runMediaKey(syms[i])) {
                startMediaRepeat(keyboard, keycode, syms[i]);
                m_consumedKeys.insert(keycode);
                return true;
            }
        }
        return !pressed && m_consumedKeys.erase(keycode) > 0;
    }

    if (!pressed) {
        for (int i = 0; i < count; ++i) {
            if (isSuper(syms[i]) && m_superAlone)
                spawn("tde-argus --toggle");
        }
        m_superAlone = false;
        return m_consumedKeys.erase(keycode) > 0;
    }

    m_superAlone = count > 0 && isSuper(syms[0]) && (modifiers & ~WLR_MODIFIER_LOGO) == 0;
    for (int i = 0; i < count; ++i) {
        if (runBinding(*keyboard.keyboard, modifiers, syms[i], keycode)) {
            startMediaRepeat(keyboard, keycode, syms[i]);
            m_consumedKeys.insert(keycode);
            return true;
        }
    }
    return false;
}

void Server::startMediaRepeat(const Keyboard& keyboard, uint32_t keycode, xkb_keysym_t sym)
{
    switch (sym) {
    case XKB_KEY_XF86AudioLowerVolume:
    case XKB_KEY_XF86AudioRaiseVolume:
    case XKB_KEY_XF86MonBrightnessUp:
    case XKB_KEY_XF86MonBrightnessDown:
    case XKB_KEY_XF86KbdBrightnessUp:
    case XKB_KEY_XF86KbdBrightnessDown:
        break;
    default:
        return;
    }
    const auto& repeat = keyboard.keyboard->repeat_info;
    if (repeat.rate <= 0)
        return;
    m_mediaRepeatKey = keycode;
    m_mediaRepeatSym = sym;
    // No faster than ten steps a second, which takes the volume across in two.
    m_mediaRepeatInterval = std::max(1000 / repeat.rate, 100);
    if (!m_mediaRepeat)
        m_mediaRepeat = addTimer<&Server::repeatMediaKey>(eventLoop, this);
    wl_event_source_timer_update(m_mediaRepeat.get(), std::max(repeat.delay, 1));
}

void Server::stopMediaRepeat(uint32_t keycode)
{
    if (keycode != m_mediaRepeatKey)
        return;
    m_mediaRepeatKey = 0;
    if (m_mediaRepeat)
        wl_event_source_timer_update(m_mediaRepeat.get(), 0);
}

void Server::repeatMediaKey()
{
    if (!m_mediaRepeatKey)
        return;
    runMediaKey(m_mediaRepeatSym);
    wl_event_source_timer_update(m_mediaRepeat.get(), m_mediaRepeatInterval);
}

void Server::modifiersChanged(Keyboard& keyboard)
{
    // The modifier holding a window switcher open was let go: it switches. It is told from
    // here, as the key may have gone up before the switcher had the keyboard, or come as a
    // change of the modifiers alone.
    if (m_pickingWith != 0 && !(wlr_keyboard_get_modifiers(keyboard.keyboard) & m_pickingWith)) {
        callPicker(m_pickingWith, "Release", "true");
        m_pickingWith = 0;
    }

    // Num Lock pressed on one keyboard goes for all of them, and is kept for the next login.
    const uint32_t numLock = numLockMask(keyboard.keyboard);
    if (keyboard.virtualKeyboard || m_replacingKeymap || !numLock)
        return;
    if (const bool on = keyboard.keyboard->modifiers.locked & numLock; on != m_numLock) {
        turnNumLock(on);
        saveNumLockState(numLockStatePath(), on);
    }
}

bool Server::runBinding(const wlr_keyboard& keyboard, uint32_t modifiers, xkb_keysym_t sym, uint32_t keycode)
{
    constexpr uint32_t Super = WLR_MODIFIER_LOGO;
    constexpr uint32_t Alt = WLR_MODIFIER_ALT;
    constexpr uint32_t Ctrl = WLR_MODIFIER_CTRL;
    constexpr uint32_t Shift = WLR_MODIFIER_SHIFT;
    View* view = focusedView();
    const auto withView = [view](auto action) {
        if (view)
            action(*view);
        return true;
    };
    // Whether another key is down beside this one, read as bindings are, so that keyboards with
    // keymaps of their own, as virtual ones, count too.
    const auto held = [&keyboard, keycode](xkb_keysym_t wanted) {
        for (size_t i = 0; i < keyboard.num_keycodes; ++i) {
            const xkb_keycode_t key = keyboard.keycodes[i] + 8;
            const xkb_keysym_t* syms = nullptr;
            const int count = xkb_keymap_key_get_syms_by_level(
                keyboard.keymap, key, xkb_state_key_get_layout(keyboard.xkb_state, key), 0, &syms);
            if (keyboard.keycodes[i] != keycode && std::ranges::contains(syms, syms + count, wanted))
                return true;
        }
        return false;
    };

    // Switching windows, drawn by the overview: Alt+Tab, Alt and the key above Tab for the
    // windows of one application, and Super+Tab flipping through them in 3D. Shift goes
    // backwards. Once the switcher shows, the keys are its own.
    const uint32_t base = modifiers & ~Shift;
    const bool tab = sym == XKB_KEY_Tab || sym == XKB_KEY_ISO_Left_Tab;
    // The key above Tab, whatever it prints.
    const bool grave = keycode == KEY_GRAVE && base == Alt;
    if (((base == Alt || base == Super) && tab) || grave) {
        if (keyboardHeldByLayer())
            return false;
        m_pickingWith = base;
        callPicker(base, std::format("Show bb {} {}", bool(modifiers & Shift), grave),
            base == Super ? "exec tde-argus --flip" : "exec tde-argus --switch");
        return true;
    }

    if (modifiers == (Ctrl | Alt)) {
        if (sym >= XKB_KEY_F1 && sym <= XKB_KEY_F12) {
            if (session)
                wlr_session_change_vt(session, sym - XKB_KEY_F1 + 1);
            return true;
        }
        switch (sym) {
        case XKB_KEY_t:
            launch("terminal", "tde-session --terminal");
            return true;
        case XKB_KEY_Delete:
            terminate();
            return true;
        default:
            break;
        }
    }

    if (modifiers == Alt) {
        switch (sym) {
        case XKB_KEY_F4:
            return withView([](View& v) { v.close(); });
        case XKB_KEY_F10:
            return withView([](View& v) { v.setTile(v.tile == Tile::Maximized ? Tile::None : Tile::Maximized, true); });
        default:
            break;
        }
    }

    if (modifiers == Super) {
        switch (sym) {
        case XKB_KEY_q:
            return withView([](View& v) { v.close(); });
        case XKB_KEY_h:
            return withView([](View& v) { v.setMinimized(true); });
        // With two arrows held together, as Up and Left, the window takes that quarter of its
        // screen, whichever of them came first.
        case XKB_KEY_Up:
            if (held(XKB_KEY_Left) || held(XKB_KEY_Right))
                return withView([&](View& v) { v.setTile(held(XKB_KEY_Left) ? Tile::TopLeft : Tile::TopRight, true); });
            return withView([](View& v) { v.setTile(Tile::Maximized, true); });
        case XKB_KEY_Down:
            if (held(XKB_KEY_Left) || held(XKB_KEY_Right))
                return withView(
                    [&](View& v) { v.setTile(held(XKB_KEY_Left) ? Tile::BottomLeft : Tile::BottomRight, true); });
            return withView([](View& v) {
                if (v.fullscreen)
                    v.setFullscreen(false);
                else
                    v.setTile(Tile::None, true);
            });
        case XKB_KEY_Left:
            if (held(XKB_KEY_Up) || held(XKB_KEY_Down))
                return withView([&](View& v) { v.setTile(held(XKB_KEY_Up) ? Tile::TopLeft : Tile::BottomLeft, true); });
            return withView([](View& v) { v.setTile(v.tile == Tile::Right ? Tile::None : Tile::Left, true); });
        case XKB_KEY_Right:
            if (held(XKB_KEY_Up) || held(XKB_KEY_Down))
                return withView([&](View& v) { v.setTile(held(XKB_KEY_Up) ? Tile::TopRight : Tile::BottomRight, true); });
            return withView([](View& v) { v.setTile(v.tile == Tile::Left ? Tile::None : Tile::Right, true); });
        case XKB_KEY_a:
            spawn("tde-argus --applications");
            return true;
        case XKB_KEY_e:
            launch("ariadne", "ariadne");
            return true;
        case XKB_KEY_l:
            // Through the bar, which knows how the lock screen is wanted.
            callShell("io.github.zskamljic.Hermes /io/github/zskamljic/Hermes/Locking",
                "io.github.zskamljic.Hermes.Locking Lock", "exec tde-cerberus");
            return true;
        default:
            break;
        }
    }

    // Screenshots, taken by the overview: of what is picked, the screens, or the window in use.
    if (sym == XKB_KEY_Print) {
        const auto [method, option] = modifiers == Shift ? std::pair {"TakeScreen", "--screenshot-screen"}
            : modifiers == Alt                           ? std::pair {"TakeWindow", "--screenshot-window"}
                                                         : std::pair {"Show", "--screenshot"};
        callShell("io.github.zskamljic.Argus /io/github/zskamljic/Argus/Screenshot",
            std::format("io.github.zskamljic.Argus.Screenshot {}", method), std::format("exec tde-argus {}", option));
        return true;
    }

    if (runMediaKey(sym))
        return true;
    // The applications some keyboards have keys for, as the bar knows them.
    switch (sym) {
    case XKB_KEY_XF86WWW:
    case XKB_KEY_XF86HomePage:
        hermes("Open s web", "true");
        return true;
    case XKB_KEY_XF86Mail:
        hermes("Open s mail", "true");
        return true;
    case XKB_KEY_XF86AudioMedia:
    case XKB_KEY_XF86Music:
        hermes("Open s music", "true");
        return true;
    case XKB_KEY_XF86Explorer:
    case XKB_KEY_XF86MyComputer:
        hermes("Open s files", "exec ariadne");
        return true;
    case XKB_KEY_XF86Calculator:
        hermes("Open s calculator", "true");
        return true;
    case XKB_KEY_XF86Search:
        spawn("tde-argus --applications");
        return true;
    case XKB_KEY_XF86Tools:
        launch("daedalus", "tde-daedalus");
        return true;
    case XKB_KEY_XF86Sleep:
        spawn("systemctl suspend");
        return true;
    default:
        return false;
    }
}

bool Server::runMediaKey(xkb_keysym_t sym)
{
    switch (sym) {
    // The bar changes them and shows it; without it, they still change.
    case XKB_KEY_XF86AudioLowerVolume:
        hermes("LowerVolume", "wpctl set-volume @DEFAULT_AUDIO_SINK@ 5%-");
        return true;
    case XKB_KEY_XF86AudioRaiseVolume:
        hermes("RaiseVolume", "wpctl set-volume -l 1 @DEFAULT_AUDIO_SINK@ 5%+");
        return true;
    case XKB_KEY_XF86AudioMute:
        hermes("ToggleMute", "wpctl set-mute @DEFAULT_AUDIO_SINK@ toggle");
        return true;
    case XKB_KEY_XF86AudioMicMute:
        hermes("ToggleMicMute", "wpctl set-mute @DEFAULT_AUDIO_SOURCE@ toggle");
        return true;
    case XKB_KEY_XF86MonBrightnessUp:
        hermes("RaiseBrightness", "brightnessctl set +5%");
        return true;
    case XKB_KEY_XF86MonBrightnessDown:
        hermes("LowerBrightness", "brightnessctl set 5%-");
        return true;
    // Most keyboards change their light themselves; for the others, in thirds.
    case XKB_KEY_XF86KbdBrightnessUp:
        spawn("brightnessctl --device='*::kbd_backlight' set 33%+");
        return true;
    case XKB_KEY_XF86KbdBrightnessDown:
        spawn("brightnessctl --device='*::kbd_backlight' set 33%-");
        return true;
    // For the player that played last, which the bar knows.
    // Many keyboards' one key for both is either.
    case XKB_KEY_XF86AudioPlay:
    case XKB_KEY_XF86AudioPause:
        hermes("PlayPause", "playerctl play-pause");
        return true;
    case XKB_KEY_XF86AudioForward:
        hermes("Seek x 10000000", "playerctl position 10+");
        return true;
    case XKB_KEY_XF86AudioRewind:
        hermes("Seek x -10000000", "playerctl position 10-");
        return true;
    case XKB_KEY_XF86AudioNext:
        hermes("Next", "playerctl next");
        return true;
    case XKB_KEY_XF86AudioPrev:
        hermes("Previous", "playerctl previous");
        return true;
    case XKB_KEY_XF86AudioStop:
        hermes("Stop", "playerctl stop");
        return true;
    default:
        return false;
    }
}

// Pointer ---------------------------------------------------------------------------------

NodeOwner* Server::ownerAt(double x, double y, wlr_surface** surface, double* sx, double* sy) const
{
    wlr_scene_node* node = wlr_scene_node_at(&scene->tree.node, x, y, sx, sy);
    if (!node)
        return nullptr;
    // A program's surface, or else a title bar or the margin around a window.
    *surface = nullptr;
    if (node->type == WLR_SCENE_NODE_BUFFER) {
        if (wlr_scene_surface* sceneSurface = wlr_scene_surface_try_from_buffer(wlr_scene_buffer_from_node(node)))
            *surface = sceneSurface->surface;
    }
    for (wlr_scene_tree* tree = node->parent; tree; tree = tree->node.parent) {
        if (tree->node.data)
            return static_cast<NodeOwner*>(tree->node.data);
    }
    return nullptr;
}

void Server::checkHotCorner()
{
    if (greeter)
        return;
    constexpr double Reach = 1; // how near the corner counts as in it
    constexpr double Away = 8; // how far away it has to go before it can go off again
    // The top left corner of an output with no other one to its left or above, where the
    // pointer stops: one between two outputs would be crossed rather than pushed into.
    double distance = std::numeric_limits<double>::infinity();
    for (const auto& output : outputs) {
        wlr_box box {};
        wlr_output_layout_get_box(outputLayout, output->output, &box);
        if (wlr_box_empty(&box) || wlr_output_layout_contains_point(outputLayout, nullptr, box.x - 1, box.y)
            || wlr_output_layout_contains_point(outputLayout, nullptr, box.x, box.y - 1))
            continue;
        distance = std::min(distance, std::max(cursor->x - box.x, cursor->y - box.y));
    }
    if (distance > Away)
        m_hotCornerArmed = true;
    if (distance > Reach || !m_hotCornerArmed)
        return;
    m_hotCornerArmed = false;
    // Not while something is dragged or held, nor over a window covering the screen, as a game.
    const View* focused = focusedView();
    if (seat->drag || seat->pointer_state.button_count > 0 || (focused && focused->fullscreen))
        return;
    // The overview closes again, as with Super; the desktop waits while it, or another layer
    // surface, holds the keyboard.
    if (m_settings.hotCorner == HotCorner::Off || (m_settings.hotCorner == HotCorner::Desktop && m_layerFocus))
        return;
    m_hotCornerPushed = std::chrono::steady_clock::now();
    runHotCorner();
}

void Server::hotCornerClicked()
{
    // Pushed into the corner, the pointer is on the button there, which is often clicked
    // right after: that is part of the same push.
    if (std::chrono::steady_clock::now() - m_hotCornerPushed < std::chrono::seconds(1))
        return;
    runHotCorner();
}

void Server::runHotCorner()
{
    switch (m_settings.hotCorner) {
    case HotCorner::Overview:
        spawn("tde-argus --toggle");
        break;
    case HotCorner::Desktop:
        toggleDesktop();
        break;
    case HotCorner::Off:
        break;
    }
}

void Server::pointerMotion(
    wlr_input_device* device, uint32_t timeMsec, double dx, double dy, double unaccelDx, double unaccelDy)
{
    wlr_relative_pointer_manager_v1_send_relative_motion(
        m_relativePointers, seat, uint64_t(timeMsec) * 1000, dx, dy, unaccelDx, unaccelDy);
    if (m_constraint && m_cursorMode == CursorMode::Passthrough
        && seat->pointer_state.focused_surface == m_constraint->surface) {
        // Locked, the pointer stays where it is; the program only learns how it would have moved.
        if (m_constraint->type == WLR_POINTER_CONSTRAINT_V1_LOCKED) {
            wlr_idle_notifier_v1_notify_activity(idleNotifier, seat);
            return;
        }
        // Confined, it goes as far as the edge of the part it is kept in.
        const double sx = seat->pointer_state.sx;
        const double sy = seat->pointer_state.sy;
        double x = 0;
        double y = 0;
        if (wlr_region_confine(&m_constraint->region, sx, sy, sx + dx, sy + dy, &x, &y)) {
            dx = x - sx;
            dy = y - sy;
        }
    }
    wlr_cursor_move(cursor, device, dx, dy);
    cursorMotion(timeMsec);
}

void Server::updateConstraint()
{
    wlr_surface* surface = seat->pointer_state.focused_surface;
    setConstraint(surface && surface == seat->keyboard_state.focused_surface
            ? wlr_pointer_constraints_v1_constraint_for_surface(m_pointerConstraints, surface, seat)
            : nullptr);
}

void Server::setConstraint(wlr_pointer_constraint_v1* constraint)
{
    if (constraint == m_constraint)
        return;
    // Letting go of a constraint that lasts once ends it, which is not to be heard of here.
    m_constraintDestroy.disconnect();
    if (wlr_pointer_constraint_v1* old = std::exchange(m_constraint, constraint))
        wlr_pointer_constraint_v1_send_deactivated(old);
    if (!constraint)
        return;
    wlr_pointer_constraint_v1_send_activated(constraint);
    m_constraintDestroy.connect(constraint->events.destroy, [this] {
        // The program let go: the pointer shows up where it says it would be by now.
        wlr_pointer_constraint_v1* ended = std::exchange(m_constraint, nullptr);
        m_constraintDestroy.disconnect();
        if (ended->type != WLR_POINTER_CONSTRAINT_V1_LOCKED || !ended->current.cursor_hint.enabled
            || seat->pointer_state.focused_surface != ended->surface)
            return;
        const double x = cursor->x - seat->pointer_state.sx + ended->current.cursor_hint.x;
        const double y = cursor->y - seat->pointer_state.sy + ended->current.cursor_hint.y;
        wlr_cursor_warp(cursor, nullptr, x, y);
        wlr_seat_pointer_warp(seat, ended->current.cursor_hint.x, ended->current.cursor_hint.y);
    });
}

void Server::cursorMotion(uint32_t timeMsec)
{
    wlr_idle_notifier_v1_notify_activity(idleNotifier, seat);
    if (m_dragIcon)
        wlr_scene_node_set_position(&m_dragIcon->node, int(cursor->x), int(cursor->y));

    if (m_cursorMode == CursorMode::Move) {
        updateMove();
        return;
    }
    if (m_cursorMode == CursorMode::Resize) {
        updateResize();
        return;
    }
    // Locked: the pointer is for the lock screen alone.
    if (m_locked) {
        wlr_surface* surface = nullptr;
        double sx = 0;
        double sy = 0;
        ownerAt(cursor->x, cursor->y, &surface, &sx, &sy);
        if (m_lock && m_lock->owns(surface)) {
            wlr_seat_pointer_notify_enter(seat, surface, sx, sy);
            wlr_seat_pointer_notify_motion(seat, timeMsec, sx, sy);
        } else {
            wlr_cursor_set_xcursor(cursor, xcursor, "default");
            wlr_seat_pointer_clear_focus(seat);
        }
        return;
    }
    checkHotCorner();
    // A title held down and dragged: the window follows from now on.
    if (m_titlePress && std::hypot(cursor->x - m_titlePressX, cursor->y - m_titlePressY) > 4) {
        View* view = std::exchange(m_titlePress, nullptr);
        beginMove(*view);
        return;
    }

    // Held down on a surface, the pointer stays with it; dragging and dropping something
    // between windows goes to whatever is under it instead.
    if (m_pressedSurface && !seat->drag && seat->pointer_state.button_count > 0
        && seat->pointer_state.focused_surface == m_pressedSurface) {
        wlr_seat_pointer_notify_motion(seat, timeMsec, cursor->x - m_pressedX, cursor->y - m_pressedY);
        return;
    }
    m_pressedSurface = nullptr;

    wlr_surface* surface = nullptr;
    double sx = 0;
    double sy = 0;
    NodeOwner* owner = ownerAt(cursor->x, cursor->y, &surface, &sx, &sy);
    View* decorated = nullptr;
    Decoration::Part part = Decoration::Part::None;
    uint32_t edges = WLR_EDGE_NONE;
    if (!surface && owner && owner->kind == NodeOwner::Kind::View) {
        auto* view = static_cast<View*>(owner);
        if (view->decoration()) {
            decorated = view;
            part = view->decoration()->partAt(cursor->x, cursor->y, &edges);
        }
    }
    setDecorationHover(decorated, part);

    if (surface) {
        wlr_seat_pointer_notify_enter(seat, surface, sx, sy);
        wlr_seat_pointer_notify_motion(seat, timeMsec, sx, sy);
    } else {
        wlr_cursor_set_xcursor(cursor, xcursor,
            part == Decoration::Part::Edge ? wlr_xcursor_get_resize_name(static_cast<wlr_edges>(edges)) : "default");
        wlr_seat_pointer_clear_focus(seat);
    }
}

void Server::setDecorationHover(View* view, Decoration::Part part)
{
    if (m_decorationHover && m_decorationHover != view && m_decorationHover->decoration())
        m_decorationHover->decoration()->setHovered(Decoration::Part::None);
    m_decorationHover = view;
    if (view)
        view->decoration()->setHovered(part);
}

// A press on a title bar or around a window; true when it was one.
bool Server::decorationButton(View& view, wlr_pointer_button_event* event)
{
    uint32_t edges = WLR_EDGE_NONE;
    const Decoration::Part part = view.decoration()->partAt(cursor->x, cursor->y, &edges);
    if (event->button != BTN_LEFT)
        return part != Decoration::Part::None;
    switch (part) {
    case Decoration::Part::None:
        return false;
    case Decoration::Part::Edge:
        beginResize(view, edges);
        return true;
    case Decoration::Part::Title:
        // Twice in a row maximizes or restores; held and dragged moves.
        if (m_titleClickView == &view && event->time_msec - m_titleClickTime < 400) {
            m_titleClickView = nullptr;
            view.setTile(view.tile == Tile::Maximized ? Tile::None : Tile::Maximized, true);
            return true;
        }
        m_titleClickView = &view;
        m_titleClickTime = event->time_msec;
        m_titlePress = &view;
        m_titlePressX = cursor->x;
        m_titlePressY = cursor->y;
        return true;
    case Decoration::Part::Minimize:
    case Decoration::Part::Maximize:
    case Decoration::Part::Close:
        m_decorationPress = &view;
        view.decoration()->setPressed(part);
        return true;
    }
    return false;
}

// The button of a title bar does its thing when let go over it.
void Server::decorationReleased(View& view)
{
    Decoration* decoration = view.decoration();
    if (!decoration)
        return;
    const Decoration::Part pressed = decoration->pressed();
    decoration->setPressed(Decoration::Part::None);
    uint32_t edges = WLR_EDGE_NONE;
    if (decoration->partAt(cursor->x, cursor->y, &edges) != pressed)
        return;
    switch (pressed) {
    case Decoration::Part::Close:
        view.close();
        break;
    case Decoration::Part::Maximize:
        view.setTile(view.tile == Tile::Maximized ? Tile::None : Tile::Maximized, true);
        break;
    case Decoration::Part::Minimize:
        view.setMinimized(true);
        break;
    default:
        break;
    }
}

void Server::cursorButton(wlr_pointer_button_event* event)
{
    wlr_idle_notifier_v1_notify_activity(idleNotifier, seat);
    static bool s_swallowRelease = false;
    if (m_locked) {
        // Only the lock screen can have the pointer now.
        wlr_seat_pointer_notify_button(seat, event->time_msec, event->button, event->state);
        return;
    }

    if (event->state == WL_POINTER_BUTTON_STATE_RELEASED) {
        m_titlePress = nullptr;
        if (View* view = std::exchange(m_decorationPress, nullptr))
            decorationReleased(*view);
        if (m_cursorMode != CursorMode::Passthrough)
            finishGrab();
        if (s_swallowRelease) {
            s_swallowRelease = false;
            return;
        }
        wlr_seat_pointer_notify_button(seat, event->time_msec, event->button, event->state);
        // Let go of, the surface under the pointer has it again.
        if (seat->pointer_state.button_count == 0 && m_pressedSurface) {
            m_pressedSurface = nullptr;
            cursorMotion(event->time_msec);
        }
        return;
    }

    m_superAlone = false;
    wlr_surface* surface = nullptr;
    double sx = 0;
    double sy = 0;
    NodeOwner* owner = ownerAt(cursor->x, cursor->y, &surface, &sx, &sy);
    if (owner && owner->kind == NodeOwner::Kind::View) {
        auto* view = static_cast<View*>(owner);
        focus(view);
        // Super and a drag moves the window from anywhere in it, as in GNOME.
        wlr_keyboard* keyboard = wlr_seat_get_keyboard(seat);
        if (keyboard && (wlr_keyboard_get_modifiers(keyboard) & WLR_MODIFIER_LOGO) && event->button == BTN_LEFT) {
            beginMove(*view);
            s_swallowRelease = true;
            return;
        }
        if (!surface && view->decoration() && decorationButton(*view, event)) {
            s_swallowRelease = true;
            return;
        }
    } else if (owner && owner->kind == NodeOwner::Kind::Unmanaged) {
        // Back to a game after switching away.
        static_cast<Unmanaged*>(owner)->focus();
    } else if (owner && owner->kind == NodeOwner::Kind::Layer) {
        auto* layer = static_cast<LayerSurface*>(owner);
        if (layer->surface->current.keyboard_interactive == ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND)
            focusSurface(layer->surface->surface);
    }
    wlr_seat_pointer_notify_button(seat, event->time_msec, event->button, event->state);
    // The surface pressed keeps the pointer until it is let go, wherever it goes meanwhile, as
    // when selecting text past a window's edge or dragging something to another screen.
    if (wlr_surface* pressed = seat->pointer_state.focused_surface; pressed && !m_pressedSurface) {
        m_pressedSurface = pressed;
        m_pressedX = cursor->x - seat->pointer_state.sx;
        m_pressedY = cursor->y - seat->pointer_state.sy;
    }
}

void Server::beginMove(View& view)
{
    if (view.fullscreen || m_cursorMode != CursorMode::Passthrough)
        return;
    view.handled = true;
    if (view.isTiled()) {
        // Leaving a tile restores the size the window had, under the same spot of the pointer.
        const wlr_box tiled = view.geometry();
        const double ratio = tiled.width > 0 ? (cursor->x - tiled.x) / tiled.width : 0.5;
        const wlr_box restore = view.restore;
        view.setTile(Tile::None);
        view.setGeometry({int(cursor->x - ratio * restore.width), tiled.y, restore.width, restore.height});
    }
    const wlr_box geometry = view.geometry();
    m_grabbed = &view;
    m_cursorMode = CursorMode::Move;
    m_grabX = cursor->x - geometry.x;
    m_grabY = cursor->y - geometry.y;
    m_snapTarget = Tile::None;
    wlr_cursor_set_xcursor(cursor, xcursor, "grabbing");
}

void Server::beginResize(View& view, uint32_t edges)
{
    if (view.fullscreen || view.isTiled() || m_cursorMode != CursorMode::Passthrough)
        return;
    view.handled = true;
    const wlr_box geometry = view.geometry();
    m_grabbed = &view;
    m_cursorMode = CursorMode::Resize;
    m_resizeEdges = edges;
    m_grabBox = geometry;
    const double edgeX = geometry.x + ((edges & WLR_EDGE_RIGHT) ? geometry.width : 0);
    const double edgeY = geometry.y + ((edges & WLR_EDGE_BOTTOM) ? geometry.height : 0);
    m_grabX = cursor->x - edgeX;
    m_grabY = cursor->y - edgeY;
    m_resizeWanted.reset();
    m_resizeLast.reset();
    view.setResizing(true);
    wlr_cursor_set_xcursor(cursor, xcursor, wlr_xcursor_get_resize_name(static_cast<wlr_edges>(edges)));
}

void Server::viewCommitted(View& view)
{
    if (&view != m_grabbed || m_cursorMode != CursorMode::Resize || !m_resizeWanted || view.sizePending())
        return;
    view.setGeometry(*m_resizeWanted);
    m_resizeWanted.reset();
}

void Server::updateMove()
{
    m_grabbed->moveTo(int(cursor->x - m_grabX), int(cursor->y - m_grabY));

    // Near the top of the screen the window will fill it, near a side it will fill that half,
    // and against any edge close to a corner, the quarter there. The corners reach an eighth of
    // the screen along its edges, enough to be found without aiming.
    const Output* output = outputAt(cursor->x, cursor->y);
    if (!output)
        return;
    const wlr_box full = output->box();
    const bool atLeft = cursor->x <= full.x + SnapEdge;
    const bool atRight = cursor->x >= full.x + full.width - 1 - SnapEdge;
    const bool atTop = cursor->y <= full.y + SnapEdge;
    const bool atBottom = cursor->y >= full.y + full.height - 1 - SnapEdge;
    const bool nearLeft = cursor->x <= full.x + full.width / 8.0;
    const bool nearRight = cursor->x >= full.x + full.width - full.width / 8.0;
    const bool nearTop = cursor->y <= full.y + full.height / 8.0;
    const bool nearBottom = cursor->y >= full.y + full.height - full.height / 8.0;
    Tile target = Tile::None;
    if ((atLeft && nearTop) || (atTop && nearLeft))
        target = Tile::TopLeft;
    else if ((atRight && nearTop) || (atTop && nearRight))
        target = Tile::TopRight;
    else if ((atLeft && nearBottom) || (atBottom && nearLeft))
        target = Tile::BottomLeft;
    else if ((atRight && nearBottom) || (atBottom && nearRight))
        target = Tile::BottomRight;
    else if (atTop)
        target = Tile::Maximized;
    else if (atLeft)
        target = Tile::Left;
    else if (atRight)
        target = Tile::Right;
    if (target != m_snapTarget) {
        m_snapTarget = target;
        showSnapPreview(target, usableArea(cursor->x, cursor->y));
    }
}

void Server::updateResize()
{
    const double edgeX = cursor->x - m_grabX;
    const double edgeY = cursor->y - m_grabY;
    int left = m_grabBox.x;
    int right = m_grabBox.x + m_grabBox.width;
    int top = m_grabBox.y;
    int bottom = m_grabBox.y + m_grabBox.height;
    const int minWidth = m_grabbed->minimumWidth();
    const int minHeight = m_grabbed->minimumHeight() + m_grabbed->decorationHeight();

    if (m_resizeEdges & WLR_EDGE_TOP)
        top = std::min(int(edgeY), bottom - minHeight);
    else if (m_resizeEdges & WLR_EDGE_BOTTOM)
        bottom = std::max(int(edgeY), top + minHeight);
    if (m_resizeEdges & WLR_EDGE_LEFT)
        left = std::min(int(edgeX), right - minWidth);
    else if (m_resizeEdges & WLR_EDGE_RIGHT)
        right = std::max(int(edgeX), left + minWidth);

    // One size at a time, each once the window took up the last, as it would otherwise only
    // fall behind, showing stretched pictures meanwhile.
    const wlr_box wanted {left, top, right - left, bottom - top};
    m_resizeLast = wanted;
    if (m_grabbed->sizePending()) {
        m_resizeWanted = wanted;
        return;
    }
    m_resizeWanted.reset();
    m_grabbed->setGeometry(wanted);
}

void Server::finishGrab()
{
    if (m_cursorMode == CursorMode::Move && m_grabbed && m_snapTarget != Tile::None)
        m_grabbed->setTile(m_snapTarget, true, usableArea(cursor->x, cursor->y));
    else if (m_grabbed && m_grabbed->mapped && m_cursorMode == CursorMode::Move)
        rememberPlace(*m_grabbed);
    if (m_cursorMode == CursorMode::Resize && m_grabbed && m_grabbed->mapped) {
        // Where it was let go, whether or not the window kept up.
        if (m_resizeWanted)
            m_grabbed->setGeometry(*m_resizeWanted);
        m_grabbed->setResizing(false);
        // Where the pointer let go: the window may not have taken that size up yet.
        rememberPlace(*m_grabbed, m_resizeLast);
    }
    m_resizeWanted.reset();
    showSnapPreview(Tile::None, {});
    m_snapTarget = Tile::None;
    m_cursorMode = CursorMode::Passthrough;
    m_grabbed = nullptr;
    wlr_cursor_set_xcursor(cursor, xcursor, "default");
}

void Server::showSnapPreview(Tile tile, const wlr_box& area)
{
    if (tile == Tile::None) {
        if (m_snapPreview)
            wlr_scene_node_set_enabled(&m_snapPreview->node, false);
        m_snapPreviewTimer.reset();
        return;
    }
    const wlr_box box = tileBox(tile, area);
    // The accent colour of the theme, see through; colours are premultiplied.
    constexpr float alpha = 0.3f;
    const float color[4] = {0x52 / 255.0f * alpha, 0x94 / 255.0f * alpha, 0xe2 / 255.0f * alpha, alpha};
    if (!m_snapPreview)
        m_snapPreview = wlr_scene_rect_create(layers.feedback, box.width, box.height, color);
    wlr_scene_rect_set_color(m_snapPreview, color);
    wlr_scene_node_set_enabled(&m_snapPreview->node, true);

    // It grows out of the window being dragged.
    m_snapPreviewFrom = m_grabbed ? m_grabbed->geometry() : box;
    m_snapPreviewTo = box;
    m_snapPreviewStart = monotonicMs();
    if (!m_snapPreviewTimer)
        m_snapPreviewTimer = addTimer<&Server::stepSnapPreview>(eventLoop, this);
    stepSnapPreview();
}

void Server::stepSnapPreview()
{
    const double t = progress(monotonicMs() - m_snapPreviewStart, windowAnimationTime);
    const auto at = [t](int from, int to) { return int(std::lround(between(from, to, t))); };
    wlr_scene_rect_set_size(m_snapPreview, std::max(1, at(m_snapPreviewFrom.width, m_snapPreviewTo.width)),
        std::max(1, at(m_snapPreviewFrom.height, m_snapPreviewTo.height)));
    wlr_scene_node_set_position(
        &m_snapPreview->node, at(m_snapPreviewFrom.x, m_snapPreviewTo.x), at(m_snapPreviewFrom.y, m_snapPreviewTo.y));
    if (t < 1)
        wl_event_source_timer_update(m_snapPreviewTimer.get(), FrameInterval);
    else
        m_snapPreviewTimer.reset();
}

} // namespace atlas
