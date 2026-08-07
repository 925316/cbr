#pragma once

namespace cbr::core
{
	class screen_capture;
	class runtime_control;
	class overlay_preferences;
	class logger;
	class status_sink;
	class overlay_state_store;
	class input_simulator;

	// Dependency injection bundle handed to every activity constructor
	// Dependency injection bundle handed to every activity constructor.
	// Members-only aggregate; optional dependencies may be null, required ones
	// must be non-null by the time an activity runs.
	// null, required ones must be non-null by the time an activity runs.
	struct activity_context
	{
		screen_capture*      capture     = nullptr; // required: capture frames
		runtime_control*     runtime     = nullptr; // required: read running / stop_requested (read-only)
		overlay_preferences* preferences = nullptr; // required: read overlay_enabled
		logger*              log         = nullptr; // optional: detailed diagnostics
		status_sink*         sink        = nullptr; // optional: short status text (about 9 chars)
		overlay_state_store* overlay     = nullptr; // required: publish drawing snapshots
		input_simulator*     input       = nullptr; // required: send keys
	};
} // namespace cbr::core