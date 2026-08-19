#pragma once

#include "core/frame.hpp"

#include <windows.h>

namespace cbr::core
{
	class screen_capture
	{
	public:
		bool find_target_window();
		bool client_rect(RECT& rect) const;
		bool capture_frame(frame& out, const RECT* region = nullptr) const;
		bool capture_frame_cached() const;
		// Most recent full-window capture, shared by all modules in one poll; nullptr until one exists.
		const frame* latest_full_frame() const;

	private:
		void clear_target_window();
		bool capture_into(frame& out, const RECT* region, bool cache) const;
		bool m_has_client_rect = false;
		RECT m_client_rect{};
		mutable frame m_latest_full{};
		mutable bool m_has_latest_full = false;
	};
}
