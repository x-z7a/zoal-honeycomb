package xplane

import "C"
import (
	"strings"
	"time"

	"github.com/x-z7a/zoal-honeycomb/pkg"
	"github.com/xairline/goplane/xplm/dataAccess"
	"github.com/xairline/goplane/xplm/utilities"
)

const doubleClickThreshold = 500 * time.Millisecond // Define double-click threshold

const (
	defaultTrimUpCommand   = "sim/flight_controls/pitch_trim_up_mech"
	defaultTrimDownCommand = "sim/flight_controls/pitch_trim_down_mech"
	defaultTrimSensitivity = 23.0
	defaultTrimWindowMs    = int64(500)
	minimumTrimSensitivity = 1.0
	minimumTrimWindowMs    = int64(1)
	tolissTrimIdleTimeout  = 200 * time.Millisecond
)

// Knob acceleration tuning.
// A click counts as "fast" when it follows the previous click in the same
// direction within knobFastClickWindow. Acceleration only kicks in after a
// sustained run of fast clicks, so a normal turn moves one unit per detent and
// a single quick click (or a direction reversal) never causes a jump.
const (
	knobFastClickWindow = 150 * time.Millisecond
	knobStreakForX2     = 4
	knobStreakForX3     = 8
)

// nextKnobFastStreak returns the updated count of consecutive fast clicks in
// the same direction. It resets on the first click, on a direction change, and
// whenever the gap since the previous click exceeds knobFastClickWindow.
func nextKnobFastStreak(streak int, lastTime, now time.Time, lastDirection, direction int) int {
	if lastTime.IsZero() || direction != lastDirection || now.Sub(lastTime) >= knobFastClickWindow {
		return 0
	}
	return streak + 1
}

// knobMultiplier maps a fast-click streak to how many units one detent moves.
func knobMultiplier(streak int) float64 {
	switch {
	case streak >= knobStreakForX3:
		return 3.0
	case streak >= knobStreakForX2:
		return 2.0
	default:
		return 1.0
	}
}

func (s *xplaneService) changeApValue(command utilities.CommandRef, phase utilities.CommandPhase, ref interface{}) int {
	// Handle only when command phase is CommandEnd
	if phase == utilities.Phase_CommandEnd {
		direction := 1
		if ref.(string) != "up" {
			direction = -1
		}

		now := time.Now()
		s.knobFastStreak = nextKnobFastStreak(s.knobFastStreak, s.lastKnobTime, now, s.lastKnobDirection, direction)
		multiplier := knobMultiplier(s.knobFastStreak)

		if direction > 0 {
			s.Logger.Debugf("Increase: %v, Phase: %v, AP Mode: %s, Streak: %d, Multiplier: %.1f", command, phase, s.apSelector, s.knobFastStreak, multiplier)
		} else {
			s.Logger.Debugf("Decrease: %v, Phase: %v, AP Mode: %s, Streak: %d, Multiplier: %.1f", command, phase, s.apSelector, s.knobFastStreak, multiplier)
		}
		var myProfile pkg.KnobProfile
		var step float64
		switch s.apSelector {
		case "ias":
			myProfile = s.profile.Knobs.AP_IAS

			iasStep, foundIasStep := s.dataValue(&s.profile.Data.AP_IAS_STEP)
			if foundIasStep {
				step = iasStep
			} else {
				step = 1
			}
		case "alt":
			myProfile = s.profile.Knobs.AP_ALT

			altStep, foundAltStep := s.dataValue(&s.profile.Data.AP_ALT_STEP)
			if foundAltStep {
				step = altStep
			} else {
				step = 100
			}
		case "vs":
			myProfile = s.profile.Knobs.AP_VS

			vsStep, foundVsStep := s.dataValue(&s.profile.Data.AP_VS_STEP)
			if foundVsStep {
				step = vsStep
			} else {
				step = 1
			}
		case "hdg":
			myProfile = s.profile.Knobs.AP_HDG
			step = 1
		case "crs":
			myProfile = s.profile.Knobs.AP_CRS
			step = 1
		}
		s.adjust(myProfile, direction, multiplier, step)
		s.Logger.Debugf("Knob turn: %d, Mode: %s, Multiplier: %.1f, Step: %.1f", direction, s.apSelector, multiplier, step)
		// Update the last interaction time and direction
		s.lastKnobTime = now
		s.lastKnobDirection = direction
	}
	return 0
}

func (s *xplaneService) changeAPMode(command utilities.CommandRef, phase utilities.CommandPhase, ref interface{}) int {
	if s.apSelector != ref.(string) {
		s.Logger.Debugf("AP MODE CHANGE: %v, Phase: %v, ref: %s", command, phase, ref.(string))
		s.apSelector = ref.(string)
	}
	return 0
}

func (s *xplaneService) adjust(myProfile pkg.KnobProfile, direction int, multiplier float64, step float64) {
	if myProfile.Commands != nil {
		var cmd utilities.CommandRef
		if direction > 0 {
			cmd = utilities.FindCommand(myProfile.Commands[0].CommandStr)
		} else {
			cmd = utilities.FindCommand(myProfile.Commands[1].CommandStr)
		}
		for i := 0; i < int(multiplier); i++ {
			utilities.CommandOnce(cmd)
		}
	}

	for i := 0; i < len(myProfile.Datarefs); i++ {
		myDatarefName := myProfile.Datarefs[i].DatarefStr
		myDataref, found := dataAccess.FindDataRef(myDatarefName)
		if !found {
			s.Logger.Errorf("Dataref[%d] not found: %s", i, myDatarefName)
			continue
		}
		currentValueType := dataAccess.GetDataRefTypes(myDataref)
		switch currentValueType {
		case dataAccess.TypeFloat:
			currentValue := dataAccess.GetFloatData(myDataref)
			newValue := currentValue + float32(float64(direction)*multiplier*step)
			s.Logger.Debugf("Knob dataref: %s, Current Value: %f, New Value: %f", myDatarefName, currentValue, newValue)
			dataAccess.SetFloatData(myDataref, newValue)
		case dataAccess.TypeInt:
			currentValue := dataAccess.GetIntData(myDataref)
			newValue := currentValue + int(float64(direction)*multiplier*step)
			s.Logger.Debugf("Knob dataref: %s, Current Value: %f, New Value: %f", myDatarefName, currentValue, newValue)
			dataAccess.SetIntData(myDataref, newValue)
		}
	}
}

func (s *xplaneService) setupKnobsCmds() {
	increaseCmd := utilities.CreateCommand("Honeycomb Bravo/increase", "Increase the value of the autopilot mode selected with the rotary encoder.")
	decreaseCmd := utilities.CreateCommand("Honeycomb Bravo/decrease", "Decrease the value of the autopilot mode selected with the rotary encoder.")

	mode_ias := utilities.CreateCommand("Honeycomb Bravo/mode_ias", "Set the autopilot mode to IAS.")
	mode_alt := utilities.CreateCommand("Honeycomb Bravo/mode_alt", "Set the autopilot mode to ALT.")
	mode_vs := utilities.CreateCommand("Honeycomb Bravo/mode_vs", "Set the autopilot mode to VS.")
	mode_hdg := utilities.CreateCommand("Honeycomb Bravo/mode_hdg", "Set the autopilot mode to HDG.")
	mode_crs := utilities.CreateCommand("Honeycomb Bravo/mode_crs", "Set the autopilot mode to CRS.")

	// set up command handlers
	utilities.RegisterCommandHandler(increaseCmd, s.changeApValue, true, "up")
	utilities.RegisterCommandHandler(decreaseCmd, s.changeApValue, true, "down")
	utilities.RegisterCommandHandler(mode_ias, s.changeAPMode, true, "ias")
	utilities.RegisterCommandHandler(mode_alt, s.changeAPMode, true, "alt")
	utilities.RegisterCommandHandler(mode_vs, s.changeAPMode, true, "vs")
	utilities.RegisterCommandHandler(mode_hdg, s.changeAPMode, true, "hdg")
	utilities.RegisterCommandHandler(mode_crs, s.changeAPMode, true, "crs")
}

func (s *xplaneService) setupApCmds() {

	ap_ias := utilities.CreateCommand("Honeycomb Bravo/ap_ias", "Bravo IAS pressed.")
	ap_alt := utilities.CreateCommand("Honeycomb Bravo/ap_alt", "Bravo ALT pressed.")
	ap_vs := utilities.CreateCommand("Honeycomb Bravo/ap_vs", "Bravo VS pressed.")
	ap_hdg := utilities.CreateCommand("Honeycomb Bravo/ap_hdg", "Bravo HDG pressed.")
	ap_rev := utilities.CreateCommand("Honeycomb Bravo/ap_rev", "Bravo REV pressed.")
	ap_nav := utilities.CreateCommand("Honeycomb Bravo/ap_nav", "Bravo NAV pressed.")
	ap_apr := utilities.CreateCommand("Honeycomb Bravo/ap_apr", "Bravo APR pressed.")
	ap := utilities.CreateCommand("Honeycomb Bravo/ap", "Bravo AP pressed.")

	// set up command handlers
	utilities.RegisterCommandHandler(ap_ias, s.apPressed, true, "ias")
	utilities.RegisterCommandHandler(ap_alt, s.apPressed, true, "alt")
	utilities.RegisterCommandHandler(ap_vs, s.apPressed, true, "vs")
	utilities.RegisterCommandHandler(ap_hdg, s.apPressed, true, "hdg")
	utilities.RegisterCommandHandler(ap_rev, s.apPressed, true, "rev")
	utilities.RegisterCommandHandler(ap_nav, s.apPressed, true, "nav")
	utilities.RegisterCommandHandler(ap_apr, s.apPressed, true, "apr")
	utilities.RegisterCommandHandler(ap, s.apPressed, true, "ap")
}

func (s *xplaneService) setupTrimCmds() {
	pitchTrimUp := utilities.CreateCommand("Honeycomb Bravo/pitch_trim_up", "Bravo pitch trim up pressed.")
	pitchTrimDown := utilities.CreateCommand("Honeycomb Bravo/pitch_trim_down", "Bravo pitch trim down pressed.")

	// set up command handlers
	utilities.RegisterCommandHandler(pitchTrimUp, s.trimPressed, true, "up")
	utilities.RegisterCommandHandler(pitchTrimDown, s.trimPressed, true, "down")
}

func (s *xplaneService) trimWheelConfig() (string, string, float64, int64) {
	upCommand := defaultTrimUpCommand
	downCommand := defaultTrimDownCommand
	sensitivity := defaultTrimSensitivity
	windowMs := defaultTrimWindowMs

	if s.profile == nil || s.profile.TrimWheels == nil {
		return upCommand, downCommand, sensitivity, windowMs
	}

	trimWheels := s.profile.TrimWheels
	if cmd := strings.TrimSpace(trimWheels.UpCmd); cmd != "" {
		upCommand = cmd
	}
	if cmd := strings.TrimSpace(trimWheels.DownCmd); cmd != "" {
		downCommand = cmd
	}
	if trimWheels.Sensitivity != nil {
		sensitivity = *trimWheels.Sensitivity
	}
	if trimWheels.WindowMs != nil {
		windowMs = int64(*trimWheels.WindowMs)
	}

	if sensitivity < minimumTrimSensitivity {
		sensitivity = minimumTrimSensitivity
	}
	if windowMs < minimumTrimWindowMs {
		windowMs = minimumTrimWindowMs
	}

	return upCommand, downCommand, sensitivity, windowMs
}

func (s *xplaneService) trimPressed(command utilities.CommandRef, phase utilities.CommandPhase, ref interface{}) int {
	if phase == utilities.Phase_CommandEnd {
		buttonRef := ref.(string) // Convert ref to string (or your button identifier type)
		s.Logger.Debugf("Trim command: %v, Phase: %v, Button: %s", command, phase, buttonRef)

		upCommand, downCommand, sensitivity, windowMs := s.trimWheelConfig()

		var cmd pkg.Command
		switch buttonRef {
		case "up":
			cmd = pkg.Command{CommandStr: upCommand}
		case "down":
			cmd = pkg.Command{CommandStr: downCommand}
		default:
			s.Logger.Warningf("Unknown trim button reference: %s", buttonRef)
			return 0
		}

		if s.usesTolissTrimHold() {
			s.beginOrRefreshTolissTrimCommand(cmd.CommandStr)
			return 0
		}

		// depends on how quickly you turn the trim wheel, it will execute the command multiple times to trim faster
		now := time.Now()
		elapsed := now.Sub(s.lastTrimTime).Milliseconds()

		multiplier := minimumTrimSensitivity
		if !s.lastTrimTime.IsZero() {
			if elapsed < windowMs {
				multiplier = sensitivity - ((sensitivity - minimumTrimSensitivity) * float64(elapsed) / float64(windowMs))
				if multiplier < minimumTrimSensitivity {
					multiplier = minimumTrimSensitivity
				}
			} else {
				multiplier = minimumTrimSensitivity
			}
		}

		// log elapsed time and multiplier for debugging
		s.Logger.Infof("Trim command: %s, Elapsed: %d ms, Multiplier: %.1f, Sensitivity: %.1f, Window: %d ms", cmd.CommandStr, elapsed, multiplier, sensitivity, windowMs)
		for i := 0; i < int(multiplier); i++ {
			utilities.CommandOnce(utilities.FindCommand(cmd.CommandStr))
		}

		s.Logger.Debugf("Trim command executed: %s, Multiplier: %.1f", cmd.CommandStr, multiplier)
		s.lastTrimTime = now
	}
	return 0
}

func (s *xplaneService) usesTolissTrimHold() bool {
	if s.profile == nil || s.profile.Metadata == nil {
		return false
	}

	if strings.Contains(strings.ToLower(strings.TrimSpace(s.profile.Metadata.Name)), "toliss") {
		return true
	}

	for _, selector := range s.profile.Metadata.Selectors {
		if strings.Contains(strings.ToLower(selector), "toliss") {
			return true
		}
	}

	return false
}

func (s *xplaneService) beginOrRefreshTolissTrimCommand(cmdStr string) {
	cmd := utilities.FindCommand(cmdStr)
	if cmd == nil {
		s.Logger.Errorf("Trim command not found: %s", cmdStr)
		return
	}

	s.tolissTrimMu.Lock()
	defer s.tolissTrimMu.Unlock()

	if s.tolissTrimCmd != "" && s.tolissTrimCmd != cmdStr {
		s.endTolissTrimCommandLocked("Switching ToLiss trim direction")
	}

	if s.tolissTrimCmd == "" {
		s.Logger.Debugf("Beginning ToLiss trim command: %s", cmdStr)
		utilities.CommandBegin(cmd)
		s.tolissTrimCmd = cmdStr
	}

	s.tolissTrimInput = time.Now()
}

func (s *xplaneService) endTolissTrimCommandIfIdle() {
	s.tolissTrimMu.Lock()
	defer s.tolissTrimMu.Unlock()

	if s.tolissTrimCmd == "" || s.tolissTrimInput.IsZero() {
		return
	}

	if time.Since(s.tolissTrimInput) < tolissTrimIdleTimeout {
		return
	}

	s.endTolissTrimCommandLocked("Ending idle ToLiss trim command")
}

func (s *xplaneService) resetTolissTrimCommand() {
	s.tolissTrimMu.Lock()
	defer s.tolissTrimMu.Unlock()

	s.endTolissTrimCommandLocked("Resetting ToLiss trim command")
}

func (s *xplaneService) endTolissTrimCommandLocked(reason string) {
	if s.tolissTrimCmd == "" {
		s.tolissTrimInput = time.Time{}
		return
	}

	cmdStr := s.tolissTrimCmd
	s.tolissTrimCmd = ""
	s.tolissTrimInput = time.Time{}

	cmd := utilities.FindCommand(cmdStr)
	if cmd == nil {
		s.Logger.Errorf("Trim command not found while ending hold: %s", cmdStr)
		return
	}

	s.Logger.Debugf("%s: %s", reason, cmdStr)
	utilities.CommandEnd(cmd)
}

func (s *xplaneService) apPressed(command utilities.CommandRef, phase utilities.CommandPhase, ref interface{}) int {
	if phase == utilities.Phase_CommandEnd {
		buttonRef := ref.(string) // Convert ref to string (or your button identifier type)
		now := time.Now()

		s.mutex.Lock()
		defer s.mutex.Unlock()

		// Check if there's an existing timer for the button
		if timer, exists := s.clickTimers[buttonRef]; exists {
			// Double-click detected, cancel the timer and trigger double-click logic
			timer.Stop()
			delete(s.clickTimers, buttonRef)
			s.Logger.Debugf("Double-click detected for button: %s, timestamp: %s", buttonRef, now)
			s.handleClick(buttonRef, true)
			return 0
		}

		// Single-click detected; set a timer to delay action
		timer := time.AfterFunc(doubleClickThreshold, func() {
			s.mutex.Lock()
			defer s.mutex.Unlock()

			// Ensure the timer is not removed by a double-click
			if s.clickTimers[buttonRef] != nil {
				delete(s.clickTimers, buttonRef)
				s.Logger.Debugf("Single-click detected for button: %s, timestamp: %s", buttonRef, now)
				s.handleClick(buttonRef, false)
			}
		})

		// Store the timer in the map
		s.clickTimers[buttonRef] = timer
		s.lastClickTime[buttonRef] = now
	}

	return 0
}

func (s *xplaneService) getButtonCommands(ref string, doubleClick bool) []pkg.Command {
	if s.profile == nil || s.profile.Buttons == nil {
		return nil
	}

	var btn *pkg.ButtonProfile
	switch ref {
	case "hdg":
		btn = &s.profile.Buttons.HDG
	case "nav":
		btn = &s.profile.Buttons.NAV
	case "alt":
		btn = &s.profile.Buttons.ALT
	case "apr":
		btn = &s.profile.Buttons.APR
	case "vs":
		btn = &s.profile.Buttons.VS
	case "ap":
		btn = &s.profile.Buttons.AP
	case "rev":
		btn = &s.profile.Buttons.REV
	case "ias":
		btn = &s.profile.Buttons.IAS
	default:
		// Unknown button ref
		return nil
	}

	if btn == nil {
		return nil
	}

	if doubleClick {
		return btn.DoubleClick
	}
	return btn.SingleClick
}

func (s *xplaneService) handleClick(ref string, doubleClick bool) {
	s.cmdEventQueueMu.Lock()
	defer s.cmdEventQueueMu.Unlock()

	cmds := s.getButtonCommands(ref, doubleClick)
	if cmds != nil && len(cmds) > 0 {
		for _, cmd := range cmds {
			s.cmdEventQueue = append(s.cmdEventQueue, cmd.CommandStr)
		}
	} else {
		// Differentiating log message based on single/double click
		clickType := "Single-click"
		if doubleClick {
			clickType = "Double-click"
		}
		s.Logger.Warningf("%s detected for button: %s (no commands configured)", clickType, ref)
	}
}
