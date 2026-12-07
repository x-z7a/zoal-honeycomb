#pragma once
//
// Migration step 7 of docs/migration-cgo-bridge.md — the C++ twin of
// pkg/xplane/profile.go: YAML profile loading (yaml-cpp replaces
// gopkg.in/yaml.v3), IACO/UI-name matching, and profile setup.
//
// Shape of the Go API vs. this one:
//   - Go methods hang off *xplaneService (s.pluginPath, s.Logger, s.profile,
//     s.configUI, s.resetTolissTrimCommand). The C++ free functions take the
//     same state explicitly: plugin_path, logger, the DatarefAccessors seam,
//     and ProfileLoaderCallbacks for the three service hooks. reload_profile
//     (profile.go:162) is FlightLoop::reload_profile.
//   - loadProfileElement (profile.go:293) type-asserts an interface{}; the
//     C++ types are static, so its four "-- Loading ..." log lines are
//     emitted at the explicit section-iteration sites instead, and its
//     "Field %s is not of a known type" error is unreachable.
//   - Go's reflect-based rangeStruct walks fields in declaration order and
//     leaves a field at its previous value when its loader errors; the C++
//     section loops iterate the fields explicitly in the same order with the
//     same keep-previous-value-on-error rule (a backup copy per field).
//
// Quirks mirrored from the Go side (each documented at its point of use):
//   - try_load_profile's panic-recover: Go's deferred recover catches panics
//     but its return value is discarded (unnamed results), so a recovered
//     panic surfaces only as a log line and the function returns nil.
//   - load_condition_profile: the "---- No datarefs specified" line fires on
//     an empty vector where Go fires it on a nil slice (std::vector cannot
//     tell them apart — visible only for `datarefs: []` profiles).
//   - yaml-cpp's error text differs from yaml.v3's for malformed files; both
//     sides log it and skip the file, so only the log line differs.
//   - A YAML scalar where a sequence/map is expected yields an empty section
//     in yaml-cpp but a hard error in yaml.v3; the section parsers throw here
//     to keep the skip-the-file outcome identical.

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "condition_eval.h"
#include "led_state.h"
#include "logger.h"
#include "types.h"

namespace YAML {
class Node;
}

namespace zoal {

// The result of loading a profile file — the C++ counterpart of Go's
// (pkg.Profile, string, error). error carries the Go error text.
struct ProfileLoadResult {
    Profile profile;
    std::string file;  // cleaned path the profile was read from; "" when none
    std::optional<std::string> error;
};

// Migration step 8: the single YAML-text entry point for the profile store —
// the C++ twin of yaml.Unmarshal into a pkg.Profile. Throws
// YAML::ParserException on malformed input; the store wraps that into its
// "YAML syntax error: %v" / "failed to parse template %q: %w" texts.
Profile parse_profile_text(const std::string& yaml_text);
// The same for an already parsed document (the configurator's JSON).
Profile parse_profile_node(const YAML::Node& root);

// The service hooks try_load_profile reaches through the Go side's
// xplaneService. All are optional here — the step 12 plugin manager wires the
// real ones; tests inject spies.
struct ProfileLoaderCallbacks {
    // Go: s.resetTolissTrimCommand (called first by setupProfile).
    std::function<void()> reset_toliss_trim_command;
    // Go: s.configUI.setActiveProfile (called with the profile file path and
    // its metadata name, so the configurator can mark the active file).
    std::function<void(const std::string& file, const std::string& name)> set_active_profile;
    // Go: utilities.SpeakString (the "no plane-specific profile" warning).
    std::function<void(const std::string& message)> speak;
};

// Go: profile.go (*xplaneService).loadProfile — reads <airplaneConfig>.yaml
// from "user profiles" first, then "profiles", and returns it with the cleaned
// path it was read from. The Go error text is mirrored verbatim.
ProfileLoadResult load_profile(const std::string& airplane_config,
                               const std::filesystem::path& plugin_path, Logger& logger);

// Go: profile.go (*xplaneService).loadDatarefProfile — resolves each entry's
// dataref handle, storing only found handles. Always succeeds (nil error).
void load_dataref_profile(const std::string& field_name, DatarefProfile& profile,
                          const DatarefAccessors& accessors, Logger& logger);

// Go: profile.go (*xplaneService).loadConditionProfile — resolves handles,
// validates the operator, normalizes the threshold, and fills
// ConditionProfile::compiled (the replacement for the per-entry expr-lang
// program). Returns the Go error text on failure; the error aborts the
// section, exactly as rangeStruct does on the Go side.
std::optional<std::string> load_condition_profile(const std::string& field_name,
                                                  ConditionProfile& profile,
                                                  const DatarefAccessors& accessors, Logger& logger);

// Go: profile.go (*xplaneService).loadLedProfile — loadConditionProfile plus
// the On/Off closure pair from assignOnAndOffFuncs.
std::optional<std::string> load_led_profile(const std::string& field_name, LEDProfile& profile,
                                            const DatarefAccessors& accessors, Logger& logger,
                                            LedState& leds);

// Go: profile.go (*xplaneService).setupProfile — fills missing sections,
// loads the four reflect-walked sections (LEDs, Datas, Knobs, Conditions),
// logs the outcome, and returns the Go error text ("Loaded profile with
// errors") when a section failed. The Go version stores the filled profile on
// the service; the C++ caller keeps it (try_load_profile returns it).
std::optional<std::string> setup_profile(Profile& profile, const DatarefAccessors& accessors,
                                          Logger& logger, const ProfileLoaderCallbacks& callbacks,
                                          LedState& leds);

// Go: profile.go (*xplaneService).tryLoadProfile — the orchestration: IACO
// lookup, default-profile fallback, UI-name selector scan, setup. Returns the
// filled profile (metadata name included) and the setup error; the Go side
// stashes it on s.profile, the C++ caller keeps it.
ProfileLoadResult try_load_profile(const DatarefAccessors& accessors, Logger& logger,
                                   const std::filesystem::path& plugin_path,
                                   const ProfileLoaderCallbacks& callbacks, LedState& leds);

}  // namespace zoal