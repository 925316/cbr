#pragma once

#include <cstdint>
#include <vector>

namespace cbr::core
{
	struct frame
	{
		int screen_x       = 0; // capture region top-left, screen coords
		int screen_y       = 0;
		int screen_w       = 0; // capture region size, source screen pixels
		int screen_h       = 0;
		int width          = 0; // capture buffer width (may be scaled)
		int height         = 0;
		double to_screen_x = 1.0; // buffer pixel -> screen pixel scale
		double to_screen_y = 1.0;
		std::vector<std::uint32_t> bgra; // BGRA, 4 bytes per pixel, length width*height
	};
}
