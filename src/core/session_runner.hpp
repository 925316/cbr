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

	// Owns the worker thread; sole writer of runtime_control's running / stop_requested.
	class session_runner
	{
	public:
		session_runner(screen_capture& capture, activity_registry& registry, runtime_control& runtime, status_sink& status, logger* log = nullptr);
		session_runner(const session_runner&)            = delete;
		session_runner& operator=(const session_runner&) = delete;
		~session_runner();

		// Returns false when a worker is already running.
		bool start();
		void request_stop();
		void stop_and_join();
		bool running() const;

	private:
		void worker_main();
		bool handle_result(session_result result);

		screen_capture& m_capture;
		activity_registry& m_registry;
		runtime_control& m_runtime;
		status_sink& m_status;
		logger* m_log = nullptr;

		std::thread m_worker;
		std::atomic<bool> m_worker_started{false};
	};
} // namespace cbr::core
