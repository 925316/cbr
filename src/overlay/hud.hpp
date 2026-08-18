#pragma once

#include "overlay/hotkey.hpp"
#include "overlay/renderer.hpp"

#include <string>
#include <windows.h>

struct ImFont;

namespace cbr::overlay
{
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

		bool draw_frame();

		LRESULT handle_message(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam);

		HWND hwnd() const
		{
			return m_hwnd;
		}
		renderer& hud_renderer()
		{
			return m_renderer;
		}

		// Called from the Worker thread via dispatcher; category is a two-letter module code or "N/A", behavior a two-letter state code.
		void set_status(std::string category, std::string behavior);
		void set_behavior(std::string behavior);
		void set_timer_text(std::string text);
		void set_finished();
		void clear_running_state();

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
		std::string m_category;
		std::string m_behavior;
		std::string m_timer_text;
		bool m_finished = false;
	};
}
