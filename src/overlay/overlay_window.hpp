#pragma once

#include "core/overlay_state_store.hpp"
#include "overlay/renderer.hpp"

#include <d3d11.h>
#include <windows.h>

namespace cbr::overlay
{
	class overlay_window
	{
	public:
		explicit overlay_window(ID3D11Device* device, cbr::core::overlay_state_store* state_store, cbr::core::logger* logger = nullptr);
		overlay_window(const overlay_window&)            = delete;
		overlay_window& operator=(const overlay_window&) = delete;
		~overlay_window();

		bool create(HINSTANCE instance, int width, int height);
		void destroy();

		// Follow the game window: move/resize the overlay to match the game
		// client rect and resize the swap chain when needed. Returns true when
		// the overlay is visible over a live game window.
		bool sync_to_game_rect(const RECT& game_client_rect);

		// Render a fully transparent frame so DWM treats the overlay as
		// click-through (DComp hit-testing follows the composed alpha).
		// Call every frame once the overlay is visible.
		bool draw_frame();

		HWND hwnd() const
		{
			return m_hwnd;
		}
		renderer& overlay_renderer()
		{
			return m_renderer;
		}

	private:
		renderer m_renderer;
		cbr::core::overlay_state_store* m_state_store = nullptr;
		cbr::core::logger* m_logger                   = nullptr;
		HWND m_hwnd                                   = nullptr;
		DWORD m_last_draw_log_ms                      = 0;
	};
}
