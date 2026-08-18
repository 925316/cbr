#include "activities/choose_fingerprint.hpp"
#include "activities/common/input_simulator.hpp"
#include "activities/flashing.hpp"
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

#include <crtdbg.h>
#include <cstdio>
#include <cstdlib>
#include <d3d11.h>
#include <dbghelp.h>
#include <exception>
#include <mutex>
#include <string>
#include <windows.h>

namespace cbr
{
	namespace
	{
		// ---- global crash capture ----
		// Debug builds stop in _CrtDbgReport when vector/string range checks fail; the
		// report hook below intercepts that BEFORE the assertion dialog, writes a
		// symbolicated call stack to cbr_crash.log, then terminates without a dialog.
		// SetUnhandledExceptionFilter / std::set_terminate cover non-assert crashes.
		std::FILE* g_crash_log = nullptr;
		std::mutex g_crash_mutex;

		void crash_capture_init()
		{
			g_crash_log = std::fopen("cbr_crash.log", "w");
		}

		void crash_write_stack(const char* reason)
		{
			std::lock_guard<std::mutex> lock(g_crash_mutex);
			std::FILE* file = g_crash_log;
			if (!file)
			{
				return;
			}
			std::fprintf(file, "=== crash captured: %s ===\n", reason ? reason : "(unknown)");
			std::fflush(file);

			void* frames[48]   = {};
			const USHORT count = CaptureStackBackTrace(1, 48, frames, nullptr);

			HMODULE dbghelp = LoadLibraryA("dbghelp.dll");
			if (dbghelp)
			{
				using sym_initialize_t = BOOL(WINAPI*)(HANDLE, PCSTR, BOOL);
				using sym_from_addr_t  = BOOL(WINAPI*)(HANDLE, DWORD64, PDWORD64, PSYMBOL_INFO);
				using sym_get_line_t   = BOOL(WINAPI*)(HANDLE, DWORD64, PDWORD, PIMAGEHLP_LINE64);
				using sym_cleanup_t    = BOOL(WINAPI*)(HANDLE);
				const auto sym_initialize = reinterpret_cast<sym_initialize_t>(GetProcAddress(dbghelp, "SymInitialize"));
				const auto sym_from_addr = reinterpret_cast<sym_from_addr_t>(GetProcAddress(dbghelp, "SymFromAddr"));
				const auto sym_get_line = reinterpret_cast<sym_get_line_t>(GetProcAddress(dbghelp, "SymGetLineFromAddr64"));
				const auto sym_cleanup = reinterpret_cast<sym_cleanup_t>(GetProcAddress(dbghelp, "SymCleanup"));
				if (sym_initialize)
				{
					sym_initialize(GetCurrentProcess(), nullptr, TRUE);
				}
				for (USHORT i = 0; i < count; ++i)
				{
					const DWORD64 address                         = reinterpret_cast<DWORD64>(frames[i]);
					char symbol_buffer[sizeof(SYMBOL_INFO) + 256] = {};
					auto* symbol                                  = reinterpret_cast<PSYMBOL_INFO>(symbol_buffer);
					symbol->SizeOfStruct                          = sizeof(SYMBOL_INFO);
					symbol->MaxNameLen                            = 256;
					DWORD64 displacement                          = 0;
					if (sym_from_addr && sym_from_addr(GetCurrentProcess(), address, &displacement, symbol))
					{
						IMAGEHLP_LINE64 line{};
						line.SizeOfStruct       = sizeof(line);
						DWORD line_displacement = 0;
						if (sym_get_line && sym_get_line(GetCurrentProcess(), address, &line_displacement, &line))
						{
							std::fprintf(file, "  #%u %s at %s:%lu +0x%llX\n", i, symbol->Name, line.FileName, line.LineNumber, displacement);
						}
						else
						{
							std::fprintf(file, "  #%u %s +0x%llX\n", i, symbol->Name, displacement);
						}
					}
					else
					{
						std::fprintf(file, "  #%u 0x%llX\n", i, address);
					}
					std::fflush(file);
				}
				if (sym_cleanup)
				{
					sym_cleanup(GetCurrentProcess());
				}
				FreeLibrary(dbghelp);
			}
			else
			{
				for (USHORT i = 0; i < count; ++i)
				{
					std::fprintf(file, "  #%u 0x%llX\n", i, reinterpret_cast<DWORD64>(frames[i]));
				}
			}
			std::fflush(file);
		}

		int __cdecl crash_crt_report_hook(int report_type, char* message, int* /*return_value*/)
		{
			if (report_type == _CRT_ASSERT)
			{
				crash_write_stack(message);
				std::abort(); // log first, then terminate without an assertion dialog
			}
			return FALSE;
		}

		// Debug builds dump activity frames (*_dbg_*.bmp) next to the exe so
		// offline pixel analysis can inspect a failing moment. A fresh process
		// should start from a clean slate: remove dumps left by previous runs.
		// Logs are intentionally kept - only frame dumps are deleted.
		void cleanup_previous_dumps()
		{
			wchar_t exe_path[MAX_PATH] = {};
			GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
			std::wstring dir(exe_path);
			const auto slash = dir.find_last_of(L"\\/");
			if (slash != std::wstring::npos)
			{
				dir.resize(slash + 1);
			}
			WIN32_FIND_DATAW fd{};
			HANDLE h = FindFirstFileW((dir + L"*_dbg_*.bmp").c_str(), &fd);
			if (h == INVALID_HANDLE_VALUE)
			{
				return;
			}
			do
			{
				DeleteFileW((dir + fd.cFileName).c_str());
			} while (FindNextFileW(h, &fd));
			FindClose(h);
		}

		LONG WINAPI crash_seh_filter(EXCEPTION_POINTERS* /*info*/)
		{
			crash_write_stack("unhandled exception");
			return EXCEPTION_CONTINUE_SEARCH;
		}

		void crash_terminate_handler()
		{
			crash_write_stack("std::terminate");
			std::abort();
		}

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
		//   "N/A"     -> identifying, no category yet; timer starts
		//   "SL"/"SR" -> a module won detection (two-letter category code)
		//   "idle"    -> session over, keep the finished line
		void apply_status_to_hud(overlay::window_manager& windows, const std::string& status, DWORD& run_start_tick, bool& timer_running)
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
			if (status == "N/A")
			{
				run_start_tick = GetTickCount();
				timer_running  = true;
				windows.hud_window().set_status("N/A", "");
				windows.hud_window().set_timer_text("0.0s");
				return;
			}
			// "SL"/"SR"/"FS"/"FC"/"CB": category landed; keep the run start (elapsed includes detection).
			windows.hud_window().set_status(status, "");
			timer_running = true;
		}
	} // namespace

	int run_application()
	{
		crash_capture_init();
		_CrtSetReportHook2(_CRT_RPTHOOK_INSTALL, crash_crt_report_hook);
		SetUnhandledExceptionFilter(crash_seh_filter);
		std::set_terminate(crash_terminate_handler);

		if (!SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2))
		{
			SetProcessDPIAware(); // fallback for older builds
		}

		// Remove frame dumps from previous runs; cbr.log and crash logs stay.
		cleanup_previous_dumps();

		core::logger logger;
		logger.log("cbr starting");

		ID3D11Device* device = create_d3d11_device();
		if (!device)
		{
			logger.log("D3D11 device creation failed");
			return 1;
		}

		// Object creation order: infrastructure before windows.
		core::screen_capture capture;
		core::dispatcher dispatcher;
		dispatcher.set_ui_thread_id(GetCurrentThreadId());
		core::input_simulator input;
		core::overlay_state_store overlay_store;

		overlay::window_manager windows(device, dispatcher, &overlay_store, &logger);
		if (!windows.create_all(GetModuleHandle(nullptr)))
		{
			logger.log("window creation failed");
			device->Release();
			return 1;
		}

		// Registration order == detection order: slider -> flashing -> ... (milestone 2+).
		core::activity_registry registry;
		core::runtime_control runtime;
		core::overlay_preferences preferences;

		core::activity_context slider_context;
		slider_context.capture     = &capture;
		slider_context.runtime     = &runtime;
		slider_context.preferences = &preferences;
		slider_context.log         = &logger;
		slider_context.sink        = &dispatcher;
		slider_context.overlay     = &overlay_store;
		slider_context.input       = &input;
		registry.add<activities::slider>(slider_context);

		core::activity_context flashing_context;
		flashing_context.capture     = &capture;
		flashing_context.runtime     = &runtime;
		flashing_context.preferences = &preferences;
		flashing_context.log         = &logger;
		flashing_context.sink        = &dispatcher;
		flashing_context.overlay     = &overlay_store;
		flashing_context.input       = &input;
		registry.add<activities::flashing>(flashing_context);

		core::activity_context choose_context;
		choose_context.capture     = &capture;
		choose_context.runtime     = &runtime;
		choose_context.preferences = &preferences;
		choose_context.log         = &logger;
		choose_context.sink        = &dispatcher;
		choose_context.overlay     = &overlay_store;
		choose_context.input       = &input;
		registry.add<activities::choose_fingerprint>(choose_context);

		core::session_runner runner(capture, registry, runtime, dispatcher, &logger);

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
				if (message.message == WM_HOTKEY && message.wParam == overlay::g_hotkey_id)
				{
					// Channel one: acquire the shared press latch. If the poll channel
					// already claimed this press this frame, do not re-fire.
					if (windows.hotkeys().try_acquire_press())
					{
						windows.notify_hotkey();
					}
					continue;
				}
				if (message.message == core::dispatcher::status_message)
				{
					windows.handle_status_message(message.wParam, message.lParam);
					const std::string status = dispatcher.take_status();
					if (!status.empty())
					{
						apply_status_to_hud(windows, status, run_start_tick, timer_running);
					}
					const std::string behavior = dispatcher.take_behavior();
					if (!behavior.empty())
					{
						windows.hud_window().set_behavior(behavior);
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
} // namespace cbr

int main()
{
	return cbr::run_application();
}
