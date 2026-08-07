#pragma once

#include <atomic>

namespace cbr::core
{
	// UI preferences (overlay toggle) kept separate from worker lifecycle state.
	class overlay_preferences
	{
	public:
		bool overlay_enabled() const;
		void set_overlay_enabled(bool enabled);

	private:
		std::atomic<bool> m_overlay_enabled{true};
	};
}
