// Unit tests for src/hid_manager.h — the C++ twin of pkg/honeycomb/bravo.go.
//
// Hardware-free by design: the device paths are exercised through whatever
// the host actually has. Without a Bravo attached (the common case) the
// probe-failure branch runs; with one attached the success branch runs. Both
// pass. Built and run by `make test`.
//
// The behaviours under test are the ones the Go side guarantees:
//
//   * BuildBravoReport writes exactly [0..4] (0x0, AUTO_PILOT_W,
//     LANDING_GEAR_W, ANUNCIATOR_W1, ANUNCIATOR_W2) and nothing else
//   * the factory logs "Bravo SVC: initializing", probes the device, and
//     announces absence through the hook with Go's exact text
//   * the send loop is alive once UpdateLeds has run (it acts on a latched
//     change: sends with hardware, logs open failures without)
//   * teardown (Exit and/or the destructor) never hangs or crashes

#include "hid_manager.h"
#include "test_logger.h"

#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

namespace {

using zoal_test::CapturingLogger;

bool contains(const std::vector<std::string>& messages, const std::string& needle) {
    for (const std::string& m : messages)
        if (m.find(needle) != std::string::npos) return true;
    return false;
}

void test_build_bravo_report_layout() {
    zoal::LedState leds;
    leds.OnLEDHeading();        // AUTO_PILOT_W bit 1
    leds.OnLEDNav();            // AUTO_PILOT_W bit 2 → 3
    leds.OnLEDLeftGearGreen();  // LANDING_GEAR_W bit 1
    leds.OnLEDNoseGearRed();    // LANDING_GEAR_W bit 8 → 9
    leds.OnLEDFuelPump();       // ANUNCIATOR_W2 bit 1
    leds.OnLEDApu();            // ANUNCIATOR_W1 bit 16

    std::vector<std::uint8_t> report(zoal::bravo::ReportSize, 0xAA);
    zoal::BuildBravoReport(report.data(), leds);
    assert(report[0] == 0x0);
    assert(report[1] == 3);   // heading | nav
    assert(report[2] == 9);   // left gear green | nose gear red
    assert(report[3] == 16);  // apu
    assert(report[4] == 1);   // fuel pump
    // Go writes only [0..4]; [5..64] stay as the caller initialized them.
    for (std::size_t i = 5; i < report.size(); ++i) assert(report[i] == 0xAA);
}

void test_factory_probe_paths() {
    zoal::LedState leds;
    CapturingLogger logger;
    std::vector<std::string> absent;
    auto manager = zoal::NewBravoService(
        logger, leds, [&](const std::string& msg) { absent.push_back(msg); });
    assert(manager != nullptr);  // hid_init succeeds on any host with a HID stack
    assert(contains(logger.snapshot(), "Bravo SVC: initializing"));

    if (manager->bravo_connected()) {
        // Real hardware attached: the probe succeeded, nothing announced.
        assert(absent.empty());
    } else {
        // No Bravo (the common case): the hook stands in for Go's
        // utilities.SpeakString("Bravo device not found"), called exactly once
        // with Go's exact text; Go also logged the open failure.
        assert(absent.size() == 1);
        assert(absent[0] == "Bravo device not found");
        assert(contains(logger.snapshot(), "failed to open device"));
    }

    // Teardown must not hang or crash in either state. Exit() joins the send
    // thread when connected; when disconnected it early-returns (mirrored
    // quirk) and the destructor's safety net joins.
    manager->Exit();
}  // destructor: stop + join

void test_send_loop_alive() {
    // The loop only acts on a latched change while connected and a profile is
    // loaded. Latch one change and give it a moment: with hardware it sends
    // (Debugf "bytes written"); without, it hot-spins on open failures
    // (Errorf). Either way the loop is provably running.
    zoal::LedState leds;
    CapturingLogger logger;
    auto manager = zoal::NewBravoService(logger, leds);
    manager->set_profile_loaded(true);
    leds.update_changed(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    // The send loop appends from its own thread; snapshot under the lock.
    const auto msgs = logger.snapshot();
    assert(!msgs.empty());
    if (manager->bravo_connected()) {
        assert(contains(msgs, "bytes written"));
    } else {
        assert(contains(msgs, "failed to open device"));
    }
    manager->Exit();
}

void test_destructor_without_exit() {
    // Safety net (deliberate difference #5): a manager destroyed without Exit()
    // must not leak a hot-spinning thread. If the thread weren't stopped, the
    // destructor would hang here (test timeout = failure). Go leaks the
    // goroutine until process exit instead.
    zoal::LedState leds;
    CapturingLogger logger;
    auto manager = zoal::NewBravoService(logger, leds);
    (void)manager;
}  // destructor: stop + join

}  // namespace

int main() {
    test_build_bravo_report_layout();
    test_factory_probe_paths();
    test_send_loop_alive();
    test_destructor_without_exit();
    std::printf("hid_manager_test: OK\n");
    return 0;
}