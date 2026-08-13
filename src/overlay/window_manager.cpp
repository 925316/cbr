#include "overlay/window_manager.hpp"

#include "core/dispatcher.hpp"
#include "core/logger.hpp"

#include <cstdarg>
#include <tlhelp32.h>

namespace cbr::overlay
{
	namespace
	{
		bool matches_target_exe(const wchar_t* name)
		{
			const size_t length = wcslen(name);
			if (length < 8)
			{
				return false;
			}
			return _wcsnicmp(name, L"GTA5", 4) == 0 && _wcsicmp(name + length - 4, L".exe") == 0;
		}

		bool read_client_rect(HWND window, RECT& out)
		{
			if (!window || !IsWindow(window) || !IsWindowVisible(window) || IsIconic(window))
			{
				return false;
			}

			RECT client{};
			if (!GetClientRect(window, &client))
			{
				return false;
			}

			POINT top_left{client.left, client.top};
			POINT bottom_right{client.right, client.bottom};
			if (!ClientToScreen(window, &top_left) || !ClientToScreen(window, &bottom_right))
			{
				return false;
			}

			out = RECT{top_left.x, top_left.y, bottom_right.x, bottom_right.y};
			return out.right > out.left && out.bottom > out.top;
		}

		struct game_window_search
		{
			const HWND* excluded; // hud/overlay handles
			RECT best{};
			bool found = false;
		};

		BOOL CALLBACK find_game_window_callback(HWND window, LPARAM lparam)
		{
			auto* search = reinterpret_cast<game_window_search*>(lparam);
			if (window == search->excluded[0] || window == search->excluded[1])
			{
				return TRUE;
			}
			if (!IsWindowVisible(window))
			{
				return TRUE;
			}
			if (GetWindow(window, GW_OWNER) != nullptr)
			{
				return TRUE;
			}

			RECT rect{};
			if (!read_client_rect(window, rect))
			{
				return TRUE;
			}
			const int width  = rect.right - rect.left;
			const int height = rect.bottom - rect.top;
			if (width < 100 || height < 100)
			{
				return TRUE;
			}

			DWORD pid = 0;
			GetWindowThreadProcessId(window, &pid);
			wchar_t exe_name[MAX_PATH]{};
			HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
			if (!process)
			{
				// Cannot inspect the owning process (access denied): do not treat
				// the window as a candidate, matches_target_exe must gate every pick.
				return TRUE;
			}
			DWORD size = MAX_PATH;
			if (!QueryFullProcessImageNameW(process, 0, exe_name, &size))
			{
				// Cannot read the owning process image name (access denied or
				// a transient failure): matches_target_exe must gate every
				// pick, so this window is never a candidate.
				CloseHandle(process);
				return TRUE;
			}
			const wchar_t* base = wcsrchr(exe_name, L'\\');
			base                = base ? base + 1 : exe_name;
			if (!matches_target_exe(base))
			{
				CloseHandle(process);
				return TRUE;
			}
			CloseHandle(process);

			const LONG_PTR area = static_cast<LONG_PTR>(width) * height;
			if (!search->found
			    || area > static_cast<LONG_PTR>((search->best.right - search->best.left))
			            * (search->best.bottom - search->best.top))
			{
				search->best  = rect;
				search->found = true;
			}
			return TRUE;
		}
	}

	window_manager::window_manager(ID3D11Device* device, core::dispatcher& dispatcher, core::overlay_state_store* state_store, core::logger* logger) :
	    m_logger(logger),
	    m_dispatcher(dispatcher),
	    m_hud(device, logger),
	    m_overlay(device, state_store, logger)
	{
	}

	window_manager::~window_manager()
	{
		destroy_all();
	}

	bool window_manager::create_all(HINSTANCE instance)
	{
		if (!m_hud.create(instance))
		{
			logf("window_manager: hud create failed");
			destroy_all();
			return false;
		}
		if (!m_overlay.create(instance, 640, 360))
		{
			logf("window_manager: overlay create failed");
			destroy_all();
			return false;
		}
		return true;
	}

	void window_manager::destroy_all()
	{
		m_overlay.destroy();
		m_hud.destroy();
	}

	bool window_manager::find_game_window_rect(RECT& out) const
	{
		game_window_search search{};
		HWND excluded[] = {m_hud.hwnd(), m_overlay.hwnd()};
		search.excluded = excluded;
		EnumWindows(find_game_window_callback, reinterpret_cast<LPARAM>(&search));
		if (!search.found)
		{
			return false;
		}
		out = search.best;
		return true;
	}

	void window_manager::sync_overlay_to_game_window()
	{
		RECT game_rect{};
		if (!find_game_window_rect(game_rect))
		{
			// Game window minimized or gone: hide the overlay.
			if (m_has_game_rect && m_overlay.hwnd())
			{
				ShowWindow(m_overlay.hwnd(), SW_HIDE);
			}
			m_has_game_rect = false;
			return;
		}

		const bool moved =
		    !m_has_game_rect || game_rect.left != m_last_game_rect.left || game_rect.top != m_last_game_rect.top;
		const bool resized = !m_has_game_rect
		    || game_rect.right - game_rect.left != m_last_game_rect.right - m_last_game_rect.left
		    || game_rect.bottom - game_rect.top != m_last_game_rect.bottom - m_last_game_rect.top;

		m_last_game_rect = game_rect;
		m_has_game_rect  = true;

		if (moved || resized)
		{
			const bool synced = m_overlay.sync_to_game_rect(game_rect);
			logf("overlay sync: rect=(%d,%d,%d,%d) synced=%d visible=%d",
			    game_rect.left,
			    game_rect.top,
			    game_rect.right,
			    game_rect.bottom,
			    synced ? 1 : 0,
			    IsWindowVisible(m_overlay.hwnd()) ? 1 : 0);
		}
		else
		{
			ShowWindow(m_overlay.hwnd(), SW_SHOWNOACTIVATE);
		}
	}

	void window_manager::set_hotkey_callback(std::function<void()> callback)
	{
		m_hotkey_callback = std::move(callback);
	}

	void window_manager::handle_status_message(WPARAM wparam, LPARAM lparam)
	{
		m_dispatcher.handle_status_message(wparam, lparam);
	}

	bool window_manager::poll_hotkey_edge()
	{
		return m_hotkey.poll_edge();
	}

	void window_manager::notify_hotkey()
	{
		// Both channels gate on try_acquire_press() before calling this, so the
		// callback fires exactly once per physical press.
		if (m_hotkey_callback)
		{
			m_hotkey_callback();
		}
	}

	void window_manager::logf(const char* format, ...)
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
}
