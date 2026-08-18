#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace cbr::core
{
	// A drawing snapshot published by an activity (worker thread) and consumed
	// by the overlay (UI thread). Coordinates are screen / game-window pixels
	// (already converted via frame scale), converted to ImDrawList commands on
	// the UI thread.
	struct overlay_primitive
	{
		enum class kind
		{
			rect,            // outline rect (x1,y1,x2,y2) with rounding + thickness
			rect_filled,     // filled rect
			line,            // line (x1,y1)-(x2,y2) with thickness
			triangle_filled, // filled triangle (x1,y1)(x2,y2)(x3,y3)
			circle,          // outline circle at (x1,y1) with radius + thickness
			circle_filled,   // filled circle at (x1,y1) with radius
			text,            // text at (x1,y1) in the overlay font
		};

		kind kind_          = kind::rect_filled;
		float x1            = 0.0f;
		float y1            = 0.0f;
		float x2            = 0.0f;
		float y2            = 0.0f;
		float x3            = 0.0f;
		float y3            = 0.0f;
		std::uint32_t color = 0xFFFFFFFF; // IM_COL32 (RGBA, alpha ignored on background)
		float rounding      = 0.0f;
		float thickness     = 1.0f;
		float radius        = 0.0f; // circle / circle_filled only
		int segments        = 0;    // circle tessellation; 0 lets imgui pick
		std::string text;           // text kind only
	};

	// Mutex-protected shared drawing state between the worker (writer) and the
	// UI thread (reader). The UI thread calls take() once per frame; an empty
	// snapshot means "nothing to draw" and the overlay skips rendering.
	class overlay_state_store
	{
	public:
		overlay_state_store()                                      = default;
		overlay_state_store(const overlay_state_store&)            = delete;
		overlay_state_store& operator=(const overlay_state_store&) = delete;

		// worker thread: publish a full snapshot, replacing any previous one.
		void publish(std::vector<overlay_primitive> primitives);
		// worker thread: hide the overlay (clear the snapshot).
		void clear();
		// UI thread: take a copy of the latest snapshot; returns false when empty.
		bool take(std::vector<overlay_primitive>& out) const;
		// UI thread: cheap emptiness check.
		bool has_data() const;

	private:
		mutable std::mutex m_mutex;
		std::vector<overlay_primitive> m_primitives;
		bool m_has_data = false;
	};
} // namespace cbr::core
