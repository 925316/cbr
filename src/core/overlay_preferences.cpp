#include "core/overlay_preferences.hpp"

namespace cbr::core
{
	bool overlay_preferences::overlay_enabled() const
	{
		return m_overlay_enabled.load(std::memory_order_acquire);
	}
}
