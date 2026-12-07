#pragma once
//
// Migration step 9 of docs/migration-cgo-bridge.md — the C++ twin of
// pkg/xplane/flight_loop.go: the ~100ms X-Plane flight loop that drives LED
// updates and command processing. This is the core runtime loop; in the real
// plugin it is registered via XPLMRegisterFlightLoopCallback (step 12).
//
// Mapping (flight_loop.go → here):
//
//   (*xplaneService).flightLoop      → FlightLoop::tick
//   (*xplaneService).updateLeds      → FlightLoop::update_leds (private)
//   (*xplaneService).updateGearLEDs  → FlightLoop::update_gear_leds (private)
//   commandState (xplane.go)          → zoal::CommandState
//   s.cmdEventQueue (+ cmdEventQueueMu) → FlightLoop::queue_command (the fill
//                                      side; cmd.go's handleClick appends here
//                                      at step 10, the flight loop drains it)
//
// The loop-owned state lives here (Go's xplaneService fields that
// flight_loop.go reads and writes): the profile (std::optional<Profile>),
// last_counter, global_time, the command queue + its mutex, and the
// command-states map. Everything else on the service (ap selector, knob
// timers, toliss-trim state, button double-click detection) belongs to the
// file that owns it and lands with steps 10-13.
//
// Every XPLM/goplane dependency goes through the FlightLoopHooks seam — the
// migration plan's "function pointers" — so headless tests inject fakes and
// the real XPLM-backed ones are wired at step 12. Like ProfileLoaderCallbacks,
// every hook is optional; a null hook is skipped (Go's equivalents are always
// present on the service).
//
// Deliberate differences from the Go side (each documented at its point of
// use):
//   - tick drops Go's elapsedTimeSinceLastFlightLoop and ref parameters — the
//     Go body never reads them.
//   - The GEAR dataref path: Go indexes Datarefs[0] after a nil check that a
//     `datarefs: []` profile defeats (yaml.v3 gives an empty non-nil slice),
//     panicking there; C++ guards with empty() and skips. The same guard also
//     covers the nil-vs-empty distinction for the other LED fields: Go's nil
//     check lets `datarefs: []` through to "Condition not OK for LED" (non-GEAR)
//     or the panic (GEAR), while C++'s vector cannot tell nil from empty and
//     skips both. Author-controlled input; unreachable for the shipped profiles.
//   - update_gear_leds logs and skips a gear array that is too short; Go panics
//     on the index and goplane recovers.
//   - The nil-section guards (conditions/leds/metadata) are defensive: Go's
//     setupProfile fills them, so they are unreachable after a load on both
//     sides.
//
// Mirrored quirks (kept on purpose so both sides behave identically):
//   - The duplicate-command warning sets start_time = -9999, which makes the
//     end loop end that command in the same tick.
//   - The command-states map is iterated in sorted order here (Go: randomized
//     map order); each matching entry is ended and deleted independently, so
//     the observable behavior is identical.
//   - "Condition not OK for LED: %s" logs the Go UPPERCASE field name (the
//     reflect name), not the C++ member name.

#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "condition_eval.h"
#include "led_state.h"
#include "logger.h"
#include "profile_loader.h"
#include "types.h"

namespace zoal {

// Go: xplane.go commandState — the flight loop's per-command hold timer.
struct CommandState {
    double start_time;  // Go: startTime float64
    bool active;
};

// The service hooks the flight loop reaches through. All optional; a null hook
// is skipped (Go's equivalents are always present on the service). Step 12
// wires the real XPLM-backed ones.
struct FlightLoopHooks {
    // Go: honeycomb.BRAVO_CONNECTED read (HidManager owns it).
    std::function<bool()> bravo_connected;
    // Go: honeycomb.PROFILE_LOADED write (HidManager owns it).
    std::function<void(bool)> set_profile_loaded;
    // Go: s.tryLoadProfile — the reload path when the profile is nil. The
    // flight loop keeps result.profile when error is unset and clears the
    // profile otherwise (Go: s.profile = nil on error).
    std::function<ProfileLoadResult()> try_load_profile;
    // Go: utilities.FindCommand — nullptr when not found.
    std::function<void*(const std::string&)> find_command;
    // Go: utilities.CommandBegin / CommandEnd.
    std::function<void(void*)> command_begin;
    std::function<void(void*)> command_end;
    // Go: s.endTolissTrimCommandIfIdle (cmd.go, step 10).
    std::function<void()> end_toliss_trim_command_if_idle;
};

// Go: (*xplaneService) flight-loop state and behavior. The class owns the
// loop's state; the plugin manager (step 12) owns one instance and registers
// tick() as the X-Plane callback.
class FlightLoop {
public:
    FlightLoop(Logger& logger, LedState& leds, const FlightLoopHooks& hooks,
               const DatarefAccessors& accessors);

    // Go: (*xplaneService).flightLoop — the ~100ms X-Plane flight loop body.
    // Returns the Go float32: 0 when disconnected, 1 when the nil-profile
    // reload failed, 0.1 otherwise. Go's elapsedTimeSinceLastFlightLoop and ref
    // parameters are dropped — the Go body never reads them.
    float tick(float elapsed_since_last_call, int counter);

    // Go: (*xplaneService).reloadProfile — re-read the active profile now. The
    // configurator calls it after a save, create, delete or reload.
    void reload_profile();

    // Go: cmd.go's handleClick appends the command string to s.cmdEventQueue
    // under s.cmdEventQueueMu (step 10 fills the queue; the flight loop drains
    // it every tick).
    void queue_command(const std::string& cmd_str);

    // The loop-owned profile (Go: s.profile). Step 10's cmd.go reads the
    // button/knob/trim-wheel sections from it; step 12's plugin manager owns
    // the object.
    std::optional<Profile>& profile() { return profile_; }
    const std::optional<Profile>& profile() const { return profile_; }

    // Loop state, exposed for tests and for the step 12 plugin manager.
    double global_time() const { return global_time_; }
    int last_counter() const { return last_counter_; }

private:
    void update_leds();
    void update_gear_leds(const std::vector<double>& output);

    Logger& logger_;
    LedState& leds_;
    FlightLoopHooks hooks_;
    DatarefAccessors accessors_;
    std::optional<Profile> profile_;
    int last_counter_ = 0;        // Go: s.lastCounter
    double global_time_ = 0.0;    // Go: s.globalTime
    std::vector<std::string> cmd_event_queue_;  // Go: s.cmdEventQueue
    std::mutex cmd_queue_mu_;     // Go: s.cmdEventQueueMu
    std::map<std::string, CommandState> command_states_;  // Go: s.commandStates
};

}  // namespace zoal