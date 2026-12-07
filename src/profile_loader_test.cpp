// Unit tests for src/profile_loader.cpp — the C++ twin of pkg/xplane/profile.go.
//
// Plain asserts, no framework; built and run by the makefile's test
// target. The behaviours under test are the ones the Go side guarantees:
//
//   * load_profile: user profiles win over default profiles, the not-found
//     error text, malformed files are skipped with "Error parsing profile",
//     directories (and symlinks to directories) named *.yaml are skipped
//     silently, and an empty file loads as the zero profile
//   * load_condition_profile: a missing operator / unsupported operator /
//     unsupported dataref type each produce Go's exact error text, an
//     unresolved dataref is skipped silently, and thresholds go through
//     normalize_threshold (float32 widening, int truncation)
//   * try_load_profile: IACO gating, the default-profile fallback, the
//     ui_name selector scan (last match wins, prefix filter), the XP11
//     warning pair, panic recovery, the "Default" speak warning, and
//     setup_profile's section walk order
//   * setup_profile: fills only the five nil-able sections (never buttons or
//     trim_wheels), walks LEDs → Datas → Knobs → Conditions in declaration
//     order, and restores the previous value of a field whose loader errors
//   * every shipped profiles/*.yaml parses

#include "profile_loader.h"
#include "test_logger.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using zoal_test::CapturingLogger;

bool contains(const std::vector<std::string>& messages, const std::string& needle) {
    for (const std::string& m : messages)
        if (m.find(needle) != std::string::npos) return true;
    return false;
}

// Fake dataref table standing in for XPLM's dataref store: name → handle
// (small ints), handle → string / type bits / scalar value / array. The
// throw_on_find flag drives the panic-recovery test.
struct FakeDatarefs {
    std::map<std::string, void*> by_name;
    std::map<void*, std::string> strings;
    std::map<void*, int> type_bits;
    std::map<void*, double> scalars;
    std::map<void*, std::vector<double>> arrays;
    bool throw_on_find = false;

    static void* handle(int n) { return reinterpret_cast<void*>(static_cast<std::uintptr_t>(n)); }

    zoal::DatarefAccessors accessors() {
        zoal::DatarefAccessors a;
        a.find_dataref = [this](const std::string& name) {
            if (throw_on_find) throw std::runtime_error("boom");
            const auto it = by_name.find(name);
            return it == by_name.end() ? nullptr : it->second;
        };
        a.get_string = [this](void* d) {
            const auto it = strings.find(d);
            return it == strings.end() ? std::string() : it->second;
        };
        a.get_types = [this](void* d) {
            const auto it = type_bits.find(d);
            return it == type_bits.end() ? 0 : it->second;
        };
        a.get_float = [this](void* d) { return scalar(d); };
        a.get_int = [this](void* d) { return scalar(d); };
        a.get_double = [this](void* d) { return scalar(d); };
        a.get_float_array_at = [this](void* d, int i) { return element(arrays[d], i); };
        a.get_int_array_at = [this](void* d, int i) { return element(arrays[d], i); };
        return a;
    }

 private:
    double scalar(void* d) const {
        const auto it = scalars.find(d);
        return it == scalars.end() ? 0.0 : it->second;
    }

    static std::optional<double> element(const std::vector<double>& v, int i) {
        if (i < 0 || static_cast<std::size_t>(i) >= v.size()) return std::nullopt;
        return v[static_cast<std::size_t>(i)];
    }
};

// A fresh temp root with the "user profiles" and "profiles" dirs, removed on
// destruction. Tests that need a different layout just build on root.
struct TempRoot {
    std::filesystem::path root;

    explicit TempRoot(const std::string& name) {
        root = std::filesystem::temp_directory_path() / ("zoal_profile_loader_test_" + name);
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
        std::filesystem::create_directories(root / "user profiles");
        std::filesystem::create_directories(root / "profiles");
    }
    ~TempRoot() {
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }
    TempRoot(const TempRoot&) = delete;
    TempRoot& operator=(const TempRoot&) = delete;
};

void write_file(const std::filesystem::path& path, const std::string& content) {
    std::ofstream out(path);
    out << content;
}

// ---------------------------------------------------------------- load_profile

void test_load_profile_user_first_and_fallback() {
    TempRoot root("load_profile");
    write_file(root.root / "user profiles" / "A20N.yaml", "metadata:\n    name: UserA20N\n");
    write_file(root.root / "profiles" / "A20N.yaml", "metadata:\n    name: ShippedA20N\n");

    CapturingLogger logger;
    {
        const auto result = zoal::load_profile("A20N", root.root, logger);
        assert(!result.error);
        assert(result.file == (root.root / "user profiles" / "A20N.yaml").generic_string());
        assert(result.profile.metadata);
        assert(result.profile.metadata->name == "UserA20N");
        assert(contains(logger.snapshot(), "Loading datarefs from: " +
                                              (root.root / "user profiles" / "A20N.yaml").generic_string()));
    }

    // User profile removed → fallback to the shipped one. (A fresh logger per
    // case: CapturingLogger holds a mutex, so it is not assignable.)
    std::error_code ec;
    std::filesystem::remove(root.root / "user profiles" / "A20N.yaml", ec);
    CapturingLogger fallback_logger;
    {
        const auto result = zoal::load_profile("A20N", root.root, fallback_logger);
        assert(!result.error);
        assert(result.file == (root.root / "profiles" / "A20N.yaml").generic_string());
        assert(result.profile.metadata->name == "ShippedA20N");
    }
}

void test_load_profile_not_found() {
    TempRoot root("not_found");
    CapturingLogger logger;
    const auto result = zoal::load_profile("NOPE", root.root, logger);
    assert(result.error);
    assert(*result.error == "profile \"NOPE\" not found in user profiles or default profiles");
    assert(result.file.empty());
    assert(!result.profile.metadata);
}

void test_load_profile_malformed_is_skipped() {
    TempRoot root("malformed");
    // A scalar where a map is expected: yaml.v3 errors, the C++ loader throws
    // and skips the file the same way.
    write_file(root.root / "profiles" / "A20N.yaml", "metadata: foo\n");
    // A syntax error.
    write_file(root.root / "profiles" / "B738.yaml", "metadata:\n    name: x\n  broken: [\n");

    CapturingLogger logger;
    {
        const auto result = zoal::load_profile("A20N", root.root, logger);
        assert(result.error);
        assert(*result.error == "profile \"A20N\" not found in user profiles or default profiles");
        assert(contains(logger.snapshot(), "Error parsing profile"));
    }
    {
        const auto result = zoal::load_profile("B738", root.root, logger);
        assert(result.error);
        assert(contains(logger.snapshot(), "Error parsing profile"));
    }
}

void test_load_profile_directory_and_symlink_skipped_silently() {
    TempRoot root("dir_skip");
    // A directory named like a profile: os.ReadFile errors (EISDIR) and Go
    // continues without logging; the C++ read guard does the same.
    std::filesystem::create_directories(root.root / "profiles" / "A20N.yaml");
    CapturingLogger logger;
    {
        const auto result = zoal::load_profile("A20N", root.root, logger);
        assert(result.error);  // not found
        assert(!contains(logger.snapshot(), "Error parsing profile"));
    }

    // A symlink to that directory: same silent skip.
    std::error_code ec;
    std::filesystem::create_symlink(root.root / "profiles" / "A20N.yaml",
                                    root.root / "user profiles" / "A20N.yaml", ec);
#ifdef _WIN32
    if (ec) return;  // creating symlinks needs a privilege there
#endif
    assert(!ec);
    CapturingLogger symlink_logger;
    {
        const auto result = zoal::load_profile("A20N", root.root, symlink_logger);
        assert(result.error);  // not found
        assert(!contains(symlink_logger.snapshot(), "Error parsing profile"));
    }
}

void test_load_profile_empty_file() {
    TempRoot root("empty");
    write_file(root.root / "profiles" / "A20N.yaml", "");
    CapturingLogger logger;
    const auto result = zoal::load_profile("A20N", root.root, logger);
    assert(!result.error);
    assert(!result.profile.metadata);  // zero profile, like yaml.Unmarshal("")
}

// ---------------------------------------------------------------- load_condition_profile

void test_load_condition_profile_errors() {
    FakeDatarefs fake;
    void* good = FakeDatarefs::handle(1);   // Float type
    void* integer = FakeDatarefs::handle(2);  // Int type
    void* untyped = FakeDatarefs::handle(3);  // no type bits set
    fake.by_name["good"] = good;
    fake.by_name["integer"] = integer;
    fake.by_name["untyped"] = untyped;
    fake.type_bits[good] = 2;   // TypeFloat
    fake.type_bits[integer] = 1;  // TypeInt
    CapturingLogger logger;
    const auto accessors = fake.accessors();

    // Missing operator → Go's exact error text.
    {
        zoal::ConditionProfile profile;
        profile.datarefs = {{"good", nullptr, 0, "", std::nullopt}};
        const auto err = zoal::load_condition_profile("BUS_VOLTAGE", profile, accessors, logger);
        assert(err);
        assert(*err == "Condition missing operator: BUS_VOLTAGE");
    }
    // Unsupported operator.
    {
        zoal::ConditionProfile profile;
        profile.datarefs = {{"good", nullptr, 0, "=", std::nullopt}};
        const auto err = zoal::load_condition_profile("BUS_VOLTAGE", profile, accessors, logger);
        assert(err);
        assert(*err == "Unsupported operator found: =");
    }
    // Unsupported dataref type (type bits 0).
    {
        zoal::ConditionProfile profile;
        profile.datarefs = {{"untyped", nullptr, 0, ">", std::nullopt}};
        const auto err = zoal::load_condition_profile("BUS_VOLTAGE", profile, accessors, logger);
        assert(err);
        assert(*err == "Dataref type not supported: 0");
    }
    // An unresolved dataref is skipped silently — even when the operator is
    // missing (Go checks the handle before the operator).
    {
        zoal::ConditionProfile profile;
        profile.datarefs = {{"missing", nullptr, 0, "", std::nullopt}};
        const auto err = zoal::load_condition_profile("BUS_VOLTAGE", profile, accessors, logger);
        assert(!err);
        assert(profile.compiled.empty());
        assert(contains(logger.snapshot(), "-- Rules compiled successfully for: BUS_VOLTAGE"));
    }
    // Empty datarefs → the "---- No datarefs specified" line (documented
    // divergence: Go fires it on a nil slice, C++ on an empty vector — the
    // same observable outcome for a missing or `datarefs: []` section).
    {
        zoal::ConditionProfile profile;
        const auto err = zoal::load_condition_profile("BUS_VOLTAGE", profile, accessors, logger);
        assert(!err);
        assert(contains(logger.snapshot(), "---- No datarefs specified"));
    }
}

void test_load_condition_profile_thresholds() {
    FakeDatarefs fake;
    void* good = FakeDatarefs::handle(1);
    void* integer = FakeDatarefs::handle(2);
    fake.by_name["good"] = good;
    fake.by_name["integer"] = integer;
    fake.type_bits[good] = 2;   // TypeFloat
    fake.type_bits[integer] = 1;  // TypeInt
    CapturingLogger logger;
    const auto accessors = fake.accessors();

    // Float threshold: float32 0.9 goes through Go's %f codegen — six decimal
    // places, ties-to-even — and back to a double, so the compiled threshold is
    // the nearest double to 0.9, not the widened float32.
    {
        zoal::ConditionProfile profile;
        profile.datarefs = {{"good", nullptr, 0, ">", 0.9f}};
        assert(!zoal::load_condition_profile("BUS_VOLTAGE", profile, accessors, logger));
        assert(profile.compiled.size() == 1);
        assert(profile.compiled[0].type == zoal::DatarefType::Float);
        assert(profile.compiled[0].threshold == 0.9);
        assert(contains(logger.snapshot(), "GetFloatData(myDataref) > 0.900000"));
    }
    // Int threshold: Go's int() truncation toward zero (0.9 → 0).
    {
        zoal::ConditionProfile profile;
        profile.datarefs = {{"integer", nullptr, 0, "<", 0.9f}};
        assert(!zoal::load_condition_profile("BUS_VOLTAGE", profile, accessors, logger));
        assert(profile.compiled.size() == 1);
        assert(profile.compiled[0].type == zoal::DatarefType::Int);
        assert(profile.compiled[0].threshold == 0.0);
        assert(contains(logger.snapshot(), "GetIntData(myDataref) < 0"));
    }
}

// ---------------------------------------------------------------- try_load_profile

struct CallbackSpies {
    int reset_calls = 0;
    std::vector<std::pair<std::string, std::string>> active;
    std::vector<std::string> spoken;

    zoal::ProfileLoaderCallbacks callbacks() {
        zoal::ProfileLoaderCallbacks c;
        c.reset_toliss_trim_command = [this] { ++reset_calls; };
        c.set_active_profile = [this](const std::string& file, const std::string& name) {
            active.emplace_back(file, name);
        };
        c.speak = [this](const std::string& message) { spoken.push_back(message); };
        return c;
    }
};

void test_try_load_profile_no_icao() {
    TempRoot root("no_icao");
    FakeDatarefs fake;  // no IACO dataref at all
    CapturingLogger logger;
    CallbackSpies spies;
    zoal::LedState leds;
    const auto result = zoal::try_load_profile(fake.accessors(), logger, root.root, spies.callbacks(), leds);
    assert(!result.profile.metadata);
    assert(result.file.empty());
    assert(!result.error);
    assert(spies.reset_calls == 0);  // setup never ran
}

void test_try_load_profile_happy_path() {
    TempRoot root("happy");
    write_file(root.root / "profiles" / "A20N.yaml",
               "metadata:\n"
               "    name: Toliss A320 NEO\n"
               "    description: Test\n"
               "    selectors:\n"
               "        - Toliss Airbus A320 Neo\n"
               "buttons:\n"
               "    hdg:\n"
               "        single_click:\n"
               "            - command_str: sim/autopilot/heading\n"
               "knobs:\n"
               "    ap_hdg:\n"
               "        datarefs:\n"
               "            - dataref_str: sim/autopilot/heading\n"
               "data:\n"
               "    ap_alt_step:\n"
               "        datarefs:\n"
               "            - dataref_str: sim/autopilot/alt_step\n"
               "conditions:\n"
               "    bus_voltage:\n"
               "        datarefs:\n"
               "            - dataref_str: sim/autopilot/heading\n"
               "              operator: \">\"\n"
               "              threshold: 0.9\n"
               "        condition: all\n"
               "leds:\n"
               "    hdg:\n"
               "        datarefs:\n"
               "            - dataref_str: sim/autopilot/heading\n"
               "              operator: \">\"\n"
               "              threshold: 0.9\n"
               "        condition: all\n");

    FakeDatarefs fake;
    void* iaco = FakeDatarefs::handle(1);
    void* ui_name = FakeDatarefs::handle(2);
    fake.by_name["sim/aircraft/view/acf_ICAO"] = iaco;
    fake.strings[iaco] = "A20N";
    fake.by_name["sim/aircraft/view/acf_ui_name"] = ui_name;
    fake.strings[ui_name] = "Toliss Airbus A320 Neo";
    fake.by_name["sim/autopilot/heading"] = FakeDatarefs::handle(3);
    fake.type_bits[FakeDatarefs::handle(3)] = 2;  // Float
    CapturingLogger logger;
    CallbackSpies spies;
    zoal::LedState leds;

    const auto result = zoal::try_load_profile(fake.accessors(), logger, root.root, spies.callbacks(), leds);
    assert(!result.error);
    assert(result.file == (root.root / "profiles" / "A20N.yaml").generic_string());
    assert(result.profile.metadata);
    assert(result.profile.metadata->name == "Toliss A320 NEO");

    // The configurator was told which file is active, and no "Default" warning.
    assert(spies.active.size() == 1);
    assert(spies.active[0].first == (root.root / "profiles" / "A20N.yaml").generic_string());
    assert(spies.active[0].second == "Toliss A320 NEO");
    assert(spies.spoken.empty());
    assert(spies.reset_calls == 1);

    // The section walk ran in Go's order.
    const auto logs = logger.snapshot();
    assert(contains(logs, "Loading LEDs"));
    assert(contains(logs, "Loading Datas"));
    assert(contains(logs, "Loading Knobs"));
    assert(contains(logs, "Loading Conditions"));
    assert(contains(logs, "Successfully loaded profile"));
    assert(contains(logs, "-- Loading LED: HDG"));
    assert(contains(logs, "-- Loading Condition: BUS_VOLTAGE"));
    assert(contains(logs, "---- Compiling expression: GetFloatData(myDataref) > 0.900000"));

    // The condition compiled; the LED On/Off closures drive the LED state.
    assert(result.profile.conditions);
    assert(result.profile.conditions->bus_voltage.compiled.size() == 1);
    assert(result.profile.leds);
    assert(result.profile.leds->hdg.on);
    result.profile.leds->hdg.on();
    assert(leds.autopilot_w() == zoal::led::LED_HEADING);
    result.profile.leds->hdg.off();
    assert(leds.autopilot_w() == 0);
}

void test_try_load_profile_default_fallback() {
    TempRoot root("default_fallback");
    write_file(root.root / "profiles" / "default.yaml",
               "metadata:\n    name: Default\n    selectors:\n        - Anything\n");

    FakeDatarefs fake;
    void* iaco = FakeDatarefs::handle(1);
    fake.by_name["sim/aircraft/view/acf_ICAO"] = iaco;
    fake.strings[iaco] = "NOPE";  // no profile for this ICAO
    CapturingLogger logger;
    CallbackSpies spies;
    zoal::LedState leds;

    const auto result = zoal::try_load_profile(fake.accessors(), logger, root.root, spies.callbacks(), leds);
    assert(result.profile.metadata);
    assert(result.profile.metadata->name == "Default");
    assert(result.file == (root.root / "profiles" / "default.yaml").generic_string());
    // The fallback error is discarded, and the "Default" name triggers the
    // speak warning.
    assert(!result.error);
    assert(spies.spoken.size() == 1);
    assert(spies.spoken[0] == "Warning! No Plane specific profile found! Using default profile!");
    assert(spies.active.size() == 1);
    assert(contains(logger.snapshot(),
                    "Cannot loading BravoProfile for NOPE: profile \"NOPE\" not found in user profiles or default profiles, using default"));
}

void test_try_load_profile_selector_scan() {
    TempRoot root("selector_scan");
    // Two files with the A20N prefix: the first has a non-matching selector,
    // the second matches. Sorted order decides; the last match wins.
    write_file(root.root / "user profiles" / "A20N_a.yaml",
               "metadata:\n    name: A\n    selectors:\n        - OtherPlane\n");
    write_file(root.root / "user profiles" / "A20N_b.yaml",
               "metadata:\n    name: B\n    selectors:\n        - Toliss Airbus A320 Neo\n");
    write_file(root.root / "user profiles" / "B738.yaml",
               "metadata:\n    name: C\n    selectors:\n        - Toliss Airbus A320 Neo\n");

    FakeDatarefs fake;
    void* iaco = FakeDatarefs::handle(1);
    void* ui_name = FakeDatarefs::handle(2);
    fake.by_name["sim/aircraft/view/acf_ICAO"] = iaco;
    fake.strings[iaco] = "A20N";
    fake.by_name["sim/aircraft/view/acf_ui_name"] = ui_name;
    fake.strings[ui_name] = "Toliss Airbus A320 Neo";
    CapturingLogger logger;
    CallbackSpies spies;
    zoal::LedState leds;

    const auto result = zoal::try_load_profile(fake.accessors(), logger, root.root, spies.callbacks(), leds);
    assert(result.profile.metadata);
    // B738 does not have the A20N prefix → never checked; A20N_a does not
    // match the ui name → skipped; A20N_b matches → loaded.
    assert(result.profile.metadata->name == "B");
    assert(contains(logger.snapshot(), "Checking profile: A20N_a.yaml"));
    assert(contains(logger.snapshot(), "Checking profile: A20N_b.yaml"));
    assert(!contains(logger.snapshot(), "Checking profile: B738.yaml"));
    assert(contains(logger.snapshot(), "Skipping profile A20N_a.yaml for OtherPlane, ui name: Toliss Airbus A320 Neo"));
    // The selector scan runs after the IACO load; with a matching ui name the
    // last match wins over the earlier file.
    assert(result.file == (root.root / "user profiles" / "A20N_b.yaml").generic_string());
}

void test_try_load_profile_xp11_fallback() {
    TempRoot root("xp11");
    write_file(root.root / "profiles" / "A20N.yaml",
               "metadata:\n    name: Toliss A320 NEO\n    selectors:\n        - Cessna 172\n");

    FakeDatarefs fake;
    void* iaco = FakeDatarefs::handle(1);
    void* descrip = FakeDatarefs::handle(2);
    fake.by_name["sim/aircraft/view/acf_ICAO"] = iaco;
    fake.strings[iaco] = "A20N";
    // No acf_ui_name: the XP11 warning pair fires, then acf_descrip is used.
    fake.by_name["sim/aircraft/view/acf_descrip"] = descrip;
    fake.strings[descrip] = "Cessna 172";
    CapturingLogger logger;
    CallbackSpies spies;
    zoal::LedState leds;

    const auto result = zoal::try_load_profile(fake.accessors(), logger, root.root, spies.callbacks(), leds);
    assert(contains(logger.snapshot(), "Dataref sim/aircraft/view/acf_ui_name not found, cannot load profile based on aircraft name"));
    assert(contains(logger.snapshot(), "This is likely XP11"));
    assert(result.profile.metadata);
    assert(result.profile.metadata->name == "Toliss A320 NEO");
}

void test_try_load_profile_recovers_from_panic() {
    TempRoot root("panic");
    FakeDatarefs fake;
    fake.throw_on_find = true;  // FindDataRef throws → Go's deferred recover
    CapturingLogger logger;
    CallbackSpies spies;
    zoal::LedState leds;

    const auto result = zoal::try_load_profile(fake.accessors(), logger, root.root, spies.callbacks(), leds);
    assert(contains(logger.snapshot(), "Recovered from panic: boom"));
    assert(!result.profile.metadata);
    assert(result.file.empty());
    assert(!result.error);
    assert(spies.reset_calls == 0);  // setup never ran
}

void test_try_load_profile_setup_error() {
    TempRoot root("setup_error");
    // The bus_voltage condition has a missing operator → the section errors,
    // setup logs and returns Go's "Loaded profile with errors".
    write_file(root.root / "profiles" / "A20N.yaml",
               "metadata:\n    name: Toliss A320 NEO\n"
               "conditions:\n"
               "    bus_voltage:\n"
               "        datarefs:\n"
               "            - dataref_str: sim/autopilot/heading\n"
               "        condition: all\n");

    FakeDatarefs fake;
    void* iaco = FakeDatarefs::handle(1);
    fake.by_name["sim/aircraft/view/acf_ICAO"] = iaco;
    fake.strings[iaco] = "A20N";
    fake.by_name["sim/autopilot/heading"] = FakeDatarefs::handle(3);
    fake.type_bits[FakeDatarefs::handle(3)] = 2;  // Float
    CapturingLogger logger;
    CallbackSpies spies;
    zoal::LedState leds;

    const auto result = zoal::try_load_profile(fake.accessors(), logger, root.root, spies.callbacks(), leds);
    assert(result.error);
    assert(*result.error == "Loaded profile with errors");
    assert(contains(logger.snapshot(), "Error loading Conditions: Condition missing operator: BUS_VOLTAGE"));
    assert(contains(logger.snapshot(), "Loaded profile with errors"));
}

void test_setup_profile_fills_sections() {
    TempRoot root("setup_sections");
    write_file(root.root / "profiles" / "A20N.yaml",
               "metadata:\n    name: Toliss A320 NEO\n"
               "buttons:\n    hdg:\n        single_click:\n            - command_str: sim/autopilot/heading\n");

    FakeDatarefs fake;
    void* iaco = FakeDatarefs::handle(1);
    fake.by_name["sim/aircraft/view/acf_ICAO"] = iaco;
    fake.strings[iaco] = "A20N";
    fake.by_name["sim/autopilot/heading"] = FakeDatarefs::handle(3);
    fake.type_bits[FakeDatarefs::handle(3)] = 2;  // Float
    CapturingLogger logger;
    CallbackSpies spies;
    zoal::LedState leds;

    const auto result = zoal::try_load_profile(fake.accessors(), logger, root.root, spies.callbacks(), leds);
    assert(result.profile.metadata);
    // setup fills metadata, data, conditions, knobs and leds — but never
    // buttons or trim_wheels.
    assert(result.profile.buttons);
    assert(result.profile.buttons->hdg.single_click.size() == 1);
    assert(result.profile.buttons->hdg.single_click[0].command_str == "sim/autopilot/heading");
    assert(!result.profile.trim_wheels);
    assert(result.profile.data);
    assert(result.profile.knobs);
    assert(result.profile.conditions);
    assert(result.profile.leds);
    assert(!result.error);
}

void test_setup_profile_error_keeps_previous_value() {
    TempRoot root("setup_error_keep");
    // The condition section's first field errors; the walk must stop there and
    // the field keep its previous value (Go: rangeStruct returns on error).
    zoal::Profile profile;
    profile.conditions = zoal::Conditions{};
    profile.conditions->bus_voltage.datarefs = {{"good", nullptr, 0, "", std::nullopt}};

    FakeDatarefs fake;
    void* good = FakeDatarefs::handle(1);
    fake.by_name["good"] = good;
    fake.type_bits[good] = 2;  // Float
    CapturingLogger logger;
    CallbackSpies spies;
    zoal::LedState leds;

    const auto err = zoal::setup_profile(profile, fake.accessors(), logger, spies.callbacks(), leds);
    assert(err);
    assert(*err == "Loaded profile with errors");
    // The failing field keeps its previous (empty compiled) value; the walk
    // stops at BUS_VOLTAGE, so RETRACTABLE_GEAR was never walked.
    assert(profile.conditions->bus_voltage.compiled.empty());
    const auto logs = logger.snapshot();
    assert(contains(logs, "-- Loading Condition: BUS_VOLTAGE"));
    assert(!contains(logs, "-- Loading Condition: RETRACTABLE_GEAR"));
    assert(contains(logs, "Error loading Conditions: Condition missing operator: BUS_VOLTAGE"));
}

void test_load_dataref_profile_resolves_handles() {
    FakeDatarefs fake;
    void* good = FakeDatarefs::handle(1);
    fake.by_name["good"] = good;
    fake.type_bits[good] = 2;
    CapturingLogger logger;
    const auto accessors = fake.accessors();

    zoal::DatarefProfile profile;
    profile.datarefs = {{"good", nullptr, 0}, {"missing", nullptr, 0}, {"", nullptr, 0}};
    zoal::load_dataref_profile("AP_ALT_STEP", profile, accessors, logger);
    assert(profile.datarefs.size() == 3);
    assert(profile.datarefs[0].dataref == good);
    assert(profile.datarefs[1].dataref == nullptr);
    assert(profile.datarefs[2].dataref == nullptr);
    assert(contains(logger.snapshot(), "---- No datarefs specified for AP_ALT_STEP") == false);

    // An empty (or `datarefs: []`) section logs the line — the documented
    // nil-vs-empty divergence from Go.
    zoal::DatarefProfile empty;
    zoal::load_dataref_profile("AP_ALT_STEP", empty, accessors, logger);
    assert(contains(logger.snapshot(), "---- No datarefs specified for AP_ALT_STEP"));
}

void test_shipped_profiles() {
    // make test compiles with the repo root as the working directory; derive
    // the root from __FILE__ so the test also works run from elsewhere.
    std::filesystem::path repo_root = std::filesystem::path(__FILE__).parent_path().parent_path();
    if (repo_root.empty()) repo_root = ".";

    CapturingLogger logger;
    std::vector<std::filesystem::path> files;
    for (const auto& entry : std::filesystem::directory_iterator(repo_root / "profiles"))
        files.push_back(entry.path());
    std::sort(files.begin(), files.end());
    assert(!files.empty());

    for (const auto& file : files) {
        const auto result = zoal::load_profile(file.stem().string(), repo_root, logger);
        assert(!result.error);
        assert(result.profile.metadata);
        assert(result.file == file.lexically_normal().generic_string());
    }
    // default.yaml must load with the "Default" metadata name.
    const auto def = zoal::load_profile("default", repo_root, logger);
    assert(!def.error);
    assert(def.profile.metadata->name == "Default");
}

}  // namespace

int main() {
    test_load_profile_user_first_and_fallback();
    test_load_profile_not_found();
    test_load_profile_malformed_is_skipped();
    test_load_profile_directory_and_symlink_skipped_silently();
    test_load_profile_empty_file();
    test_load_condition_profile_errors();
    test_load_condition_profile_thresholds();
    test_try_load_profile_no_icao();
    test_try_load_profile_happy_path();
    test_try_load_profile_default_fallback();
    test_try_load_profile_selector_scan();
    test_try_load_profile_xp11_fallback();
    test_try_load_profile_recovers_from_panic();
    test_try_load_profile_setup_error();
    test_setup_profile_fills_sections();
    test_setup_profile_error_keeps_previous_value();
    test_load_dataref_profile_resolves_handles();
    test_shipped_profiles();
    std::printf("profile_loader_test: OK\n");
    return 0;
}