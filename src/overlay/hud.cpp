#include "overlay/hud.hpp"

#include "core/logger.hpp"
#include "overlay/hotkey.hpp"

#include <algorithm>
#include <cstdarg>
#include <imgui_internal.h>

namespace cbr::overlay
{
	namespace
	{
		constexpr wchar_t hud_class_name[] = L"cbr_hud_window";
		constexpr int hud_margin           = 18;

		LRESULT CALLBACK hud_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam)
		{
			auto* self = reinterpret_cast<hud*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
			if (self)
			{
				return self->handle_message(hwnd, message, wparam, lparam);
			}
			return DefWindowProcW(hwnd, message, wparam, lparam);
		}
	}

	hud::hud(ID3D11Device* device, core::logger* logger) :
	    m_renderer(device, logger),
	    m_logger(logger)
	{
	}

	hud::~hud()
	{
		destroy();
	}

	bool hud::create(HINSTANCE instance)
	{
		WNDCLASSEXW window_class{};
		window_class.cbSize        = sizeof(window_class);
		window_class.lpfnWndProc   = hud_proc;
		window_class.hInstance     = instance;
		window_class.lpszClassName = hud_class_name;
		if (!RegisterClassExW(&window_class) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
		{
			return false;
		}

		constexpr int init_width  = 320;
		constexpr int init_height = 52;
		const RECT pos            = clamped_position(init_width, init_height);
		// WS_EX_LAYERED is required for DComp hit-testing: DWM decides
		// click-through from the composed alpha, and WM_NCHITTEST is ignored
		// for composition windows. HUD stays interactive (draggable), so no
		// WS_EX_TRANSPARENT here.
		m_hwnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, hud_class_name, L"cbr hud", WS_POPUP, pos.left, pos.top, init_width, init_height, nullptr, nullptr, instance, nullptr);
		if (!m_hwnd)
		{
			return false;
		}
		SetWindowLongPtrW(m_hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
		// Force topmost right away: DComp overlays hide behind other windows
		// unless they own the top of the z-order.
		SetWindowPos(m_hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
		if (!m_renderer.init(m_hwnd, init_width, init_height))
		{
			destroy();
			return false;
		}
		show();
		m_created = true;
		return true;
	}

	void hud::destroy()
	{
		m_created = false;
		if (m_hwnd)
		{
			SetWindowLongPtrW(m_hwnd, GWLP_USERDATA, 0);
			DestroyWindow(m_hwnd);
			m_hwnd = nullptr;
		}
	}

	void hud::show()
	{
		if (m_hwnd)
		{
			ShowWindow(m_hwnd, SW_SHOWNOACTIVATE);
		}
	}

	void hud::set_status(std::string category, std::string behavior)
	{
		m_category = std::move(category);
		m_behavior = std::move(behavior);
		m_finished = false; // a new task started
	}

	void hud::set_behavior(std::string behavior)
	{
		m_behavior = std::move(behavior);
		m_finished = false; // a new task started
	}

	void hud::set_timer_text(std::string text)
	{
		m_timer_text = std::move(text);
	}

	void hud::set_finished()
	{
		m_finished = true; // keep category + timer on the finished line
	}

	void hud::clear_running_state()
	{
		m_category.clear();
		m_behavior.clear();
		m_timer_text.clear();
		m_finished = false;
	}

	bool hud::draw_frame()
	{
		if (!m_created || !m_hwnd)
		{
			return false;
		}

		m_renderer.begin_frame();

		ImGuiIO& io         = ImGui::GetIO();
		ImFont* status_font = m_renderer.status_font();
		ImFont* timer_font  = m_renderer.timer_font();

		// The bubble window fills the client area at (0,0); screen position is
		// owned by the Win32 window (set once at creation). Auto-resize lets
		// imgui measure the content and draw the translucent panel.
		ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
		ImGui::SetNextWindowBgAlpha(0.5f);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 8.0f);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
		ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 6.0f));

		bool bubble_open = ImGui::Begin("hud", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize);
		if (bubble_open)
		{
			draw_status_line(status_font, timer_font);
		}
		// Capture while the bubble window is still the current window:
		// GetWindowSize() after End() returns garbage because the window
		// stack has already been popped. IsWindowHovered() is equally
		// context-bound, so grab both before the pop.
		const ImVec2 content_size = ImGui::GetWindowSize();
		const bool bubble_hovered = ImGui::IsWindowHovered();
		ImGui::End();
		ImGui::PopStyleVar(3);

		// Drag: move the Win32 window while the bubble is grabbed.
		if (bubble_hovered && ImGui::IsMouseDragging(ImGuiMouseButton_Left))
		{
			RECT current{};
			GetWindowRect(m_hwnd, &current);
			const int cur_left   = static_cast<int>(current.left);
			const int cur_top    = static_cast<int>(current.top);
			const int new_x      = cur_left + static_cast<int>(io.MouseDelta.x);
			const int new_y      = cur_top + static_cast<int>(io.MouseDelta.y);
			const RECT mon       = monitor_rect(m_hwnd);
			const int mon_left   = static_cast<int>(mon.left);
			const int mon_top    = static_cast<int>(mon.top);
			const int mon_right  = static_cast<int>(mon.right);
			const int mon_bottom = static_cast<int>(mon.bottom);
			const int win_w      = static_cast<int>(current.right - current.left);
			const int win_h      = static_cast<int>(current.bottom - current.top);
			const int left       = std::max(mon_left, std::min(new_x, mon_right - win_w));
			const int top        = std::max(mon_top, std::min(new_y, mon_bottom - win_h));
			SetWindowPos(m_hwnd, HWND_TOPMOST, left, top, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
		}

		// Keep the Win32 window large enough for the auto-resized bubble.
		// Grow-only by design: CalcWindowAutoFitSize() clamps the imgui window
		// to the viewport WorkSize, and WorkSize follows the Win32 client rect.
		// Shrinking the host window therefore feeds back into that clamp and
		// collapses the bubble into a sliver (observed as 96x7 with the text
		// clipped away). The transparent host area around a smaller bubble is
		// invisible and click-through, so keeping slack is harmless.
		const int cw = static_cast<int>(content_size.x + 0.5f);
		const int ch = static_cast<int>(content_size.y + 0.5f);
		RECT window_rect{};
		GetWindowRect(m_hwnd, &window_rect);
		const int win_w      = window_rect.right - window_rect.left;
		const int win_h      = window_rect.bottom - window_rect.top;
		const bool need_grow = (cw > win_w || ch > win_h);
		if (need_grow)
		{
			const int grow_w   = ImMax(cw, win_w);
			const int grow_h   = ImMax(ch, win_h);
			const int center_x = window_rect.left + win_w / 2;
			const int center_y = window_rect.top + win_h / 2;
			SetWindowPos(m_hwnd, HWND_TOPMOST, center_x - grow_w / 2, center_y - grow_h / 2, grow_w, grow_h, SWP_NOACTIVATE);
			m_renderer.resize_buffers(grow_w, grow_h);
		}

		m_renderer.render();
		return true;
	}

	void hud::draw_status_line(ImFont* status_font, ImFont* timer_font)
	{
		const bool idle     = m_category.empty() && m_behavior.empty() && m_timer_text.empty();
		const bool finished = m_finished; // finished line locked: "N/A <category> <timer>"
		const bool running  = !idle && !finished;

		if (idle)
		{
			// Idle: "N/A F5"
			ImGui::TextColored(ImVec4(210.0f / 255.0f, 220.0f / 255.0f, 230.0f / 255.0f, 1.0f), "N/A");
			ImGui::SameLine();
			ImGui::TextColored(ImVec4(120.0f / 255.0f, 135.0f / 255.0f, 150.0f / 255.0f, 1.0f),
			    "%s",
			    hotkey::key_name(g_hotkey_vk).c_str());
		}
		else if (running)
		{
			// Running: "<category> <behavior?> <timer>"; behavior code is omitted
			// until modules define it.
			ImGui::TextColored(ImVec4(210.0f / 255.0f, 220.0f / 255.0f, 230.0f / 255.0f, 1.0f),
			    "%s%s%s",
			    m_category.c_str(),
			    m_behavior.empty() ? "" : " ",
			    m_behavior.c_str());
			if (timer_font)
			{
				ImGui::SameLine();
				ImGui::PushFont(timer_font);
				ImGui::TextColored(ImVec4(1.0f, 1.0f, 1.0f, 1.0f), " %s", m_timer_text.c_str());
				ImGui::PopFont();
			}
		}
		else
		{
			// Finished: "N/A <category> <timer>"
			ImGui::TextColored(ImVec4(210.0f / 255.0f, 220.0f / 255.0f, 230.0f / 255.0f, 1.0f), "N/A %s", m_category.c_str());
			if (timer_font)
			{
				ImGui::SameLine();
				ImGui::PushFont(timer_font);
				ImGui::TextColored(ImVec4(1.0f, 1.0f, 1.0f, 1.0f), " %s", m_timer_text.c_str());
				ImGui::PopFont();
			}
		}
	}

	void hud::logf(const char* format, ...)
	{
		if (!m_logger)
		{
			return;
		}
		char buffer[512]{};
		va_list args;
		va_start(args, format);
		vsnprintf(buffer, sizeof(buffer), format, args);
		va_end(args);
		m_logger->log(buffer);
	}

	RECT hud::monitor_rect(HWND hwnd) const
	{
		MONITORINFO monitor_info{};
		monitor_info.cbSize = sizeof(monitor_info);
		// Nearest monitor: for a newly created window this is the primary
		// one; after a drag it is the monitor the window sits on.
		HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
		if (mon && GetMonitorInfoW(mon, &monitor_info))
		{
			return monitor_info.rcMonitor;
		}
		// Fallback: the primary screen sits at the virtual origin.
		RECT fallback{};
		fallback.left   = 0;
		fallback.top    = 0;
		fallback.right  = GetSystemMetrics(SM_CXSCREEN);
		fallback.bottom = GetSystemMetrics(SM_CYSCREEN);
		return fallback;
	}

	RECT hud::clamped_position(int width, int height) const
	{
		// Top-center of the monitor, keeping the same distance from the top
		// edge as before. Never center on the virtual desktop: it spans all
		// monitors and can land the window at the edge of a secondary one.
		const RECT mon           = monitor_rect(m_hwnd);
		const int monitor_left   = static_cast<int>(mon.left);
		const int monitor_top    = static_cast<int>(mon.top);
		const int monitor_width  = static_cast<int>(mon.right - mon.left);
		const int monitor_height = static_cast<int>(mon.bottom - mon.top);

		int left = monitor_left + (monitor_width - width) / 2;
		int top  = monitor_top + 50;

		// Clamp to the monitor with a margin on every side.
		left = std::max(monitor_left + hud_margin, std::min(left, monitor_left + monitor_width - width - hud_margin));
		top  = std::max(monitor_top + hud_margin, std::min(top, monitor_top + monitor_height - height - hud_margin));
		return RECT{left, top, left + width, top + height};
	}

	LRESULT hud::handle_message(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam)
	{
		switch (message)
		{
		case WM_NCHITTEST: return HTCLIENT; // whole panel is draggable
		case WM_DESTROY: m_created = false; return 0;
		default: break;
		}
		if (m_renderer.wnd_proc(message, wparam, lparam))
		{
			return 0; // imgui consumed it
		}
		return DefWindowProcW(hwnd, message, wparam, lparam);
	}
}
