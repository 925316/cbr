#pragma once

#include "overlay/hotkey.hpp"
#include "overlay/hud.hpp"
#include "overlay/overlay_window.hpp"

#include <d3d11.h>
#include <functional>
#include <windows.h>

namespace cbr::core
{
	class dispatcher;
	class logger;
	class overlay_state_store;
}

namespace cbr::overlay
{
	// Owns the two overlay windows; UI thread only. No hidden message-only window:
	// hotkeys are registered at thread level and status arrives via PostThreadMessageW.
	class window_manager
	{
	public:
		window_manager(ID3D11Device* device, core::dispatcher& dispatcher, core::overlay_state_store* state_store, core::logger* logger = nullptr);
		window_manager(const window_manager&)            = delete;
		window_manager& operator=(const window_manager&) = delete;
		~window_manager();

		bool create_all(HINSTANCE instance);
		void destroy_all();

		HWND hud_wnd() const
		{
			return m_hud.hwnd();
		}
		HWND overlay_wnd() const
		{
			return m_overlay.hwnd();
		}

		hud& hud_window()
		{
			return m_hud;
		}
		overlay_window& overlay()
		{
			return m_overlay;
		}
		hotkey& hotkeys()
		{
			return m_hotkey;
		}

		void sync_overlay_to_game_window();

		void set_hotkey_callback(std::function<void()> callback);

		// Call when WM_APP+1 arrives on the UI thread queue.
		void handle_status_message(WPARAM wparam, LPARAM lparam);

		// Returns true on a rising edge; call every frame.
		bool poll_hotkey_edge();

		void notify_hotkey();

	private:
		void logf(const char* format, ...);

		bool find_game_window_rect(RECT& out) const;

		core::logger* m_logger = nullptr;
		core::dispatcher& m_dispatcher;
		hud m_hud;
		overlay_window m_overlay;
		hotkey m_hotkey;
		std::function<void()> m_hotkey_callback;

		RECT m_last_game_rect{};
		bool m_has_game_rect = false;
	};
}
