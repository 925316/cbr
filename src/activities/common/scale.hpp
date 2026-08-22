#pragma once

#include "core/frame.hpp"

#include <algorithm>
#include <cmath>

namespace cbr::common
{
	inline constexpr double baseline_screen_height_px = 1080.0;
	inline constexpr double min_scale                 = 0.45;
	inline constexpr double max_scale                 = 2.25;

	inline double clamp_scale(double scale)
	{
		return std::clamp(scale, min_scale, max_scale);
	}

	inline double analysis_scale(const core::frame& f)
	{
		const double h = static_cast<double>(std::min(f.height, 1080));
		return clamp_scale(h / baseline_screen_height_px);
	}

	inline int scaled_px(double value, double scale)
	{
		return std::max(1, static_cast<int>(std::lround(value * clamp_scale(scale))));
	}
}
