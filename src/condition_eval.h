#pragma once
//
// Migration step 6 of docs/migration-cgo-bridge.md — the C++ twin of
// pkg/xplane/utils.go, plus the condition evaluator that replaces expr-lang.
//
// How conditions work on the Go side: pkg/xplane/profile.go generates one tiny
// expression source per YAML condition entry ("GetFloatData(myDataref) >
// 0.100000"), compiles it with expr-lang, and evaluateCondition runs the
// program every tick. The C++ side replaces the VM with plain data: the loader
// (step 7) parses each entry into a CompiledCondition, and the functions here
// fold them with any/all semantics. The boolean result is identical for the
// same inputs: expr-lang widens every float32 dataref value to float64 before
// comparing (vm/runtime/helpers[generated].go: float64(x) == float64(y)), so
// a double-based evaluator is exactly equivalent, NaN/Inf included.
//
// All XPLM dataref access goes through the DatarefAccessors seam — the
// migration plan's "function pointers". Nothing in this file references an
// XPLM symbol, so the headless unit tests inject fake datarefs, and the real
// XPLM-backed accessors are wired in at step 12, when the C++ sources join the
// plugin build.
//
// Deliberate differences from the Go side (each documented at its point of use):
//   - rangeStruct (utils.go) is reflection-only and has no C++ counterpart;
//     step 7 iterates the profile fields explicitly.
//   - dataValue on an empty array dataref: Go panics on the [0] access;
//     C++ returns (0, false).
//   - evaluateCondition on an out-of-range array index: Go's expr runtime
//     errors and the entry is skipped; C++ logs its own message and skips.
//   - normalize_threshold on an out-of-range int() conversion: both sides are
//     implementation-defined (Go: conversion discards, implementation-specific;
//     C++: UB). YAML authors control the inputs.

#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "led_state.h"
#include "logger.h"
#include "types.h"

namespace zoal {

// Resolve a goplane type bitmask to the one type Go's dispatch order picks.
// nullopt when no supported bit is set — the Go codegen errors there
// ("Dataref type not supported: %v"); step 7's loader turns that into a
// profile-load error.
std::optional<DatarefType> resolve_dataref_type(int type_bits);

// Go: utils.go isOperatorSupported. Kept for the 1:1 name parity; the
// step 7 loader uses parse_comparison, which returns nullopt for anything
// outside this set (profile.go: "Unsupported operator found: %s").
bool isOperatorSupported(const std::string& op);

// Map a YAML operator string to its Comparison. nullopt when unsupported —
// the same six operators as Go's isOperatorSupported.
std::optional<Comparison> parse_comparison(const std::string& op);

// The dataref read seam — the migration plan's "function pointers". Every
// XPLM call the evaluator makes goes through here, so headless tests inject
// fake datarefs and the real XPLM-backed implementation is one factory away
// (step 12). The scalar getters widen exactly as the Go side does (float32 →
// float64 and int → float64 are both lossless for their inputs); the array
// readers return nullopt for an out-of-range index (Go: expr runtime error →
// entry skipped in evaluateCondition; panic in dataValue — see the header
// note).
struct DatarefAccessors {
    std::function<void*(const std::string&)> find_dataref;               // Go: dataAccess.FindDataRef
    std::function<std::string(void*)> get_string;                            // Go: dataAccess.GetString
    std::function<int(void*)> get_types;                                 // Go: dataAccess.GetDataRefTypes
    std::function<double(void*)> get_float;                                 // Go: dataAccess.GetFloatData
    std::function<double(void*)> get_int;                                     // Go: dataAccess.GetIntData
    std::function<double(void*)> get_double;                                  // Go: dataAccess.GetDoubleData
    std::function<std::optional<double>(void*, int)> get_float_array_at;  // Go: GetFloatArrayData(i)
    std::function<std::optional<double>(void*, int)> get_int_array_at;    // Go: GetIntArrayData(i)
    // Go: dataAccess.GetFloatArrayData (whole-array read). Used only by the
    // flight loop's GEAR path (step 9), which reads the whole gear-position
    // array at once instead of indexing per element. Go returns []float32; the
    // C++ accessor widens each element to double on read (the GEAR LED
    // thresholds 0.01/0.99 are far from float32's precision limit).
    std::function<std::vector<double>(void*)> get_float_array;
    // Go: dataAccess.SetFloatData / SetIntData — the WRITE side of the knob
    // path (cmd.go adjust, step 10). The real implementation (step 12) casts
    // back to the dataref's native width at the XPLM boundary (float32 for
    // float datarefs); the seam keeps the double explicit so adjust()'s
    // float32 arithmetic survives the round trip.
    std::function<void(void*, double)> set_float;
    std::function<void(void*, int)> set_int;
};

// Go: utils.go (*xplaneService).evaluateCondition. Folds the compiled entries
// with any/all semantics: "any" starts false and ORs, anything else starts
// true and ANDs (the shipped profiles use both). Returns (result, valid);
// valid is false when no entry could be evaluated (empty list, or every read
// failed) — callers ignore the condition then, exactly as the Go side does.
//
// Go skips entries whose Expr is nil; the C++ side expresses that
// structurally — the vector only contains compiled entries.
std::pair<bool, bool> evaluateCondition(const std::vector<CompiledCondition>& entries,
                                         bool any, const DatarefAccessors& accessors, Logger& logger);

// Go: utils.go (*xplaneService).dataValue. Reads the FIRST dataref of a
// DataProfile, dispatching on its type bits in Go's order (Float, Int,
// FloatArray, IntArray, Double); falls back to the profile's literal Value
// when there are no datarefs. Returns (value, found).
//
// Mirrored quirk: Go reads array element [0] unconditionally, ignoring the
// Dataref.index field (unlike the condition path, which honours it).
std::pair<double, bool> dataValue(const DataProfile& profile,
                                   const DatarefAccessors& accessors, Logger& logger);

// Go: utils.go (*xplaneService).getDataref. Finds a dataref by name, logging
// Go's exact lines; returns nullptr when not found (Go: nil DataRef).
void* getDataref(const std::string& dataref_str, const DatarefAccessors& accessors,
                 Logger& logger);

// Go: utils.go (*xplaneService).assignOnAndOffFuncs. Maps the UPPERCASE LED
// profile field name — the Go reflect field name (pkg/shared.go: APR, GEAR,
// BUS_VOLTAGE, ...) — to the honeycomb LED on/off pair. The Go side returns
// package-level functions bound to the honeycomb singleton; the C++ side
// returns closures capturing the given LedState, so the state must outlive
// them.
//
// Mirrored quirks:
//   - "BUS_VOLTAGE": on is a no-op, off is AllOff.
//   - "GEAR": both functions are setters — on sets the green bits, off sets
//     the red bits (the "off" function never turns anything off).
//   - unknown name: Go's exact Warningf + nil pair.
std::pair<std::function<void()>, std::function<void()>> assignOnAndOffFuncs(
    const std::string& name, LedState& leds, Logger& logger);

// The threshold a compiled condition compares against, mirroring profile.go's
// codegen: Float/FloatArray/Double thresholds are formatted with Go's %f —
// six decimal places, ties-to-even — and parsed back as a float64 literal;
// Int/IntArray thresholds go through Go's int() (truncation toward zero).
//
// The %f mirror: scale the float32 by 1e6 (exact in double: 24-bit mantissa
// × 20-bit mantissa = 44 bits < 53), round half-to-even (std::nearbyint under
// the default FE_TONEAREST mode), scale back. Go's strconv fixed formatting
// is ties-to-even (internal/strconv/ftoafixed.go), so the results agree to
// the bit.
double normalize_threshold(float threshold, DatarefType type);

}  // namespace zoal