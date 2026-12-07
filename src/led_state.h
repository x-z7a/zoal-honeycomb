#pragma once
//
// LED bitmask state — C++ counterpart of pkg/honeycomb/leds.go.
//
// Migration step 3 of docs/migration-cgo-bridge.md. The Go file keeps a set
// of package-global bytes (ANUNCIATOR_W2, ANUNCIATOR_W1, LANDING_GEAR_W,
// AUTO_PILOT_W) plus a sticky "something changed" flag; every LED is an
// On*/Off* function pair that ORs / AND-Ns a bit and latches the flag when
// the byte actually toggled.
//
// zoal::LedState is the same state as one object. Method and constant names
// mirror the Go file 1:1.
//
// One deliberate improvement over the Go original: the Go On*/Off* functions
// mutate the globals *without* holding LED_STATE_CHANGED_LOCK (only the
// changed flag is locked — a data race the Go race detector would flag).
// The C++ version holds the mutex for every mutation, so it is race-free;
// observable behaviour for well-behaved callers is identical.

#include <cstdint>
#include <mutex>
#include <string>

#include "logger.h"

namespace zoal {

// Bit constants — mirror pkg/honeycomb/leds.go 1:1 (same names, same
// values). Go's `byte` is uint8_t here. The names repeat the LED_ prefix
// inside namespace led; that redundancy is the price of staying diffable
// against the Go file.
namespace led {
// ANUNCIATOR_W2 register
constexpr std::uint8_t LED_FUEL_PUMP = 1;
constexpr std::uint8_t LED_PARKING_BRAKE = 2;
constexpr std::uint8_t LED_LOW_VOLTS = 4;
constexpr std::uint8_t LED_DOOR = 8;

// ANUNCIATOR_W1 register
constexpr std::uint8_t LED_LOW_OIL_PRESS = 1;
constexpr std::uint8_t LED_LOW_FUEL_PRESS = 2;
constexpr std::uint8_t LED_ANTI_ICE = 4;
constexpr std::uint8_t LED_STARTER = 8;
constexpr std::uint8_t LED_APU = 16;
constexpr std::uint8_t LED_MASTER_CAUTION = 32;
constexpr std::uint8_t LED_VACUUM = 64;
constexpr std::uint8_t LED_LOW_HYD_PRESS = 128;

// LANDING_GEAR_W register
constexpr std::uint8_t LED_LEFT_GEAR_GREEN = 1;
constexpr std::uint8_t LED_LEFT_GEAR_RED = 2;
constexpr std::uint8_t LED_NOSE_GEAR_GREEN = 4;
constexpr std::uint8_t LED_NOSE_GEAR_RED = 8;
constexpr std::uint8_t LED_RIGHT_GEAR_GREEN = 16;
constexpr std::uint8_t LED_RIGHT_GEAR_RED = 32;
constexpr std::uint8_t LED_MASTER_WARNING = 64;
constexpr std::uint8_t LED_ENGINE_FIRE = 128;

// AUTO_PILOT_W register
constexpr std::uint8_t LED_HEADING = 1;
constexpr std::uint8_t LED_NAV = 2;
constexpr std::uint8_t LED_APR = 4;
constexpr std::uint8_t LED_REV = 8;
constexpr std::uint8_t LED_ALT = 16;
constexpr std::uint8_t LED_VS = 32;
constexpr std::uint8_t LED_IAS = 64;
constexpr std::uint8_t LED_AP = 128;
}  // namespace led

class LedState {
public:
    LedState() = default;
    // Holds a mutex: not copyable or movable (the Go globals are a single
    // implicit instance).
    LedState(const LedState&) = delete;
    LedState& operator=(const LedState&) = delete;

    // --- register reads (for the HID report builder, step 4) -------------
    std::uint8_t annunciator_w2() const;
    std::uint8_t annunciator_w1() const;
    std::uint8_t landing_gear_w() const;
    std::uint8_t autopilot_w() const;

    // --- changed flag -------------------------------------------------
    // update_changed mirrors Go's UpdateLEDStateChanged: sticky OR.
    void update_changed(bool val);
    // consume_changed reads the flag and clears it — exactly what bravo.go's
    // UpdateLeds loop does with LED_STATE_CHANGED.
    bool consume_changed();

    // --- ANUNCIATOR_W2 LEDs (mirror the Go On*/Off* pairs 1:1) ----------
    void OnLEDFuelPump();
    void OffLEDFuelPump();
    void OnLEDParkingBrake();
    void OffLEDParkingBrake();
    void OnLEDLowVolts();
    void OffLEDLowVolts();
    void OnLEDDoor();
    void OffLEDDoor();

    // --- ANUNCIATOR_W1 LEDs ------------------------------------------
    void OnLEDLowOilPress();
    void OffLEDLowOilPress();
    void OnLEDLowFuelPress();
    void OffLEDLowFuelPress();
    void OnLEDAntiIce();
    void OffLEDAntiIce();
    void OnLEDStarter();
    void OffLEDStarter();
    void OnLEDApu();
    void OffLEDApu();
    void OnLEDMasterCaution();
    void OffLEDMasterCaution();
    void OnLEDVacuum();
    void OffLEDVacuum();
    void OnLEDLowHydPress();
    void OffLEDLowHydPress();

    // --- LANDING_GEAR_W LEDs -----------------------------------------
    void OnLEDLeftGearGreen();
    void OffLEDLeftGearGreen();
    void OnLEDLeftGearRed();
    void OffLEDLeftGearRed();
    void OnLEDNoseGearGreen();
    void OffLEDNoseGearGreen();
    void OnLEDNoseGearRed();
    void OffLEDNoseGearRed();
    void OnLEDRightGearGreen();
    void OffLEDRightGearGreen();
    void OnLEDRightGearRed();
    void OffLEDRightGearRed();
    void OnLEDMasterWarning();
    void OffLEDMasterWarning();
    void OnLEDEngineFire();
    void OffLEDEngineFire();

    // --- AUTO_PILOT_W LEDs --------------------------------------------
    void OnLEDHeading();
    void OffLEDHeading();
    void OnLEDNav();
    void OffLEDNav();
    void OnLEDAPR();
    void OffLEDAPR();
    void OnLEDREV();
    void OffLEDREV();
    void OnLEDAlt();
    void OffLEDAlt();
    void OnLEDVS();
    void OffLEDVS();
    void OnLEDIAS();
    void OffLEDIAS();
    void OnLEDAP();
    void OffLEDAP();

    // --- composites (mirror Go's OnLedGearGreen/OnLedGearRed) -----------
    void OnLedGearGreen();
    void OnLedGearRed();

    // Go's AllOff(): zero every register and latch the changed flag.
    void AllOff();

    // Go's (*bravoService).DebugPrintLEDStates: build the multi-line report
    // and hand it to the logger in one Debug() call.
    void DebugPrintLEDStates(Logger& logger) const;

private:
    // set_bit/clear_bit mirror Go's setBit/clearBit helpers, plus the
    // before/after latch that every Go mutator does by hand.
    void set_bit(std::uint8_t& reg, std::uint8_t bit);
    void clear_bit(std::uint8_t& reg, std::uint8_t bit);

    std::uint8_t annunciator_w2_ = 0;
    std::uint8_t annunciator_w1_ = 0;
    std::uint8_t landing_gear_w_ = 0;
    std::uint8_t autopilot_w_ = 0;
    bool changed_ = false;
    mutable std::mutex mu_;
};

}  // namespace zoal