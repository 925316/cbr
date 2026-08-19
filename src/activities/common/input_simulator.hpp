#pragma once

#include <windows.h>

namespace cbr::core
{
	namespace scan
	{
		inline constexpr WORD up    = 0x48;
		inline constexpr WORD down  = 0x50;
		inline constexpr WORD left  = 0x4B;
		inline constexpr WORD right = 0x4D;
		inline constexpr WORD enter = 0x1C;
		inline constexpr WORD tab   = 0x0F;

		// Arrow keys carry the KEYEVENTF_EXTENDEDKEY flag.
		inline bool is_extended(WORD scan_code)
		{
			return scan_code == up || scan_code == down || scan_code == left || scan_code == right;
		}
	}

	// Games read scan codes, not virtual key codes.
	class input_simulator
	{
	public:
		void tap_key(WORD vk, int tap_hold_ms, int tap_gap_ms);
		void tap_scan(WORD scan_code, bool extended, int tap_hold_ms, int tap_gap_ms);
		void scan_down(WORD scan_code, bool extended);
		void scan_up(WORD scan_code, bool extended);
	};
}
