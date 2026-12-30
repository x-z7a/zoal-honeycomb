#pragma once
//
// Migration step 10 of docs/migration-cgo-bridge.md — the C++ twin of
// pkg/xplane/cmd.go: the X-Plane command handlers for the Bravo's rotary
// encoders (knob acceleration), AP mode selection, trim wheels (including the
// ToLiss hold path), and the AP button single/double-click detection.
//
// Mapping (cmd.go → here):
//
//   doubleClickThreshold + the const block     → file-local constants (commands.cpp)
//   nextKnobFastStreak                          → zoal::next_knob_fast_streak
//   knobMultiplier                                → zoal::knob_multiplier
//   (*xplaneService).changeApValue             → Commands::change_ap_value
//   (*xplaneService).changeAPMode                → Commands::change_ap_mode
//   (*xplaneService).adjust                      → Commands::adjust (private)
//   (*xplaneService).setupKnobsCmds             → Commands::setup_knobs_cmds
//   (*xplaneService).setupApCmds                 → Commands::setup_ap_cmds
//   (*xplaneService).setupTrimCmds               → Commands::setup_trim_cmds
//   (*xplaneService).trimWheelConfig              → Commands::trim_wheel_config (private)
//   (*xplaneService).trimPressed                → Commands::trim_pressed
//   (*xplaneService).usesTolissTrimHold           → Commands::uses_toliss_trim_hold
//   (*xplaneService).beginOrRefreshTolissTrimCmd → Commands::begin_or_refresh_toliss_trim_command (private)
//   (*xplaneService).endTolissTrimCommandIfIdle → Commands::end_toliss_trim_command_if_idle
//   (*xplaneService).resetTolissTrimCommand     → Commands::reset_toliss_trim_command
//   (*xplaneService).endTolissTrimCommandLocked → Commands::end_toliss_trim_command_locked (private)
//   (*xplaneService).apPressed                   → Commands::ap_pressed
//   (*xplaneService).getButtonCommands           → Commands::get_button_commands (private)
//   (*xplaneService).handleClick                 → Commands::handle_click (private)
//   s.apSelector / knobFastStreak / lastKnobTime /
//   lastKnobDirection / lastTrimTime / toliss* /
//   clickTimers / lastClickTime                  → Commands members
//
// The X-Plane seam: every goplane call (FindCommand, CommandOnce,
// CommandBegin/End, CreateCommand, RegisterCommandHandler) and every dataref
// read/write goes through CommandHooks + DatarefAccessors, so headless tests
// inject fakes and the real XPLM-backed ones are wired at step 12. Like
// FlightLoopHooks, every hook is optional; a null hook is skipped (Go's
// equivalents are always present on the service).
//
// Ownership and lifetime (documented in the class):
//   - Commands holds FlightLoop&; the plugin manager (step 12) must destroy
//     Commands BEFORE the FlightLoop it references. The destructor stops and
//     joins the double-click timer thread, so no callback can outlive it.
//   - The double-click timer is a dedicated thread (the Go time.AfterFunc
//     equivalent). Pending single-clicks are DROPPED on destruction — Go's
//     timers would fire into the void after plugin stop (the queue is never
//     drained again), the same observable outcome.
//   - Clock split: the injectable now_ms_ clock drives the knob streak and the
//     trim-wheel elapsed math (tests inject one; the default is integer-ms
//     steady_clock). The timer thread uses the REAL steady clock for its
//     deadlines — it must wake on its own regardless of the injected clock.
//     Go's wall-clock time.Now() sits in between; the granularity difference
//     (sub-ms) is invisible at the ms scale both sides use.
//
// Deliberate differences from the Go side (each documented at its point of
// use):
//   - change_ap_value guards a nil profile (Go panics there; goplane recovers,
//     logs, and returns 0 — the same observable outcome: no action). The guard
//     sits AFTER the Increase/Decrease log to mirror Go's log-then-dereference
//     sequence.
//   - adjust() logs and returns when `commands` has no entry for the direction
//     (Go panics at Commands[0]/[1] and goplane recovers); an empty list is
//     treated as no commands.
//   - A single click uses the profile that was active when the button was
//     pressed; Go looks it up when the double-click timer fires.
//   - The double-click wait comes from the profile's
//     data.double_click_threshold_ms (default 300 ms); Go hardcoded it.
//   - getButtonCommands skips Go's unreachable `if btn == nil` dead code.
//   - go_trim/go_lower are ASCII-only copies of Go's Unicode-aware strings
//     helpers; non-ASCII trim/lower inputs differ (author-controlled input).
//
// Mirrored quirks (kept on purpose so both sides behave identically):
//   - adjust()'s type dispatch switches on the RAW type bits with exact
//     equality and no default case — combined bits (e.g. Int|Float) fall
//     through silently. It must NOT use resolve_dataref_type (that is the
//     bitwise-& dispatch of dataValue in utils.go).
//   - The TypeInt knob-dataref log prints Go's fmt badVerb — "%!f(int=%d)" —
//     because Go's format string uses %f with int operands. Mirrored literally
//     with printf's %% escapes.
//   - lastClickTime (last_click_time_) is write-only dead state in Go; mirrored
//     as a written-never-read member.
//   - change_ap_mode updates the selector on every phase (no phase check in
//     Go), not just End.

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "condition_eval.h"
#include "flight_loop.h"
#include "logger.h"
#include "types.h"

namespace zoal {

// goplane's xplm/utilities.CommandPhase (Phase_CommandBegin=0,
// Phase_CommandContinue=1, Phase_CommandEnd=2).
enum class CommandPhase { Begin = 0, Continue = 1, End = 2 };

// The X-Plane command-handler seam (Go: utilities.CommandCallback —
// func(command CommandRef, phase CommandPhase, ref interface{}) int).
using CommandHandler = std::function<int(void*, CommandPhase, const std::string&)>;

// The command-creation/registration seam (Go: utilities.CreateCommand /
// RegisterCommandHandler). All optional; a null hook is skipped. Step 12 wires
// the real XPLM-backed ones.
struct CommandHooks {
    // Go: utilities.FindCommand — nullptr when not found.
    std::function<void*(const std::string&)> find_command;
    // Go: utilities.CommandOnce / CommandBegin / CommandEnd.
    std::function<void(void*)> command_once;
    std::function<void(void*)> command_begin;
    std::function<void(void*)> command_end;
    // Go: utilities.CreateCommand(name, description).
    std::function<void*(const std::string&, const std::string&)> create_command;
    // Go: utilities.RegisterCommandHandler(command, callback, hold, ref).
    std::function<void(void*, CommandHandler, bool, const std::string&)> register_command_handler;
};

// Go: (*xplaneService).trimWheelConfig returns (string, string, float64,
// int64) — bundled here.
struct TrimWheelConfig {
    std::string up_command;
    std::string down_command;
    double sensitivity;
    int64_t window_ms;
};

// Go: cmd.go nextKnobFastStreak. The timestamps are the injectable clock's
// integer ms (0 is the zero-time sentinel — Go's time.Time zero).
int next_knob_fast_streak(int streak, int64_t last_time, int64_t now, int last_direction, int direction);

// Go: cmd.go knobMultiplier.
double knob_multiplier(int streak);

// The default acceleration: only the gap since the previous click counts, and
// altitude is sped up further.
double classic_knob_multiplier(int64_t last_time, int64_t now, const std::string& ap_mode);

// Go: (*xplaneService) — the command-handler state and behavior. The plugin
// manager (step 12) owns one instance and installs the handlers registered by
// setup_knobs_cmds/setup_ap_cmds/setup_trim_cmds as X-Plane command callbacks.
class Commands {
public:
    Commands(Logger& logger, FlightLoop& flight_loop, const CommandHooks& hooks,
             const DatarefAccessors& accessors, std::function<int64_t()> now_ms = nullptr);
    ~Commands();

    // Go: setupKnobsCmds / setupApCmds / setupTrimCmds — create the X-Plane
    // commands and install the handlers. Step 12 calls these at plugin start.
    void setup_knobs_cmds();
    void setup_ap_cmds();
    void setup_trim_cmds();

    // The X-Plane command handlers (Go: cmd.go's methods). Public so the tests
    // drive them directly; step 12 installs them as X-Plane command callbacks.
    int change_ap_value(void* command, CommandPhase phase, const std::string& ref);
    int change_ap_mode(void* command, CommandPhase phase, const std::string& ref);
    int trim_pressed(void* command, CommandPhase phase, const std::string& ref);
    int ap_pressed(void* command, CommandPhase phase, const std::string& ref);

    // Go: s.endTolissTrimCommandIfIdle — the flight loop calls it every tick
    // (flight_loop.cpp's tick hook).
    void end_toliss_trim_command_if_idle();
    // Go: s.resetTolissTrimCommand — called on plane load (Go callers:
    // profile.go:97, plugin.go:84, xplane.go's messageHandler).
    void reset_toliss_trim_command();
    // Go: s.usesTolissTrimHold — public since step 12: the plugin manager's
    // on_plugin_stop (plugin.go:83) checks it before resetting the trim
    // command.
    bool uses_toliss_trim_hold();

    // Picks the knob acceleration: classic (default) or smooth (from 2.0.2).
    void set_smooth_knobs(bool on) { smooth_knobs_ = on; }

private:
    void adjust(const KnobProfile& my_profile, int direction, double multiplier, double step);
    TrimWheelConfig trim_wheel_config();
    void begin_or_refresh_toliss_trim_command(const std::string& cmd_str);
    void end_toliss_trim_command_locked(const std::string& reason);
    // The profile's data.double_click_threshold_ms, else the 300 ms default.
    int64_t double_click_threshold_ms();
    std::vector<Command> get_button_commands(const std::string& ref, bool double_click);
    void handle_click(const std::string& ref, bool double_click, const std::vector<Command>& cmds);
    void timer_loop();

    // Go: s.clickTimers entry — the deadline the timer thread fires on (real
    // steady-clock ms) and the click's timestamp for the log line (the
    // injectable clock's ms; Go logs the captured time.Time).
    struct ClickEntry {
        int64_t deadline_ms;
        int64_t click_ms;
        std::vector<Command> single_click;  // copied at press time, see ap_pressed
    };

    Logger& logger_;
    FlightLoop& flight_loop_;
    CommandHooks hooks_;
    DatarefAccessors accessors_;
    std::function<int64_t()> now_ms_;  // injectable clock; default integer-ms steady_clock

    // Go: s.apSelector — the selected AP mode ("ias"/"alt"/"vs"/"hdg"/"crs"
    // or ""). change_ap_mode sets it; change_ap_value reads it.
    std::string ap_selector_;
    // Go: s.knobFastStreak / s.lastKnobTime / s.lastKnobDirection.
    int knob_fast_streak_ = 0;
    bool smooth_knobs_ = false;
    int64_t last_knob_time_ = 0;  // 0 = Go's zero time.Time
    int last_knob_direction_ = 0;
    // Go: s.lastTrimTime.
    int64_t last_trim_time_ = 0;  // 0 = Go's zero time.Time
    // Go: s.tolissTrimMu / tolissTrimCmd / tolissTrimInput.
    mutable std::mutex toliss_trim_mu_;
    std::string toliss_trim_cmd_;
    int64_t toliss_trim_input_ = 0;  // 0 = Go's zero time.Time; injectable-clock ms
    // Go: s.clickTimers / s.lastClickTime / s.mutex.
    std::mutex click_mu_;
    std::condition_variable click_cv_;
    std::map<std::string, ClickEntry> click_deadlines_;  // Go: s.clickTimers
    std::map<std::string, int64_t> last_click_time_;     // Go: s.lastClickTime (write-only dead state)
    // The double-click timer thread (Go: time.AfterFunc).
    std::thread timer_thread_;
    std::atomic<bool> timer_stop_{false};
};

}  // namespace zoal