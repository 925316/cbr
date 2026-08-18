#include "core/session_runner.hpp"

#include "core/activity_registry.hpp"
#include "core/dispatcher.hpp" // status_sink full definition
#include "core/logger.hpp"
#include "core/runtime_control.hpp"
#include "core/screen_capture.hpp"

#include <mmsystem.h>
#include <string>
#include <windows.h>
namespace cbr::core
{
	namespace
	{
		constexpr DWORD detection_timeout_ms = 20000; // detection phase deadline
		constexpr DWORD poll_interval_ms     = 250;   // detection poll cadence
		constexpr int window_miss_limit      = 10;    // ~2.5s of misses before giving up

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
			return false; // already running; start is ignored
		}
		// Reap a worker that finished naturally: it reset m_worker_started but
		// nobody joined it yet. join() returns immediately since the thread
		// already exited (or is exiting right now).
		if (m_worker.joinable())
		{
			m_worker.join();
		}
		m_runtime.reset_running_state(); // clear stop_requested from a previous session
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
		m_status.set_status("N/A"); // no category yet; HUD timer starts on the UI side
		log_worker(m_log, "session: detect");

		const DWORD start_tick = GetTickCount();
		int window_miss        = 0;

		while (!m_runtime.stop_requested())
		{
			if (GetTickCount() - start_tick >= detection_timeout_ms)
			{
				log_worker(m_log, "session: detection timed out");
				break; // timed out without detecting any activity
			}

			if (!m_capture.find_target_window())
			{
				++window_miss;
				if (window_miss >= window_miss_limit)
				{
					log_worker(m_log, "session: game window lost");
					break; // window gone for ~2.5s; nothing to run
				}
				Sleep(poll_interval_ms);
				continue;
			}
			window_miss = 0;

			// One full-window capture per detection poll; every module's
			// detect_active() reuses this cached frame (spec 12.4), so a poll
			// never runs more than a single StretchBlt.
			core::frame probe;
			if (!m_capture.capture_frame(probe))
			{
				Sleep(poll_interval_ms);
				continue;
			}

			activity* selected = m_registry.detect_in_order();
			if (selected)
			{
				// Publish the category code; the HUD timer starts on the UI side.
				const std::string category = m_registry.category_of(selected);
				m_status.set_status(category);
				log_worker(m_log, ("session: running " + category).c_str());
				const session_result result = selected->run_session();
				if (handle_result(result))
				{
					continue; // target_lost but the window was re-found; re-enter detection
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
		m_worker_started.store(false); // allow the next hotkey to start a fresh session
	}

	bool session_runner::handle_result(session_result result)
	{
		if (result != session_result::target_lost)
		{
			return false; // completed / stopped / timed_out / failed all settle to idle
		}

		// The game window vanished mid-session: try to re-find it. When the
		// window stays gone (~2.5s), settle to idle and wait for a fresh hotkey;
		// when it comes back, the detection loop re-runs from the top.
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
