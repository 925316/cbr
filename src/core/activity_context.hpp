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

	struct activity_context
	{
		screen_capture* capture          = nullptr; // required
		runtime_control* runtime         = nullptr; // required, read-only
		overlay_preferences* preferences = nullptr; // required
		logger* log                      = nullptr; // optional
		status_sink* sink                = nullptr; // optional: status text limited to about 9 chars
		overlay_state_store* overlay     = nullptr; // required
		input_simulator* input           = nullptr; // required
	};
} // namespace cbr::core
