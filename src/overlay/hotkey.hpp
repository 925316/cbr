#pragma once

#include <atomic>
#include <string>
#include <windows.h>

namespace cbr::overlay
{
	constexpr UINT g_hotkey_id = 2001;
	constexpr UINT g_hotkey_vk = VK_F5; // fixed, no rebind UI

	// Dual-channel hotkey: RegisterHotKey (preferred) plus a poll fallback for
	// when the game or the driver swallows WM_HOTKEY. Registration is thread-level
	// (hwnd = nullptr), so WM_HOTKEY lands in the owning thread's message queue.
	class hotkey
	{
	public:
		bool apply();
		void release();
		bool registered() const
		{
			return m_registered;
		}

		// Poll channel: rising edge of the shared key-down state. Every frame it
		// both resets the acquire latch on release and acquires it on press, so
		// it is the single place that keeps the shared state in sync even when
		// WM_HOTKEY is swallowed by the game.
		bool poll_edge();
		// WM_HOTKEY channel: atomically acquire the shared press. Returns true
		// only for the first consumer; a poll channel that already claimed this
		// press makes the later WM_HOTKEY return false (and vice versa).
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
