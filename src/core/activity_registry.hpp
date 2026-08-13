#pragma once

#include "core/activity.hpp"
#include "core/activity_context.hpp"

#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace cbr::core
{
	// Owns all activity objects (exclusive unique_ptr) and answers "which
	// activity is currently on screen" in registration order.
	// The registry holds no HWND, no capture object, and no worker thread.
	class activity_registry
	{
	public:
		activity_registry()                                    = default;
		activity_registry(const activity_registry&)            = delete;
		activity_registry& operator=(const activity_registry&) = delete;

		// Constructs an activity in-place with the given context and owns it.
		// Registration order == detection order (slider -> flashing -> ...).
		template<typename ActivityT, typename... Args>
		ActivityT& add(Args&&... args);

		// Returns the first activity whose detect_active() reports detected,
		// in registration order; nullptr if none. Detection reuses the worker's
		// latest captured frame and does not capture again.
		activity* detect_in_order();

		// Category code of a registered activity: its own two-letter code
		// (e.g. "SR" for flashing), or "N/A" when the pointer is not registered.
		// The old "A1".."A5" registration-order numbering was a spec placeholder.
		std::string category_of(const activity* target) const;

		// Hides the overlay of every registered activity.
		void hide_all_overlays();

		// Calls fn(ActivityT&) for every registered activity.
		template<typename Fn>
		void for_each_activity(Fn&& fn);

	private:
		std::vector<std::unique_ptr<activity>> m_activities;
	};

	template<typename ActivityT, typename... Args>
	ActivityT& activity_registry::add(Args&&... args)
	{
		auto instance  = std::make_unique<ActivityT>(std::forward<Args>(args)...);
		ActivityT& ref = *instance;
		m_activities.push_back(std::move(instance));
		return ref;
	}

	template<typename Fn>
	void activity_registry::for_each_activity(Fn&& fn)
	{
		for (auto& entry : m_activities)
		{
			fn(*entry);
		}
	}
} // namespace cbr::core
