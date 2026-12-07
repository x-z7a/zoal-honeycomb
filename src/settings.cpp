#include "settings.h"

#include <filesystem>
#include <fstream>

namespace zoal {
namespace {

std::string trim(const std::string& text) {
    const auto begin = text.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) return "";
    return text.substr(begin, text.find_last_not_of(" \t\r\n") - begin + 1);
}

}  // namespace

std::string settings_path(const std::string& system_path) {
    return (std::filesystem::path(system_path) / "Output" / "preferences" / "zoal_honeycomb.cfg").string();
}

Settings load_settings(const std::string& path) {
    Settings settings;
    std::ifstream file{std::filesystem::path(path)};  // a plain string would be read as ANSI on Windows
    std::string line;
    while (std::getline(file, line)) {
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        if (trim(line.substr(0, eq)) == "knob_acceleration") {
            settings.smooth_knobs = trim(line.substr(eq + 1)) == "smooth";
        }
    }
    return settings;
}

std::optional<std::string> save_settings(const std::string& path, const Settings& settings) {
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
    if (ec) return ec.message();
    std::ofstream file(std::filesystem::path(path), std::ios::trunc);
    file << "knob_acceleration = " << (settings.smooth_knobs ? "smooth" : "classic") << "\n";
    file.close();
    if (!file) return "cannot write " + path;
    return std::nullopt;
}

}  // namespace zoal
