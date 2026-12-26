// Hyprland plugin, built and loaded by ./headless. It does four things:
// - `hyprctl headless-key <address> <key> [MOD...]` presses a key in one window without moving keyboard focus.
//   Hyprland's own send_shortcut takes focus from the active window for each key, which closes its menus.
// - Windows that a hidden app opens later (file dialogs, popups) are put out of sight before they are ever drawn or
//   focused. `hyprctl headless-acted <address>` tells it that an agent is about to press something in a window.
// - `hyprctl headless-click <address> <x> <y> [right]` clicks a place in a hidden window with a real pointer click, which
//   web pages demand before they open a file picker. The owner's cursor does not move. Browsers also want the window to
//   be active for that, so its app is told that it is, for a moment.
// - Hidden windows keep their full size however many there are, instead of being tiled smaller and smaller.
#include <any>
#include <chrono>
#include <format>
#include <fstream>
#include <iterator>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>
#include <linux/input-event-codes.h>
#include <sys/stat.h>
#include <wayland-server-protocol.h>

#include <hyprland/src/protocols/core/Compositor.hpp>
#define private public // for the wl_resource and current surface of keyboards and pointers, and the grab of a popup
#include <hyprland/src/managers/SeatManager.hpp>
#include <hyprland/src/protocols/XDGShell.hpp>
#include <hyprland/src/protocols/core/Seat.hpp>
#undef private

#include <hyprland/src/config/shared/actions/ConfigActions.hpp>
#include <hyprland/src/desktop/state/FocusState.hpp>
#include <hyprland/src/desktop/state/ViewHitTester.hpp>
#include <hyprland/src/desktop/state/ViewState.hpp>
#include <hyprland/src/desktop/state/WindowState.hpp>
#include <hyprland/src/desktop/view/Popup.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/event/EventBus.hpp>
#include <hyprland/src/ipc/s1/S1.hpp>
#include <hyprland/src/keybinds/Resolver.hpp>
#include <hyprland/src/managers/eventLoop/EventLoopManager.hpp>
#include <hyprland/src/managers/eventLoop/EventLoopTimer.hpp>
#include <hyprland/src/managers/input/InputManager.hpp>
#include <hyprland/src/plugins/PluginAPI.hpp>
#include <hyprland/src/state/workspace/Resolver.hpp>
#include <hyprland/src/state/workspace/State.hpp>

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

static struct {
    pid_t             pid = 0;
    Clock::time_point at;
} agent; // the hidden window an agent pressed something in last

static Clock::time_point                owner; // when the owner last did something that can open a window
static Clock::time_point                typed; // when the owner last pressed any key
static std::vector<CHyprSignalListener> listeners;

static bool hidden(const PHLWINDOW& w) {
    return w && w->m_workspace && w->m_workspace->addressableName() == "special:headless";
}

static void acted(const PHLWINDOW& w) {
    if (hidden(w))
        agent = {w->backend().pid(), Clock::now()};
}

// An app that ./headless started, or that such an app started or restarted as.
static bool startedHidden(pid_t pid) {
    struct stat st = {};
    const auto  proc = std::format("/proc/{}", pid);
    if (stat(proc.c_str(), &st) != 0 || time(nullptr) - st.st_ctime > 30)
        return false;
    std::ifstream     in(proc + "/environ", std::ios::binary);
    const std::string env = std::string(1, 0) + std::string(std::istreambuf_iterator<char>(in), {}) + std::string(1, 0);
    return env.contains(std::string("\0HEADLESS=1\0", 12));
}

// Does this new window belong to a hidden app, rather than to the owner?
static bool belongsHidden(const PHLWINDOW& w) {
    // A dialog says whose it is, even one that a system service shows for the app. Nothing else counts then.
    if (const auto parent = w->backend().parent())
        return hidden(parent);

    const auto since   = Clock::now() - agent.at;
    const bool byAgent = agent.pid && (since < 1s || (since < 15s && owner < agent.at));
    const auto pid     = w->backend().pid();
    const auto name    = w->metadata().appID();
    if (name.starts_with("xdg-desktop-portal") || name == "org.gnome.Nautilus") // these open windows for other apps
        return byAgent;

    bool out = false, seen = false;
    for (const auto& o : Desktop::windowState()->windows())
        if (o && o != w && o->mapped() && o->backend().pid() == pid)
            (hidden(o) ? out : seen) = true;
    if (out && seen) // the owner uses this app too
        return byAgent && agent.pid == pid;
    if (out) // unless the owner just launched it, not knowing it already runs out of sight
        return byAgent || Clock::now() - owner > 10s;
    return !seen && startedHidden(pid);
}

static void onOpen(const PHLWINDOW& w) {
    if (!w || hidden(w) || !belongsHidden(w))
        return;
    const auto target = State::Workspace::resolver()->getWorkspaceTargetFromString("special:headless");
    auto       place  = State::Workspace::state()->find(target);
    if (!place)
        place = State::Workspace::state()->create(target, w->m_monitor.lock(), false);
    if (!place)
        return;
    // What Hyprland itself does for a "workspace = special:headless silent" rule, just before this event
    w->m_workspace = place;
    w->m_monitor   = place->m_monitor;
    w->m_state |= Desktop::View::WINDOW_STATE_NO_INITIAL_FOCUS;
    w->syncInitialWorkspaceToken(place);
}

// Monocle gives every window the whole workspace. A rule set at run time is gone after every config reload, and loading a plugin reloads the config.
static void onReload() {
    HyprlandAPI::invokeHyprctlCommand("eval", R"(hl.workspace_rule({ workspace = "special:headless", layout = "monocle" }))");
}

// While a clicked window counts as active in its app. If the owner is using another window of that app, this is their
// keyboard, so it goes back before anything they press is delivered.
static struct {
    std::vector<std::pair<WP<CWLKeyboardResource>, WP<CWLSurfaceResource>>> keyboards; // and the owner's window on each
    WP<CWLSurfaceResource>                                                  to;
    SP<CEventLoopTimer>                                                     timer;
} lent;

static void takeBack() {
    if (lent.timer)
        g_pEventLoopManager->removeTimer(lent.timer);
    lent.timer.reset();
    const auto keyboards = std::exchange(lent.keyboards, {});
    for (const auto& [weak, before] : keyboards) {
        const auto k = weak.lock();
        if (!k || !k->good() || k->m_currentSurface != before)
            continue; // Hyprland moved the focus meanwhile, which has told the app already
        const auto r      = k->m_resource->resource();
        const auto serial = [&] { return g_pSeatManager->nextSerial(k->m_owner.lock()); };
        if (const auto to = lent.to.lock(); to && to->getResource()->resource())
            wl_keyboard_send_leave(r, serial(), to->getResource()->resource());
        if (const auto back = before.lock(); back && back->getResource()->resource()) {
            wl_array keys;
            wl_array_init(&keys);
            for (const auto held : g_pInputManager->getKeysFromAllKBs())
                if (const auto p = (uint32_t*)wl_array_add(&keys, sizeof(uint32_t)))
                    *p = held;
            wl_keyboard_send_enter(r, serial(), back->getResource()->resource(), &keys);
            if (const auto keyboard = g_pSeatManager->m_keyboard.lock()) {
                const auto& m = keyboard->m_modifiersState;
                wl_keyboard_send_modifiers(r, serial(), m.depressed, m.latched, m.locked, m.group);
            }
            wl_array_release(&keys);
        }
    }
}

static void lend(const SP<CWLSurfaceResource>& to) {
    lent.to     = to;
    bool shared = false;
    for (const auto& k : PROTO::seat->m_keyboards) {
        if (!k || !k->good() || !k->m_owner || k->m_owner->client() != to->client())
            continue;
        const auto r      = k->m_resource->resource();
        const auto serial = [&] { return g_pSeatManager->nextSerial(k->m_owner.lock()); };
        if (const auto now = k->m_currentSurface.lock(); now && now->getResource()->resource()) {
            shared = true;
            wl_keyboard_send_leave(r, serial(), now->getResource()->resource());
        }
        wl_array none;
        wl_array_init(&none);
        wl_keyboard_send_enter(r, serial(), to->getResource()->resource(), &none);
        wl_keyboard_send_modifiers(r, serial(), 0, 0, 0, 0);
        lent.keyboards.emplace_back(k, k->m_currentSurface);
    }
    lent.timer = makeShared<CEventLoopTimer>(shared ? 300ms : 1000ms, [](SP<CEventLoopTimer>, void*) { takeBack(); }, nullptr);
    g_pEventLoopManager->addTimer(lent.timer);
}

static std::string press(const std::string& request) {
    std::istringstream in(request);
    std::string        command, address, key, mod, mods;
    in >> command >> address >> key;
    while (in >> mod)
        mods += mod + " ";

    const auto window = Desktop::viewState()->query().selector("address:" + address).runWindow();
    if (!window || !window->wlSurface() || !window->wlSurface()->resource())
        return "no such window";
    takeBack();
    acted(window);
    const auto keyboard = g_pSeatManager->m_keyboard.lock();
    const auto code     = Keybinds::resolver()->resolveKeycode(key);
    if (!keyboard || !code || *code < 8 || *code >= 272)
        return "no such key";

    const auto                           mask    = Keybinds::modMaskFromString(mods);
    const auto                           surface = window->wlSurface()->resource();
    std::vector<SP<CWLKeyboardResource>> keyboards;
    bool                                 focused = false;
    for (const auto& k : PROTO::seat->m_keyboards) {
        if (!k || !k->good() || !k->m_owner || k->m_owner->client() != surface->client())
            continue;
        keyboards.push_back(k);
        focused |= !!k->m_currentSurface;
    }

    // An app has one keyboard for all its windows. If it is in use, focus has to move for real: without the "leave",
    // Firefox sends the owner's next keys to the wrong window. Losing focus closes menus, so wait for those.
    if (focused || window->backend().isX11()) {
        if (const auto active = Desktop::focusState()->window(); active && active->popupMappedTreeSize() > 0)
            return "menu open";
        const auto result = Config::Actions::pass(mask, *code, window);
        return result ? "ok" : "hyprland refused";
    }

    const auto target    = surface->getResource()->resource();
    const auto depressed = g_pInputManager->hyprlandModsToXkb(keyboard, mask);
    const auto time      = (uint32_t)Time::millis(Time::steadyNow());
    for (const auto& k : keyboards) {
        const auto r      = k->m_resource->resource();
        const auto serial = [&] { return g_pSeatManager->nextSerial(k->m_owner.lock()); };
        wl_array   none;
        wl_array_init(&none);
        wl_keyboard_send_enter(r, serial(), target, &none);
        wl_keyboard_send_modifiers(r, serial(), depressed, 0, 0, 0);
        wl_keyboard_send_key(r, serial(), time, *code - 8, WL_KEYBOARD_KEY_STATE_PRESSED);
        wl_keyboard_send_key(r, serial(), time, *code - 8, WL_KEYBOARD_KEY_STATE_RELEASED);
        wl_keyboard_send_modifiers(r, serial(), 0, 0, 0, 0);
        wl_keyboard_send_leave(r, serial(), target);
    }
    return keyboards.empty() ? "window takes no keys" : "ok";
}

static bool ownerMenuOpen() {
    const auto active = Desktop::focusState()->window();
    return active && !hidden(active) && active->popupMappedTreeSize() > 0;
}

static std::string click(const std::string& request) {
    std::istringstream in(request);
    std::string        command, address, side;
    Vector2D           at, local;
    in >> command >> address >> at.x >> at.y >> side;

    const auto window = Desktop::viewState()->query().selector("address:" + address).runWindow();
    if (!in.eof() || !window || !window->wlSurface() || !window->wlSurface()->resource())
        return "no such window";
    if (!hidden(window))
        return "not hidden";
    if (window->backend().isX11())
        return "x11 window";
    const auto surface =
        Desktop::viewState()->hitTest().windowSurfaceAt(window->position(Desktop::View::IGeometric::GEOMETRIC_GOAL) + at, window, local); // menus too
    if (!surface)
        return "nothing there";

    std::vector<SP<CWLPointerResource>> pointers;
    bool                                shared = false;
    for (const auto& p : PROTO::seat->m_pointers) {
        if (!p || !p->good() || !p->m_owner || p->m_owner->client() != surface->client())
            continue;
        pointers.push_back(p);
        shared |= !!p->m_currentSurface;
    }
    // The app has one pointer and one keyboard for all its windows. If the owner is using them, wait for a quiet moment.
    takeBack();
    const auto active = Desktop::focusState()->surface();
    shared |= active && active->client() == surface->client();
    if (shared && ownerMenuOpen())
        return "menu open";
    if (shared && (g_pInputManager->hasHeldButtons() || !g_pInputManager->getKeysFromAllKBs().empty() || Clock::now() - typed < 1s))
        return "owner busy";

    acted(window);
    const auto target = surface->getResource()->resource();
    const auto button = side == "right" ? BTN_RIGHT : BTN_LEFT;
    const auto time   = (uint32_t)Time::millis(Time::steadyNow());
    lend(window->wlSurface()->resource());
    const auto x = wl_fixed_from_double(local.x), y = wl_fixed_from_double(local.y);
    for (const auto& p : pointers) {
        const auto r      = p->m_resource->resource();
        const auto serial = [&](bool enter = false) { return g_pSeatManager->nextSerial(p->m_owner.lock(), enter); };
        const auto frame  = [&] {
            if (wl_resource_get_version(r) >= WL_POINTER_FRAME_SINCE_VERSION)
                wl_pointer_send_frame(r);
        };
        const auto owners = p->m_currentSurface.lock();
        const auto back   = owners ? owners->getResource()->resource() : nullptr;
        if (back) {
            wl_pointer_send_leave(r, serial(), back);
            frame();
        }
        wl_pointer_send_enter(r, serial(true), target, x, y);
        frame();
        wl_pointer_send_motion(r, time, x, y);
        frame();
        wl_pointer_send_button(r, serial(), time, button, WL_POINTER_BUTTON_STATE_PRESSED);
        frame();
        wl_pointer_send_button(r, serial(), time + 1, button, WL_POINTER_BUTTON_STATE_RELEASED);
        frame();
        wl_pointer_send_leave(r, serial(), target);
        frame();
        if (back) {
            const auto was = g_pSeatManager->m_lastLocalCoords;
            wl_pointer_send_enter(r, serial(true), back, wl_fixed_from_double(was.x), wl_fixed_from_double(was.y));
            frame();
        }
    }
    return pointers.empty() ? "window takes no clicks" : "ok";
}

// A menu asks for all keyboard and pointer input while it is open. In a hidden window that would take them from the owner.
static void noGrab(const PHLVIEW& view) {
    const auto popup = Desktop::View::CPopup::fromView(view);
    if (!popup || !hidden(popup->windowOwner()) || !popup->wlSurface())
        return;
    for (const auto& p : PROTO::xdgShell->m_popups)
        if (p && p->m_surface && p->m_surface->m_surface == popup->wlSurface()->resource())
            p->m_resource->setGrab([](CXdgPopup*, wl_resource*, uint32_t) {});
}

APICALL EXPORT std::string PLUGIN_API_VERSION() {
    return HYPRLAND_API_VERSION;
}

APICALL EXPORT PLUGIN_DESCRIPTION_INFO PLUGIN_INIT(HANDLE handle) {
    if (std::string(__hyprland_api_get_hash()) != __hyprland_api_get_client_hash())
        throw std::runtime_error("built for another Hyprland version");
    using namespace IPC::Socket1;
    HyprlandAPI::registerHyprCtlCommand(handle, {.name    = "headless-key",
                                                 .match   = COMMAND_MATCH_PREFIX,
                                                 .handler = [](const SRequest& r) { return SResponse{press(r.command)}; }});
    HyprlandAPI::registerHyprCtlCommand(handle, {.name    = "headless-click",
                                                 .match   = COMMAND_MATCH_PREFIX,
                                                 .handler = [](const SRequest& r) { return SResponse{click(r.command)}; }});
    HyprlandAPI::registerHyprCtlCommand(
        handle, {.name = "headless-acted", .match = COMMAND_MATCH_PREFIX, .handler = [](const SRequest& r) {
                     acted(Desktop::viewState()->query().selector("address:" + r.command.substr(r.command.rfind(' ') + 1)).runWindow());
                     return SResponse{"ok"};
                 }});

    auto& on = Event::bus()->m_events;
    listeners.push_back(on.config.reloaded.listen([] { g_pEventLoopManager->doLater(onReload); }));
    listeners.push_back(on.view.create.listen([](PHLVIEW v) { noGrab(v); }));
    listeners.push_back(on.window.openEarly.listen([](PHLWINDOW w) { onOpen(w); }));
    listeners.push_back(on.input.mouse.button.listen([](IPointer::SButtonEvent, Event::SCallbackInfo&) {
        takeBack();
        owner = Clock::now();
    }));
    listeners.push_back(on.input.keyboard.key.listen([](IKeyboard::SKeyEvent e, Event::SCallbackInfo&) {
        takeBack();
        typed = Clock::now();
        // Plain typing does not open windows; Return and shortcuts do
        if (e.keycode == KEY_ENTER || (g_pInputManager->getModsFromAllKBs() & ~(Input::HL_MODIFIER_SHIFT | Input::HL_MODIFIER_CAPS | Input::HL_MODIFIER_MOD2)))
            owner = Clock::now();
    }));
    return {"headless", "Keys for one window without moving focus, and hidden dialogs for hidden apps", "Colon101", "2"};
}

APICALL EXPORT void PLUGIN_EXIT() {
    takeBack();
    listeners.clear();
}
