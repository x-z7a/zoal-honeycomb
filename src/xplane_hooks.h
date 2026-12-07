#pragma once
//
// Migration step 12 of docs/migration-cgo-bridge.md — the real XPLM-backed
// hook factories and the production logger for main.cpp (the entry points).
//
// The .cpp references XPLM symbols and is excluded from the test binaries
// (the makefile's SIM_SRCS). The header itself stays free of XPLM declarations: it names
// only the seam structs (plugin_manager.h, commands.h, flight_loop.h,
// condition_eval.h) and the XplaneLogger class, so the makefile's standalone
// header syntax check still passes and nothing else in src/ pulls XPLM into
// the test binaries.
//
// What lives here (all in namespace zoal):
//
//   XplaneLogger          — the production Logger: every message is formatted
//                           "[plugin name] LEVEL: message\n" and written to
//                           X-Plane's Log.txt via XPLMDebugString — the same
//                           bytes goplane's writeMessage produces. Debug*
//                           writes are gated on the Enable Debug menu item
//                           (Go: logging.MinLevel flip).
//   MakeDatarefAccessors  — DatarefAccessors over XPLMFindDataRef /
//                           XPLMGetDatab / XPLMGetDatavi / XPLMGetDatavf /
//                           XPLMGetDatai/f/d / XPLMSetDatai/f.
//   MakeCommandHooks       — CommandHooks over XPLMFindCommand /
//                           XPLMCreateCommand / XPLMRegisterCommandHandler /
//                           XPLMCommandOnce / XPLMCommandBegin / XPLMCommandEnd.
//   MakeMenuHooks          — MenuHooks over XPLMFindPluginsMenu /
//                           XPLMCreateMenu / XPLMAppendMenuItem /
//                           XPLMAppendMenuSeparator / XPLMCheckMenuItem.
//   MakeLifecycleHooks     — LifecycleHooks over XPLMEnableFeature /
//                           XPLMGetSystemPath / XPLMRegisterFlightLoopCallback.
//   SpeakString            — XPLMSpeakString (the TTS announcements Go makes
//                           via utilities.SpeakString).
//
// The three C trampolines live file-local in xplane_hooks.cpp:
//
//   MenuTrampoline      — X-Plane echoes the menu refcon verbatim, so the
//                         C++ side keys a registry map by it (goplane keys by
//                         a leaked CString id — same lifetime story: entries
//                         live for the process). No panic-recover here:
//                         goplane's menu trampoline has none either.
//   CommandTrampoline   — same registry pattern for command refcons, wrapped
//                         in try/catch mirroring goplane's panic-recover
//                         (which logs "Error during commandCallback: %v" plus
//                         a stack trace; the C++ side logs one line without
//                         the stack — documented difference).
//   FlightLoopTrampoline — the refcon IS the FlightLoop*; no registry. Wrapped
//                         in try/catch mirroring goplane's panic-recover
//                         (which logs "Error during flightLoop: %v" plus %+v).

#include <functional>
#include <stdarg.h>
#include <string>

#include "commands.h"
#include "condition_eval.h"
#include "flight_loop.h"
#include "logger.h"
#include "plugin_manager.h"

namespace zoal {

// The production logger (Go: xplane.NewXplaneLogger → goplane's
// extra/logging). writeMessage formats "[%v] %v: %v\n" (plugin name, level
// name, message) and passes it to XPLMDebugString; the level name is
// UPPERCASE ("INFO", "DEBUG", ...). Debug* writes are gated on
// debug_enabled_ — the C++ stand-in for goplane's logging.MinLevel, flipped
// by the Enable Debug menu item through the plugin manager's debug-flip seam.
class XplaneLogger : public Logger {
public:
    explicit XplaneLogger(std::string plugin_name);

    // Go: logging.MinLevel = Debug_Level/Info_Level (menu.go's itemId == 1
    // branch). The plugin manager's debug-flip seam calls this.
    void set_debug(bool on) { debug_enabled_ = on; }
    bool debug_enabled() const { return debug_enabled_; }

    void Infof(const char* format, ...) override;
    void Info(const std::string& message) override;
    void Debugf(const char* format, ...) override;
    void Debug(const std::string& message) override;
    void Errorf(const char* format, ...) override;
    void Error(const std::string& message) override;
    void Warningf(const char* format, ...) override;
    void Warning(const std::string& message) override;

private:
    std::string plugin_name_;
    bool debug_enabled_ = false;  // Go: logging.MinLevel == Info_Level

    void write(const char* level_name, const std::string& message);
    static std::string vformat(const char* format, va_list ap);
};

// The real XPLM-backed seam structs. Each factory returns a fully wired
// struct; every member is set (these are the production implementations —
// the null-hook skipping in the seam consumers stays as-is for the tests).
DatarefAccessors MakeDatarefAccessors();
CommandHooks MakeCommandHooks();
MenuHooks MakeMenuHooks();
// The register_flight_loop hook binds the given FlightLoop to
// XPLMRegisterFlightLoopCallback; the other two hooks are XPLM calls.
LifecycleHooks MakeLifecycleHooks(FlightLoop& loop);

// Go: utilities.SpeakString — TTS announcement through X-Plane.
void SpeakString(const std::string& message);

}  // namespace zoal