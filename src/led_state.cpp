// LED bitmask state — C++ counterpart of pkg/honeycomb/leds.go.
//
// See src/led_state.h for the mapping notes. Every On*/Off* method below is
// the C++ twin of the Go function of the same name: same register, same bit,
// same "latch the changed flag only when the byte actually toggled" rule.

#include "led_state.h"

namespace zoal {

// Go: func setBit(val, bit byte) byte { return val | bit }
// Go: func clearBit(val, bit byte) byte { return val &^ bit }
//
// The Go helpers are pure; the Go On*/Off* functions then do the before/after
// latch by hand, *without* holding the lock (see the header note). Here the
// lock is taken once per mutation, so the latch and the register write are
// atomic together.
void LedState::set_bit(std::uint8_t& reg, std::uint8_t bit) {
    std::lock_guard<std::mutex> lock(mu_);
    const std::uint8_t before = reg;
    reg = static_cast<std::uint8_t>(reg | bit);
    changed_ = changed_ || (before != reg);
}

void LedState::clear_bit(std::uint8_t& reg, std::uint8_t bit) {
    std::lock_guard<std::mutex> lock(mu_);
    const std::uint8_t before = reg;
    reg = static_cast<std::uint8_t>(reg & ~static_cast<int>(bit));
    changed_ = changed_ || (before != reg);
}

// Go: func UpdateLEDStateChanged(val bool) — sticky OR under the lock.
void LedState::update_changed(bool val) {
    std::lock_guard<std::mutex> lock(mu_);
    changed_ = changed_ || val;
}

// Go: bravo.go's UpdateLeds reads LED_STATE_CHANGED and resets it to false,
// under the lock.
bool LedState::consume_changed() {
    std::lock_guard<std::mutex> lock(mu_);
    const bool val = changed_;
    changed_ = false;
    return val;
}

std::uint8_t LedState::annunciator_w2() const {
    std::lock_guard<std::mutex> lock(mu_);
    return annunciator_w2_;
}

std::uint8_t LedState::annunciator_w1() const {
    std::lock_guard<std::mutex> lock(mu_);
    return annunciator_w1_;
}

std::uint8_t LedState::landing_gear_w() const {
    std::lock_guard<std::mutex> lock(mu_);
    return landing_gear_w_;
}

std::uint8_t LedState::autopilot_w() const {
    std::lock_guard<std::mutex> lock(mu_);
    return autopilot_w_;
}

// ------------------------------------------------------- ANUNCIATOR_W2 LEDs
void LedState::OnLEDFuelPump() { set_bit(annunciator_w2_, led::LED_FUEL_PUMP); }
void LedState::OffLEDFuelPump() { clear_bit(annunciator_w2_, led::LED_FUEL_PUMP); }
void LedState::OnLEDParkingBrake() { set_bit(annunciator_w2_, led::LED_PARKING_BRAKE); }
void LedState::OffLEDParkingBrake() { clear_bit(annunciator_w2_, led::LED_PARKING_BRAKE); }
void LedState::OnLEDLowVolts() { set_bit(annunciator_w2_, led::LED_LOW_VOLTS); }
void LedState::OffLEDLowVolts() { clear_bit(annunciator_w2_, led::LED_LOW_VOLTS); }
void LedState::OnLEDDoor() { set_bit(annunciator_w2_, led::LED_DOOR); }
void LedState::OffLEDDoor() { clear_bit(annunciator_w2_, led::LED_DOOR); }

// ------------------------------------------------------- ANUNCIATOR_W1 LEDs
void LedState::OnLEDLowOilPress() { set_bit(annunciator_w1_, led::LED_LOW_OIL_PRESS); }
void LedState::OffLEDLowOilPress() { clear_bit(annunciator_w1_, led::LED_LOW_OIL_PRESS); }
void LedState::OnLEDLowFuelPress() { set_bit(annunciator_w1_, led::LED_LOW_FUEL_PRESS); }
void LedState::OffLEDLowFuelPress() { clear_bit(annunciator_w1_, led::LED_LOW_FUEL_PRESS); }
void LedState::OnLEDAntiIce() { set_bit(annunciator_w1_, led::LED_ANTI_ICE); }
void LedState::OffLEDAntiIce() { clear_bit(annunciator_w1_, led::LED_ANTI_ICE); }
void LedState::OnLEDStarter() { set_bit(annunciator_w1_, led::LED_STARTER); }
void LedState::OffLEDStarter() { clear_bit(annunciator_w1_, led::LED_STARTER); }
void LedState::OnLEDApu() { set_bit(annunciator_w1_, led::LED_APU); }
void LedState::OffLEDApu() { clear_bit(annunciator_w1_, led::LED_APU); }
void LedState::OnLEDMasterCaution() { set_bit(annunciator_w1_, led::LED_MASTER_CAUTION); }
void LedState::OffLEDMasterCaution() { clear_bit(annunciator_w1_, led::LED_MASTER_CAUTION); }
void LedState::OnLEDVacuum() { set_bit(annunciator_w1_, led::LED_VACUUM); }
void LedState::OffLEDVacuum() { clear_bit(annunciator_w1_, led::LED_VACUUM); }
void LedState::OnLEDLowHydPress() { set_bit(annunciator_w1_, led::LED_LOW_HYD_PRESS); }
void LedState::OffLEDLowHydPress() { clear_bit(annunciator_w1_, led::LED_LOW_HYD_PRESS); }

// -------------------------------------------------------- LANDING_GEAR_W LEDs
void LedState::OnLEDLeftGearGreen() { set_bit(landing_gear_w_, led::LED_LEFT_GEAR_GREEN); }
void LedState::OffLEDLeftGearGreen() { clear_bit(landing_gear_w_, led::LED_LEFT_GEAR_GREEN); }
void LedState::OnLEDLeftGearRed() { set_bit(landing_gear_w_, led::LED_LEFT_GEAR_RED); }
void LedState::OffLEDLeftGearRed() { clear_bit(landing_gear_w_, led::LED_LEFT_GEAR_RED); }
void LedState::OnLEDNoseGearGreen() { set_bit(landing_gear_w_, led::LED_NOSE_GEAR_GREEN); }
void LedState::OffLEDNoseGearGreen() { clear_bit(landing_gear_w_, led::LED_NOSE_GEAR_GREEN); }
void LedState::OnLEDNoseGearRed() { set_bit(landing_gear_w_, led::LED_NOSE_GEAR_RED); }
void LedState::OffLEDNoseGearRed() { clear_bit(landing_gear_w_, led::LED_NOSE_GEAR_RED); }
void LedState::OnLEDRightGearGreen() { set_bit(landing_gear_w_, led::LED_RIGHT_GEAR_GREEN); }
void LedState::OffLEDRightGearGreen() { clear_bit(landing_gear_w_, led::LED_RIGHT_GEAR_GREEN); }
void LedState::OnLEDRightGearRed() { set_bit(landing_gear_w_, led::LED_RIGHT_GEAR_RED); }
void LedState::OffLEDRightGearRed() { clear_bit(landing_gear_w_, led::LED_RIGHT_GEAR_RED); }
void LedState::OnLEDMasterWarning() { set_bit(landing_gear_w_, led::LED_MASTER_WARNING); }
void LedState::OffLEDMasterWarning() { clear_bit(landing_gear_w_, led::LED_MASTER_WARNING); }
void LedState::OnLEDEngineFire() { set_bit(landing_gear_w_, led::LED_ENGINE_FIRE); }
void LedState::OffLEDEngineFire() { clear_bit(landing_gear_w_, led::LED_ENGINE_FIRE); }

// ---------------------------------------------------------- AUTO_PILOT_W LEDs
void LedState::OnLEDHeading() { set_bit(autopilot_w_, led::LED_HEADING); }
void LedState::OffLEDHeading() { clear_bit(autopilot_w_, led::LED_HEADING); }
void LedState::OnLEDNav() { set_bit(autopilot_w_, led::LED_NAV); }
void LedState::OffLEDNav() { clear_bit(autopilot_w_, led::LED_NAV); }
void LedState::OnLEDAPR() { set_bit(autopilot_w_, led::LED_APR); }
void LedState::OffLEDAPR() { clear_bit(autopilot_w_, led::LED_APR); }
void LedState::OnLEDREV() { set_bit(autopilot_w_, led::LED_REV); }
void LedState::OffLEDREV() { clear_bit(autopilot_w_, led::LED_REV); }
void LedState::OnLEDAlt() { set_bit(autopilot_w_, led::LED_ALT); }
void LedState::OffLEDAlt() { clear_bit(autopilot_w_, led::LED_ALT); }
void LedState::OnLEDVS() { set_bit(autopilot_w_, led::LED_VS); }
void LedState::OffLEDVS() { clear_bit(autopilot_w_, led::LED_VS); }
void LedState::OnLEDIAS() { set_bit(autopilot_w_, led::LED_IAS); }
void LedState::OffLEDIAS() { clear_bit(autopilot_w_, led::LED_IAS); }
void LedState::OnLEDAP() { set_bit(autopilot_w_, led::LED_AP); }
void LedState::OffLEDAP() { clear_bit(autopilot_w_, led::LED_AP); }

// --------------------------------------------------------------- composites
// Go: OnLedGearGreen / OnLedGearRed — same call order as the Go versions.
void LedState::OnLedGearGreen() {
    OnLEDLeftGearGreen();
    OffLEDLeftGearRed();
    OnLEDNoseGearGreen();
    OffLEDNoseGearRed();
    OnLEDRightGearGreen();
    OffLEDRightGearRed();
}

void LedState::OnLedGearRed() {
    OnLEDLeftGearRed();
    OffLEDLeftGearGreen();
    OnLEDNoseGearRed();
    OffLEDNoseGearGreen();
    OnLEDRightGearRed();
    OffLEDRightGearGreen();
}

// Go: AllOff() — zero every register and latch the changed flag, under the
// lock (the Go version locks here; unlike its On*/Off* functions).
void LedState::AllOff() {
    std::lock_guard<std::mutex> lock(mu_);
    annunciator_w2_ = 0;
    annunciator_w1_ = 0;
    landing_gear_w_ = 0;
    autopilot_w_ = 0;
    changed_ = true;
}

// Go: (*bravoService).DebugPrintLEDStates — same report text, one Debug()
// call. The Go version reads the globals unlocked; this one takes a consistent
// snapshot under the lock.
void LedState::DebugPrintLEDStates(Logger& logger) const {
    std::lock_guard<std::mutex> lock(mu_);
    std::string sb;

    sb += "\nANUNCIATOR_W2 LEDs:\n";
    if (annunciator_w2_ & led::LED_FUEL_PUMP) sb += "- Fuel Pump is ON\n";
    if (annunciator_w2_ & led::LED_PARKING_BRAKE) sb += "- Parking Brake is ON\n";
    if (annunciator_w2_ & led::LED_LOW_VOLTS) sb += "- Low Volts is ON\n";
    if (annunciator_w2_ & led::LED_DOOR) sb += "- Door is ON\n";

    sb += "ANUNCIATOR_W1 LEDs:\n";
    if (annunciator_w1_ & led::LED_LOW_OIL_PRESS) sb += "- Low Oil Pressure is ON\n";
    if (annunciator_w1_ & led::LED_LOW_FUEL_PRESS) sb += "- Low Fuel Pressure is ON\n";
    if (annunciator_w1_ & led::LED_ANTI_ICE) sb += "- Anti-Ice is ON\n";
    if (annunciator_w1_ & led::LED_STARTER) sb += "- Starter is ON\n";
    if (annunciator_w1_ & led::LED_APU) sb += "- APU is ON\n";
    if (annunciator_w1_ & led::LED_MASTER_CAUTION) sb += "- Master Caution is ON\n";
    if (annunciator_w1_ & led::LED_VACUUM) sb += "- Vacuum is ON\n";
    if (annunciator_w1_ & led::LED_LOW_HYD_PRESS) sb += "- Low Hydraulic Pressure is ON\n";

    sb += "LANDING_GEAR_W LEDs:\n";
    if (landing_gear_w_ & led::LED_LEFT_GEAR_GREEN) sb += "- Left Gear Green is ON\n";
    if (landing_gear_w_ & led::LED_LEFT_GEAR_RED) sb += "- Left Gear Red is ON\n";
    if (landing_gear_w_ & led::LED_NOSE_GEAR_GREEN) sb += "- Nose Gear Green is ON\n";
    if (landing_gear_w_ & led::LED_NOSE_GEAR_RED) sb += "- Nose Gear Red is ON\n";
    if (landing_gear_w_ & led::LED_RIGHT_GEAR_GREEN) sb += "- Right Gear Green is ON\n";
    if (landing_gear_w_ & led::LED_RIGHT_GEAR_RED) sb += "- Right Gear Red is ON\n";
    if (landing_gear_w_ & led::LED_MASTER_WARNING) sb += "- Master Warning is ON\n";
    if (landing_gear_w_ & led::LED_ENGINE_FIRE) sb += "- Engine Fire is ON\n";

    sb += "AUTO_PILOT_W LEDs:\n";
    if (autopilot_w_ & led::LED_HEADING) sb += "- Heading is ON\n";
    if (autopilot_w_ & led::LED_NAV) sb += "- Navigation is ON\n";
    if (autopilot_w_ & led::LED_APR) sb += "- Approach is ON\n";
    if (autopilot_w_ & led::LED_REV) sb += "- Reverse is ON\n";
    if (autopilot_w_ & led::LED_ALT) sb += "- Altitude is ON\n";
    if (autopilot_w_ & led::LED_VS) sb += "- Vertical Speed is ON\n";
    if (autopilot_w_ & led::LED_IAS) sb += "- Indicated Airspeed is ON\n";
    if (autopilot_w_ & led::LED_AP) sb += "- Autopilot is ON\n";

    // Log the complete message at once
    logger.Debug(sb);
}

}  // namespace zoal