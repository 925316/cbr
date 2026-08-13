#pragma once

#include "overlay/hotkey.hpp"
#include "overlay/renderer.hpp"

#include <string>
#include <windows.h>

struct ImFont;

namespace cbr::overlay
{
	// Main HUD window: a single status line ("N/A F5" idle, "SR DN 1.3s" running,
	// "N/A SR 16.3s" finished) drawn by imgui over a translucent rounded panel.
	class hud
	{
	public:
		hud(ID3D11Device* device, core::logger* logger = nullptr);
		hud(const hud&)            = delete;
		hud& operator=(const hud&) = delete;
		~hud();

		bool create(HINSTANCE instance);
		void destroy();
		void show();

		// Called from the render loop every frame: returns true when rendered.
		bool draw_frame();

		// Window message handler for the HUD WndProc; drives imgui input.
		LRESULT handle_message(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam);

		HWND hwnd() const
		{
			return m_hwnd;
		}
		renderer& hud_renderer()
		{
			return m_renderer;
		}

		// Called by session_runner (Worker thread) via dispatcher / UI thread.
		// Sets the status line content. category is a two-letter module code
		// ("SL", "SR", ...) or "N/A"; behavior is a two-letter state code.
		void set_status(std::string category, std::string behavior);
		void set_behavior(std::string behavior); // running-state code only, keeps the category
		void set_timer_text(std::string text);
		void set_finished(); // lock the finished line (keeps category + timer)
		void clear_running_state();

		// Whether a real module category (two-letter code, not "N/A") is set.
		bool has_category() const
		{
			return !m_category.empty() && m_category != "N/A";
		}

	private:
		void draw_status_line(ImFont* status_font, ImFont* timer_font);
		RECT monitor_rect(HWND hwnd) const;
		RECT clamped_position(int width, int height) const;
		void logf(const char* format, ...);

		renderer m_renderer;
		HWND m_hwnd    = nullptr;
		bool m_created = false;

		core::logger* m_logger = nullptr;
		std::string m_category;   // two-letter module code or "N/A"
		std::string m_behavior;   // module behavior code, possibly empty
		std::string m_timer_text; // "1.3s" etc, empty when not timing
		bool m_finished = false;  // finished line locked: "N/A <category> <timer>"
	};
}
