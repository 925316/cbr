#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace cbr::common
{
	// Pixel format is 32-bit BGRA:
	//   r = (px >> 16) & 0xff, g = (px >> 8) & 0xff, b = px & 0xff
	inline std::uint8_t r_of(std::uint32_t px)
	{
		return static_cast<std::uint8_t>((px >> 16) & 0xff);
	}
	inline std::uint8_t g_of(std::uint32_t px)
	{
		return static_cast<std::uint8_t>((px >> 8) & 0xff);
	}
	inline std::uint8_t b_of(std::uint32_t px)
	{
		return static_cast<std::uint8_t>(px & 0xff);
	}

	// BT.601 luma.
	inline int gray_of(std::uint32_t px)
	{
		return (77 * r_of(px) + 150 * g_of(px) + 29 * b_of(px)) >> 8;
	}

	// All channels above a floor with the r-g and r-b spreads bounded.
	inline bool is_white(std::uint32_t px, int min_brightness, int max_pairwise_diff)
	{
		const int r = r_of(px), g = g_of(px), b = b_of(px);
		return r >= min_brightness && g >= min_brightness && b >= min_brightness &&
		       std::abs(r - g) <= max_pairwise_diff && std::abs(r - b) <= max_pairwise_diff;
	}

	inline bool is_level_line(std::uint32_t px)
	{
		const int r = r_of(px), g = g_of(px), b = b_of(px);
		const bool cyan = g > 120 && b > 120 && r < 110 && (g - r) > 25 && (b - r) > 25;
		return gray_of(px) >= 140 && !cyan;
	}

	inline bool is_blue(std::uint32_t px)
	{
		const int r = r_of(px), g = g_of(px), b = b_of(px);
		const bool cyan        = g > 95 && b > 105 && r < 115 && (g - r) > 28 && (b - r) > 28;
		const bool bright_cyan = g > 145 && b > 145 && r < 150 && (g + b) > (2 * r + 80);
		return cyan || bright_cyan;
	}

	inline bool is_red(std::uint32_t px)
	{
		const int r = r_of(px), g = g_of(px), b = b_of(px);
		return r >= 165 && g <= 95 && b <= 95 && r >= g + 70 && r >= b + 70;
	}

	inline bool is_yellow(std::uint32_t px)
	{
		const int r = r_of(px), g = g_of(px), b = b_of(px);
		return r >= 185 && g >= 145 && b <= 95 && r >= b + 90 && g >= b + 55 && std::abs(r - g) <= 95;
	}

	inline bool is_green(std::uint32_t px, int minimum = 65)
	{
		const int r = r_of(px), g = g_of(px), b = b_of(px);
		return g >= minimum && g * 100 > r * 128 && g * 100 > b * 120;
	}

	// Reserved for the sort activity: checks the full spread (max-min), which
	// bounds |g-b| as well, unlike the pairwise is_white().
	inline bool is_white_165(std::uint32_t px)
	{
		const int r = r_of(px), g = g_of(px), b = b_of(px);
		const int mn = std::min(r, std::min(g, b));
		const int mx = std::max(r, std::max(g, b));
		return mn >= 165 && mx - mn <= 65;
	}

	inline bool is_wall(std::uint32_t px)
	{
		const int r = r_of(px), g = g_of(px), b = b_of(px);
		const int mx    = std::max(r, std::max(g, b));
		const int mn    = std::min(r, std::min(g, b));
		const int delta = mx - mn;
		if (mx == 0)
		{
			return false;
		}
		const int sat = (255 * delta) / mx;
		if (sat < 175)
		{
			return false;
		}
		if (mx < 45 || mx > 125)
		{
			return false;
		}
		// Hue on OpenCV-compatible 0..179 scale.
		int hue = 0;
		if (delta != 0)
		{
			double h = 0.0;
			if (r == mx)
			{
				h = 60.0 * (static_cast<double>(g - b) / delta);
			}
			else if (g == mx)
			{
				h = 60.0 * (2.0 + static_cast<double>(b - r) / delta);
			}
			else
			{
				h = 60.0 * (4.0 + static_cast<double>(r - g) / delta);
			}
			if (h < 0)
			{
				h += 360.0;
			}
			hue = static_cast<int>(std::lround(h / 2.0));
		}
		return hue >= 65 && hue <= 95 && (g - b) >= 39;
	}

	inline bool is_signal_head(std::uint32_t px)
	{
		const int r = r_of(px), g = g_of(px), b = b_of(px);
		if (g < 185 || g < b || g < r)
		{
			return false;
		}
		const int delta = g - std::min(r, b);
		return 255 * delta >= 130 * g && 60 * (b - r) >= 9 * delta;
	}

	inline bool is_result(std::uint32_t px)
	{
		const int r = r_of(px), g = g_of(px), b = b_of(px);
		const bool success_green = g >= 150 && g - r >= 55 && g - b >= 25;
		const bool failure_red   = r >= 150 && r - g >= 55 && r - b >= 25;
		return success_green || failure_red;
	}
}
