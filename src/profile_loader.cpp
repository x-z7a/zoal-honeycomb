// Migration step 7 of docs/migration-cgo-bridge.md — the C++ twin of
// pkg/xplane/profile.go: YAML profile loading (yaml-cpp replaces
// gopkg.in/yaml.v3), IACO/UI-name matching, and profile setup.
//
// See profile_loader.h for the API shape and the mirrored-quirk list. Every
// log line, error text, and control-flow decision here is a byte-for-byte
// copy of the Go file's; the quirks the C++ side cannot mirror (nil vs empty
// slice, scalar-where-sequence accepted by yaml-cpp) are documented at their
// point of use and in the header.
//
// yaml-cpp node semantics relied on (verified against the vendored 0.9.0):
//   - Node::operator[](const Key&) throws InvalidNode on a zombie node and
//     returns a zombie for a missing map key; subscripting a null or scalar
//     node returns a zombie too (node_data::get returns nullptr for
//     non-maps), so no subscript here can crash — but the loaders still guard
//     with IsDefined()/IsNull() so a null value reads as absent.
//   - as<std::string>() on a Null node returns the literal "null" (the
//     yaml-cpp quirk), so every string read goes through yaml_str's presence
//     guard instead.
//   - as<int>/as<float> on a bad scalar throw TypedBadConversion, which the
//     load_profile catch turns into skip-the-file — the same outcome yaml.v3's
//     type errors produce.

#include "profile_loader.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <yaml-cpp/yaml.h>

namespace zoal {
namespace {

// ---------------------------------------------------------------- string helpers

// Go: path.Ext — the suffix starting at the last '.'; "" when there is none.
std::string extension(const std::string& name) {
    const std::size_t dot = name.find_last_of('.');
    if (dot == std::string::npos) return std::string();
    return name.substr(dot);
}

// Go: strings.HasPrefix.
bool has_prefix(const std::string& s, const std::string& prefix) {
    return s.rfind(prefix, 0) == 0;
}

// Go: strings.Replace(entry.Name(), ".yaml", "", 1) — first occurrence anywhere.
std::string strip_first(const std::string& s, const std::string& from) {
    std::string out = s;
    const std::size_t at = out.find(from);
    if (at != std::string::npos) out.erase(at, from.size());
    return out;
}

// Lexically normalised, no symlink resolution. Always '/' separators: the
// configurator compares this path with the ones from the profile store.
std::string clean_path(const std::filesystem::path& path) {
    return path.lexically_normal().generic_string();
}

// Go: fmt.Errorf("profile %q not found in user profiles or default profiles", name).
std::string profile_not_found_error(const std::string& name) {
    return "profile \"" + name + "\" not found in user profiles or default profiles";
}

// ---------------------------------------------------------------- yaml-cpp access helpers
//
// The guard order everywhere is IsDefined() first (a zombie answers false),
// then IsNull() (a null value reads as absent), then the typed read. A null or
// scalar node is never subscripted here, so no crash is possible.

// A shared null node: absent keys read as "absent", never as the literal
// "null" string that as<std::string>() would produce on a Null node.
YAML::Node yaml_null() {
    static const YAML::Node null_node;  // default-constructed: type Null
    return null_node;
}

bool yaml_present(const YAML::Node& node, const std::string& key) {
    if (!node.IsDefined()) return false;   // zombie: a missing key
    if (node.IsNull()) return false;       // null value: yaml.v3 leaves the zero value
    const YAML::Node value = node[key];     // subscript of a map: present or zombie
    return value.IsDefined() && !value.IsNull();  // `key:` with no value reads as absent
}

std::optional<std::string> yaml_str(const YAML::Node& node, const std::string& key) {
    if (!yaml_present(node, key)) return std::nullopt;
    // as<std::string> throws TypedBadConversion on a non-scalar (yaml.v3
    // errors on scalar-where-string too, so the file is skipped either way);
    // on any scalar it returns the scalar text (documented divergence:
    // yaml.v3 would reject a float where a string is expected).
    return node[key].as<std::string>();
}

std::optional<int> yaml_int(const YAML::Node& node, const std::string& key) {
    if (!yaml_present(node, key)) return std::nullopt;
    return node[key].as<int>();  // throws TypedBadConversion on a bad scalar
}

std::optional<float> yaml_float(const YAML::Node& node, const std::string& key) {
    if (!yaml_present(node, key)) return std::nullopt;
    return node[key].as<float>();
}

std::optional<double> yaml_double(const YAML::Node& node, const std::string& key) {
    if (!yaml_present(node, key)) return std::nullopt;
    return node[key].as<double>();
}

// The map value at key: the value when present, the null sentinel when absent
// or null. A present non-map is a hard error — yaml.v3 reports
// "cannot unmarshal !!str `foo` into pkg.X" and the file is skipped.
YAML::Node yaml_map(const YAML::Node& node, const std::string& key) {
    if (!yaml_present(node, key)) return yaml_null();
    const YAML::Node value = node[key];
    if (value.Type() != YAML::NodeType::Map) {
        throw YAML::ParserException(YAML::Mark::null_mark(), "cannot unmarshal non-map into map");
    }
    return value;
}

// The sequence value at key: the value when present, the null sentinel when
// absent or null. A present non-sequence is a hard error (same reason).
YAML::Node yaml_sequence(const YAML::Node& node, const std::string& key) {
    if (!yaml_present(node, key)) return yaml_null();
    const YAML::Node value = node[key];
    if (value.Type() != YAML::NodeType::Sequence) {
        throw YAML::ParserException(YAML::Mark::null_mark(), "cannot unmarshal non-sequence into sequence");
    }
    return value;
}

// ---------------------------------------------------------------- YAML → schema parsing
//
// Mirrors yaml.v3's unmarshal into pkg/shared.go: a null section yields nil
// (std::nullopt), a null sequence entry yields the zero struct, and a scalar
// where a map/sequence is expected is a hard error so the file is skipped.

// A sequence entry that must be a map: a null `-` yields the null sentinel
// (the zero struct), a scalar or sequence entry is a hard error (yaml.v3:
// "cannot unmarshal !!str `foo` into pkg.X").
YAML::Node yaml_map_entry(const YAML::Node& entry) {
    if (entry.IsNull()) return yaml_null();
    if (entry.Type() != YAML::NodeType::Map) {
        throw YAML::ParserException(YAML::Mark::null_mark(), "cannot unmarshal non-map into map");
    }
    return entry;
}

// metadata.selectors: a sequence of scalars. A null entry yields the empty
// string (yaml.v3 leaves the zero value); a scalar entry is its text (a float
// scalar converts — yaml.v3 would error, pathological, documented); a map or
// sequence entry is a hard error.
std::vector<std::string> parse_str_seq(const YAML::Node& seq) {
    std::vector<std::string> out;
    if (seq.IsNull()) return out;
    for (const YAML::Node& entry : seq) {
        if (entry.IsScalar()) {
            out.push_back(entry.as<std::string>());
        } else if (entry.IsNull()) {
            out.emplace_back();
        } else {
            throw YAML::ParserException(YAML::Mark::null_mark(), "cannot unmarshal non-scalar into string");
        }
    }
    return out;
}

// One sequence-of-maps section entry.
template <typename T, typename Parse>
std::vector<T> parse_seq(const YAML::Node& seq, Parse parse) {
    std::vector<T> out;
    if (seq.IsNull()) return out;
    for (const YAML::Node& entry : seq) {
        out.push_back(parse(yaml_map_entry(entry)));
    }
    return out;
}

std::vector<Command> parse_command_seq(const YAML::Node& seq) {
    return parse_seq<Command>(seq, [](const YAML::Node& entry) {
        Command command;
        command.command_str = yaml_str(entry, "command_str").value_or("");
        return command;
    });
}

std::vector<Dataref> parse_dataref_seq(const YAML::Node& seq) {
    return parse_seq<Dataref>(seq, [](const YAML::Node& entry) {
        Dataref dataref;
        dataref.dataref_str = yaml_str(entry, "dataref_str").value_or("");
        dataref.index = yaml_int(entry, "index").value_or(0);
        return dataref;
    });
}

std::vector<DatarefCondition> parse_dataref_condition_seq(const YAML::Node& seq) {
    return parse_seq<DatarefCondition>(seq, [](const YAML::Node& entry) {
        DatarefCondition condition;
        condition.dataref_str = yaml_str(entry, "dataref_str").value_or("");
        condition.index = yaml_int(entry, "index").value_or(0);
        condition.op = yaml_str(entry, "operator").value_or("");
        condition.threshold = yaml_float(entry, "threshold");
        return condition;
    });
}

// metadata: { name, description, selectors }
std::optional<Metadata> parse_metadata_section(const YAML::Node& root) {
    const YAML::Node node = yaml_map(root, "metadata");
    if (node.IsNull()) return std::nullopt;
    Metadata metadata;
    metadata.name = yaml_str(node, "name").value_or("");
    metadata.description = yaml_str(node, "description").value_or("");
    metadata.selectors = parse_str_seq(yaml_sequence(node, "selectors"));
    return metadata;
}

// buttons.{hdg,nav,alt,apr,vs,ap,ias,rev}: ButtonProfile
ButtonProfile parse_button_profile(const YAML::Node& section, const std::string& key) {
    ButtonProfile profile;
    const YAML::Node node = yaml_map(section, key);
    if (node.IsNull()) return profile;
    profile.single_click = parse_command_seq(yaml_sequence(node, "single_click"));
    profile.double_click = parse_command_seq(yaml_sequence(node, "double_click"));
    return profile;
}

std::optional<Buttons> parse_buttons_section(const YAML::Node& root) {
    const YAML::Node node = yaml_map(root, "buttons");
    if (node.IsNull()) return std::nullopt;
    Buttons buttons;
    buttons.hdg = parse_button_profile(node, "hdg");
    buttons.nav = parse_button_profile(node, "nav");
    buttons.alt = parse_button_profile(node, "alt");
    buttons.apr = parse_button_profile(node, "apr");
    buttons.vs = parse_button_profile(node, "vs");
    buttons.ap = parse_button_profile(node, "ap");
    buttons.ias = parse_button_profile(node, "ias");
    buttons.rev = parse_button_profile(node, "rev");
    return buttons;
}

// knobs.{ap_hdg,ap_vs,ap_alt,ap_ias,ap_crs}: KnobProfile
KnobProfile parse_knob_profile(const YAML::Node& section, const std::string& key) {
    KnobProfile profile;
    const YAML::Node node = yaml_map(section, key);
    if (node.IsNull()) return profile;
    profile.datarefs = parse_dataref_seq(yaml_sequence(node, "datarefs"));
    profile.commands = parse_command_seq(yaml_sequence(node, "commands"));
    return profile;
}

std::optional<Knobs> parse_knobs_section(const YAML::Node& root) {
    const YAML::Node node = yaml_map(root, "knobs");
    if (node.IsNull()) return std::nullopt;
    Knobs knobs;
    knobs.ap_hdg = parse_knob_profile(node, "ap_hdg");
    knobs.ap_vs = parse_knob_profile(node, "ap_vs");
    knobs.ap_alt = parse_knob_profile(node, "ap_alt");
    knobs.ap_ias = parse_knob_profile(node, "ap_ias");
    knobs.ap_crs = parse_knob_profile(node, "ap_crs");
    return knobs;
}

// data.{ap_alt_step,ap_vs_step,ap_ias_step,double_click_threshold_ms}: DataProfile
DataProfile parse_data_profile(const YAML::Node& section, const std::string& key) {
    DataProfile profile;
    const YAML::Node node = yaml_map(section, key);
    if (node.IsNull()) return profile;
    profile.datarefs = parse_dataref_seq(yaml_sequence(node, "datarefs"));
    profile.value = yaml_float(node, "value");
    return profile;
}

std::optional<Data> parse_data_section(const YAML::Node& root) {
    const YAML::Node node = yaml_map(root, "data");
    if (node.IsNull()) return std::nullopt;
    Data data;
    data.ap_alt_step = parse_data_profile(node, "ap_alt_step");
    data.ap_vs_step = parse_data_profile(node, "ap_vs_step");
    data.ap_ias_step = parse_data_profile(node, "ap_ias_step");
    data.double_click_threshold_ms = parse_data_profile(node, "double_click_threshold_ms");
    return data;
}

// conditions.{bus_voltage,retractable_gear}: ConditionProfile
ConditionProfile parse_condition_profile(const YAML::Node& section, const std::string& key) {
    ConditionProfile profile;
    const YAML::Node node = yaml_map(section, key);
    if (node.IsNull()) return profile;
    profile.datarefs = parse_dataref_condition_seq(yaml_sequence(node, "datarefs"));
    profile.condition = yaml_str(node, "condition").value_or("");
    return profile;
}

std::optional<Conditions> parse_conditions_section(const YAML::Node& root) {
    const YAML::Node node = yaml_map(root, "conditions");
    if (node.IsNull()) return std::nullopt;
    Conditions conditions;
    conditions.bus_voltage = parse_condition_profile(node, "bus_voltage");
    conditions.retractable_gear = parse_condition_profile(node, "retractable_gear");
    return conditions;
}

// leds.<23 fields>: LEDProfile
LEDProfile parse_led_profile(const YAML::Node& section, const std::string& key) {
    LEDProfile profile;
    const YAML::Node node = yaml_map(section, key);
    if (node.IsNull()) return profile;
    profile.datarefs = parse_dataref_condition_seq(yaml_sequence(node, "datarefs"));
    profile.condition = yaml_str(node, "condition").value_or("");
    return profile;
}

std::optional<Leds> parse_leds_section(const YAML::Node& root) {
    const YAML::Node node = yaml_map(root, "leds");
    if (node.IsNull()) return std::nullopt;
    Leds leds;
    leds.hdg = parse_led_profile(node, "hdg");
    leds.nav = parse_led_profile(node, "nav");
    leds.alt = parse_led_profile(node, "alt");
    leds.apr = parse_led_profile(node, "apr");
    leds.vs = parse_led_profile(node, "vs");
    leds.ap = parse_led_profile(node, "ap");
    leds.ias = parse_led_profile(node, "ias");
    leds.rev = parse_led_profile(node, "rev");
    leds.gear = parse_led_profile(node, "gear");
    leds.master_warn = parse_led_profile(node, "master_warn");
    leds.master_caution = parse_led_profile(node, "master_caution");
    leds.fire = parse_led_profile(node, "fire");
    leds.oil_low_pressure = parse_led_profile(node, "oil_low_pressure");
    leds.fuel_low_pressure = parse_led_profile(node, "fuel_low_pressure");
    leds.anti_ice = parse_led_profile(node, "anti_ice");
    leds.eng_starter = parse_led_profile(node, "eng_starter");
    leds.apu = parse_led_profile(node, "apu");
    leds.vacuum = parse_led_profile(node, "vacuum");
    leds.hydro_low_pressure = parse_led_profile(node, "hydro_low_pressure");
    leds.aux_fuel_pump = parse_led_profile(node, "aux_fuel_pump");
    leds.parking_brake = parse_led_profile(node, "parking_brake");
    leds.volt_low = parse_led_profile(node, "volt_low");
    leds.doors = parse_led_profile(node, "doors");
    return leds;
}

// trim_wheels: { up_cmd, down_cmd, sensitivity, window_ms }
std::optional<TrimWheels> parse_trim_wheels_section(const YAML::Node& root) {
    const YAML::Node node = yaml_map(root, "trim_wheels");
    if (node.IsNull()) return std::nullopt;
    TrimWheels trim;
    trim.up_cmd = yaml_str(node, "up_cmd").value_or("");
    trim.down_cmd = yaml_str(node, "down_cmd").value_or("");
    trim.sensitivity = yaml_double(node, "sensitivity");
    trim.window_ms = yaml_int(node, "window_ms");
    return trim;
}

// The top-level document. A null root (empty file) yields the zero profile;
// a non-map root is a hard error (yaml.v3: "cannot unmarshal !!str `foo`
// into pkg.Profile" — the file is skipped).
Profile parse_profile(const YAML::Node& root) {
    Profile profile;
    if (root.IsNull()) return profile;
    if (root.Type() != YAML::NodeType::Map) {
        throw YAML::ParserException(YAML::Mark::null_mark(), "cannot unmarshal non-map into profile");
    }
    profile.metadata = parse_metadata_section(root);
    profile.buttons = parse_buttons_section(root);
    profile.knobs = parse_knobs_section(root);
    profile.leds = parse_leds_section(root);
    profile.data = parse_data_section(root);
    profile.trim_wheels = parse_trim_wheels_section(root);
    profile.conditions = parse_conditions_section(root);
    return profile;
}

// ---------------------------------------------------------------- section walking
//
// The Go reflect field names (UPPERCASE), in declaration order, paired with
// the member pointers they name. setup_profile walks them in the same order
// rangeStruct does.

constexpr std::pair<const char*, LEDProfile Leds::*> k_led_fields[] = {
    {"HDG", &Leds::hdg},
    {"NAV", &Leds::nav},
    {"ALT", &Leds::alt},
    {"APR", &Leds::apr},
    {"VS", &Leds::vs},
    {"AP", &Leds::ap},
    {"IAS", &Leds::ias},
    {"REV", &Leds::rev},
    {"GEAR", &Leds::gear},
    {"MASTER_WARN", &Leds::master_warn},
    {"MASTER_CAUTION", &Leds::master_caution},
    {"FIRE", &Leds::fire},
    {"OIL_LOW_PRESSURE", &Leds::oil_low_pressure},
    {"FUEL_LOW_PRESSURE", &Leds::fuel_low_pressure},
    {"ANTI_ICE", &Leds::anti_ice},
    {"ENG_STARTER", &Leds::eng_starter},
    {"APU", &Leds::apu},
    {"VACUUM", &Leds::vacuum},
    {"HYDRO_LOW_PRESSURE", &Leds::hydro_low_pressure},
    {"AUX_FUEL_PUMP", &Leds::aux_fuel_pump},
    {"PARKING_BRAKE", &Leds::parking_brake},
    {"VOLT_LOW", &Leds::volt_low},
    {"DOORS", &Leds::doors},
};

constexpr std::pair<const char*, DataProfile Data::*> k_data_fields[] = {
    {"AP_ALT_STEP", &Data::ap_alt_step},
    {"AP_VS_STEP", &Data::ap_vs_step},
    {"AP_IAS_STEP", &Data::ap_ias_step},
    {"DOUBLE_CLICK_THRESHOLD_MS", &Data::double_click_threshold_ms},
};

constexpr std::pair<const char*, KnobProfile Knobs::*> k_knob_fields[] = {
    {"AP_HDG", &Knobs::ap_hdg},
    {"AP_VS", &Knobs::ap_vs},
    {"AP_ALT", &Knobs::ap_alt},
    {"AP_IAS", &Knobs::ap_ias},
    {"AP_CRS", &Knobs::ap_crs},
};

constexpr std::pair<const char*, ConditionProfile Conditions::*> k_condition_fields[] = {
    {"BUS_VOLTAGE", &Conditions::bus_voltage},
    {"RETRACTABLE_GEAR", &Conditions::retractable_gear},
};

// Walk one section's fields in declaration order, running `load` on each with
// the UPPERCASE Go reflect field name. Mirrors rangeStruct (utils.go:70) plus
// loadProfileElement's per-type dispatch (profile.go:293): a field that errors
// keeps its previous value and the walk stops there, returning that error
// (the caller logs the section error and moves on to the next section).
template <typename Section, typename Field, typename Load>
std::optional<std::string> walk_section(Section& section, const std::pair<const char*, Field Section::*>* fields,
                                        std::size_t count, const char* kind, Logger& logger, Load&& load) {
    for (std::size_t i = 0; i < count; ++i) {
        const std::string name = fields[i].first;
        Field& field = section.*(fields[i].second);
        logger.Infof("-- Loading %s: %s", kind, name.c_str());
        Field backup = field;
        std::optional<std::string> err = load(name, field);
        if (err) {
            // Go: rangeStruct returns the error without field.Set — the field
            // keeps its previous value and the walk stops.
            field = backup;
            return err;
        }
    }
    return std::nullopt;
}

// Go: profile.go os.ReadFile — errors on a missing file AND on a directory
// (EISDIR); a directory is skipped exactly like a read error.
std::optional<std::string> read_profile_file(const std::filesystem::path& path) {
    std::error_code ec;
    if (std::filesystem::is_directory(path, ec)) return std::nullopt;
    std::ifstream file(path);
    if (!file.good()) return std::nullopt;
    return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

}  // namespace

// ---------------------------------------------------------------- public API

Profile parse_profile_node(const YAML::Node& root) { return parse_profile(root); }

Profile parse_profile_text(const std::string& yaml_text) {
    return parse_profile(YAML::Load(yaml_text));
}

ProfileLoadResult load_profile(const std::string& airplane_config, const std::filesystem::path& plugin_path,
                               Logger& logger) {
    const std::string file_name = airplane_config + ".yaml";
    // Go: try user profiles first, then fall back to default profiles.
    const std::vector<std::filesystem::path> candidates = {
        plugin_path / "user profiles" / file_name,
        plugin_path / "profiles" / file_name,
    };
    for (const std::filesystem::path& candidate : candidates) {
        const std::optional<std::string> content = read_profile_file(candidate);
        if (!content) continue;  // Go: os.ReadFile error → continue, no log
        logger.Infof("Loading datarefs from: %s", candidate.generic_string().c_str());
        try {
            const Profile profile = parse_profile(YAML::Load(*content));
            return ProfileLoadResult{profile, clean_path(candidate), std::nullopt};
        } catch (const YAML::Exception& e) {
            // Go: yaml.Unmarshal error → Errorf + continue.
            logger.Errorf("Error parsing profile %s: %s", candidate.generic_string().c_str(), e.what());
        }
    }
    return ProfileLoadResult{Profile{}, "", profile_not_found_error(airplane_config)};
}

void load_dataref_profile(const std::string& field_name, DatarefProfile& profile,
                          const DatarefAccessors& accessors, Logger& logger) {
    // Go: the nil check logs "---- No datarefs specified for %s"; a
    // std::vector cannot distinguish nil from empty, so the log fires for
    // `datarefs: []` too (documented divergence, no shipped profile uses it).
    if (profile.datarefs.empty()) {
        logger.Infof("---- No datarefs specified for %s", field_name.c_str());
        return;
    }
    for (Dataref& dataref : profile.datarefs) {
        dataref.dataref = nullptr;
        if (dataref.dataref_str.empty()) continue;  // e.g. an unused `- {}` placeholder
        // Go: only store a found handle (a nil stored in the interface would
        // not compare equal to nil and break later nil checks).
        if (void* my_dataref = getDataref(dataref.dataref_str, accessors, logger)) {
            dataref.dataref = my_dataref;
        }
    }
}

std::optional<std::string> load_condition_profile(const std::string& field_name, ConditionProfile& profile,
                                                  const DatarefAccessors& accessors, Logger& logger) {
    if (profile.datarefs.empty()) {
        logger.Infof("---- No datarefs specified");
        return std::nullopt;
    }
    for (std::size_t j = 0; j < profile.datarefs.size(); ++j) {
        DatarefCondition& dataref = profile.datarefs[j];
        void* my_dataref = getDataref(dataref.dataref_str, accessors, logger);
        if (my_dataref == nullptr) continue;
        dataref.dataref = my_dataref;
        const int dataref_type = accessors.get_types(my_dataref);
        if (!dataref.op.empty()) {
            const std::optional<Comparison> op = parse_comparison(dataref.op);
            if (!op) return "Unsupported operator found: " + dataref.op;
            const float threshold = dataref.threshold.value_or(0.0f);
            const std::optional<DatarefType> type = resolve_dataref_type(dataref_type);
            if (!type) return "Dataref type not supported: " + std::to_string(dataref_type);

            // Go's exact code string (profile.go:249-257) — kept for the log
            // line only; the tiny condition evaluator never needs it.
            char code[256];
            switch (*type) {
                case DatarefType::Float:
                    std::snprintf(code, sizeof(code), "GetFloatData(myDataref) %s %.6f", dataref.op.c_str(), threshold);
                    break;
                case DatarefType::Int:
                    std::snprintf(code, sizeof(code), "GetIntData(myDataref) %s %d", dataref.op.c_str(),
                                  static_cast<int>(threshold));
                    break;
                case DatarefType::FloatArray:
                    std::snprintf(code, sizeof(code), "GetFloatArrayData(myDataref)[%d] %s %.6f", dataref.index,
                                  dataref.op.c_str(), threshold);
                    break;
                case DatarefType::IntArray:
                    std::snprintf(code, sizeof(code), "GetIntArrayData(myDataref)[%d] %s %d", dataref.index,
                                  dataref.op.c_str(), static_cast<int>(threshold));
                    break;
                case DatarefType::Double:
                    std::snprintf(code, sizeof(code), "GetDoubleData(myDataref) %s %.6f", dataref.op.c_str(), threshold);
                    break;
            }
            logger.Infof("---- Compiling expression: %s - %s[%d]: %s", code, field_name.c_str(),
                         static_cast<int>(j), dataref.dataref_str.c_str());
            profile.compiled.push_back(
                CompiledCondition{*type, my_dataref, dataref.index, *op, normalize_threshold(threshold, *type)});
        } else {
            return "Condition missing operator: " + field_name;
        }
    }
    logger.Infof("-- Rules compiled successfully for: %s", field_name.c_str());
    return std::nullopt;
}

std::optional<std::string> load_led_profile(const std::string& field_name, LEDProfile& profile,
                                            const DatarefAccessors& accessors, Logger& logger, LedState& leds) {
    std::optional<std::string> err = load_condition_profile(field_name, profile, accessors, logger);
    // Go: On/Off are assigned unconditionally, even when the condition failed.
    std::tie(profile.on, profile.off) = assignOnAndOffFuncs(field_name, leds, logger);
    return err;
}

std::optional<std::string> setup_profile(Profile& profile, const DatarefAccessors& accessors, Logger& logger,
                                          const ProfileLoaderCallbacks& callbacks, LedState& leds) {
    // Go: s.resetTolissTrimCommand runs first, before anything else.
    if (callbacks.reset_toliss_trim_command) callbacks.reset_toliss_trim_command();

    // Go: fill in any missing sections. Buttons and TrimWheels are NOT filled
    // (setupProfile only fills metadata, data, conditions, knobs, leds).
    if (!profile.metadata) profile.metadata = Metadata{};
    if (!profile.data) profile.data = Data{};
    if (!profile.conditions) profile.conditions = Conditions{};
    if (!profile.knobs) profile.knobs = Knobs{};
    if (!profile.leds) profile.leds = Leds{};

    bool has_errors = false;

    logger.Infof("Loading LEDs");
    if (auto err = walk_section(*profile.leds, k_led_fields, std::size(k_led_fields), "LED", logger,
                                [&](const std::string& name, LEDProfile& field) {
                                    return load_led_profile(name, field, accessors, logger, leds);
                                })) {
        logger.Errorf("Error loading LEDs: %s", err->c_str());
        has_errors = true;
    }

    logger.Infof("Loading Datas");
    if (auto err = walk_section(*profile.data, k_data_fields, std::size(k_data_fields), "Data", logger,
                                [&](const std::string& name, DataProfile& field) {
                                    load_dataref_profile(name, field, accessors, logger);
                                    return std::optional<std::string>{};
                                })) {
        logger.Errorf("Error loading Datas: %s", err->c_str());
        has_errors = true;
    }

    logger.Infof("Loading Knobs");
    if (auto err = walk_section(*profile.knobs, k_knob_fields, std::size(k_knob_fields), "Knob", logger,
                                [&](const std::string& name, KnobProfile& field) {
                                    load_dataref_profile(name, field, accessors, logger);
                                    return std::optional<std::string>{};
                                })) {
        logger.Errorf("Error loading Knobs: %s", err->c_str());
        has_errors = true;
    }

    logger.Infof("Loading Conditions");
    if (auto err = walk_section(*profile.conditions, k_condition_fields, std::size(k_condition_fields), "Condition",
                                logger, [&](const std::string& name, ConditionProfile& field) {
                                    return load_condition_profile(name, field, accessors, logger);
                                })) {
        logger.Errorf("Error loading Conditions: %s", err->c_str());
        has_errors = true;
    }

    if (has_errors) {
        logger.Infof("Loaded profile with errors");
    } else {
        logger.Infof("Successfully loaded profile");
    }
    // Go: s.profile = &planeProfile stores the by-value copy; the C++ caller
    // keeps the filled profile that try_load_profile returns (header note).
    return has_errors ? std::optional<std::string>("Loaded profile with errors") : std::nullopt;
}

ProfileLoadResult try_load_profile(const DatarefAccessors& accessors, Logger& logger,
                                   const std::filesystem::path& plugin_path,
                                   const ProfileLoaderCallbacks& callbacks, LedState& leds) {
    try {
        // Go: the ICAO lookup gates the whole function; without it nothing
        // loads and nil is returned.
        void* aircraft_iaco_drf = accessors.find_dataref("sim/aircraft/view/acf_ICAO");
        if (aircraft_iaco_drf == nullptr) return ProfileLoadResult{};

        const std::string aircraft_iaco = accessors.get_string(aircraft_iaco_drf);
        ProfileLoadResult plane_profile = load_profile(aircraft_iaco, plugin_path, logger);
        if (plane_profile.error) {
            // there is no profile for the aircraft; use the default one
            // Go's %v on an error prints the error text; the C++ side has
            // e.what() as a string, so the printf verb is %s.
            logger.Warningf("Cannot loading BravoProfile for %s: %s, using default", aircraft_iaco.c_str(),
                           plane_profile.error->c_str());
            plane_profile = load_profile("default", plugin_path, logger);
            plane_profile.error = std::nullopt;  // Go discards the second error
        }

        // try to load other profiles for this aircraft: scan user profiles
        // first (higher priority), then default profiles
        void* aircraft_name_drf = accessors.find_dataref("sim/aircraft/view/acf_ui_name");
        if (aircraft_name_drf == nullptr) {
            logger.Warningf("Dataref sim/aircraft/view/acf_ui_name not found, cannot load profile based on aircraft name");
            logger.Warningf("This is likely XP11");
            aircraft_name_drf = accessors.find_dataref("sim/aircraft/view/acf_descrip");
        }
        if (aircraft_name_drf != nullptr) {
            const std::string aircraft_name = accessors.get_string(aircraft_name_drf);
            const std::vector<std::filesystem::path> profile_dirs = {
                plugin_path / "user profiles",
                plugin_path / "profiles",
            };
            for (const std::filesystem::path& dir : profile_dirs) {
                std::vector<std::string> names;
                std::error_code ec;
                std::filesystem::directory_iterator it(dir, ec);
                if (ec) continue;  // Go: os.ReadDir error → continue
                for (const auto& entry : it) {
                    names.push_back(entry.path().filename().string());
                }
                std::sort(names.begin(), names.end());  // Go: os.ReadDir sorts by filename
                for (const std::string& name : names) {
                    const std::filesystem::path candidate = dir / name;
                    // Go: os.ReadDir's DirEntry.IsDir() is dirent-type based,
                    // so a symlink to a directory (DT_LNK) passes the
                    // !IsDir() filter — and fails later in load_profile
                    // (os.ReadFile: EISDIR). The C++ symlink_status check
                    // yields file_type::symlink (not directory), so it also
                    // passes the filter and load_profile's is_directory
                    // (follows symlinks) skips it silently: same observable
                    // outcome.
                    if (std::filesystem::symlink_status(candidate).type() == std::filesystem::file_type::directory)
                        continue;
                    if (extension(name) != ".yaml") continue;
                    if (!has_prefix(name, aircraft_iaco)) continue;
                    logger.Infof("Checking profile: %s", name.c_str());
                    ProfileLoadResult profile = load_profile(strip_first(name, ".yaml"), plugin_path, logger);
                    if (profile.error) {
                        logger.Errorf("Error loading profile %s: %s", name.c_str(), profile.error->c_str());
                    }
                    if (!profile.profile.metadata) continue;
                    for (const std::string& selector : profile.profile.metadata->selectors) {
                        if (selector == aircraft_name) {
                            plane_profile = profile;
                            break;
                        } else {
                            logger.Infof("Skipping profile %s for %s, ui name: %s", name.c_str(), selector.c_str(),
                                         aircraft_name.c_str());
                        }
                    }
                }
            }
        }

        if (!plane_profile.profile.metadata) plane_profile.profile.metadata = Metadata{};
        logger.Infof("Loaded profile: %s (%s)", plane_profile.profile.metadata->name.c_str(), plane_profile.file.c_str());
        if (plane_profile.profile.metadata->name == "Default") {
            if (callbacks.speak)
                callbacks.speak("Warning! No Plane specific profile found! Using default profile!");
        }
        std::optional<std::string> setup_err =
            setup_profile(plane_profile.profile, accessors, logger, callbacks, leds);
        // Tell the configurator which file is in use, so it can mark it.
        if (callbacks.set_active_profile)
            callbacks.set_active_profile(plane_profile.file, plane_profile.profile.metadata->name);
        return ProfileLoadResult{plane_profile.profile, plane_profile.file, setup_err};
    } catch (const std::exception& e) {
        // Go's deferred recover: the panic text is logged, but the function's
        // return value is discarded (unnamed results), so try_load_profile
        // returns nil — only the log line differs.
        logger.Errorf("Recovered from panic: %s", e.what());
        return ProfileLoadResult{};
    } catch (...) {
        logger.Errorf("Recovered from panic: unknown exception");
        return ProfileLoadResult{};
    }
}

}  // namespace zoal