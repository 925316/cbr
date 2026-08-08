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
#include <imgui.h>
#include <limits>
#include <string>
#include <thread>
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
		// Use bars[1..7] when available; fall back to all bars otherwise.
		const std::size_t first = (bars.size() >= 8) ? 1 : 0;
		const std::size_t count = bars.size() - first;

		std::vector<int> centers;
		std::vector<int> widths;
		centers.reserve(count);
		widths.reserve(count);
		for (std::size_t i = first; i < bars.size(); ++i)
		{
			centers.push_back(bars[i].cx());
			widths.push_back(bars[i].w);
		}
		std::vector<int> sorted_widths = widths;
		std::sort(sorted_widths.begin(), sorted_widths.end());
		const int median_width = sorted_widths[sorted_widths.size() / 2];

		std::vector<int> gaps;
		for (std::size_t i = 1; i < centers.size(); ++i)
		{
			gaps.push_back(centers[i] - centers[i - 1]);
		}
		int median_gap = median_width * 2;
		if (!gaps.empty())
		{
			std::vector<int> sorted_gaps = gaps;
			std::sort(sorted_gaps.begin(), sorted_gaps.end());
			median_gap = sorted_gaps[sorted_gaps.size() / 2];
		}

		const int first_center = centers.front() - median_gap;
		const double scale     = m_analysis_scale;
		const int search_width = std::clamp(median_width + scaled_px(16, scale), median_width, std::max(median_width, median_gap - scaled_px(4, scale)));

		m_slots.clear();
		m_slots.reserve(8);
		for (int i = 0; i < 8; ++i)
		{
			slot_model slot;
			slot.x1 = first_center + median_gap * i - search_width / 2;
			slot.x2 = slot.x1 + search_width;
			m_slots.push_back(slot);
		}
		return true;
	}

	slider::yellow_measure slider::measure_yellow_gap_for_bar(const core::frame& f, const slot_model& bar)
	{
		const double scale       = m_analysis_scale;
		const double local_scale = scale / std::max(0.0001, (f.to_screen_x + f.to_screen_y) * 0.5);

		// Geometry is stored in locking-frame space; focused captures are sub-frames,
		// so convert to this frame's local space before touching pixels.
		const int red_cy_local = to_local_y(f, m_red.cy());
		const int y1           = std::max(0, red_cy_local - scaled_px(320, scale));
		const int y2           = std::min(f.height, red_cy_local + scaled_px(320, scale));

		// Scan the whole slot width: the yellow gap renders as a hollow frame (two
		// vertical bars near the slot edges plus horizontal caps), so a narrow strip
		// around the slot centre lands in the empty cavity and sees almost no yellow.
		// Scanning slot-left to slot-right captures both vertical bars; per-row counts
		// then comfortably exceed the row threshold.
		const int sx1 = std::clamp(to_local_x(f, bar.x1), 0, f.width - 1);
		const int sx2 = std::clamp(to_local_x(f, bar.x2), 0, f.width - 1);

		yellow_measure result;
		if (y2 <= y1 || sx2 <= sx1)
		{
			return result;
		}

		// Per-row yellow counts in the strip; the same buffer is reused every frame.
		auto& row_count = m_row_yellow_scratch;
		if (row_count.size() < static_cast<std::size_t>(f.height))
		{
			row_count.assign(static_cast<std::size_t>(f.height), 0);
		}
		for (int y = y1; y < y2; ++y)
		{
			const std::uint32_t* row = f.bgra.data() + static_cast<std::size_t>(y) * f.width;
			int count                = 0;
			for (int x = sx1; x <= sx2; ++x)
			{
				if (cbr::common::is_yellow(row[x]))
				{
					++count;
				}
			}
			row_count[y] = count;
		}

		// Pair up horizontal runs of yellow rows; min run width 1 (per-row counts already
		// only survive when >= threshold, so a single qualifying row is a real signal).
		const int row_threshold = scaled_px(2, local_scale);
		auto runs               = cbr::common::group_runs(row_count, y1, y2, row_threshold, 1);
		if (runs.size() < 2)
		{
			return result;
		}

		int best_score        = std::numeric_limits<int>::min();
		int best_center_local = 0;

		for (std::size_t i = 0; i + 1 < runs.size(); ++i)
		{
			const int top_y1 = runs[i].first;
			const int top_y2 = runs[i].second - 1;
			const int top_h  = top_y2 - top_y1 + 1;
			for (std::size_t j = i + 1; j < runs.size(); ++j)
			{
				const int bot_y1 = runs[j].first;
				const int bot_y2 = runs[j].second - 1;
				const int bot_h  = bot_y2 - bot_y1 + 1;
				const int gap    = bot_y1 - top_y2;
				if (gap < scaled_px(8, local_scale) || gap > scaled_px(95, local_scale))
				{
					continue;
				}
				if (top_h < scaled_px(10, local_scale) || bot_h < scaled_px(10, local_scale))
				{
					continue;
				}

				// Accumulate from the precomputed row counts - never re-scan pixels.
				int yellow_pixels = 0;
				for (int y = top_y1; y <= top_y2; ++y)
				{
					yellow_pixels += row_count[y];
				}
				for (int y = bot_y1; y <= bot_y2; ++y)
				{
					yellow_pixels += row_count[y];
				}

				const int score = yellow_pixels + top_h + bot_h - std::abs(top_h - bot_h) * 2 - std::abs(gap - scaled_px(24, local_scale));
				if (score > best_score)
				{
					best_score        = score;
					best_center_local = (top_y2 + bot_y1) / 2;
				}
			}
		}
		if (best_score >= scaled_px(20, local_scale))
		{
			result.center_y = to_full_y(f, best_center_local);
			result.score    = best_score;
		}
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
	}

	double slider::estimate_velocity() const
	{
		const std::size_t n = std::min<std::size_t>(m_history.size(), 4);
		if (n < 2)
		{
			return 0.0;
		}
		const auto now_t = std::chrono::steady_clock::now();
		double sum_w = 0.0, sum_wx = 0.0, sum_wy = 0.0, sum_wxx = 0.0, sum_wxy = 0.0;
		for (std::size_t i = m_history.size() - n; i < m_history.size(); ++i)
		{
			const track_sample& s = m_history[i];
			const double t        = -std::chrono::duration<double>(now_t - s.t).count(); // 0 newest, negative older
			const double recency  = std::clamp(1.0 + t / 0.10, 0.0, 1.0);
			const double w        = 0.50 + recency * recency * 2.50;
			sum_w += w;
			sum_wx += w * t;
			sum_wy += w * s.error;
			sum_wxx += w * t * t;
			sum_wxy += w * t * s.error;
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
				    m_red.y * f.to_screen_y);
			}

			// Red bar: the sweeping bar the player must align to.
			core::overlay_primitive red_bar;
			red_bar.kind_     = core::overlay_primitive::kind::rect;
			red_bar.x1        = static_cast<float>(m_red.x * sx);
			red_bar.y1        = static_cast<float>(m_red.y * sy);
			red_bar.x2        = static_cast<float>(m_red.right() * sx);
			red_bar.y2        = static_cast<float>(m_red.bottom() * sy);
			red_bar.color     = IM_COL32(255, 60, 60, 255);
			red_bar.thickness = 2.0f;
			primitives.push_back(red_bar);

			const int scan_y1 = m_red.cy() - scaled_px(300, m_analysis_scale);
			const int scan_y2 = m_red.cy() + scaled_px(300, m_analysis_scale);
			const int mark_w  = scaled_px(28, m_analysis_scale);
			const int mark_h  = scaled_px(8, m_analysis_scale);
			const int mark_cy = m_red.cy();

			// One marker per slot: current slot bright green, done deep green, pending dark.
			for (std::size_t i = 0; i < m_slots.size(); ++i)
			{
				const slot_model& slot = m_slots[i];

				// Search cell outline.
				core::overlay_primitive cell;
				cell.kind_     = core::overlay_primitive::kind::rect;
				cell.x1        = static_cast<float>(slot.x1 * sx);
				cell.y1        = static_cast<float>(scan_y1 * sy);
				cell.x2        = static_cast<float>(slot.x2 * sx);
				cell.y2        = static_cast<float>(scan_y2 * sy);
				cell.thickness = 1.0f;
				cell.color = (static_cast<int>(i) == m_active_index) ? IM_COL32(255, 240, 40, 255) : IM_COL32(80, 200, 255, 255);
				primitives.push_back(cell);

				// Slot marker on the red bar's horizontal center line.
				const int cx = (slot.x1 + slot.x2) / 2;
				core::overlay_primitive mark;
				mark.kind_ = core::overlay_primitive::kind::rect_filled;
				mark.x1    = static_cast<float>((cx - mark_w / 2) * sx);
				mark.y1    = static_cast<float>((mark_cy - mark_h / 2) * sy);
				mark.x2    = static_cast<float>((cx + mark_w / 2) * sx);
				mark.y2    = static_cast<float>((mark_cy + mark_h / 2) * sy);
				if (static_cast<int>(i) == m_active_index)
				{
					mark.color = IM_COL32(80, 255, 140, 255);
				}
				else if (m_active_index >= 0 && static_cast<int>(i) < m_active_index)
				{
					mark.color = IM_COL32(18, 66, 42, 255);
				}
				else
				{
					mark.color = IM_COL32(10, 14, 20, 255);
				}
				primitives.push_back(mark);

				// Yellow gap line on the active slot (the alignment target).
				if (static_cast<int>(i) == m_active_index && slot.gap_center_y > 0)
				{
					core::overlay_primitive gap;
					gap.kind_     = core::overlay_primitive::kind::line;
					gap.x1        = static_cast<float>(slot.x1 * sx);
					gap.y1        = static_cast<float>(slot.gap_center_y * sy);
					gap.x2        = static_cast<float>(slot.x2 * sx);
					gap.y2        = static_cast<float>(slot.gap_center_y * sy);
					gap.color     = IM_COL32(255, 230, 0, 255);
					gap.thickness = 2.0f;
					primitives.push_back(gap);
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
					const float px = static_cast<float>((m_red.x - scaled_px(60, m_analysis_scale)) * sx);
					const float py = static_cast<float>((target_y + static_cast<int>(m_history[i].error)) * sy);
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
					cur.x1    = static_cast<float>((m_red.x - scaled_px(66, m_analysis_scale)) * sx);
					cur.y1    = static_cast<float>((target_y + static_cast<int>(err) - 2) * sy);
					cur.x2    = static_cast<float>((m_red.x - scaled_px(54, m_analysis_scale)) * sx);
					cur.y2    = static_cast<float>((target_y + static_cast<int>(err) + 2) * sy);
					cur.color = IM_COL32(140, 255, 255, 255);
					primitives.push_back(cur);
				}
			}

			// Status text: active slot, or a hint when the yellow gap is missing.
			core::overlay_primitive label;
			label.kind_ = core::overlay_primitive::kind::text;
			label.x1    = static_cast<float>(m_red.x * sx);
			label.y1    = static_cast<float>(std::max(0, m_red.y - scaled_px(24, m_analysis_scale)) * sy);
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
		for (const int candidate : candidates)
		{
			if (candidate < 0 || candidate >= static_cast<int>(m_slots.size()))
			{
				continue;
			}
			const yellow_measure m = measure_yellow_gap_for_bar(f, m_slots[candidate]);
			if (m.score > 0)
			{
				active  = candidate;
				measure = m;
				break;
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
			publish_overlay(f);
			return false;
		}

		m_last_yellow_index                                    = active;
		m_ever_found_yellow                                    = true;
		m_slots[static_cast<std::size_t>(active)].gap_center_y = measure.center_y; // for overlay
		m_active_index                                         = active;           // for overlay highlight

		// End-to-end latency calibration: after pressing bar N, the game advances the
		// gap to bar N+1; the wall time between sending Enter and seeing the new gap in
		// a freshly captured frame is the true e2e latency (input -> frame render).
		if (m_pending_press_bar >= 0 && active == m_pending_press_bar + 1)
		{
			const auto sample_t   = m_last_capture_done;
			const double measured = std::chrono::duration<double>(sample_t - m_press_started_at).count();
			const bool usable     = measured > 0.0 && measured <= 0.500;
			if (usable)
			{
				if (m_latency_sample_count == 2)
				{
					m_latency_sample[0] = m_latency_sample[1];
				}
				else if (m_latency_sample_count == 1)
				{
					// First real sample: fill both slots so the built-in default does
					// not dilute the first calibration.
					m_latency_sample[0]    = measured;
					m_latency_sample_count = 2;
				}
				m_latency_sample[1] = measured;
				m_latency_seconds   = (m_latency_sample[0] + m_latency_sample[1]) * 0.5;
				if (m_log)
				{
					m_log->logf("slider: e2e calibrated bar=%d sample=%.1fms avg=%.1fms", m_pending_press_bar + 1, measured * 1000.0, m_latency_seconds * 1000.0);
				}
			}
			m_pending_press_bar = -1;
		}
		else if (m_pending_press_bar >= 0)
		{
			// Timeout (or the game finished the set): drop the pending calibration.
			if (std::chrono::steady_clock::now() - m_press_started_at > std::chrono::milliseconds(650))
			{
				m_pending_press_bar = -1;
			}
		}

		double edge_error = edge_trigger_error(m_velocity, measure.center_y);
		add_track_sample(edge_error);
		m_velocity = estimate_velocity();
		if (!is_moving())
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

		// Lead = calibrated end-to-end latency (default 60ms, recalibrated after each
		// press), NOT the worker frame interval: the gap position we see was rendered
		// roughly one e2e latency ago, so the press must fire that early.
		const double lead_sec        = std::clamp(m_latency_seconds, 0.0, 0.500);
		const double press_delay_sec = trigger_time_sec - lead_sec;
		// Allow leading up to 200ms; the press is deferred (checked each frame below)
		// so a long delay never blocks the capture loop. Never fire after the edge
		// has passed by more than the late grace.
		const bool press_ready = trigger_ready && cooled_down && model_ok && press_delay_sec <= 0.200 && press_delay_sec >= -std::max(late_grace_seconds, lead_sec);

		if (press_ready && !m_press_scheduled)
		{
			// Schedule one-shot: fire at sample time + (trigger - lead).
			m_press_scheduled = true;
			m_press_at = m_last_capture_done + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(press_delay_sec));
		}

		if (m_press_scheduled)
		{
			// One-shot already armed: fire when the wall clock reaches the scheduled
			// instant. Never cancel on gap jitter (the regression old project arms a
			// queued input and never re-checks); if the press misses, the post-press
			// calibration timeout and normal tracking recover.
			const auto now_t = std::chrono::steady_clock::now();
			if (now_t >= m_press_at)
			{
				// 11b. Fire. If we are within the late grace window the game still
				// accepts the press; a precise spin removes the last few ms of jitter.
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
				if (m_log)
				{
					m_log->logf("slider: press enter bar=%d err=%.1fpx vel=%.1fpx/s t=%.3fs lead=%.1fms", active + 1, edge_error, m_velocity, trigger_time_sec, lead_sec * 1000.0);
				}
				m_press_started_at = std::chrono::steady_clock::now();
				press_enter();
				m_last_press_at = m_press_started_at;
				m_history.clear();
				m_expected_index    = std::min(7, active + 1);
				m_pending_press_bar = active; // calibrate when bar+1 shows up
				m_press_scheduled   = false;
				if (active == 7)
				{
					m_finish_pending_after_8 = true;
					m_finish_pending_at      = m_press_started_at;
				}

				publish_overlay(f);
				return true;
			}
			// Not yet time: keep the current frame (capture + analysis continue)
			// and let the next loop iteration check again. No long blocking wait.
			publish_overlay(f);
			return false;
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
		if (m_log)
		{
			m_log->log("slider: session over");
		}
		if (m_sink)
		{
			m_sink->set_status("");
		}
		return m_runtime->stop_requested() ? core::session_result::stopped : core::session_result::completed;
	}

	void slider::hide_overlay()
	{
		if (m_overlay)
		{
			m_overlay->clear();
		}
	}
}
