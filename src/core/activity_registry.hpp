#pragma once

#include "core/activity.hpp"
#include "core/activity_context.hpp"

#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace cbr::core
{
	class activity_registry
	{
	public:
		activity_registry()                                    = default;
		activity_registry(const activity_registry&)            = delete;
		activity_registry& operator=(const activity_registry&) = delete;

		// Registration order == detection order (slider -> flashing -> ...).
		template<typename ActivityT, typename... Args>
		ActivityT& add(Args&&... args);

		activity* detect_in_order();

		// Two-letter category code, or "N/A" when target is not registered.
		std::string category_of(const activity* target) const;

		void hide_all_overlays();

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
