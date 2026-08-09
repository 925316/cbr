#include "activities/slider.hpp"

#include "activities/common/color.hpp"
#include "activities/common/input_simulator.hpp"
#include "activities/common/run_length.hpp"
#include "core/dispatcher.hpp" // status_sink full definition
#include "core/logger.hpp"
#include "core/overlay_preferences.hpp"
#include "core/overlay_state_store.hpp"
#include "core/runtime_control.hpp"
#include "core/screen_capture.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <imgui.h>
#include <limits>
#include <string>
#include <thread>
#include <utility>
#include <windows.h>

namespace cbr::activities
{
	namespace
	{
		constexpr double baseline_screen_height_px      = 1080.0;
		constexpr double edge_trigger_zone_px           = 80.0;
		constexpr double min_usable_velocity_px_per_sec = 25.0;
		constexpr double late_grace_seconds             = 0.010;
		constexpr double invalid_prediction_seconds     = 999.0;
		constexpr WORD main_enter_scan_code             = 0x1C;
		constexpr double min_scale                      = 0.45;
		constexpr double max_scale                      = 2.25;
		const std::chrono::milliseconds cooldown_after_press(170);

		double clamp_scale(double scale)
		{
			return std::clamp(scale, min_scale, max_scale);
		}

		#ifndef NDEBUG
		// Debug: write a captured frame as a 32-bit BGRA BMP next to the executable.
		// Used to inspect what the slider actually looks like on screen (the gap's
		// true shape/position) when automated yellow detection disagrees with reality.
		void dump_frame_bmp(const core::frame& f, int seq)
		{
			if (f.width <= 0 || f.height <= 0 || f.bgra.empty())
			{
				return;
			}

			const std::uint32_t row_bytes = static_cast<std::uint32_t>(f.width) * 4u;
			const std::uint32_t data_size = row_bytes * static_cast<std::uint32_t>(f.height);
			const std::uint32_t file_size = 14u + 40u + data_size;

			std::vector<std::uint8_t> bmp(file_size, 0);
			// BITMAPFILEHEADER
			bmp[0]  = 'B';
			bmp[1]  = 'M';
			bmp[2]  = static_cast<std::uint8_t>(file_size & 0xff);
			bmp[3]  = static_cast<std::uint8_t>((file_size >> 8) & 0xff);
			bmp[4]  = static_cast<std::uint8_t>((file_size >> 16) & 0xff);
			bmp[5]  = static_cast<std::uint8_t>((file_size >> 24) & 0xff);
			bmp[10] = 14u + 40u;
			// BITMAPINFOHEADER (40 bytes, BI_RGB, 32bpp top-down)
			bmp[14] = 40u;
			bmp[18] = static_cast<std::uint8_t>(f.width & 0xff);
			bmp[19] = static_cast<std::uint8_t>((f.width >> 8) & 0xff);
			bmp[20] = static_cast<std::uint8_t>((f.width >> 16) & 0xff);
			bmp[21] = static_cast<std::uint8_t>((f.width >> 24) & 0xff);
			bmp[22] = static_cast<std::uint8_t>((f.height & 0xff) ^ 0xff); // negative height = top-down
			bmp[23] = static_cast<std::uint8_t>(((f.height >> 8) & 0xff) ^ 0xff);
			bmp[24] = static_cast<std::uint8_t>(((f.height >> 16) & 0xff) ^ 0xff);
			bmp[25] = static_cast<std::uint8_t>(((f.height >> 24) & 0xff) ^ 0xff);
			bmp[26] = 1u;  // planes
			bmp[28] = 32u; // bpp
			// Pixel data: frame.bgra is already BGRA, same layout as a 32-bit BMP.
			std::memcpy(bmp.data() + 54u, f.bgra.data(), data_size);

			wchar_t exe_path[MAX_PATH] = {};
			GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
			std::wstring dir(exe_path);
			const auto slash = dir.find_last_of(L"\\/");
			if (slash != std::wstring::npos)
			{
				dir.resize(slash + 1);
			}
			wchar_t path[MAX_PATH] = {};
			wsprintfW(path, L"%sslider_dbg_%02d.bmp", dir.c_str(), seq);
			HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
			if (h == INVALID_HANDLE_VALUE)
			{
				return;
			}
			DWORD written = 0;
			WriteFile(h, bmp.data(), file_size, &written, nullptr);
			CloseHandle(h);
		}
		#endif
	}

	slider::slider(core::activity_context context) :
	    m_capture(context.capture),
	    m_runtime(context.runtime),
	    m_preferences(context.preferences),
	    m_log(context.log),
	    m_sink(context.sink),
	    m_overlay(context.overlay),
	    m_input(context.input)
	{
	}

	double slider::analysis_scale(const core::frame& f) const
	{
		const double h = static_cast<double>(std::min(f.height, 1080));
		return clamp_scale(h / baseline_screen_height_px);
	}

	int slider::scaled_px(double value, double scale) const
	{
		return std::max(1, static_cast<int>(std::lround(value * clamp_scale(scale))));
	}

	bool slider::locate_red_bar(const core::frame& f)
	{
		const int x_begin = f.width / 32;
		const int x_end   = f.width - f.width / 32;
		const int y_begin = f.height / 12;
		const int y_end   = f.height - f.height / 12;

		// Row scan: count red pixels per row across the whole search band.
		std::vector<int> row_counts(f.height, 0);
		for (int y = y_begin; y < y_end; ++y)
		{
			const std::uint32_t* row = f.bgra.data() + static_cast<std::size_t>(y) * f.width;
			int count                = 0;
			for (int x = x_begin; x < x_end; ++x)
			{
				if (cbr::common::is_red(row[x]))
				{
					++count;
				}
			}
			row_counts[y] = count;
		}

		int best_count = 0;
		for (int y = y_begin; y < y_end; ++y)
		{
			best_count = std::max(best_count, row_counts[y]);
		}
		const int min_row_count = std::max(120, best_count / 2);
		if (best_count < min_row_count)
		{
			return false;
		}

		// Group consecutive rows that meet the threshold: the red band as a whole.
		auto row_runs = cbr::common::group_runs(row_counts, y_begin, y_end, min_row_count, 3);
		if (row_runs.empty())
		{
			return false;
		}

		// Pick the band whose center is closest to the frame center.
		auto best_run    = row_runs.front();
		double best_dist = std::abs(static_cast<double>(best_run.first + best_run.second) / 2.0 - f.height / 2.0);
		for (const auto& run : row_runs)
		{
			const double center = static_cast<double>(run.first + run.second) / 2.0;
			const double dist   = std::abs(center - f.height / 2.0);
			if (dist < best_dist)
			{
				best_dist = dist;
				best_run  = run;
			}
		}
		const int y1 = best_run.first;
		const int y2 = best_run.second - 1;

		// Horizontal extent: min/max red x over the whole band.
		int x1 = f.width, x2 = 0;
		for (int y = y1; y <= y2; ++y)
		{
			const std::uint32_t* row = f.bgra.data() + static_cast<std::size_t>(y) * f.width;
			for (int x = x_begin; x < x_end; ++x)
			{
				if (cbr::common::is_red(row[x]))
				{
					x1 = std::min(x1, x);
					x2 = std::max(x2, x);
				}
			}
		}

		if (x2 - x1 < 240 || y2 - y1 < 4)
		{
			return false;
		}
		m_red.x = x1;
		m_red.y = y1;
		m_red.w = x2 - x1 + 1;
		m_red.h = y2 - y1 + 1;
		return true;
	}

	std::vector<cbr::common::rect> slider::locate_white_bars(const core::frame& f)
	{
		const double scale = m_analysis_scale;
		const int roi_x1   = std::max(0, m_red.x - scaled_px(25, scale));
		const int roi_x2   = std::min(f.width, m_red.right() + scaled_px(25, scale));
		const int roi_y1   = std::max(0, m_red.cy() - scaled_px(360, scale));
		const int roi_y2   = std::min(f.height, m_red.cy() + scaled_px(360, scale));
		if (roi_x2 <= roi_x1 || roi_y2 <= roi_y1)
		{
			return {};
		}

		// Column statistics: how many white pixels each column holds.
		std::vector<int> col_counts(f.width, 0);
		for (int y = roi_y1; y < roi_y2; ++y)
		{
			const std::uint32_t* row = f.bgra.data() + static_cast<std::size_t>(y) * f.width;
			for (int x = roi_x1; x < roi_x2; ++x)
			{
				if (cbr::common::is_white_210(row[x]))
				{
					++col_counts[x];
				}
			}
		}
		const int col_threshold = std::max(scaled_px(28, scale), (roi_y2 - roi_y1) / 13);
		auto col_runs = cbr::common::group_runs(col_counts, roi_x1, roi_x2, col_threshold, scaled_px(5, scale));

		std::vector<cbr::common::rect> bars;
		for (const auto& run : col_runs)
		{
			const int x1 = run.first;
			const int x2 = run.second - 1;
			if (x2 - x1 + 1 > scaled_px(80, scale))
			{
				continue; // too wide to be a slot bar
			}
			const int width = x2 - x1 + 1;

			// Row grouping inside this column band: top and bottom white blocks.
			std::vector<int> row_counts(f.height, 0);
			for (int y = roi_y1; y < roi_y2; ++y)
			{
				const std::uint32_t* row = f.bgra.data() + static_cast<std::size_t>(y) * f.width;
				int count                = 0;
				for (int x = x1; x <= x2; ++x)
				{
					if (cbr::common::is_white_210(row[x]))
					{
						++count;
					}
				}
				row_counts[y] = count;
			}
			const int row_threshold = std::max(scaled_px(3, scale), width / 3);
			auto row_runs = cbr::common::group_runs(row_counts, roi_y1, roi_y2, row_threshold, scaled_px(12, scale));
			if (row_runs.size() < 2)
			{
				continue;
			}
			// Pair two blocks: vertical gap in [6, 70], both heights >= 28.
			int best_score  = std::numeric_limits<int>::min();
			int best_top    = 0;
			int best_bottom = 0;
			for (std::size_t i = 0; i + 1 < row_runs.size(); ++i)
			{
				const int top_y1 = row_runs[i].first;
				const int top_y2 = row_runs[i].second - 1;
				for (std::size_t j = i + 1; j < row_runs.size(); ++j)
				{
					const int bot_y1 = row_runs[j].first;
					const int bot_y2 = row_runs[j].second - 1;
					const int top_h  = top_y2 - top_y1 + 1;
					const int bot_h  = bot_y2 - bot_y1 + 1;
					const int gap    = bot_y1 - top_y2;
					if (gap < scaled_px(6, scale) || gap > scaled_px(70, scale))
					{
						continue;
					}
					if (top_h < scaled_px(28, scale) || bot_h < scaled_px(28, scale))
					{
						continue;
					}
					const int pair_center = (top_y2 + bot_y1) / 2;
					const int score = top_h + bot_h - std::abs(top_h - bot_h) - std::abs(pair_center - m_red.cy()) / 3;
					if (score > best_score)
					{
						best_score  = score;
						best_top    = top_y1;
						best_bottom = bot_y2;
					}
				}
			}
			if (best_score < 0)
			{
				continue;
			}
			cbr::common::rect bar;
			bar.x = x1;
			bar.y = best_top;
			bar.w = width;
			bar.h = best_bottom - best_top + 1;
			bars.push_back(bar);
		}
		std::sort(bars.begin(), bars.end(), [](const cbr::common::rect& a, const cbr::common::rect& b) {
			return a.x < b.x;
		});
		if (bars.size() > 8)
		{
			bars.resize(8);
		}
		return bars;
	}

	bool slider::build_search_cells(const std::vector<cbr::common::rect>& bars)
	{
		if (bars.size() < 2)
		{
			return false;
		}
		// Use every real white bar position we detected - draw what we see, no
		// template. When a bar is missing (edge noise, occlusion) fill the gap by
		// extrapolating from the median spacing, so the search still covers 8 slots.
		m_slots.clear();
		m_slots.reserve(8);
		for (const cbr::common::rect& b : bars)
		{
			slot_model slot;
			slot.x1 = b.x;
			slot.x2 = b.right();
			m_slots.push_back(slot);
		}

		if (m_slots.size() < 8)
		{
			// Median spacing of the bars we actually saw.
			std::vector<int> gaps;
			for (std::size_t i = 1; i < m_slots.size(); ++i)
			{
				gaps.push_back(m_slots[i].x1 - m_slots[i - 1].x1);
			}
			std::sort(gaps.begin(), gaps.end());
			const int median_gap = gaps.empty() ? 0 : gaps[gaps.size() / 2];
			const int median_w   = [&bars]() {
                std::vector<int> ws;
                for (const cbr::common::rect& b : bars)
                {
                    ws.push_back(b.w);
                }
                std::sort(ws.begin(), ws.end());
                return ws.empty() ? 0 : ws[ws.size() / 2];
			}();
			// Prefer filling on the left (the common miss is the leftmost bar);
			// then on the right until we reach 8 slots.
			const int left_step = m_slots.front().x1 - median_gap;
			int left_x          = left_step - median_gap;
			while (m_slots.size() < 8 && left_x + median_w > 0)
			{
				slot_model slot;
				slot.x1 = left_x;
				slot.x2 = left_x + median_w;
				m_slots.insert(m_slots.begin(), slot);
				left_x -= median_gap;
			}
			const int right_x = m_slots.back().x2 + median_gap;
			while (m_slots.size() < 8)
			{
				slot_model slot;
				slot.x1 = right_x;
				slot.x2 = right_x + median_w;
				m_slots.push_back(slot);
			}
		}

		// Keep slots sorted by x (fills insert on both ends).
		std::sort(m_slots.begin(), m_slots.end(), [](const slot_model& a, const slot_model& b) {
			return a.x1 < b.x1;
		});
		return true;
	}

	slider::yellow_measure slider::measure_yellow_gap_for_bar(const core::frame& f, const slot_model& bar)

	{
		const double scale = m_analysis_scale;

		const double local_scale = scale / std::max(0.0001, (f.to_screen_x + f.to_screen_y) * 0.5);

		// Geometry is stored in locking-frame space; focused captures are sub-frames,

		// so convert to this frame's local space before touching pixels.

		const int sx1 = std::clamp(to_local_x(f, bar.x1), 0, f.width - 1);

		const int sx2 = std::clamp(to_local_x(f, bar.x2), 0, f.width - 1);

		if (sx2 <= sx1)

		{
			return yellow_measure{};
		}

		// The yellow marker renders as a ~3px hollow frame around the ACTIVE slot:
		// top/bottom horizontal caps plus left/right vertical rails. Scanning the
		// full slot width would let the rails keep every mid row above the threshold,
		// collapsing the whole height into one run -> runs.size() < 2 -> no pair.
		// Instead scan a narrow strip around the slot centre (kYellowCenterStripHalf
		// WidthPx = 8): there the rails fall outside the strip, only the two caps
		// remain, and the gap between them is the slot's gap position. The
		// crosshair goes on the middle of that gap - not on a pixel centroid.
		const int cell_center = (sx1 + sx2) / 2;
		const int strip_half  = scaled_px(8, local_scale);
		const int scan_x1     = std::clamp(cell_center - strip_half, 0, f.width - 1);
		const int scan_x2     = std::clamp(cell_center + strip_half, 0, f.width - 1);

		// Vertical search window follows the red bar (old project: red.center_y +- 320).
		const int center_y = to_local_y(f, m_red.cy());
		const int y1       = std::max(0, center_y - scaled_px(320, local_scale));
		const int y2       = std::min(f.height - 1, center_y + scaled_px(320, local_scale));
		if (y2 <= y1)
		{
			return yellow_measure{};
		}

		// Per-row yellow counts on the centre strip.
		std::vector<int> row_count(static_cast<std::size_t>(f.height), 0);
		for (int y = y1; y <= y2; ++y)
		{
			int count                = 0;
			const std::uint32_t* row = f.bgra.data() + static_cast<std::size_t>(y) * f.width;
			for (int x = scan_x1; x <= scan_x2; ++x)
			{
				if (cbr::common::is_yellow(row[x]))
				{
					++count;
				}
			}
			row_count[static_cast<std::size_t>(y)] = count;
		}

		auto runs = cbr::common::group_runs(row_count, y1, y2 + 1, scaled_px(2, local_scale), scaled_px(1, local_scale));
		if (runs.size() < 2)
		{
			return yellow_measure{};
		}

		// Pair an upper run with a lower run: gap in [8, 95] px (scaled). Score
		// rewards yellow mass and balanced cap heights, penalises asymmetric caps
		// and off-24px gaps (old project's MeasureYellowGapForBar scoring).
		std::pair<int, int> top_run{};
		std::pair<int, int> bottom_run{};
		int yellow_pixels = 0;
		int best_score    = std::numeric_limits<int>::min();
		bool found_pair   = false;
		for (std::size_t i = 0; i + 1 < runs.size(); ++i)
		{
			// group_runs returns half-open [first, second): second is the first row
			// that failed the threshold and may equal f.height when the run reaches
			// the frame bottom. Convert to inclusive bounds (as locate_white_bars
			// does) so the pixel loops can never index row_count past its end.
			const int top_y1 = runs[i].first;
			const int top_y2 = runs[i].second - 1;
			for (std::size_t j = i + 1; j < runs.size(); ++j)
			{
				const int bot_y1        = runs[j].first;
				const int bot_y2        = runs[j].second - 1;
				const int vertical_gap  = bot_y1 - top_y2;
				const int top_height    = top_y2 - top_y1 + 1;
				const int bottom_height = bot_y2 - bot_y1 + 1;
				if (vertical_gap < scaled_px(8, local_scale) || vertical_gap > scaled_px(95, local_scale))
				{
					continue;
				}

				int pair_pixels = 0;
				for (int y = top_y1; y <= top_y2; ++y)
				{
					pair_pixels += row_count[static_cast<std::size_t>(y)];
				}
				for (int y = bot_y1; y <= bot_y2; ++y)
				{
					pair_pixels += row_count[static_cast<std::size_t>(y)];
				}

				const int balance_penalty = std::abs(top_height - bottom_height) * 2;
				const int gap_penalty     = std::abs(vertical_gap - scaled_px(24, local_scale));
				const int score           = pair_pixels + top_height + bottom_height - balance_penalty - gap_penalty;
				if (score > best_score)
				{
					best_score    = score;
					top_run       = runs[i];
					bottom_run    = runs[j];
					yellow_pixels = pair_pixels;
					found_pair    = true;
				}
			}
		}
		if (!found_pair)
		{
			return yellow_measure{};
		}

		// Crosshair goes on the middle of the gap between the two caps.
		yellow_measure result;
		result.score    = yellow_pixels;
		result.center_y = to_full_y(f, (top_run.second - 1 + bottom_run.first) / 2);
		return result;
	}

	bool slider::analyze_frame(const core::frame& f)
	{
		m_analysis_scale = analysis_scale(f);
		if (!locate_red_bar(f))
		{
			return false;
		}
		std::vector<cbr::common::rect> bars = locate_white_bars(f);
		if (bars.size() < 2)
		{
			return false;
		}
		if (!build_search_cells(bars))
		{
			return false;
		}
		m_geometry_locked  = true;
		m_lock_screen_x    = f.screen_x;
		m_lock_screen_y    = f.screen_y;
		m_lock_frame_w     = f.width;
		m_lock_frame_h     = f.height;
		m_lock_to_screen_x = f.to_screen_x;
		m_lock_to_screen_y = f.to_screen_y;
		build_tracking_region(f);
		return true;
	}

	bool slider::analyze_locked_geometry(const core::frame& f)
	{
		// Locked geometry is valid only while the red bar stays inside the frame.
		// The bounds check uses the locking frame size because focused captures are sub-frames.
		if (m_red.x < 0 || m_red.y < 0 || m_red.right() > m_lock_frame_w || m_red.bottom() > m_lock_frame_h)
		{
			return false;
		}
		// m_analysis_scale stays pinned to the locking frame; a focused capture is a
		// sub-frame and must not re-derive scale from its smaller height.
		return true;
	}

	int slider::to_local_x(const core::frame& f, int full_x) const
	{
		const double screen_x = m_lock_screen_x + full_x * m_lock_to_screen_x;
		return static_cast<int>(std::lround((screen_x - f.screen_x) / std::max(0.0001, f.to_screen_x)));
	}

	int slider::to_local_y(const core::frame& f, int full_y) const
	{
		const double screen_y = m_lock_screen_y + full_y * m_lock_to_screen_y;
		return static_cast<int>(std::lround((screen_y - f.screen_y) / std::max(0.0001, f.to_screen_y)));
	}

	int slider::to_full_y(const core::frame& f, int local_y) const
	{
		const double screen_y = f.screen_y + local_y * f.to_screen_y;
		return static_cast<int>(std::lround((screen_y - m_lock_screen_y) / std::max(0.0001, m_lock_to_screen_y)));
	}

	int slider::to_screen_x_from_lock(int full_x) const
	{
		return static_cast<int>(std::lround(m_lock_screen_x + full_x * m_lock_to_screen_x));
	}

	int slider::to_screen_y_from_lock(int full_y) const
	{
		return static_cast<int>(std::lround(m_lock_screen_y + full_y * m_lock_to_screen_y));
	}

	void slider::build_tracking_region(const core::frame& f)
	{
		// AGENTS 7.4: x = min_bar_x-45, y = red.center_y-300,
		// w = (max_bar_x-min_bar_x)+90, h = 600 (each scaled).
		if (m_slots.size() < 8)
		{
			m_has_tracking_region = false;
			return;
		}
		const int pad = scaled_px(45, m_analysis_scale);
		int min_x     = m_slots.front().x1;
		int max_x     = m_slots.front().x2;
		for (const slot_model& s : m_slots)
		{
			min_x = std::min(min_x, s.x1);
			max_x = std::max(max_x, s.x2);
		}
		const int half_h    = scaled_px(300, m_analysis_scale);
		const int cx        = m_red.cy();
		m_tracking_region.x = std::max(0, min_x - pad);
		m_tracking_region.y = std::max(0, cx - half_h);
		m_tracking_region.w = std::min(f.width - m_tracking_region.x, (max_x - min_x) + pad * 2);
		m_tracking_region.h = std::min(f.height - m_tracking_region.y, half_h * 2);
		m_has_tracking_region = m_tracking_region.w >= scaled_px(120, m_analysis_scale) && m_tracking_region.h >= scaled_px(120, m_analysis_scale);
	}

	double slider::edge_trigger_error(double velocity, int gap_center_y) const
	{
		if (velocity > 0.0)
		{
			return static_cast<double>(gap_center_y - m_red.y);
		}
		if (velocity < 0.0)
		{
			return static_cast<double>(gap_center_y - m_red.bottom());
		}
		return static_cast<double>(gap_center_y - m_red.cy());
	}

	double slider::estimate_edge_trigger_time(double edge_error, double velocity) const
	{
		const double speed = std::abs(velocity);
		if (std::abs(edge_error) > scaled_px(edge_trigger_zone_px, m_analysis_scale) || speed < min_usable_velocity_px_per_sec)
		{
			return invalid_prediction_seconds;
		}
		if (edge_error * velocity >= 0.0)
		{
			return invalid_prediction_seconds; // moving away from the edge
		}
		return std::abs(edge_error) / speed;
	}

	void slider::add_track_sample(double error)
	{
		const auto now_t = std::chrono::steady_clock::now();
		if (!m_history.empty())
		{
			const track_sample& last = m_history.back();
			const auto elapsed_ms    = std::chrono::duration_cast<std::chrono::milliseconds>(now_t - last.t).count();
			if (std::abs(error - last.error) < 0.75 && elapsed_ms < 80)
			{
				return; // dedupe: too close in space and time
			}
		}
		m_history.push_back({now_t, error});
		if (m_history.size() > 32)
		{
			m_history.erase(m_history.begin(), m_history.begin() + static_cast<long>(m_history.size() - 32));
		}
		// Bounce detection: consecutive displacement directions reversing means the
		// gap hit a red edge and is now on the return leg. Keep only the newest
		// sample so the velocity fit restarts cleanly on the new leg instead of
		// straddling the reversal.
		if (m_history.size() >= 3)
		{
			const std::size_t s = m_history.size();
			const double d1     = m_history[s - 1].error - m_history[s - 2].error;
			const double d2     = m_history[s - 2].error - m_history[s - 3].error;
			if (d1 * d2 < 0.0 && std::abs(d1) >= 1.0 && std::abs(d2) >= 1.0)
			{
				const track_sample bounce = m_history.back();
				m_history.clear();
				m_history.push_back(bounce);
			}
		}
	}

	double slider::estimate_velocity() const
	{
		const std::size_t n = m_history.size();
		if (n < 2)
		{
			return 0.0;
		}
		const auto now_t = std::chrono::steady_clock::now();
		// Short recency window (250ms) + at most 4 samples: the gap bounces at the
		// red edges, so a wider window straddles a reversal and the fitted slope
		// averages toward zero. Cap the age so old-leg samples cannot pollute the
		// new leg after a bounce.
		double sum_w = 0.0, sum_wx = 0.0, sum_wy = 0.0, sum_wxx = 0.0, sum_wxy = 0.0;
		std::size_t used = 0;
		for (std::size_t i = n; i-- > 0;)
		{
			const track_sample& s = m_history[i];
			const double age      = std::chrono::duration<double>(now_t - s.t).count();
			if (age > 0.250)
			{
				break; // history is time-ordered; older than the window: stop
			}
			const double t       = -age; // 0 newest, negative older
			const double recency = std::clamp(1.0 + t / 0.06, 0.0, 1.0);
			const double w       = 0.50 + recency * recency * 3.00;
			sum_w += w;
			sum_wx += w * t;
			sum_wy += w * s.error;
			sum_wxx += w * t * t;
			sum_wxy += w * t * s.error;
			if (++used >= 4)
			{
				break;
			}
		}
		if (used < 2)
		{
			return 0.0;
		}
		const double denom = sum_w * sum_wxx - sum_wx * sum_wx;
		if (std::abs(denom) < 1e-12)
		{
			return 0.0;
		}
		return (sum_w * sum_wxy - sum_wx * sum_wy) / denom;
	}

	bool slider::is_moving() const
	{
		if (m_history.size() < 4)
		{
			return false;
		}
		const std::size_t begin = m_history.size() >= 6 ? m_history.size() - 6 : 0;
		double mn               = m_history[begin].error;
		double mx               = mn;
		for (std::size_t i = begin + 1; i < m_history.size(); ++i)
		{
			mn = std::min(mn, m_history[i].error);
			mx = std::max(mx, m_history[i].error);
		}
		return mx - mn >= 3.0;
	}

	bool slider::is_usable_timing(double seconds) const
	{
		return std::isfinite(seconds) && seconds > 0.0 && seconds < 1.0;
	}

	void slider::press_enter()
	{
		if (!m_input)
		{
			return;
		}
		m_input->scan_down(main_enter_scan_code, false);
		Sleep(42);
		m_input->scan_up(main_enter_scan_code, false);
	}

	void slider::publish_overlay(const core::frame& f)
	{
		if (!m_overlay || !m_preferences || !m_preferences->overlay_enabled())
		{
			return;
		}
		std::vector<core::overlay_primitive> primitives;
		if (m_geometry_locked && m_red.w > 0 && !m_slots.empty())
		{
			const double sx = f.to_screen_x;
			const double sy = f.to_screen_y;

			// The geometry (m_red, m_slots) lives in the LOCKING frame space; after
			// a focused capture the current frame f is a sub-frame whose
			// to_screen_x/y only scale the sub-frame (usually 1.0) and whose
			// screen_x/y is the sub-region's screen origin - neither can scale the
			// locked coords. The overlay window covers the game client area, so its
			// ImGui origin coincides with the locking frame origin; client-relative
			// pixel = locked_pixel * locking_frame_scale (no screen offset needed).
			const double csx = m_lock_to_screen_x > 0.0 ? m_lock_to_screen_x : sx;
			const double csy = m_lock_to_screen_y > 0.0 ? m_lock_to_screen_y : sy;

			#ifndef NDEBUG
			if (m_log)
			{
				m_log->logf("slider overlay: locked red=(%d,%d,%d,%d) slots=%zu active=%d",
				    m_red.x,
				    m_red.y,
				    m_red.right(),
				    m_red.bottom(),
				    m_slots.size(),
				    m_active_index);
				m_log->logf("slider overlay: frame screen=(%d,%d) size=%dx%d to=(%.3f,%.3f) red_screen_y=%.1f",
				    f.screen_x,
				    f.screen_y,
				    f.width,
				    f.height,
				    f.to_screen_x,
				    f.to_screen_y,
				    m_red.y * csy);
			}
			#endif

			// Red bar: the sweeping bar the player must align to.
			core::overlay_primitive red_bar;
			red_bar.kind_     = core::overlay_primitive::kind::rect;
			red_bar.x1        = static_cast<float>(m_red.x * csx);
			red_bar.y1        = static_cast<float>(m_red.y * csy);
			red_bar.x2        = static_cast<float>(m_red.right() * csx);
			red_bar.y2        = static_cast<float>(m_red.bottom() * csy);
			red_bar.color     = IM_COL32(255, 60, 60, 255);
			red_bar.thickness = 2.0f;
			primitives.push_back(red_bar);

			const int mark_w  = scaled_px(28, m_analysis_scale);
			const int mark_h  = scaled_px(8, m_analysis_scale);
			const int mark_cy = m_red.cy();

			// Annotate only the ACTIVE slot (the one carrying the yellow gap):
			// all eight cells add noise, and the focused tracking region already
			// proves the geometry every frame.
			for (std::size_t i = 0; i < m_slots.size(); ++i)
			{
				if (static_cast<int>(i) != m_active_index)
				{
					continue;
				}
				const slot_model& slot = m_slots[i];

				// Slot marker on the red bar's horizontal center line.
				const int cx = (slot.x1 + slot.x2) / 2;
				core::overlay_primitive mark;
				mark.kind_ = core::overlay_primitive::kind::rect_filled;
				mark.x1    = static_cast<float>((cx - mark_w / 2) * csx);
				mark.y1    = static_cast<float>((mark_cy - mark_h / 2) * csy);
				mark.x2    = static_cast<float>((cx + mark_w / 2) * csx);
				mark.y2    = static_cast<float>((mark_cy + mark_h / 2) * csy);
				mark.color = IM_COL32(80, 255, 140, 255);
				primitives.push_back(mark);

				// Yellow gap line on the active slot (the alignment target).
				if (slot.gap_center_y > 0)
				{
					core::overlay_primitive gap;
					gap.kind_     = core::overlay_primitive::kind::line;
					gap.x1        = static_cast<float>(slot.x1 * csx);
					gap.y1        = static_cast<float>(slot.gap_center_y * csy);
					gap.x2        = static_cast<float>(slot.x2 * csx);
					gap.y2        = static_cast<float>(slot.gap_center_y * csy);
					gap.color     = IM_COL32(255, 230, 0, 255);
					gap.thickness = 2.0f;
					primitives.push_back(gap);
				}

				// Prediction point: the gap is expected to reach the red edge
				// (same gate as the press logic - a valid trigger time and a
				// built-up model). A ">" chevron at the active slot, shifted a
				// bit left of its center, at the predicted edge height.
				if (slot.gap_center_y > 0)
				{
					const int cursor_target_y = m_velocity >= 0.0 ? m_red.y : m_red.bottom();
					const double edge_error   = static_cast<double>(slot.gap_center_y - cursor_target_y);
					const double trigger_time = estimate_edge_trigger_time(edge_error, m_velocity);
					if (is_usable_timing(trigger_time) && m_history.size() >= 2)
					{
						const int px  = std::max(0, (slot.x1 + slot.x2) / 2 - scaled_px(30, m_analysis_scale));
						const int arm = scaled_px(9, m_analysis_scale);
						core::overlay_primitive leg1;
						leg1.kind_     = core::overlay_primitive::kind::line;
						leg1.x1        = static_cast<float>(px * csx);
						leg1.y1        = static_cast<float>(cursor_target_y * csy);
						leg1.x2        = static_cast<float>((px - arm) * csx);
						leg1.y2        = static_cast<float>((cursor_target_y - arm) * csy);
						leg1.color     = IM_COL32(80, 255, 140, 255);
						leg1.thickness = 2.0f;
						primitives.push_back(leg1);
						core::overlay_primitive leg2;
						leg2.kind_     = core::overlay_primitive::kind::line;
						leg2.x1        = static_cast<float>(px * csx);
						leg2.y1        = static_cast<float>(cursor_target_y * csy);
						leg2.x2        = static_cast<float>((px - arm) * csx);
						leg2.y2        = static_cast<float>((cursor_target_y + arm) * csy);
						leg2.color     = IM_COL32(80, 255, 140, 255);
						leg2.thickness = 2.0f;
						primitives.push_back(leg2);
					}
				}
			}

			// Tracking history: error samples relative to the red edge on the moving side.
			if (m_history.size() >= 2)
			{
				const int target_y = (m_velocity >= 0.0) ? m_red.y : m_red.bottom();
				core::overlay_primitive last_pt;
				bool have_last = false;
				float last_sx = 0.0f, last_sy = 0.0f;
				for (std::size_t i = 0; i < m_history.size(); ++i)
				{
					const double frac = static_cast<double>(i) / static_cast<double>(std::max<std::size_t>(1, m_history.size() - 1));
					const float px = static_cast<float>((m_red.x - scaled_px(60, m_analysis_scale)) * csx);
					const float py = static_cast<float>((target_y + static_cast<int>(m_history[i].error)) * csy);
					if (have_last)
					{
						core::overlay_primitive seg;
						seg.kind_     = core::overlay_primitive::kind::line;
						seg.x1        = last_sx;
						seg.y1        = last_sy;
						seg.x2        = px;
						seg.y2        = py;
						seg.color     = IM_COL32(0, 255, 140, 255);
						seg.thickness = 1.0f;
						primitives.push_back(seg);
					}
					last_sx   = px;
					last_sy   = py;
					have_last = true;
				}
				// Current frame's error point, brighter.
				if (!m_history.empty())
				{
					const double err = m_history.back().error;
					core::overlay_primitive cur;
					cur.kind_ = core::overlay_primitive::kind::rect_filled;
					cur.x1    = static_cast<float>((m_red.x - scaled_px(66, m_analysis_scale)) * csx);
					cur.y1    = static_cast<float>((target_y + static_cast<int>(err) - 2) * csy);
					cur.x2    = static_cast<float>((m_red.x - scaled_px(54, m_analysis_scale)) * csx);
					cur.y2    = static_cast<float>((target_y + static_cast<int>(err) + 2) * csy);
					cur.color = IM_COL32(140, 255, 255, 255);
					primitives.push_back(cur);
				}
			}

			// Status text: active slot, or a hint when the yellow gap is missing.
			core::overlay_primitive label;
			label.kind_ = core::overlay_primitive::kind::text;
			label.x1    = static_cast<float>(m_red.x * csx);
			label.y1    = static_cast<float>(std::max(0, m_red.y - scaled_px(24, m_analysis_scale)) * csy);
			label.color = IM_COL32(255, 255, 255, 255);
			label.text = (m_active_index >= 0) ? "A1 slot " + std::to_string(m_active_index + 1) : std::string("A1 no yellow");
			primitives.push_back(label);
		}
		m_overlay->publish(std::move(primitives));
	}

	bool slider::process_frame(const core::frame& f, bool& out_done)
	{
		out_done = false;

		// 3. Locked geometry first; fall back to full-frame analysis only when the
		//    current capture is a full frame. Focused (sub-region) captures cannot
		//    re-run locate_red_bar, so a failed lock just clears state and the next
		//    iteration recaptures the full frame.
		bool in_game = false;
		if (m_geometry_locked)
		{
			in_game = analyze_locked_geometry(f);
			if (!in_game)
			{
				m_geometry_locked     = false;
				m_has_tracking_region = false;
				m_slots.clear();
				m_history.clear();
				m_active_index   = -1;
				m_expected_index = 0;
			}
		}
		if (!m_geometry_locked && !in_game)
		{
			in_game = analyze_frame(f);
		}

		if (!in_game)
		{
			// 4. Not the minigame: count misses, clear locked state.
			++m_miss_frames;
			if (m_miss_frames >= 3)
			{
				m_geometry_locked     = false;
				m_has_tracking_region = false;
				m_slots.clear();
				m_history.clear();
				m_active_index           = -1;
				m_expected_index         = 0;
				m_last_yellow_index      = -1;
				m_finish_pending_after_8 = false;
			}
			// 13. Leave the minigame: once we ever recognised it, a sustained absence means
			//     the game finished or we exited the screen. End the session (AGENTS 1.1).
			if (m_ever_found_yellow && m_miss_frames >= 15)
			{
				out_done = true;
				publish_overlay(f);
				return true;
			}
			publish_overlay(f);
			return false;
		}
		m_miss_frames = 0;

		// 6. Yellow candidate order: last first, then expected.
		std::vector<int> candidates;
		if (m_last_yellow_index >= 0)
		{
			candidates = {m_last_yellow_index, m_last_yellow_index - 1, m_last_yellow_index + 1};
		}
		else
		{
			candidates = {m_expected_index, m_expected_index + 1, m_expected_index - 1};
		}

		int active = -1;
		yellow_measure measure;
		// Pick the highest-scoring candidate, not the first one above zero: a

		// stale neighbour may clear the low bar while the true slot scores far

		// higher (the gap advanced into a farther slot after a press).
		for (const int candidate : candidates)
		{
			if (candidate < 0 || candidate >= static_cast<int>(m_slots.size()))
			{
				continue;
			}
			const yellow_measure m = measure_yellow_gap_for_bar(f, m_slots[candidate]);
			if (m.score > measure.score)
			{
				active  = candidate;
				measure = m;
			}
		}

		// Fallback: none of the candidates hit. Sweep all slots (cheap strip scans) so
		// a gap that advanced past the candidate neighbourhood (e.g. right after a press)
		// is still found instead of stalling the session (matches the old project's
		// FindActiveYellowMeasure sweep).
		if (active < 0)
		{
			for (std::size_t i = 0; i < m_slots.size(); ++i)
			{
				const bool was_candidate =
				    std::find(candidates.begin(), candidates.end(), static_cast<int>(i)) != candidates.end();
				if (was_candidate)
				{
					continue;
				}
				const yellow_measure m = measure_yellow_gap_for_bar(f, m_slots[i]);
				if (m.score > 0 && m.score > measure.score)
				{
					active  = static_cast<int>(i);
					measure = m;
				}
			}
		}

		#ifndef NDEBUG
		// Debug: why is the yellow gap never found in the focused sub-frame?
		if (active < 0 && m_log && m_geometry_locked)
		{
			static std::chrono::steady_clock::time_point last_debug{};
			const auto now_dbg = std::chrono::steady_clock::now();
			if (now_dbg - last_debug > std::chrono::milliseconds(1500))
			{
				last_debug = now_dbg;
				m_log->logf("slider: no-yellow f=(%d,%d %dx%d) red=(%d,%d) cy_local=%d lock=(%d,%d %dx%d) tr=(%d,%d %dx%d)",
				    f.screen_x,
				    f.screen_y,
				    f.width,
				    f.height,
				    m_red.x,
				    m_red.y,
				    to_local_y(f, m_red.cy()),
				    m_lock_screen_x,
				    m_lock_screen_y,
				    m_lock_frame_w,
				    m_lock_frame_h,
				    m_tracking_region.x,
				    m_tracking_region.y,
				    m_tracking_region.w,
				    m_tracking_region.h);
				// Yellow pixel census over the whole frame, plus per-slot strip counts, to
				// distinguish 'no yellow anywhere (predicate mismatch)' from 'yellow exists
				// but not on the slot-centre strips (x misalignment)'.
				int yel_total = 0, yel_x1 = INT_MAX, yel_x2 = -1, yel_y1 = INT_MAX, yel_y2 = -1;
				for (int y = 0; y < f.height; ++y)
				{
					const std::uint32_t* row = f.bgra.data() + static_cast<std::size_t>(y) * f.width;
					for (int x = 0; x < f.width; ++x)
					{
						if (cbr::common::is_yellow(row[x]))
						{
							++yel_total;
							yel_x1 = std::min(yel_x1, x);
							yel_x2 = std::max(yel_x2, x);
							yel_y1 = std::min(yel_y1, y);
							yel_y2 = std::max(yel_y2, y);
						}
					}
				}
				m_log->logf("slider: no-yellow yel_px=%d bbox=(%d,%d %dx%d)", yel_total, yel_x1, yel_y1, yel_x2 >= yel_x1 ? yel_x2 - yel_x1 + 1 : 0, yel_y2 >= yel_y1 ? yel_y2 - yel_y1 + 1 : 0);
				std::string slot_scores;
				std::string slot_strip_px;
				for (std::size_t i = 0; i < m_slots.size(); ++i)
				{
					const yellow_measure mm = measure_yellow_gap_for_bar(f, m_slots[i]);
					if (i > 0)
					{
						slot_scores += ',';
						slot_strip_px += ',';
					}
					slot_scores += std::to_string(mm.score);
					const int bar_cx_local = to_local_x(f, (m_slots[i].x1 + m_slots[i].x2) / 2);
					const int strip        = scaled_px(8, m_analysis_scale);
					const int sx1          = std::clamp(bar_cx_local - strip, 0, f.width - 1);
					const int sx2          = std::clamp(bar_cx_local + strip, 0, f.width - 1);
					int strip_px           = 0;
					for (int y = 0; y < f.height; ++y)
					{
						const std::uint32_t* row = f.bgra.data() + static_cast<std::size_t>(y) * f.width;
						for (int x = sx1; x <= sx2; ++x)
						{
							if (cbr::common::is_yellow(row[x]))
							{
								++strip_px;
							}
						}
					}
					slot_strip_px += std::to_string(strip_px);
					m_log->logf("slider: no-yellow slot=%d cx_local=%d strip_px=%d score=%d", static_cast<int>(i), bar_cx_local, strip_px, mm.score);
				}
				m_log->logf("slider: no-yellow slot_scores=[%s]", slot_scores.c_str());
				m_log->logf("slider: no-yellow slot_strip_px=[%s]", slot_strip_px.c_str());
			}
		}
		#endif

		if (active < 0)
		{
			m_active_index   = -1;
			const auto now_t = std::chrono::steady_clock::now();
			if (!m_ever_found_yellow && now_t - m_search_started_at > std::chrono::seconds(10))
			{
				out_done = true; // no yellow found within 10s of the first search
				publish_overlay(f);
				return true;
			}
			if (m_finish_pending_after_8 && now_t - m_finish_pending_at > std::chrono::milliseconds(650))
			{
				out_done = true; // done after the last press (rollback path)
				publish_overlay(f);
				return true;
			}
			// A press that never produced the next bar (gap vanished entirely, e.g. an
			// early press that the game rejected) counts as a miss once the window closes.
			if (m_pending_press_bar >= 0 && !m_finish_pending_after_8 && now_t - m_press_started_at > std::chrono::milliseconds(650))
			{
				++m_press_misses;
				if (m_log)
				{
					#ifndef NDEBUG
					m_log->logf("slider: miss bar=%d (gap gone) misses=%d", m_pending_press_bar + 1, m_press_misses);
					#endif
				}
				m_pending_press_bar = -1;
			}
			publish_overlay(f);
			return false;
		}

		m_last_yellow_index                                    = active;
		m_ever_found_yellow                                    = true;
		m_slots[static_cast<std::size_t>(active)].gap_center_y = measure.center_y; // for overlay

		m_active_index = active; // for overlay highlight

		// Observe the yellow frame's motion: does the frame (or the gap inside it)

		// actually travel vertically? Log centroid + bbox once per ~300ms so the

		// tracking target can be chosen from evidence, not from guesswork.

		#ifndef NDEBUG
		{
			static std::chrono::steady_clock::time_point last_obs{};

			const auto now_obs = std::chrono::steady_clock::now();

			if (now_obs - last_obs >= std::chrono::milliseconds(300))

			{
				last_obs = now_obs;

				int yel_y1 = INT_MAX, yel_y2 = -1, yel_total = 0;

				const int o_sx1 = std::max(0, to_local_x(f, m_slots[static_cast<std::size_t>(active)].x1));

				const int o_sx2 = std::min(f.width - 1, to_local_x(f, m_slots[static_cast<std::size_t>(active)].x2));

				for (int y = 0; y < f.height; ++y)

				{
					const std::uint32_t* row = f.bgra.data() + static_cast<std::size_t>(y) * f.width;

					for (int x = o_sx1; x <= o_sx2; ++x)

					{
						if (cbr::common::is_yellow(row[x]))

						{
							++yel_total;

							yel_y1 = std::min(yel_y1, y);

							yel_y2 = std::max(yel_y2, y);
						}
					}
				}

				if (m_log)

				{
					m_log->logf("slider: obs active=%d yel_total=%d bbox_y=(%d..%d) cent_y=%d red_y=%d..%d",
					    active,
					    yel_total,
					    yel_y1,
					    yel_y2,
					    measure.center_y,
					    m_red.y,
					    m_red.bottom());
				}
			}
		}
		#endif

		// End-to-end latency calibration: after pressing bar N, the game advances the
		// gap to bar N+1; the wall time between sending Enter and seeing the new gap in
		// a freshly captured frame is the true e2e latency (input -> frame render).
		if (m_pending_press_bar >= 0 && !m_finish_pending_after_8 && active == m_pending_press_bar + 1)
		{
			const auto sample_t   = m_last_capture_done;
			const double measured = std::chrono::duration<double>(sample_t - m_press_started_at).count();
			const bool usable     = measured > 0.0 && measured <= 0.500;
			if (usable)
			{
				if (m_latency_sample_count == 0)
				{
					// First real sample: seed the estimate directly so the built-in
					// default does not dilute the first calibration.
					m_latency_seconds      = measured;
					m_latency_sample_count = 1;
				}
				else if (std::abs(measured - m_latency_seconds) <= 0.020)
				{
					// Outlier gate: a wild sample (state-transition hiccup, capture
					// stall) must not yank the whole estimate. Slow EMA otherwise.
					m_latency_seconds = m_latency_seconds * 0.85 + measured * 0.15;
					++m_latency_sample_count;
				}
				if (m_log)
				{
					#ifndef NDEBUG
					m_log->logf("slider: e2e calibrated bar=%d sample=%.1fms avg=%.1fms", m_pending_press_bar + 1, measured * 1000.0, m_latency_seconds * 1000.0);
					#endif
				}
			}
			++m_press_hits; // bar+1 appeared within the window: the press connected
			m_pending_press_bar = -1;
		}
		else if (m_pending_press_bar >= 0 && !m_finish_pending_after_8)
		{
			// Timeout (or the game finished the set): drop the pending calibration.
			if (std::chrono::steady_clock::now() - m_press_started_at > std::chrono::milliseconds(650))
			{
				++m_press_misses; // no bar+1 before the window closed: the press missed
				if (m_log)
				{
					#ifndef NDEBUG
					m_log->logf("slider: miss bar=%d misses=%d", m_pending_press_bar + 1, m_press_misses);
					#endif
				}
				m_pending_press_bar = -1;
			}
		}

		double edge_error = edge_trigger_error(m_velocity, measure.center_y);

		add_track_sample(edge_error);

		// Velocity with a cold-start prior. History is cleared on every press, so

		// each new bar starts at 0-3 samples. A weighted fit on 2-3 samples is

		// garbage (measured 800~2100px/s vs the true ~200-400px/s), which fires

		// the press far too early (log: every hist=2/3 press missed by 28-78px;

		// every hist>=9 press landed within +/-15px). So:

		//   >= 4 samples -> weighted fit (trustworthy)

		//   <  4 samples -> reuse the previous bar's signed speed as a prior;

		//                    the direction guard in estimate_edge_trigger_time

		//                    (edge_error * velocity >= 0 -> no prediction) keeps

		//                    a reversed prior from ever causing a mistimed press.

		if (m_history.size() >= 4)

		{
			m_velocity = estimate_velocity();
		}

		else if (std::abs(m_velocity_prior) >= min_usable_velocity_px_per_sec)

		{
			m_velocity = m_velocity_prior;
		}

		else

		{
			m_velocity = 0.0;
		}

		if (m_history.size() >= 4 && !is_moving())

		{
			m_velocity = 0.0;
		}

		// 9. Finish pending after the 8th press.
		if (m_finish_pending_after_8)
		{
			if (active == 6)
			{
				m_finish_pending_after_8 = false; // game rolled back to slot 7; keep going
			}
			else if (std::chrono::steady_clock::now() - m_finish_pending_at > std::chrono::milliseconds(900))
			{
				out_done = true;
				return true;
			}
		}

		// 10. Prediction: cursor target is the red edge on the moving side.
		const int cursor_target_y = m_velocity >= 0.0 ? m_red.y : m_red.bottom();
		edge_error                = static_cast<double>(measure.center_y - cursor_target_y);

		const double trigger_time_sec = estimate_edge_trigger_time(edge_error, m_velocity);
		const bool trigger_ready      = is_usable_timing(trigger_time_sec);
		const bool cooled_down        = std::chrono::steady_clock::now() - m_last_press_at >= cooldown_after_press;
		const bool model_ok           = m_history.size() >= 2;

		// Lead = the worker capture cadence (7.6), NOT the e2e latency: pressing

		// must compensate for the frame age (the gap position we see is one capture

		// interval old), while the e2e latency (input -> next bar visible) is a

		// state-transition delay that must NOT be subtracted here - it only says

		// when the *next* gap appears, not when THIS press must land.

		const double lead_sec = std::clamp(m_worker_frame_ms / 1000.0, 0.0, 0.035);

		const double press_delay_sec = trigger_time_sec - lead_sec;

		// Allow leading up to 200ms but never after the edge has passed by more than
		// the late grace. Fire only when imminent (<= 40ms out), so the capture loop
		// keeps running and the prediction refreshes while the gap is still far away.
		const bool press_ready = trigger_ready && cooled_down && model_ok && press_delay_sec <= 0.200 && press_delay_sec >= -late_grace_seconds;

		// Fire only when the press instant is imminent (<= 40ms out). Farther ahead the
		// prediction keeps refreshing every frame (the gap may bounce), so we must NOT
		// block the capture loop for the full lead - that would freeze prediction and
		// trip the dt>30ms lag watchdog. Once imminent, spin-wait to the exact instant
		// so SendInput lands with <1ms jitter (the old project uses an async queue;
		// here the synchronous spin achieves the same precision for a short window).
		if (press_ready && !m_press_scheduled && press_delay_sec <= 0.040)
		{
			m_press_scheduled = true;
			m_press_at = m_last_capture_done + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(press_delay_sec));
			for (;;)
			{
				const auto remaining = m_press_at - std::chrono::steady_clock::now();
				if (remaining <= std::chrono::milliseconds(0))
				{
					break;
				}
				if (remaining > std::chrono::milliseconds(2))
				{
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
				}
				else
				{
					std::this_thread::yield();
				}
			}
			#ifndef NDEBUG
			if (m_log)
			{
				m_log->logf("slider: press enter bar=%d err=%.1fpx vel=%.1fpx/s t=%.3fs lead=%.1fms hist=%d score=%d delay=%.1fms",
				    active + 1,
				    edge_error,
				    m_velocity,
				    trigger_time_sec,
				    lead_sec * 1000.0,
				    static_cast<int>(m_history.size()),
				    measure.score,
				    press_delay_sec * 1000.0);
			}
			#endif
			m_press_started_at = std::chrono::steady_clock::now();

			press_enter();

			m_last_press_at = m_press_started_at;

			// Cold-start prior for the next bar: the gap was at the edge when Enter

			// connected, so the next gap starts its leg by bouncing away from that

			// same edge - i.e. the reversed direction of the press-time motion.

			// If the game instead re-seeds the gap elsewhere, the staged re-fit

			// (2+ samples) replaces this prior within a few frames; a wrong sign

			// only delays prediction, never mistimes a press.

			m_velocity_prior = -m_velocity;

			m_history.clear();

			m_expected_index = std::min(7, active + 1);

			m_pending_press_bar = active; // calibrate when bar+1 shows up

			m_press_scheduled = false;
			if (active == 7)
			{
				m_finish_pending_after_8 = true;
				m_finish_pending_at      = m_press_started_at;
			}
			publish_overlay(f);
			return true;
		}
		publish_overlay(f);
		return false;
	}

	core::detection_result slider::detect_active()
	{
		if (!m_capture)
		{
			return core::detection_result::not_detected;
		}
		core::frame f;
		if (!m_capture->capture_frame(f))
		{
			return core::detection_result::not_detected;
		}
		m_analysis_scale = analysis_scale(f);
		return analyze_frame(f) ? core::detection_result::detected : core::detection_result::not_detected;
	}

	core::session_result slider::run_session()
	{
		if (!m_capture || !m_runtime)
		{
			return core::session_result::failed;
		}
		// Reset per-session tracking state.
		m_history.clear();
		m_geometry_locked = false;
		m_slots.clear();
		m_active_index           = -1;
		m_expected_index         = 0;
		m_last_yellow_index      = -1;
		m_miss_frames            = 0;
		m_finish_pending_after_8 = false;
		m_search_started_at      = std::chrono::steady_clock::now();
		m_last_press_at          = std::chrono::steady_clock::now();
		m_last_capture_done      = std::chrono::steady_clock::now();
		m_had_first_capture      = false;
		m_ever_found_yellow      = false;
		m_pending_press_bar      = -1;
		m_press_started_at       = {};
		m_press_scheduled        = false;
		m_press_hits             = 0;
		m_press_misses           = 0;
		#ifndef NDEBUG
		m_dump_seq               = 0;
		m_last_dump_at           = {};
		#endif

		m_press_at = {};

		if (m_sink)
		{
			m_sink->set_status("SE");
		}

		int lag_frames = 0;
		while (!m_runtime->stop_requested())
		{
			// 0/1. Capture wall-clock gap drives lag detection (worker throughput, not game fps).
			const auto capture_start = std::chrono::steady_clock::now();
			double dt_ms             = 0.0;
			if (m_had_first_capture)

			{
				dt_ms = std::chrono::duration<double, std::milli>(capture_start - m_last_capture_done).count();
			}

			m_worker_frame_ms = dt_ms > 0.0 ? dt_ms : m_worker_frame_ms;

			if (dt_ms > 30.0)
			{
				if (++lag_frames >= 3)
				{
					if (m_log)
					{
						m_log->log("slider: lag detected, stopping");
					}
					break;
				}
			}
			else
			{
				lag_frames = 0;
			}

			// 2. Capture. Once geometry is locked and a tracking region is available,
			//    grab only that sub-region (AGENTS 7.4/7.6) - far cheaper than full
			//    frames, and the whole prediction loop runs against the sub-frame.
			core::frame f;
			bool ok = false;
			if (m_geometry_locked && m_has_tracking_region)
			{
				RECT region;
				region.left   = to_screen_x_from_lock(m_tracking_region.x);
				region.top    = to_screen_y_from_lock(m_tracking_region.y);
				region.right  = to_screen_x_from_lock(m_tracking_region.right());
				region.bottom = to_screen_y_from_lock(m_tracking_region.bottom());
				ok            = m_capture->capture_frame(f, &region);
			}
			else
			{
				ok = m_capture->capture_frame(f);
			}
			if (!ok)
			{
				if (m_log)
				{
					m_log->log("slider: cap fail");
				}
				Sleep(100);
				continue;
			}
			m_last_capture_done = std::chrono::steady_clock::now();
			m_had_first_capture = true;
			#ifndef NDEBUG
			maybe_dump_frame(f);
			#endif

			bool done = false;
			process_frame(f, done);
			if (done)
			{
				break;
			}
			// Throttle to a sane per-frame cadence; timing waits are precise.
			const auto frame_time = std::chrono::steady_clock::now() - capture_start;
			if (frame_time < std::chrono::milliseconds(8))

			{
				std::this_thread::sleep_for(std::chrono::milliseconds(8) - frame_time);
			}
		}

		hide_overlay();

		#ifndef NDEBUG
		if (m_log)

		{
			m_log->log("slider: session over");

			m_log->logf("slider: session totals hits=%d misses=%d total=%d avg_e2e=%.1fms", m_press_hits, m_press_misses, m_press_hits + m_press_misses, m_latency_seconds * 1000.0);
		}
		#endif

		if (m_sink)

		{
			m_sink->set_status("");
		}

		return m_runtime->stop_requested() ? core::session_result::stopped : core::session_result::completed;
	}

	#ifndef NDEBUG
	void slider::maybe_dump_frame(const core::frame& f)
	{
		// Dump up to 10 frames at ~500ms spacing: a 5s trajectory of the live game
		// picture so the gap's true shape can be inspected offline (slider_dbg_*.bmp).
		if (m_dump_seq >= 10)
		{
			return;
		}
		const auto now = std::chrono::steady_clock::now();
		if (m_dump_seq > 0 && now - m_last_dump_at < std::chrono::milliseconds(500))
		{
			return;
		}
		m_last_dump_at = now;
		dump_frame_bmp(f, m_dump_seq);
		++m_dump_seq;
	}
	#endif

	void slider::hide_overlay()
	{
		if (m_overlay)
		{
			m_overlay->clear();
		}
	}
}
