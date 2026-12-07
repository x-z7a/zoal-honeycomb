// Unit tests for src/condition_eval.h — the C++ twin of pkg/xplane/utils.go
// plus the condition evaluator that replaces expr-lang.
//
// Plain asserts, no framework; built and run by the makefile's test
// target. The behaviours under test are the ones the Go side guarantees:
//
//   * isOperatorSupported accepts exactly the six YAML operators
//   * resolve_dataref_type picks the first match in Go's dispatch order
//     (Float, Int, FloatArray, IntArray, Double)
//   * normalize_threshold reproduces Go's %f ties-to-even rounding and int()
//     truncation, bit for bit
//   * evaluateCondition folds with any/all semantics; an out-of-range array
//     index is logged and skipped; valid stays false when nothing evaluates
//   * dataValue dispatches on type bits, reads array element [0] unconditionally
//     (mirrored quirk), falls back to the literal Value
//   * getDataref logs Go's exact lines
//   * assignOnAndOffFuncs mirrors the GEAR and BUS_VOLTAGE quirks and the
//     default warning

#include "condition_eval.h"
#include "test_logger.h"

#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

using zoal_test::CapturingLogger;

// Fake dataref table standing in for XPLM's dataref store: name → handle
// (small ints), handle → type bits / scalar value / array. The per-type call
// counters let the dispatch tests prove which accessor dataValue/evaluateCondition
// actually used.
struct FakeDatarefs {
    std::map<std::string, void*> by_name;
    std::map<void*, int> type_bits;
    std::map<void*, double> scalars;
    std::map<void*, std::vector<double>> arrays;
    int float_calls = 0;
    int int_calls = 0;
    int double_calls = 0;
    int float_array_calls = 0;
    int int_array_calls = 0;

    static void* handle(int n) { return reinterpret_cast<void*>(static_cast<std::uintptr_t>(n)); }

    void reset_counters() {
        float_calls = int_calls = double_calls = float_array_calls = int_array_calls = 0;
    }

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
            ++float_calls;
            return scalar(d);
        };
        a.get_int = [this](void* d) {
            ++int_calls;
            return scalar(d);
        };
        a.get_double = [this](void* d) {
            ++double_calls;
            return scalar(d);
        };
        a.get_float_array_at = [this](void* d, int i) {
            ++float_array_calls;
            return element(arrays[d], i);
        };
        a.get_int_array_at = [this](void* d, int i) {
            ++int_array_calls;
            return element(arrays[d], i);
        };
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

void test_is_operator_supported() {
    assert(zoal::isOperatorSupported("=="));
    assert(zoal::isOperatorSupported("!="));
    assert(zoal::isOperatorSupported(">"));
    assert(zoal::isOperatorSupported(">="));
    assert(zoal::isOperatorSupported("<"));
    assert(zoal::isOperatorSupported("<="));
    assert(!zoal::isOperatorSupported("="));
    assert(!zoal::isOperatorSupported("=>"));
    assert(!zoal::isOperatorSupported("=~"));
    assert(!zoal::isOperatorSupported("==="));
    assert(!zoal::isOperatorSupported(""));
}

void test_parse_comparison() {
    using zoal::Comparison;
    assert(zoal::parse_comparison("==") == Comparison::Eq);
    assert(zoal::parse_comparison("!=") == Comparison::Ne);
    assert(zoal::parse_comparison(">") == Comparison::Gt);
    assert(zoal::parse_comparison(">=") == Comparison::Ge);
    assert(zoal::parse_comparison("<") == Comparison::Lt);
    assert(zoal::parse_comparison("<=") == Comparison::Le);
    assert(!zoal::parse_comparison("="));
    assert(!zoal::parse_comparison("=~"));
}

void test_resolve_dataref_type() {
    using zoal::DatarefType;
    assert(zoal::resolve_dataref_type(2) == DatarefType::Float);       // TypeFloat
    assert(zoal::resolve_dataref_type(1) == DatarefType::Int);         // TypeInt
    assert(zoal::resolve_dataref_type(8) == DatarefType::FloatArray);  // TypeFloatArray
    assert(zoal::resolve_dataref_type(16) == DatarefType::IntArray);   // TypeIntArray
    assert(zoal::resolve_dataref_type(4) == DatarefType::Double);      // TypeDouble
    // First match wins, in Go's dispatch order (Float, Int, FloatArray,
    // IntArray, Double) — the same order utils.go and profile.go share.
    assert(zoal::resolve_dataref_type(2 | 4) == DatarefType::Float);    // Float|Double
    assert(zoal::resolve_dataref_type(1 | 8) == DatarefType::Int);      // Int|FloatArray
    assert(zoal::resolve_dataref_type(0) == std::nullopt);
    assert(zoal::resolve_dataref_type(32) == std::nullopt);  // unsupported bit
}

void test_normalize_threshold() {
    using zoal::DatarefType;
    // Go's %f: six decimal places, ties-to-even (internal/strconv/ftoafixed.go).
    // 0.0078125f is exactly 2^-7; ×1e6 = 7812.5 → ties-to-even → 7812 → 0.007812.
    assert(zoal::normalize_threshold(0.0078125f, DatarefType::Float) == 0.007812);
    // 0.0234375f is exactly 3×2^-7; ×1e6 = 23437.5 → ties-to-even → 23438 → 0.023438.
    assert(zoal::normalize_threshold(0.0234375f, DatarefType::Float) == 0.023438);
    // The classic precision-loss case: 0.1f is 0.100000001490116... in float32;
    // Go's %f prints 0.100000 and the literal parses back to 0.1 as a double.
    assert(zoal::normalize_threshold(0.1f, DatarefType::Float) == 0.1);
    // Double and FloatArray format identically.
    assert(zoal::normalize_threshold(0.0078125f, DatarefType::Double) == 0.007812);
    assert(zoal::normalize_threshold(0.0078125f, DatarefType::FloatArray) == 0.007812);
    // Int/IntArray: Go's int() truncates toward zero.
    assert(zoal::normalize_threshold(2.7f, DatarefType::Int) == 2.0);
    assert(zoal::normalize_threshold(-2.7f, DatarefType::Int) == -2.0);
    assert(zoal::normalize_threshold(0.9f, DatarefType::IntArray) == 0.0);
    // Exact values pass through unchanged.
    assert(zoal::normalize_threshold(1.5f, DatarefType::Float) == 1.5);
    assert(zoal::normalize_threshold(0.0f, DatarefType::Float) == 0.0);
    assert(zoal::normalize_threshold(-0.0f, DatarefType::Float) == -0.0);
}

void test_evaluate_condition() {
    CapturingLogger logger;
    FakeDatarefs fake;
    void* f1 = FakeDatarefs::handle(1);  // float, 5.0
    void* f2 = FakeDatarefs::handle(2);  // float, 10.0
    void* i1 = FakeDatarefs::handle(3);  // int, 7.0
    void* arr = FakeDatarefs::handle(4);  // float array, {1.5, 2.5}
    fake.type_bits[f1] = 2;
    fake.scalars[f1] = 5.0;
    fake.type_bits[f2] = 2;
    fake.scalars[f2] = 10.0;
    fake.type_bits[i1] = 1;
    fake.scalars[i1] = 7.0;
    fake.type_bits[arr] = 8;
    fake.arrays[arr] = {1.5, 2.5};
    const auto accessors = fake.accessors();

    // Empty entry list: the fold result is the identity (false for "any",
    // true for "all"), valid false — callers ignore the condition.
    {
        auto [result, valid] = zoal::evaluateCondition({}, true, accessors, logger);
        assert(!result && !valid);
    }
    {
        auto [result, valid] = zoal::evaluateCondition({}, false, accessors, logger);
        assert(result && !valid);
    }

    // "any" ORs: one true entry is enough.
    {
        const std::vector<zoal::CompiledCondition> entries = {
            make_entry(zoal::DatarefType::Float, f1, 0, ">", 4.0),   // 5 > 4 → true
            make_entry(zoal::DatarefType::Float, f2, 0, ">", 20.0),  // 10 > 20 → false
        };
        auto [result, valid] = zoal::evaluateCondition(entries, true, accessors, logger);
        assert(result && valid);
    }

    // "all" ANDs: one false entry is enough.
    {
        const std::vector<zoal::CompiledCondition> entries = {
            make_entry(zoal::DatarefType::Float, f1, 0, ">", 4.0),   // true
            make_entry(zoal::DatarefType::Int, i1, 0, "==", 7.0),    // 7 == 7 → true
        };
        auto [result, valid] = zoal::evaluateCondition(entries, false, accessors, logger);
        assert(result && valid);
        const std::vector<zoal::CompiledCondition> bad = {
            make_entry(zoal::DatarefType::Float, f1, 0, ">", 4.0),   // true
            make_entry(zoal::DatarefType::Float, f2, 0, ">", 100.0),  // false
        };
        auto [result2, valid2] = zoal::evaluateCondition(bad, false, accessors, logger);
        assert(!result2 && valid2);
    }

    // Every entry reads through the accessor its type selects.
    {
        fake.reset_counters();
        const std::vector<zoal::CompiledCondition> entries = {
            make_entry(zoal::DatarefType::Float, f1, 0, "==", 5.0),
            make_entry(zoal::DatarefType::Int, i1, 0, "==", 7.0),
            make_entry(zoal::DatarefType::FloatArray, arr, 0, "==", 1.5),
            make_entry(zoal::DatarefType::FloatArray, arr, 1, "==", 2.5),
        };
        auto [result, valid] = zoal::evaluateCondition(entries, false, accessors, logger);
        assert(result && valid);
        assert(fake.float_calls == 1 && fake.int_calls == 1 && fake.float_array_calls == 2);
    }

    // Out-of-range array index: logged and skipped, valid stays false (Go's
    // expr runtime errors here and the entry is skipped the same way).
    {
        const std::vector<zoal::CompiledCondition> entries = {
            make_entry(zoal::DatarefType::FloatArray, arr, 5, ">", 0.0),
        };
        auto [result, valid] = zoal::evaluateCondition(entries, true, accessors, logger);
        assert(!result && !valid);
        const auto msgs = logger.snapshot();
        assert(msgs.size() == 1);
        assert(msgs[0] == "Error running expression: array index 5 out of range");
    }

    // IEEE semantics through the double comparisons: NaN fails every
    // comparison except !=, exactly as expr-lang gives (it widens float32 to
    // float64 first; both sides here are already double).
    {
        const double nan = std::nan("");
        const std::vector<zoal::CompiledCondition> entries = {
            make_entry(zoal::DatarefType::Float, f1, 0, "==", nan),
        };
        auto [result, valid] = zoal::evaluateCondition(entries, true, accessors, logger);
        assert(!result && valid);
        const std::vector<zoal::CompiledCondition> ne = {
            make_entry(zoal::DatarefType::Float, f1, 0, "!=", nan),
        };
        auto [result2, valid2] = zoal::evaluateCondition(ne, true, accessors, logger);
        assert(result2 && valid2);
    }
}

void test_data_value() {
    CapturingLogger logger;
    FakeDatarefs fake;
    void* f = FakeDatarefs::handle(1);
    void* i = FakeDatarefs::handle(2);
    void* d = FakeDatarefs::handle(3);
    void* fa = FakeDatarefs::handle(4);
    void* ia = FakeDatarefs::handle(5);
    void* empty_arr = FakeDatarefs::handle(6);
    void* unknown = FakeDatarefs::handle(7);
    fake.type_bits[f] = 2;
    fake.scalars[f] = 5.0;
    fake.type_bits[i] = 1;
    fake.scalars[i] = 7.0;
    fake.type_bits[d] = 4;
    fake.scalars[d] = 9.5;
    fake.type_bits[fa] = 8;
    fake.arrays[fa] = {1.5, 2.5};
    fake.type_bits[ia] = 16;
    fake.arrays[ia] = {3.5, 4.5};
    fake.type_bits[empty_arr] = 8;  // empty array: Go panics here; C++ returns (0, false)
    // unknown keeps no type bits → unsupported.
    const auto accessors = fake.accessors();

    // No datarefs, Value set → (value, true).
    {
        zoal::DataProfile profile;
        profile.value = 3.0f;
        auto [v, ok] = zoal::dataValue(profile, accessors, logger);
        assert(v == 3.0 && ok);
    }

    // No datarefs, no Value → (0, false).
    {
        zoal::DataProfile profile;
        auto [v, ok] = zoal::dataValue(profile, accessors, logger);
        assert(v == 0.0 && !ok);
    }

    // Null dataref handle → (0, false), no accessor call.
    {
        zoal::DataProfile profile;
        profile.datarefs.push_back(zoal::Dataref{{}, nullptr, 0});
        auto [v, ok] = zoal::dataValue(profile, accessors, logger);
        assert(v == 0.0 && !ok);
    }

    // Only the FIRST dataref is read (mirrored quirk), and each type selects
    // its own accessor.
    {
        zoal::DataProfile profile;
        profile.datarefs.push_back(zoal::Dataref{"float", f, 0});
        profile.datarefs.push_back(zoal::Dataref{"int", i, 0});  // ignored by Go too
        auto [v, ok] = zoal::dataValue(profile, accessors, logger);
        assert(v == 5.0 && ok);
        assert(fake.float_calls == 1 && fake.int_calls == 0);
    }
    {
        zoal::DataProfile profile;
        profile.datarefs.push_back(zoal::Dataref{"int", i, 0});
        auto [v, ok] = zoal::dataValue(profile, accessors, logger);
        assert(v == 7.0 && ok);
        assert(fake.int_calls == 1);
    }
    {
        zoal::DataProfile profile;
        profile.datarefs.push_back(zoal::Dataref{"double", d, 0});
        auto [v, ok] = zoal::dataValue(profile, accessors, logger);
        assert(v == 9.5 && ok);
        assert(fake.double_calls == 1);
    }
    {
        // Arrays: Go reads element [0] unconditionally, ignoring Dataref.index.
        zoal::DataProfile profile;
        profile.datarefs.push_back(zoal::Dataref{"float array", fa, 1});
        auto [v, ok] = zoal::dataValue(profile, accessors, logger);
        assert(v == 1.5 && ok);
        assert(fake.float_array_calls == 1);

        profile.datarefs[0] = zoal::Dataref{"int array", ia, 1};
        auto [v2, ok2] = zoal::dataValue(profile, accessors, logger);
        assert(v2 == 3.5 && ok2);
        assert(fake.int_array_calls == 1);
    }

    // Unsupported type bits → Go's error line, (0, false).
    {
        zoal::DataProfile profile;
        profile.datarefs.push_back(zoal::Dataref{"unknown", unknown, 0});
        auto [v, ok] = zoal::dataValue(profile, accessors, logger);
        assert(v == 0.0 && !ok);
        const auto msgs = logger.snapshot();
        assert(msgs.size() == 1);
        assert(msgs[0] == "Dataref type not supported: 0");
    }

    // Empty array: Go panics on the [0] access; C++ returns (0, false)
    // (deliberate difference).
    {
        zoal::DataProfile profile;
        profile.datarefs.push_back(zoal::Dataref{"empty", empty_arr, 0});
        auto [v, ok] = zoal::dataValue(profile, accessors, logger);
        assert(v == 0.0 && !ok);
    }
}

void test_get_dataref() {
    CapturingLogger logger;
    FakeDatarefs fake;
    fake.by_name["sim/flightmodel/position/y_agl"] = FakeDatarefs::handle(1);
    const auto accessors = fake.accessors();

    void* found = zoal::getDataref("sim/flightmodel/position/y_agl", accessors, logger);
    assert(found == FakeDatarefs::handle(1));
    void* missing = zoal::getDataref("does/not/exist", accessors, logger);
    assert(missing == nullptr);

    const auto msgs = logger.snapshot();
    // getDataref logs on every call: found → Infof, missing → Infof + Errorf.
    assert(msgs.size() == 3);
    assert(msgs[0] == "---- Finding dataref: sim/flightmodel/position/y_agl");
    assert(msgs[1] == "---- Finding dataref: does/not/exist");
    assert(msgs[2] == "Dataref not found: does/not/exist");
}

void test_assign_on_and_off_funcs() {
    CapturingLogger logger;
    zoal::LedState leds;

    // The common shape: on/off toggle the matching bit.
    {
        auto [on, off] = zoal::assignOnAndOffFuncs("APR", leds, logger);
        on();
        assert(leds.autopilot_w() == zoal::led::LED_APR);
        off();
        assert(leds.autopilot_w() == 0);
    }

    // Mirrored quirk: GEAR's "off" is another setter — it lights the red
    // bits, never turns anything off.
    {
        auto [on, off] = zoal::assignOnAndOffFuncs("GEAR", leds, logger);
        on();
        assert(leds.landing_gear_w() ==
               (zoal::led::LED_LEFT_GEAR_GREEN | zoal::led::LED_NOSE_GEAR_GREEN |
                zoal::led::LED_RIGHT_GEAR_GREEN));
        off();
        assert(leds.landing_gear_w() ==
               (zoal::led::LED_LEFT_GEAR_RED | zoal::led::LED_NOSE_GEAR_RED |
                zoal::led::LED_RIGHT_GEAR_RED));
    }

    // Mirrored quirk: BUS_VOLTAGE's on is a no-op, off is AllOff.
    {
        leds.OnLEDFuelPump();
        auto [on, off] = zoal::assignOnAndOffFuncs("BUS_VOLTAGE", leds, logger);
        on();
        assert(leds.annunciator_w2() == zoal::led::LED_FUEL_PUMP);  // unchanged
        off();
        assert(leds.annunciator_w2() == 0);
        assert(leds.consume_changed());
    }

    // Every known field name resolves to a non-empty pair; the unknown ones
    // warn with Go's exact text.
    {
        const std::vector<std::string> known = {
            "APR", "ALT", "VS", "HDG", "NAV", "REV", "IAS", "AP", "BUS_VOLTAGE", "GEAR",
            "MASTER_WARN", "MASTER_CAUTION", "FIRE", "VOLT_LOW", "OIL_LOW_PRESSURE",
            "FUEL_LOW_PRESSURE", "ANTI_ICE", "ENG_STARTER", "APU", "VACUUM",
            "HYDRO_LOW_PRESSURE", "PARKING_BRAKE", "DOORS", "AUX_FUEL_PUMP",
        };
        for (const std::string& name : known) {
            auto [on, off] = zoal::assignOnAndOffFuncs(name, leds, logger);
            assert(on && off);
            off();  // clear whatever the pair set
        }
        auto [on, off] = zoal::assignOnAndOffFuncs("RETRACTABLE_GEAR", leds, logger);
        assert(!on && !off);
        const auto msgs = logger.snapshot();
        assert(msgs.size() == 1);
        assert(msgs[0] == "No on/off functions found for: RETRACTABLE_GEAR");
    }
}

}  // namespace

int main() {
    test_is_operator_supported();
    test_parse_comparison();
    test_resolve_dataref_type();
    test_normalize_threshold();
    test_evaluate_condition();
    test_data_value();
    test_get_dataref();
    test_assign_on_and_off_funcs();
    std::printf("condition_eval_test: OK\n");
    return 0;
}