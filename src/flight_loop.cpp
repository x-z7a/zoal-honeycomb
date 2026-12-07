#include "flight_loop.h"

#include <string>
#include <string_view>
#include <utility>

namespace zoal {
namespace {

// The Go reflect field names (pkg/shared.go Leds) paired with the C++ members,
// in declaration order — the twin of profile_loader.cpp's k_led_fields. The
// UPPERCASE names are what Go's reflect walk logs ("Condition not OK for LED:
// %s"), so the flight loop's log lines match the Go side's.
constexpr std::pair<const char*, LEDProfile Leds::*> k_led_fields[] = {
    {"HDG", &Leds::hdg},
    {"NAV", &Leds::nav},
    {"ALT", &Leds::alt},
    {"APR", &Leds::apr},
    {"VS", &Leds::vs},
    {"AP", &Leds::ap},
    {"IAS", &Leds::ias},
    {"REV", &Leds::rev},
    {"GEAR", &Leds::gear},
    {"MASTER_WARN", &Leds::master_warn},
    {"MASTER_CAUTION", &Leds::master_caution},
    {"FIRE", &Leds::fire},
    {"OIL_LOW_PRESSURE", &Leds::oil_low_pressure},
    {"FUEL_LOW_PRESSURE", &Leds::fuel_low_pressure},
    {"ANTI_ICE", &Leds::anti_ice},
    {"ENG_STARTER", &Leds::eng_starter},
    {"APU", &Leds::apu},
    {"VACUUM", &Leds::vacuum},
    {"HYDRO_LOW_PRESSURE", &Leds::hydro_low_pressure},
    {"AUX_FUEL_PUMP", &Leds::aux_fuel_pump},
    {"PARKING_BRAKE", &Leds::parking_brake},
    {"VOLT_LOW", &Leds::volt_low},
    {"DOORS", &Leds::doors},
};

}  // namespace

FlightLoop::FlightLoop(Logger& logger, LedState& leds, const FlightLoopHooks& hooks,
                       const DatarefAccessors& accessors)
    : logger_(logger), leds_(leds), hooks_(hooks), accessors_(accessors) {}

float FlightLoop::tick(float elapsed_since_last_call, int counter) {
    // Go: if honeycomb.BRAVO_CONNECTED == false { return 0 }
    if (hooks_.bravo_connected && !hooks_.bravo_connected()) return 0.0f;

    // Go: if s.profile == nil { Info; lastCounter = 0; tryLoadProfile; err → nil, return 1 }
    if (!profile_) {
        logger_.Info("Profile is nil, try to load it again");
        last_counter_ = 0;
        if (hooks_.try_load_profile) {
            const ProfileLoadResult result = hooks_.try_load_profile();
            if (result.error) {
                profile_.reset();
                return 1.0f;
            }
            profile_ = result.profile;
        }
    }

    // Go: s.globalTime += float64(elapsedSinceLastCall)
    global_time_ += static_cast<double>(elapsed_since_last_call);

    // Go: counter-lastCounter > 200 → latch LED_STATE_CHANGED, lastCounter = counter.
    // Go assigns the flag true under its lock; the C++ side goes through
    // LedState::update_changed (sticky OR under its mutex) — same observable
    // effect (the flag ends true either way).
    if (counter - last_counter_ > 200) {
        leds_.update_changed(true);
        last_counter_ = counter;
    }

    update_leds();

    // Go: drain the command queue under the mutex.
    std::vector<std::string> queued;
    {
        std::lock_guard<std::mutex> lock(cmd_queue_mu_);
        queued.swap(cmd_event_queue_);
    }

    // Go: process new command events.
    for (const std::string& cmd_str : queued) {
        void* cmd = hooks_.find_command ? hooks_.find_command(cmd_str) : nullptr;
        if (!cmd) {
            logger_.Errorf("Command not found: %s", cmd_str.c_str());
            continue;
        }

        // Go: start the command if it's not already active.
        auto it = command_states_.find(cmd_str);
        if (it == command_states_.end()) {
            logger_.Debugf("Beginning command: %s", cmd_str.c_str());
            if (hooks_.command_begin) hooks_.command_begin(cmd);
            command_states_[cmd_str] = CommandState{global_time_, true};
        } else {
            // Go: mirrored quirk — startTime = -9999 makes the end loop below
            // end this command in the same tick.
            it->second.start_time = -9999;
            logger_.Warningf("Command %s is already active.", cmd_str.c_str());
        }
    }

    // Go: end commands that have been held for at least 200ms. Go iterates a
    // map in randomized order; std::map iterates sorted — each matching entry is
    // ended and deleted independently, so the observable behavior is identical.
    for (auto it = command_states_.begin(); it != command_states_.end();) {
        if (it->second.active && (global_time_ - it->second.start_time) >= 0.2) {
            void* cmd = hooks_.find_command ? hooks_.find_command(it->first) : nullptr;
            if (cmd) {
                logger_.Debugf("Ending command: %s", it->first.c_str());
                if (hooks_.command_end) hooks_.command_end(cmd);
            }
            it = command_states_.erase(it);
        } else {
            ++it;
        }
    }

    // Go: s.endTolissTrimCommandIfIdle()
    if (hooks_.end_toliss_trim_command_if_idle) hooks_.end_toliss_trim_command_if_idle();

    // Go: return 0.1 to run again in ~100ms
    return 0.1f;
}

void FlightLoop::reload_profile() {
    profile_.reset();
    last_counter_ = 0;
    if (!hooks_.try_load_profile) return;
    const ProfileLoadResult result = hooks_.try_load_profile();
    if (result.error) {
        logger_.Errorf("Reloading profile: %s", result.error->c_str());
        return;
    }
    profile_ = result.profile;
}

void FlightLoop::queue_command(const std::string& cmd_str) {
    // Go: cmd.go handleClick appends under s.cmdEventQueueMu.
    std::lock_guard<std::mutex> lock(cmd_queue_mu_);
    cmd_event_queue_.push_back(cmd_str);
}

void FlightLoop::update_leds() {
    // Go: if s.profile == nil { PROFILE_LOADED = false; return }
    if (!profile_) {
        if (hooks_.set_profile_loaded) hooks_.set_profile_loaded(false);
        return;
    }
    if (hooks_.set_profile_loaded) hooks_.set_profile_loaded(true);

    // Go: special case for bus voltage — s.profile.Conditions.BUS_VOLTAGE.
    // Go's setupProfile fills Conditions, so the guard is defensive (header).
    if (profile_->conditions) {
        const auto [bus_voltage, bus_voltage_ok] =
            evaluateCondition(profile_->conditions->bus_voltage.compiled,
                              profile_->conditions->bus_voltage.condition == "any", accessors_, logger_);
        if (bus_voltage_ok && !bus_voltage) {
            leds_.AllOff();
            return;
        }
    }

    // Go: reflect walk over the 23 Leds fields. The type assertion Go does
    // ("Field %s is not of type LEDProfile") is unreachable here — the C++
    // fields are statically LEDProfile, so the table IS the assertion.
    if (!profile_->leds) return;
    const Leds& leds = *profile_->leds;
    for (const auto& [go_name, member] : k_led_fields) {
        const LEDProfile& field = leds.*member;

        // Go: if fieldValue.Datarefs == nil { continue }. See the header note on
        // the nil-vs-empty distinction for `datarefs: []` profiles.
        if (field.datarefs.empty()) continue;

        if (std::string_view(go_name) == "GEAR") {
            // Go: special case for gear — the retractable-gear condition.
            if (profile_->conditions) {
                const auto [retractable, retractable_ok] =
                    evaluateCondition(profile_->conditions->retractable_gear.compiled,
                                      profile_->conditions->retractable_gear.condition == "any", accessors_, logger_);
                if (retractable_ok && !retractable) {
                    update_gear_leds({0.0, 0.0, 0.0, 0.0});
                    continue;
                }
            }
            // Go: dataref := s.profile.Leds.GEAR.Datarefs[0]; if dataref.Dataref != nil { ... }.
            // The empty() guard above already caught `datarefs: []`, which Go
            // would panic on here (header note).
            const DatarefCondition& dataref = field.datarefs[0];
            if (dataref.dataref) {
                std::vector<double> output;
                if (accessors_.get_float_array) output = accessors_.get_float_array(dataref.dataref);
                update_gear_leds(output);
            }
            continue;
        }

        // Go: result, resultOK := s.evaluateCondition(&fieldValue.ConditionProfile)
        const auto [result, result_ok] =
            evaluateCondition(field.compiled, field.condition == "any", accessors_, logger_);
        if (result_ok) {
            if (result) {
                if (field.on) field.on();
            } else {
                if (field.off) field.off();
            }
        } else {
            logger_.Errorf("Condition not OK for LED: %s", go_name);
        }
    }
}

void FlightLoop::update_gear_leds(const std::vector<double>& output) {
    // Go: right gear — B772/B777-F read output[3], everyone else output[2].
    std::string plane_name;
    if (profile_->metadata) plane_name = profile_->metadata->name;
    const bool b777 = plane_name == "Flight Factor B772" || plane_name == "Flight Factor B777-F Freighter";
    const std::size_t right = b777 ? 3 : 2;
    // Go panics on a short array and goplane recovers; here it would read out
    // of bounds and take X-Plane down (e.g. a scalar gear dataref in a user
    // profile, which reads as an empty array).
    if (output.size() <= right) {
        logger_.Errorf("Gear dataref has %zu values, need %zu", output.size(), right + 1);
        return;
    }

    // Go: output[0] — nose gear.
    if (output[0] >= 0.99) {
        leds_.OnLEDNoseGearGreen();
        leds_.OffLEDNoseGearRed();
    }
    if (output[0] <= 0.01) {
        leds_.OffLEDNoseGearGreen();
        leds_.OffLEDNoseGearRed();
    }
    if (output[0] > 0.01 && output[0] < 0.99) {
        leds_.OffLEDNoseGearGreen();
        leds_.OnLEDNoseGearRed();
    }

    // Go: output[1] — left gear.
    if (output[1] >= 0.99) {
        leds_.OnLEDLeftGearGreen();
        leds_.OffLEDLeftGearRed();
    }
    if (output[1] <= 0.01) {
        leds_.OffLEDLeftGearGreen();
        leds_.OffLEDLeftGearRed();
    }
    if (output[1] > 0.01 && output[1] < 0.99) {
        leds_.OffLEDLeftGearGreen();
        leds_.OnLEDLeftGearRed();
    }

    // Right gear.
    if (output[right] >= 0.99) {
        leds_.OnLEDRightGearGreen();
        leds_.OffLEDRightGearRed();
    }
    if (output[right] <= 0.01) {
        leds_.OffLEDRightGearGreen();
        leds_.OffLEDRightGearRed();
    }
    if (output[right] > 0.01 && output[right] < 0.99) {
        leds_.OffLEDRightGearGreen();
        leds_.OnLEDRightGearRed();
    }
}

}  // namespace zoal