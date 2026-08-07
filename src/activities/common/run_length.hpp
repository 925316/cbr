#pragma once

#include <utility>
#include <vector>

namespace cbr::common
{
	// Returns all contiguous segments [s, e) of values[begin..end) where
	// every value[i] >= threshold and the segment length >= min_width.
	inline std::vector<std::pair<int, int>> group_runs(const std::vector<int>& values, int begin, int end, int threshold, int min_width)
	{
		std::vector<std::pair<int, int>> runs;
		int start = -1;
		for (int i = begin; i < end; ++i)
		{
			if (values[i] >= threshold)
			{
				if (start < 0)
				{
					start = i;
				}
				continue;
			}
			if (start >= 0)
			{
				if (i - start >= min_width)
				{
					runs.emplace_back(start, i);
				}
				start = -1;
			}
		}
		if (start >= 0 && end - start >= min_width)
		{
			runs.emplace_back(start, end);
		}
		return runs;
	}
}
