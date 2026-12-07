#pragma once
//
// Migration step 13 of docs/migration-cgo-bridge.md — the message API behind
// the in-sim configurator: the handlers of pkg/xplane/configui.go, without the
// window. It has no SkyScript or XPLM dependency, so it is tested headless;
// src/configui.cpp connects it to the SkyScript window.
//
// The frontend (frontend/src/api.ts) calls skyscript.postMessage(<method>,
// [args...]); handle() answers with the method's JSON result. The JSON matches
// what Go's encoding/json produces for pkg.Profile and profilestore.Status.

#include <functional>
#include <string>
#include <vector>

#include "condition_eval.h"
#include "logger.h"
#include "profile_store.h"
#include "types.h"

namespace zoal {

std::string json_string(const std::string& text);
std::string profile_json(const Profile& profile);

// "file://" URL for an absolute path with '/' separators, percent-encoded
// (X-Plane's folder has a space).
std::string file_url(const std::string& path);

class ConfigApi {
public:
    // on_profiles_changed runs after a save, create, delete or reload, so the
    // hardware side picks up the edit right away.
    ConfigApi(Logger& logger, const std::string& plugin_path, const DatarefAccessors& accessors,
              std::function<void()> on_profiles_changed);

    struct Reply {
        bool ok;
        std::string body;  // JSON result, or the error text when !ok
    };

    static const std::vector<std::string>& methods();
    // payload is the JSON array of the method's arguments. Never throws.
    Reply handle(const std::string& method, const std::string& payload);

    // Reread the profile folders; a failure is logged and shown via the status.
    void reload();

    // Record the profile the hardware side just loaded. Returns the JSON
    // payload for the page's "activeProfileChanged" message.
    std::string set_active_profile(const std::string& file, const std::string& name);

private:
    Reply dispatch(const std::string& method, const std::string& payload);
    void profiles_changed();
    std::string dataref_value_json(const std::string& name);

    Logger& logger_;
    DatarefAccessors accessors_;
    Store store_;
    std::function<void()> on_profiles_changed_;
    std::string active_json_;
};

}  // namespace zoal
