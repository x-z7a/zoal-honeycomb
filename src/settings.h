#pragma once
//
// Plugin-wide user settings, kept outside the plugin folder so updates never
// touch them: <X-Plane>/Output/preferences/zoal_honeycomb.cfg, one
// "key = value" per line. Paths are UTF-8.

#include <optional>
#include <string>

namespace zoal {

struct Settings {
    // knob_acceleration = classic | smooth. Classic (the default) goes by the
    // time between clicks; smooth is the streak-based one from 2.0.2, for people
    // whose knob jumps.
    bool smooth_knobs = false;
};

std::string settings_path(const std::string& system_path);

// A missing file or an unknown value gives the defaults.
Settings load_settings(const std::string& path);

// Returns an error text, or nullopt on success.
std::optional<std::string> save_settings(const std::string& path, const Settings& settings);

}  // namespace zoal
