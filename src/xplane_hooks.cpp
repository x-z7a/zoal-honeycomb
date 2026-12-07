// Migration step 12 of docs/migration-cgo-bridge.md — the production
// XPLM-backed seam implementations: dataref accessors, command/menu/lifecycle
// hooks, TTS, and the production logger for main.cpp (the entry points).
//
// It references XPLM symbols, so the makefile keeps it out of the test
// binaries (SIM_SRCS).
//
// The three C trampolines mirror the goplane C trampolines they replace
// (module cache github.com/xairline/goplane@v1.301.5):
//
//   MenuTrampoline      — goplane's menuHandler keys a registry by a leaked
//                         CString menu ref; here the key is a self-generated
//                         integer-as-pointer (X-Plane echoes the refcon
//                         verbatim). No try/catch — goplane's has none either
//                         (a missing ref nil-derefs in Go; the C++ lookup
//                         simply finds nothing and returns).
//   CommandTrampoline   — same registry pattern for command refcons, wrapped
//                         in try/catch mirroring goplane's panic-recover
//                         (which logs "Error during commandCallback: %v" via
//                         the RAW DebugString — no "[plugin]" prefix, no
//                         level, no trailing newline — and returns 0; the
//                         C++ side logs one line without the stack trace Go
//                         adds).
//   FlightLoopTrampoline — the refcon IS the FlightLoop* (no registry; goplane
//                         also holds one entry per registration and the app
//                         registers exactly one). Wrapped in try/catch
//                         mirroring goplane's panic-recover (which logs
//                         "Error during flightLoop: %v" through logging.Errorf
//                         — "[plugin] ERROR: ..." — and returns 0.0f).
//
// The registries are touched only on X-Plane's main thread (menu items,
// command handlers, and the flight loop all fire there), so no locking is
// needed — same as goplane's maps.

#include <cstdarg>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "xplm.h"
#include "xplane_hooks.h"

namespace zoal {
namespace {

// The production logger instance, set by its constructor. The flight-loop
// trampoline logs its error lines through it so they match goplane's
// writeMessage output ("[plugin] ERROR: Error during flightLoop: <what>").
// Only one XplaneLogger exists (main.cpp's composition root).
XplaneLogger* g_production_logger = nullptr;

// ---- registries ----

// Menu registry: X-Plane echoes the menu refcon verbatim, so the trampoline
// keys this map by the self-generated key. Entries live for the process
// (goplane's handlers map does too).
struct MenuEntry {
    std::function<void(void*, int)> handler;
    // The caller's menuRef, passed to the handler verbatim (goplane:
    // info.handler(info.menuRef, itemRef)). The app passes nullptr
    // (plugin.go:57); the value is preserved for the shape.
    void* caller_menu_ref;
};
std::map<void*, std::unique_ptr<MenuEntry>> g_menus;
std::uint64_t g_menu_key = 0;

// Command registry: same pattern for command refcons (goplane's callbacks
// map).
struct CommandEntry {
    CommandHandler handler;
    std::string ref;  // Go: regInfo.ref — the command's string ref
};
std::map<void*, std::unique_ptr<CommandEntry>> g_commands;
std::uint64_t g_command_key = 0;

// The self-generated unique refcon: X-Plane echoes the refcon verbatim, so a
// small integer-as-pointer works as a registry key. goplane uses a leaked
// CString id instead; both give process-lifetime uniqueness.
void* MakeMenuKey() { return reinterpret_cast<void*>(static_cast<std::uintptr_t>(++g_menu_key)); }
void* MakeCommandKey() { return reinterpret_cast<void*>(static_cast<std::uintptr_t>(++g_command_key)); }

// ---- C trampolines ----

// X-Plane's menu callback (XPLMMenuHandler_f): the menu refcon is the
// registry key, the item refcon is the registered item id (Go: itemRef.(int)).
// No try/catch — goplane's menu trampoline has none either.
void MenuTrampoline(void* menu_ref, void* item_ref) {
    auto it = g_menus.find(menu_ref);
    if (it == g_menus.end()) {
        return;
    }
    it->second->handler(it->second->caller_menu_ref,
                        static_cast<int>(reinterpret_cast<std::uintptr_t>(item_ref)));
}

// X-Plane's command callback (XPLMCommandCallback_f): the refcon is the
// registry key. The try/catch mirrors goplane's panic-recover; the error line
// is written RAW (no "[plugin]" prefix, no trailing newline) exactly as
// goplane's DebugString call does.
void LogCommandError(const char* what) {
    XPLMDebugString(("Error during commandCallback: " + std::string(what)).c_str());
}

int CommandTrampoline(XPLMCommandRef command, XPLMCommandPhase phase, void* refcon) {
    try {
        auto it = g_commands.find(refcon);
        if (it == g_commands.end()) {
            return 0;
        }
        return it->second->handler(command, static_cast<CommandPhase>(phase), it->second->ref);
    } catch (const std::exception& e) {
        LogCommandError(e.what());
        return 0;
    } catch (...) {
        LogCommandError("unknown exception");
        return 0;
    }
}

// X-Plane's flight-loop callback (XPLMFlightLoop_f): the refcon IS the
// FlightLoop*. The second parameter is unnamed — the Go body never reads it
// (tick drops it), and -Wextra would flag a named-but-unused parameter.
void LogFlightLoopError(const char* what) {
    if (g_production_logger != nullptr) {
        g_production_logger->Errorf("Error during flightLoop: %s", what);
    } else {
        XPLMDebugString(("Error during flightLoop: " + std::string(what) + "\n").c_str());
    }
}

float FlightLoopTrampoline(float elapsed_since_last_call, float /*elapsed_time*/, int counter,
                           void* refcon) {
    try {
        auto* loop = static_cast<FlightLoop*>(refcon);
        return loop->tick(elapsed_since_last_call, counter);
    } catch (const std::exception& e) {
        LogFlightLoopError(e.what());
        return 0.0f;
    } catch (...) {
        LogFlightLoopError("unknown exception");
        return 0.0f;
    }
}

}  // namespace

// ---- production logger ----

XplaneLogger::XplaneLogger(std::string plugin_name) : plugin_name_(std::move(plugin_name)) {
    g_production_logger = this;
}

std::string XplaneLogger::vformat(const char* format, va_list ap) {
    // Two-pass vsnprintf, mirroring ConsoleLogger::emit in logger.h. The
    // buffer holds the trailing NUL that makes c_str() usable, but write()
    // concatenates the message before its own "\n" — a NUL left inside the
    // std::string would truncate the line at XPLMDebugString — so the
    // formatted length is resized down first.
    va_list ap_copy;
    va_copy(ap_copy, ap);
    int n = vsnprintf(nullptr, 0, format, ap_copy);
    va_end(ap_copy);
    if (n < 0) {
        return std::string();
    }
    std::string formatted(static_cast<size_t>(n) + 1, '\0');
    vsnprintf(formatted.data(), static_cast<size_t>(n) + 1, format, ap);
    formatted.resize(static_cast<size_t>(n));
    return formatted;
}

void XplaneLogger::write(const char* level_name, const std::string& message) {
    // Go: goplane's writeMessage — fmt.Sprintf("[%v] %v: %v\n", PluginName,
    // level.name, msg) → XPLMDebugString. The level name is UPPERCASE.
    std::string line;
    line.reserve(plugin_name_.size() + message.size() + 16);
    line += "[";
    line += plugin_name_;
    line += "] ";
    line += level_name;
    line += ": ";
    line += message;
    line += "\n";
    XPLMDebugString(line.c_str());
}

void XplaneLogger::Infof(const char* format, ...) {
    va_list ap;
    va_start(ap, format);
    std::string message = vformat(format, ap);
    va_end(ap);
    write("INFO", message);
}

void XplaneLogger::Info(const std::string& message) { write("INFO", message); }

void XplaneLogger::Debugf(const char* format, ...) {
    if (!debug_enabled_) {
        return;
    }
    va_list ap;
    va_start(ap, format);
    std::string message = vformat(format, ap);
    va_end(ap);
    write("DEBUG", message);
}

void XplaneLogger::Debug(const std::string& message) {
    if (!debug_enabled_) {
        return;
    }
    write("DEBUG", message);
}

void XplaneLogger::Errorf(const char* format, ...) {
    va_list ap;
    va_start(ap, format);
    std::string message = vformat(format, ap);
    va_end(ap);
    write("ERROR", message);
}

void XplaneLogger::Error(const std::string& message) { write("ERROR", message); }

void XplaneLogger::Warningf(const char* format, ...) {
    va_list ap;
    va_start(ap, format);
    std::string message = vformat(format, ap);
    va_end(ap);
    write("WARNING", message);
}

void XplaneLogger::Warning(const std::string& message) { write("WARNING", message); }

// ---- dataref accessors ----

DatarefAccessors MakeDatarefAccessors() {
    DatarefAccessors accessors;
    accessors.find_dataref = [](const std::string& name) -> void* {
        return XPLMFindDataRef(name.c_str());
    };
    accessors.get_string = [](void* ref) -> std::string {
        // Go: dataAccess.GetString — probes the byte length with a NULL
        // buffer, mallocs that many bytes, reads them, and C.GoString stops
        // at the first NUL. There is no length guard on the probe result;
        // mirrored: length <= 0 → empty string, truncate at the first NUL.
        int length = XPLMGetDatab(ref, nullptr, 0, 0);
        std::string value;
        if (length > 0) {
            value.resize(static_cast<size_t>(length));
            XPLMGetDatab(ref, value.data(), 0, length);
            const size_t nul = value.find('\0');
            if (nul != std::string::npos) {
                value.resize(nul);
            }
        }
        return value;
    };
    accessors.get_types = [](void* ref) -> int {
        return XPLMGetDataRefTypes(ref);
    };
    accessors.get_float = [](void* ref) -> double {
        return static_cast<double>(XPLMGetDataf(ref));
    };
    accessors.get_int = [](void* ref) -> double {
        return static_cast<double>(XPLMGetDatai(ref));
    };
    accessors.get_double = [](void* ref) -> double {
        return XPLMGetDatad(ref);
    };
    accessors.get_float_array_at = [](void* ref, int index) -> std::optional<double> {
        // Go: GetFloatArrayData(ref)[index] — probe the count with a NULL
        // buffer, then read; an out-of-range index panics in Go (the caller
        // skips the entry), here it returns nullopt.
        const int count = XPLMGetDatavf(ref, nullptr, 0, 0);
        if (count <= 0 || index < 0 || index >= count) {
            return std::nullopt;
        }
        float value = 0.0f;
        XPLMGetDatavf(ref, &value, index, 1);
        return static_cast<double>(value);
    };
    accessors.get_int_array_at = [](void* ref, int index) -> std::optional<double> {
        // Go: GetIntArrayData(ref)[index] — same pattern as the float one.
        const int count = XPLMGetDatavi(ref, nullptr, 0, 0);
        if (count <= 0 || index < 0 || index >= count) {
            return std::nullopt;
        }
        int value = 0;
        XPLMGetDatavi(ref, &value, index, 1);
        return static_cast<double>(value);
    };
    accessors.get_float_array = [](void* ref) -> std::vector<double> {
        // Go: dataAccess.GetFloatArrayData (whole-array read) — used by the
        // flight loop's GEAR path.
        const int count = XPLMGetDatavf(ref, nullptr, 0, 0);
        std::vector<double> out;
        if (count <= 0) {
            return out;
        }
        std::vector<float> values(static_cast<size_t>(count));
        XPLMGetDatavf(ref, values.data(), 0, count);
        out.reserve(static_cast<size_t>(count));
        for (int i = 0; i < count; ++i) {
            out.push_back(static_cast<double>(values[static_cast<size_t>(i)]));
        }
        return out;
    };
    accessors.set_float = [](void* ref, double value) {
        XPLMSetDataf(ref, static_cast<float>(value));
    };
    accessors.set_int = [](void* ref, int value) {
        XPLMSetDatai(ref, value);
    };
    return accessors;
}

// ---- command hooks ----

CommandHooks MakeCommandHooks() {
    CommandHooks hooks;
    hooks.find_command = [](const std::string& name) -> void* {
        return XPLMFindCommand(name.c_str());
    };
    hooks.command_once = [](void* ref) { XPLMCommandOnce(ref); };
    hooks.command_begin = [](void* ref) { XPLMCommandBegin(ref); };
    hooks.command_end = [](void* ref) { XPLMCommandEnd(ref); };
    hooks.create_command = [](const std::string& name, const std::string& description) -> void* {
        return XPLMCreateCommand(name.c_str(), description.c_str());
    };
    hooks.register_command_handler = [](void* command, CommandHandler handler, bool hold,
                                          const std::string& ref) {
        // Go: utilities.RegisterCommandHandler — XPLMRegisterCommandHandler
        // (command, trampoline, FromBoolToInt(hold), ref).
        auto entry = std::make_unique<CommandEntry>();
        entry->handler = std::move(handler);
        entry->ref = ref;
        void* key = MakeCommandKey();
        g_commands.emplace(key, std::move(entry));
        XPLMRegisterCommandHandler(command, CommandTrampoline, hold ? 1 : 0, key);
    };
    return hooks;
}

// ---- menu hooks ----

MenuHooks MakeMenuHooks() {
    MenuHooks hooks;
    hooks.find_plugins_menu = []() -> void* {
        return XPLMFindPluginsMenu();
    };
    hooks.create_menu = [](const std::string& name, void* parent_menu, int parent_item,
                            const std::function<void(void*, int)>& handler,
                            void* menu_ref) -> void* {
        // Go: menus.CreateMenu — goplane keys its registry by a leaked CString
        // menu ref; here the key is a self-generated integer-as-pointer, and
        // the caller's menuRef is passed through to the handler verbatim
        // (goplane: info.handler(info.menuRef, itemRef)).
        auto entry = std::make_unique<MenuEntry>();
        entry->handler = handler;
        entry->caller_menu_ref = menu_ref;
        void* key = MakeMenuKey();
        g_menus.emplace(key, std::move(entry));
        return XPLMCreateMenu(name.c_str(), parent_menu, parent_item, MenuTrampoline, key);
    };
    hooks.append_menu_item = [](void* menu_id, const std::string& name, int item_ref,
                                 bool force_english) -> int {
        // Go: menus.AppendMenuItem — the item ref is an int in Go
        // (itemRef.(int) in menu.go); passed through as a pointer and echoed
        // back by the trampoline.
        return XPLMAppendMenuItem(menu_id, name.c_str(),
                                   reinterpret_cast<void*>(static_cast<std::uintptr_t>(item_ref)),
                                   force_english ? 1 : 0);
    };
    hooks.append_menu_separator = [](void* menu_id) { XPLMAppendMenuSeparator(menu_id); };
    hooks.check_menu_item = [](void* menu_id, int index, MenuCheck check) {
        XPLMCheckMenuItem(menu_id, index, static_cast<XPLMMenuCheck>(check));
    };
    return hooks;
}

// ---- lifecycle hooks ----

LifecycleHooks MakeLifecycleHooks(FlightLoop& loop) {
    LifecycleHooks hooks;
    hooks.enable_feature = [](const std::string& feature, bool enable) {
        XPLMEnableFeature(feature.c_str(), enable ? 1 : 0);
    };
    hooks.get_system_path = []() -> std::string {
        // Go: utilities.GetSystemPath — XPLMGetSystemPath fills a >=512-byte
        // buffer (the SDK documents 512 as enough for the system path).
        char buffer[512];
        XPLMGetSystemPath(buffer);
        return std::string(buffer);
    };
    hooks.register_flight_loop = [&loop](float interval) {
        // Go: processing.RegisterFlightLoopCallback — the refcon is the
        // flight loop itself; the trampoline casts it back.
        XPLMRegisterFlightLoopCallback(FlightLoopTrampoline, interval, &loop);
    };
    return hooks;
}

// ---- TTS ----

void SpeakString(const std::string& message) {
    // Go: utilities.SpeakString — TTS announcement through X-Plane.
    XPLMSpeakString(message.c_str());
}

}  // namespace zoal