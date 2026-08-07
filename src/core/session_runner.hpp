#pragma once

#include "core/activity.hpp"

#include <atomic>
#include <thread>

namespace cbr::core
{
	class screen_capture;
	class activity_registry;
	class runtime_control;
	class status_sink;
	class logger;

	// Owns the worker thread and module dispatch. The only object that writes
	// runtime_control's running / stop_requested. No caller ever obtains the
	// thread handle: stop_and_join() is called by the UI thread before the host
	// is destroyed.
	// that writes runtime_control's running / stop_requested. No caller ever
	// obtains the thread handle: stop_and_join() is called by the UI thread
	// before the host is destroyed.
	class session_runner
	{
	public:
		session_runner(screen_capture& capture, activity_registry& registry, runtime_control& runtime, status_sink& status, logger* log = nullptr);
		session_runner(const session_runner&)            = delete;
		session_runner& operator=(const session_runner&) = delete;
		~session_runner();

		// Spawns the worker and returns immediately. Returns false when a
		// worker is already running (start is ignored then, per 12.8).
		bool start();
		// Sets stop_requested (hotkey/UI, non-blocking).
		void request_stop();
		// Waits for the worker to finish and reaps the thread (UI thread).
		void stop_and_join();
		// Whether a session is currently running.
		bool running() const;

	private:
		void worker_main();
		void handle_result(session_result result);

		screen_capture&    m_capture;
		activity_registry& m_registry;
		runtime_control&   m_runtime;
		status_sink&       m_status;
		logger*            m_log = nullptr;

		std::thread           m_worker;
		std::atomic<bool>     m_worker_started{false};
	};
} // namespace cbr::core