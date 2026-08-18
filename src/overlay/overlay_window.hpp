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
		explicit overlay_window(ID3D11Device* device, core::overlay_state_store* state_store, core::logger* logger = nullptr);
		overlay_window(const overlay_window&)            = delete;
		overlay_window& operator=(const overlay_window&) = delete;
		~overlay_window();

		bool create(HINSTANCE instance, int width, int height);
		void destroy();

		bool sync_to_game_rect(const RECT& game_client_rect);

		// Transparent frames keep DWM hit-testing click-through; call every frame.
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
		core::overlay_state_store* m_state_store = nullptr;
		core::logger* m_logger                   = nullptr;
		HWND m_hwnd                              = nullptr;
		DWORD m_last_draw_log_ms                 = 0;
	};
}
