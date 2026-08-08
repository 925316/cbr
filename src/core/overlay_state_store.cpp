#include "core/overlay_state_store.hpp"

namespace cbr::core
{
	void overlay_state_store::publish(std::vector<overlay_primitive> primitives)
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		m_primitives = std::move(primitives);
		m_has_data   = true;
	}

	void overlay_state_store::clear()
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		m_primitives.clear();
		m_has_data = false;
	}

	bool overlay_state_store::take(std::vector<overlay_primitive>& out) const
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		if (!m_has_data)
		{
			out.clear();
			return false;
		}
		out = m_primitives;
		return true;
	}

	bool overlay_state_store::has_data() const
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		return m_has_data;
	}
} // namespace cbr::core
