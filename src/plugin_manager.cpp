//
// Migration step 12 of docs/migration-cgo-bridge.md — the C++ twin of
// pkg/xplane/menu.go + pkg/xplane/plugin.go's lifecycle. See plugin_manager.h
// for the mapping, the seams, and the deliberate differences.
//
// Go: (*xplaneService).menuHandler (pkg/xplane/menu.go), the lifecycle of
// pkg/xplane/plugin.go (onPluginStateChanged/onPluginStart/onPluginStop), and
// (*xplaneService).messageHandler (pkg/xplane/xplane.go:109-116).

#include <filesystem>
#include <utility>

#include "plugin_manager.h"

namespace zoal {
namespace {

// Go: filepath.Join(systemPath, "Resources", "plugins", "zoal-honeycomb")
// (plugin.go:48, xplane.go:86). std::filesystem::path::operator/= inserts the
// separator when needed and does not re-normalize an empty path, so the result
// matches Go's join for the non-empty system path X-Plane hands back.
std::string join_plugin_path(const std::string& system_path) {
    return (std::filesystem::path(system_path) / "Resources" / "plugins" / "zoal-honeycomb").generic_string();
}

}  // namespace

PluginManager::PluginManager(Logger& logger, const std::string& plugin_name, const MenuHooks& hooks,
                             const LifecycleHooks& lifecycle_hooks,
                             const ConfigUiHooks& config_ui,
                             std::function<void(bool)> debug_flip, FlightLoop* flight_loop,
                             Commands* commands, LedState* leds, HidManager* hid_manager)
    : logger_(logger),
      plugin_name_(plugin_name),
      hooks_(hooks),
      lifecycle_hooks_(lifecycle_hooks),
      config_ui_(config_ui),
      debug_flip_(std::move(debug_flip)),
      flight_loop_(flight_loop),
      commands_(commands),
      leds_(leds),
      hid_manager_(hid_manager) {}

void PluginManager::on_plugin_state_changed(PluginState state) {
    // Go: plugin.go's onPluginStateChanged switch.
    switch (state) {
        case PluginState::Start:
            on_plugin_start();
            break;
        case PluginState::Stop:
            on_plugin_stop();
            break;
        case PluginState::Enable:
            // Go: s.Logger.Infof("Plugin: %s enabled", plugin.GetName())
            logger_.Infof("Plugin: %s enabled", plugin_name_.c_str());
            break;
        case PluginState::Disable:
            // Go: s.Logger.Infof("Plugin: %s disabled", plugin.GetName())
            logger_.Infof("Plugin: %s disabled", plugin_name_.c_str());
            break;
    }
}

void PluginManager::on_plugin_start() {
    // Go: s.Logger.Info("Plugin started")
    logger_.Info("Plugin started");
    // Go: runtime.GOMAXPROCS(runtime.NumCPU()) — skipped: no Go runtime on the
    // C++ side; X-Plane's flight loop is the only periodic work.
    // Go: plugins.EnableFeature("XPLM_USE_NATIVE_PATHS", true)
    if (lifecycle_hooks_.enable_feature) {
        lifecycle_hooks_.enable_feature("XPLM_USE_NATIVE_PATHS", true);
    }
    // Go: systemPath := utilities.GetSystemPath()
    //     pluginPath := filepath.Join(systemPath, "Resources", "plugins", "zoal-honeycomb")
    std::string system_path =
        lifecycle_hooks_.get_system_path ? lifecycle_hooks_.get_system_path() : std::string();
    plugin_path_ = join_plugin_path(system_path);
    // Go: s.Logger.Infof("Plugin path: %s", pluginPath)
    logger_.Infof("Plugin path: %s", plugin_path_.c_str());
    settings_path_ = settings_path(system_path);
    settings_ = load_settings(settings_path_);
    if (commands_) commands_->set_smooth_knobs(settings_.smooth_knobs);
    logger_.Infof("Knob acceleration: %s", settings_.smooth_knobs ? "smooth" : "classic");
    // Go: processing.RegisterFlightLoopCallback(s.flightLoop, 5.0, nil)
    if (lifecycle_hooks_.register_flight_loop) {
        lifecycle_hooks_.register_flight_loop(5.0f);
    }
    // Go: setup menu (menu.go inlined + plugin.go:54-71)
    setup_menu();
    // Go: s.setupKnobsCmds(); s.setupApCmds(); s.setupTrimCmds()
    if (commands_) {
        commands_->setup_knobs_cmds();
        commands_->setup_ap_cmds();
        commands_->setup_trim_cmds();
    }
}

void PluginManager::on_plugin_stop() {
    // Go: s.configUI.stop()
    if (config_ui_running_ && config_ui_.stop) config_ui_.stop();
    config_ui_running_ = false;
    // Go: s.BravoService.Exit()
    if (hid_manager_) {
        hid_manager_->Exit();
    }
    // Go: s.Logger.Info("Plugin stopped")
    logger_.Info("Plugin stopped");
    // Go: if s.usesTolissTrimHold() { s.resetTolissTrimCommand() }
    if (commands_ && commands_->uses_toliss_trim_hold()) {
        commands_->reset_toliss_trim_command();
    }
    // Go: s.cancelFunc() — skipped: no context cancellation in C++.
}

void PluginManager::on_message(int message_id) {
    // Go: xplane.go's messageHandler — only MSG_PLANE_LOADED (102) is handled.
    if (message_id == kMsgPlaneLoaded) {
        // Go: s.Logger.Info("Plane loaded")
        logger_.Info("Plane loaded");
        // Go: s.resetTolissTrimCommand()
        if (commands_) {
            commands_->reset_toliss_trim_command();
        }
        // Go: s.profile = nil
        if (flight_loop_) {
            flight_loop_->profile() = std::nullopt;
        }
        // Go: honeycomb.AllOff()
        if (leds_) {
            leds_->AllOff();
        }
    }
}

void PluginManager::setup_menu() {
    // Go: menuId := menus.FindPluginsMenu()
    void* plugins_menu = hooks_.find_plugins_menu ? hooks_.find_plugins_menu() : nullptr;
    // Go: menuContainerId := menus.AppendMenuItem(menuId, "ZOAL Honeycomb", 0, false)
    int container_index = hooks_.append_menu_item
                              ? hooks_.append_menu_item(plugins_menu, "ZOAL Honeycomb", 0, false)
                              : 0;
    // Go: s.myMenuId = menus.CreateMenu("ZOAL Honeycomb", menuId, menuContainerId,
    //     s.menuHandler, nil)
    menu_id_ = hooks_.create_menu
                   ? hooks_.create_menu("ZOAL Honeycomb", plugins_menu, container_index,
                                       [this](void*, int item_id) { menu_handler(item_id); },
                                       nullptr)
                   : nullptr;
    // Go: s.configUI = startConfigUI(s.Logger, pluginPath, s.reloadProfile)
    config_ui_running_ = config_ui_.start && config_ui_.start(plugin_path_);
    // Go: if s.configUI != nil { menus.AppendMenuItem(s.myMenuId, "Configurator", 2, true) }
    if (config_ui_running_ && hooks_.append_menu_item) {
        hooks_.append_menu_item(menu_id_, "Configurator", 2, true);
    }
    // Go: menus.AppendMenuSeparator(s.myMenuId)
    if (hooks_.append_menu_separator) {
        hooks_.append_menu_separator(menu_id_);
    }
    knob_item_index_ = hooks_.append_menu_item
                           ? hooks_.append_menu_item(menu_id_, "Smooth Knob Acceleration", 3, true)
                           : 0;
    if (hooks_.check_menu_item) {
        hooks_.check_menu_item(menu_id_, knob_item_index_,
                               settings_.smooth_knobs ? MenuCheck::Checked : MenuCheck::Unchecked);
    }
    // Go: s.myMenuItemIndex = menus.AppendMenuItem(s.myMenuId, "Enable Debug", 1, true)
    menu_item_index_ = hooks_.append_menu_item
                           ? hooks_.append_menu_item(menu_id_, "Enable Debug", 1, true)
                           : 0;
    // Go: if s.debug { CheckMenuItem(Checked) } else { CheckMenuItem(Unchecked) }
    if (hooks_.check_menu_item) {
        hooks_.check_menu_item(menu_id_, menu_item_index_,
                               debug_ ? MenuCheck::Checked : MenuCheck::Unchecked);
    }
}

void PluginManager::menu_handler(int item_id) {
    // Go: itemId := itemRef.(int)
    if (item_id == 1) {
        debug_ = !debug_;
        if (debug_flip_) {
            // Go: logging.MinLevel = Debug_Level / Info_Level — no C++
            // counterpart for the global; the flip callback drives the
            // XplaneLogger's debug gate instead (main.cpp wires it).
            debug_flip_(debug_);
        }
        if (debug_) {
            if (hooks_.check_menu_item) {
                hooks_.check_menu_item(menu_id_, menu_item_index_, MenuCheck::Checked);
            }
        } else {
            if (hooks_.check_menu_item) {
                hooks_.check_menu_item(menu_id_, menu_item_index_, MenuCheck::Unchecked);
            }
        }
    }
    if (item_id == 2) {
        // Go: s.configUI.toggle()
        if (config_ui_running_ && config_ui_.toggle) {
            config_ui_.toggle();
        }
    }
    if (item_id == 3) {
        settings_.smooth_knobs = !settings_.smooth_knobs;
        if (commands_) commands_->set_smooth_knobs(settings_.smooth_knobs);
        if (hooks_.check_menu_item) {
            hooks_.check_menu_item(menu_id_, knob_item_index_,
                                   settings_.smooth_knobs ? MenuCheck::Checked : MenuCheck::Unchecked);
        }
        // Keep the choice for this session even if it cannot be saved.
        if (const auto err = save_settings(settings_path_, settings_)) {
            logger_.Errorf("Saving settings: %s", err->c_str());
        }
    }
    // Go: s.Logger.Debugf("menu clicked: %v", itemRef) — %v on an int prints
    // the decimal number, so %d here produces the same line.
    logger_.Debugf("menu clicked: %d", item_id);
}

}  // namespace zoal