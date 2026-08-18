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
		// The most recent full-window capture, cached so a detection poll can
		// run every module against the same frame (spec 12.4: one poll, one
		// StretchBlt). Nullptr when no full capture succeeded yet.
		const frame* latest_full_frame() const;
		void clear_target_window(); // drop the cached window handle

	private:
		bool m_has_client_rect = false;
		RECT m_client_rect{};
		mutable frame m_latest_full{}; // written by capture_frame(region==nullptr)
		mutable bool m_has_latest_full = false;
	};
}
