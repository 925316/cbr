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
			return; // UI thread not registered yet; nothing to post to
		}
		auto* payload = new std::string(std::move(text));
		if (!PostThreadMessageW(m_ui_thread_id, status_message, 0, reinterpret_cast<LPARAM>(payload)))
		{
			delete payload; // post failed; do not leak
		}
	}

	void dispatcher::handle_status_message(WPARAM, LPARAM lparam)
	{
		// Take ownership of the payload posted by the worker and release it.
		auto* payload = reinterpret_cast<std::string*>(lparam);
		if (payload)
		{
			m_status     = std::move(*payload);
			m_has_status = true;
			delete payload;
		}
	}

	std::string dispatcher::take_status()
	{
		if (!m_has_status)
		{
			return {};
		}
		std::string text = std::move(m_status);
		m_status.clear();
		m_has_status = false;
		return text;
	}

	bool dispatcher::has_status() const
	{
		return m_has_status;
	}
}
