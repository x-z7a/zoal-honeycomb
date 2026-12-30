// The JSON the plugin exchanges with the configurator: src/types.h as written by
// src/config_api.cpp. Keep in step by hand; src/config_api_test.cpp fails when a
// field is missing here.

export namespace pkg {
	export interface Metadata {
		name?: string;
		description?: string;
		selectors?: string[];
	}
	export interface Command {
		command_str?: string;
	}
	export interface ButtonProfile {
		single_click?: Command[];
		double_click?: Command[];
	}
	export interface Buttons {
		hdg?: ButtonProfile;
		nav?: ButtonProfile;
		alt?: ButtonProfile;
		apr?: ButtonProfile;
		vs?: ButtonProfile;
		ap?: ButtonProfile;
		ias?: ButtonProfile;
		rev?: ButtonProfile;
	}
	export interface Dataref {
		dataref_str?: string;
		index?: number;
	}
	export interface KnobProfile {
		datarefs?: Dataref[];
		commands?: Command[];
	}
	export interface Knobs {
		ap_hdg?: KnobProfile;
		ap_vs?: KnobProfile;
		ap_alt?: KnobProfile;
		ap_ias?: KnobProfile;
		ap_crs?: KnobProfile;
	}
	export interface DatarefCondition {
		dataref_str?: string;
		index?: number;
		operator?: string;
		threshold?: number;
	}
	export interface LEDProfile {
		datarefs?: DatarefCondition[];
		condition?: string;
	}
	export interface Leds {
		hdg?: LEDProfile;
		nav?: LEDProfile;
		alt?: LEDProfile;
		apr?: LEDProfile;
		vs?: LEDProfile;
		ap?: LEDProfile;
		ias?: LEDProfile;
		rev?: LEDProfile;
		gear?: LEDProfile;
		master_warn?: LEDProfile;
		master_caution?: LEDProfile;
		fire?: LEDProfile;
		oil_low_pressure?: LEDProfile;
		fuel_low_pressure?: LEDProfile;
		anti_ice?: LEDProfile;
		eng_starter?: LEDProfile;
		apu?: LEDProfile;
		vacuum?: LEDProfile;
		hydro_low_pressure?: LEDProfile;
		aux_fuel_pump?: LEDProfile;
		parking_brake?: LEDProfile;
		volt_low?: LEDProfile;
		doors?: LEDProfile;
	}
	export interface DataProfile {
		datarefs?: Dataref[];
		value?: number;
	}
	export interface Data {
		ap_alt_step?: DataProfile;
		ap_vs_step?: DataProfile;
		ap_ias_step?: DataProfile;
		double_click_threshold_ms?: DataProfile;
	}
	export interface TrimWheels {
		up_cmd?: string;
		down_cmd?: string;
		sensitivity?: number;
		window_ms?: number;
	}
	export interface ConditionProfile {
		datarefs?: DatarefCondition[];
		condition?: string;
	}
	export interface Conditions {
		bus_voltage?: ConditionProfile;
		retractable_gear?: ConditionProfile;
	}
	export interface Profile {
		metadata?: Metadata;
		buttons?: Buttons;
		knobs?: Knobs;
		leds?: Leds;
		data?: Data;
		trim_wheels?: TrimWheels;
		conditions?: Conditions;
	}
}

export namespace profilestore {
	export interface Status {
		profilesDir: string;
		userProfilesDir: string;
		profilesCount: number;
		loadError: string;
		parseErrors: number;
	}
	export interface ActiveProfile {
		file: string;
		name: string;
	}
}
