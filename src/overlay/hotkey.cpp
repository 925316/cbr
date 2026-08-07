#include "overlay/hotkey.hpp"

#include <array>

namespace cbr::overlay
{
	bool hotkey::apply()
	{
		UnregisterHotKey(nullptr, g_hotkey_id);
		// Thread-level registration: the message lands in the UI thread queue.
		m_registered = RegisterHotKey(nullptr, g_hotkey_id, MOD_NOREPEAT, g_hotkey_vk) != FALSE;
		m_key_down   = (GetAsyncKeyState(g_hotkey_vk) & 0x8000) != 0; // seed edge, avoid trigger on startup
		return m_registered;
	}

	void hotkey::release()
	{
		UnregisterHotKey(nullptr, g_hotkey_id);
		m_registered = false;
		m_key_down   = false;
	}

	bool hotkey::poll_edge()
	{
		if (!is_valid_vk(g_hotkey_vk))
		{
			return false;
		}
		const bool down     = (GetAsyncKeyState(g_hotkey_vk) & 0x8000) != 0;
		const bool was_down = m_key_down.exchange(down);
		return down && !was_down; // rising edge
	}

	bool hotkey::is_valid_vk(UINT vk)
	{
		if (vk < 8 || vk > VK_F24)
		{
			return false;
		}
		if (vk >= VK_LBUTTON && vk <= VK_XBUTTON2)
		{
			return false; // mouse buttons
		}
		if (vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU)
		{
			return false;
		}
		return true;
	}

	std::string hotkey::key_name(UINT vk)
	{
		if (vk >= VK_F1 && vk <= VK_F24)
		{
			return "F" + std::to_string(vk - VK_F1 + 1);
		}
		if (vk >= 'A' && vk <= 'Z')
		{
			return std::string(1, static_cast<char>(vk));
		}
		if (vk >= '0' && vk <= '9')
		{
			return std::string(1, static_cast<char>(vk));
		}
		if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9)
		{
			return "N" + std::to_string(vk - VK_NUMPAD0);
		}

		static const std::array<std::pair<UINT, const char*>, 16> specials{{
		    {VK_BACK, "Backspace"},
		    {VK_TAB, "Tab"},
		    {VK_RETURN, "Enter"},
		    {VK_ESCAPE, "Esc"},
		    {VK_SPACE, "Space"},
		    {VK_PRIOR, "PgUp"},
		    {VK_NEXT, "PgDn"},
		    {VK_END, "End"},
		    {VK_HOME, "Home"},
		    {VK_LEFT, "Left"},
		    {VK_UP, "Up"},
		    {VK_RIGHT, "Right"},
		    {VK_DOWN, "Down"},
		    {VK_INSERT, "Ins"},
		    {VK_DELETE, "Del"},
		    {VK_CAPITAL, "Caps"},
		}};
		for (const auto& [key, name] : specials)
		{
			if (vk == static_cast<UINT>(key))
			{
				return name;
			}
		}
		return "K" + std::to_string(vk);
	}
}
