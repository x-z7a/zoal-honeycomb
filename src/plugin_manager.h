#pragma once
//
// Migration step 12 of docs/migration-cgo-bridge.md — the C++ twin of
// pkg/xplane/menu.go + pkg/xplane/plugin.go's lifecycle. Step 11 inlined the
// menu surface (menu.go + plugin.go's onPluginStart menu block, plugin.go:54-
// 71); step 12 adds the plugin lifecycle: onPluginStateChanged / onPluginStart
// / onPluginStop (plugin.go:28-87), the message handler (xplane.go:109-116),
// and the LifecycleHooks seam. main.cpp's entry points (XPluginStart/Enable/
// Disable/Stop/ReceiveMessage) drive on_plugin_state_changed/on_message — the
// Go equivalents live in goplane's extra/XPlanePlugin.go.
//
// Mapping (menu.go + plugin.go + xplane.go → here):
//   (*xplaneService).menuHandler          → PluginManager::menu_handler
//   s.debug                                 → PluginManager::debug_ (debug())
//   logging.MinLevel = Debug/Info_Level   → debug_flip_ seam (seeds the
//                                            XplaneLogger's debug gate — see below)
//   menus.CheckMenuItem(...)              → MenuHooks::check_menu_item
//   s.configUI                            → ConfigUiHooks
//   (*xplaneService).onPluginStateChanged → PluginManager::on_plugin_state_changed
//   (*xplaneService).onPluginStart         → PluginManager::on_plugin_start
//   (*xplaneService).onPluginStop          → PluginManager::on_plugin_stop
//   (*xplaneService).messageHandler        → PluginManager::on_message
//   plugins.EnableFeature / utilities.GetSystemPath /
//   processing.RegisterFlightLoopCallback → LifecycleHooks
//
// The X-Plane menu seam: goplane's menus package calls (FindPluginsMenu,
// CreateMenu, AppendMenuItem, AppendMenuSeparator, CheckMenuItem) go through
// MenuHooks, so headless tests inject fakes and the real XPLM-backed ones are
// wired at step 12. Like CommandHooks/DatarefAccessors, every hook is
// optional; a null hook is skipped (Go's equivalents are always present on the
// service).
//
// Deliberate differences from the Go side (each documented at its point of
// use):
//   - Go's menuHandler also sets goplane's logging.MinLevel global
//     (Debug_Level/Info_Level). MinLevel only gates goplane's OWN log-file
//     writes — the app's ConsoleLogger (pkg/honeycomb/logger.go) prints every
//     message regardless — so the C++ side has no counterpart: the Logger
//     interface has no level concept. Step 12 replaces the MinLevel assignment
//     with the debug_flip_ callback: main.cpp wires it to the XplaneLogger's
//     set_debug, which gates the Debug* methods the same way MinLevel gates
//     goplane's own writes.
//   - menuHandler's menuRef parameter is unused in Go; menu_handler takes only
//     the item id. The seam's create_menu handler is std::function<void(void*,
//     int)> (menu ref, item id); the raw XPLMMenuHandler_f trampoline that
//     bridges it lives in xplane_hooks.cpp.
//   - Go's itemRef is an interface{} holding an int (registered at
//     plugin.go:62/65: Configurator=2, Enable Debug=1); the seam passes the id
//     as a plain int, so the itemRef.(int) type assertion has no C++
//     equivalent. goplane's dispatch can panic on an unregistered menu/item ref
//     (nil *regInfo deref / nil-interface assertion); the C++ seam simply
//     passes whatever the hooks give it — no panic path to mirror.
//   - The two `if itemId ==` tests in Go are mirrored as two ifs (not
//     else-if) — same outcome since 1 != 2, kept for the shape.
//   - Go's onPluginStart also calls checkForNewReleaseVersion (plugin.go:75),
//     which fetches the GitHub latest-release tag over HTTP. Dropped:
//     it only wrote a log line, and there is no HTTP client here.
//   - Go's onPluginStop calls s.cancelFunc(); there is no context cancellation
//     in C++, so it is skipped.
//   - The plugin manager holds raw pointers to the objects it drives (flight
//     loop, commands, leds, hid manager) but does not own them: main.cpp's
//     composition root declares them in the order that makes static
//     destruction safe (the manager is destroyed first, and Commands before
//     the FlightLoop it references — see the class comment in commands.h).

#include <functional>
#include <string>

#include "commands.h"
#include "flight_loop.h"
#include "hid_manager.h"
#include "led_state.h"
#include "logger.h"
#include "settings.h"

namespace zoal {

// goplane's menus.MenuCheck (Menu_NoCheck=0, Menu_Unchecked=1, Menu_Checked=2)
// — the same values as X-Plane's XPLMMenuCheck (SDK/CHeaders/XPLM/XPLMMenus.h:
// xplm_Menu_NoCheck=0, xplm_Menu_Unchecked=1, xplm_Menu_Checked=2).
enum class MenuCheck { NoCheck = 0, Unchecked = 1, Checked = 2 };

// goplane's extra.PluginState (PluginStart=0, PluginEnable=1, PluginDisable=2,
// PluginStop=3) — the lifecycle states X-Plane reports through the plugin
// entry points (XPluginStart/XPluginEnable/XPluginDisable/XPluginStop, which
// main.cpp replaces at step 12; goplane's extra/XPlanePlugin.go mirrors them).
enum class PluginState { Start = 0, Enable = 1, Disable = 2, Stop = 3 };

// X-Plane's plugin message id the app reacts to (goplane's xplm/plugins:
// MSG_PLANE_LOADED=102 is the only one the Go message handler handles —
// xplane.go:109-116).
constexpr int kMsgPlaneLoaded = 102;

// The X-Plane lifecycle seam (Go: plugins.EnableFeature, utilities.GetSystemPath,
// processing.RegisterFlightLoopCallback). All optional; a null hook is skipped.
// Step 12 wires the real XPLM-backed ones (xplane_hooks.cpp).
struct LifecycleHooks {
    // Go: plugins.EnableFeature(feature string, enable bool).
    std::function<void(const std::string&, bool)> enable_feature;
    // Go: utilities.GetSystemPath() string — X-Plane's system path.
    std::function<std::string()> get_system_path;
    // Go: processing.RegisterFlightLoopCallback(callback, interval, ref) —
    // hands the C++ flight loop to X-Plane's flight-loop scheduler.
    std::function<void(float)> register_flight_loop;
};

// The X-Plane menu seam (Go: github.com/xairline/goplane/xplm/menus). All
// optional; a null hook is skipped. Step 12 wires the real XPLM-backed ones.
struct MenuHooks {
    // Go: menus.FindPluginsMenu() MenuID — the Plugins menu X-Plane creates.
    std::function<void*()> find_plugins_menu;
    // Go: menus.CreateMenu(name, parentMenu, parentItem, handler, menuRef)
    // MenuID. The handler receives (menu ref, item id); menuRef is Go's
    // nil here (plugin.go:57), so the seam passes nullptr.
    std::function<void*(const std::string& name, void* parent_menu, int parent_item,
                         const std::function<void(void*, int)>& handler, void* menu_ref)>
        create_menu;
    // Go: menus.AppendMenuItem(menuId, itemName, itemRef, forceEnglish) int —
    // returns the X-Plane item index.
    std::function<int(void* menu_id, const std::string& name, int item_ref, bool force_english)>
        append_menu_item;
    // Go: menus.AppendMenuSeparator(menuId).
    std::function<void(void* menu_id)> append_menu_separator;
    // Go: menus.CheckMenuItem(menuId, index, check).
    std::function<void(void* menu_id, int index, MenuCheck check)> check_menu_item;
};

// The configurator seam (configui.h, wired by main.cpp). All optional.
struct ConfigUiHooks {
    // Returns false when the configurator is unavailable; the menu item is
    // then left out.
    std::function<bool(const std::string& plugin_path)> start;
    std::function<void()> toggle;
    std::function<void()> stop;
};

// The plugin manager. Step 11 held the menu piece (menu.go inlined, plus the
// menu-setup block of plugin.go's onPluginStart); step 12 adds the lifecycle
// (onPluginStateChanged/onPluginStart/onPluginStop, the message handler, and
// the LifecycleHooks seam). The manager holds raw pointers to the objects it
// drives but does not own them — main.cpp's composition root owns them in the
// safe destruction order (see the class comment above).
class PluginManager {
public:
    PluginManager(Logger& logger, const std::string& plugin_name, const MenuHooks& hooks,
                  const LifecycleHooks& lifecycle_hooks,
                  const ConfigUiHooks& config_ui = {},
                  std::function<void(bool)> debug_flip = nullptr,
                  FlightLoop* flight_loop = nullptr, Commands* commands = nullptr,
                  LedState* leds = nullptr, HidManager* hid_manager = nullptr);

    // Go: plugin.go's onPluginStart — the lifecycle entry XPluginStart drives.
    // The menu block is setup_menu() (plugin.go:54-71); the version check is
    // dropped (see the header comment).
    void on_plugin_start();

    // Go: plugin.go's onPluginStop.
    void on_plugin_stop();

    // Go: plugin.go's onPluginStateChanged — dispatches the four X-Plane
    // lifecycle states (main.cpp's entry points call this).
    void on_plugin_state_changed(PluginState state);

    // Go: xplane.go's messageHandler — X-Plane's XPluginReceiveMessage. Only
    // MSG_PLANE_LOADED (102) is handled, mirroring the Go side.
    void on_message(int message_id);

    // Go: plugin.go's onPluginStart menu block — find the Plugins menu, append
    // the container item, create the menu with the handler, append the
    // "Configurator" item (only when the configurator exists), the separator,
    // and the "Enable Debug" item, then set its initial check state.
    void setup_menu();

    // Go: (*xplaneService).menuHandler — the X-Plane menu callback. Item ids
    // mirror the Go registration: 1 = Enable Debug, 2 = Configurator,
    // 3 = Smooth Knob Acceleration.
    void menu_handler(int item_id);

    // Go: s.debug — toggled by the Enable Debug menu item; read by the
    // onPluginStart setup (step 12) to seed the initial check state.
    bool debug() const { return debug_; }

    // Go: s.pluginPath — the join of X-Plane's system path with
    // Resources/plugins/zoal-honeycomb (computed in on_plugin_start; empty before).
    const std::string& plugin_path() const { return plugin_path_; }

private:
    Logger& logger_;
    // Go: the plugin name extra.NewPlugin sets ("zoal honeycomb - "+VERSION,
    // xplane.go:91) — the %s in the enable/disable log lines.
    std::string plugin_name_;
    MenuHooks hooks_;
    LifecycleHooks lifecycle_hooks_;
    // Go: s.configUI — null when the configurator is unavailable
    // (plugin.go:61 `if s.configUI != nil` guards the Configurator item).
    ConfigUiHooks config_ui_;
    bool config_ui_running_ = false;
    // Go: logging.MinLevel = Debug_Level/Info_Level in menu.go's itemId == 1
    // branch — the flip callback replaces the global with the XplaneLogger's
    // debug gate (main.cpp wires it; see the header comment).
    std::function<void(bool)> debug_flip_;
    bool debug_ = false;         // Go: s.debug
    void* menu_id_ = nullptr;    // Go: s.myMenuId
    int menu_item_index_ = 0;    // Go: s.myMenuItemIndex
    int knob_item_index_ = 0;    // Go: s.knobMenuItemIndex
    std::string settings_path_;  // Go: s.settingsPath
    Settings settings_;          // Go: s.settings
    // The objects the manager drives but does not own (main.cpp owns them).
    // Null-safe: a null pointer skips its call.
    FlightLoop* flight_loop_ = nullptr;   // Go: s.flightLoop
    Commands* commands_ = nullptr;         // Go: the xplaneService cmd methods
    LedState* leds_ = nullptr;             // Go: honeycomb.AllOff()
    HidManager* hid_manager_ = nullptr;    // Go: s.BravoService
    std::string plugin_path_;              // Go: s.pluginPath
};

}  // namespace zoal