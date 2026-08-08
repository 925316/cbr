#include "activities/common/input_simulator.hpp"
#include "activities/slider.hpp"
#include "core/activity_registry.hpp"
#include "core/dispatcher.hpp"
#include "core/logger.hpp"
#include "core/overlay_preferences.hpp"
#include "core/overlay_state_store.hpp"
#include "core/runtime_control.hpp"
#include "core/screen_capture.hpp"
#include "core/session_runner.hpp"
#include "overlay/window_manager.hpp"

#include <cstdio>
#include <d3d11.h>
#include <string>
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

	// "16.3s" / "2.6s" / "0.4s".
	std::string format_run_elapsed(DWORD elapsed_ms)
	{
		char buffer[32]{};
		std::snprintf(buffer, sizeof(buffer), "%.1fs", static_cast<double>(elapsed_ms) / 1000.0);
		return buffer;
	}

	// HUD state driven by the worker's status text:
	//   "detect"  -> identifying, no category yet
	//   "A1".."A5"-> a module won detection
	//   "idle"    -> session over, keep the finished line
	void apply_status_to_hud(cbr::overlay::window_manager& windows, const std::string& status, DWORD& run_start_tick, bool& timer_running)
	{
		if (status == "idle")
		{
			// A real session ran (category != "N/A"): lock the finished line.
			// Detection timeout with nothing found: return to the idle line.
			if (windows.hud_window().has_category())
			{
				windows.hud_window().set_finished();
			}
			else
			{
				windows.hud_window().clear_running_state();
			}
			timer_running = false;
			return;
		}
		if (status == "detect")
		{
			run_start_tick = GetTickCount();
			timer_running  = true;
			windows.hud_window().set_status("N/A", "");
			windows.hud_window().set_timer_text("0.0s");
			return;
		}
		// "A1".."A5": category landed; keep the run start (elapsed includes detection).
		windows.hud_window().set_status(status, "");
		timer_running = true;
	}
} // namespace

int main()
{
	if (!SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2))
	{
		SetProcessDPIAware(); // fallback for older builds
	}

	cbr::core::logger logger;
	logger.log("cbr starting");

	ID3D11Device* device = create_d3d11_device();
	if (!device)
	{
		logger.log("D3D11 device creation failed");
		return 1;
	}

	// Object creation order: infrastructure before windows.
	cbr::core::screen_capture capture;
	cbr::core::dispatcher dispatcher;
	dispatcher.set_ui_thread_id(GetCurrentThreadId());
	cbr::core::input_simulator input;
	cbr::core::overlay_state_store overlay_store;

	cbr::overlay::window_manager windows(device, dispatcher, &overlay_store, &logger);
	if (!windows.create_all(GetModuleHandle(nullptr)))
	{
		logger.log("window creation failed");
		device->Release();
		return 1;
	}

	// Registration order == detection order: slider -> flashing -> ... (milestone 2+).
	cbr::core::activity_registry registry;
	cbr::core::runtime_control runtime;
	cbr::core::overlay_preferences preferences;

	cbr::core::activity_context slider_context;
	slider_context.capture     = &capture;
	slider_context.runtime     = &runtime;
	slider_context.preferences = &preferences;
	slider_context.log         = &logger;
	slider_context.sink        = &dispatcher;
	slider_context.overlay     = &overlay_store;
	slider_context.input       = &input;
	registry.add<cbr::activities::slider>(slider_context);

	cbr::core::session_runner runner(capture, registry, runtime, dispatcher, &logger);

	// Channel one: thread-level RegisterHotKey; WM_HOTKEY lands on this thread's queue.
	if (!windows.hotkeys().apply())
	{
		logger.log("hotkey registration failed");
	}

	// F5 toggles the session: start the worker, or stop it while running.
	windows.set_hotkey_callback([&runner] {
		if (runner.running())
		{
			runner.request_stop();
		}
		else
		{
			runner.start();
		}
	});

	DWORD run_start_tick = 0;
	bool timer_running   = false;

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
				// Channel one: acquire the shared press latch. If the poll channel
				// already claimed this press this frame, do not re-fire.
				if (windows.hotkeys().try_acquire_press())
				{
					windows.notify_hotkey();
				}
				continue;
			}
			if (message.message == cbr::core::dispatcher::status_message)
			{
				windows.handle_status_message(message.wParam, message.lParam);
				const std::string status = dispatcher.take_status();
				if (!status.empty())
				{
					apply_status_to_hud(windows, status, run_start_tick, timer_running);
				}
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

		// Update the running timer text every frame while a session is live.
		if (timer_running)
		{
			windows.hud_window().set_timer_text(format_run_elapsed(GetTickCount() - run_start_tick));
		}

		windows.sync_overlay_to_game_window();
		windows.overlay().draw_frame(); // transparent frame keeps the overlay click-through
		windows.hud_window().draw_frame();
		Sleep(1); // vsync already limits the pace; avoid busy-waiting
	}

	// Destruction order: stop the worker before destroying windows.
	runner.stop_and_join();
	windows.destroy_all();
	device->Release();
	logger.log("cbr exited");
	return 0;
}
