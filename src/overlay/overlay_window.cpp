#include "overlay/overlay_window.hpp"

#include "core/logger.hpp"

#include <imgui.h>

namespace cbr::overlay
{
	namespace
	{
		constexpr wchar_t overlay_class_name[] = L"CbrOverlayWindow";

		LRESULT CALLBACK overlay_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam)
		{
			switch (message)
			{
			case WM_NCHITTEST: return HTTRANSPARENT; // click-through
			default: break;
			}
			return DefWindowProcW(hwnd, message, wparam, lparam);
		}
	}

	overlay_window::overlay_window(ID3D11Device* device, core::overlay_state_store* state_store, core::logger* logger) :
	    m_renderer(device, logger),
	    m_state_store(state_store),
	    m_logger(logger)
	{
	}

	overlay_window::~overlay_window()
	{
		destroy();
	}

	bool overlay_window::create(HINSTANCE instance, int width, int height)
	{
		WNDCLASSEXW window_class{};
		window_class.cbSize        = sizeof(window_class);
		window_class.lpfnWndProc   = overlay_proc;
		window_class.hInstance     = instance;
		window_class.lpszClassName = overlay_class_name;
		if (!RegisterClassExW(&window_class) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
		{
			return false;
		}

		// WS_EX_LAYERED is required for DComp hit-testing; WS_EX_TRANSPARENT
		// passes mouse input through. Without layered, DWM treats the whole
		// window as an opaque rect that swallows every click.
		m_hwnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, overlay_class_name, L"cbr overlay", WS_POPUP, 0, 0, width, height, nullptr, nullptr, instance, nullptr);
		if (!m_hwnd)
		{
			return false;
		}
		return m_renderer.init(m_hwnd, width, height);
	}

	void overlay_window::destroy()
	{
		if (m_hwnd)
		{
			DestroyWindow(m_hwnd);
			m_hwnd = nullptr;
		}
	}

	bool overlay_window::sync_to_game_rect(const RECT& game_client_rect)
	{
		if (!m_hwnd)
		{
			return false;
		}

		const int width  = game_client_rect.right - game_client_rect.left;
		const int height = game_client_rect.bottom - game_client_rect.top;
		if (width <= 0 || height <= 0)
		{
			return false;
		}

		RECT current{};
		GetWindowRect(m_hwnd, &current);
		const bool size_changed = current.right - current.left != width || current.bottom - current.top != height;
		SetWindowPos(m_hwnd, HWND_TOPMOST, game_client_rect.left, game_client_rect.top, width, height, SWP_NOACTIVATE | SWP_SHOWWINDOW);
		if (size_changed)
		{
			m_renderer.resize_buffers(width, height);
		}
		return true;
	}

	bool overlay_window::draw_frame()
	{
		if (!m_hwnd)
		{
			return false;
		}

		std::vector<core::overlay_primitive> primitives;
		const bool has_draw = m_state_store && m_state_store->take(primitives);
#ifndef NDEBUG
		if (m_logger)
		{
			const BOOL visible = IsWindowVisible(m_hwnd);
			RECT wr{};
			GetWindowRect(m_hwnd, &wr);
			const DWORD now_tick = GetTickCount();
			// Log throttled to one entry per 500ms, only when there is draw data
			// (the previous expression mixed && and || without parens, so it also
			// logged every 500ms when nothing was drawn - pure log noise).
			if (has_draw && !primitives.empty() && now_tick - m_last_draw_log_ms >= 500)
			{
				m_logger->logf("overlay draw: take=%d n=%zu visible=%d rect=(%d,%d,%d,%d)", has_draw ? 1 : 0, primitives.size(), visible ? 1 : 0, wr.left, wr.top, wr.right, wr.bottom);
				m_last_draw_log_ms = now_tick;
			}
		}
#endif
		if (!has_draw || primitives.empty())
		{
			// Nothing to draw: present a fully transparent frame so DWM
			// keeps the overlay click-through and the buffer stays clean.
			m_renderer.present_clear();
			return true;
		}

		m_renderer.begin_frame();
		ImDrawList* draw = ImGui::GetBackgroundDrawList();
		for (const core::overlay_primitive& p : primitives)
		{
			const ImU32 color = p.color;
			const ImVec2 a(p.x1, p.y1);
			const ImVec2 b(p.x2, p.y2);
			switch (p.kind_)
			{
			case core::overlay_primitive::kind::rect: draw->AddRect(a, b, color, p.rounding, 0, p.thickness); break;
			case core::overlay_primitive::kind::rect_filled: draw->AddRectFilled(a, b, color); break;
			case core::overlay_primitive::kind::line: draw->AddLine(a, b, color, p.thickness); break;
			case core::overlay_primitive::kind::triangle_filled:
				draw->AddTriangleFilled(a, b, ImVec2(p.x3, p.y3), color);
				break;
			case core::overlay_primitive::kind::circle:
				draw->AddCircle(a, p.radius, color, p.segments, p.thickness);
				break;
			case core::overlay_primitive::kind::circle_filled:
				draw->AddCircleFilled(a, p.radius, color, p.segments);
				break;
			case core::overlay_primitive::kind::text:
				draw->AddText(m_renderer.status_font(), m_renderer.status_font()->FontSize, a, color, p.text.c_str());
				break;
			}
		}
		m_renderer.render();
		return true;
	}
}
