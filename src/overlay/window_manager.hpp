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
	// Owns the two overlay windows (HUD + game overlay): registers the window
	// classes, creates them, and syncs the overlay to the game window every
	// frame (UI thread only). No hidden message-only window is needed: hotkeys
	// are registered at thread level and status messages arrive via
	// PostThreadMessageW on the UI thread queue.
	class window_manager
	{
	public:
		window_manager(ID3D11Device* device, cbr::core::dispatcher& dispatcher, cbr::core::overlay_state_store* state_store, cbr::core::logger* logger = nullptr);
		window_manager(const window_manager&)            = delete;
		window_manager& operator=(const window_manager&) = delete;
		~window_manager();

		bool create_all(HINSTANCE instance); // create HUD + overlay + init their renderers
		void destroy_all();                  // destroy all HWNDs (UI thread)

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

		// Follow the game window with the overlay (5.8). Call every frame.
		void sync_overlay_to_game_window();

		// Invoked on the UI thread when the hotkey fires (channel 1 or 2).
		void set_hotkey_callback(std::function<void()> callback);

		// Called from the message loop when WM_APP+1 arrives on the UI thread queue.
		void handle_status_message(WPARAM wparam, LPARAM lparam);

		// Poll fallback: call every frame; returns true on a rising edge.
		bool poll_hotkey_edge();

		// Fires the hotkey callback (channel 1 or 2).
		void notify_hotkey();

	private:
		void logf(const char* format, ...);

		// 5.9 find_window_rect_by_exe: visible, not hud/overlay, no owner,
		// >=100x100, process exe name matches "GTA5*.exe" case-insensitively.
		bool find_game_window_rect(RECT& out) const;

		cbr::core::logger* m_logger = nullptr;
		cbr::core::dispatcher& m_dispatcher;
		hud m_hud;
		overlay_window m_overlay;
		hotkey m_hotkey;
		std::function<void()> m_hotkey_callback;

		RECT m_last_game_rect{};
		bool m_has_game_rect = false;
	};
}
