// HID bridge to the Bravo panel — C++ counterpart of pkg/honeycomb/bravo.go.
//
// See src/hid_manager.h for the full mapping, the deliberate differences and
// the mirrored quirks. Every function below names its Go twin in a comment.

#include "hid_manager.h"

#include <chrono>
#include <thread>

#include "hidapi.h"

namespace zoal {

namespace {

// wchar_t* → std::string, for log messages. go-hid turns hid_error()'s
// wchar_t* into a Go string with C semantics (C.GoString); on macOS/Linux
// wchar_t is a UTF-32 code point, so a manual UTF-8 encoder mirrors Go's
// wcstostring.
std::string hid_error_string(const wchar_t* wcs) {
    if (wcs == nullptr) return std::string();  // Go: C.GoString(nil) == ""
    std::string out;
    for (const wchar_t* p = wcs; *p != L'\0'; ++p) {
        std::uint32_t cp = static_cast<std::uint32_t>(*p);
        // Windows: wchar_t is UTF-16, so join surrogate pairs.
        if (sizeof(wchar_t) == 2 && cp >= 0xD800u && cp < 0xDC00u && p[1] >= 0xDC00 && p[1] < 0xE000) {
            cp = 0x10000u + ((cp - 0xD800u) << 10) + (static_cast<std::uint32_t>(*++p) - 0xDC00u);
        }
        if (cp < 0x80u) {
            out += static_cast<char>(cp);
        } else if (cp < 0x800u) {
            out += static_cast<char>(0xC0u | (cp >> 6));
            out += static_cast<char>(0x80u | (cp & 0x3Fu));
        } else if (cp < 0x10000u) {
            out += static_cast<char>(0xE0u | (cp >> 12));
            out += static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu));
            out += static_cast<char>(0x80u | (cp & 0x3Fu));
        } else {
            out += static_cast<char>(0xF0u | (cp >> 18));
            out += static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu));
            out += static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu));
            out += static_cast<char>(0x80u | (cp & 0x3Fu));
        }
    }
    return out;
}

}  // namespace

void BuildBravoReport(std::uint8_t* report, const LedState& leds) {
    // Go, inline in UpdateLeds:
    //   buffer[0] = 0x0; buffer[1] = AUTO_PILOT_W; buffer[2] = LANDING_GEAR_W;
    //   buffer[3] = ANUNCIATOR_W1; buffer[4] = ANUNCIATOR_W2
    report[0] = 0x0;
    report[1] = leds.autopilot_w();
    report[2] = leds.landing_gear_w();
    report[3] = leds.annunciator_w1();
    report[4] = leds.annunciator_w2();
}

HidManager::HidManager(Logger& logger, LedState& leds,
                       std::function<void(const std::string&)> on_device_absent)
    : logger_(logger),
      leds_(leds),
      on_device_absent_(std::move(on_device_absent)),
      report_(bravo::ReportSize, 0) {
    // Go, NewBravoService's probe step:
    //   bravo, err := hid.OpenFirst(Vendor, Product)
    //   if err != nil || bravo == nil { Errorf("failed to open device: %v");
    //       SpeakString("Bravo device not found"); BRAVO_CONNECTED = false }
    //   else { bravo.Close() }
    // go-hid's OpenFirst is hid_open(vid, pid, nil); its error wraps
    // hid_error(nil) (the package-level Error()).
    hid_device* device = hid_open(bravo::Vendor, bravo::Product, nullptr);
    if (device == nullptr) {
        logger_.Errorf("failed to open device: %s",
                       hid_error_string(hid_error(nullptr)).c_str());
        if (on_device_absent_) on_device_absent_("Bravo device not found");
        bravo_connected_.store(false, std::memory_order_relaxed);
        return;
    }
    // go-hid's Close ignores hid_close's result and always returns nil, so
    // the Go probe's close is equally unchecked. Mirror: ignore the result.
    hid_close(device);
}

HidManager::~HidManager() {
    // Safety net (deliberate difference #5): a manager destroyed without
    // Exit() must not leak a hot-spinning thread. Exit() remains the full
    // Go-equivalent teardown.
    stop_.store(true, std::memory_order_relaxed);
    if (send_thread_.joinable()) send_thread_.join();
}

void HidManager::UpdateLeds() {
    // Go: go func() { ... }() — one goroutine per call. Calling this twice is
    // a bug in either language: Go would leak the first goroutine; here the
    // second assignment to a joinable std::thread calls std::terminate.
    send_thread_ = std::thread([this] { send_loop(); });
}

void HidManager::send_loop() {
    for (;;) {
        // Go: select { case <-b.ctx.Done(): ...; default: ... }
        if (stop_.load(std::memory_order_relaxed)) {
            // Go's text says "Context canceled, exiting goroutine" — kept
            // verbatim so both sides log identically during the transition.
            logger_.Infof("UpdateLeds: Context canceled, exiting goroutine");
            return;
        }
        // Go: if BRAVO_CONNECTED == false || PROFILE_LOADED == false { continue }
        // — hot spin (mirrored quirk; header note).
        if (!bravo_connected_.load(std::memory_order_relaxed) ||
            !profile_loaded_.load(std::memory_order_relaxed)) {
            continue;
        }
        // Go, under LED_STATE_CHANGED_LOCK:
        //   ledStateChanged := LED_STATE_CHANGED; LED_STATE_CHANGED = false
        const bool led_state_changed = leds_.consume_changed();
        if (!led_state_changed) continue;  // Go: if ledStateChanged { ... }

        // Go: Debugf("LED_STATE_CHANGED: %v", LED_STATE_CHANGED) — prints the
        // global *after* it was cleared, so it always logs "false" (quirk;
        // deliberate difference #6: log the consumed value instead). Go's %v on
        // a bool prints "true"/"false"; %s with a ternary keeps the line identical.
        logger_.Debugf("LED_STATE_CHANGED: %s", led_state_changed ? "true" : "false");
        // Go: b.DebugPrintLEDStates() — a LedState method since step 3.
        leds_.DebugPrintLEDStates(logger_);
        // Go: buffer[0..4] = ...
        BuildBravoReport(report_.data(), leds_);
        // Go: bravo, err := hid.OpenFirst(Vendor, Product) — fresh open per
        // iteration (mirrored quirk: no persistent handle).
        hid_device* device = hid_open(bravo::Vendor, bravo::Product, nullptr);
        if (device == nullptr) {
            // Go: Errorf("failed to open device: %v", err); continue — hot
            // spin on persistent failure (mirrored quirk).
            logger_.Errorf("failed to open device: %s",
                           hid_error_string(hid_error(nullptr)).c_str());
            continue;
        }
        // Go: x, err := bravo.SendFeatureReport(buffer); go-hid returns
        // (res, nil) when res != -1 and (-1, err) otherwise, where err wraps
        // hid_error(handle) (the device-scoped error).
        const int x = hid_send_feature_report(device, report_.data(), report_.size());
        if (x == -1) {
            logger_.Errorf("failed to write to device: %s",
                           hid_error_string(hid_error(device)).c_str());
            logger_.Infof("bytes written: %d", x);
        }
        // Go: Debugf("bytes written: %d", x) — logged on every iteration,
        // success or failure (mirrored quirk).
        logger_.Debugf("bytes written: %d", x);
        if (x != static_cast<int>(bravo::ReportSize)) {
            // Go, under the lock: LED_STATE_CHANGED = true — re-latch so the
            // next iteration retries.
            leds_.update_changed(true);
        }
        // go-hid's Close ignores hid_close's result (always returns nil), so
        // Go's "failed to close device" branch in Exit is dead code. Mirror:
        // ignore the result here too.
        hid_close(device);
        // Go: time.Sleep(100 * time.Millisecond) — commented "Simulated delay".
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

void HidManager::Exit() {
    // Go: if BRAVO_CONNECTED == false { return } — hid_exit is never called
    // in that case (mirrored quirk).
    if (!bravo_connected_.load(std::memory_order_relaxed)) return;
    // Go: b.cancelFunc() — cancels the context; the goroutine exits whenever
    // it next observes the cancellation (Exit does not wait). Here: stop +
    // join, so teardown is deterministic (deliberate difference #3).
    stop_.store(true, std::memory_order_relaxed);
    if (send_thread_.joinable()) send_thread_.join();

    // Go: zero buffer[0..4]. ([5..64] are zero from make([]byte, 65).)
    report_[0] = 0;
    report_[1] = 0;
    report_[2] = 0;
    report_[3] = 0;
    report_[4] = 0;

    hid_device* device = hid_open(bravo::Vendor, bravo::Product, nullptr);
    if (device == nullptr) {
        logger_.Errorf("failed to open device: %s",
                       hid_error_string(hid_error(nullptr)).c_str());
        // Go quirk (deliberate difference #4): Exit does *not* return on this
        // error, so it goes on to call bravo.SendFeatureReport on a nil
        // *Device → panic. Here: log, still run hid_exit, return gracefully.
        if (hid_exit() < 0) {
            logger_.Errorf("failed to exit hidapi: %s",
                           hid_error_string(hid_error(nullptr)).c_str());
        }
        return;
    }
    // Go: if x, err := bravo.SendFeatureReport(buffer); err != nil {
    //   Errorf("failed to write to device: %v", err);
    //   Infof("bytes written: %d", x) }
    // — note: no Debugf here (unlike the loop). Mirror.
    const int x = hid_send_feature_report(device, report_.data(), report_.size());
    if (x == -1) {
        logger_.Errorf("failed to write to device: %s",
                       hid_error_string(hid_error(device)).c_str());
        logger_.Infof("bytes written: %d", x);
    }
    // go-hid's Close always returns nil → Go's "failed to close device"
    // branch is dead code. Mirror: ignore the result.
    hid_close(device);
    // go-hid's Exit fails iff hid_exit() == -1; < 0 is a safe superset
    // (hidapi's own darwin code checks < 0).
    if (hid_exit() < 0) {
        logger_.Errorf("failed to exit hidapi: %s",
                       hid_error_string(hid_error(nullptr)).c_str());
    }
}

std::unique_ptr<HidManager> NewBravoService(
    Logger& logger, LedState& leds,
    std::function<void(const std::string&)> on_device_absent) {
    // Go: logger.Info("Bravo SVC: initializing") — logged once per process in
    // Go because NewBravoService memoizes into a package singleton; here the
    // caller owns the object (deliberate difference #1), so this logs once per
    // construction.
    logger.Info("Bravo SVC: initializing");
    // go-hid's Init fails iff hid_init() == -1; < 0 is a safe superset.
    if (hid_init() < 0) {
        logger.Errorf("failed to initialize hidapi: %s",
                      hid_error_string(hid_error(nullptr)).c_str());
        // Go returns a nil interface here (xplane.go would store nil and
        // plugin.go's Exit would panic on it). Mirror: return nullptr;
        // callers must null-check.
        return nullptr;
    }
    auto manager =
        std::make_unique<HidManager>(logger, leds, std::move(on_device_absent));
    // Go: bravoSvc.UpdateLeds() — start the send loop.
    manager->UpdateLeds();
    return manager;
}

}  // namespace zoal