#include "commands.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <utility>

namespace zoal {
namespace {

// The cmd.go constants. Go's `200 * time.Millisecond` etc. are Durations; here
// they are the integer-ms values the injectable clock compares against.
// Used when the profile has no data.double_click_threshold_ms, or a value
// below k_minimum_double_click_threshold_ms.
constexpr int64_t k_default_double_click_threshold_ms = 300;
constexpr int64_t k_minimum_double_click_threshold_ms = 1;
constexpr const char* k_default_trim_up_command = "sim/flight_controls/pitch_trim_up_mech";
constexpr const char* k_default_trim_down_command = "sim/flight_controls/pitch_trim_down_mech";
constexpr double k_default_trim_sensitivity = 23.0;
constexpr int64_t k_default_trim_window_ms = 500;
constexpr double k_minimum_trim_sensitivity = 1.0;
constexpr int64_t k_minimum_trim_window_ms = 1;
constexpr int64_t k_toliss_trim_idle_timeout_ms = 200;
constexpr int64_t k_knob_fast_click_window_ms = 150;
constexpr int k_knob_streak_for_x2 = 4;
constexpr int k_knob_streak_for_x3 = 8;

// goplane dataAccess type bits (cmd.go's adjust switches on the raw bits).
constexpr int k_dataref_type_int = 1;
constexpr int k_dataref_type_float = 2;

// The default injectable clock: integer-ms steady_clock since process start.
int64_t default_clock_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// Go: strings.TrimSpace — ASCII whitespace only (Go also trims Unicode
// whitespace; profile names and selectors in practice never contain it).
std::string go_trim(const std::string& text) {
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(text[begin]))) ++begin;
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1]))) --end;
    return text.substr(begin, end - begin);
}

// Go: strings.ToLower — ASCII only (Go is Unicode-aware; names here are ASCII
// in practice).
std::string go_lower(const std::string& text) {
    std::string out = text;
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

// Go: strings.Contains(strings.ToLower(s), "toliss") — the ToLiss hold check.
// cmd.go applies TrimSpace only to the metadata name, not to the selectors
// (usesTolissTrimHold); the name-side trim is applied at the call site.
bool contains_toliss(const std::string& text) {
    return go_lower(text).find("toliss") != std::string::npos;
}

}  // namespace

int next_knob_fast_streak(int streak, int64_t last_time, int64_t now, int last_direction, int direction) {
    if (last_time == 0 || direction != last_direction || now - last_time >= k_knob_fast_click_window_ms) {
        return 0;
    }
    return streak + 1;
}

double knob_multiplier(int streak) {
    if (streak >= k_knob_streak_for_x3) return 3.0;
    if (streak >= k_knob_streak_for_x2) return 2.0;
    return 1.0;
}

double classic_knob_multiplier(int64_t last_time, int64_t now, const std::string& ap_mode) {
    const int64_t elapsed = now - last_time;
    if (last_time == 0 || elapsed >= 200) return 1.0;
    const bool alt = ap_mode == "alt";
    if (elapsed < 100) return alt ? 25.0 : 5.0;
    return alt ? 6.0 : 3.0;
}

Commands::Commands(Logger& logger, FlightLoop& flight_loop, const CommandHooks& hooks,
                   const DatarefAccessors& accessors, std::function<int64_t()> now_ms)
    : logger_(logger), flight_loop_(flight_loop), hooks_(hooks), accessors_(accessors),
      now_ms_(now_ms ? std::move(now_ms) : std::function<int64_t()>(default_clock_ms)) {
    timer_thread_ = std::thread([this] { timer_loop(); });
}

Commands::~Commands() {
    // Stop the timer thread; pending single-clicks are dropped (Go's timers
    // would fire into the void after plugin stop — the queue is never drained
    // again). Commands must be destroyed BEFORE the FlightLoop it references.
    {
        std::lock_guard<std::mutex> lock(click_mu_);
        timer_stop_.store(true);
    }
    click_cv_.notify_all();
    if (timer_thread_.joinable()) timer_thread_.join();
}

void Commands::setup_knobs_cmds() {
    // Go: setupKnobsCmds — the names and descriptions are the X-Plane command
    // surface the user sees; keep them byte-identical.
    void* increase_cmd =
        hooks_.create_command
            ? hooks_.create_command("Honeycomb Bravo/increase",
                                    "Increase the value of the autopilot mode selected with the rotary encoder.")
            : nullptr;
    void* decrease_cmd =
        hooks_.create_command
            ? hooks_.create_command("Honeycomb Bravo/decrease",
                                    "Decrease the value of the autopilot mode selected with the rotary encoder.")
            : nullptr;

    void* mode_ias = hooks_.create_command
                         ? hooks_.create_command("Honeycomb Bravo/mode_ias", "Set the autopilot mode to IAS.")
                         : nullptr;
    void* mode_alt = hooks_.create_command
                         ? hooks_.create_command("Honeycomb Bravo/mode_alt", "Set the autopilot mode to ALT.")
                         : nullptr;
    void* mode_vs = hooks_.create_command
                         ? hooks_.create_command("Honeycomb Bravo/mode_vs", "Set the autopilot mode to VS.")
                         : nullptr;
    void* mode_hdg = hooks_.create_command
                         ? hooks_.create_command("Honeycomb Bravo/mode_hdg", "Set the autopilot mode to HDG.")
                         : nullptr;
    void* mode_crs = hooks_.create_command
                         ? hooks_.create_command("Honeycomb Bravo/mode_crs", "Set the autopilot mode to CRS.")
                         : nullptr;

    // set up command handlers
    auto change_ap_value_handler = [this](void* c, CommandPhase p, const std::string& r) {
        return change_ap_value(c, p, r);
    };
    auto change_ap_mode_handler = [this](void* c, CommandPhase p, const std::string& r) {
        return change_ap_mode(c, p, r);
    };
    if (hooks_.register_command_handler) {
        hooks_.register_command_handler(increase_cmd, change_ap_value_handler, true, "up");
        hooks_.register_command_handler(decrease_cmd, change_ap_value_handler, true, "down");
        hooks_.register_command_handler(mode_ias, change_ap_mode_handler, true, "ias");
        hooks_.register_command_handler(mode_alt, change_ap_mode_handler, true, "alt");
        hooks_.register_command_handler(mode_vs, change_ap_mode_handler, true, "vs");
        hooks_.register_command_handler(mode_hdg, change_ap_mode_handler, true, "hdg");
        hooks_.register_command_handler(mode_crs, change_ap_mode_handler, true, "crs");
    }
}

void Commands::setup_ap_cmds() {
    void* ap_ias = hooks_.create_command ? hooks_.create_command("Honeycomb Bravo/ap_ias", "Bravo IAS pressed.")
                                         : nullptr;
    void* ap_alt = hooks_.create_command ? hooks_.create_command("Honeycomb Bravo/ap_alt", "Bravo ALT pressed.")
                                         : nullptr;
    void* ap_vs = hooks_.create_command ? hooks_.create_command("Honeycomb Bravo/ap_vs", "Bravo VS pressed.")
                                         : nullptr;
    void* ap_hdg = hooks_.create_command ? hooks_.create_command("Honeycomb Bravo/ap_hdg", "Bravo HDG pressed.")
                                         : nullptr;
    void* ap_rev = hooks_.create_command ? hooks_.create_command("Honeycomb Bravo/ap_rev", "Bravo REV pressed.")
                                         : nullptr;
    void* ap_nav = hooks_.create_command ? hooks_.create_command("Honeycomb Bravo/ap_nav", "Bravo NAV pressed.")
                                         : nullptr;
    void* ap_apr = hooks_.create_command ? hooks_.create_command("Honeycomb Bravo/ap_apr", "Bravo APR pressed.")
                                         : nullptr;
    void* ap = hooks_.create_command ? hooks_.create_command("Honeycomb Bravo/ap", "Bravo AP pressed.")
                                     : nullptr;

    // set up command handlers
    auto ap_pressed_handler = [this](void* c, CommandPhase p, const std::string& r) {
        return ap_pressed(c, p, r);
    };
    if (hooks_.register_command_handler) {
        hooks_.register_command_handler(ap_ias, ap_pressed_handler, true, "ias");
        hooks_.register_command_handler(ap_alt, ap_pressed_handler, true, "alt");
        hooks_.register_command_handler(ap_vs, ap_pressed_handler, true, "vs");
        hooks_.register_command_handler(ap_hdg, ap_pressed_handler, true, "hdg");
        hooks_.register_command_handler(ap_rev, ap_pressed_handler, true, "rev");
        hooks_.register_command_handler(ap_nav, ap_pressed_handler, true, "nav");
        hooks_.register_command_handler(ap_apr, ap_pressed_handler, true, "apr");
        hooks_.register_command_handler(ap, ap_pressed_handler, true, "ap");
    }
}

void Commands::setup_trim_cmds() {
    void* pitch_trim_up = hooks_.create_command
                              ? hooks_.create_command("Honeycomb Bravo/pitch_trim_up", "Bravo pitch trim up pressed.")
                              : nullptr;
    void* pitch_trim_down = hooks_.create_command
                                ? hooks_.create_command("Honeycomb Bravo/pitch_trim_down", "Bravo pitch trim down pressed.")
                                : nullptr;

    // set up command handlers
    auto trim_pressed_handler = [this](void* c, CommandPhase p, const std::string& r) {
        return trim_pressed(c, p, r);
    };
    if (hooks_.register_command_handler) {
        hooks_.register_command_handler(pitch_trim_up, trim_pressed_handler, true, "up");
        hooks_.register_command_handler(pitch_trim_down, trim_pressed_handler, true, "down");
    }
}

int Commands::change_ap_value(void* command, CommandPhase phase, const std::string& ref) {
    // Handle only when command phase is CommandEnd
    if (phase == CommandPhase::End) {
        const int direction = (ref == "up") ? 1 : -1;

        const int64_t now = now_ms_();
        knob_fast_streak_ =
            next_knob_fast_streak(knob_fast_streak_, last_knob_time_, now, last_knob_direction_, direction);
        const double multiplier = smooth_knobs_ ? knob_multiplier(knob_fast_streak_)
                                                : classic_knob_multiplier(last_knob_time_, now, ap_selector_);

        if (direction > 0) {
            logger_.Debugf("Increase: %p, Phase: %d, AP Mode: %s, Streak: %d, Multiplier: %.1f", command,
                           static_cast<int>(phase), ap_selector_.c_str(), knob_fast_streak_, multiplier);
        } else {
            logger_.Debugf("Decrease: %p, Phase: %d, AP Mode: %s, Streak: %d, Multiplier: %.1f", command,
                           static_cast<int>(phase), ap_selector_.c_str(), knob_fast_streak_, multiplier);
        }

        // Go: s.profile.Knobs / s.profile.Data are dereferenced from here; a
        // nil profile panics (goplane recovers → logs → returns 0, so no
        // action). The C++ guard skips silently — same observable outcome.
        if (!flight_loop_.profile()) return 0;
        const Profile& profile = *flight_loop_.profile();
        // Defensive nil-section guards (see the header): the loader fills
        // Knobs and Data, so these are unreachable after a load; the C++ side
        // skips the missing section instead of panicking like Go would.
        const Knobs* knobs = profile.knobs ? &*profile.knobs : nullptr;
        const Data* data = profile.data ? &*profile.data : nullptr;

        KnobProfile my_profile;
        double step = 0.0;
        // Go: switch s.apSelector — exact string match, no default case (an
        // unknown mode leaves the zero profile and step 0; adjust() then does
        // nothing).
        if (ap_selector_ == "ias") {
            if (knobs) my_profile = knobs->ap_ias;
            if (data) {
                const auto [value, found] = dataValue(data->ap_ias_step, accessors_, logger_);
                step = found ? value : 1.0;
            } else {
                step = 1.0;
            }
        } else if (ap_selector_ == "alt") {
            if (knobs) my_profile = knobs->ap_alt;
            if (data) {
                const auto [value, found] = dataValue(data->ap_alt_step, accessors_, logger_);
                step = found ? value : 100.0;
            } else {
                step = 100.0;
            }
        } else if (ap_selector_ == "vs") {
            if (knobs) my_profile = knobs->ap_vs;
            if (data) {
                const auto [value, found] = dataValue(data->ap_vs_step, accessors_, logger_);
                step = found ? value : 1.0;
            } else {
                step = 1.0;
            }
        } else if (ap_selector_ == "hdg") {
            if (knobs) my_profile = knobs->ap_hdg;
            step = 1.0;
        } else if (ap_selector_ == "crs") {
            if (knobs) my_profile = knobs->ap_crs;
            step = 1.0;
        }

        adjust(my_profile, direction, multiplier, step);
        logger_.Debugf("Knob turn: %d, Mode: %s, Multiplier: %.1f, Step: %.1f", direction, ap_selector_.c_str(),
                       multiplier, step);
        // Update the last interaction time and direction
        last_knob_time_ = now;
        last_knob_direction_ = direction;
    }
    return 0;
}

int Commands::change_ap_mode(void* command, CommandPhase phase, const std::string& ref) {
    // Go: no phase check — every phase updates the selector.
    if (ap_selector_ != ref) {
        logger_.Debugf("AP MODE CHANGE: %p, Phase: %d, ref: %s", command, static_cast<int>(phase), ref.c_str());
        ap_selector_ = ref;
    }
    return 0;
}

void Commands::adjust(const KnobProfile& my_profile, int direction, double multiplier, double step) {
    // Go: if myProfile.Commands != nil { FindCommand per direction; CommandOnce
    // × int(multiplier) }. Go panics (and goplane recovers) when the list is too
    // short for the direction; indexing past a vector would crash X-Plane.
    const std::size_t command_index = (direction > 0) ? 0 : 1;
    if (!my_profile.commands.empty() && command_index >= my_profile.commands.size()) {
        logger_.Errorf("Knob has no command for direction: %d", direction);
        return;
    }
    if (!my_profile.commands.empty()) {
        const Command& cmd = my_profile.commands[command_index];
        for (int i = 0; i < static_cast<int>(multiplier); i++) {
            if (hooks_.command_once) hooks_.command_once(hooks_.find_command(cmd.command_str));
        }
    }

    for (std::size_t i = 0; i < my_profile.datarefs.size(); i++) {
        const std::string& my_dataref_name = my_profile.datarefs[i].dataref_str;
        void* my_dataref = accessors_.find_dataref ? accessors_.find_dataref(my_dataref_name) : nullptr;
        if (!my_dataref) {
            logger_.Errorf("Dataref[%zu] not found: %s", i, my_dataref_name.c_str());
            continue;
        }

        // Go: switch currentValueType — EXACT equality on the raw type bits,
        // no default (combined bits fall through silently). Must NOT use
        // resolve_dataref_type (that is dataValue's bitwise-& dispatch).
        const int current_value_type = accessors_.get_types ? accessors_.get_types(my_dataref) : 0;
        switch (current_value_type) {
            case k_dataref_type_float: {
                // Go: currentValue float32; newValue = currentValue +
                // float32(float64(direction)*multiplier*step) — float32
                // arithmetic; the log widens each float32 to float64 exactly.
                const float current_value = static_cast<float>(accessors_.get_float(my_dataref));
                const float delta =
                    static_cast<float>(static_cast<double>(direction) * multiplier * step);
                const float new_value = current_value + delta;
                logger_.Debugf("Knob dataref: %s, Current Value: %f, New Value: %f", my_dataref_name.c_str(),
                               static_cast<double>(current_value), static_cast<double>(new_value));
                if (accessors_.set_float) accessors_.set_float(my_dataref, static_cast<double>(new_value));
                break;
            }
            case k_dataref_type_int: {
                const int current_value = static_cast<int>(accessors_.get_int(my_dataref));
                const int delta = static_cast<int>(static_cast<double>(direction) * multiplier * step);
                const int new_value = current_value + delta;
                // Go: %f with int operands prints fmt's badVerb — "%!f(int=5)"
                // (mirrored literally; see the header).
                logger_.Debugf("Knob dataref: %s, Current Value: %%!f(int=%d), New Value: %%!f(int=%d)",
                               my_dataref_name.c_str(), current_value, new_value);
                if (accessors_.set_int) accessors_.set_int(my_dataref, new_value);
                break;
            }
            default:
                // Silent fall-through — mirrors Go's missing default case.
                break;
        }
    }
}

TrimWheelConfig Commands::trim_wheel_config() {
    TrimWheelConfig config;
    config.up_command = k_default_trim_up_command;
    config.down_command = k_default_trim_down_command;
    config.sensitivity = k_default_trim_sensitivity;
    config.window_ms = k_default_trim_window_ms;

    const std::optional<Profile>& profile = flight_loop_.profile();
    if (!profile || !profile->trim_wheels) return config;

    const TrimWheels& trim_wheels = *profile->trim_wheels;
    if (!go_trim(trim_wheels.up_cmd).empty()) config.up_command = trim_wheels.up_cmd;
    if (!go_trim(trim_wheels.down_cmd).empty()) config.down_command = trim_wheels.down_cmd;
    if (trim_wheels.sensitivity) config.sensitivity = *trim_wheels.sensitivity;
    if (trim_wheels.window_ms) config.window_ms = static_cast<int64_t>(*trim_wheels.window_ms);

    if (config.sensitivity < k_minimum_trim_sensitivity) config.sensitivity = k_minimum_trim_sensitivity;
    if (config.window_ms < k_minimum_trim_window_ms) config.window_ms = k_minimum_trim_window_ms;
    return config;
}

int Commands::trim_pressed(void* command, CommandPhase phase, const std::string& ref) {
    if (phase == CommandPhase::End) {
        const std::string& button_ref = ref;
        logger_.Debugf("Trim command: %p, Phase: %d, Button: %s", command, static_cast<int>(phase),
                       button_ref.c_str());

        const TrimWheelConfig config = trim_wheel_config();

        std::string cmd_str;
        if (button_ref == "up") {
            cmd_str = config.up_command;
        } else if (button_ref == "down") {
            cmd_str = config.down_command;
        } else {
            logger_.Warningf("Unknown trim button reference: %s", button_ref.c_str());
            return 0;
        }

        if (uses_toliss_trim_hold()) {
            begin_or_refresh_toliss_trim_command(cmd_str);
            return 0;
        }

        // depends on how quickly you turn the trim wheel, it will execute the
        // command multiple times to trim faster
        const int64_t now = now_ms_();
        // Go: elapsed = now.Sub(lastTrimTime).Milliseconds() — the injectable
        // clock is already integer ms (Go's wall clock is ns-granular; the
        // truncation is sub-ms, invisible at this scale).
        const int64_t elapsed = now - last_trim_time_;

        double multiplier = k_minimum_trim_sensitivity;
        if (last_trim_time_ != 0) {
            if (elapsed < config.window_ms) {
                multiplier =
                    config.sensitivity -
                    ((config.sensitivity - k_minimum_trim_sensitivity) * static_cast<double>(elapsed) /
                     static_cast<double>(config.window_ms));
                if (multiplier < k_minimum_trim_sensitivity) multiplier = k_minimum_trim_sensitivity;
            } else {
                multiplier = k_minimum_trim_sensitivity;
            }
        }

        // log elapsed time and multiplier for debugging
        logger_.Infof("Trim command: %s, Elapsed: %lld ms, Multiplier: %.1f, Sensitivity: %.1f, Window: %lld ms",
                      cmd_str.c_str(), static_cast<long long>(elapsed), multiplier, config.sensitivity,
                      static_cast<long long>(config.window_ms));
        // Go: FindCommand per iteration — mirrored exactly.
        for (int i = 0; i < static_cast<int>(multiplier); i++) {
            if (hooks_.command_once) hooks_.command_once(hooks_.find_command(cmd_str));
        }

        logger_.Debugf("Trim command executed: %s, Multiplier: %.1f", cmd_str.c_str(), multiplier);
        last_trim_time_ = now;
    }
    return 0;
}

bool Commands::uses_toliss_trim_hold() {
    const std::optional<Profile>& profile = flight_loop_.profile();
    if (!profile || !profile->metadata) return false;

    if (contains_toliss(go_trim(profile->metadata->name))) return true;

    for (const std::string& selector : profile->metadata->selectors) {
        // Go: no TrimSpace on the selectors — mirrored exactly.
        if (contains_toliss(selector)) return true;
    }
    return false;
}

void Commands::begin_or_refresh_toliss_trim_command(const std::string& cmd_str) {
    // Go: FindCommand BEFORE the lock — mirrored exactly.
    void* cmd = hooks_.find_command ? hooks_.find_command(cmd_str) : nullptr;
    if (!cmd) {
        logger_.Errorf("Trim command not found: %s", cmd_str.c_str());
        return;
    }

    std::lock_guard<std::mutex> lock(toliss_trim_mu_);

    if (!toliss_trim_cmd_.empty() && toliss_trim_cmd_ != cmd_str) {
        end_toliss_trim_command_locked("Switching ToLiss trim direction");
    }

    if (toliss_trim_cmd_.empty()) {
        logger_.Debugf("Beginning ToLiss trim command: %s", cmd_str.c_str());
        if (hooks_.command_begin) hooks_.command_begin(cmd);
        toliss_trim_cmd_ = cmd_str;
    }

    toliss_trim_input_ = now_ms_();
}

void Commands::end_toliss_trim_command_if_idle() {
    std::lock_guard<std::mutex> lock(toliss_trim_mu_);

    if (toliss_trim_cmd_.empty() || toliss_trim_input_ == 0) return;

    if (now_ms_() - toliss_trim_input_ < k_toliss_trim_idle_timeout_ms) return;

    end_toliss_trim_command_locked("Ending idle ToLiss trim command");
}

void Commands::reset_toliss_trim_command() {
    std::lock_guard<std::mutex> lock(toliss_trim_mu_);

    end_toliss_trim_command_locked("Resetting ToLiss trim command");
}

void Commands::end_toliss_trim_command_locked(const std::string& reason) {
    if (toliss_trim_cmd_.empty()) {
        toliss_trim_input_ = 0;  // Go: time.Time{}
        return;
    }

    const std::string cmd_str = toliss_trim_cmd_;
    toliss_trim_cmd_.clear();
    toliss_trim_input_ = 0;

    void* cmd = hooks_.find_command ? hooks_.find_command(cmd_str) : nullptr;
    if (!cmd) {
        logger_.Errorf("Trim command not found while ending hold: %s", cmd_str.c_str());
        return;
    }

    logger_.Debugf("%s: %s", reason.c_str(), cmd_str.c_str());
    if (hooks_.command_end) hooks_.command_end(cmd);
}

int Commands::ap_pressed(void* command, CommandPhase phase, const std::string& ref) {
    (void)command;  // Go's apPressed never logs the command ref.
    if (phase == CommandPhase::End) {
        const int64_t now = now_ms_();

        std::lock_guard<std::mutex> lock(click_mu_);

        // Check if there's an existing timer for the button
        const auto it = click_deadlines_.find(ref);
        if (it != click_deadlines_.end()) {
            // Double-click detected, cancel the timer and trigger double-click
            // logic
            click_deadlines_.erase(it);
            click_cv_.notify_all();  // the earliest deadline may have changed
            // Go logs the captured click time.Time; here the injectable clock's
            // ms integer.
            logger_.Debugf("Double-click detected for button: %s, timestamp: %lld", ref.c_str(),
                           static_cast<long long>(now));
            handle_click(ref, true, get_button_commands(ref, true));
            return 0;
        }

        // Single-click detected; set a timer to delay action
        // The commands are copied now, on X-Plane's main thread: the timer thread
        // must not read the profile, which the main thread may be destroying
        // (aircraft load). Go's garbage collector makes that read safe.
        click_deadlines_[ref] = ClickEntry{default_clock_ms() + double_click_threshold_ms(), now,
                                           get_button_commands(ref, false)};
        click_cv_.notify_all();
        // Go: s.lastClickTime[buttonRef] = now — write-only dead state, mirrored.
        last_click_time_[ref] = now;
    }

    return 0;
}

int64_t Commands::double_click_threshold_ms() {
    const std::optional<Profile>& profile = flight_loop_.profile();
    if (!profile || !profile->data) return k_default_double_click_threshold_ms;

    const auto [value, found] = dataValue(profile->data->double_click_threshold_ms, accessors_, logger_);
    // !(value >= minimum) also rejects NaN, which a dataref could return.
    if (!found || !(value >= static_cast<double>(k_minimum_double_click_threshold_ms))) {
        return k_default_double_click_threshold_ms;
    }
    return static_cast<int64_t>(value);
}

std::vector<Command> Commands::get_button_commands(const std::string& ref, bool double_click) {
    const std::optional<Profile>& profile = flight_loop_.profile();
    if (!profile || !profile->buttons) return {};

    const Buttons& buttons = *profile->buttons;
    // Go's `if btn == nil` is unreachable dead code (every case sets btn, the
    // default returns nil) — skipped.
    const ButtonProfile* btn = nullptr;
    if (ref == "hdg") {
        btn = &buttons.hdg;
    } else if (ref == "nav") {
        btn = &buttons.nav;
    } else if (ref == "alt") {
        btn = &buttons.alt;
    } else if (ref == "apr") {
        btn = &buttons.apr;
    } else if (ref == "vs") {
        btn = &buttons.vs;
    } else if (ref == "ap") {
        btn = &buttons.ap;
    } else if (ref == "rev") {
        btn = &buttons.rev;
    } else if (ref == "ias") {
        btn = &buttons.ias;
    } else {
        // Unknown button ref
        return {};
    }

    return double_click ? btn->double_click : btn->single_click;
}

void Commands::handle_click(const std::string& ref, bool double_click, const std::vector<Command>& cmds) {
    // Go: handleClick holds cmdEventQueueMu around the whole body; the C++
    // side takes FlightLoop's queue mutex per append — same observable effect.
    if (!cmds.empty()) {
        for (const Command& cmd : cmds) {
            flight_loop_.queue_command(cmd.command_str);
        }
    } else {
        // Differentiating log message based on single/double click
        const char* click_type = double_click ? "Double-click" : "Single-click";
        logger_.Warningf("%s detected for button: %s (no commands configured)", click_type, ref.c_str());
    }
}

void Commands::timer_loop() {
    // The double-click timer thread (Go: time.AfterFunc). It uses the REAL
    // steady clock for its deadlines (the injected clock cannot wake it);
    // everything else on the class uses the injectable clock.
    while (true) {
        std::unique_lock<std::mutex> lock(click_mu_);
        if (timer_stop_.load()) break;

        if (click_deadlines_.empty()) {
            click_cv_.wait(lock);
            continue;
        }

        // The map is ordered by button name, not by deadline.
        const auto earliest = std::min_element(
            click_deadlines_.begin(), click_deadlines_.end(),
            [](const auto& a, const auto& b) { return a.second.deadline_ms < b.second.deadline_ms; });
        const int64_t now = default_clock_ms();
        if (earliest->second.deadline_ms <= now) {
            // Go: the timer callback fires the single-click only if the entry
            // still exists (a double-click may have cancelled it). Erasing
            // under the lock before firing mirrors that check.
            const std::string ref = earliest->first;
            const std::vector<Command> cmds = std::move(earliest->second.single_click);
            click_deadlines_.erase(earliest);
            lock.unlock();
            handle_click(ref, false, cmds);
            continue;
        }

        const int64_t wait_ms = earliest->second.deadline_ms - now;
        click_cv_.wait_for(lock, std::chrono::milliseconds(wait_ms));
    }
}

}  // namespace zoal