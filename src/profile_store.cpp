// Migration step 8 of docs/migration-cgo-bridge.md — the C++ twin of
// pkg/profilestore/store.go. See profile_store.h for the shape of the port and
// the mirrored quirks.
//
// Paths are UTF-8 with '/' separators on every platform; go_clean converts
// Windows' backslashes on the way in.

#include "profile_store.h"

#include <filesystem>

#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_set>

#include "profile_loader.h"

namespace zoal {
namespace {

// ---------------------------------------------------------------------------
// Go's filepath semantics (path/filepath on Unix: separators are '/')
// ---------------------------------------------------------------------------

// Go: filepath.Clean — collapse ".", "..", duplicate and trailing slashes.
std::string go_clean(std::string path) {
    if (path.empty()) return ".";
    bool unc = false;  // //server/share (Windows) keeps its double slash
#ifdef _WIN32
    std::replace(path.begin(), path.end(), '\\', '/');
    unc = path.compare(0, 2, "//") == 0;
#endif
    const bool rooted = path[0] == '/';
    std::vector<std::string> elements;
    std::size_t pos = 0;
    while (pos <= path.size()) {
        const std::size_t slash = path.find('/', pos);
        const std::size_t end = (slash == std::string::npos) ? path.size() : slash;
        const std::string element = path.substr(pos, end - pos);
        pos = end + 1;
        if (element.empty() || element == ".") continue;
        if (element == "..") {
            if (!elements.empty() && elements.back() != "..") {
                elements.pop_back();
            } else if (!rooted) {
                elements.push_back("..");
            }
            // Rooted + nothing to pop: Clean drops the ".." (Clean("/..") == "/").
            continue;
        }
        elements.push_back(element);
    }
    std::string out = unc ? "//" : rooted ? "/" : "";
    for (std::size_t i = 0; i < elements.size(); ++i) {
        if (i != 0) out += "/";
        out += elements[i];
    }
    if (out.empty()) out = ".";
    return out;
}

// Go: filepath.Dir(path) — Clean(path[:lastSlash+1]); no slash → Clean("")
// which is ".".
std::string go_dir(const std::string& path) {
    const std::size_t slash = path.rfind('/');
    if (slash == std::string::npos) return go_clean("");
    return go_clean(path.substr(0, slash + 1));
}

// Go: filepath.Base — "" → "."; trailing separators stripped; all separators
// → "/".
std::string go_base(const std::string& path) {
    if (path.empty()) return ".";
    std::string trimmed = path;
    while (!trimmed.empty() && trimmed.back() == '/') trimmed.pop_back();
    const std::size_t slash = trimmed.rfind('/');
    if (slash == std::string::npos) return trimmed;
    if (slash + 1 >= trimmed.size()) return "/";
    return trimmed.substr(slash + 1);
}

// Go: filepath.Ext — the extension from the last '.' that is not preceded by a
// separator; "" when none.
std::string go_ext(const std::string& path) {
    for (std::size_t i = path.size(); i-- > 0;) {
        if (path[i] == '/') return "";
        if (path[i] == '.') return path.substr(i);
    }
    return "";
}

// Go: filepath.Join(a, b) — Clean of the non-empty elements joined by '/'.
std::string go_join(const std::string& a, const std::string& b) {
    if (a.empty()) return go_clean(b);
    if (b.empty()) return go_clean(a);
    return go_clean(a + "/" + b);
}

// Go: strings.TrimSpace — ASCII whitespace only (Go also trims Unicode
// whitespace; profile names and selectors in practice never contain it).
std::string go_trim(const std::string& text) {
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(text[begin]))) ++begin;
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1]))) --end;
    return text.substr(begin, end - begin);
}

// Go: strings.ToLower — ASCII only (Go is Unicode-aware; file names here are
// ASCII in practice).
std::string go_lower(const std::string& text) {
    std::string out = text;
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

// Go: strings.EqualFold — ASCII case-insensitive (Go is Unicode-aware).
bool equal_fold_ascii(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

// Go: filepath.Ext(entry) == ".yaml" (case-insensitive).
bool is_yaml_ext(const std::string& name) { return equal_fold_ascii(go_ext(name), ".yaml"); }

// Go: profilestore.normalizeFilename (store.go:377) — the filename contract
// the UI enforces: no path separators, no "..", .yaml extension required.
struct NameResult {
    std::string name;  // base + ".yaml" on success
    std::optional<std::string> error;
};

NameResult normalize_filename(const std::string& filename) {
    const std::string trimmed = go_trim(filename);
    if (trimmed.empty()) return NameResult{"", "profile filename is required"};
    if (go_base(trimmed) != trimmed || trimmed.find('/') != std::string::npos ||
        trimmed.find('\\') != std::string::npos) {
        return NameResult{"", "profile filename must not contain path separators"};
    }
#ifdef _WIN32
    if (trimmed.find_first_of("<>:\"|?*") != std::string::npos) {
        return NameResult{"", "profile filename must not contain any of < > : \" | ? *"};
    }
#endif
    if (trimmed.find("..") != std::string::npos) {
        return NameResult{"", "profile filename must not contain '..'"};
    }
    const std::string ext = go_ext(trimmed);
    std::string base = trimmed;
    if (!ext.empty()) {
        if (!equal_fold_ascii(ext, ".yaml")) {
            return NameResult{"", "profile filename must use .yaml extension"};
        }
        // Go: strings.TrimSpace(strings.TrimSuffix(trimmed, ext)).
        base = go_trim(trimmed.substr(0, trimmed.size() - ext.size()));
    }
    if (base.empty() || base == "." || base == "..") {
        return NameResult{"", "profile filename is invalid"};
    }
    return NameResult{base + ".yaml", std::nullopt};
}

// Go: profilestore.normalizeSelectors — trim, drop empties, dedupe first-seen.
std::vector<std::string> normalize_selectors(const std::vector<std::string>& selectors) {
    std::vector<std::string> cleaned;
    std::unordered_set<std::string> seen;
    for (const auto& selector : selectors) {
        const std::string trimmed = go_trim(selector);
        if (trimmed.empty()) continue;
        if (!seen.insert(trimmed).second) continue;
        cleaned.push_back(trimmed);
    }
    return cleaned;
}

// ---------------------------------------------------------------------------
// Go's error texts
// ---------------------------------------------------------------------------

// Go: syscall.Errno.Error() on darwin — the lowercase-first-letter form of
// strerror(). The table covers the codes the store can actually surface; the
// fallback keeps the same shape for the rest.
std::string go_errno_text(int err) {
    switch (err) {
        case ENOENT: return "no such file or directory";
        case EACCES: return "permission denied";
        case EEXIST: return "file exists";
        case ENOTDIR: return "not a directory";
        case EISDIR: return "is a directory";
        case ESPIPE: return "illegal seek";
        default: break;
    }
    const char* text = std::strerror(err);
    if (text == nullptr) return std::to_string(err);
    std::string out(text);
    if (!out.empty()) {
        out[0] = static_cast<char>(std::tolower(static_cast<unsigned char>(out[0])));
    }
    return out;
}

// Go: fmt.Errorf("%w", err) on an *os.PathError — "<op> <path>: <errno>".
std::string go_path_error_text(const char* op, const std::string& path, int err) {
    return std::string(op) + " " + path + ": " + go_errno_text(err);
}

// The same for std::filesystem. On Windows its codes are not errno values, but
// most map to one.
std::string error_code_text(const std::error_code& ec) {
    const std::error_condition condition = ec.default_error_condition();
    return condition.category() == std::generic_category() ? go_errno_text(condition.value()) : ec.message();
}

// ---------------------------------------------------------------------------
// File I/O
// ---------------------------------------------------------------------------

struct FileContent {
    std::string content;
    std::optional<std::string> error;
};

std::FILE* open_file(const std::string& path, bool write) {
#ifdef _WIN32
    // fopen would read the UTF-8 name as ANSI.
    return ::_wfopen(std::filesystem::path(path).c_str(), write ? L"wb" : L"rb");
#else
    return std::fopen(path.c_str(), write ? "wb" : "rb");
#endif
}

FileContent read_file_text(const std::string& path) {
    std::FILE* file = open_file(path, false);
    if (file == nullptr) return FileContent{"", go_path_error_text("open", path, errno)};
    std::string content;
    char buffer[65536];
    std::size_t n;
    while ((n = std::fread(buffer, 1, sizeof(buffer), file)) > 0) content.append(buffer, n);
    const int err = std::ferror(file) ? errno : 0;
    std::fclose(file);
    if (err != 0) return FileContent{"", go_errno_text(err)};
    return FileContent{content, std::nullopt};
}

std::optional<std::string> write_file_text(const std::string& path, const std::string& content) {
    std::FILE* file = open_file(path, true);
    if (file == nullptr) return go_path_error_text("open", path, errno);
    const bool written = std::fwrite(content.data(), 1, content.size(), file) == content.size();
    const int write_err = errno;
    const bool closed = std::fclose(file) == 0;  // flushes, so it can fail too
    if (!written) return go_path_error_text("write", path, write_err);
    if (!closed) return go_path_error_text("write", path, errno);
    return std::nullopt;
}

std::optional<std::string> go_mkdir_all(const std::string& path) {
    std::error_code ec;
    std::filesystem::create_directories(path, ec);
    if (ec) return "mkdir " + path + ": " + error_code_text(ec);
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// Float formatting (Go: strconv.FormatFloat(v, 'g', -1, bitSize))
// ---------------------------------------------------------------------------

}  // namespace

// Go: strconv.FormatFloat(v, 'g', -1, bitSize) — shortest round-trip form,
// scientific iff the decimal exponent is < -4 or >= 6. Verified byte-for-byte
// against Go's output by src/profile_store_test.cpp.
std::string go_format_float(double value, int bit_size) {
    if (std::isnan(value)) return ".nan";
    if (std::isinf(value)) return value < 0 ? "-.inf" : ".inf";
    if (value == 0.0) return std::signbit(value) ? "-0" : "0";
    // Format at the value's own bit width: a float32 must round-trip as
    // float32, not as the wider double it was widened to.
    if (bit_size == 32) value = static_cast<double>(static_cast<float>(value));

    // Shortest round-trip digits: the smallest number of significant digits
    // that round-trips back to the same value at the given bit size.
    char buffer[64];
    const int max_digits = bit_size == 32 ? 9 : 17;
    std::string digits;
    int found_exp = 0;
    for (int p = 1; p <= max_digits; ++p) {
        std::snprintf(buffer, sizeof(buffer), "%.*e", p - 1, value);
        const double round_trip = std::strtod(buffer, nullptr);
        const float round_trip32 = static_cast<float>(round_trip);
        if (bit_size == 32 ? round_trip32 == static_cast<float>(value) : round_trip == value) {
            std::string formatted(buffer);
            const auto exponent_pos = formatted.find('e');
            found_exp = std::atoi(formatted.c_str() + exponent_pos + 1);
            formatted.erase(exponent_pos);
            const auto dot = formatted.find('.');
            if (dot != std::string::npos) formatted.erase(dot, 1);
            digits = formatted;
            break;
        }
    }
    if (digits.empty()) {
        // Unreachable for finite values; keep the 17-digit fallback.
        std::snprintf(buffer, sizeof(buffer), "%.17e", value);
        digits = buffer;
    }
    const bool negative = digits[0] == '-';
    if (negative) digits.erase(0, 1);

    const int nd = static_cast<int>(digits.size());
    const int dp = found_exp + 1;  // Go's digs.dp semantics.
    const int exponent = dp - 1;

    if (exponent < -4 || exponent >= 6) {
        // Scientific: d.ddd e±dd with the exponent padded to >= 2 digits.
        std::string out;
        if (negative) out += '-';
        out += digits[0];
        const int precision = nd - 1;
        if (precision > 0) {
            out += '.';
            for (int i = 1; i <= precision; ++i) {
                out += (i < nd) ? digits[static_cast<std::size_t>(i)] : '0';
            }
        }
        out += 'e';
        int e = exponent;
        if (e < 0) {
            out += '-';
            e = -e;
        } else {
            out += '+';
        }
        if (e < 10) {
            out += '0';
            out += static_cast<char>('0' + e);
        } else if (e < 100) {
            out += static_cast<char>('0' + e / 10);
            out += static_cast<char>('0' + e % 10);
        } else {
            out += static_cast<char>('0' + e / 100);
            out += static_cast<char>('0' + (e / 10) % 10);
            out += static_cast<char>('0' + e % 10);
        }
        return out;
    }

    // Fixed.
    std::string out;
    if (negative) out += '-';
    const int fraction = std::max(nd - dp, 0);
    if (dp > 0) {
        const int m = std::min(nd, dp);
        out += digits.substr(0, static_cast<std::size_t>(m));
        for (int i = m; i < dp; ++i) out += '0';
    } else {
        out += '0';
    }
    if (fraction > 0) {
        out += '.';
        for (int i = 0; i < fraction; ++i) {
            const int j = dp + i;
            out += (0 <= j && j < nd) ? digits[static_cast<std::size_t>(j)] : '0';
        }
    }
    return out;
}

namespace {

// ---------------------------------------------------------------------------
// YAML marshalling (yaml.v3's layout, via YAML::Emitter)
// ---------------------------------------------------------------------------

// Per-member omitempty: a member struct whose fields are all zero is omitted
// (Go: yaml.v3's isZero on the omitempty struct field). LEDProfile is the
// exception — its On/Off func fields make isZero always false, so all 23 LED
// members are always emitted (as {} when empty).
bool is_zero(const ButtonProfile& profile) {
    return profile.single_click.empty() && profile.double_click.empty();
}
bool is_zero(const KnobProfile& profile) {
    return profile.datarefs.empty() && profile.commands.empty();
}
bool is_zero(const DataProfile& profile) {
    return profile.datarefs.empty() && !profile.value;
}
bool is_zero(const ConditionProfile& profile) {
    return profile.datarefs.empty() && profile.condition.empty();
}

void emit_command_seq(YAML::Emitter& out, const char* key, const std::vector<Command>& commands) {
    if (commands.empty()) return;
    out << YAML::Key << key << YAML::Value << YAML::BeginSeq;
    for (const auto& command : commands) {
        out << YAML::BeginMap;
        if (!command.command_str.empty()) {
            out << YAML::Key << "command_str" << YAML::Value << command.command_str;
        }
        out << YAML::EndMap;
    }
    out << YAML::EndSeq;
}

void emit_dataref_seq(YAML::Emitter& out, const char* key, const std::vector<Dataref>& datarefs) {
    if (datarefs.empty()) return;
    out << YAML::Key << key << YAML::Value << YAML::BeginSeq;
    for (const auto& dataref : datarefs) {
        out << YAML::BeginMap;
        if (!dataref.dataref_str.empty()) {
            out << YAML::Key << "dataref_str" << YAML::Value << dataref.dataref_str;
        }
        if (dataref.index != 0) {
            out << YAML::Key << "index" << YAML::Value << dataref.index;
        }
        out << YAML::EndMap;
    }
    out << YAML::EndSeq;
}

void emit_condition_seq(YAML::Emitter& out, const char* key, const std::vector<DatarefCondition>& conditions) {
    if (conditions.empty()) return;
    out << YAML::Key << key << YAML::Value << YAML::BeginSeq;
    for (const auto& condition : conditions) {
        out << YAML::BeginMap;
        if (!condition.dataref_str.empty()) {
            out << YAML::Key << "dataref_str" << YAML::Value << condition.dataref_str;
        }
        if (condition.index != 0) {
            out << YAML::Key << "index" << YAML::Value << condition.index;
        }
        if (!condition.op.empty()) {
            out << YAML::Key << "operator" << YAML::Value << condition.op;
        }
        if (condition.threshold) {
            out << YAML::Key << "threshold" << YAML::Value << go_format_float(*condition.threshold, 32);
        }
        out << YAML::EndMap;
    }
    out << YAML::EndSeq;
}

void emit_led_member(YAML::Emitter& out, const char* key, const LEDProfile& profile) {
    // Always emitted: Go's isZero never reports a struct with func fields as
    // zero, so every LED member appears ({} when empty).
    out << YAML::Key << key << YAML::Value << YAML::BeginMap;
    emit_condition_seq(out, "datarefs", profile.datarefs);
    if (!profile.condition.empty()) {
        out << YAML::Key << "condition" << YAML::Value << profile.condition;
    }
    out << YAML::EndMap;
}

void emit_button_member(YAML::Emitter& out, const char* key, const ButtonProfile& profile) {
    if (is_zero(profile)) return;
    out << YAML::Key << key << YAML::Value << YAML::BeginMap;
    emit_command_seq(out, "single_click", profile.single_click);
    emit_command_seq(out, "double_click", profile.double_click);
    out << YAML::EndMap;
}

void emit_knob_member(YAML::Emitter& out, const char* key, const KnobProfile& profile) {
    if (is_zero(profile)) return;
    out << YAML::Key << key << YAML::Value << YAML::BeginMap;
    emit_dataref_seq(out, "datarefs", profile.datarefs);
    emit_command_seq(out, "commands", profile.commands);
    out << YAML::EndMap;
}

void emit_data_member(YAML::Emitter& out, const char* key, const DataProfile& profile) {
    if (is_zero(profile)) return;
    out << YAML::Key << key << YAML::Value << YAML::BeginMap;
    emit_dataref_seq(out, "datarefs", profile.datarefs);
    if (profile.value) {
        out << YAML::Key << "value" << YAML::Value << go_format_float(*profile.value, 32);
    }
    out << YAML::EndMap;
}

void emit_condition_member(YAML::Emitter& out, const char* key, const ConditionProfile& profile) {
    if (is_zero(profile)) return;
    out << YAML::Key << key << YAML::Value << YAML::BeginMap;
    emit_condition_seq(out, "datarefs", profile.datarefs);
    if (!profile.condition.empty()) {
        out << YAML::Key << "condition" << YAML::Value << profile.condition;
    }
    out << YAML::EndMap;
}

void emit_metadata(YAML::Emitter& out, const Metadata& metadata) {
    out << YAML::Key << "metadata" << YAML::Value << YAML::BeginMap;
    if (!metadata.name.empty()) {
        out << YAML::Key << "name" << YAML::Value << metadata.name;
    }
    if (!metadata.description.empty()) {
        out << YAML::Key << "description" << YAML::Value << metadata.description;
    }
    if (!metadata.selectors.empty()) {
        out << YAML::Key << "selectors" << YAML::Value << YAML::BeginSeq;
        for (const auto& selector : metadata.selectors) {
            out << selector;
        }
        out << YAML::EndSeq;
    }
    out << YAML::EndMap;
}

void emit_buttons(YAML::Emitter& out, const Buttons& buttons) {
    out << YAML::Key << "buttons" << YAML::Value << YAML::BeginMap;
    emit_button_member(out, "hdg", buttons.hdg);
    emit_button_member(out, "nav", buttons.nav);
    emit_button_member(out, "alt", buttons.alt);
    emit_button_member(out, "apr", buttons.apr);
    emit_button_member(out, "vs", buttons.vs);
    emit_button_member(out, "ap", buttons.ap);
    emit_button_member(out, "ias", buttons.ias);
    emit_button_member(out, "rev", buttons.rev);
    out << YAML::EndMap;
}

void emit_knobs(YAML::Emitter& out, const Knobs& knobs) {
    out << YAML::Key << "knobs" << YAML::Value << YAML::BeginMap;
    emit_knob_member(out, "ap_hdg", knobs.ap_hdg);
    emit_knob_member(out, "ap_vs", knobs.ap_vs);
    emit_knob_member(out, "ap_alt", knobs.ap_alt);
    emit_knob_member(out, "ap_ias", knobs.ap_ias);
    emit_knob_member(out, "ap_crs", knobs.ap_crs);
    out << YAML::EndMap;
}

void emit_leds(YAML::Emitter& out, const Leds& leds) {
    out << YAML::Key << "leds" << YAML::Value << YAML::BeginMap;
    emit_led_member(out, "hdg", leds.hdg);
    emit_led_member(out, "nav", leds.nav);
    emit_led_member(out, "alt", leds.alt);
    emit_led_member(out, "apr", leds.apr);
    emit_led_member(out, "vs", leds.vs);
    emit_led_member(out, "ap", leds.ap);
    emit_led_member(out, "ias", leds.ias);
    emit_led_member(out, "rev", leds.rev);
    emit_led_member(out, "gear", leds.gear);
    emit_led_member(out, "master_warn", leds.master_warn);
    emit_led_member(out, "master_caution", leds.master_caution);
    emit_led_member(out, "fire", leds.fire);
    emit_led_member(out, "oil_low_pressure", leds.oil_low_pressure);
    emit_led_member(out, "fuel_low_pressure", leds.fuel_low_pressure);
    emit_led_member(out, "anti_ice", leds.anti_ice);
    emit_led_member(out, "eng_starter", leds.eng_starter);
    emit_led_member(out, "apu", leds.apu);
    emit_led_member(out, "vacuum", leds.vacuum);
    emit_led_member(out, "hydro_low_pressure", leds.hydro_low_pressure);
    emit_led_member(out, "aux_fuel_pump", leds.aux_fuel_pump);
    emit_led_member(out, "parking_brake", leds.parking_brake);
    emit_led_member(out, "volt_low", leds.volt_low);
    emit_led_member(out, "doors", leds.doors);
    out << YAML::EndMap;
}

void emit_data(YAML::Emitter& out, const Data& data) {
    out << YAML::Key << "data" << YAML::Value << YAML::BeginMap;
    emit_data_member(out, "ap_alt_step", data.ap_alt_step);
    emit_data_member(out, "ap_vs_step", data.ap_vs_step);
    emit_data_member(out, "ap_ias_step", data.ap_ias_step);
    emit_data_member(out, "double_click_threshold_ms", data.double_click_threshold_ms);
    out << YAML::EndMap;
}

void emit_trim_wheels(YAML::Emitter& out, const TrimWheels& trim) {
    out << YAML::Key << "trim_wheels" << YAML::Value << YAML::BeginMap;
    if (!trim.up_cmd.empty()) {
        out << YAML::Key << "up_cmd" << YAML::Value << trim.up_cmd;
    }
    if (!trim.down_cmd.empty()) {
        out << YAML::Key << "down_cmd" << YAML::Value << trim.down_cmd;
    }
    if (trim.sensitivity) {
        out << YAML::Key << "sensitivity" << YAML::Value << go_format_float(*trim.sensitivity, 64);
    }
    if (trim.window_ms) {
        out << YAML::Key << "window_ms" << YAML::Value << *trim.window_ms;
    }
    out << YAML::EndMap;
}

void emit_conditions(YAML::Emitter& out, const Conditions& conditions) {
    out << YAML::Key << "conditions" << YAML::Value << YAML::BeginMap;
    emit_condition_member(out, "bus_voltage", conditions.bus_voltage);
    emit_condition_member(out, "retractable_gear", conditions.retractable_gear);
    out << YAML::EndMap;
}

}  // namespace

std::string marshal_profile(const Profile& profile) {
    YAML::Emitter out;
    out.SetIndent(4);
    out.SetNullFormat(YAML::LowerNull);
    out << YAML::BeginMap;
    // metadata has no omitempty tag — always emitted (null when nil).
    if (profile.metadata) {
        emit_metadata(out, *profile.metadata);
    } else {
        out << YAML::Key << "metadata" << YAML::Value << YAML::Null;
    }
    if (profile.buttons) emit_buttons(out, *profile.buttons);
    if (profile.knobs) emit_knobs(out, *profile.knobs);
    if (profile.leds) emit_leds(out, *profile.leds);
    if (profile.data) emit_data(out, *profile.data);
    if (profile.trim_wheels) emit_trim_wheels(out, *profile.trim_wheels);
    if (profile.conditions) emit_conditions(out, *profile.conditions);
    out << YAML::EndMap;
    return std::string(out.c_str());
}

// ---------------------------------------------------------------------------
// Directory listing (Go: profilestore.ReadDir)
// ---------------------------------------------------------------------------

DirRead read_dir(const std::string& profiles_dir) {
    std::error_code ec;
    std::vector<std::string> yaml_files;
    for (std::filesystem::directory_iterator it(profiles_dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code type_ec;
        if (it->symlink_status(type_ec).type() == std::filesystem::file_type::directory) continue;
        const std::string name = it->path().filename().string();
        if (is_yaml_ext(name)) yaml_files.push_back(name);
    }
    if (ec) {
        return DirRead{{}, {}, {},
                       "failed to read profiles folder \"" + profiles_dir + "\": " + error_code_text(ec)};
    }

    std::sort(yaml_files.begin(), yaml_files.end());
    if (yaml_files.empty()) {
        return DirRead{{}, {}, {}, "profiles folder does not contain any .yaml files"};
    }

    DirRead result;
    result.profiles.reserve(yaml_files.size());
    result.files.reserve(yaml_files.size());
    result.errors.reserve(yaml_files.size());
    for (const auto& yaml_file : yaml_files) {
        const std::string file_name = go_join(profiles_dir, yaml_file);
        const FileContent content = read_file_text(file_name);
        if (content.error) {
            result.profiles.emplace_back();
            result.files.push_back(file_name);
            result.errors.push_back("failed to read: " + *content.error);
            continue;
        }
        try {
            result.profiles.push_back(parse_profile_text(content.content));
            result.files.push_back(file_name);
            result.errors.emplace_back();
        } catch (const YAML::Exception& e) {
            // Go: yaml.Unmarshal error → "YAML syntax error: %v"; the yaml-cpp
            // text differs (documented quirk), both sides skip the file.
            result.profiles.emplace_back();
            result.files.push_back(file_name);
            result.errors.push_back("YAML syntax error: " + std::string(e.what()));
        }
    }
    return result;
}

CombineResult combine(const DirRead& defaults, const DirRead& users) {
    struct Entry {
        Profile profile;
        std::string file;
        std::string err;
        std::string source;
        std::string sort_key;
    };
    std::vector<Entry> entries;
    entries.reserve(defaults.files.size() + users.files.size());
    for (std::size_t i = 0; i < defaults.files.size(); ++i) {
        entries.push_back({defaults.profiles[i], defaults.files[i], defaults.errors[i], k_source_default,
                           go_lower(go_base(defaults.files[i]))});
    }
    for (std::size_t i = 0; i < users.files.size(); ++i) {
        entries.push_back({users.profiles[i], users.files[i], users.errors[i], k_source_user,
                           go_lower(go_base(users.files[i]))});
    }
    // Go: sort.SliceStable by the lowercase base name.
    std::stable_sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) {
        return a.sort_key < b.sort_key;
    });
    CombineResult result;
    result.profiles.reserve(entries.size());
    result.files.reserve(entries.size());
    result.errors.reserve(entries.size());
    result.sources.reserve(entries.size());
    for (const auto& entry : entries) {
        result.profiles.push_back(entry.profile);
        result.files.push_back(entry.file);
        result.errors.push_back(entry.err);
        result.sources.push_back(entry.source);
    }
    return result;
}

// ---------------------------------------------------------------------------
// Store
// ---------------------------------------------------------------------------

Store::Store(std::string profiles_dir) {
    // Go: New — Clean the dir, then Join(Dir(profilesDir), UserFolderName).
    profiles_dir_ = go_clean(profiles_dir);
    user_dir_ = go_join(go_dir(profiles_dir_), k_user_folder_name);
}

std::optional<std::string> Store::reload() {
    const DirRead defaults = read_dir(profiles_dir_);
    if (defaults.error) {
        std::lock_guard<std::shared_mutex> lock(mu_);
        load_err_ = *defaults.error;
        return defaults.error;
    }

    DirRead users;
    bool user_listing_loaded = false;
    {
        std::error_code ec;
        const auto status = std::filesystem::status(user_dir_, ec);
        // Go: os.Stat(userDir) == nil && info.IsDir().
        if (!ec && status.type() == std::filesystem::file_type::directory) {
            users = read_dir(user_dir_);
            user_listing_loaded = !users.error;
        }
    }

    CombineResult merged;
    if (user_listing_loaded) {
        merged = combine(defaults, users);
    } else {
        merged.profiles = defaults.profiles;
        merged.files = defaults.files;
        merged.errors = defaults.errors;
        merged.sources.assign(defaults.files.size(), k_source_default);
    }

    std::lock_guard<std::shared_mutex> lock(mu_);
    profiles_ = std::move(merged.profiles);
    files_ = std::move(merged.files);
    errors_ = std::move(merged.errors);
    sources_ = std::move(merged.sources);
    load_err_.clear();
    return std::nullopt;
}

StoreStatus Store::status() const {
    std::shared_lock<std::shared_mutex> lock(mu_);
    std::size_t parse_errors = 0;
    for (const auto& error : errors_) {
        if (!error.empty()) ++parse_errors;
    }
    return StoreStatus{profiles_dir_, user_dir_, profiles_.size(), load_err_, parse_errors};
}

// The four accessors below return by value — Go's copyOf semantics. Returning
// references into the internal vectors let a caller's view outlive the lock
// and race with reload()'s move-assign (TSan flagged exactly that).
std::vector<Profile> Store::profiles() const {
    std::shared_lock<std::shared_mutex> lock(mu_);
    return profiles_;
}

std::vector<std::string> Store::files() const {
    std::shared_lock<std::shared_mutex> lock(mu_);
    return files_;
}

std::vector<std::string> Store::errors() const {
    std::shared_lock<std::shared_mutex> lock(mu_);
    return errors_;
}

std::vector<std::string> Store::sources() const {
    std::shared_lock<std::shared_mutex> lock(mu_);
    return sources_;
}

Profile Store::profile(const std::string& name) const {
    std::shared_lock<std::shared_mutex> lock(mu_);
    for (const auto& loaded : profiles_) {
        if (loaded.metadata && loaded.metadata->name == name) return loaded;
    }
    return Profile{};
}

std::optional<std::string> Store::save(std::size_t index, const Profile& profile) {
    // Go: Save holds the lock for the whole operation (no nested Reload).
    std::unique_lock<std::shared_mutex> lock(mu_);
    if (profiles_.empty()) return "no profiles are loaded";
    if (index >= profiles_.size() || index >= files_.size()) return "profile index out of range";

    // Go: sanitizeForSave is a JSON round-trip — structural no-op in C++.
    const std::string output = marshal_profile(profile);

    const std::optional<std::string> mkdir_err = go_mkdir_all(user_dir_);
    if (mkdir_err) return "failed to create user profiles folder: " + *mkdir_err;
    const std::string user_file_path = go_join(user_dir_, go_base(files_[index]));
    const std::optional<std::string> write_err = write_file_text(user_file_path, output);
    if (write_err) return *write_err;

    profiles_[index] = profile;
    files_[index] = user_file_path;
    errors_[index].clear();
    sources_[index] = k_source_user;
    return std::nullopt;
}

CreateResult Store::create_from_default(const std::string& filename, const std::string& profile_name,
                                        const std::string& description,
                                        const std::vector<std::string>& selectors) {
    // Go: CreateFromDefault holds no lock until the final Reload — mirror that.
    const NameResult normalized = normalize_filename(filename);
    if (normalized.error) return CreateResult{"", *normalized.error};
    const std::string name = go_trim(profile_name);
    if (name.empty()) return CreateResult{"", "profile name is required"};
    const std::vector<std::string> cleaned_selectors = normalize_selectors(selectors);
    if (cleaned_selectors.empty()) return CreateResult{"", "at least one selector is required"};

    const std::optional<std::string> mkdir_err = go_mkdir_all(user_dir_);
    if (mkdir_err) return CreateResult{"", "failed to create user profiles folder: " + *mkdir_err};
    const std::string new_profile_path = go_join(user_dir_, normalized.name);
    std::error_code ec;
    if (std::filesystem::exists(new_profile_path, ec)) {
        return CreateResult{"", "profile \"" + normalized.name + "\" already exists in user profiles"};
    } else if (ec) {
        return CreateResult{"", "failed to check existing profile \"" + normalized.name + "\": " +
                                    error_code_text(ec)};
    }

    const std::string template_path = go_join(profiles_dir_, k_default_template);
    const FileContent content = read_file_text(template_path);
    if (content.error) {
        return CreateResult{"", "failed to read template \"" + template_path + "\": " + *content.error};
    }
    Profile profile;
    try {
        profile = parse_profile_text(content.content);
    } catch (const YAML::Exception& e) {
        // yaml-cpp's error text differs from yaml.v3's (documented quirk).
        return CreateResult{"", "failed to parse template \"" + template_path + "\": " + e.what()};
    }

    if (!profile.metadata) profile.metadata = Metadata{};
    profile.metadata->name = name;
    profile.metadata->description = go_trim(description);
    profile.metadata->selectors = cleaned_selectors;

    const std::string output = marshal_profile(profile);
    const std::optional<std::string> write_err = write_file_text(new_profile_path, output);
    if (write_err) {
        return CreateResult{"", "failed to create profile \"" + new_profile_path + "\": " + *write_err};
    }

    const std::optional<std::string> reload_err = reload();
    if (reload_err) return CreateResult{"", "profile created but reload failed: " + *reload_err};
    return CreateResult{new_profile_path, std::nullopt};
}

DeleteResult Store::delete_user_profiles(const std::vector<std::string>& files) {
    // Go: DeleteUserProfiles holds no lock; each Reload takes it. Mirror that.
    if (files.empty()) return DeleteResult{0, "no profiles selected"};

    const std::string user_dir = go_clean(user_dir_);
    std::vector<std::string> targets;
    std::unordered_set<std::string> seen;
    for (const auto& file : files) {
        const std::string clean = go_clean(file);
        if (go_dir(clean) != user_dir || !equal_fold_ascii(go_ext(clean), ".yaml")) {
            return DeleteResult{0, "only files in \"" + std::string(k_user_folder_name) +
                                        "\" can be deleted: \"" + go_base(file) + "\""};
        }
        if (seen.count(clean) != 0) continue;
        seen.insert(clean);
        targets.push_back(clean);
    }

    std::size_t deleted = 0;
    for (const auto& target : targets) {
        std::error_code ec;
        if (!std::filesystem::remove(target, ec)) {
            if (!ec) continue;  // already gone
            reload();  // Go: _ = s.Reload()
            return DeleteResult{deleted,
                               "failed to delete \"" + go_base(target) + "\": " + error_code_text(ec)};
        }
        ++deleted;
    }

    const std::optional<std::string> reload_err = reload();
    if (reload_err) {
        return DeleteResult{deleted, "deleted " + std::to_string(deleted) + " profile(s) but reload failed: " +
                                         *reload_err};
    }
    return DeleteResult{deleted, std::nullopt};
}

}  // namespace zoal