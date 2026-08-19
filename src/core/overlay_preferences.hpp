#pragma once

#include <atomic>

namespace cbr::core
{
	class overlay_preferences
	{
	public:
		bool overlay_enabled() const;

	private:
		std::atomic<bool> m_overlay_enabled{true};
	};
}
