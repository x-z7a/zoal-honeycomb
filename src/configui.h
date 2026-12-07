#pragma once
//
// Migration step 13 of docs/migration-cgo-bridge.md — the in-sim configurator
// window: the React app (frontend/) in an X-Plane browser window, through
// SkyScript's C API. C++ twin of pkg/xplane/configui.go; the message handlers
// live in config_api.h.
//
// Everything here runs on X-Plane's main thread. Needs SkyScript and XPLM at
// link time, so the makefile keeps it out of the headless test binaries.

#include <array>
#include <functional>
#include <memory>
#include <string>

#include "config_api.h"

namespace zoal {

class ConfigUi {
public:
    // Initializes SkyScript and creates the (hidden) window. Returns null when
    // the UI bundle is missing or the window cannot be created; the hardware
    // side runs normally without it.
    static std::unique_ptr<ConfigUi> Start(Logger& logger, const std::string& plugin_path,
                                           const DatarefAccessors& accessors,
                                           std::function<void()> on_profiles_changed);

    ConfigUi(const ConfigUi&) = delete;
    ConfigUi& operator=(const ConfigUi&) = delete;

    void toggle();
    // Call from XPluginStop, before the object is destroyed.
    void stop();
    // Tells an open page which profile is in use, so the sidebar can mark it.
    void set_active_profile(const std::string& file, const std::string& name);

private:
    ConfigUi(Logger& logger, const std::string& plugin_path, const DatarefAccessors& accessors,
             std::function<void()> on_profiles_changed, void* app);

    static void OnMessage(const char* channel, const char* payload, char** out_response, char** out_error,
                          void* user_data);
    static float ClampLoop(float, float, int, void* refcon);
    void clamp();

    ConfigApi api_;
    void* app_;  // SkyScriptApp
    bool stopped_ = false;
    // The window rectangle (left, top, right, bottom) at the previous check.
    // The window is only moved once it has stopped moving, so the clamp does
    // not fight X-Plane mid-drag.
    std::array<int, 4> last_geometry_{};
};

}  // namespace zoal
