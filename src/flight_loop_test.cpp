// Unit tests for src/flight_loop.h — the C++ twin of pkg/xplane/flight_loop.go.
//
// Plain asserts, no framework; built and run by the makefile's test
// target. The behaviours under test are the ones the Go side guarantees:
//
//   * tick returns 0 while disconnected, 1 when the nil-profile reload fails,
//     0.1 otherwise
//   * the nil profile reloads through the try_load_profile hook; a failed
//     reload returns 1 without touching the LEDs
//   * globalTime accumulates elapsedSinceLastCall; the counter latch fires on
//     counter-lastCounter > 200
//   * the bus-voltage condition false → AllOff and an early return
//   * the GEAR path: retractable-gear condition false → all gear bits cleared;
//     otherwise the whole-array dataref read drives the gear LEDs (B772/B777-F
//     read element [3] for the right gear)
//   * condition-driven LEDs toggle their bits; an unevaluable condition logs
//     Go's "Condition not OK for LED: %s"
//   * the command queue: begin, duplicate-warning + same-tick end (-9999),
//     the 0.2s hold end, "Command not found", end_toliss_trim every tick
//   * queue_command is safe to call from another thread while tick drains

#include "flight_loop.h"
#include "test_logger.h"

#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using zoal_test::CapturingLogger;

// Fake dataref table standing in for XPLM's dataref store: name → handle
// (small ints), handle → type bits / scalar value / array. The GEAR path reads
// whole arrays through get_float_array, so the table carries arrays too.
struct FakeDatarefs {
    std::map<std::string, void*> by_name;
    std::map<void*, int> type_bits;
    std::map<void*, double> scalars;
    std::map<void*, std::vector<double>> arrays;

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
        a.get_float_array_at = [this](void* d, int i) -> std::optional<double> {
            const auto it = arrays.find(d);
            if (it == arrays.end() || i < 0 || static_cast<std::size_t>(i) >= it->second.size()) {
                return std::nullopt;
            }
            return it->second[static_cast<std::size_t>(i)];
        };
        a.get_int_array_at = a.get_float_array_at;
        a.get_float_array = [this](void* d) {
            const auto it = arrays.find(d);
            return it == arrays.end() ? std::vector<double>{} : it->second;
        };
        return a;
    }
};

// Spy hooks: every hook the flight loop reaches through, with counters. The
// hooks capture `this`, so a FakeHooks must outlive the FlightLoop built from
// it — every test declares it first.
struct FakeHooks {
    bool connected = true;
    bool profile_loaded = false;
    int reload_calls = 0;
    int find_command_calls = 0;
    int begin_calls = 0;
    int end_calls = 0;
    int trim_calls = 0;
    std::map<std::string, void*> commands;
    std::function<zoal::ProfileLoadResult()> reload_impl;
    // When false, the try_load_profile hook is left null — the seam's null
    // hooks are skipped, exactly like the Go side's always-present equivalents.
    bool reload_hook = true;

    zoal::FlightLoopHooks make() {
        zoal::FlightLoopHooks h;
        h.bravo_connected = [this] { return connected; };
        h.set_profile_loaded = [this](bool v) { profile_loaded = v; };
        if (reload_hook) {
            h.try_load_profile = [this] {
                ++reload_calls;
                return reload_impl ? reload_impl() : zoal::ProfileLoadResult{};
            };
        }
        h.find_command = [this](const std::string& name) {
            ++find_command_calls;
            const auto it = commands.find(name);
            return it == commands.end() ? nullptr : it->second;
        };
        h.command_begin = [this](void*) { ++begin_calls; };
        h.command_end = [this](void*) { ++end_calls; };
        h.end_toliss_trim_command_if_idle = [this] { ++trim_calls; };
        return h;
    }
};

bool contains(const std::vector<std::string>& msgs, const std::string& needle) {
    for (const std::string& m : msgs) {
        if (m.find(needle) != std::string::npos) return true;
    }
    return false;
}

// One placeholder dataref so the flight loop's empty() guard passes (Go's
// equivalent guard is the nil check on Datarefs).
zoal::DatarefCondition placeholder() {
    zoal::DatarefCondition dc;
    dc.dataref_str = "fake";
    return dc;
}

// An LEDProfile with `entries` compiled conditions and the on/off closures from
// assignOnAndOffFuncs, so the flight loop's On/Off calls are observable through
// the LedState registers.
zoal::LEDProfile make_led(const std::string& go_name, zoal::LedState& leds, zoal::Logger& logger,
                          std::vector<zoal::CompiledCondition> entries, bool any) {
    zoal::LEDProfile p;
    p.datarefs.push_back(placeholder());
    p.compiled = std::move(entries);
    p.condition = any ? "any" : "all";
    auto [on, off] = zoal::assignOnAndOffFuncs(go_name, leds, logger);
    p.on = on;
    p.off = off;
    return p;
}

zoal::ConditionProfile make_condition(std::vector<zoal::CompiledCondition> entries, bool any) {
    zoal::ConditionProfile p;
    p.datarefs.push_back(placeholder());
    p.compiled = std::move(entries);
    p.condition = any ? "any" : "all";
    return p;
}

zoal::CompiledCondition make_entry(zoal::DatarefType type, void* dataref, int index,
                                   const std::string& op, double threshold) {
    zoal::CompiledCondition entry;
    entry.type = type;
    entry.dataref = dataref;
    entry.index = index;
    entry.op = *zoal::parse_comparison(op);
    entry.threshold = threshold;
    return entry;
}

// A minimal profile: metadata only. Tests add the sections they exercise.
zoal::Profile make_profile(const std::string& metadata_name) {
    zoal::Profile p;
    p.metadata = zoal::Metadata{metadata_name, "", {}};
    return p;
}

// A reload hook that always yields a profile named "P" with no sections.
auto empty_profile_reload() {
    return [] {
        zoal::ProfileLoadResult r;
        r.profile = make_profile("P");
        return r;
    };
}

void test_disconnected_returns_zero() {
    CapturingLogger logger;
    zoal::LedState leds;
    FakeDatarefs fake;
    FakeHooks fh;
    fh.connected = false;
    zoal::FlightLoop loop(logger, leds, fh.make(), fake.accessors());

    // Go: BRAVO_CONNECTED == false → return 0 before anything else.
    assert(loop.tick(0.0f, 0) == 0.0f);
    assert(loop.tick(0.25f, 201) == 0.0f);
    assert(!loop.profile().has_value());
    assert(loop.global_time() == 0.0);
    assert(loop.last_counter() == 0);
    assert(fh.reload_calls == 0);
    assert(fh.begin_calls == 0);
    assert(fh.trim_calls == 0);
    assert(!fh.profile_loaded);
    assert(logger.snapshot().empty());
}

void test_nil_profile_reload_success() {
    CapturingLogger logger;
    zoal::LedState leds;
    FakeDatarefs fake;
    FakeHooks fh;
    fh.reload_impl = [] {
        zoal::ProfileLoadResult r;
        r.profile = make_profile("Test Plane");
        return r;
    };
    zoal::FlightLoop loop(logger, leds, fh.make(), fake.accessors());

    // Go: profile nil → Info, lastCounter=0, tryLoadProfile; success keeps it.
    assert(loop.tick(0.0f, 0) == 0.1f);
    assert(loop.profile().has_value());
    assert(loop.profile()->metadata->name == "Test Plane");
    assert(fh.reload_calls == 1);
    assert(fh.profile_loaded);
    assert(loop.last_counter() == 0);
    assert(contains(logger.snapshot(), "Profile is nil, try to load it again"));

    // The profile is kept across ticks — no reload.
    assert(loop.tick(0.0f, 0) == 0.1f);
    assert(fh.reload_calls == 1);
}

void test_nil_profile_reload_failure() {
    CapturingLogger logger;
    zoal::LedState leds;
    FakeDatarefs fake;
    FakeHooks fh;
    fh.reload_impl = [] {
        zoal::ProfileLoadResult r;
        r.error = "Loaded profile with errors";
        return r;
    };
    // Pre-set: update_leds must NOT run on the failure path (Go returns 1
    // before updateLeds), so PROFILE_LOADED keeps this value.
    fh.profile_loaded = true;
    zoal::FlightLoop loop(logger, leds, fh.make(), fake.accessors());

    assert(loop.tick(0.0f, 0) == 1.0f);
    assert(!loop.profile().has_value());
    assert(fh.reload_calls == 1);
    assert(fh.profile_loaded);

    // Still failing on every subsequent tick.
    assert(loop.tick(0.0f, 0) == 1.0f);
    assert(fh.reload_calls == 2);
}

void test_null_reload_hook_keeps_profile_nil() {
    CapturingLogger logger;
    zoal::LedState leds;
    FakeDatarefs fake;
    FakeHooks fh;
    fh.reload_hook = false;  // the seam's null hooks are skipped
    fh.profile_loaded = true;
    zoal::FlightLoop loop(logger, leds, fh.make(), fake.accessors());

    // Go: s.profile == nil → Info, then updateLeds sees nil → PROFILE_LOADED=false.
    assert(loop.tick(0.0f, 0) == 0.1f);
    assert(!fh.profile_loaded);
    assert(!loop.profile().has_value());
    assert(contains(logger.snapshot(), "Profile is nil, try to load it again"));
}

void test_global_time_accumulates() {
    CapturingLogger logger;
    zoal::LedState leds;
    FakeDatarefs fake;
    FakeHooks fh;
    fh.reload_impl = empty_profile_reload();
    zoal::FlightLoop loop(logger, leds, fh.make(), fake.accessors());

    // Go: s.globalTime += float64(elapsedSinceLastCall). Exactly-representable
    // values keep the sum exact.
    loop.tick(0.25f, 0);
    assert(loop.global_time() == 0.25);
    loop.tick(0.5f, 0);
    assert(loop.global_time() == 0.75);
    loop.tick(0.125f, 0);
    assert(loop.global_time() == 0.875);
    loop.tick(0.0f, 0);
    assert(loop.global_time() == 0.875);
}

void test_counter_latch() {
    CapturingLogger logger;
    zoal::LedState leds;
    FakeDatarefs fake;
    FakeHooks fh;
    fh.reload_impl = empty_profile_reload();
    zoal::FlightLoop loop(logger, leds, fh.make(), fake.accessors());

    // Go: counter-lastCounter > 200 → latch LED_STATE_CHANGED, lastCounter=counter.
    loop.tick(0.0f, 0);  // 0-0 = 0 → no latch
    assert(!leds.consume_changed());
    loop.tick(0.0f, 201);  // 201-0 = 201 → latch
    assert(leds.consume_changed());
    loop.tick(0.0f, 201);  // 201-201 = 0 → no latch
    assert(!leds.consume_changed());
    loop.tick(0.0f, 402);  // 402-201 = 201 → latch
    assert(leds.consume_changed());
    assert(loop.last_counter() == 402);
}

void test_bus_voltage_all_off() {
    CapturingLogger logger;
    zoal::LedState leds;
    FakeDatarefs fake;
    void* voltage = FakeDatarefs::handle(1);  // float 0.0
    fake.type_bits[voltage] = 2;
    fake.scalars[voltage] = 0.0;
    const auto accessors = fake.accessors();
    FakeHooks fh;
    fh.reload_impl = [&] {
        zoal::ProfileLoadResult r;
        zoal::Profile p = make_profile("P");
        p.conditions = zoal::Conditions{};
        // BUS_VOLTAGE: 0.0 > 1.0 → false → AllOff.
        p.conditions->bus_voltage =
            make_condition({make_entry(zoal::DatarefType::Float, voltage, 0, ">", 1.0)}, false);
        r.profile = p;
        return r;
    };
    zoal::FlightLoop loop(logger, leds, fh.make(), accessors);

    // Pre-set LEDs in every register; AllOff clears them all.
    leds.OnLEDFuelPump();
    leds.OnLEDLowOilPress();
    leds.OnLEDNoseGearGreen();
    leds.OnLEDHeading();
    assert(leds.annunciator_w2() == zoal::led::LED_FUEL_PUMP);
    assert(leds.annunciator_w1() == zoal::led::LED_LOW_OIL_PRESS);
    assert(leds.landing_gear_w() == zoal::led::LED_NOSE_GEAR_GREEN);
    assert(leds.autopilot_w() == zoal::led::LED_HEADING);

    loop.tick(0.0f, 0);
    assert(leds.annunciator_w2() == 0);
    assert(leds.annunciator_w1() == 0);
    assert(leds.landing_gear_w() == 0);
    assert(leds.autopilot_w() == 0);
}

void test_gear_retractable_false_zeroes_gear() {
    CapturingLogger logger;
    zoal::LedState leds;
    FakeDatarefs fake;
    void* retractable = FakeDatarefs::handle(1);  // 0.0 → condition false
    fake.type_bits[retractable] = 2;
    fake.scalars[retractable] = 0.0;
    const auto accessors = fake.accessors();
    FakeHooks fh;
    fh.reload_impl = [&] {
        zoal::ProfileLoadResult r;
        zoal::Profile p = make_profile("P");
        p.conditions = zoal::Conditions{};
        // RETRACTABLE_GEAR: 0.0 > 1.0 → false → gear LEDs zeroed.
        p.conditions->retractable_gear =
            make_condition({make_entry(zoal::DatarefType::Float, retractable, 0, ">", 1.0)}, false);
        p.leds = zoal::Leds{};
        p.leds->gear = make_led("GEAR", leds, logger, {}, false);
        r.profile = p;
        return r;
    };
    zoal::FlightLoop loop(logger, leds, fh.make(), accessors);

    // Pre-set a gear LED on; the zeroed output clears it.
    leds.OnLEDNoseGearGreen();
    assert(leds.landing_gear_w() == zoal::led::LED_NOSE_GEAR_GREEN);

    loop.tick(0.0f, 0);
    assert(leds.landing_gear_w() == 0);
}

void test_gear_array_path() {
    CapturingLogger logger;
    zoal::LedState leds;
    FakeDatarefs fake;
    void* gear_arr = FakeDatarefs::handle(2);  // float array {1.0, 0.0, 0.5}
    fake.type_bits[gear_arr] = 8;
    fake.arrays[gear_arr] = {1.0, 0.0, 0.5};
    const auto accessors = fake.accessors();
    FakeHooks fh;
    fh.reload_impl = [&] {
        zoal::ProfileLoadResult r;
        zoal::Profile p = make_profile("P");
        p.leds = zoal::Leds{};
        p.leds->gear = make_led("GEAR", leds, logger, {}, false);
        // Non-null handle → the whole-array read path (no conditions section:
        // the retractable check is skipped and the array drives the LEDs).
        p.leds->gear.datarefs[0].dataref = gear_arr;
        r.profile = p;
        return r;
    };
    zoal::FlightLoop loop(logger, leds, fh.make(), accessors);

    // Pre-set the left gear green on; the array's 0.0 clears it.
    leds.OnLEDLeftGearGreen();
    assert(leds.landing_gear_w() == zoal::led::LED_LEFT_GEAR_GREEN);

    loop.tick(0.0f, 0);
    // nose 1.0 → green on; left 0.0 → both off; right 0.5 → red on.
    assert(leds.landing_gear_w() ==
           (zoal::led::LED_NOSE_GEAR_GREEN | zoal::led::LED_RIGHT_GEAR_RED));
}

void test_gear_b772_uses_output_3() {
    CapturingLogger logger;
    zoal::LedState leds;
    FakeDatarefs fake;
    void* gear_arr = FakeDatarefs::handle(2);
    fake.type_bits[gear_arr] = 8;
    // Four elements: the B772/B777-F tail-wheel layout reads [3] for the right
    // gear (short arrays: test_gear_short_array_is_skipped).
    fake.arrays[gear_arr] = {0.0, 0.0, 0.0, 1.0};
    const auto accessors = fake.accessors();
    FakeHooks fh;
    fh.reload_impl = [&] {
        zoal::ProfileLoadResult r;
        zoal::Profile p = make_profile("Flight Factor B772");
        p.leds = zoal::Leds{};
        p.leds->gear = make_led("GEAR", leds, logger, {}, false);
        p.leds->gear.datarefs[0].dataref = gear_arr;
        r.profile = p;
        return r;
    };
    zoal::FlightLoop loop(logger, leds, fh.make(), accessors);

    loop.tick(0.0f, 0);
    // output[3]=1.0 → right gear green on; output[0..1]=0 → nose/left cleared.
    assert(leds.landing_gear_w() == zoal::led::LED_RIGHT_GEAR_GREEN);
}

void test_gear_short_array_is_skipped() {
    // {plane name, array}: an empty array (scalar dataref), a 2-element one, and
    // a 3-element one for the B772, which needs index 3.
    const std::vector<std::pair<std::string, std::vector<double>>> cases = {
        {"P", {}}, {"P", {1.0, 1.0}}, {"Flight Factor B772", {1.0, 1.0, 1.0}}};
    for (const auto& [name, values] : cases) {
        CapturingLogger logger;
        zoal::LedState leds;
        FakeDatarefs fake;
        void* gear_arr = FakeDatarefs::handle(2);
        fake.type_bits[gear_arr] = 8;
        fake.arrays[gear_arr] = values;
        const auto accessors = fake.accessors();
        FakeHooks fh;
        fh.reload_impl = [&, plane = name] {
            zoal::ProfileLoadResult r;
            zoal::Profile p = make_profile(plane);
            p.leds = zoal::Leds{};
            p.leds->gear = make_led("GEAR", leds, logger, {}, false);
            p.leds->gear.datarefs[0].dataref = gear_arr;
            r.profile = p;
            return r;
        };
        zoal::FlightLoop loop(logger, leds, fh.make(), accessors);
        assert(loop.tick(0.0f, 0) == 0.1f);
        assert(leds.landing_gear_w() == 0);
    }
}

void test_condition_on_off_and_not_ok() {
    CapturingLogger logger;
    zoal::LedState leds;
    FakeDatarefs fake;
    void* f = FakeDatarefs::handle(1);  // float 1.0
    fake.type_bits[f] = 2;
    fake.scalars[f] = 1.0;
    const auto accessors = fake.accessors();
    FakeHooks fh;
    fh.reload_impl = [&] {
        zoal::ProfileLoadResult r;
        zoal::Profile p = make_profile("P");
        p.leds = zoal::Leds{};
        // HDG: 1.0 > 0.5 → true → On.
        p.leds->hdg = make_led("HDG", leds, logger,
                               {make_entry(zoal::DatarefType::Float, f, 0, ">", 0.5)}, false);
        // NAV: 1.0 < 0.5 → false → Off.
        p.leds->nav = make_led("NAV", leds, logger,
                               {make_entry(zoal::DatarefType::Float, f, 0, "<", 0.5)}, false);
        // APR: empty compiled → valid false → Go's error line.
        p.leds->apr = make_led("APR", leds, logger, {}, false);
        r.profile = p;
        return r;
    };
    zoal::FlightLoop loop(logger, leds, fh.make(), accessors);

    // Pre-set NAV on so the Off() call is observable.
    leds.OnLEDNav();
    assert(leds.autopilot_w() == zoal::led::LED_NAV);

    loop.tick(0.0f, 0);
    assert(leds.autopilot_w() == zoal::led::LED_HEADING);  // HDG on, NAV off
    assert(contains(logger.snapshot(), "Condition not OK for LED: APR"));
}

void test_command_queue() {
    CapturingLogger logger;
    zoal::LedState leds;
    FakeDatarefs fake;
    FakeHooks fh;
    fh.commands["BTN_A"] = reinterpret_cast<void*>(0x1);
    fh.commands["BTN_B"] = reinterpret_cast<void*>(0x2);
    fh.reload_impl = empty_profile_reload();
    zoal::FlightLoop loop(logger, leds, fh.make(), fake.accessors());

    loop.queue_command("BTN_A");
    loop.queue_command("BTN_B");
    loop.queue_command("MISSING");

    // Tick 1: both known commands begin; MISSING logged not found.
    assert(loop.tick(0.0f, 0) == 0.1f);
    assert(fh.begin_calls == 2);
    assert(fh.end_calls == 0);
    assert(contains(logger.snapshot(), "Command not found: MISSING"));
    assert(contains(logger.snapshot(), "Beginning command: BTN_A"));
    assert(contains(logger.snapshot(), "Beginning command: BTN_B"));

    // Tick 2: duplicate BTN_A → warning + start_time=-9999 → ended the same
    // tick (the mirrored quirk).
    loop.queue_command("BTN_A");
    assert(loop.tick(0.0f, 0) == 0.1f);
    assert(contains(logger.snapshot(), "Command BTN_A is already active."));
    assert(fh.end_calls == 1);

    // Tick 3: global time 0.25 → BTN_B's 0.2s hold elapsed → ended.
    assert(loop.tick(0.25f, 0) == 0.1f);
    assert(contains(logger.snapshot(), "Ending command: BTN_B"));
    assert(fh.end_calls == 2);
    assert(fh.trim_calls == 3);  // every tick ends the toliss-trim command
}

void test_concurrent_queue() {
    CapturingLogger logger;
    zoal::LedState leds;
    FakeDatarefs fake;
    FakeHooks fh;
    fh.commands["BTN_A"] = reinterpret_cast<void*>(0x1);
    zoal::FlightLoop loop(logger, leds, fh.make(), fake.accessors());

    // The producer thread queues while the consumer ticks and drains. The queue
    // mutex makes this race-free; TSan verifies it.
    std::atomic<bool> producer_done{false};
    std::thread producer([&] {
        for (int i = 0; i < 2000; ++i) loop.queue_command("BTN_A");
        producer_done.store(true);
    });
    while (!producer_done.load()) {
        loop.tick(0.0f, 0);
    }
    // Drain whatever was queued after the last check.
    loop.tick(0.0f, 0);
    producer.join();

    assert(contains(logger.snapshot(), "Beginning command: BTN_A"));
    assert(fh.begin_calls >= 1);
}

}  // namespace

int main() {
    test_disconnected_returns_zero();
    test_nil_profile_reload_success();
    test_nil_profile_reload_failure();
    test_null_reload_hook_keeps_profile_nil();
    test_global_time_accumulates();
    test_counter_latch();
    test_bus_voltage_all_off();
    test_gear_retractable_false_zeroes_gear();
    test_gear_array_path();
    test_gear_b772_uses_output_3();
    test_gear_short_array_is_skipped();
    test_condition_on_off_and_not_ok();
    test_command_queue();
    test_concurrent_queue();
    std::printf("flight_loop_test: OK\n");
    return 0;
}