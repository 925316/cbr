#include "core/activity_registry.hpp"

namespace cbr::core
{
	activity* activity_registry::detect_in_order()
	{
		for (auto& entry : m_activities)
		{
			if (entry->detect_active() == detection_result::detected)
			{
				return entry.get();
			}
		}
		return nullptr;
	}

	std::string activity_registry::category_of(const activity* target) const
	{
		for (std::size_t i = 0; i < m_activities.size(); ++i)
		{
			if (m_activities[i].get() == target)
			{
				return "A" + std::to_string(i + 1); // registration order == detection order
			}
		}
		return "N/A";
	}

	void activity_registry::hide_all_overlays()
	{
		for (auto& entry : m_activities)
		{
			entry->hide_overlay();
		}
	}
} // namespace cbr::core
