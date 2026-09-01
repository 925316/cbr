#include "activities/choose_fingerprint.hpp"
#include "activities/common/input_simulator.hpp"
#include "activities/flashing.hpp"
#include "activities/slider.hpp"
#include "activities/sort_fingerprint.hpp"
#include "common.hpp"
#include "core/activity_registry.hpp"
#include "core/crash_handler.hpp"
#include "core/dispatcher.hpp"
#include "core/logger.hpp"
#include "core/overlay_preferences.hpp"
#include "core/overlay_state_store.hpp"
#include "core/runtime_control.hpp"
#include "core/screen_capture.hpp"
#include "core/session_runner.hpp"
#include "core/win32.hpp"
#include "overlay/d3d11_device.hpp"
#include "overlay/window_manager.hpp"

namespace cbr
{
	int run_application()
	{
		crash::install();

		if (!SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2))
		{
			SetProcessDPIAware(); // fallback for older builds
		}
		crash::cleanup_debug_dumps();

		auto logger_instance = std::make_unique<core::logger>();
		logger_instance->log("cbr starting");

		auto device = overlay::create_d3d11_device();
		if (!device)
		{
			logger_instance->log("D3D11 device creation failed");
			return 1;
		}
		logger_instance->log("D3D11 device created");

		auto capture_instance    = std::make_unique<core::screen_capture>();
		auto dispatcher_instance = std::make_unique<core::dispatcher>();
		dispatcher_instance->set_ui_thread_id(GetCurrentThreadId());
		auto input_instance         = std::make_unique<core::input_simulator>();
		auto overlay_store_instance = std::make_unique<core::overlay_state_store>();

		auto windows_instance = std::make_unique<overlay::window_manager>(device.get(),
		    *dispatcher_instance,
		    overlay_store_instance.get(),
		    logger_instance.get());
		if (!windows_instance->create_all(GetModuleHandle(nullptr)))
		{
			logger_instance->log("window creation failed");
			return 1;
		}
		logger_instance->log("windows created");

		auto registry_instance    = std::make_unique<core::activity_registry>();
		auto runtime_instance     = std::make_unique<core::runtime_control>();
		auto preferences_instance = std::make_unique<core::overlay_preferences>();

		auto make_context = [&] {
			core::activity_context ctx;
			ctx.capture     = capture_instance.get();
			ctx.runtime     = runtime_instance.get();
			ctx.preferences = preferences_instance.get();
			ctx.log         = logger_instance.get();
			ctx.sink        = dispatcher_instance.get();
			ctx.overlay     = overlay_store_instance.get();
			ctx.input       = input_instance.get();
			return ctx;
		};
		registry_instance->add<activities::slider>(make_context());
		registry_instance->add<activities::flashing>(make_context());
		registry_instance->add<activities::choose_fingerprint>(make_context());
		registry_instance->add<activities::sort_fingerprint>(make_context());
		logger_instance->log("activities registered");

		auto runner_instance = std::make_unique<core::session_runner>(*capture_instance,
		    *registry_instance,
		    *runtime_instance,
		    *dispatcher_instance,
		    logger_instance.get());

		if (!windows_instance->hotkeys().apply())
		{
			logger_instance->log("hotkey registration failed");
		}
		windows_instance->set_hotkey_callback([&runner_instance] {
			if (runner_instance->running())
			{
				runner_instance->request_stop();
			}
			else
			{
				runner_instance->start();
			}
		});

		constexpr UINT poll_interval_ms = 100;
		std::uint64_t last_poll         = core::monotonic_now_ms();
		bool running                    = true;
		while (running)
		{
			if (!windows_instance->pump_messages())
			{
				break;
			}

			const std::uint64_t now = core::monotonic_now_ms();
			if (now - last_poll >= poll_interval_ms)
			{
				last_poll = now;
				if (windows_instance->poll_hotkey_edge())
				{
					windows_instance->notify_hotkey();
				}
			}

			windows_instance->tick_run_timer();

			windows_instance->sync_overlay_to_game_window();
			windows_instance->overlay().draw_frame(); // transparent frame keeps the overlay click-through
			windows_instance->hud_window().draw_frame();
			Sleep(1); // vsync already limits the pace; avoid busy-waiting
		}

		// Teardown in reverse order of setup; unique_ptr destructors run the
		// matching stop/destroy calls. Windows goes before the runner so the
		// hotkey callback can never outlive the runner it captures.
		runner_instance->stop_and_join();
		windows_instance.reset();
		logger_instance->log("windows destroyed");
		runner_instance.reset();
		registry_instance.reset();
		device.reset();
		logger_instance->log("cbr exited");
		return 0;
	}
} // namespace cbr

int main()
{
	return cbr::run_application();
}
