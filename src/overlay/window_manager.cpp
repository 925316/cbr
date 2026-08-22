#include "overlay/window_manager.hpp"

#include "core/dispatcher.hpp"
#include "core/logger.hpp"
#include "core/win32.hpp"

#include "common.hpp"

#include <tlhelp32.h>

namespace cbr::overlay
{
	namespace
	{
		struct game_window_search
		{
			const HWND* excluded;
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
			if (!core::read_client_rect(window, rect))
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
				return TRUE;
			}
			DWORD size = MAX_PATH;
			if (!QueryFullProcessImageNameW(process, 0, exe_name, &size))
			{
				CloseHandle(process);
				return TRUE;
			}
			const wchar_t* base = wcsrchr(exe_name, L'\\');
			base                = base ? base + 1 : exe_name;
			if (!core::matches_process_exe(base))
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
			if (m_logger)
			{
				m_logger->logf("window_manager: hud create failed");
			}
			destroy_all();
			return false;
		}
		if (!m_overlay.create(instance, 640, 360))
		{
			if (m_logger)
			{
				m_logger->logf("window_manager: overlay create failed");
			}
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
			if (m_logger)
			{
				m_logger->logf("overlay sync: rect=(%d,%d,%d,%d) synced=%d visible=%d",
				    game_rect.left,
				    game_rect.top,
				    game_rect.right,
				    game_rect.bottom,
				    synced ? 1 : 0,
				    IsWindowVisible(m_overlay.hwnd()) ? 1 : 0);
			}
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

	void window_manager::apply_status(const std::string& status)
	{
		if (status == "idle")
		{
			if (m_hud.has_category())
			{
				m_hud.set_finished();
			}
			else
			{
				m_hud.clear_running_state();
			}
			m_timer_running = false;
			return;
		}
		if (status == "N/A")
		{
			m_run_start_tick = core::monotonic_now_ms();
			m_timer_running  = true;
			m_hud.set_status("N/A", "");
			m_hud.set_timer_text("0.0s");
			return;
		}
		m_hud.set_status(status, "");
		m_timer_running = true;
	}

	void window_manager::tick_run_timer()
	{
		if (!m_timer_running)
		{
			return;
		}
		const double seconds      = static_cast<double>(core::monotonic_now_ms() - m_run_start_tick) / 1000.0;
		char buffer[32]{};
		std::snprintf(buffer, sizeof(buffer), "%.1fs", seconds);
		m_hud.set_timer_text(buffer);
	}

	bool window_manager::pump_messages()
	{
		MSG message{};
		while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
		{
			if (message.message == WM_QUIT)
			{
				return false;
			}
			if (message.message == WM_HOTKEY && message.wParam == g_hotkey_id)
			{
				if (m_hotkey.try_acquire_press())
				{
					notify_hotkey();
				}
				continue;
			}
			if (message.message == core::dispatcher::status_message)
			{
				handle_status_message(message.wParam, message.lParam);
				const std::string status = m_dispatcher.take_status();
				if (!status.empty())
				{
					apply_status(status);
				}
				const std::string behavior = m_dispatcher.take_behavior();
				if (!behavior.empty())
				{
					m_hud.set_behavior(behavior);
				}
				continue;
			}
			TranslateMessage(&message);
			DispatchMessageW(&message);
		}
		return true;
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
}
