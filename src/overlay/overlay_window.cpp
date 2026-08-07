#include "overlay/overlay_window.hpp"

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

	overlay_window::overlay_window(ID3D11Device* device, cbr::core::logger* logger) :
	    m_renderer(device, logger)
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
		m_renderer.present_clear();
		return true;
	}
}
