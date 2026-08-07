#pragma once

#include "core/frame.hpp"

#include <windows.h>

namespace cbr::core
{
	class screen_capture
	{
	public:
		bool find_target_window();
		bool client_rect(RECT& rect) const; // last known client rect (screen coords)
		bool capture_frame(frame& out, const RECT* region = nullptr) const;
		void clear_target_window(); // drop the cached window handle

	private:
		HWND m_window          = nullptr;
		bool m_has_client_rect = false;
		RECT m_client_rect{};
	};
}
