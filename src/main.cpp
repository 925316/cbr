#include "core/dispatcher.hpp"
#include "core/logger.hpp"
#include "overlay/window_manager.hpp"

#include <d3d11.h>
#include <windows.h>

namespace
{
	// Poll fallback channel interval; hotkeys are also registered at thread
	// level so WM_HOTKEY arrives on this thread's queue without any window.
	constexpr UINT poll_interval_ms = 100;

	ID3D11Device* create_d3d11_device()
	{
		ID3D11Device* device             = nullptr;
		UINT flags                       = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
		const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
		for (const D3D_FEATURE_LEVEL level : levels)
		{
			if (SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, &level, 1, D3D11_SDK_VERSION, &device, nullptr, nullptr)))
			{
				return device;
			}
		}
		// Fall back to the WARP software rasterizer (mirrors the imgui example).
		for (const D3D_FEATURE_LEVEL level : levels)
		{
			if (SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags, &level, 1, D3D11_SDK_VERSION, &device, nullptr, nullptr)))
			{
				return device;
			}
		}
		return nullptr;
	}
}

int main()
{
	cbr::core::logger logger;
	logger.log("cbr starting");

	ID3D11Device* device = create_d3d11_device();
	if (!device)
	{
		logger.log("D3D11 device creation failed");
		return 1;
	}

	cbr::core::dispatcher dispatcher;
	dispatcher.set_ui_thread_id(GetCurrentThreadId());

	cbr::overlay::window_manager windows(device, dispatcher, &logger);
	if (!windows.create_all(GetModuleHandle(nullptr)))
	{
		logger.log("window creation failed");
		device->Release();
		return 1;
	}

	// Channel one: thread-level RegisterHotKey; WM_HOTKEY lands on this thread's queue.
	if (!windows.hotkeys().apply())
	{
		logger.log("hotkey registration failed");
	}

	// Temporary hotkey action until session_runner lands: toggle a demo status.
	// Replaced by runtime start/stop once the worker exists.
	windows.set_hotkey_callback([&windows] {
		static bool running = false;
		running             = !running;
		if (running)
		{
			windows.hud_window().set_status("A1", "SE");
			windows.hud_window().set_timer_text("0.0s");
		}
		else
		{
			windows.hud_window().clear_running_state();
		}
	});

	MSG message{};
	bool done       = false;
	DWORD last_poll = GetTickCount();
	while (!done)
	{
		// Drain messages; WM_HOTKEY (hwnd == nullptr) and WM_APP+1 status
		// payloads arrive on the UI thread queue, not on any window.
		while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
		{
			if (message.message == WM_QUIT)
			{
				done = true;
				break;
			}
			if (message.message == WM_HOTKEY && message.wParam == cbr::overlay::g_hotkey_id)
			{
				windows.notify_hotkey();
				continue;
			}
			if (message.message == cbr::core::dispatcher::status_message)
			{
				windows.handle_status_message(message.wParam, message.lParam);
				continue;
			}
			TranslateMessage(&message);
			DispatchMessageW(&message);
		}
		if (done)
		{
			break;
		}

		// Channel two: poll fallback while the game steals WM_HOTKEY.
		const DWORD now = GetTickCount();
		if (now - last_poll >= poll_interval_ms)
		{
			last_poll = now;
			if (windows.poll_hotkey_edge())
			{
				windows.notify_hotkey();
			}
		}

		windows.sync_overlay_to_game_window();
		windows.overlay().draw_frame(); // transparent frame keeps the overlay click-through
		windows.hud_window().draw_frame();
		Sleep(1); // vsync already limits the pace; avoid busy-waiting
	}

	windows.destroy_all();
	device->Release();
	logger.log("cbr exited");
	return 0;
}
