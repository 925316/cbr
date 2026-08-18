#pragma once

#include <atomic>

namespace cbr::core
{
	class overlay_preferences
	{
	public:
		bool overlay_enabled() const;
		void set_overlay_enabled(bool enabled);

	private:
		std::atomic<bool> m_overlay_enabled{true};
	};
}
