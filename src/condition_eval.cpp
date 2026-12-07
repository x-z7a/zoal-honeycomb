#include "condition_eval.h"

#include <cmath>
#include <string>
#include <utility>

namespace zoal {

std::optional<DatarefType> resolve_dataref_type(int type_bits) {
    // Go's dispatch order, first match wins: Float, Int, FloatArray, IntArray,
    // Double. The bits are goplane dataAccess.DataRefType flags (Int=1,
    // Float=2, Double=4, FloatArray=8, IntArray=16).
    if ((type_bits & 2) > 0) return DatarefType::Float;       // TypeFloat
    if ((type_bits & 1) > 0) return DatarefType::Int;          // TypeInt
    if ((type_bits & 8) > 0) return DatarefType::FloatArray;   // TypeFloatArray
    if ((type_bits & 16) > 0) return DatarefType::IntArray;     // TypeIntArray
    if ((type_bits & 4) > 0) return DatarefType::Double;        // TypeDouble
    return std::nullopt;
}

bool isOperatorSupported(const std::string& op) {
    return op == "==" || op == ">" || op == "<" || op == ">=" || op == "<=" || op == "!=";
}

std::optional<Comparison> parse_comparison(const std::string& op) {
    if (op == "==") return Comparison::Eq;
    if (op == "!=") return Comparison::Ne;
    if (op == ">") return Comparison::Gt;
    if (op == ">=") return Comparison::Ge;
    if (op == "<") return Comparison::Lt;
    if (op == "<=") return Comparison::Le;
    return std::nullopt;
}

namespace {

// Apply one comparison to (value, threshold) with IEEE semantics — the same
// result expr-lang gives for the same operands: it widens float32 to float64
// before comparing, and both sides here are already double.
bool apply_comparison(Comparison op, double value, double threshold) {
    switch (op) {
        case Comparison::Eq: return value == threshold;
        case Comparison::Ne: return value != threshold;
        case Comparison::Lt: return value < threshold;
        case Comparison::Le: return value <= threshold;
        case Comparison::Gt: return value > threshold;
        case Comparison::Ge: return value >= threshold;
    }
    return false;  // unreachable: parse_comparison only yields the six cases
}

}  // namespace

std::pair<bool, bool> evaluateCondition(const std::vector<CompiledCondition>& entries,
                                         bool any, const DatarefAccessors& accessors, Logger& logger) {
    bool valid = false;
    bool result = !any;  // "any" starts false (OR identity), anything else starts true (AND identity)
    for (const CompiledCondition& entry : entries) {
        std::optional<double> value;
        switch (entry.type) {
            case DatarefType::Float:
                value = accessors.get_float(entry.dataref);
                break;
            case DatarefType::Int:
                value = accessors.get_int(entry.dataref);
                break;
            case DatarefType::Double:
                value = accessors.get_double(entry.dataref);
                break;
            case DatarefType::FloatArray:
            case DatarefType::IntArray:
                value = (entry.type == DatarefType::FloatArray
                             ? accessors.get_float_array_at(entry.dataref, entry.index)
                             : accessors.get_int_array_at(entry.dataref, entry.index));
                break;
        }
        if (!value) {
            // Out-of-range array index. Go's expr runtime errors here ("runtime
            // error: index out of range ...") and the entry is skipped; the
            // expr error text is not reproducible, so C++ logs its own message
            // and skips the same way.
            logger.Errorf("Error running expression: array index %d out of range", entry.index);
            continue;
        }
        if (any) {
            result = result || apply_comparison(entry.op, *value, entry.threshold);
        } else {
            // all or nothing (single value)
            result = result && apply_comparison(entry.op, *value, entry.threshold);
        }
        valid = true;
    }
    return {result, valid};
}

std::pair<double, bool> dataValue(const DataProfile& profile,
                                   const DatarefAccessors& accessors, Logger& logger) {
    if (!profile.datarefs.empty()) {
        // TODO support something like "condition" that can aggregate multiple
        // datarefs or array datarefs, e.g. "max" or "min" or "sum" or "avg"
        const Dataref& entry = profile.datarefs[0];
        if (entry.dataref == nullptr) return {0.0, false};
        const int type_bits = accessors.get_types(entry.dataref);
        const std::optional<DatarefType> type = resolve_dataref_type(type_bits);
        if (!type) {
            logger.Errorf("Dataref type not supported: %d", type_bits);
            return {0.0, false};
        }
        switch (*type) {
            case DatarefType::Float:
                return {accessors.get_float(entry.dataref), true};
            case DatarefType::Int:
                return {accessors.get_int(entry.dataref), true};
            case DatarefType::Double:
                return {accessors.get_double(entry.dataref), true};
            case DatarefType::FloatArray:
            case DatarefType::IntArray: {
                // Go reads element [0] unconditionally, ignoring Dataref.index
                // (mirrored — see header). An empty array panics on the Go
                // side; C++ returns (0, false) instead (deliberate difference).
                const auto value = (type == DatarefType::FloatArray
                                        ? accessors.get_float_array_at(entry.dataref, 0)
                                        : accessors.get_int_array_at(entry.dataref, 0));
                return value ? std::make_pair(*value, true) : std::make_pair(0.0, false);
            }
        }
    }
    if (profile.value) return {static_cast<double>(*profile.value), true};
    return {0.0, false};
}

void* getDataref(const std::string& dataref_str, const DatarefAccessors& accessors, Logger& logger) {
    logger.Infof("---- Finding dataref: %s", dataref_str.c_str());
    void* dataref = accessors.find_dataref(dataref_str);
    if (dataref == nullptr) {
        logger.Errorf("Dataref not found: %s", dataref_str.c_str());
    }
    return dataref;
}

namespace {

// The common shape of assignOnAndOffFuncs: a pair of LedState member functions
// wrapped as closures over the given state.
std::pair<std::function<void()>, std::function<void()>> member_pair(
    void (LedState::*on_fn)(), void (LedState::*off_fn)(), LedState& leds) {
    return {
        [on_fn, &leds] { (leds.*on_fn)(); },
        [off_fn, &leds] { (leds.*off_fn)(); },
    };
}

}  // namespace

std::pair<std::function<void()>, std::function<void()>> assignOnAndOffFuncs(
    const std::string& name, LedState& leds, Logger& logger) {
    if (name == "APR") return member_pair(&LedState::OnLEDAPR, &LedState::OffLEDAPR, leds);
    if (name == "ALT") return member_pair(&LedState::OnLEDAlt, &LedState::OffLEDAlt, leds);
    if (name == "VS") return member_pair(&LedState::OnLEDVS, &LedState::OffLEDVS, leds);
    if (name == "HDG") return member_pair(&LedState::OnLEDHeading, &LedState::OffLEDHeading, leds);
    if (name == "NAV") return member_pair(&LedState::OnLEDNav, &LedState::OffLEDNav, leds);
    if (name == "REV") return member_pair(&LedState::OnLEDREV, &LedState::OffLEDREV, leds);
    if (name == "IAS") return member_pair(&LedState::OnLEDIAS, &LedState::OffLEDIAS, leds);
    if (name == "AP") return member_pair(&LedState::OnLEDAP, &LedState::OffLEDAP, leds);
    if (name == "BUS_VOLTAGE") {
        // Mirrored quirk: on is a no-op, off turns every LED off (AllOff).
        return {[]() {}, [&leds] { leds.AllOff(); }};
    }
    if (name == "GEAR") {
        // Mirrored quirk: the "off" function is another setter (gear red), so
        // calling it never turns anything off.
        return member_pair(&LedState::OnLedGearGreen, &LedState::OnLedGearRed, leds);
    }
    if (name == "MASTER_WARN") return member_pair(&LedState::OnLEDMasterWarning, &LedState::OffLEDMasterWarning, leds);
    if (name == "MASTER_CAUTION") return member_pair(&LedState::OnLEDMasterCaution, &LedState::OffLEDMasterCaution, leds);
    if (name == "FIRE") return member_pair(&LedState::OnLEDEngineFire, &LedState::OffLEDEngineFire, leds);
    if (name == "VOLT_LOW") return member_pair(&LedState::OnLEDLowVolts, &LedState::OffLEDLowVolts, leds);
    if (name == "OIL_LOW_PRESSURE") return member_pair(&LedState::OnLEDLowOilPress, &LedState::OffLEDLowOilPress, leds);
    if (name == "FUEL_LOW_PRESSURE") return member_pair(&LedState::OnLEDLowFuelPress, &LedState::OffLEDLowFuelPress, leds);
    if (name == "ANTI_ICE") return member_pair(&LedState::OnLEDAntiIce, &LedState::OffLEDAntiIce, leds);
    if (name == "ENG_STARTER") return member_pair(&LedState::OnLEDStarter, &LedState::OffLEDStarter, leds);
    if (name == "APU") return member_pair(&LedState::OnLEDApu, &LedState::OffLEDApu, leds);
    if (name == "VACUUM") return member_pair(&LedState::OnLEDVacuum, &LedState::OffLEDVacuum, leds);
    if (name == "HYDRO_LOW_PRESSURE") return member_pair(&LedState::OnLEDLowHydPress, &LedState::OffLEDLowHydPress, leds);
    if (name == "PARKING_BRAKE") return member_pair(&LedState::OnLEDParkingBrake, &LedState::OffLEDParkingBrake, leds);
    if (name == "DOORS") return member_pair(&LedState::OnLEDDoor, &LedState::OffLEDDoor, leds);
    if (name == "AUX_FUEL_PUMP") return member_pair(&LedState::OnLEDFuelPump, &LedState::OffLEDFuelPump, leds);
    logger.Warningf("No on/off functions found for: %s", name.c_str());
    return {};
}

double normalize_threshold(float threshold, DatarefType type) {
    if (type == DatarefType::Int || type == DatarefType::IntArray) {
        // Go: int(threshold) truncates toward zero. Out-of-range values are
        // implementation-defined on both sides (see header).
        return static_cast<double>(static_cast<int>(threshold));
    }
    // Go: %f — six decimal places, ties-to-even. Scale by 1e6 (exact in
    // double for any float32: 24-bit mantissa × 20-bit mantissa = 44 bits),
    // round half-to-even, scale back.
    const double scaled = static_cast<double>(threshold) * 1e6;
    return std::nearbyint(scaled) / 1e6;
}

}  // namespace zoal