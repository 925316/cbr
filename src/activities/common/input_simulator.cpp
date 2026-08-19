#include "activities/common/input_simulator.hpp"

namespace
{
	WORD lookup_scan_code(WORD vk)
	{
		switch (vk)
		{
		case VK_UP: return cbr::core::scan::up;
		case VK_DOWN: return cbr::core::scan::down;
		case VK_LEFT: return cbr::core::scan::left;
		case VK_RIGHT: return cbr::core::scan::right;
		case VK_RETURN: return cbr::core::scan::enter;
		case VK_TAB: return cbr::core::scan::tab;
		default: return static_cast<WORD>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
		}
	}

	bool scan_code_is_extended(WORD vk)
	{
		return cbr::core::scan::is_extended(lookup_scan_code(vk));
	}

	void send_scan(WORD scan_code, bool extended, bool key_up)
	{
		INPUT input      = {};
		input.type       = INPUT_KEYBOARD;
		input.ki.wScan   = scan_code;
		input.ki.dwFlags = KEYEVENTF_SCANCODE;
		if (extended)
		{
			input.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
		}
		if (key_up)
		{
			input.ki.dwFlags |= KEYEVENTF_KEYUP;
		}
		SendInput(1, &input, sizeof(INPUT));
	}
}

namespace cbr::core
{
	void input_simulator::tap_key(WORD vk, int tap_hold_ms, int tap_gap_ms)
	{
		tap_scan(lookup_scan_code(vk), scan_code_is_extended(vk), tap_hold_ms, tap_gap_ms);
	}

	void input_simulator::tap_scan(WORD scan_code, bool extended, int tap_hold_ms, int tap_gap_ms)
	{
		scan_down(scan_code, extended);
		Sleep(tap_hold_ms);
		scan_up(scan_code, extended);
		Sleep(tap_gap_ms);
	}

	void input_simulator::scan_down(WORD scan_code, bool extended)
	{
		send_scan(scan_code, extended, false);
	}

	void input_simulator::scan_up(WORD scan_code, bool extended)
	{
		send_scan(scan_code, extended, true);
	}
}
