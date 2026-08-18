#pragma once

#include <atomic>

namespace cbr::core
{
	class runtime_control
	{
	public:
		bool running() const;
		bool stop_requested() const;
		void request_stop();
		void reset_running_state();
		void set_running(bool value);

	private:
		std::atomic<bool> m_running{false};
		std::atomic<bool> m_stop_requested{false};
	};
}
