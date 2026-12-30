#pragma once
//
// Profile schema types — C++ counterpart of pkg/shared.go.
//
// Migration step 2 of docs/migration-cgo-bridge.md. Mechanical translation:
//
//   Go                    C++
//   ------------------    ------------------------------
//   string                std::string
//   int                   int
//   *float32              std::optional<float>
//   *float64              std::optional<double>
//   *int                  std::optional<int>
//   []T                   std::vector<T>
//   interface{} (runtime)  void*  (goplane's DataRef is `typedef void*
//                          XPLMDataRef`, so dataref handles map 1:1)
//   func()                std::function<void()>
//   *T (nil-able section)  std::optional<T>
//   embedded struct        public inheritance
//
// Member names are snake_case and match the YAML keys they serialize from
// (the Go side used PascalCase field names with matching yaml tags). This is
// the schema's source of truth; keep frontend/src/models.ts in step with it.
//
// Deliberate differences from the Go schema:
//   - DatarefCondition has no Expr/Env fields: the expr-lang VM program and
//     its environment are replaced by the tiny condition evaluator added in
//     step 6 (src/condition_eval.h).
//   - ConditionProfile carries a `compiled` vector: the C++ replacement for
//     the per-entry Expr/Env the Go side fills at load time.
//   - Runtime handles (Go `interface{}` fields tagged yaml:"-") are void*
//     here; they are never serialized.

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace zoal {

// The five dataref types the Go side dispatches on. Mirrors goplane
// dataAccess.DataRefType (XPLMGetDataRefTypes returns these bitflags:
// Int=1, Float=2, Double=4, FloatArray=8, IntArray=16). A dataref can carry
// several bits, and Go's dispatch order picks the first match — Float, Int,
// FloatArray, IntArray, Double (pkg/xplane/utils.go dataValue;
// pkg/xplane/profile.go codegen). resolve_dataref_type (condition_eval.h) is
// the single place that order lives on the C++ side.
enum class DatarefType { Float, Int, FloatArray, IntArray, Double };

// The six comparison operators a YAML condition may use (utils.go
// isOperatorSupported). A dataref value is compared against the profile's
// threshold with IEEE semantics — expr-lang widens float32 to float64 first,
// so the evaluator's double comparisons match Go exactly, NaN included.
enum class Comparison { Eq, Ne, Lt, Le, Gt, Ge };

// One compiled YAML condition entry — the C++ replacement for an expr-lang
// program. The loader (step 7, src/profile_loader.cpp) fills type via
// resolve_dataref_type, op via parse_comparison, and threshold via
// normalize_threshold (which mirrors profile.go's %f / %d codegen quirks
// exactly).
struct CompiledCondition {
    DatarefType type = DatarefType::Float;
    void* dataref = nullptr;
    int index = 0;  // array element index; unused for scalar types
    Comparison op = Comparison::Eq;
    double threshold = 0.0;
};

// Go: pkg.Command
struct Command {
    std::string command_str;  // yaml: command_str
    void* command = nullptr;  // runtime handle, not serialized
};

// Go: pkg.Dataref
struct Dataref {
    std::string dataref_str;  // yaml: dataref_str
    void* dataref = nullptr;  // runtime handle, not serialized
    int index = 0;            // yaml: index — element index for array datarefs
};

// Go: pkg.DatarefCondition
struct DatarefCondition {
    std::string dataref_str;            // yaml: dataref_str
    void* dataref = nullptr;            // runtime handle, not serialized
    int index = 0;                      // yaml: index
    std::string op;                      // yaml: operator ("operator" is a C++ keyword)
    std::optional<float> threshold;      // yaml: threshold
};

// Go: pkg.Metadata
struct Metadata {
    std::string name;
    std::string description;
    std::vector<std::string> selectors;
};

// Go: pkg.ConditionProfile
struct ConditionProfile {
    std::vector<DatarefCondition> datarefs;
    std::string condition;  // yaml: condition
    // The C++ replacement for the per-entry Expr/Env the Go side fills at
    // load time (step 7): one CompiledCondition per YAML entry that has both
    // a resolved dataref handle and a supported operator. evaluateCondition
    // folds these with any/all semantics; Go keeps the expr-lang programs on
    // the entries themselves.
    std::vector<CompiledCondition> compiled;
};

// Go: pkg.DatarefProfile
struct DatarefProfile {
    std::vector<Dataref> datarefs;
};

// Go: pkg.LEDProfile (embeds ConditionProfile inline)
struct LEDProfile : ConditionProfile {
    std::function<void()> on;   // runtime, not serialized
    std::function<void()> off;  // runtime, not serialized
};

// Go: pkg.DataProfile (embeds DatarefProfile inline)
struct DataProfile : DatarefProfile {
    std::optional<float> value;  // yaml: value
};

// Go: pkg.KnobProfile (embeds DatarefProfile inline)
struct KnobProfile : DatarefProfile {
    std::vector<Command> commands;  // yaml: commands
};

// Go: pkg.ButtonProfile
struct ButtonProfile {
    std::vector<Command> single_click;  // yaml: single_click
    std::vector<Command> double_click;  // yaml: double_click
};

// Go: pkg.Knobs
struct Knobs {
    KnobProfile ap_hdg;  // yaml: ap_hdg
    KnobProfile ap_vs;   // yaml: ap_vs
    KnobProfile ap_alt;  // yaml: ap_alt
    KnobProfile ap_ias;  // yaml: ap_ias
    KnobProfile ap_crs;  // yaml: ap_crs
};

// Go: pkg.Leds
struct Leds {
    LEDProfile hdg;                 // yaml: hdg
    LEDProfile nav;                 // yaml: nav
    LEDProfile alt;                 // yaml: alt
    LEDProfile apr;                 // yaml: apr
    LEDProfile vs;                  // yaml: vs
    LEDProfile ap;                  // yaml: ap
    LEDProfile ias;                 // yaml: ias
    LEDProfile rev;                 // yaml: rev
    LEDProfile gear;                // yaml: gear
    LEDProfile master_warn;         // yaml: master_warn
    LEDProfile master_caution;      // yaml: master_caution
    LEDProfile fire;                // yaml: fire
    LEDProfile oil_low_pressure;    // yaml: oil_low_pressure
    LEDProfile fuel_low_pressure;   // yaml: fuel_low_pressure
    LEDProfile anti_ice;            // yaml: anti_ice
    LEDProfile eng_starter;         // yaml: eng_starter
    LEDProfile apu;                 // yaml: apu
    LEDProfile vacuum;              // yaml: vacuum
    LEDProfile hydro_low_pressure;  // yaml: hydro_low_pressure
    LEDProfile aux_fuel_pump;       // yaml: aux_fuel_pump
    LEDProfile parking_brake;       // yaml: parking_brake
    LEDProfile volt_low;            // yaml: volt_low
    LEDProfile doors;               // yaml: doors
};

// Go: pkg.Data — knobs whose step depends on turn speed. Some planes handle
// this themselves via datarefs; otherwise the profile supplies a default step.
struct Data {
    DataProfile ap_alt_step;  // yaml: ap_alt_step
    DataProfile ap_vs_step;   // yaml: ap_vs_step
    DataProfile ap_ias_step;  // yaml: ap_ias_step
    // How long a first AP button press waits for a second one before it counts
    // as a single click. Not in the Go plugin, which hardcoded the wait.
    DataProfile double_click_threshold_ms;  // yaml: double_click_threshold_ms
};

// Go: pkg.TrimWheels
struct TrimWheels {
    std::string up_cmd;                  // yaml: up_cmd
    std::string down_cmd;                // yaml: down_cmd
    std::optional<double> sensitivity;   // yaml: sensitivity
    std::optional<int> window_ms;        // yaml: window_ms
};

// Go: pkg.Conditions — decides whether LEDs are on at all (e.g. all LEDs off
// when bus voltage is too low; gear LED off when the plane has no retractable
// gear).
struct Conditions {
    ConditionProfile bus_voltage;         // yaml: bus_voltage
    ConditionProfile retractable_gear;    // yaml: retractable_gear
};

// Go: pkg.Buttons
struct Buttons {
    ButtonProfile hdg;  // yaml: hdg
    ButtonProfile nav;  // yaml: nav
    ButtonProfile alt;  // yaml: alt
    ButtonProfile apr;  // yaml: apr
    ButtonProfile vs;   // yaml: vs
    ButtonProfile ap;   // yaml: ap
    ButtonProfile ias;  // yaml: ias
    ButtonProfile rev;  // yaml: rev
};

// Go: pkg.Profile — the top-level YAML document. Go models the sections as
// nil-able pointers; std::optional mirrors the nil checks exactly.
struct Profile {
    std::optional<Metadata> metadata;      // yaml: metadata
    std::optional<Buttons> buttons;        // yaml: buttons
    std::optional<Knobs> knobs;            // yaml: knobs
    std::optional<Leds> leds;              // yaml: leds
    std::optional<Data> data;              // yaml: data
    std::optional<TrimWheels> trim_wheels;  // yaml: trim_wheels
    std::optional<Conditions> conditions;  // yaml: conditions
};

}  // namespace zoal