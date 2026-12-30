#include "config_api.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <limits>
#include <stdexcept>
#include <utility>

#include <yaml-cpp/yaml.h>

#include "profile_loader.h"

namespace zoal {
namespace {

// ---------------------------------------------------------------- JSON reading
//
// A strict JSON reader that builds YAML::Nodes, so parse_profile_node is the
// only code that maps a document onto Profile.

void append_utf8(std::string& out, std::uint32_t cp) {
    if (cp < 0x80) {
        out += static_cast<char>(cp);
    } else if (cp < 0x800) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

class JsonReader {
public:
    explicit JsonReader(const std::string& text) : text_(text) {}

    YAML::Node read() {
        YAML::Node node = value(0);
        skip_space();
        if (pos_ != text_.size()) fail();
        return node;
    }

private:
    [[noreturn]] void fail() const {
        throw std::runtime_error("invalid JSON at offset " + std::to_string(pos_));
    }
    char peek() const { return pos_ < text_.size() ? text_[pos_] : '\0'; }
    void skip_space() {
        while (pos_ < text_.size() && std::string(" \t\r\n").find(text_[pos_]) != std::string::npos) ++pos_;
    }
    bool accept(char c) {
        skip_space();
        if (pos_ >= text_.size() || text_[pos_] != c) return false;
        ++pos_;
        return true;
    }
    void expect(char c) {
        if (!accept(c)) fail();
    }
    bool literal(const char* word) {
        const std::string w(word);
        if (text_.compare(pos_, w.size(), w) != 0) return false;
        pos_ += w.size();
        return true;
    }

    std::uint32_t hex4() {
        std::uint32_t cp = 0;
        for (int i = 0; i < 4; ++i, ++pos_) {
            const char c = peek();
            cp <<= 4;
            if (c >= '0' && c <= '9') cp |= static_cast<std::uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') cp |= static_cast<std::uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') cp |= static_cast<std::uint32_t>(c - 'A' + 10);
            else fail();
        }
        return cp;
    }

    std::string string() {
        expect('"');
        std::string out;
        while (true) {
            if (pos_ >= text_.size() || static_cast<unsigned char>(text_[pos_]) < 0x20) fail();
            const char c = text_[pos_++];
            if (c == '"') return out;
            if (c != '\\') {
                out += c;
                continue;
            }
            const char e = peek();
            ++pos_;
            switch (e) {
                case '"': case '\\': case '/': out += e; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                case 'u': {
                    std::uint32_t cp = hex4();
                    if (cp >= 0xD800 && cp < 0xDC00 && text_.compare(pos_, 2, "\\u") == 0) {
                        const std::size_t rewind = pos_;
                        pos_ += 2;
                        const std::uint32_t low = hex4();
                        if (low >= 0xDC00 && low < 0xE000) cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                        else pos_ = rewind;
                    }
                    if (cp >= 0xD800 && cp < 0xE000) cp = 0xFFFD;  // lone surrogate
                    append_utf8(out, cp);
                    break;
                }
                default: --pos_; fail();
            }
        }
    }

    YAML::Node value(int depth) {
        if (depth > 64) fail();
        skip_space();
        const char c = peek();
        if (c == '{') {
            ++pos_;
            YAML::Node node(YAML::NodeType::Map);
            if (accept('}')) return node;
            do {
                skip_space();
                const std::string key = string();
                expect(':');
                node[key] = value(depth + 1);
            } while (accept(','));
            expect('}');
            return node;
        }
        if (c == '[') {
            ++pos_;
            YAML::Node node(YAML::NodeType::Sequence);
            if (accept(']')) return node;
            do {
                node.push_back(value(depth + 1));
            } while (accept(','));
            expect(']');
            return node;
        }
        if (c == '"') return YAML::Node(string());
        if (literal("null")) return YAML::Node(YAML::NodeType::Null);
        if (literal("true")) return YAML::Node("true");
        if (literal("false")) return YAML::Node("false");
        const std::size_t end = text_.find_first_not_of("+-.0123456789eE", pos_);
        const std::string number = text_.substr(pos_, end == std::string::npos ? end : end - pos_);
        if (number.empty()) fail();
        pos_ += number.size();
        return YAML::Node(number);
    }

    const std::string& text_;
    std::size_t pos_ = 0;
};

// args[i], reporting which argument was bad like Go's arg().
template <typename T, typename Read>
T argument(const YAML::Node& args, std::size_t i, Read read) {
    if (!args.IsSequence() || i >= args.size()) {
        throw std::runtime_error("missing argument " + std::to_string(i + 1));
    }
    try {
        return read(args[i]);
    } catch (const std::exception& e) {
        throw std::runtime_error("argument " + std::to_string(i + 1) + ": " + e.what());
    }
}

// JSON null leaves Go's zero value.
std::string string_arg(const YAML::Node& args, std::size_t i) {
    return argument<std::string>(
        args, i, [](const YAML::Node& n) { return n.IsNull() ? std::string() : n.as<std::string>(); });
}

std::vector<std::string> strings_arg(const YAML::Node& args, std::size_t i) {
    return argument<std::vector<std::string>>(args, i, [](const YAML::Node& n) {
        return n.IsNull() ? std::vector<std::string>() : n.as<std::vector<std::string>>();
    });
}

// ---------------------------------------------------------------- JSON writing

// The length of the valid UTF-8 sequence at text[i], or 0.
std::size_t utf8_length(const std::string& text, std::size_t i) {
    const auto byte = [&](std::size_t k) { return static_cast<unsigned char>(text[k]); };
    const unsigned char c = byte(i);
    if (c < 0x80) return 1;
    const std::size_t n = c >= 0xC2 && c < 0xE0 ? 2 : c >= 0xE0 && c < 0xF0 ? 3 : c >= 0xF0 && c < 0xF5 ? 4 : 0;
    if (n == 0 || i + n > text.size()) return 0;
    for (std::size_t k = 1; k < n; ++k) {
        if ((byte(i + k) & 0xC0) != 0x80) return 0;
    }
    const unsigned char second = byte(i + 1);
    if ((c == 0xE0 && second < 0xA0) || (c == 0xED && second > 0x9F) || (c == 0xF0 && second < 0x90) ||
        (c == 0xF4 && second > 0x8F)) {
        return 0;
    }
    return n;
}

// Builds one JSON object; the *_if methods are Go's omitempty.
class ObjectWriter {
public:
    ObjectWriter& raw(const char* key, const std::string& json) {
        if (body_.size() > 1) body_ += ',';
        body_ += '"';
        body_ += key;
        body_ += "\":";
        body_ += json;
        return *this;
    }
    ObjectWriter& text(const char* key, const std::string& value) { return raw(key, json_string(value)); }
    ObjectWriter& text_if(const char* key, const std::string& value) {
        return value.empty() ? *this : text(key, value);
    }
    template <typename T, typename Write>
    ObjectWriter& list_if(const char* key, const std::vector<T>& items, Write write);
    std::string done() const { return body_ + "}"; }

private:
    std::string body_ = "{";
};

template <typename T, typename Write>
std::string json_list(const std::vector<T>& items, Write write) {
    std::string out = "[";
    for (const T& item : items) {
        if (out.size() > 1) out += ',';
        out += write(item);
    }
    return out + "]";
}

template <typename T, typename Write>
ObjectWriter& ObjectWriter::list_if(const char* key, const std::vector<T>& items, Write write) {
    return items.empty() ? *this : raw(key, json_list(items, write));
}

std::string command_json(const Command& command) {
    return ObjectWriter().text_if("command_str", command.command_str).done();
}

std::string dataref_json(const Dataref& dataref) {
    ObjectWriter out;
    out.text_if("dataref_str", dataref.dataref_str);
    if (dataref.index != 0) out.raw("index", std::to_string(dataref.index));
    return out.done();
}

std::string condition_entry_json(const DatarefCondition& condition) {
    ObjectWriter out;
    out.text_if("dataref_str", condition.dataref_str);
    if (condition.index != 0) out.raw("index", std::to_string(condition.index));
    out.text_if("operator", condition.op);
    if (condition.threshold) out.raw("threshold", go_format_float(*condition.threshold, 32));
    return out.done();
}

std::string condition_json(const ConditionProfile& profile) {
    return ObjectWriter()
        .list_if("datarefs", profile.datarefs, condition_entry_json)
        .text_if("condition", profile.condition)
        .done();
}

std::string knob_json(const KnobProfile& profile) {
    return ObjectWriter()
        .list_if("datarefs", profile.datarefs, dataref_json)
        .list_if("commands", profile.commands, command_json)
        .done();
}

std::string data_json(const DataProfile& profile) {
    ObjectWriter out;
    out.list_if("datarefs", profile.datarefs, dataref_json);
    if (profile.value) out.raw("value", go_format_float(*profile.value, 32));
    return out.done();
}

std::string button_json(const ButtonProfile& profile) {
    return ObjectWriter()
        .list_if("single_click", profile.single_click, command_json)
        .list_if("double_click", profile.double_click, command_json)
        .done();
}

std::string base64(const std::string& data) {
    static const char* digits = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (std::size_t i = 0; i < data.size(); i += 3) {
        std::uint32_t block = 0;
        for (std::size_t k = 0; k < 3; ++k) {
            block = (block << 8) | (i + k < data.size() ? static_cast<unsigned char>(data[i + k]) : 0u);
        }
        out += digits[block >> 18];
        out += digits[(block >> 12) & 63];
        out += i + 1 < data.size() ? digits[(block >> 6) & 63] : '=';
        out += i + 2 < data.size() ? digits[block & 63] : '=';
    }
    return out;
}

}  // namespace

std::string json_string(const std::string& text) {
    std::string out = "\"";
    for (std::size_t i = 0; i < text.size();) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        if (c == '"' || c == '\\') {
            out += '\\';
            out += text[i++];
        } else if (c < 0x20) {
            char buffer[8];
            std::snprintf(buffer, sizeof(buffer), "\\u%04x", static_cast<unsigned>(c));
            out += buffer;
            ++i;
        } else if (const std::size_t n = utf8_length(text, i)) {
            out.append(text, i, n);
            i += n;
        } else {
            out += "\\ufffd";
            ++i;
        }
    }
    return out + "\"";
}

std::string profile_json(const Profile& profile) {
    ObjectWriter out;
    if (profile.metadata) {
        out.raw("metadata", ObjectWriter()
                                .text_if("name", profile.metadata->name)
                                .text_if("description", profile.metadata->description)
                                .list_if("selectors", profile.metadata->selectors, json_string)
                                .done());
    } else {
        out.raw("metadata", "null");
    }
    // Go's omitempty does nothing for structs: an engaged section always has
    // every member, as {} when empty.
    if (profile.buttons) {
        const Buttons& b = *profile.buttons;
        out.raw("buttons", ObjectWriter()
                               .raw("hdg", button_json(b.hdg))
                               .raw("nav", button_json(b.nav))
                               .raw("alt", button_json(b.alt))
                               .raw("apr", button_json(b.apr))
                               .raw("vs", button_json(b.vs))
                               .raw("ap", button_json(b.ap))
                               .raw("ias", button_json(b.ias))
                               .raw("rev", button_json(b.rev))
                               .done());
    }
    if (profile.knobs) {
        const Knobs& k = *profile.knobs;
        out.raw("knobs", ObjectWriter()
                             .raw("ap_hdg", knob_json(k.ap_hdg))
                             .raw("ap_vs", knob_json(k.ap_vs))
                             .raw("ap_alt", knob_json(k.ap_alt))
                             .raw("ap_ias", knob_json(k.ap_ias))
                             .raw("ap_crs", knob_json(k.ap_crs))
                             .done());
    }
    if (profile.leds) {
        const Leds& l = *profile.leds;
        out.raw("leds", ObjectWriter()
                            .raw("hdg", condition_json(l.hdg))
                            .raw("nav", condition_json(l.nav))
                            .raw("alt", condition_json(l.alt))
                            .raw("apr", condition_json(l.apr))
                            .raw("vs", condition_json(l.vs))
                            .raw("ap", condition_json(l.ap))
                            .raw("ias", condition_json(l.ias))
                            .raw("rev", condition_json(l.rev))
                            .raw("gear", condition_json(l.gear))
                            .raw("master_warn", condition_json(l.master_warn))
                            .raw("master_caution", condition_json(l.master_caution))
                            .raw("fire", condition_json(l.fire))
                            .raw("oil_low_pressure", condition_json(l.oil_low_pressure))
                            .raw("fuel_low_pressure", condition_json(l.fuel_low_pressure))
                            .raw("anti_ice", condition_json(l.anti_ice))
                            .raw("eng_starter", condition_json(l.eng_starter))
                            .raw("apu", condition_json(l.apu))
                            .raw("vacuum", condition_json(l.vacuum))
                            .raw("hydro_low_pressure", condition_json(l.hydro_low_pressure))
                            .raw("aux_fuel_pump", condition_json(l.aux_fuel_pump))
                            .raw("parking_brake", condition_json(l.parking_brake))
                            .raw("volt_low", condition_json(l.volt_low))
                            .raw("doors", condition_json(l.doors))
                            .done());
    }
    if (profile.data) {
        out.raw("data", ObjectWriter()
                            .raw("ap_alt_step", data_json(profile.data->ap_alt_step))
                            .raw("ap_vs_step", data_json(profile.data->ap_vs_step))
                            .raw("ap_ias_step", data_json(profile.data->ap_ias_step))
                            .raw("double_click_threshold_ms", data_json(profile.data->double_click_threshold_ms))
                            .done());
    }
    if (profile.trim_wheels) {
        const TrimWheels& t = *profile.trim_wheels;
        ObjectWriter trim;
        trim.text_if("up_cmd", t.up_cmd).text_if("down_cmd", t.down_cmd);
        if (t.sensitivity) trim.raw("sensitivity", go_format_float(*t.sensitivity, 64));
        if (t.window_ms) trim.raw("window_ms", std::to_string(*t.window_ms));
        out.raw("trim_wheels", trim.done());
    }
    if (profile.conditions) {
        out.raw("conditions", ObjectWriter()
                                  .raw("bus_voltage", condition_json(profile.conditions->bus_voltage))
                                  .raw("retractable_gear", condition_json(profile.conditions->retractable_gear))
                                  .done());
    }
    return out.done();
}

std::string file_url(const std::string& path) {
    static const std::string safe =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_.~$&+,/:;=@";
    std::string out = "file://";
    if (path.empty() || path[0] != '/') out += '/';  // C:/... -> file:///C:/...
    for (const char c : path) {
        if (safe.find(c) != std::string::npos) {
            out += c;
        } else {
            char buffer[4];
            std::snprintf(buffer, sizeof(buffer), "%%%02X", static_cast<unsigned>(static_cast<unsigned char>(c)));
            out += buffer;
        }
    }
    return out;
}

ConfigApi::ConfigApi(Logger& logger, const std::string& plugin_path, const DatarefAccessors& accessors,
                     std::function<void()> on_profiles_changed)
    : logger_(logger),
      accessors_(accessors),
      store_((std::filesystem::path(plugin_path) / k_folder_name).string()),
      on_profiles_changed_(std::move(on_profiles_changed)) {
    set_active_profile("", "");
}

const std::vector<std::string>& ConfigApi::methods() {
    static const std::vector<std::string> names = {
        "GetProfilesStatus", "GetProfiles",        "GetProfileFiles",    "GetProfileErrors",
        "GetProfileSources", "GetActiveProfile",   "ReloadProfiles",     "DeleteUserProfiles",
        "SaveProfileByIndex", "CreateProfileFromDefault", "GetXplane",   "GetXplaneDataref",
    };
    return names;
}

void ConfigApi::reload() {
    if (const auto err = store_.reload()) logger_.Errorf("In-sim configurator: %s", err->c_str());
}

std::string ConfigApi::set_active_profile(const std::string& file, const std::string& name) {
    active_json_ = ObjectWriter().text("file", file).text("name", name).done();
    return active_json_;
}

void ConfigApi::profiles_changed() {
    if (on_profiles_changed_) on_profiles_changed_();
}

ConfigApi::Reply ConfigApi::handle(const std::string& method, const std::string& payload) {
    try {
        return dispatch(method, payload);
    } catch (const std::exception& e) {
        logger_.Errorf("In-sim configurator: %s: %s", method.c_str(), e.what());
        return {false, method + ": " + e.what()};
    } catch (...) {
        logger_.Errorf("In-sim configurator: %s: unknown exception", method.c_str());
        return {false, method + ": unknown exception"};
    }
}

ConfigApi::Reply ConfigApi::dispatch(const std::string& method, const std::string& payload) {
    const YAML::Node args = payload.empty() ? YAML::Node(YAML::NodeType::Null) : JsonReader(payload).read();
    if (!args.IsNull() && !args.IsSequence()) throw std::runtime_error("bad arguments: not an array");

    if (method == "GetProfilesStatus") {
        const StoreStatus status = store_.status();
        return {true, ObjectWriter()
                          .text("profilesDir", status.profiles_dir)
                          .text("userProfilesDir", status.user_profiles_dir)
                          .raw("profilesCount", std::to_string(status.profiles_count))
                          .text("loadError", status.load_error)
                          .raw("parseErrors", std::to_string(status.parse_errors))
                          .done()};
    }
    if (method == "GetProfiles") return {true, json_list(store_.profiles(), profile_json)};
    if (method == "GetProfileFiles") return {true, json_list(store_.files(), json_string)};
    if (method == "GetProfileErrors") return {true, json_list(store_.errors(), json_string)};
    if (method == "GetProfileSources") return {true, json_list(store_.sources(), json_string)};
    if (method == "GetActiveProfile") return {true, active_json_};

    if (method == "ReloadProfiles") {
        // For edits made outside the configurator.
        if (const auto err = store_.reload()) return {false, *err};
        profiles_changed();
        return {true, "null"};
    }
    if (method == "DeleteUserProfiles") {
        const DeleteResult result = store_.delete_user_profiles(strings_arg(args, 0));
        // The in-use profile may be gone; fall back to the next match.
        if (result.deleted > 0) profiles_changed();
        if (result.error) return {false, *result.error};
        return {true, std::to_string(result.deleted)};
    }
    if (method == "SaveProfileByIndex") {
        const int index = argument<int>(args, 0, [](const YAML::Node& n) { return n.as<int>(); });
        const Profile profile = argument<Profile>(args, 1, parse_profile_node);
        // The store's index is unsigned; a negative one must stay out of range.
        const std::size_t row =
            index < 0 ? std::numeric_limits<std::size_t>::max() : static_cast<std::size_t>(index);
        if (const auto err = store_.save(row, profile)) return {false, *err};
        profiles_changed();
        return {true, "null"};
    }
    if (method == "CreateProfileFromDefault") {
        const CreateResult result = store_.create_from_default(string_arg(args, 0), string_arg(args, 1),
                                                               string_arg(args, 2), strings_arg(args, 3));
        if (result.error) return {false, *result.error};
        profiles_changed();
        return {true, json_string(result.path)};
    }

    // Datarefs keep the X-Plane web API's {"data": ...} shape, as a JSON string
    // the frontend parses.
    if (method == "GetXplane") {
        return {true, json_list(std::vector<std::string>{dataref_value_json("sim/aircraft/view/acf_ICAO"),
                                                         dataref_value_json("sim/aircraft/view/acf_ui_name")},
                                json_string)};
    }
    if (method == "GetXplaneDataref") return {true, json_string(dataref_value_json(string_arg(args, 0)))};

    throw std::runtime_error("unknown method");
}

// "" when the dataref does not exist, or holds a value JSON cannot carry
// (NaN, infinity).
std::string ConfigApi::dataref_value_json(const std::string& name) {
    if (name.empty()) return "";
    void* ref = accessors_.find_dataref(name);
    if (ref == nullptr) return "";

    std::vector<double> values;
    int bits = 32;
    bool array = false;
    const int types = accessors_.get_types(ref);
    // goplane's dataAccess type bits, in configui.go's order.
    if (types & 32) {
        return ObjectWriter().text("data", base64(accessors_.get_string(ref))).done();
    } else if (types & 8) {
        values = accessors_.get_float_array(ref);
        array = true;
    } else if (types & 16) {
        for (int i = 0;; ++i) {
            const auto value = accessors_.get_int_array_at(ref, i);
            if (!value) break;
            values.push_back(*value);
        }
        bits = 0;
        array = true;
    } else if (types & 4) {
        values = {accessors_.get_double(ref)};
        bits = 64;
    } else if (types & 2) {
        values = {accessors_.get_float(ref)};
    } else if (types & 1) {
        values = {accessors_.get_int(ref)};
        bits = 0;
    } else {
        return "";
    }
    for (const double value : values) {
        if (!std::isfinite(value)) return "";
    }
    const auto number = [bits](double value) {
        return bits == 0 ? std::to_string(static_cast<long long>(value)) : go_format_float(value, bits);
    };
    return ObjectWriter().raw("data", array ? json_list(values, number) : number(values[0])).done();
}

}  // namespace zoal
