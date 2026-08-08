#pragma once

#include <windows.h>

namespace cbr::core
{
	// SendInput scan-code level inputs. Games read scan codes, not virtual key codes.
	class input_simulator
	{
	public:
		// Scan-code level key tap: key_down + Sleep(tap_hold_ms) + key_up + Sleep(tap_gap_ms).
		void tap_key(WORD vk, int tap_hold_ms, int tap_gap_ms);
		// Raw scan code press / release.
		void scan_down(WORD scan_code, bool extended);
		void scan_up(WORD scan_code, bool extended);
	};
}
