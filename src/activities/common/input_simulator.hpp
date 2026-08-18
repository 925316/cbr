#pragma once

#include <windows.h>

namespace cbr::core
{
	// Games read scan codes, not virtual key codes.
	class input_simulator
	{
	public:
		void tap_key(WORD vk, int tap_hold_ms, int tap_gap_ms);
		void scan_down(WORD scan_code, bool extended);
		void scan_up(WORD scan_code, bool extended);
	};
}
