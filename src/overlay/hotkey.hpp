#pragma once

#include <atomic>
#include <string>
#include <windows.h>

namespace cbr::overlay
{
	constexpr UINT g_hotkey_id = 2001;
	constexpr UINT g_hotkey_vk = VK_F5;

	// Two channels: RegisterHotKey, plus a poll fallback in case the game swallows WM_HOTKEY.
	class hotkey
	{
	public:
		bool apply();
		void release();
		bool registered() const
		{
			return m_registered;
		}

		bool poll_edge();
		bool try_acquire_press()
		{
			return !m_key_down.exchange(true, std::memory_order_acq_rel);
		}

		static bool is_valid_vk(UINT vk);
		static std::string key_name(UINT vk);

	private:
		bool m_registered = false;
		std::atomic<bool> m_key_down{false}; // shared by both channels to avoid double trigger
	};
}
