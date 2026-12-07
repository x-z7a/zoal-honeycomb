// The X-Plane entry points and the composition root that wires the plugin
// together. Needs XPLM at link time, so the makefile keeps it out of the tests.
//
// Composition-root ordering (the C++ twin of plugin/plugin.go's init()):
// the hook structs are COPIED by value into their consumers at construction
// (FlightLoop, Commands, PluginManager each store hooks_ as a member), so
// every hook must be fully wired BEFORE its consumer is constructed. The
// CompositionRoot below does that in its constructor: hook members are wired
// first, then the consumers are created through their pointers. Member
// declaration order is the construction order and reverse is the destruction
// order — [..., loop, commands, manager] guarantees manager dies first and
// Commands before the FlightLoop it references (commands.h's ownership rule).
// The lambdas capture `this`; the instance outlives every consumer.
//
// Go log-order note: plugin.go's init() logs "Xplane SVC: initializing"
// (xplane.go:81, inside NewXplaneService) and then the five NewPlugin banner
// lines (goplane extra.XPlanePlugin.go). The same order is mirrored below.
// The plugin identity (kPluginName/kPluginSig/kPluginDesc) is the argument
// triple goplane's NewPlugin stores and logs.

#include <cstring>
#include <memory>
#include <string>

#include "commands.h"
#include "configui.h"
#include "hid_manager.h"
#include "led_state.h"
#include "logger.h"
#include "plugin_manager.h"
#include "profile_loader.h"
#include "xplane_hooks.h"

#ifndef ZOAL_VERSION
#define ZOAL_VERSION "development"
#endif

namespace {

// Go: plugin.go:16 — extra.NewPlugin("zoal honeycomb - "+VERSION, ...) sets
// logging.PluginName and logs the banner. The name is the "%s" in the
// enable/disable log lines (plugin.go:28-39).
const std::string kPluginName = std::string("zoal honeycomb - ") + ZOAL_VERSION;
constexpr const char* kPluginSig = "com.github.x-z7a.zoal-honeycomb";
constexpr const char* kPluginDesc = "honeycomb bridge";

// ---------------------------------------------------------------------------
// Composition root — one instance; its constructor wires the hooks and
// creates the consumers. Member declaration order is the construction order;
// destruction runs in reverse member order.
// ---------------------------------------------------------------------------
struct CompositionRoot {
    // Go: xplane.NewXplaneLogger (plugin.go:14) — the production Logger whose
    // every write goes to X-Plane's Log.txt through XPLMDebugString. Constructing
    // it installs g_production_logger in xplane_hooks.cpp (the flight-loop
    // trampoline's prefixed error log needs the plugin name for that line).
    zoal::XplaneLogger logger{kPluginName};

    // Go: the LED register state (pkg/honeycomb's globals) — the send loop reads
    // it, the flight loop updates it.
    zoal::LedState leds;

    // Go: s.datarefs (xplane.go) — the DatarefAccessors over XPLM.
    const zoal::DatarefAccessors accessors = zoal::MakeDatarefAccessors();
    const zoal::CommandHooks command_hooks = zoal::MakeCommandHooks();
    const zoal::MenuHooks menu_hooks = zoal::MakeMenuHooks();

    // Go: profile.go's three service hooks (xplaneService methods). The loader
    // only calls the ones that are set.
    zoal::ProfileLoaderCallbacks loader_callbacks;
    // Go: s.resetTolissTrimCommand — called first by setupProfile (profile.go:97)
    // and from the message handler (xplane.go:110-113).
    // Go: flightLoop's goplane calls (pkg/xplane/flight_loop.go). Each hook
    // mirrors one Go call site.
    zoal::FlightLoopHooks flight_hooks;

    // The three objects the hooks reference before they exist (null until the
    // constructor assigns them; the lambdas capture `this` and read the members
    // at call time).
    std::unique_ptr<zoal::HidManager> bravo;
    std::unique_ptr<zoal::FlightLoop> loop;
    std::unique_ptr<zoal::Commands> commands;
    std::unique_ptr<zoal::ConfigUi> config_ui;  // created by on_plugin_start; null without a UI bundle
    std::unique_ptr<zoal::PluginManager> manager;

    CompositionRoot() {
        // Go: plugin.go:16 sets logging.PluginName; xplane.go:81 logs "Xplane SVC:
        // initializing" from NewXplaneService; goplane's extra.NewPlugin logs the
        // five banner lines. Same order, same bytes.
        logger.Info("Xplane SVC: initializing");
        logger.Info("================================================================");
        logger.Infof("Plugin %s initialized", kPluginName.c_str());
        logger.Info(std::string("  signature: ") + kPluginSig);
        logger.Info(std::string("  description: ") + kPluginDesc);
        logger.Info("================================================================");

        // Go: utilities.SpeakString — the "no plane-specific profile" warning.
        loader_callbacks.speak = [](const std::string& message) { zoal::SpeakString(message); };
        // Go: s.configUI.setActiveProfile
        loader_callbacks.set_active_profile = [this](const std::string& file, const std::string& name) {
            if (config_ui) config_ui->set_active_profile(file, name);
        };
        loader_callbacks.reset_toliss_trim_command = [this] {
            if (commands) {
                commands->reset_toliss_trim_command();
            }
        };

        // Go: honeycomb.BRAVO_CONNECTED — a plain global that starts true; a nil
        // service (hid_init failure) leaves it true (a Go quirk unreachable on the
        // C++ build: the vendored HIDAPI always initialises). Null here means
        // "no manager", i.e. disconnected.
        flight_hooks.bravo_connected = [this]() -> bool { return bravo ? bravo->bravo_connected() : false; };
        flight_hooks.set_profile_loaded = [this](bool v) {
            if (bravo) {
                bravo->set_profile_loaded(v);
            }
        };
        flight_hooks.try_load_profile = [this] {
            // Read the path at call time. Until on_plugin_start enables
            // XPLM_USE_NATIVE_PATHS, XPLMGetSystemPath returns an HFS path
            // ("Macintosh HD:Users:...") under which no profile exists. Go
            // overwrites s.pluginPath there for the same reason (plugin.go:50).
            return zoal::try_load_profile(accessors, logger, manager->plugin_path(), loader_callbacks,
                                          leds);
        };
        flight_hooks.find_command = command_hooks.find_command;
        flight_hooks.command_begin = command_hooks.command_begin;
        flight_hooks.command_end = command_hooks.command_end;
        flight_hooks.end_toliss_trim_command_if_idle = [this] {
            if (commands) {
                commands->end_toliss_trim_command_if_idle();
            }
        };

        // Go: s.flightLoop (xplane.go) — the flight-loop state machine. The hook
        // structs are copied by value into it, so they must be fully wired first.
        loop = std::make_unique<zoal::FlightLoop>(logger, leds, flight_hooks, accessors);

        // Go: the command handlers (cmd.go) — Commands owns the knob/AP/trim state
        // and the double-click timer thread.
        commands = std::make_unique<zoal::Commands>(logger, *loop, command_hooks, accessors);

        // Go: honeycomb.NewBravoService (bravo.go:111-146) — probes for the device,
        // logs, announces it over TTS when absent, and spawns the LED send loop.
        bravo = zoal::NewBravoService(logger, leds,
                                      [](const std::string& message) { zoal::SpeakString(message); });

        // Go: plugin.go's onPluginStart lifecycle hooks — enable_feature,
        // get_system path, register_flight_loop. Bound to the loop value above.
        const zoal::LifecycleHooks lifecycle_hooks = zoal::MakeLifecycleHooks(*loop);

        zoal::ConfigUiHooks config_hooks;
        config_hooks.start = [this](const std::string& plugin_path) {
            config_ui = zoal::ConfigUi::Start(logger, plugin_path, accessors, [this] { loop->reload_profile(); });
            return config_ui != nullptr;
        };
        config_hooks.toggle = [this] { config_ui->toggle(); };
        config_hooks.stop = [this] { config_ui->stop(); };

        // Go: plugin.go's xplaneService — the menu, the message handler, the
        // lifecycle. Destroyed first (reverse member order): it drives the
        // loop/commands/leds/hid pointers, so it must die while they are alive.
        manager = std::make_unique<zoal::PluginManager>(
            logger, kPluginName, menu_hooks, lifecycle_hooks,
            config_hooks, [this](bool on) { logger.set_debug(on); }, loop.get(), commands.get(), &leds,
            bravo.get());
    }
};

// Lives from XPluginStart to XPluginStop; destroyed in reverse member order
// (manager → commands → loop → bravo → ...). Deliberately not a static object:
// it starts and joins threads, opens the HID device and speaks, and on Windows
// static constructors and destructors run under the loader lock, where joining
// a thread or loading a DLL can deadlock. A plain pointer, so a process that
// exits without XPluginStop does not run it either.
CompositionRoot* root = nullptr;

void report_state(zoal::PluginState state) {
    if (root != nullptr) root->manager->on_plugin_state_changed(state);
}

}  // namespace

// ---------------------------------------------------------------------------
// The X-Plane entry points (Go: goplane's extra.XPlanePlugin.go). The
// signatures mirror the Go ones exactly (XPluginStart/Enable return 1; the
// rest are void).
// ---------------------------------------------------------------------------
#ifdef _WIN32
#define PLUGIN_API __declspec(dllexport)
#else
#define PLUGIN_API __attribute__((visibility("default")))
#endif

extern "C" {

// Go: XPluginStart — copies the identity into X-Plane's out buffers (goplane
// uses C.strcpy; mirror), then reports PluginStart.
PLUGIN_API int XPluginStart(char* out_name, char* out_sig, char* out_desc) {
    std::strcpy(out_name, kPluginName.c_str());
    std::strcpy(out_sig, kPluginSig);
    std::strcpy(out_desc, kPluginDesc);
    if (root == nullptr) root = new CompositionRoot;
    report_state(zoal::PluginState::Start);
    return 1;
}

// Go: XPluginEnable — reports PluginEnable.
PLUGIN_API int XPluginEnable() {
    report_state(zoal::PluginState::Enable);
    return 1;
}

// Go: XPluginDisable — reports PluginDisable.
PLUGIN_API void XPluginDisable() { report_state(zoal::PluginState::Disable); }

// Go: XPluginStop — reports PluginStop.
PLUGIN_API void XPluginStop() {
    report_state(zoal::PluginState::Stop);
    delete root;
    root = nullptr;
}

// Go: XPluginReceiveMessage — dispatches X-Plane's plugin messages. Only
// MSG_PLANE_LOADED (102) is handled, mirroring xplane.go's messageHandler.
// The plugin id and the message payload are unused (Go keeps them only to
// build its Message struct; the handler reads neither).
PLUGIN_API void XPluginReceiveMessage(int, int message_id, void*) {
    if (root != nullptr) root->manager->on_message(message_id);
}

}  // extern "C"