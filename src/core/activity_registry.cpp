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
		for (const auto& entry : m_activities)
		{
			if (entry.get() == target)
			{
				return entry->category_code();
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
