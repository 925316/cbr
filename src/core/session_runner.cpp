#include "core/session_runner.hpp"

#include "core/activity_registry.hpp"
#include "core/dispatcher.hpp"
#include "core/logger.hpp"
#include "core/runtime_control.hpp"
#include "core/screen_capture.hpp"
#include "core/win32.hpp"

#include <mmsystem.h>
#include <string>
#include <windows.h>
namespace cbr::core
{
	namespace
	{
		constexpr std::uint64_t detection_timeout_ms = 20000;
		constexpr DWORD poll_interval_ms             = 250;
		constexpr int window_miss_limit              = 10;

		void log_worker(core::logger* log, const char* text)
		{
			if (log)
			{
				log->log(text);
			}
		}
	}

	session_runner::session_runner(screen_capture& capture, activity_registry& registry, runtime_control& runtime, status_sink& status, logger* log) :
	    m_capture(capture),
	    m_registry(registry),
	    m_runtime(runtime),
	    m_status(status),
	    m_log(log)
	{
	}

	session_runner::~session_runner()
	{
		stop_and_join();
	}

	bool session_runner::start()
	{
		if (m_worker_started.exchange(true))
		{
			return false;
		}
		// Reap a worker that finished on its own but was not joined yet.
		if (m_worker.joinable())
		{
			m_worker.join();
		}
		m_runtime.reset_running_state();
		m_worker = std::thread(&session_runner::worker_main, this);
		return true;
	}

	void session_runner::request_stop()
	{
		m_runtime.request_stop();
	}

	void session_runner::stop_and_join()
	{
		m_runtime.request_stop();
		if (m_worker.joinable())
		{
			m_worker.join();
		}
		m_worker_started = false;
	}

	bool session_runner::running() const
	{
		return m_worker_started.load(std::memory_order_acquire);
	}

	void session_runner::worker_main()
	{
		// 1 ms timer resolution for millisecond-scale waits in modules.
		timeBeginPeriod(1);

		m_runtime.set_running(true);
		m_status.set_status("N/A");
		log_worker(m_log, "session: detect");

		const std::uint64_t start_tick = core::monotonic_now_ms();
		int window_miss                = 0;

		while (!m_runtime.stop_requested())
		{
			if (core::monotonic_now_ms() - start_tick >= detection_timeout_ms)
			{
				log_worker(m_log, "session: detection timed out");
				break;
			}

			if (!m_capture.find_target_window())
			{
				++window_miss;
				if (window_miss >= window_miss_limit)
				{
					log_worker(m_log, "session: game window lost");
					break;
				}
				Sleep(poll_interval_ms);
				continue;
			}
			window_miss = 0;

			// One full-window capture per poll, shared by every module.
			if (!m_capture.capture_frame_cached())
			{
				Sleep(poll_interval_ms);
				continue;
			}

			activity* selected = m_registry.detect_in_order();
			if (selected)
			{
				const std::string category = m_registry.category_of(selected);
				m_status.set_status(category);
				log_worker(m_log, ("session: running " + category).c_str());
				const session_result result = selected->run_session();
				if (handle_result(result))
				{
					continue;
				}
				break;
			}
			Sleep(poll_interval_ms);
		}

		m_registry.hide_all_overlays();
		m_status.set_status("idle");
		m_runtime.set_running(false);
		log_worker(m_log, "session: idle");

		timeEndPeriod(1);
		m_worker_started.store(false);
	}

	bool session_runner::handle_result(session_result result)
	{
		if (result != session_result::target_lost)
		{
			return false;
		}

		// Window vanished mid-session: re-find it briefly, else settle to idle.
		for (int attempt = 0; attempt < window_miss_limit && !m_runtime.stop_requested(); ++attempt)
		{
			if (m_capture.find_target_window())
			{
				return true;
			}
			Sleep(poll_interval_ms);
		}
		return false;
	}
} // namespace cbr::core
