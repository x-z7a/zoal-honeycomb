// Unit tests for src/commands.h — the C++ twin of pkg/xplane/cmd.go.
//
// Plain asserts, no framework; built and run by `make test`.
// The behaviours under test are the ones the Go side guarantees:
//
//   * the knob acceleration functions mirror pkg/xplane/knob_test.go exactly
//     (the C++ clock starts at 1_000_000 ms — Go's time.Unix(1000, 0) — so
//     the 0-sentinel, Go's zero time.Time, never collides)
//   * change_ap_value: mode selection, the float32 arithmetic, the
//     exact-equality type switch, Go's "%!f(int=" badVerb mirror, the
//     nil-profile guard, and the Data-section step lookup
//   * change_ap_mode updates the selector on every phase (no phase check)
//   * trim_pressed: multiplier decay, clamping, the unknown-ref warning, the
//     ToLiss hold path (begin / direction switch / idle end / reset)
//   * ap_pressed: double-click fires immediately; single-click fires from the
//     timer thread after the threshold
//   * setup_*_cmds create the exact command names and refs

#include "commands.h"
#include "test_logger.h"

#include <cassert>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using zoal_test::CapturingLogger;

// The knob-test clock: Go's time.Unix(1000, 0) is 1_000_000 ms — the C++
// tests start there so the 0-sentinel (Go's zero time.Time) never collides.
constexpr int64_t k_test_clock_start = 1000000;

std::vector<int> repeat(int v, int n) { return std::vector<int>(n, v); }

// Mirrors pkg/xplane/knob_test.go's simulateKnob: feed clicks with the given
// gaps (ms) and directions through the acceleration logic, return the
// multiplier applied to each click.
std::vector<double> simulate_knob(const std::vector<int>& gaps, const std::vector<int>& dirs) {
    int streak = 0;
    int last_direction = 0;
    int64_t last_time = 0;
    int64_t now = k_test_clock_start;
    std::vector<double> out;
    for (std::size_t i = 0; i < gaps.size(); i++) {
        now += gaps[i];
        streak = zoal::next_knob_fast_streak(streak, last_time, now, last_direction, dirs[i]);
        out.push_back(zoal::knob_multiplier(streak));
        last_time = now;
        last_direction = dirs[i];
    }
    return out;
}

// Fake dataref table (same shape as flight_loop_test.cpp's): name → handle,
// handle → type bits / scalar value. The WRITE side (set_float / set_int) is
// captured per handle for assertions.
struct FakeDatarefs {
    std::map<std::string, void*> by_name;
    std::map<void*, int> type_bits;
    std::map<void*, double> scalars;
    std::map<void*, std::vector<double>> float_writes;  // every write, in order
    std::map<void*, std::vector<int>> int_writes;       // every write, in order

    static void* handle(int n) { return reinterpret_cast<void*>(static_cast<std::uintptr_t>(n)); }

    zoal::DatarefAccessors accessors() {
        zoal::DatarefAccessors a;
        a.find_dataref = [this](const std::string& name) {
            const auto it = by_name.find(name);
            return it == by_name.end() ? nullptr : it->second;
        };
        a.get_types = [this](void* d) {
            const auto it = type_bits.find(d);
            return it == type_bits.end() ? 0 : it->second;
        };
        a.get_float = [this](void* d) {
            const auto it = scalars.find(d);
            return it == scalars.end() ? 0.0 : it->second;
        };
        a.get_int = a.get_float;
        a.get_double = a.get_float;
        a.set_float = [this](void* d, double v) { float_writes[d].push_back(v); };
        a.set_int = [this](void* d, int v) { int_writes[d].push_back(v); };
        return a;
    }
};

// CommandHooks spy: records created commands, registered handler refs, and
// every FindCommand/CommandOnce/CommandBegin/CommandEnd call in order. The
// hooks capture `this`, so a spy must outlive the Commands built from it.
struct CommandSpy {
    std::map<std::string, void*> by_name;
    std::map<void*, std::string> names;
    std::vector<std::string> created;       // "name|description"
    std::vector<std::string> registered;   // handler refs, in order
    std::vector<std::string> find_calls;   // FindCommand names, in order
    std::vector<std::string> once_calls;   // CommandOnce names, in order
    std::vector<std::string> begin_calls;  // CommandBegin names, in order
    std::vector<std::string> end_calls;    // CommandEnd names, in order

    static void* handle(int n) { return reinterpret_cast<void*>(static_cast<std::uintptr_t>(n)); }

    // Pre-seed a command name so FindCommand resolves it — the real FindCommand
    // queries the X-Plane command registry, which only contains commands the
    // plugin created. Tests that assert on command_once/begin/end names seed
    // the names the handlers look up.
    void* seed(const std::string& name) {
        const auto existing = by_name.find(name);
        if (existing != by_name.end()) return existing->second;
        void* cmd = handle(static_cast<int>(by_name.size()) + 1);
        by_name[name] = cmd;
        names[cmd] = name;
        return cmd;
    }

    zoal::CommandHooks hooks() {
        zoal::CommandHooks h;
        h.find_command = [this](const std::string& name) {
            find_calls.push_back(name);
            const auto it = by_name.find(name);
            return it == by_name.end() ? nullptr : it->second;
        };
        h.command_once = [this](void* c) { once_calls.push_back(name_of(c)); };
        h.command_begin = [this](void* c) { begin_calls.push_back(name_of(c)); };
        h.command_end = [this](void* c) { end_calls.push_back(name_of(c)); };
        h.create_command = [this](const std::string& name, const std::string& desc) {
            created.push_back(name + "|" + desc);
            void* cmd = handle(static_cast<int>(by_name.size()) + 1);
            by_name[name] = cmd;
            names[cmd] = name;
            return cmd;
        };
        h.register_command_handler = [this](void*, zoal::CommandHandler, bool, const std::string& ref) {
            registered.push_back(ref);
        };
        return h;
    }

    std::string name_of(void* c) {
        const auto it = names.find(c);
        return it == names.end() ? "<unknown>" : it->second;
    }
};

bool contains(const std::vector<std::string>& msgs, const std::string& needle) {
    for (const std::string& m : msgs) {
        if (m.find(needle) != std::string::npos) return true;
    }
    return false;
}

// A KnobProfile with `datarefs` and `commands` filled from name lists.
zoal::KnobProfile make_knob(std::vector<std::string> datarefs, std::vector<std::string> commands) {
    zoal::KnobProfile p;
    for (const std::string& d : datarefs) p.datarefs.push_back(zoal::Dataref{d, nullptr, 0});
    for (const std::string& c : commands) p.commands.push_back(zoal::Command{c, nullptr});
    return p;
}

// The test fixture: logger + fake datarefs + command spy + an empty flight
// loop (a profile holder) + an injectable clock starting at 1_000_000 ms.
struct Fixture {
    CapturingLogger logger;
    zoal::LedState leds;
    FakeDatarefs fake;
    CommandSpy spy;
    zoal::FlightLoop loop{logger, leds, zoal::FlightLoopHooks{}, fake.accessors()};
    int64_t clock_ms = k_test_clock_start;
    std::function<int64_t()> clock = [this] { return clock_ms; };
    zoal::Commands cmds{logger, loop, spy.hooks(), fake.accessors(), clock};

    // Register a float or int dataref in the fake table.
    void* add(const std::string& name, int type_bits_value, double value) {
        void* h = FakeDatarefs::handle(static_cast<int>(fake.by_name.size()) + 1);
        fake.by_name[name] = h;
        fake.type_bits[h] = type_bits_value;
        fake.scalars[h] = value;
        return h;
    }
};

// ---------------------------------------------------------------------------
// Knob acceleration (mirrors pkg/xplane/knob_test.go)
// ---------------------------------------------------------------------------

void test_classic_knob_multiplier() {
    struct Case { int gap; double hdg; double alt; };
    for (const Case& c : {Case{0, 5, 25}, {99, 5, 25}, {100, 3, 6}, {199, 3, 6}, {200, 1, 1}, {5000, 1, 1}}) {
        assert(zoal::classic_knob_multiplier(1000, 1000 + c.gap, "hdg") == c.hdg);
        assert(zoal::classic_knob_multiplier(1000, 1000 + c.gap, "alt") == c.alt);
    }
    assert(zoal::classic_knob_multiplier(0, 50, "alt") == 1.0);  // first click
}

void test_knob_slow_turn_is_always_one_unit() {
    auto got = simulate_knob(repeat(250, 10), repeat(1, 10));
    for (double m : got) assert(m == 1.0);
}

void test_knob_single_quick_click_does_not_jump() {
    auto got = simulate_knob({0, 300, 50, 300}, repeat(1, 4));
    assert(got.size() == 4);
    for (double m : got) assert(m == 1.0);
}

void test_knob_sustained_fast_turn_accelerates_gradually() {
    auto got = simulate_knob(repeat(50, 12), repeat(1, 12));
    const std::vector<double> want{1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3};
    assert(got == want);
}

void test_knob_direction_reversal_resets_acceleration() {
    std::vector<int> dirs = repeat(1, 10);
    dirs.push_back(-1);
    dirs.push_back(-1);
    auto got = simulate_knob(repeat(50, 12), dirs);
    assert(got[9] == 3.0);
    assert(got[10] == 1.0);
    assert(got[11] == 1.0);
}

void test_knob_pause_resets_acceleration() {
    std::vector<int> gaps = repeat(50, 10);
    gaps.push_back(400);
    gaps.push_back(50);
    auto got = simulate_knob(gaps, repeat(1, 12));
    assert(got[9] == 3.0);
    assert(got[10] == 1.0);
    assert(got[11] == 1.0);
}

// ---------------------------------------------------------------------------
// change_ap_value
// ---------------------------------------------------------------------------

void test_change_ap_value_float_dataref() {
    Fixture fx;
    void* h = fx.add("sim/cockpit/autopilot/heading_set", 2, 100.0);  // TypeFloat
    fx.loop.profile() = zoal::Profile{};
    fx.loop.profile()->knobs = zoal::Knobs{};
    fx.loop.profile()->knobs->ap_hdg = make_knob({"sim/cockpit/autopilot/heading_set"}, {});

    // Go: change_ap_mode first, then change_ap_value reads s.apSelector.
    fx.cmds.change_ap_mode(nullptr, zoal::CommandPhase::End, "hdg");
    fx.cmds.change_ap_value(nullptr, zoal::CommandPhase::End, "up");

    const auto& writes = fx.fake.float_writes[h];
    assert(writes.size() == 1);
    assert(writes[0] == 101.0);
    assert(contains(fx.logger.snapshot(),
                    "Knob dataref: sim/cockpit/autopilot/heading_set, Current Value: 100.000000, New Value: 101.000000"));
    assert(contains(fx.logger.snapshot(), "Increase: "));
    assert(contains(fx.logger.snapshot(), "Knob turn: 1, Mode: hdg, Multiplier: 1.0, Step: 1.0"));
}

void test_change_ap_value_int_dataref_mirrors_badverb() {
    Fixture fx;
    void* h = fx.add("sim/cockpit/autopilot/alt_set", 1, 100.0);  // TypeInt
    fx.loop.profile() = zoal::Profile{};
    fx.loop.profile()->knobs = zoal::Knobs{};
    fx.loop.profile()->knobs->ap_alt = make_knob({"sim/cockpit/autopilot/alt_set"}, {});

    fx.cmds.change_ap_mode(nullptr, zoal::CommandPhase::End, "alt");
    fx.cmds.change_ap_value(nullptr, zoal::CommandPhase::End, "up");

    const auto& writes = fx.fake.int_writes[h];
    assert(writes.size() == 1);
    // No Data section → the "alt" default step is 100.0.
    assert(writes[0] == 200);
    // Go's format string uses %f with int operands → fmt's badVerb.
    assert(contains(fx.logger.snapshot(),
                    "Knob dataref: sim/cockpit/autopilot/alt_set, Current Value: %!f(int=100), New Value: %!f(int=200)"));
}

void test_change_ap_value_data_step_lookup() {
    Fixture fx;
    void* h = fx.add("sim/cockpit/autopilot/ias_set", 2, 100.0);  // TypeFloat
    void* step_h = fx.add("my/step/dataref", 2, 5.0);  // the step dataref
    fx.loop.profile() = zoal::Profile{};
    fx.loop.profile()->knobs = zoal::Knobs{};
    fx.loop.profile()->knobs->ap_ias = make_knob({"sim/cockpit/autopilot/ias_set"}, {});
    // The Data section supplies the step through dataValue: the step is the
    // VALUE of its dataref.
    fx.loop.profile()->data = zoal::Data{};
    fx.loop.profile()->data->ap_ias_step = zoal::DataProfile{};
    fx.loop.profile()->data->ap_ias_step.datarefs.push_back(zoal::Dataref{"my/step/dataref", step_h, 0});

    fx.cmds.change_ap_mode(nullptr, zoal::CommandPhase::End, "ias");
    fx.cmds.change_ap_value(nullptr, zoal::CommandPhase::End, "up");

    const auto& writes = fx.fake.float_writes[h];
    assert(writes.size() == 1);
    assert(writes[0] == 105.0);  // 100 + step 5.0 from the Data section
    (void)step_h;
}

void test_change_ap_value_unknown_mode_is_silent() {
    Fixture fx;
    fx.add("sim/cockpit/autopilot/heading_set", 2, 100.0);
    fx.loop.profile() = zoal::Profile{};
    fx.loop.profile()->knobs = zoal::Knobs{};
    fx.loop.profile()->knobs->ap_hdg = make_knob({"sim/cockpit/autopilot/heading_set"}, {});

    // No change_ap_mode: the selector is "" — the switch has no default, so
    // adjust() does nothing (Go: silent fall-through).
    fx.cmds.change_ap_value(nullptr, zoal::CommandPhase::End, "up");

    assert(fx.fake.float_writes.empty());
    assert(contains(fx.logger.snapshot(), "Increase: "));
    assert(contains(fx.logger.snapshot(), "Knob turn: 1, Mode: , Multiplier: 1.0, Step: 0.0"));
}

void test_change_ap_value_nil_profile_guards() {
    Fixture fx;
    // No profile: Go panics (goplane recovers, logs, returns 0); the C++
    // guard skips silently — same observable outcome: no action.
    fx.cmds.change_ap_value(nullptr, zoal::CommandPhase::End, "up");
    assert(contains(fx.logger.snapshot(), "Increase: "));
    assert(fx.fake.float_writes.empty());
}

void test_change_ap_value_command_once_per_multiplier() {
    Fixture fx;
    fx.cmds.set_smooth_knobs(true);
    fx.spy.seed("sim/cockpit/autopilot/heading_set");
    fx.loop.profile() = zoal::Profile{};
    fx.loop.profile()->knobs = zoal::Knobs{};
    fx.loop.profile()->knobs->ap_hdg = make_knob({}, {"sim/cockpit/autopilot/heading_set"});

    fx.cmds.change_ap_mode(nullptr, zoal::CommandPhase::End, "hdg");
    // 12 fast clicks with 50ms gaps → multipliers {1,1,1,1,2,2,2,2,3,3,3,3}
    // → CommandOnce called 24 times in total.
    for (int i = 0; i < 12; i++) {
        fx.clock_ms += 50;
        fx.cmds.change_ap_value(nullptr, zoal::CommandPhase::End, "up");
    }
    assert(fx.spy.once_calls.size() == 24);
    for (const std::string& name : fx.spy.once_calls) assert(name == "sim/cockpit/autopilot/heading_set");
}

void test_change_ap_value_single_command_down_is_skipped() {
    Fixture fx;
    fx.spy.seed("only/up");
    fx.loop.profile() = zoal::Profile{};
    fx.loop.profile()->knobs = zoal::Knobs{};
    fx.loop.profile()->knobs->ap_hdg = make_knob({}, {"only/up"});
    fx.cmds.change_ap_mode(nullptr, zoal::CommandPhase::End, "hdg");
    fx.cmds.change_ap_value(nullptr, zoal::CommandPhase::End, "down");
    assert(fx.spy.once_calls.empty());
    assert(contains(fx.logger.snapshot(), "Knob has no command for direction: -1"));
}

// The timer thread must not touch the profile: the main thread clears it on
// aircraft load while a click is pending (a data race under TSan before).
void test_ap_pressed_single_click_survives_profile_reset() {
    Fixture fx;
    fx.loop.profile() = zoal::Profile{};
    fx.loop.profile()->buttons = zoal::Buttons{};  // no commands: the timer logs a warning
    fx.loop.profile()->buttons->hdg.single_click = {};
    fx.cmds.ap_pressed(nullptr, zoal::CommandPhase::End, "hdg");
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(700);
    while (std::chrono::steady_clock::now() < until) {
        fx.loop.profile().reset();
        fx.loop.profile() = zoal::Profile{};
        fx.loop.profile()->buttons = zoal::Buttons{};
        fx.loop.profile()->buttons->hdg.single_click.assign(8, zoal::Command{"late", nullptr});
    }
    // The press-time list was empty, so the later profile must not be used.
    assert(contains(fx.logger.snapshot(), "Single-click detected for button: hdg (no commands configured)"));
}

void test_change_ap_value_missing_dataref_logs() {
    Fixture fx;
    fx.loop.profile() = zoal::Profile{};
    fx.loop.profile()->knobs = zoal::Knobs{};
    fx.loop.profile()->knobs->ap_hdg = make_knob({"missing/dataref"}, {});

    fx.cmds.change_ap_mode(nullptr, zoal::CommandPhase::End, "hdg");
    fx.cmds.change_ap_value(nullptr, zoal::CommandPhase::End, "up");

    assert(contains(fx.logger.snapshot(), "Dataref[0] not found: missing/dataref"));
}

void test_change_ap_mode_updates_every_phase() {
    Fixture fx;
    // Go: no phase check — every phase updates the selector.
    fx.cmds.change_ap_mode(nullptr, zoal::CommandPhase::Begin, "ias");
    fx.cmds.change_ap_mode(nullptr, zoal::CommandPhase::Continue, "alt");
    fx.cmds.change_ap_mode(nullptr, zoal::CommandPhase::End, "vs");
    fx.cmds.change_ap_mode(nullptr, zoal::CommandPhase::End, "vs");  // no change → no log

    assert(contains(fx.logger.snapshot(), "AP MODE CHANGE: "));
    const auto msgs = fx.logger.snapshot();
    int changes = 0;
    for (const std::string& m : msgs) {
        if (m.find("AP MODE CHANGE") != std::string::npos) changes++;
    }
    assert(changes == 3);
}

// ---------------------------------------------------------------------------
// trim_pressed
// ---------------------------------------------------------------------------

void test_trim_pressed_first_click_is_one_unit() {
    Fixture fx;
    fx.spy.seed("sim/flight_controls/pitch_trim_up_mech");
    fx.cmds.trim_pressed(nullptr, zoal::CommandPhase::End, "up");

    assert(fx.spy.once_calls.size() == 1);
    assert(fx.spy.once_calls[0] == "sim/flight_controls/pitch_trim_up_mech");
    assert(fx.spy.find_calls.size() == 1);
    assert(contains(fx.logger.snapshot(), "Multiplier: 1.0"));
}

void test_trim_pressed_decays_within_window() {
    Fixture fx;
    fx.spy.seed("sim/flight_controls/pitch_trim_up_mech");
    // Default: sensitivity 23.0, window 500ms.
    fx.cmds.trim_pressed(nullptr, zoal::CommandPhase::End, "up");  // multiplier 1.0 → 1 call
    fx.clock_ms += 100;
    fx.cmds.trim_pressed(nullptr, zoal::CommandPhase::End, "up");
    // multiplier = 23 - (22 * 100/500) = 18.6 → 18 calls; 1 + 18 = 19 total.
    assert(fx.spy.once_calls.size() == 19);
}

void test_trim_pressed_window_expiry_resets() {
    Fixture fx;
    fx.spy.seed("sim/flight_controls/pitch_trim_up_mech");
    fx.cmds.trim_pressed(nullptr, zoal::CommandPhase::End, "up");
    fx.clock_ms += 600;  // elapsed >= window → multiplier 1.0
    fx.cmds.trim_pressed(nullptr, zoal::CommandPhase::End, "up");
    assert(fx.spy.once_calls.size() == 2);
}

void test_trim_pressed_unknown_ref_warns() {
    Fixture fx;
    fx.cmds.trim_pressed(nullptr, zoal::CommandPhase::End, "sideways");
    assert(fx.spy.once_calls.empty());
    assert(contains(fx.logger.snapshot(), "Unknown trim button reference: sideways"));
}

void test_trim_pressed_profile_overrides() {
    Fixture fx;
    fx.spy.seed("custom/up");
    fx.loop.profile() = zoal::Profile{};
    fx.loop.profile()->trim_wheels = zoal::TrimWheels{};
    fx.loop.profile()->trim_wheels->up_cmd = "custom/up";
    fx.loop.profile()->trim_wheels->sensitivity = 10.0;
    fx.loop.profile()->trim_wheels->window_ms = 500;

    fx.cmds.trim_pressed(nullptr, zoal::CommandPhase::End, "up");
    assert(fx.spy.once_calls.size() == 1);
    assert(fx.spy.once_calls[0] == "custom/up");

    fx.clock_ms += 100;
    fx.cmds.trim_pressed(nullptr, zoal::CommandPhase::End, "up");
    // multiplier = 10 - (9 * 100/500) = 8.2 → 8 calls.
    assert(fx.spy.once_calls.size() == 9);
}

void test_trim_pressed_clamps_sensitivity() {
    Fixture fx;
    fx.spy.seed("sim/flight_controls/pitch_trim_up_mech");
    fx.loop.profile() = zoal::Profile{};
    fx.loop.profile()->trim_wheels = zoal::TrimWheels{};
    fx.loop.profile()->trim_wheels->sensitivity = 0.5;  // < minimum 1.0 → clamped

    fx.cmds.trim_pressed(nullptr, zoal::CommandPhase::End, "up");
    fx.clock_ms += 100;
    fx.cmds.trim_pressed(nullptr, zoal::CommandPhase::End, "up");
    // sensitivity clamped to 1.0 → multiplier stays 1.0 → 2 calls total.
    assert(fx.spy.once_calls.size() == 2);
}

// ---------------------------------------------------------------------------
// ToLiss trim hold
// ---------------------------------------------------------------------------

void test_toliss_trim_hold_lifecycle() {
    Fixture fx;
    fx.spy.seed("sim/flight_controls/pitch_trim_up_mech");
    fx.spy.seed("sim/flight_controls/pitch_trim_down_mech");
    fx.loop.profile() = zoal::Profile{};
    fx.loop.profile()->metadata = zoal::Metadata{"ToLiss A320", "", {}};

    // First "up": begin the hold.
    fx.cmds.trim_pressed(nullptr, zoal::CommandPhase::End, "up");
    assert(fx.spy.begin_calls.size() == 1);
    assert(fx.spy.begin_calls[0] == "sim/flight_controls/pitch_trim_up_mech");
    assert(fx.spy.once_calls.empty());  // hold path: no CommandOnce

    // Same direction again: no new begin.
    fx.cmds.trim_pressed(nullptr, zoal::CommandPhase::End, "up");
    assert(fx.spy.begin_calls.size() == 1);

    // Direction switch: end the old, begin the new.
    fx.cmds.trim_pressed(nullptr, zoal::CommandPhase::End, "down");
    assert(fx.spy.end_calls.size() == 1);
    assert(fx.spy.end_calls[0] == "sim/flight_controls/pitch_trim_up_mech");
    assert(fx.spy.begin_calls.size() == 2);
    assert(fx.spy.begin_calls[1] == "sim/flight_controls/pitch_trim_down_mech");

    // Idle timeout (200ms) ends the hold.
    fx.clock_ms += 200;
    fx.cmds.end_toliss_trim_command_if_idle();
    assert(fx.spy.end_calls.size() == 2);
    assert(fx.spy.end_calls[1] == "sim/flight_controls/pitch_trim_down_mech");

    // Idle with no hold: no-op.
    fx.cmds.end_toliss_trim_command_if_idle();
    assert(fx.spy.end_calls.size() == 2);

    // Reset ends the hold too.
    fx.cmds.trim_pressed(nullptr, zoal::CommandPhase::End, "up");
    assert(fx.spy.begin_calls.size() == 3);
    fx.cmds.reset_toliss_trim_command();
    assert(fx.spy.end_calls.size() == 3);
    assert(fx.spy.end_calls[2] == "sim/flight_controls/pitch_trim_up_mech");
}

void test_toliss_selector_triggers_hold() {
    Fixture fx;
    fx.spy.seed("sim/flight_controls/pitch_trim_up_mech");
    fx.loop.profile() = zoal::Profile{};
    fx.loop.profile()->metadata = zoal::Metadata{"Some Plane", "", {"toliss"}};

    fx.cmds.trim_pressed(nullptr, zoal::CommandPhase::End, "up");
    assert(fx.spy.begin_calls.size() == 1);
    assert(fx.spy.once_calls.empty());
}

void test_toliss_idle_timeout_uses_injectable_clock() {
    Fixture fx;
    fx.spy.seed("sim/flight_controls/pitch_trim_up_mech");
    fx.loop.profile() = zoal::Profile{};
    fx.loop.profile()->metadata = zoal::Metadata{"ToLiss", "", {}};

    fx.cmds.trim_pressed(nullptr, zoal::CommandPhase::End, "up");
    fx.clock_ms += 199;  // just under the 200ms timeout
    fx.cmds.end_toliss_trim_command_if_idle();
    assert(fx.spy.end_calls.empty());
    fx.clock_ms += 1;  // exactly at the timeout
    fx.cmds.end_toliss_trim_command_if_idle();
    assert(fx.spy.end_calls.size() == 1);
}

// ---------------------------------------------------------------------------
// ap_pressed (single/double-click detection)
// ---------------------------------------------------------------------------

void test_ap_pressed_double_click_is_immediate() {
    Fixture fx;
    fx.cmds.ap_pressed(nullptr, zoal::CommandPhase::End, "hdg");
    fx.cmds.ap_pressed(nullptr, zoal::CommandPhase::End, "hdg");

    // The double-click fires synchronously: no commands configured → the
    // warning fires immediately; no timer is left pending.
    assert(contains(fx.logger.snapshot(), "Double-click detected for button: hdg"));
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    assert(!contains(fx.logger.snapshot(), "Single-click detected"));
}

void test_ap_pressed_single_click_fires_from_timer_thread() {
    Fixture fx;
    fx.cmds.ap_pressed(nullptr, zoal::CommandPhase::End, "nav");

    // No pending action yet; the timer thread fires after the 300ms default (real clock).
    assert(!contains(fx.logger.snapshot(), "Single-click detected"));
    bool fired = false;
    for (int i = 0; i < 100 && !fired; i++) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        fired = contains(fx.logger.snapshot(), "Single-click detected for button: nav");
    }
    assert(fired);
}

// Polls for up to 2 s; returns how long `needle` took to appear, or -1.
long long ms_until_logged(Fixture& fx, const std::string& needle) {
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < 400; i++) {
        if (contains(fx.logger.snapshot(), needle)) {
            return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start)
                .count();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return -1;
}

void test_ap_pressed_default_double_click_threshold() {
    // The fixture profile has no data.double_click_threshold_ms → 300 ms.
    Fixture fx;
    fx.cmds.ap_pressed(nullptr, zoal::CommandPhase::End, "nav");
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    assert(!contains(fx.logger.snapshot(), "Single-click detected"));
    assert(ms_until_logged(fx, "Single-click detected for button: nav") >= 0);
}

void test_ap_pressed_profile_double_click_threshold() {
    Fixture fx;
    if (!fx.loop.profile()) fx.loop.profile() = zoal::Profile{};
    fx.loop.profile()->data = zoal::Data{};
    fx.loop.profile()->data->double_click_threshold_ms.value = 900.0f;

    fx.cmds.ap_pressed(nullptr, zoal::CommandPhase::End, "nav");
    // Past the 300 ms default, still inside the profile's 900 ms window.
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    assert(!contains(fx.logger.snapshot(), "Single-click detected"));
    // A second press this late is still a double-click.
    fx.cmds.ap_pressed(nullptr, zoal::CommandPhase::End, "nav");
    assert(contains(fx.logger.snapshot(), "Double-click detected for button: nav"));

    // A short threshold fires the single-click early.
    fx.loop.profile()->data->double_click_threshold_ms.value = 50.0f;
    fx.cmds.ap_pressed(nullptr, zoal::CommandPhase::End, "hdg");
    const long long took = ms_until_logged(fx, "Single-click detected for button: hdg");
    assert(took >= 0 && took < 250);
}

void test_ap_pressed_invalid_double_click_threshold_uses_default() {
    Fixture fx;
    if (!fx.loop.profile()) fx.loop.profile() = zoal::Profile{};
    fx.loop.profile()->data = zoal::Data{};
    fx.loop.profile()->data->double_click_threshold_ms.value = 0.0f;

    fx.cmds.ap_pressed(nullptr, zoal::CommandPhase::End, "nav");
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    assert(!contains(fx.logger.snapshot(), "Single-click detected"));
    assert(ms_until_logged(fx, "Single-click detected for button: nav") >= 0);
}

void test_ap_pressed_per_button_independence() {
    Fixture fx;
    // Double-click "hdg", single-click "nav" — both must behave independently.
    fx.cmds.ap_pressed(nullptr, zoal::CommandPhase::End, "hdg");
    fx.cmds.ap_pressed(nullptr, zoal::CommandPhase::End, "hdg");
    fx.cmds.ap_pressed(nullptr, zoal::CommandPhase::End, "nav");

    assert(contains(fx.logger.snapshot(), "Double-click detected for button: hdg"));
    assert(!contains(fx.logger.snapshot(), "Single-click detected for button: nav"));

    bool nav_fired = false;
    for (int i = 0; i < 100 && !nav_fired; i++) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        nav_fired = contains(fx.logger.snapshot(), "Single-click detected for button: nav");
    }
    assert(nav_fired);
}

// ---------------------------------------------------------------------------
// setup_* wiring
// ---------------------------------------------------------------------------

void test_setup_knobs_cmds() {
    Fixture fx;
    fx.cmds.setup_knobs_cmds();

    assert(fx.spy.created.size() == 7);
    assert(fx.spy.created[0] == "Honeycomb Bravo/increase|Increase the value of the autopilot mode selected with the rotary encoder.");
    assert(fx.spy.created[1] == "Honeycomb Bravo/decrease|Decrease the value of the autopilot mode selected with the rotary encoder.");
    assert(fx.spy.created[2] == "Honeycomb Bravo/mode_ias|Set the autopilot mode to IAS.");
    assert(fx.spy.created[3] == "Honeycomb Bravo/mode_alt|Set the autopilot mode to ALT.");
    assert(fx.spy.created[4] == "Honeycomb Bravo/mode_vs|Set the autopilot mode to VS.");
    assert(fx.spy.created[5] == "Honeycomb Bravo/mode_hdg|Set the autopilot mode to HDG.");
    assert(fx.spy.created[6] == "Honeycomb Bravo/mode_crs|Set the autopilot mode to CRS.");

    const std::vector<std::string> want{"up", "down", "ias", "alt", "vs", "hdg", "crs"};
    assert(fx.spy.registered == want);
}

void test_setup_ap_cmds() {
    Fixture fx;
    fx.cmds.setup_ap_cmds();

    assert(fx.spy.created.size() == 8);
    assert(fx.spy.created[0] == "Honeycomb Bravo/ap_ias|Bravo IAS pressed.");
    assert(fx.spy.created[7] == "Honeycomb Bravo/ap|Bravo AP pressed.");

    const std::vector<std::string> want{"ias", "alt", "vs", "hdg", "rev", "nav", "apr", "ap"};
    assert(fx.spy.registered == want);
}

void test_setup_trim_cmds() {
    Fixture fx;
    fx.cmds.setup_trim_cmds();

    assert(fx.spy.created.size() == 2);
    assert(fx.spy.created[0] == "Honeycomb Bravo/pitch_trim_up|Bravo pitch trim up pressed.");
    assert(fx.spy.created[1] == "Honeycomb Bravo/pitch_trim_down|Bravo pitch trim down pressed.");

    const std::vector<std::string> want{"up", "down"};
    assert(fx.spy.registered == want);
}

}  // namespace

int main() {
    test_classic_knob_multiplier();
    test_knob_slow_turn_is_always_one_unit();
    test_knob_single_quick_click_does_not_jump();
    test_knob_sustained_fast_turn_accelerates_gradually();
    test_knob_direction_reversal_resets_acceleration();
    test_knob_pause_resets_acceleration();
    test_change_ap_value_float_dataref();
    test_change_ap_value_int_dataref_mirrors_badverb();
    test_change_ap_value_data_step_lookup();
    test_change_ap_value_unknown_mode_is_silent();
    test_change_ap_value_nil_profile_guards();
    test_change_ap_value_command_once_per_multiplier();
    test_change_ap_value_single_command_down_is_skipped();
    test_change_ap_value_missing_dataref_logs();
    test_change_ap_mode_updates_every_phase();
    test_trim_pressed_first_click_is_one_unit();
    test_trim_pressed_decays_within_window();
    test_trim_pressed_window_expiry_resets();
    test_trim_pressed_unknown_ref_warns();
    test_trim_pressed_profile_overrides();
    test_trim_pressed_clamps_sensitivity();
    test_toliss_trim_hold_lifecycle();
    test_toliss_selector_triggers_hold();
    test_toliss_idle_timeout_uses_injectable_clock();
    test_ap_pressed_double_click_is_immediate();
    test_ap_pressed_single_click_fires_from_timer_thread();
    test_ap_pressed_default_double_click_threshold();
    test_ap_pressed_profile_double_click_threshold();
    test_ap_pressed_invalid_double_click_threshold_uses_default();
    test_ap_pressed_per_button_independence();
    test_ap_pressed_single_click_survives_profile_reset();
    test_setup_knobs_cmds();
    test_setup_ap_cmds();
    test_setup_trim_cmds();
    printf("commands_test: all tests passed\n");
    return 0;
}