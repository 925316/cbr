#include "activities/common/input_simulator.hpp"

namespace
{
	WORD lookup_scan_code(WORD vk)
	{
		switch (vk)
		{
			case VK_UP:
				return 0x48;
			case VK_DOWN:
				return 0x50;
			case VK_LEFT:
				return 0x4B;
			case VK_RIGHT:
				return 0x4D;
			case VK_RETURN:
				return 0x1C;
			case VK_TAB:
				return 0x0F;
			default:
				return static_cast<WORD>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
		}
	}

	bool scan_code_is_extended(WORD vk)
	{
		switch (vk)
		{
			case VK_UP:
			case VK_DOWN:
			case VK_LEFT:
			case VK_RIGHT:
				return true;
			default:
				return false;
		}
	}

	void send_scan(WORD scan_code, bool extended, bool key_up)
	{
		INPUT input = {};
		input.type = INPUT_KEYBOARD;
		input.ki.wScan = scan_code;
		input.ki.dwFlags = KEYEVENTF_SCANCODE;
		if (extended)
			input.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
		if (key_up)
			input.ki.dwFlags |= KEYEVENTF_KEYUP;
		SendInput(1, &input, sizeof(INPUT));
	}
}

namespace cbr::core
{
	void input_simulator::tap_key(WORD vk, int tap_hold_ms, int tap_gap_ms)
	{
		WORD scan_code = lookup_scan_code(vk);
		bool extended = scan_code_is_extended(vk);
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