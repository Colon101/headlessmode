// Hyprland plugin: `hyprctl headless-key <address> <key> [MOD...]` presses a key in one window without moving
// keyboard focus. Hyprland's own send_shortcut takes focus from the active window for each key, which closes its menus.
// Built and loaded by ./headless.
#include <any>
#include <format>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <vector>
#include <wayland-server-protocol.h>

#include <hyprland/src/config/shared/actions/ConfigActions.hpp>
#include <hyprland/src/desktop/state/FocusState.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/desktop/state/ViewState.hpp>
#include <hyprland/src/ipc/s1/S1.hpp>
#include <hyprland/src/keybinds/Resolver.hpp>
#include <hyprland/src/managers/SeatManager.hpp>
#include <hyprland/src/managers/input/InputManager.hpp>
#include <hyprland/src/plugins/PluginAPI.hpp>
#include <hyprland/src/protocols/core/Compositor.hpp>
#define private public // CWLKeyboardResource hides its wl_resource and current surface
#include <hyprland/src/protocols/core/Seat.hpp>
#undef private

static std::string press(const std::string& request) {
    std::istringstream in(request);
    std::string        command, address, key, mod, mods;
    in >> command >> address >> key;
    while (in >> mod)
        mods += mod + " ";

    const auto window = Desktop::viewState()->query().selector("address:" + address).runWindow();
    if (!window || !window->wlSurface() || !window->wlSurface()->resource())
        return "no such window";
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

APICALL EXPORT std::string PLUGIN_API_VERSION() {
    return HYPRLAND_API_VERSION;
}

APICALL EXPORT PLUGIN_DESCRIPTION_INFO PLUGIN_INIT(HANDLE handle) {
    if (std::string(__hyprland_api_get_hash()) != __hyprland_api_get_client_hash())
        throw std::runtime_error("built for another Hyprland version");
    HyprlandAPI::registerHyprCtlCommand(handle, {.name    = "headless-key",
                                                 .match   = IPC::Socket1::COMMAND_MATCH_PREFIX,
                                                 .handler = [](const IPC::Socket1::SRequest& r) { return IPC::Socket1::SResponse{press(r.command)}; }});
    return {"headless-keys", "Keys for one window, without moving focus", "Colon101", "1"};
}

APICALL EXPORT void PLUGIN_EXIT() {}
