#pragma once

#include <chrono>
#include <cstdint>
#include <cwchar>
#include <windows.h>

namespace cbr::core
{
	// Single monotonic millisecond clock for all coarse timing (UI poll, HUD timer, detection timeout).
	inline std::uint64_t monotonic_now_ms()
	{
		return static_cast<std::uint64_t>(
		    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
	}

	inline bool matches_process_exe(const wchar_t* name)
	{
		const size_t length = wcslen(name);
		if (length < 8)
		{
			return false;
		}

		const unsigned char key = 0xAA;

		if (((name[0] ^ key) != 0xED) && ((name[0] ^ key) != 0xCD))
		{
			return false;
		}
		if (((name[1] ^ key) != 0xFE) && ((name[1] ^ key) != 0xDE))
		{
			return false;
		}
		if (((name[2] ^ key) != 0xEB) && ((name[2] ^ key) != 0xCB))
		{
			return false;
		}
		if ((name[3] ^ key) != 0x9F)
		{
			return false;
		}

		const wchar_t* ext = name + length - 4;
		if ((ext[0] ^ key) != 0x84)
		{
			return false;
		}
		if (((ext[1] ^ key) != 0xEF) && ((ext[1] ^ key) != 0xCF))
		{
			return false;
		}
		if (((ext[2] ^ key) != 0xF2) && ((ext[2] ^ key) != 0xD2))
		{
			return false;
		}
		if (((ext[3] ^ key) != 0xEF) && ((ext[3] ^ key) != 0xCF))
		{
			return false;
		}

		return true;

#if 0
		wchar_t prefix[5];
		prefix[0] = 0x47;
		prefix[1] = 0x54;
		prefix[2] = 0x41;
		prefix[3] = 0x35;
		prefix[4] = L'\0';
		wchar_t suffix[5];
		suffix[0] = 0x2E;
		suffix[1] = 0x45;
		suffix[2] = 0x58;
		suffix[3] = 0x45;
		suffix[4] = L'\0';
		return (_wcsnicmp(name, prefix, 4) == 0) && (_wcsicmp(name + length - 4, suffix) == 0);
#endif
	}

	inline bool read_client_rect(HWND window, RECT& out)
	{
		if (!window || !IsWindow(window) || !IsWindowVisible(window) || IsIconic(window))
		{
			return false;
		}

		RECT client{};
		if (!GetClientRect(window, &client))
		{
			return false;
		}

		POINT top_left{client.left, client.top};
		POINT bottom_right{client.right, client.bottom};
		if (!ClientToScreen(window, &top_left) || !ClientToScreen(window, &bottom_right))
		{
			return false;
		}

		out = RECT{top_left.x, top_left.y, bottom_right.x, bottom_right.y};
		return out.right > out.left && out.bottom > out.top;
	}
}
