// Unit tests for src/plugin_manager.h — the C++ twin of pkg/xplane/menu.go
// (inlined into the plugin manager) plus the menu-setup block and the plugin
// lifecycle of pkg/xplane/plugin.go (onPluginStateChanged/onPluginStart/
// onPluginStop) and the message handler (xplane.go:109-116).
//
// Plain asserts, no framework; built and run by the makefile's test
// target. The behaviours under test are the ones the Go side guarantees:
//
//   * setup_menu wires the menu in the Go order: Plugins menu → container
//     item → CreateMenu(handler) → Configurator item (only when the
//     configurator exists) → separator → Enable Debug item → initial check
//     state (Unchecked, since s.debug starts false)
//   * the Enable Debug item (id 1) toggles the debug flag and the menu check
//     state (Checked/Unchecked) — mirroring menu.go's itemId == 1 branch
//   * the Configurator item (id 2) calls the config UI toggle; a null toggle
//     (no configurator) is skipped without crashing
//   * unknown item ids toggle nothing but still log the exact Go line
//     "menu clicked: %d"
//   * the create_menu handler seam dispatches into menu_handler (the
//     trampoline step 12 wires for real)
//   * on_plugin_state_changed(Enable/Disable) logs the exact Go lines
//     "Plugin: %s enabled"/"Plugin: %s disabled"
//   * on_plugin_start runs the Go order: "Plugin started" → EnableFeature →
//     GetSystemPath → "Plugin path:" → RegisterFlightLoopCallback(5.0) →
//     menu setup → the command setups (17 create_command calls)
//   * on_plugin_stop exits the HID manager (null → skipped) and resets the
//     ToLiss trim command only when the profile is a ToLiss one
//   * on_message(MSG_PLANE_LOADED) logs "Plane loaded", resets the trim
//     command, clears the loop profile, and AllOff()s the LEDs; other ids
//     are ignored

#include "commands.h"
#include "flight_loop.h"
#include "hid_manager.h"
#include "led_state.h"
#include "plugin_manager.h"
#include "test_logger.h"
#include "types.h"

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace {

using zoal::CommandHooks;
using zoal::LifecycleHooks;
using zoal::MenuCheck;
using zoal::MenuHooks;
using zoal::PluginManager;
using zoal_test::CapturingLogger;

// The plugin name the manager logs in its Enable/Disable lines (main.cpp's
// kPluginName is "zoal honeycomb - " + VERSION; any stable string works).
const std::string kPluginName = "test-honeycomb - test";

struct AppendCall {
    void* menu_id;
    std::string name;
    int item_ref;
    bool force_english;
};

struct CheckCall {
    void* menu_id;
    int index;
    MenuCheck check;
};

struct CreateMenuCall {
    std::string name;
    void* parent_menu;
    int parent_item;
    std::function<void(void*, int)> handler;
    void* menu_ref;
};

// Fake X-Plane menu seam: records every call in order.
struct FakeMenuHooks {
    MenuHooks hooks;
    std::vector<std::string> events;  // ordered call log
    std::vector<AppendCall> appends;
    std::vector<CreateMenuCall> creates;
    std::vector<void*> separators;
    std::vector<CheckCall> checks;

    FakeMenuHooks() {
        hooks.find_plugins_menu = [this]() -> void* {
            events.push_back("find_plugins_menu");
            return reinterpret_cast<void*>(static_cast<uintptr_t>(1));
        };
        hooks.create_menu = [this](const std::string& name, void* parent_menu, int parent_item,
                                    const std::function<void(void*, int)>& handler,
                                    void* menu_ref) -> void* {
            events.push_back("create_menu:" + name);
            creates.push_back({name, parent_menu, parent_item, handler, menu_ref});
            return reinterpret_cast<void*>(static_cast<uintptr_t>(2));
        };
        hooks.append_menu_item = [this](void* menu_id, const std::string& name, int item_ref,
                                         bool force_english) -> int {
            events.push_back("append_menu_item:" + name);
            appends.push_back({menu_id, name, item_ref, force_english});
            return static_cast<int>(appends.size());  // 1-based fake index
        };
        hooks.append_menu_separator = [this](void* menu_id) {
            events.push_back("append_menu_separator");
            separators.push_back(menu_id);
        };
        hooks.check_menu_item = [this](void* menu_id, int index, MenuCheck check) {
            events.push_back("check_menu_item");
            checks.push_back({menu_id, index, check});
        };
    }
};

// Fake X-Plane command seam for the lifecycle tests: records the create/
// register calls (the setup_*_cmds surface) and the begin/end of the ToLiss
// trim hold (find_command always resolves — the hold path is observable
// through the command_begin/command_end records).
struct FakeCommandHooks {
    CommandHooks hooks;
    std::vector<std::pair<std::string, std::string>> creates;  // (name, description)
    std::vector<void*> registered;
    std::vector<std::string> refs;
    std::vector<void*> begins;
    std::vector<void*> ends;

    FakeCommandHooks() {
        hooks.find_command = [](const std::string&) -> void* {
            return reinterpret_cast<void*>(static_cast<uintptr_t>(0x10));
        };
        hooks.command_begin = [this](void* c) { begins.push_back(c); };
        hooks.command_end = [this](void* c) { ends.push_back(c); };
        hooks.create_command = [this](const std::string& name, const std::string& description) -> void* {
            creates.push_back({name, description});
            return reinterpret_cast<void*>(static_cast<uintptr_t>(creates.size()));
        };
        hooks.register_command_handler = [this](void* cmd, zoal::CommandHandler, bool,
                                                const std::string& ref) {
            registered.push_back(cmd);
            refs.push_back(ref);
        };
    }
};

// Fake X-Plane lifecycle seam: records the enable-feature calls and the flight
// loop interval; get_system_path returns a fixed path.
struct FakeLifecycleHooks {
    LifecycleHooks hooks;
    std::vector<std::pair<std::string, bool>> features;
    std::vector<float> flight_loop_intervals;
    std::string system_path = "/xplane/system";

    FakeLifecycleHooks() {
        hooks.enable_feature = [this](const std::string& name, bool on) {
            features.push_back({name, on});
        };
        hooks.get_system_path = [this]() { return system_path; };
        hooks.register_flight_loop = [this](float interval) { flight_loop_intervals.push_back(interval); };
    }
};

void* handle(uintptr_t n) { return reinterpret_cast<void*>(n); }

// The manager ctor takes 10 params; most tests care about only a few. This
// helper fills the rest with the fakes given (null by default).
PluginManager make_manager(CapturingLogger& logger, const FakeMenuHooks& menu,
                           const FakeLifecycleHooks& lifecycle = FakeLifecycleHooks{},
                           std::function<void()> config_ui_toggle = nullptr,
                           std::function<void(bool)> debug_flip = nullptr,
                           zoal::FlightLoop* flight_loop = nullptr,
                           zoal::Commands* commands = nullptr,
                           zoal::LedState* leds = nullptr,
                           zoal::HidManager* hid_manager = nullptr) {
    // A toggle means "the configurator is available".
    zoal::ConfigUiHooks config_ui;
    if (config_ui_toggle) config_ui.start = [](const std::string&) { return true; };
    config_ui.toggle = std::move(config_ui_toggle);
    return PluginManager{logger, kPluginName, menu.hooks, lifecycle.hooks, config_ui, std::move(debug_flip),
                        flight_loop, commands, leds, hid_manager};
}

bool contains(const std::vector<std::string>& msgs, const std::string& needle) {
    return std::find(msgs.begin(), msgs.end(), needle) != msgs.end();
}

void test_setup_menu_with_configurator() {
    CapturingLogger logger;
    FakeMenuHooks fake;
    int toggles = 0;
    auto mgr = make_manager(logger, fake, FakeLifecycleHooks{}, [&toggles]() { ++toggles; });
    mgr.setup_menu();

    // Exact Go call order (plugin.go:55-71).
    const std::vector<std::string> expected = {
        "find_plugins_menu",
        "append_menu_item:ZOAL Honeycomb",
        "create_menu:ZOAL Honeycomb",
        "append_menu_item:Configurator",
        "append_menu_separator",
        "append_menu_item:Smooth Knob Acceleration",
        "check_menu_item",
        "append_menu_item:Enable Debug",
        "check_menu_item",
    };
    assert(fake.events == expected);

    // The container item: Plugins menu, itemRef 0, no forceEnglish.
    assert(fake.appends.size() == 4);
    assert(fake.appends[0].name == "ZOAL Honeycomb");
    assert(fake.appends[0].item_ref == 0);
    assert(fake.appends[0].force_english == false);
    assert(fake.appends[0].menu_id == handle(1));  // the Plugins menu
    // CreateMenu: parent = Plugins menu, parent item = the container's index,
    // menuRef nil (Go passes nil at plugin.go:57).
    assert(fake.creates.size() == 1);
    assert(fake.creates[0].name == "ZOAL Honeycomb");
    assert(fake.creates[0].parent_menu == handle(1));
    assert(fake.creates[0].parent_item == 1);
    assert(fake.creates[0].menu_ref == nullptr);
    // Configurator: itemRef 2, forceEnglish (plugin.go:62); Enable Debug:
    // itemRef 1, forceEnglish (plugin.go:65).
    assert(fake.appends[1].name == "Configurator");
    assert(fake.appends[1].item_ref == 2);
    assert(fake.appends[1].force_english == true);
    assert(fake.appends[1].menu_id == handle(2));  // the created menu
    assert(fake.appends[2].item_ref == 3);
    assert(fake.appends[3].name == "Enable Debug");
    assert(fake.appends[3].item_ref == 1);
    assert(fake.appends[3].force_english == true);
    assert(fake.appends[3].menu_id == handle(2));
    // Separator + initial check state: s.debug starts false → Unchecked.
    assert(fake.separators.size() == 1);
    assert(fake.separators[0] == handle(2));
    assert(fake.checks.size() == 2);
    assert(fake.checks[0].menu_id == handle(2));
    assert(fake.checks[0].index == 3);  // Smooth Knob Acceleration
    assert(fake.checks[1].index == 4);  // Enable Debug
    assert(fake.checks[1].check == MenuCheck::Unchecked);
    assert(fake.checks[0].check == MenuCheck::Unchecked);
    assert(!mgr.debug());
    assert(toggles == 0);
}

void test_setup_menu_without_configurator() {
    CapturingLogger logger;
    FakeMenuHooks fake;
    auto mgr = make_manager(logger, fake);
    mgr.setup_menu();

    // Go: `if s.configUI != nil` skips the Configurator item — only the
    // container and Enable Debug are appended.
    assert(fake.appends.size() == 3);
    assert(fake.appends[0].name == "ZOAL Honeycomb");
    assert(fake.appends[1].name == "Smooth Knob Acceleration");
    assert(fake.appends[2].name == "Enable Debug");
    assert(fake.checks.size() == 2);
    assert(fake.checks[0].check == MenuCheck::Unchecked);
}

void test_debug_toggle() {
    CapturingLogger logger;
    FakeMenuHooks fake;
    int flips = 0;
    auto mgr = make_manager(logger, fake, FakeLifecycleHooks{}, nullptr,
                            [&flips](bool) { ++flips; });
    mgr.setup_menu();
    assert(fake.checks.size() == 2);  // Unchecked from setup

    // Enable Debug on: debug true, menu checked.
    mgr.menu_handler(1);
    assert(mgr.debug());
    assert(flips == 1);
    assert(fake.checks.size() == 3);
    assert(fake.checks[2].check == MenuCheck::Checked);
    // Exact Go log line (menu.go:24).
    assert(logger.snapshot().back() == "menu clicked: 1");

    // Enable Debug off: debug false, menu unchecked.
    mgr.menu_handler(1);
    assert(!mgr.debug());
    assert(flips == 2);
    assert(fake.checks.size() == 4);
    assert(fake.checks[3].check == MenuCheck::Unchecked);
    assert(logger.snapshot().back() == "menu clicked: 1");
}

void test_configurator_toggle() {
    CapturingLogger logger;
    FakeMenuHooks fake;
    int toggles = 0;
    auto mgr = make_manager(logger, fake, FakeLifecycleHooks{}, [&toggles]() { ++toggles; });
    mgr.setup_menu();

    mgr.menu_handler(2);
    mgr.menu_handler(2);
    assert(toggles == 2);
    assert(!mgr.debug());  // the Configurator item never touches debug
    assert(fake.checks.size() == 2);  // setup's Unchecked only

    // A null config UI toggle (no configurator) is skipped without crashing.
    CapturingLogger logger2;
    FakeMenuHooks fake2;
    auto mgr2 = make_manager(logger2, fake2);
    mgr2.menu_handler(2);  // no setup_menu even — null menu ids are fine
    assert(logger2.snapshot().back() == "menu clicked: 2");
}

void test_unknown_item_logs_only() {
    CapturingLogger logger;
    FakeMenuHooks fake;
    int toggles = 0;
    auto mgr = make_manager(logger, fake, FakeLifecycleHooks{}, [&toggles]() { ++toggles; });
    mgr.setup_menu();

    // Item ids outside {1, 2, 3} toggle nothing — but the log line still fires
    // (Go's Debugf is unconditional).
    mgr.menu_handler(0);
    mgr.menu_handler(4);
    assert(!mgr.debug());
    assert(toggles == 0);
    assert(fake.checks.size() == 2);  // setup's Unchecked only
    const auto msgs = logger.snapshot();
    assert(msgs.size() == 2);
    assert(msgs[0] == "menu clicked: 0");
    assert(msgs[1] == "menu clicked: 4");
}

void test_create_menu_handler_dispatches() {
    CapturingLogger logger;
    FakeMenuHooks fake;
    auto mgr = make_manager(logger, fake);
    mgr.setup_menu();

    // The handler captured by create_menu is the trampoline step 12 wires
    // behind XPLMMenuHandler_f — it must dispatch into menu_handler.
    assert(fake.creates.size() == 1);
    assert(static_cast<bool>(fake.creates[0].handler));
    fake.creates[0].handler(nullptr, 1);
    assert(mgr.debug());
    assert(fake.checks.size() == 3);
    assert(fake.checks[2].check == MenuCheck::Checked);
    // Item 2 with a null config UI toggle: no crash, and debug is untouched.
    fake.creates[0].handler(nullptr, 2);
    assert(mgr.debug());
    assert(fake.checks.size() == 3);
}

void test_on_plugin_state_changed_enable_disable() {
    CapturingLogger logger;
    FakeMenuHooks fake;
    auto mgr = make_manager(logger, fake);
    mgr.on_plugin_state_changed(zoal::PluginState::Enable);
    mgr.on_plugin_state_changed(zoal::PluginState::Disable);
    const auto msgs = logger.snapshot();
    assert(msgs.size() == 2);
    assert(msgs[0] == "Plugin: " + kPluginName + " enabled");
    assert(msgs[1] == "Plugin: " + kPluginName + " disabled");
}

void test_on_plugin_start_order() {
    CapturingLogger logger;
    FakeMenuHooks fake;
    FakeLifecycleHooks lifecycle;
    FakeCommandHooks commands_fake;
    zoal::LedState leds;
    zoal::FlightLoop loop(logger, leds, zoal::FlightLoopHooks{}, zoal::DatarefAccessors{});
    zoal::Commands commands(logger, loop, commands_fake.hooks, zoal::DatarefAccessors{});
    auto mgr = make_manager(logger, fake, lifecycle, nullptr, nullptr, &loop, &commands, &leds,
                            nullptr);
    mgr.on_plugin_start();

    // Go: plugins.EnableFeature("XPLM_USE_NATIVE_PATHS", true) (plugin.go:44).
    assert(lifecycle.features.size() == 1);
    assert(lifecycle.features[0].first == "XPLM_USE_NATIVE_PATHS");
    assert(lifecycle.features[0].second == true);
    // Go: processing.RegisterFlightLoopCallback(s.flightLoop, 5.0, nil)
    // (plugin.go:52).
    assert(lifecycle.flight_loop_intervals.size() == 1);
    assert(lifecycle.flight_loop_intervals[0] == 5.0f);
    // Go: s.pluginPath = filepath.Join(GetSystemPath(), "Resources",
    // "plugins", "zoal-honeycomb") (plugin.go:47-50) + "Plugin path: %s".
    assert(mgr.plugin_path() == "/xplane/system/Resources/plugins/zoal-honeycomb");

    // The first two log lines: "Plugin started" (plugin.go:32) then
    // "Plugin path: ..." (plugin.go:51).
    const auto msgs = logger.snapshot();
    assert(msgs.size() >= 2);
    assert(msgs[0] == "Plugin started");
    assert(msgs[1] == "Plugin path: /xplane/system/Resources/plugins/zoal-honeycomb");

    // The menu block ran (setup_menu's event order, without the Configurator
    // item — no config UI at step 12).
    assert(fake.events[0] == "find_plugins_menu");
    assert(fake.appends.size() == 3);

    // The command setups ran: setup_knobs_cmds (7 creates) + setup_ap_cmds
    // (8) + setup_trim_cmds (2) = 17 create_command calls, 17 registrations.
    assert(commands_fake.creates.size() == 17);
    assert(commands_fake.registered.size() == 17);
    assert(commands_fake.creates[0].first == "Honeycomb Bravo/increase");
    assert(commands_fake.creates.back().first == "Honeycomb Bravo/pitch_trim_down");
}

// The knob choice survives a restart and reaches Commands.
void test_smooth_knobs_option() {
    const std::filesystem::path root = std::filesystem::temp_directory_path() / "zoal_plugin_manager_test";
    std::filesystem::remove_all(root);
    for (int run = 0; run < 2; ++run) {
        CapturingLogger logger;
        FakeMenuHooks fake;
        FakeLifecycleHooks lifecycle;
        lifecycle.system_path = root.string();
        FakeCommandHooks commands_fake;
        int once = 0;
        commands_fake.hooks.command_once = [&once](void*) { ++once; };
        zoal::LedState leds;
        zoal::FlightLoop loop(logger, leds, zoal::FlightLoopHooks{}, zoal::DatarefAccessors{});
        int64_t now = 1000;
        zoal::Commands commands(logger, loop, commands_fake.hooks, zoal::DatarefAccessors{}, [&now] { return now; });
        loop.profile() = zoal::Profile{};
        loop.profile()->knobs = zoal::Knobs{};
        loop.profile()->knobs->ap_alt.commands = {{"up", nullptr}, {"down", nullptr}};
        auto mgr = make_manager(logger, fake, lifecycle, nullptr, nullptr, &loop, &commands, &leds, nullptr);
        mgr.on_plugin_start();
        assert(fake.checks[0].check == (run == 0 ? MenuCheck::Unchecked : MenuCheck::Checked));
        commands.change_ap_mode(nullptr, zoal::CommandPhase::End, "alt");
        commands.change_ap_value(nullptr, zoal::CommandPhase::End, "up");
        assert(once == 1);
        now += 50;
        commands.change_ap_value(nullptr, zoal::CommandPhase::End, "up");
        assert(once == (run == 0 ? 1 + 25 : 1 + 1));  // classic by default, then smooth
        if (run == 0) {
            mgr.menu_handler(3);
            assert(fake.checks.back().index == fake.checks[0].index);
            assert(fake.checks.back().check == MenuCheck::Checked);
            now += 50;
            commands.change_ap_value(nullptr, zoal::CommandPhase::End, "up");
            assert(once == 27);  // applies at once
        }
    }
    std::filesystem::remove_all(root);
}

void test_config_ui_lifecycle() {
    CapturingLogger logger;
    FakeMenuHooks fake;
    FakeLifecycleHooks lifecycle;
    std::vector<std::string> calls;
    zoal::ConfigUiHooks ui;
    ui.start = [&](const std::string& path) { calls.push_back("start " + path); return true; };
    ui.toggle = [&] { calls.push_back("toggle"); };
    ui.stop = [&] { calls.push_back("stop"); };
    PluginManager mgr{logger, kPluginName, fake.hooks, lifecycle.hooks, ui};
    mgr.on_plugin_start();
    mgr.menu_handler(2);
    mgr.on_plugin_stop();
    mgr.menu_handler(2);  // after stop: ignored
    assert((calls == std::vector<std::string>{"start /xplane/system/Resources/plugins/zoal-honeycomb", "toggle", "stop"}));
}

void test_on_plugin_stop() {
    CapturingLogger logger;
    FakeMenuHooks fake;
    FakeCommandHooks commands_fake;
    zoal::LedState leds;
    zoal::FlightLoop loop(logger, leds, zoal::FlightLoopHooks{}, zoal::DatarefAccessors{});
    zoal::Commands commands(logger, loop, commands_fake.hooks, zoal::DatarefAccessors{});
    // A ToLiss profile makes uses_toliss_trim_hold() true, so the trim-hold
    // path runs: begin the hold, then verify on_plugin_stop ends it.
    zoal::Profile profile;
    profile.metadata = zoal::Metadata{"toliss-a320", "", {"toliss"}};
    loop.profile() = profile;
    commands.trim_pressed(nullptr, zoal::CommandPhase::End, "up");
    assert(commands_fake.begins.size() == 1);

    auto mgr = make_manager(logger, fake, FakeLifecycleHooks{}, nullptr, nullptr, &loop, &commands,
                            &leds, nullptr);
    mgr.on_plugin_stop();
    // Go: s.resetTolissTrimCommand() — the hold is ended (command_end fires).
    assert(commands_fake.ends.size() == 1);
    // Go: s.Logger.Info("Plugin stopped") (plugin.go:80).
    assert(contains(logger.snapshot(), "Plugin stopped"));
}

void test_on_message_plane_loaded() {
    CapturingLogger logger;
    FakeMenuHooks fake;
    FakeCommandHooks commands_fake;
    zoal::LedState leds;
    zoal::FlightLoop loop(logger, leds, zoal::FlightLoopHooks{}, zoal::DatarefAccessors{});
    zoal::Commands commands(logger, loop, commands_fake.hooks, zoal::DatarefAccessors{});
    // Pre-load a ToLiss profile and begin a trim hold: the message must
    // clear both.
    zoal::Profile profile;
    profile.metadata = zoal::Metadata{"toliss-a320", "", {"toliss"}};
    loop.profile() = profile;
    commands.trim_pressed(nullptr, zoal::CommandPhase::End, "up");
    assert(commands_fake.begins.size() == 1);
    // Latch an LED so AllOff()'s changed flag is observable.
    leds.OnLEDFuelPump();

    auto mgr = make_manager(logger, fake, FakeLifecycleHooks{}, nullptr, nullptr, &loop, &commands,
                            &leds, nullptr);
    mgr.on_message(zoal::kMsgPlaneLoaded);

    // Go: s.Logger.Info("Plane loaded") (xplane.go:110).
    assert(contains(logger.snapshot(), "Plane loaded"));
    // Go: s.resetTolissTrimCommand() — the hold is ended.
    assert(commands_fake.ends.size() == 1);
    // Go: s.profile = nil.
    assert(!loop.profile().has_value());
    // Go: honeycomb.AllOff() — the changed flag latches.
    assert(leds.consume_changed());

    // An unrelated message id changes nothing (Go handles only 102).
    loop.profile() = profile;
    mgr.on_message(999);
    assert(loop.profile().has_value());
    assert(commands_fake.ends.size() == 1);  // no reset on 999
}

}  // namespace

int main() {
    test_setup_menu_with_configurator();
    test_setup_menu_without_configurator();
    test_debug_toggle();
    test_configurator_toggle();
    test_unknown_item_logs_only();
    test_create_menu_handler_dispatches();
    test_on_plugin_state_changed_enable_disable();
    test_on_plugin_start_order();
    test_smooth_knobs_option();
    test_config_ui_lifecycle();
    test_on_plugin_stop();
    test_on_message_plane_loaded();
    std::printf("plugin_manager_test: OK\n");
    return 0;
}