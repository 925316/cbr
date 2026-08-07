#pragma once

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

	// Sort by area descending, drop rects whose center is within tolerance and
	// whose width/height differ by at most max(tolerance, 8% of the kept rect),
	// then sort the survivors by (y, x) ascending.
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
