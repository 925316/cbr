#include "core/dispatcher.hpp"

namespace cbr::core
{
	void dispatcher::set_ui_thread_id(DWORD thread_id)
	{
		m_ui_thread_id = thread_id;
	}

	void dispatcher::set_status(std::string text)
	{
		if (!m_ui_thread_id)
		{
			return;
		}
		auto* payload = new std::string(std::move(text));
		if (!PostThreadMessageW(m_ui_thread_id, status_message, 0, reinterpret_cast<LPARAM>(payload)))
		{
			delete payload; // post failed; do not leak
		}
	}

	void dispatcher::set_behavior(std::string text)
	{
		if (!m_ui_thread_id)
		{
			return;
		}
		auto* payload = new std::string(std::move(text));
		if (!PostThreadMessageW(m_ui_thread_id, status_message, 1, reinterpret_cast<LPARAM>(payload)))
		{
			delete payload;
		}
	}

	void dispatcher::handle_status_message(WPARAM wparam, LPARAM lparam)
	{
		auto* payload = reinterpret_cast<std::string*>(lparam);
		if (payload)
		{
			if (wparam == 1)
			{
				m_behavior = std::move(*payload);
			}
			else
			{
				m_status = std::move(*payload);
			}
			delete payload;
		}
	}

	std::string dispatcher::take_status()
	{
		std::string text = std::move(m_status);
		m_status.clear();
		return text;
	}

	std::string dispatcher::take_behavior()
	{
		std::string text = std::move(m_behavior);
		m_behavior.clear();
		return text;
	}

	bool dispatcher::has_status() const
	{
		return !m_status.empty() || !m_behavior.empty();
	}
}
