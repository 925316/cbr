#include "core/overlay_preferences.hpp"

namespace cbr::core
{
	bool overlay_preferences::overlay_enabled() const
	{
		return m_overlay_enabled.load(std::memory_order_acquire);
	}

	void overlay_preferences::set_overlay_enabled(bool enabled)
	{
		m_overlay_enabled.store(enabled, std::memory_order_release);
	}
}
