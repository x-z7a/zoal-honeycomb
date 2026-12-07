// Unit tests for src/led_state.h — the C++ twin of pkg/honeycomb/leds.go.
//
// Plain asserts, no framework; built and run by the makefile's test
// target. The behaviours under test are the ones the Go side guarantees:
//
//   * toggling a bit that is already in that state does not re-latch the
//     changed flag (every Go mutator does before != after)
//   * the changed flag is sticky until consumed (UpdateLEDStateChanged ORs)
//   * consume reads and clears the flag (bravo.go's UpdateLeds loop)
//   * AllOff zeroes every register and latches the flag
//   * DebugPrintLEDStates emits the exact report text, in one Debug() call

#include "led_state.h"
#include "test_logger.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

namespace {

using zoal::LedState;
using zoal_test::CapturingLogger;

// One row per LED bit: the register accessor, the bit, and the On/Off pair.
// Covers all 28 bits (56 mutators) without 56 hand-written test bodies.
struct BitCase {
    std::uint8_t (LedState::*reg)() const;
    std::uint8_t bit;
    void (LedState::*on)();
    void (LedState::*off)();
};

void test_every_bit_round_trips() {
    const BitCase cases[] = {
        // ANUNCIATOR_W2
        {&LedState::annunciator_w2, zoal::led::LED_FUEL_PUMP, &LedState::OnLEDFuelPump, &LedState::OffLEDFuelPump},
        {&LedState::annunciator_w2, zoal::led::LED_PARKING_BRAKE, &LedState::OnLEDParkingBrake, &LedState::OffLEDParkingBrake},
        {&LedState::annunciator_w2, zoal::led::LED_LOW_VOLTS, &LedState::OnLEDLowVolts, &LedState::OffLEDLowVolts},
        {&LedState::annunciator_w2, zoal::led::LED_DOOR, &LedState::OnLEDDoor, &LedState::OffLEDDoor},
        // ANUNCIATOR_W1
        {&LedState::annunciator_w1, zoal::led::LED_LOW_OIL_PRESS, &LedState::OnLEDLowOilPress, &LedState::OffLEDLowOilPress},
        {&LedState::annunciator_w1, zoal::led::LED_LOW_FUEL_PRESS, &LedState::OnLEDLowFuelPress, &LedState::OffLEDLowFuelPress},
        {&LedState::annunciator_w1, zoal::led::LED_ANTI_ICE, &LedState::OnLEDAntiIce, &LedState::OffLEDAntiIce},
        {&LedState::annunciator_w1, zoal::led::LED_STARTER, &LedState::OnLEDStarter, &LedState::OffLEDStarter},
        {&LedState::annunciator_w1, zoal::led::LED_APU, &LedState::OnLEDApu, &LedState::OffLEDApu},
        {&LedState::annunciator_w1, zoal::led::LED_MASTER_CAUTION, &LedState::OnLEDMasterCaution, &LedState::OffLEDMasterCaution},
        {&LedState::annunciator_w1, zoal::led::LED_VACUUM, &LedState::OnLEDVacuum, &LedState::OffLEDVacuum},
        {&LedState::annunciator_w1, zoal::led::LED_LOW_HYD_PRESS, &LedState::OnLEDLowHydPress, &LedState::OffLEDLowHydPress},
        // LANDING_GEAR_W
        {&LedState::landing_gear_w, zoal::led::LED_LEFT_GEAR_GREEN, &LedState::OnLEDLeftGearGreen, &LedState::OffLEDLeftGearGreen},
        {&LedState::landing_gear_w, zoal::led::LED_LEFT_GEAR_RED, &LedState::OnLEDLeftGearRed, &LedState::OffLEDLeftGearRed},
        {&LedState::landing_gear_w, zoal::led::LED_NOSE_GEAR_GREEN, &LedState::OnLEDNoseGearGreen, &LedState::OffLEDNoseGearGreen},
        {&LedState::landing_gear_w, zoal::led::LED_NOSE_GEAR_RED, &LedState::OnLEDNoseGearRed, &LedState::OffLEDNoseGearRed},
        {&LedState::landing_gear_w, zoal::led::LED_RIGHT_GEAR_GREEN, &LedState::OnLEDRightGearGreen, &LedState::OffLEDRightGearGreen},
        {&LedState::landing_gear_w, zoal::led::LED_RIGHT_GEAR_RED, &LedState::OnLEDRightGearRed, &LedState::OffLEDRightGearRed},
        {&LedState::landing_gear_w, zoal::led::LED_MASTER_WARNING, &LedState::OnLEDMasterWarning, &LedState::OffLEDMasterWarning},
        {&LedState::landing_gear_w, zoal::led::LED_ENGINE_FIRE, &LedState::OnLEDEngineFire, &LedState::OffLEDEngineFire},
        // AUTO_PILOT_W
        {&LedState::autopilot_w, zoal::led::LED_HEADING, &LedState::OnLEDHeading, &LedState::OffLEDHeading},
        {&LedState::autopilot_w, zoal::led::LED_NAV, &LedState::OnLEDNav, &LedState::OffLEDNav},
        {&LedState::autopilot_w, zoal::led::LED_APR, &LedState::OnLEDAPR, &LedState::OffLEDAPR},
        {&LedState::autopilot_w, zoal::led::LED_REV, &LedState::OnLEDREV, &LedState::OffLEDREV},
        {&LedState::autopilot_w, zoal::led::LED_ALT, &LedState::OnLEDAlt, &LedState::OffLEDAlt},
        {&LedState::autopilot_w, zoal::led::LED_VS, &LedState::OnLEDVS, &LedState::OffLEDVS},
        {&LedState::autopilot_w, zoal::led::LED_IAS, &LedState::OnLEDIAS, &LedState::OffLEDIAS},
        {&LedState::autopilot_w, zoal::led::LED_AP, &LedState::OnLEDAP, &LedState::OffLEDAP},
    };

    for (const BitCase& c : cases) {
        LedState s;
        assert(!s.consume_changed());

        (s.*(c.on))();
        assert((s.*(c.reg))() == c.bit);
        assert(s.consume_changed());     // first toggle latched the flag
        assert(!s.consume_changed());   // ...and consume cleared it

        (s.*(c.on))();                  // idempotent set: no new latch
        assert(!s.consume_changed());
        assert((s.*(c.reg))() == c.bit);

        (s.*(c.off))();
        assert((s.*(c.reg))() == 0);
        assert(s.consume_changed());

        (s.*(c.off))();                 // idempotent clear: no new latch
        assert(!s.consume_changed());
    }
}

void test_gear_composites() {
    LedState s;
    s.OnLedGearGreen();
    assert(s.landing_gear_w() ==
           (zoal::led::LED_LEFT_GEAR_GREEN | zoal::led::LED_NOSE_GEAR_GREEN |
            zoal::led::LED_RIGHT_GEAR_GREEN));
    s.OnLedGearRed();
    assert(s.landing_gear_w() ==
           (zoal::led::LED_LEFT_GEAR_RED | zoal::led::LED_NOSE_GEAR_RED |
            zoal::led::LED_RIGHT_GEAR_RED));
}

void test_all_off() {
    LedState s;
    s.OnLEDFuelPump();
    s.OnLEDLowOilPress();
    s.OnLEDLeftGearRed();
    s.OnLEDHeading();
    s.AllOff();
    assert(s.annunciator_w2() == 0);
    assert(s.annunciator_w1() == 0);
    assert(s.landing_gear_w() == 0);
    assert(s.autopilot_w() == 0);
    assert(s.consume_changed());
    assert(!s.consume_changed());
}

void test_update_changed_is_sticky() {
    LedState s;
    s.update_changed(true);
    s.update_changed(false);  // OR: stays latched
    assert(s.consume_changed());
    assert(!s.consume_changed());
    s.update_changed(false);  // no-op
    assert(!s.consume_changed());
}

void test_debug_print() {
    {
        LedState s;
        CapturingLogger logger;
        s.DebugPrintLEDStates(logger);
        const auto msgs = logger.snapshot();
        assert(msgs.size() == 1);
        assert(msgs[0] ==
               "\nANUNCIATOR_W2 LEDs:\n"
               "ANUNCIATOR_W1 LEDs:\n"
               "LANDING_GEAR_W LEDs:\n"
               "AUTO_PILOT_W LEDs:\n");
    }
    {
        LedState s;
        s.OnLEDFuelPump();
        s.OnLEDParkingBrake();
        s.OnLEDMasterWarning();
        s.OnLEDEngineFire();
        s.OnLEDAP();
        CapturingLogger logger;
        s.DebugPrintLEDStates(logger);
        const auto msgs = logger.snapshot();
        assert(msgs.size() == 1);
        assert(msgs[0] ==
               "\nANUNCIATOR_W2 LEDs:\n"
               "- Fuel Pump is ON\n"
               "- Parking Brake is ON\n"
               "ANUNCIATOR_W1 LEDs:\n"
               "LANDING_GEAR_W LEDs:\n"
               "- Master Warning is ON\n"
               "- Engine Fire is ON\n"
               "AUTO_PILOT_W LEDs:\n"
               "- Autopilot is ON\n");
    }
}

void test_concurrent_mutations() {
    LedState s;
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&s, t] {
            for (int i = 0; i < 1000; ++i) {
                switch ((t + i) % 4) {
                    case 0: s.OnLEDFuelPump(); break;
                    case 1: s.OffLEDFuelPump(); break;
                    case 2: s.OnLEDHeading(); break;
                    default: s.OffLEDHeading(); break;
                }
                (void)s.consume_changed();
            }
        });
    }
    for (std::thread& th : threads) th.join();
    s.AllOff();
    assert(s.annunciator_w2() == 0);
    assert(s.autopilot_w() == 0);
    (void)s.consume_changed();  // must not crash or deadlock
}

}  // namespace

int main() {
    test_every_bit_round_trips();
    test_gear_composites();
    test_all_off();
    test_update_changed_is_sticky();
    test_debug_print();
    test_concurrent_mutations();
    std::printf("led_state_test: OK\n");
    return 0;
}