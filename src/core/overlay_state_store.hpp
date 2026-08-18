#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace cbr::core
{
	struct overlay_primitive
	{
		enum class kind
		{
			rect,
			rect_filled,
			line,
			triangle_filled,
			circle,
			circle_filled,
			text,
		};

		kind kind_          = kind::rect_filled;
		float x1            = 0.0f;
		float y1            = 0.0f;
		float x2            = 0.0f;
		float y2            = 0.0f;
		float x3            = 0.0f;
		float y3            = 0.0f;
		std::uint32_t color = 0xFFFFFFFF; // IM_COL32 (RGBA)
		float rounding      = 0.0f;
		float thickness     = 1.0f;
		float radius        = 0.0f;
		int segments        = 0;
		std::string text;
	};

	// Written by the worker thread, read by the UI thread once per frame.
	class overlay_state_store
	{
	public:
		overlay_state_store()                                      = default;
		overlay_state_store(const overlay_state_store&)            = delete;
		overlay_state_store& operator=(const overlay_state_store&) = delete;

		void publish(std::vector<overlay_primitive> primitives);
		void clear();
		bool take(std::vector<overlay_primitive>& out) const;
		bool has_data() const;

	private:
		mutable std::mutex m_mutex;
		std::vector<overlay_primitive> m_primitives;
		bool m_has_data = false;
	};
} // namespace cbr::core
