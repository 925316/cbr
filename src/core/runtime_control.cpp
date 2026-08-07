#include "core/runtime_control.hpp"

namespace cbr::core
{
	bool runtime_control::running() const
	{
		return m_running.load(std::memory_order_acquire);
	}

	bool runtime_control::stop_requested() const
	{
		return m_stop_requested.load(std::memory_order_acquire);
	}

	void runtime_control::request_stop()
	{
		m_stop_requested.store(true, std::memory_order_release);
	}

	void runtime_control::reset_running_state()
	{
		m_running.store(false, std::memory_order_release);
		m_stop_requested.store(false, std::memory_order_release);
	}

	void runtime_control::set_running(bool value)
	{
		m_running.store(value, std::memory_order_release);
	}
}
