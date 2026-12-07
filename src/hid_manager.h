#pragma once
//
// HID bridge to the Bravo hardware panel — C++ counterpart of
// pkg/honeycomb/bravo.go. Migration step 4 of docs/migration-cgo-bridge.md.
//
// Talks to the device through hidapi, vendored in third_party/hidapi.
//
// Mapping (bravo.go → here):
//
//   var Vendor / var Product        → bravo::Vendor / bravo::Product (constexpr)
//   var BRAVO_CONNECTED             → HidManager::bravo_connected_ (atomic;
//                                      Go's is a plain global read/written
//                                      across goroutines without sync)
//   var PROFILE_LOADED              → HidManager::profile_loaded_ (atomic;
//                                      the flight loop, step 9, sets it)
//   type bravoService struct        → class HidManager
//   (*bravoService).UpdateLeds      → HidManager::UpdateLeds (thread, not goroutine)
//   (*bravoService).Exit            → HidManager::Exit
//   NewBravoService(logger)         → zoal::NewBravoService (free function)
//
// Deliberate differences from the Go original (all documented at the point of
// use in hid_manager.cpp):
//
//   1. No package-level singleton. Go's NewBravoService memoizes into a
//      package global; here the caller owns the object (a unique_ptr in the
//      plugin manager, step 12). The "Bravo SVC has been initialized
//      already" log line therefore never appears, and "Bravo SVC:
//      initializing" appears once per construction instead of once per
//      process.
//   2. The flags are std::atomic<bool>. Go's BRAVO_CONNECTED /
//      PROFILE_LOADED are plain globals written by one goroutine and read by
//      another without synchronization (a data race the Go race detector
//      would flag under load).
//   3. Exit() joins the send thread before touching the device, so teardown
//      is deterministic; Go's Exit cancels the context and returns while the
//      goroutine may still be mid-iteration.
//   4. Exit() with the device absent logs and skips the send instead of
//      nil-dereferencing: Go's Exit calls bravo.SendFeatureReport on a nil
//      *Device when OpenFirst fails, which panics. (Rare: needs the startup
//      probe to have succeeded and the device to be unplugged by shutdown.)
//   5. The destructor stops and joins the send thread (safety net). Go has
//      no destructor; a goroutine leaks until process exit if Exit is never
//      called. Exit() remains the full Go-equivalent teardown.
//   6. The "LED_STATE_CHANGED: ..." debug line logs the *consumed* value
//      ("true" when the loop acts). Go logs the global *after* clearing it,
//      so that line always reads "false" — a quirk/bug in the original;
//      printing the consumed value is what the line was meant to show.
//
// Mirrored quirks (kept on purpose so both sides behave identically during
// the transition):
//
//   * The send loop hot-spins (no sleep) while disconnected, while no
//     profile is loaded, while no LED change is pending, and while opening
//     the device keeps failing — it only sleeps 100 ms after a send attempt.
//     Go burns a scheduler preemption point the same way; here it burns a
//     thread.
//   * The device is opened fresh for every changed iteration and closed
//     after the send (no persistent handle).
//   * Exit() early-returns when disconnected, so hid_exit() is never called
//     in that case — same as Go.
//   * Log texts match Go's fmt verbs by hand: Go's %v on a bool prints
//     "true"/"false", so the C++ side uses %s with a ternary to keep the
//     log lines identical. "UpdateLeds: Context canceled, exiting goroutine"
//     is kept verbatim even though the C++ side runs a thread.
//
// The "Bravo device not found" TTS announcement (Go: utilities.SpeakString,
// an XPLMSpeakString wrapper) is NOT called here: hid_manager.cpp stays
// free of XPLM so make test can build and run anywhere. The caller supplies
// it via the on_device_absent hook (step 12 wires it to XPLMSpeakString).

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "led_state.h"
#include "logger.h"

namespace zoal {

namespace bravo {
// Go: var Vendor uint16 = 0x294B / var Product uint16 = 0x1901 (bravo.go)
constexpr std::uint16_t Vendor = 0x294B;
constexpr std::uint16_t Product = 0x1901;
// Go: hidReportBuffer = make([]byte, 65); layout written inline in
// UpdateLeds: [0]=0x0 (report ID), [1]=AUTO_PILOT_W, [2]=LANDING_GEAR_W,
// [3]=ANUNCIATOR_W1, [4]=ANUNCIATOR_W2, [5..64]=0 forever.
constexpr std::size_t ReportSize = 65;
}  // namespace bravo

// Fills report[0..4] from the LED registers — the five assignments Go does
// inline in UpdateLeds. Extracted as a free function so the byte layout is
// unit-tested without hardware. Writes only [0..4]; the rest of the buffer
// keeps whatever the caller initialized it to (Go: zero, forever).
void BuildBravoReport(std::uint8_t* report, const LedState& leds);

class HidManager {
public:
    // Probes for the device (Go's NewBravoService probe step) and sets
    // bravo_connected() accordingly. on_device_absent, when set, is called
    // once with "Bravo device not found" if the probe fails — the stand-in
    // for Go's utilities.SpeakString (see header note).
    HidManager(Logger& logger, LedState& leds,
               std::function<void(const std::string&)> on_device_absent = nullptr);
    // Safety net (difference #5): stops and joins the send thread. Call Exit()
    // for the full Go-equivalent teardown (zero report, hid_exit).
    ~HidManager();

    HidManager(const HidManager&) = delete;
    HidManager& operator=(const HidManager&) = delete;

    // Go: (*bravoService).UpdateLeds — spawns the send loop. Call once; a
    // second call would assign to a joinable std::thread (terminate), just as
    // Go would leak the first goroutine.
    void UpdateLeds();
    // Go: (*bravoService).Exit — stop+join the loop, send the all-zero
    // report, hid_exit.
    void Exit();

    // Go globals BRAVO_CONNECTED / PROFILE_LOADED (difference #2: atomic).
    bool bravo_connected() const { return bravo_connected_.load(std::memory_order_relaxed); }
    void set_profile_loaded(bool v) { profile_loaded_.store(v, std::memory_order_relaxed); }
    bool profile_loaded() const { return profile_loaded_.load(std::memory_order_relaxed); }

private:
    void send_loop();  // the body of the Go goroutine in UpdateLeds

    Logger& logger_;
    LedState& leds_;
    std::function<void(const std::string&)> on_device_absent_;
    std::vector<std::uint8_t> report_;
    std::atomic<bool> bravo_connected_{true};  // Go: var BRAVO_CONNECTED = true
    std::atomic<bool> profile_loaded_{false};  // Go: var PROFILE_LOADED = false
    std::atomic<bool> stop_{false};            // Go: context cancellation
    std::thread send_thread_;
};

// Go: NewBravoService(logger) — hid.Init → construct (probe) → UpdateLeds.
// Returns nullptr when hid_init fails (Go returns a nil interface there;
// callers must null-check, same as Go's nil-deref-on-Exit quirk).
std::unique_ptr<HidManager> NewBravoService(
    Logger& logger, LedState& leds,
    std::function<void(const std::string&)> on_device_absent = nullptr);

}  // namespace zoal