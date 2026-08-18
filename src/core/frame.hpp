#pragma once

#include <cstdint>
#include <vector>

namespace cbr::core
{
	struct frame
	{
		// screen_* are screen coordinates; the capture buffer may be scaled.
		int screen_x       = 0;
		int screen_y       = 0;
		int screen_w       = 0;
		int screen_h       = 0;
		int width          = 0;
		int height         = 0;
		double to_screen_x = 1.0;
		double to_screen_y = 1.0;
		std::vector<std::uint32_t> bgra; // length == width * height
	};
}
