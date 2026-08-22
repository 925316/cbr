#pragma once

#include "core/frame.hpp"

#include <algorithm>
#include <cmath>
#include <vector>

namespace cbr::common
{
	struct rect
	{
		int x = 0;
		int y = 0;
		int w = 0;
		int h = 0;

		int right() const
		{
			return x + w;
		}
		int bottom() const
		{
			return y + h;
		}
		int cx() const
		{
			return x + w / 2;
		}
		int cy() const
		{
			return y + h / 2;
		}
	};

	// Origin and scale of the locking capture's frame, in screen space.
	// Converts between that fixed lock frame and any later capture frame (local).
	struct lock_space
	{
		int screen_x       = 0;
		int screen_y       = 0;
		double to_screen_x = 1.0;
		double to_screen_y = 1.0;

		int to_local_x(const core::frame& f, int lock_x) const
		{
			const double screen = screen_x + lock_x * to_screen_x;
			return static_cast<int>(std::lround((screen - f.screen_x) / std::max(0.0001, f.to_screen_x)));
		}
		int to_local_y(const core::frame& f, int lock_y) const
		{
			const double screen = screen_y + lock_y * to_screen_y;
			return static_cast<int>(std::lround((screen - f.screen_y) / std::max(0.0001, f.to_screen_y)));
		}
		int to_lock_x(const core::frame& f, int local_x) const
		{
			const double screen = f.screen_x + local_x * f.to_screen_x;
			return static_cast<int>(std::lround((screen - screen_x) / std::max(0.0001, to_screen_x)));
		}
		int to_lock_y(const core::frame& f, int local_y) const
		{
			const double screen = f.screen_y + local_y * f.to_screen_y;
			return static_cast<int>(std::lround((screen - screen_y) / std::max(0.0001, to_screen_y)));
		}
		int size_to_local(double lock_px, const core::frame& f) const
		{
			const double screen = lock_px * to_screen_x;
			return std::max(1, static_cast<int>(std::lround(screen / std::max(0.0001, f.to_screen_x))));
		}
		int size_to_lock(double local_px, const core::frame& f) const
		{
			const double screen = local_px * f.to_screen_x;
			return std::max(1, static_cast<int>(std::lround(screen / std::max(0.0001, to_screen_x))));
		}
		int to_screen_x_from_lock(int lock_x) const
		{
			return static_cast<int>(std::lround(screen_x + lock_x * to_screen_x));
		}
		int to_screen_y_from_lock(int lock_y) const
		{
			return static_cast<int>(std::lround(screen_y + lock_y * to_screen_y));
		}
	};

	inline std::vector<rect> dedupe_rects(std::vector<rect> input, int tolerance)
	{
		std::sort(input.begin(), input.end(), [](const rect& a, const rect& b) {
			return a.w * a.h > b.w * b.h;
		});

		std::vector<rect> kept;
		kept.reserve(input.size());
		for (const rect& candidate : input)
		{
			bool duplicate = false;
			for (const rect& existing : kept)
			{
				const int dx = candidate.cx() - existing.cx();
				const int dy = candidate.cy() - existing.cy();
				if (std::hypot(dx, dy) > tolerance)
				{
					continue;
				}
				const int width_tolerance  = std::max(tolerance, existing.w * 8 / 100);
				const int height_tolerance = std::max(tolerance, existing.h * 8 / 100);
				if (std::abs(candidate.w - existing.w) <= width_tolerance && std::abs(candidate.h - existing.h) <= height_tolerance)
				{
					duplicate = true;
					break;
				}
			}
			if (!duplicate)
			{
				kept.push_back(candidate);
			}
		}

		std::sort(kept.begin(), kept.end(), [](const rect& a, const rect& b) {
			return a.y != b.y ? a.y < b.y : a.x < b.x;
		});
		return kept;
	}
}
