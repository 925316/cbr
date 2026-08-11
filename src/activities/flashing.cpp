#include "activities/flashing.hpp"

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
#include <future>
#include <imgui.h>
#include <limits>
#include <thread>
#include <utility>
#include <vector>
#include <windows.h>

namespace cbr::activities
{
	namespace
	{
		constexpr int threshold_pct                       = 8;    // blue-lit percentage to call a cell on (8.2)
		constexpr int activity_check_interval_frames      = 10;   // full-page check cadence when locked (8.2)
		constexpr int selected_stable_frames_before_input = 2;    // ring stable frames before input (8.2)
		constexpr int level_focus_hide_after_miss_frames  = 5;    // focus lost frames before hiding (8.2)
		// Page misses never tear down state: the round transition (result
		// screen / next-round fade) hides the page for a while, and clearing on
		// a miss would drop the grid lock and make the next round unable to
		// resume. Geometry survives until the session-level time budget gives
		// up (see lost_exit_*_ms below).
		// After the final column is submitted, the next round may follow with
		// no page loss at all (seamless transition). Force-reset the level
		// state when neither the page-loss path nor the level-slot change has
		// unlocked 8.7-7 within this window, so the session keeps going.
		constexpr int submit_force_reset_ms = 2500;
		// Page-miss exit policy. The round transition never hides the page
		// (8.7-7 is unlocked by the force reset; the page stays visible across
		// rounds), so a page loss after a completed round means the minigame
		// ended and the screen changed for good. Confirm it a few checks and
		// exit immediately instead of waiting out a time budget. A fresh
		// session that never completed a round keeps a time budget so a
		// detection false positive still gives up quickly.
		constexpr int lost_exit_initial_ms     = 2000;
		constexpr int lost_exit_confirm_checks = 3;
		constexpr int tap_hold_ms                         = 20;   // key press duration (hardcoded, 8.2)
		constexpr int tap_gap_ms                          = 30;   // key-to-key gap (hardcoded, 8.2)
		constexpr int timer_ms                            = 16;   // main-loop throttle, ~60fps (8.2)
		constexpr WORD scan_up                            = 0x48; // extended
		constexpr WORD scan_down                          = 0x50; // extended
		constexpr WORD scan_left                          = 0x4B; // extended
		constexpr WORD scan_right                         = 0x4D; // extended
		constexpr WORD scan_return                        = 0x1C; // not extended
		constexpr double baseline_screen_height_px        = 1080.0;
		constexpr double min_scale                        = 0.45;
		constexpr double max_scale                        = 2.25;

		double clamp_scale(double scale)
		{
			return std::clamp(scale, min_scale, max_scale);
		}

		bool has_bit(std::uint32_t pattern, int index)
		{
			return (pattern & (1u << index)) != 0u;
		}
	}

	flashing::flashing(core::activity_context context) :
	    m_capture(context.capture),
	    m_runtime(context.runtime),
	    m_preferences(context.preferences),
	    m_log(context.log),
	    m_sink(context.sink),
	    m_overlay(context.overlay),
	    m_input(context.input)
	{
	}

	double flashing::analysis_scale(const core::frame& f) const
	{
		const double h = static_cast<double>(std::min(f.height, 1080));
		return clamp_scale(h / baseline_screen_height_px);
	}

	int flashing::scaled_px(double value, double scale) const
	{
		return std::max(1, static_cast<int>(std::lround(value * clamp_scale(scale))));
	}

	int flashing::to_local_x(const core::frame& f, int lock_x) const
	{
		const double screen = m_lock_screen_x + lock_x * m_lock_to_screen_x;
		return static_cast<int>(std::lround((screen - f.screen_x) / std::max(0.0001, f.to_screen_x)));
	}

	int flashing::to_local_y(const core::frame& f, int lock_y) const
	{
		const double screen = m_lock_screen_y + lock_y * m_lock_to_screen_y;
		return static_cast<int>(std::lround((screen - f.screen_y) / std::max(0.0001, f.to_screen_y)));
	}

	int flashing::lock_size_to_local(double lock_px, const core::frame& f) const
	{
		const double screen = lock_px * m_lock_to_screen_x;
		return std::max(1, static_cast<int>(std::lround(screen / std::max(0.0001, f.to_screen_x))));
	}

	int flashing::to_lock_x(const core::frame& f, int local_x) const
	{
		const double screen = f.screen_x + local_x * f.to_screen_x;
		return static_cast<int>(std::lround((screen - m_lock_screen_x) / std::max(0.0001, m_lock_to_screen_x)));
	}

	int flashing::to_lock_y(const core::frame& f, int local_y) const
	{
		const double screen = f.screen_y + local_y * f.to_screen_y;
		return static_cast<int>(std::lround((screen - m_lock_screen_y) / std::max(0.0001, m_lock_to_screen_y)));
	}

	int flashing::lock_size_to_lock(double local_px, const core::frame& f) const
	{
		const double screen = local_px * f.to_screen_x;
		return std::max(1, static_cast<int>(std::lround(screen / std::max(0.0001, m_lock_to_screen_x))));
	}

	// ---- 8.5 page recognition ----

	std::vector<flashing::white_bar> flashing::find_white_bars(const core::frame& f)
	{
		std::vector<white_bar> result;
		const double scale = analysis_scale(f);
		const int min_run  = scaled_px(274, scale); // min horizontal run length
		const int max_gap  = scaled_px(18, scale);  // vertical merge gap between rows
		const int bar_h    = scaled_px(21, scale);  // min band height (live bars are 23px at 1080p)
		const int x_merge = scaled_px(12, scale); // max x gap when merging runs into one bar (decoded block sits 25px right of the signal bar)

		// Bars live in the upper half of the page; skip the very top border
		// and the bottom decayed-text strip.
		const int y_begin = std::max(80, f.height * 8 / 100);
		const int y_end   = std::min(f.height / 2, f.height - 260);
		if (y_end <= y_begin)
		{
			return result;
		}

		// Phase 1: collect horizontal white runs (per row, step 2) that clear
		// min_run. The title/signal bars render as long unobstructed runs; the
		// in-bar text rows stay below the gate because their runs are short.
		struct run_seg
		{
			int y;
			int x1;
			int x2;
		};
		std::vector<run_seg> segs;
		for (int y = y_begin; y <= y_end; y += 2)
		{
			const std::uint32_t* line = f.bgra.data() + static_cast<std::size_t>(y) * f.width;
			for (int x = 0; x < f.width;)
			{
				if (!cbr::common::is_white_ui(line[x]))
				{
					++x;
					continue;
				}
				const int xs = x;
				while (x < f.width && cbr::common::is_white_ui(line[x]))
				{
					++x;
				}
				if (x - xs >= min_run)
				{
					segs.push_back({y, xs, x - 1});
				}
			}
		}

		// Phase 2: merge run segments into bars. A segment joins a bar when it
		// is vertically close (gap <= max_gap) and horizontally overlaps or
		// nearly touches (x gap <= x_merge). The decoded-digits block therefore
		// keeps its own bar instead of being swallowed by the signal bar
		// (has_right_title depends on it).
		struct band
		{
			int y0;
			int y1;
			int x1;
			int x2;
		};
		std::vector<band> bands;
		for (const run_seg& s : segs)
		{
			band* target = nullptr;
			for (band& b : bands)
			{
				if (s.y - b.y1 > max_gap)
				{
					continue;
				}
				const int left_gap  = std::max(0, b.x1 - s.x2);
				const int right_gap = std::max(0, s.x1 - b.x2);
				if (left_gap <= x_merge && right_gap <= x_merge)
				{
					target = &b;
					break;
				}
			}
			if (target)
			{
				target->y1 = std::max(target->y1, s.y);
				target->x1 = std::min(target->x1, s.x1);
				target->x2 = std::max(target->x2, s.x2);
			}
			else
			{
				bands.push_back({s.y, s.y, s.x1, s.x2});
			}
		}

		// Phase 3: emit bars whose height clears bar_h; score = white density.
		for (const band& b : bands)
		{
			const int h = b.y1 - b.y0 + 1;
			if (h < bar_h)
			{
				continue;
			}
			const int w     = b.x2 - b.x1 + 1;
			const int rows  = (b.y1 - b.y0) / 2 + 1;
			long long white = 0;
			for (int y = b.y0; y <= b.y1; y += 2)
			{
				const std::uint32_t* line = f.bgra.data() + static_cast<std::size_t>(y) * f.width;
				for (int x = b.x1; x <= b.x2; ++x)
				{
					if (cbr::common::is_white_ui(line[x]))
					{
						++white;
					}
				}
			}
			white_bar nb;
			nb.rect.x = b.x1;
			nb.rect.y = b.y0;
			nb.rect.w = w;
			nb.rect.h = h;
			nb.score  = static_cast<int>(white * 100 / std::max(1, w * rows));
			result.push_back(nb);
		}
		return result;
	}

	flashing::white_bar flashing::find_signal_repeater_bar(const std::vector<white_bar>& bars, int frame_h) const
	{
		const int min_w = scaled_px(537, m_analysis_scale);
		white_bar best;
		int best_rank = -1;
		for (const white_bar& b : bars)
		{
			if (b.rect.y <= frame_h * 16 / 100 || b.rect.y >= frame_h * 34 / 100)
			{
				continue;
			}
			if (b.rect.w <= min_w || b.score < 28)
			{
				continue;
			}
			const int rank = b.rect.w * 3 + b.rect.y * 6;
			if (rank > best_rank)
			{
				best_rank = rank;
				best      = b;
			}
		}
		return best;
	}

	bool flashing::analyze_activity_page(const std::vector<white_bar>& bars, const white_bar& signal, int frame_h) const
	{
		const int title_y_slack = scaled_px(35, m_analysis_scale);
		const int right_title_w = scaled_px(268, m_analysis_scale);
		const int top_title_w   = scaled_px(345, m_analysis_scale);
		bool has_right_title    = false;
		int top_title_count     = 0;
		for (const white_bar& b : bars)
		{
			const bool is_signal = b.rect.x == signal.rect.x && b.rect.y == signal.rect.y && b.rect.w == signal.rect.w;
			if (is_signal)
			{
				continue;
			}
			const int dy = b.rect.cy() - signal.rect.cy();
			// Right of the signal bar: the decoded-digits block.
			if (std::abs(dy) < title_y_slack && b.rect.x > signal.rect.x + signal.rect.w * 3 / 4 && b.rect.w > right_title_w && b.score >= 28)
			{
				has_right_title = true;
			}
			// Above the signal bar: the title.
			if (b.rect.cy() < signal.rect.y - title_y_slack && b.rect.cy() > frame_h * 8 / 100 && b.rect.cy() < frame_h * 24 / 100
			    && b.rect.w > top_title_w && b.score >= 28)
			{
				++top_title_count;
			}
		}
		return has_right_title && top_title_count >= 1;
	}

	flashing::white_bar flashing::find_decoded_digits_bar(const std::vector<white_bar>& bars, const white_bar& signal) const
	{
		white_bar best;
		int best_rank   = -1;
		const int min_w = signal.rect.w / 4;
		const int max_w = signal.rect.w * 70 / 100;
		for (const white_bar& b : bars)
		{
			const int dy = b.rect.cy() - signal.rect.cy();
			if (std::abs(dy) > scaled_px(35, m_analysis_scale))
			{
				continue;
			}
			if (b.rect.x <= signal.rect.x + signal.rect.w * 3 / 4)
			{
				continue;
			}
			if (b.rect.w < min_w || b.rect.w > max_w || b.score < 28)
			{
				continue;
			}
			const int rank = b.rect.w * 4 - std::abs(dy) * 16 + b.rect.cx() / 8;
			if (rank > best_rank)
			{
				best_rank = rank;
				best      = b;
			}
		}
		return best;
	}

	// ---- 8.4 circle detection ----

	int flashing::edge_score_at(const core::frame& f, int x, int y) const
	{
		if (x < 0 || y < 0 || x >= f.width || y >= f.height)
		{
			return 0;
		}
		const std::uint32_t p = f.bgra[static_cast<std::size_t>(y) * f.width + x];
		const int r = cbr::common::r_of(p), g = cbr::common::g_of(p), b = cbr::common::b_of(p);
		const int hi  = std::max(r, std::max(g, b));
		const int lo  = std::min(r, std::min(g, b));
		const int sat = hi > 0 ? 255 * (hi - lo) / hi : 0;
		const int lum = cbr::common::gray_of(p);
		if (r > 125 && g > 125 && b > 125 && sat < 80)
		{
			return 3;
		}
		if (r > 70 && r > g + 15 && r > b + 15)
		{
			return 2;
		}
		if (lum > 72 && sat < 70)
		{
			return 1;
		}
		return 0;
	}

	int flashing::circle_edge_score(const core::frame& f, int cx, int cy, int r) const
	{
		constexpr double two_pi = 6.283185307179586476925286766559;
		int hits                = 0;
		int quad[4]             = {};
		for (int k = 0; k < 128; ++k)
		{
			const double ang = two_pi * k / 128.0;
			const double ca = std::cos(ang), sa = std::sin(ang);
			int best = 0;
			for (int dr = -1; dr <= 1; ++dr)
			{
				const int rr = std::max(1, r + dr);
				const int px = cx + static_cast<int>(std::lround(rr * ca));
				const int py = cy + static_cast<int>(std::lround(rr * sa));
				best         = std::max(best, edge_score_at(f, px, py));
			}
			if (best > 0)
			{
				hits += best;
				++quad[k / 32];
			}
		}
		const int min_quadrant = std::min(std::min(quad[0], quad[1]), std::min(quad[2], quad[3]));
		return hits + min_quadrant * 8;
	}

	// Brute-force search, step 2px, over the seed neighborhood.
	flashing::circle flashing::refine_circle_by_edge(const core::frame& f, int seed_cx, int seed_cy, int seed_r, int radius_slack, int half_wx, int half_wy) const
	{
		const int min_r = std::max(scaled_px(26, m_analysis_scale), seed_r - radius_slack);
		const int max_r = std::min(scaled_px(70, m_analysis_scale), seed_r + radius_slack);
		circle best{};
		const int x1 = std::max(0, seed_cx - half_wx);
		const int x2 = std::min(f.width - 1, seed_cx + half_wx);
		const int y1 = std::max(0, seed_cy - half_wy);
		const int y2 = std::min(f.height - 1, seed_cy + half_wy);
		for (int cy = y1; cy <= y2; cy += 2)
		{
			for (int cx = x1; cx <= x2; cx += 2)
			{
				for (int rr = min_r; rr <= max_r; rr += 2)
				{
					const int score = circle_edge_score(f, cx, cy, rr);
					if (score > best.score)
					{
						best = {cx, cy, rr, score};
					}
				}
			}
		}
		return best;
	}

	bool flashing::detect_circles(const core::frame& f, int roi_x, int roi_y, int roi_w, int roi_h)
	{
		if (roi_w < 6 || roi_h < 5)
		{
			return false;
		}
		const int cell_w = roi_w / grid_cols;
		const int cell_h = roi_h / grid_rows;
		if (cell_w < 4 || cell_h < 4)
		{
			return false;
		}
		const int seed_r = std::max(1, static_cast<int>(std::lround(std::min(cell_w, cell_h) * 0.38)));
		const int slack  = scaled_px(16, m_analysis_scale);
		const int max_dx = std::max(scaled_px(16, m_analysis_scale), static_cast<int>(std::lround(cell_w * 0.20)));
		const int max_dy = std::max(scaled_px(16, m_analysis_scale), static_cast<int>(std::lround(cell_h * 0.20)));

		const int tl_cx = roi_x + cell_w / 2;
		const int tl_cy = roi_y + cell_h / 2;
		const circle tl = refine_circle_by_edge(f, tl_cx, tl_cy, seed_r, slack, slack, slack);
		if (tl.score < 70 || tl.r <= 0)
		{
			return false;
		}

		// Right neighbour: tighter radius band, narrow vertical search.
		const int tight = std::max(3, slack / 2);
		const circle right = refine_circle_by_edge(f, tl_cx + cell_w, tl_cy, tl.r, tight, max_dx, std::max(scaled_px(4, m_analysis_scale), max_dy / 2));
		if (right.score < 70 || right.r <= 0)
		{
			return false;
		}
		const circle down = refine_circle_by_edge(f, tl_cx, tl_cy + cell_h, tl.r, tight, std::max(scaled_px(4, m_analysis_scale), max_dx / 2), max_dy);
		if (down.score < 70 || down.r <= 0)
		{
			return false;
		}

		// accept_circle_triplet.
		const double dx = static_cast<double>(right.x - tl.x);
		const double dy = static_cast<double>(down.y - tl.y);
		if (dx < seed_r || dy < seed_r)
		{
			return false;
		}
		if (dx < cell_w * 0.72 || dx > cell_w * 1.28)
		{
			return false;
		}
		if (dy < cell_h * 0.72 || dy > cell_h * 1.28)
		{
			return false;
		}
		if (std::abs(right.y - tl.y) > static_cast<int>(std::lround(cell_h * 0.18)))
		{
			return false;
		}
		if (std::abs(down.x - tl.x) > static_cast<int>(std::lround(cell_w * 0.18)))
		{
			return false;
		}

		// commit_circle_grid: median radius, fill the 30 cells.
		std::array<int, 3> radii = {tl.r, right.r, down.r};
		std::sort(radii.begin(), radii.end());
		const int radius  = radii[1];
		const int pitch_x = right.x - tl.x;
		const int pitch_y = down.y - tl.y;
		for (int row = 0; row < grid_rows; ++row)
		{
			for (int col = 0; col < grid_cols; ++col)
			{
				m_circles[row * grid_cols + col] = {tl.x + col * pitch_x, tl.y + row * pitch_y, radius, 70};
			}
		}
		m_circle_radius = radius;
		return true;
	}

	// ---- 8.6 level detection ----

	bool flashing::find_level_block(const core::frame& f, cbr::common::rect& out) const
	{
		if (!m_circles_ready)
		{
			return false;
		}
		// Rightmost-column circles: radius median + extremes.
		std::vector<int> radii;
		int center_max = 0;
		int bottom_max = 0;
		for (int row = 0; row < grid_rows; ++row)
		{
			const circle& c   = m_circles[row * grid_cols + (grid_cols - 1)];
			const int r_local = lock_size_to_local(c.r, f);
			radii.push_back(r_local);
			center_max = std::max(center_max, to_local_y(f, c.y));
			bottom_max = std::max(bottom_max, to_local_y(f, c.y) + r_local);
		}
		std::sort(radii.begin(), radii.end());
		const int median_r = radii[radii.size() / 2];

		const int d_x      = to_local_x(f, m_decoded.x);
		const int d_w      = lock_size_to_local(m_decoded.w, f);
		const int d_center = d_x + d_w / 2;
		const int x1       = std::max(0, d_x - 8);
		const int x2       = std::min(f.width - 1, d_x + d_w + 8);
		const int y_top    = std::max(0, center_max - median_r);
		const int y_bottom = std::min(f.height - 1, bottom_max + 150);
		if (x2 <= x1 || y_bottom <= y_top)
		{
			return false;
		}

		const int min_block_w = std::max(scaled_px(240, m_analysis_scale), static_cast<int>(std::lround(m_decoded.w * 0.70)));
		const int max_block_w = m_decoded.w + scaled_px(36, m_analysis_scale);

		// Level-line row activity counts.
		std::vector<int> row_counts(f.height, 0);
		for (int y = y_top; y <= y_bottom; ++y)
		{
			const std::uint32_t* line = f.bgra.data() + static_cast<std::size_t>(y) * f.width;
			int count                 = 0;
			for (int x = x1; x <= x2; ++x)
			{
				if (cbr::common::is_level_line(line[x]))
				{
					++count;
				}
			}
			row_counts[y] = count;
		}
		const int row_threshold = std::max(scaled_px(20, m_analysis_scale), (x2 - x1) / 4);
		std::vector<std::pair<int, int>> runs = cbr::common::group_runs(row_counts, y_top, y_bottom + 1, row_threshold, 2);
		if (runs.empty())
		{
			return false;
		}
		// Merge runs with a vertical gap of at most 20.
		std::vector<std::pair<int, int>> merged;
		for (const auto& run : runs)
		{
			if (merged.empty() || run.first - merged.back().second > 20)
			{
				merged.push_back(run);
			}
			else
			{
				merged.back().second = run.second;
			}
		}
		if (merged.size() < 2)
		{
			return false;
		}

		auto run_x_extent = [&](int y1, int y2, int& rx1, int& rx2) {
			rx1 = x2;
			rx2 = x1;
			for (int y = y1; y <= y2; ++y)
			{
				const std::uint32_t* line = f.bgra.data() + static_cast<std::size_t>(y) * f.width;
				for (int x = x1; x <= x2; ++x)
				{
					if (cbr::common::is_level_line(line[x]))
					{
						rx1 = std::min(rx1, x);
						rx2 = std::max(rx2, x);
					}
				}
			}
		};

		bool found     = false;
		int best_score = std::numeric_limits<int>::min();
		for (std::size_t i = 0; i < merged.size(); ++i)
		{
			for (std::size_t j = i + 1; j < merged.size(); ++j)
			{
				const int h = merged[j].first - (merged[i].second - 1);
				if (h < 90 || h > 150)
				{
					continue;
				}
				int tx1, tx2, bx1, bx2;
				run_x_extent(merged[i].first, merged[i].second, tx1, tx2);
				run_x_extent(merged[j].first, merged[j].second, bx1, bx2);
				if (tx2 < 0 || bx2 < 0)
				{
					continue;
				}
				const int rx1 = std::min(tx1, bx1);
				const int rx2 = std::max(tx2, bx2);
				const int w   = rx2 - rx1 + 1;
				if (w < min_block_w || w > max_block_w)
				{
					continue;
				}
				if (std::abs(tx1 - bx1) > 28 || std::abs(tx2 - bx2) > 28)
				{
					continue;
				}
				const int cx    = (rx1 + rx2) / 2;
				const int score = w * h - std::abs(cx - d_center);
				if (score > best_score)
				{
					best_score = score;
					found      = true;
					out        = {rx1, merged[i].first, w, merged[j].second - merged[i].first};
				}
			}
		}
		return found;
	}

	bool flashing::find_level_focus_frame(const core::frame& f, const cbr::common::rect& block, cbr::common::rect& out) const
	{
		const int ix1 = block.x + 8;
		const int iy1 = block.y + 8;
		const int ix2 = block.right() - 8;
		const int iy2 = block.bottom() - 18;
		if (ix2 <= ix1 || iy2 <= iy1)
		{
			return false;
		}

		std::vector<int> row_counts(f.height, 0);
		for (int y = iy1; y <= iy2; ++y)
		{
			const std::uint32_t* line = f.bgra.data() + static_cast<std::size_t>(y) * f.width;
			int count                 = 0;
			for (int x = ix1; x <= ix2; ++x)
			{
				if (cbr::common::is_level_line(line[x]))
				{
					++count;
				}
			}
			row_counts[y] = count;
		}
		const int row_threshold               = std::max(scaled_px(12, m_analysis_scale), (ix2 - ix1) / 8);
		std::vector<std::pair<int, int>> runs = cbr::common::group_runs(row_counts, iy1, iy2 + 1, row_threshold, 1);
		if (runs.empty())
		{
			return false;
		}
		std::vector<std::pair<int, int>> merged;
		for (const auto& run : runs)
		{
			if (merged.empty() || run.first - merged.back().second > 6)
			{
				merged.push_back(run);
			}
			else
			{
				merged.back().second = run.second;
			}
		}
		if (merged.size() < 2)
		{
			return false;
		}

		// Extent over the longest contiguous level-line run of each row only;
		// scattered noise pixels (frame border / digits) must not widen the box.
		auto run_x_extent = [&](int y1, int y2, int& rx1, int& rx2) {
			rx1 = ix2;
			rx2 = ix1;
			for (int y = y1; y <= y2; ++y)
			{
				const std::uint32_t* line = f.bgra.data() + static_cast<std::size_t>(y) * f.width;
				int best_s                = -1;
				int best_e                = -1;
				for (int x = ix1; x <= ix2; ++x)
				{
					if (!cbr::common::is_level_line(line[x]))
					{
						continue;
					}
					const int s = x;
					while (x <= ix2 && cbr::common::is_level_line(line[x]))
					{
						++x;
					}
					if (x - s > best_e - best_s)
					{
						best_s = s;
						best_e = x - 1;
					}
				}
				if (best_s >= 0)
				{
					rx1 = std::min(rx1, best_s);
					rx2 = std::max(rx2, best_e);
				}
			}
		};

		bool found     = false;
		int best_score = std::numeric_limits<int>::min();
		for (std::size_t i = 0; i < merged.size(); ++i)
		{
			for (std::size_t j = i + 1; j < merged.size(); ++j)
			{
				const int h = merged[j].first - (merged[i].second - 1);
				if (h < 50 || h > 86)
				{
					continue;
				}
				int tx1, tx2, bx1, bx2;
				run_x_extent(merged[i].first, merged[i].second, tx1, tx2);
				run_x_extent(merged[j].first, merged[j].second, bx1, bx2);
				if (tx2 < 0 || bx2 < 0)
				{
					continue;
				}
				const int rx1 = std::min(tx1, bx1);
				const int rx2 = std::max(tx2, bx2);
				if (std::abs(tx1 - bx1) > 12)
				{
					continue;
				}
				const int w = rx2 - rx1 + 1;
				if (std::abs(w - h) > 18)
				{
					continue;
				}
				const int wtop  = tx2 - tx1 + 1;
				const int wbot  = bx2 - bx1 + 1;
				const int score = w * h + std::min(wtop, wbot) * 8;
				if (score > best_score)
				{
					best_score = score;
					found      = true;
					out        = {rx1, merged[i].first, w, merged[j].second - merged[i].first};
				}
			}
		}
		return found;
	}

	int flashing::detect_level_slot(const cbr::common::rect& block, const cbr::common::rect& focus) const
	{
		if (block.w <= 0)
		{
			return 0;
		}
		const double ratio = static_cast<double>(focus.cx() - block.x) / static_cast<double>(block.w);
		const int slot     = std::clamp(static_cast<int>(std::floor(ratio * 4.0)) + 1, 1, 4);
		return slot;
	}

	void flashing::update_observed_level_slot(int slot)
	{
		if (slot <= 0)
		{
			++m_level_miss_frames;
			if (m_level_miss_frames >= level_focus_hide_after_miss_frames)
			{
				m_observed_level_slot = 0;
				m_level_miss_frames   = 0;
			}
			return;
		}
		m_level_miss_frames = 0;
		if (slot == m_level_pending_slot)
		{
			++m_level_stable_frames;
		}
		else
		{
			m_level_pending_slot  = slot;
			m_level_stable_frames = 1;
		}
		if (m_level_stable_frames >= 2)
		{
			m_observed_level_slot = slot;
		}
	}

	// 8.7 step 2: a level advance resets the whole level state.
	bool flashing::tick_level()
	{
		if (m_observed_level_slot == 0 || m_observed_level_slot == m_last_level_slot)
		{
			return false;
		}
		const int new_slot = m_observed_level_slot;
		const bool changed = m_last_level_slot != 0;
		if (changed)
		{
			clear_level_state();
			if (m_sink)
			{
				m_sink->set_status("Next level");
			}
		}
		m_last_level_slot = new_slot;
		return changed;
	}

	// ---- 8.10 auto ROI ----

	bool flashing::auto_locate_roi()
	{
		if (!m_capture)
		{
			return false;
		}
		core::frame f;
		if (!m_capture->capture_frame(f))
		{
			return false;
		}
		m_analysis_scale   = analysis_scale(f);
		const double scale = m_analysis_scale;

		const std::vector<white_bar> bars = find_white_bars(f);
		const white_bar signal            = find_signal_repeater_bar(bars, f.height);
		if (!signal.rect.w || !signal.rect.h)
		{
			if (m_sink)
			{
				m_sink->set_status("Auto ROI failed");
			}
			return false;
		}
		if (!analyze_activity_page(bars, signal, f.height))
		{
			return false;
		}
		const white_bar decoded = find_decoded_digits_bar(bars, signal);
		if (!decoded.rect.w)
		{
			return false;
		}

		// Title run: longest horizontal run of columns whose max white-run
		// height reaches the threshold, with the gap tolerance in between.
		const int active_h = std::max(2, signal.rect.h / 6);
		const int gap_tol  = scaled_px(24, scale);
		std::vector<int> col_best(signal.rect.w, 0);
		for (int x = signal.rect.x; x < signal.rect.right(); ++x)
		{
			int run = 0, best = 0;
			for (int y = signal.rect.y; y < signal.rect.bottom(); ++y)
			{
				if (cbr::common::is_white_ui(f.bgra[static_cast<std::size_t>(y) * f.width + x]))
				{
					++run;
					best = std::max(best, run);
				}
				else
				{
					run = 0;
				}
			}
			col_best[x - signal.rect.x] = best;
		}
		int title_x  = signal.rect.x;
		int best_len = 0;
		int start = -1, prev = -1;
		for (int i = 0; i < signal.rect.w; ++i)
		{
			if (col_best[i] >= active_h)
			{
				if (start < 0 || i - prev > gap_tol)
				{
					if (start >= 0 && prev - start + 1 > best_len)
					{
						best_len = prev - start + 1;
						title_x  = signal.rect.x + start;
					}
					start = i;
				}
				prev = i;
			}
		}
		if (start >= 0 && prev - start + 1 > best_len)
		{
			best_len = prev - start + 1;
			title_x  = signal.rect.x + start;
		}
		if (best_len <= 0)
		{
			return false;
		}

		const int refined_w = std::clamp(best_len, scaled_px(620, scale), scaled_px(920, scale));
		const int roi_w = std::clamp(static_cast<int>(std::lround(refined_w * 0.86)), scaled_px(520, scale), scaled_px(760, scale));
		const int roi_h = std::max(1, static_cast<int>(std::lround(roi_w * 0.795)));
		int roi_x       = title_x + static_cast<int>(std::lround(refined_w * 0.075));
		int roi_y       = signal.rect.y + static_cast<int>(std::lround(roi_w * 0.102));

		roi_x  = std::max(0, std::min(roi_x, f.width - 1));
		roi_y  = std::max(0, std::min(roi_y, f.height - 1));
		int cw = std::min(roi_w, f.width - roi_x);
		int ch = std::min(roi_h, f.height - roi_y);
		if (cw < 300 || ch < 250)
		{
			return false;
		}

		if (detect_circles(f, roi_x, roi_y, cw, ch))
		{
			m_lock_screen_x    = f.screen_x;
			m_lock_screen_y    = f.screen_y;
			m_lock_to_screen_x = f.to_screen_x;
			m_lock_to_screen_y = f.to_screen_y;
			m_decoded          = decoded.rect;
			const int pad      = scaled_px(24, scale);
			m_roi.x            = std::max(0, roi_x - pad);
			m_roi.y            = std::max(0, roi_y - pad);
			m_roi.w            = std::min(f.width - m_roi.x, cw + pad * 2);
			m_roi.h            = std::min(f.height - m_roi.y, ch + pad * 2);
			m_circles_ready    = true;
			if (m_sink)
			{
				m_sink->set_status("Circles locked");
			}
			return true;
		}
		m_roi = {roi_x, roi_y, cw, ch};
		if (m_sink)
		{
			m_sink->set_status("Circle detect failed");
		}
		return false;
	}

	bool flashing::is_activity_visible()
	{
		if (!m_capture)
		{
			return false;
		}
		core::frame f;
		if (!m_capture->capture_frame(f))
		{
			return false;
		}
		m_analysis_scale                  = analysis_scale(f);
		const std::vector<white_bar> bars = find_white_bars(f);
		const white_bar signal            = find_signal_repeater_bar(bars, f.height);
		if (!signal.rect.w)
		{
			return false;
		}
		return analyze_activity_page(bars, signal, f.height);
	}

	bool flashing::capture_roi(core::frame& f) const
	{
		if (!m_circles_ready || !m_capture)
		{
			return false;
		}
		RECT region;
		region.left   = static_cast<LONG>(std::lround(m_lock_screen_x + m_roi.x * m_lock_to_screen_x));
		region.top    = static_cast<LONG>(std::lround(m_lock_screen_y + m_roi.y * m_lock_to_screen_y));
		region.right  = static_cast<LONG>(std::lround(m_lock_screen_x + m_roi.right() * m_lock_to_screen_x));
		region.bottom = static_cast<LONG>(std::lround(m_lock_screen_y + m_roi.bottom() * m_lock_to_screen_y));
		return m_capture->capture_frame(f, &region);
	}

	// ---- 8.9 per-frame cell read ----

	void flashing::update_pattern(const core::frame& f)
	{
		m_current_pattern       = 0;
		const double down_scale = (f.to_screen_x + f.to_screen_y) * 0.5;
		for (int idx = 0; idx < grid_cells; ++idx)
		{
			const circle& c       = m_circles[idx];
			const int cx          = to_local_x(f, c.x);
			const int cy          = to_local_y(f, c.y);
			const double sample_r = std::max(6.0, static_cast<double>(c.r) * 0.36 / std::max(0.0001, down_scale));
			const int ir          = static_cast<int>(std::ceil(sample_r));
			int blue = 0, samples = 0;
			for (int dy = -ir; dy <= ir; dy += 2)
			{
				for (int dx = -ir; dx <= ir; dx += 2)
				{
					const int px = cx + dx, py = cy + dy;
					if (px < 0 || py < 0 || px >= f.width || py >= f.height)
					{
						continue;
					}
					if (dx * dx + dy * dy > ir * ir)
					{
						continue;
					}
					++samples;
					if (cbr::common::is_blue(f.bgra[static_cast<std::size_t>(py) * f.width + px]))
					{
						++blue;
					}
				}
			}
			if (samples > 0 && blue * 100 >= threshold_pct * samples)
			{
				m_current_pattern |= (1u << idx);
			}
		}
	}

	// ---- 8.9 selection ring ----

	void flashing::update_selection(const core::frame& f)
	{
		int best_idx   = -1;
		int best_score = 0;
		for (int idx = 0; idx < grid_cells; ++idx)
		{
			const circle& c         = m_circles[idx];
			const int cx            = to_local_x(f, c.x);
			const int cy            = to_local_y(f, c.y);
			const double inner_lock = c.r + std::max(3.0, c.r * 0.10);
			const double outer_lock = c.r + std::max(10.0, c.r * 0.38);
			const int inner         = lock_size_to_local(inner_lock, f);
			const int outer         = lock_size_to_local(outer_lock, f);
			int white = 0, samples = 0;
			for (int dy = -outer; dy <= outer; dy += 2)
			{
				for (int dx = -outer; dx <= outer; dx += 2)
				{
					const int px = cx + dx, py = cy + dy;
					if (px < 0 || py < 0 || px >= f.width || py >= f.height)
					{
						continue;
					}
					const int d2 = dx * dx + dy * dy;
					if (d2 < inner * inner || d2 > outer * outer)
					{
						continue;
					}
					++samples;
					if (cbr::common::is_white_ui(f.bgra[static_cast<std::size_t>(py) * f.width + px]))
					{
						++white;
					}
				}
			}
			if (samples == 0)
			{
				continue;
			}
			const int score = white * 100 / samples;
			if (score > best_score)
			{
				best_score = score;
				best_idx   = idx;
			}
		}
		if (best_idx >= 0 && best_score >= 10)
		{
			if (best_idx == m_selected_index)
			{
				++m_selected_stable_frames;
			}
			else
			{
				m_selected_index         = best_idx;
				m_selected_stable_frames = 1;
			}
		}
		else
		{
			m_selected_index         = -1;
			m_selected_stable_frames = 0;
		}
	}

	// ---- 8.6 level tracking ----

	bool flashing::update_level(const core::frame& f)
	{
		if (!m_circles_ready)
		{
			return false;
		}
		cbr::common::rect block;
		if (!find_level_block(f, block))
		{
			m_level_focus_hit = false;
			update_observed_level_slot(0);
			return false;
		}
		cbr::common::rect focus;
		if (!find_level_focus_frame(f, block, focus))
		{
			m_level_focus_hit = false;
			update_observed_level_slot(0);
			return false;
		}
		m_level_focus_hit = true;
		m_level_focus.x   = to_lock_x(f, focus.x);
		m_level_focus.y   = to_lock_y(f, focus.y);
		m_level_focus.w   = lock_size_to_lock(focus.w, f);
		m_level_focus.h   = lock_size_to_lock(focus.h, f);
		update_observed_level_slot(detect_level_slot(block, focus));
		return tick_level();
	}

	// ---- 8.7 flash accumulation ----

	void flashing::accumulate_flash()
	{
		if (m_current_pattern != 0)
		{
			m_blank_frames = 0;
			m_flash_union |= m_current_pattern;
			return;
		}
		++m_blank_frames;
		if (m_flash_union != 0 && m_blank_frames >= 2)
		{
			++m_detected_count;
			record_completed_flash(m_flash_union);
			m_flash_union = 0;
		}
	}

	void flashing::record_completed_flash(std::uint32_t p)
	{
		if (p == m_last_flash)
		{
			++m_repeat_count;
		}
		else
		{
			m_last_flash   = p;
			m_repeat_count = 1;
		}
		if (m_repeat_count >= 3 && !m_target_ready)
		{
			m_target             = p;
			m_target_ready       = true;
			m_auto_input_enabled = true;
			m_pending_verify_col = -1;
			m_final_submit_at    = std::chrono::steady_clock::time_point{};
			m_answer_path        = p;
			if (m_log)
			{
				m_log->logf("flashing: target locked (repeat %d, pattern %08x)", m_repeat_count, p);
			}
			if (m_sink)
			{
				m_sink->set_status("A2 target");
			}
		}
	}

	// ---- 8.8 replay input ----

	void flashing::press_scan_code(WORD scan, bool extended)
	{
		if (!m_input)
		{
			return;
		}
		m_input->scan_down(scan, extended);
		Sleep(tap_hold_ms);
		m_input->scan_up(scan, extended);
	}

	void flashing::tick_auto_input()
	{
		if (!m_auto_input_enabled || !m_target_ready)
		{
			return;
		}
		const auto now = std::chrono::steady_clock::now();
		if (now < m_next_input_at)
		{
			return;
		}
		if (m_selected_index < 0 || m_selected_stable_frames < selected_stable_frames_before_input)
		{
			return;
		}

		const int selected_row = m_selected_index / grid_cols;
		const int selected_col = m_selected_index % grid_cols;

		// Rightmost column that still holds a lit target cell.
		int last_target_col = -1;
		for (int col = grid_cols - 1; col >= 0; --col)
		{
			bool hit = false;
			for (int row = 0; row < grid_rows; ++row)
			{
				if (has_bit(m_target, row * grid_cols + col))
				{
					hit = true;
					break;
				}
			}
			if (hit)
			{
				last_target_col = col;
				break;
			}
		}
		if (last_target_col < 0)
		{
			return;
		}

		// Verify the previous column before moving on.
		if (m_pending_verify_col >= 0)
		{
			if (selected_col > m_pending_verify_col)
			{
				if (m_pending_verify_col >= last_target_col)
				{
					m_completed_any_level = true; // a full round was finished
					m_final_submit_at     = now; // last target column done
					if (m_sink)
					{
						m_sink->set_status("A2 done");
					}
					return;
				}
			}
			else
			{
				// cursor did not advance: retry on a later frame
				return;
			}
		}

		// First lit row inside the current column.
		int target_row = 0;
		while (target_row < grid_rows && !has_bit(m_target, target_row * grid_cols + selected_col))
		{
			++target_row;
		}
		if (target_row >= grid_rows)
		{
			return;
		}

		std::vector<WORD> keys;
		if (selected_row < target_row)
		{
			for (int r = selected_row; r < target_row; ++r)
			{
				keys.push_back(scan_down);
			}
		}
		else if (selected_row > target_row)
		{
			for (int r = target_row; r < selected_row; ++r)
			{
				keys.push_back(scan_up);
			}
		}
		keys.push_back(scan_return);

		for (const WORD scan : keys)
		{
			const bool extended = (scan == scan_up || scan == scan_down || scan == scan_left || scan == scan_right);
			press_scan_code(scan, extended);
			Sleep(tap_gap_ms);
		}
		if (m_log)
		{
			m_log->logf("flashing: sent col %d (row %d -> %d, %zu keys), verify=%d", selected_col, selected_row, target_row, keys.size(), selected_col >= last_target_col ? 1 : 0);
		}

		const int settle_ms = static_cast<int>(keys.size()) * (tap_hold_ms + tap_gap_ms) + 120;
		m_next_input_at     = now + std::chrono::milliseconds(settle_ms);

		m_pending_verify_col = selected_col;
		if (m_pending_verify_col >= last_target_col)
		{
			m_completed_any_level = true; // a full round was finished
			m_final_submit_at     = now;
			if (m_sink)
			{
				m_sink->set_status("A2 done");
			}
		}
	}

	// ---- 8.13 overlay ----

	void flashing::publish_overlay()
	{
		if (!m_overlay || !m_preferences || !m_preferences->overlay_enabled())
		{
			return;
		}
		std::vector<core::overlay_primitive> primitives;
		if (m_circles_ready)
		{
			// Locked geometry lives in LOCK frame space; the overlay window covers
			// the whole game client area, so client pixel = locked pixel * lock
			// scale (no screen offset), same convention as the slider module.
			const double csx = m_lock_to_screen_x > 0.0 ? m_lock_to_screen_x : 1.0;
			const double csy = m_lock_to_screen_y > 0.0 ? m_lock_to_screen_y : 1.0;

			// L-shaped marker at each cell's bottom-right corner (8.13).
			for (int idx = 0; idx < grid_cells; ++idx)
			{
				const circle& c     = m_circles[idx];
				std::uint32_t color = IM_COL32(0, 230, 80, 255); // idle
				if (has_bit(m_current_pattern, idx))
				{
					color = IM_COL32(255, 40, 40, 255); // lit this frame
				}
				if (has_bit(m_answer_path, idx))
				{
					color = IM_COL32(40, 170, 255, 255); // locked answer covers
				}
				const double offset = std::max(6.0, c.r * 0.21);
				const double len    = std::max(10.0, c.r * 0.38);
				const float glow    = static_cast<float>(std::max(5.0, c.r * 0.18));
				const double lx     = c.x + offset;
				const double ly     = c.y + offset;

				core::overlay_primitive h;
				h.kind_     = core::overlay_primitive::kind::line;
				h.x1        = static_cast<float>(lx * csx);
				h.y1        = static_cast<float>(ly * csy);
				h.x2        = static_cast<float>((lx + len) * csx);
				h.y2        = static_cast<float>(ly * csy);
				h.color     = color;
				h.thickness = glow;
				primitives.push_back(h);

				core::overlay_primitive v;
				v.kind_     = core::overlay_primitive::kind::line;
				v.x1        = static_cast<float>(lx * csx);
				v.y1        = static_cast<float>(ly * csy);
				v.x2        = static_cast<float>(lx * csx);
				v.y2        = static_cast<float>((ly + len) * csy);
				v.color     = color;
				v.thickness = glow;
				primitives.push_back(v);
			}

			// Selection ring: yellow double-rail bracket with caps, right of the cell.
			if (m_selected_index >= 0 && m_selected_index < grid_cells)
			{
				const circle& c            = m_circles[m_selected_index];
				const double bx            = c.x + c.r + std::max(22.0, c.r * 0.80);
				const double half          = std::max(16.0, c.r * 0.52);
				const double rail          = std::max(6.0, c.r * 0.18);
				const std::uint32_t yellow = IM_COL32(255, 240, 40, 255);

				auto add_bracket = [&](double x1, double x2, double y1, double y2) {
					core::overlay_primitive seg;
					seg.kind_     = core::overlay_primitive::kind::line;
					seg.x1        = static_cast<float>(x1 * csx);
					seg.y1        = static_cast<float>(y1 * csy);
					seg.x2        = static_cast<float>(x2 * csx);
					seg.y2        = static_cast<float>(y2 * csy);
					seg.color     = yellow;
					seg.thickness = 2.0f;
					primitives.push_back(seg);
				};
				add_bracket(bx, bx, c.y - half, c.y + half);               // left rail
				add_bracket(bx + rail, bx + rail, c.y - half, c.y + half); // right rail
				add_bracket(bx, bx + rail, c.y - half, c.y - half);        // top cap
				add_bracket(bx, bx + rail, c.y + half, c.y + half);        // bottom cap
			}

			// Level focus arrow: inverted triangle below the focus frame.
			if (m_level_focus.w > 0 && m_level_focus.h > 0)
			{
				const double fx = m_level_focus.cx();
				const double fy = m_level_focus.bottom();
				const double aw = std::max(8.0, m_level_focus.w * 0.20);
				const double ah = std::max(8.0, aw * 0.70);
				const std::uint32_t arrow_color = m_level_focus_hit ? IM_COL32(0, 245, 95, 255) : IM_COL32(255, 190, 45, 255);

				core::overlay_primitive tri;
				tri.kind_ = core::overlay_primitive::kind::triangle_filled;
				tri.x1    = static_cast<float>((fx - aw) * csx);
				tri.y1    = static_cast<float>(fy * csy);
				tri.x2    = static_cast<float>((fx + aw) * csx);
				tri.y2    = static_cast<float>(fy * csy);
				tri.x3    = static_cast<float>(fx * csx);
				tri.y3    = static_cast<float>((fy + ah) * csy);
				tri.color = arrow_color;
				primitives.push_back(tri);
			}
		}
		m_overlay->publish(std::move(primitives));
	}

	// ---- 8.7 main loop ----

	void flashing::iterate()
	{
		const auto now = std::chrono::steady_clock::now();
		++m_frame_count;
		const bool detect_blue = !m_target_ready;

		// 8.7-2: level advance (full-page check when locked, throttled).
		if (m_circles_ready && m_frame_count % activity_check_interval_frames == 0)
		{
			core::frame full;
			if (m_capture && m_capture->capture_frame(full))
			{
				if (update_level(full))
				{
					if (m_log)
					{
						m_log->logf("flashing: level change -> slot %d", m_last_level_slot);
					}
					return; // level state was cleared
				}
			}
		}

		// 8.7-3/4: activity check while unlocking, or every Nth frame once locked.
		// Unconditional once locked: the level-learning phase (detect_blue) must
		// still notice the page disappearing, otherwise after the minigame ends
		// the session waits forever for a target that never comes.
		const bool check_activity = !m_circles_ready || m_frame_count % activity_check_interval_frames == 0;
		if (check_activity)
		{
			m_activity_visible = is_activity_visible();
			if (!m_activity_visible)
			{
				if (m_lost_since == std::chrono::steady_clock::time_point{})
				{
					m_lost_since = std::chrono::steady_clock::now();
					if (m_log)
					{
						m_log->logf("flashing: page lost (frame %d, lost %d)", m_frame_count, m_lost_frames);
					}
				}
				++m_lost_frames;
				// Remember that the page vanished while we awaited the submit
				// result: its return marks the next round, unlocking 8.7-7.
				if (m_target_ready && m_final_submit_at != std::chrono::steady_clock::time_point{})
				{
					m_submit_page_lost = true;
				}
				// Keep the locked geometry and all runtime state. The round
				// transition (result screen / next-round fade) hides the page
				// for a while; clearing here would drop the grid lock and make
				// the next round unable to resume (legacy behavior).
				return;
			}
			if (m_lost_since != std::chrono::steady_clock::time_point{})
			{
				m_lost_since = std::chrono::steady_clock::time_point{};
				if (m_log)
				{
					m_log->logf("flashing: page back (lost %d)", m_lost_frames);
				}
			}
			m_lost_frames = 0;
		}

		// 8.7-5: lock the grid pose once we know we are in the activity.
		if (!m_circles_ready)
		{
			auto_locate_roi();
			return;
		}

		// 8.7-6: waiting for the column input to settle.
		if (m_target_ready && m_pending_verify_col >= 0 && now < m_next_input_at)
		{
			return;
		}

		// 8.7-7: awaiting the final submit result. The round transition hides
		// the page; when it comes back the next round is starting. Do NOT wait
		// forever on the level-slot change alone - a missing focus frame or an
		// unchanged slot would deadlock the session. Unlock on "page lost then
		// back" (set by the miss branch) or on the level change (update_level);
		// fall back to a hard timeout for seamless transitions.
		if (m_target_ready && m_final_submit_at != std::chrono::steady_clock::time_point{})
		{
			const auto submit_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - m_final_submit_at).count();
			if (submit_ms >= submit_force_reset_ms)
			{
				if (m_log)
				{
					m_log->logf("flashing: submit wait %lld ms >= %d ms, force next round (frame %d)", static_cast<long long>(submit_ms), submit_force_reset_ms, m_frame_count);
				}
				clear_level_state();
				m_last_level_slot = 0; // let update_level record the new slot without re-clearing
			}
			else if (m_submit_page_lost && m_activity_visible)
			{
				if (m_log)
				{
					m_log->logf("flashing: submit done, page back -> next round (frame %d)", m_frame_count);
				}
				m_submit_page_lost = false;
				clear_level_state();
				m_last_level_slot = 0; // let update_level record the new slot without re-clearing
			}
			else if (m_log && m_frame_count % 60 == 0)
			{
				m_log->logf("flashing: awaiting submit (frame %d, visible %d, lost %d, page_lost %d)", m_frame_count, m_activity_visible, m_lost_frames, m_submit_page_lost);
			}
			return;
		}

		// 8.7-8: capture the ROI and read the lit pattern / selection ring.
		core::frame f;
		if (!capture_roi(f))
		{
			++m_lost_frames;
			return;
		}
		update_pattern(f);
		update_selection(f);

		// 8.7-9: flash accumulation only while learning.
		if (detect_blue)
		{
			accumulate_flash();
		}

		// 8.7-10: replay input.
		tick_auto_input();

		// 8.7-11: repaint the overlay.
		publish_overlay();
	}

	// ---- 8.11 / 8.12 session plumbing ----

	void flashing::reset_for_session()
	{
		m_frame_count            = 0;
		m_activity_visible       = false;
		m_lost_frames            = 0;
		m_lost_since             = std::chrono::steady_clock::time_point{};
		m_completed_any_level    = false;
		m_submit_page_lost       = false;
		m_circles_ready          = false;
		m_circle_radius          = 0;
		m_current_pattern        = 0;
		m_selected_index         = -1;
		m_selected_stable_frames = 0;
		m_target_ready           = false;
		m_target                 = 0;
		m_answer_path            = 0;
		m_auto_input_enabled     = false;
		m_pending_verify_col     = -1;
		m_final_submit_at        = std::chrono::steady_clock::time_point{};
		m_next_input_at          = std::chrono::steady_clock::time_point{};
		m_last_flash             = 0;
		m_repeat_count           = 0;
		m_flash_union            = 0;
		m_blank_frames           = 0;
		m_detected_count         = 0;
		m_level_pending_slot     = 0;
		m_level_stable_frames    = 0;
		m_level_miss_frames      = 0;
		m_observed_level_slot    = 0;
		m_last_level_slot        = 0;
		m_level_focus            = {};
		m_level_focus_hit        = false;
		m_roi                    = {430, 285, 680, 540};
		m_decoded                = {};
		if (m_sink)
		{
			m_sink->set_status("SR");
		}
	}

	void flashing::clear_level_state()
	{
		m_current_pattern        = 0;
		m_selected_index         = -1;
		m_selected_stable_frames = 0;
		m_target_ready           = false;
		m_target                 = 0;
		m_answer_path            = 0;
		m_auto_input_enabled     = false;
		m_pending_verify_col     = -1;
		m_final_submit_at        = std::chrono::steady_clock::time_point{};
		m_next_input_at          = std::chrono::steady_clock::time_point{};
		m_last_flash             = 0;
		m_repeat_count           = 0;
		m_flash_union            = 0;
		m_blank_frames           = 0;
		m_detected_count         = 0;
		m_level_pending_slot     = 0;
		m_level_stable_frames    = 0;
		m_level_miss_frames      = 0;
		m_observed_level_slot    = 0;
		m_level_focus            = {};
		m_level_focus_hit        = false;
		m_submit_page_lost       = false;
		// m_last_level_slot is kept: the next tick compares against the new slot.
	}

	core::detection_result flashing::detect_active()
	{
		return is_activity_visible() ? core::detection_result::detected : core::detection_result::not_detected;
	}

	core::session_result flashing::run_session()
	{
		reset_for_session();
		if (m_log)
		{
			m_log->log("flashing: session start");
		}
		while (!m_runtime->stop_requested())
		{
			iterate();
			if (m_lost_frames > 0 && m_completed_any_level && !m_activity_visible)
			{
				// A page loss after the first completed round means the
				// minigame ended: the screen changed for good and no new
				// target will come. Re-detect a few more frames to rule out a
				// brief flicker, then exit.
				if (m_lost_frames >= lost_exit_confirm_checks)
				{
					if (m_log)
					{
						m_log->logf("flashing: page lost %d checks, exiting (completed=%d)", m_lost_frames, m_completed_any_level);
					}
					break;
				}
			}
			else if (m_lost_since != std::chrono::steady_clock::time_point{} && !m_activity_visible)
			{
				const auto miss_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
				    std::chrono::steady_clock::now() - m_lost_since)
				                         .count();
				if (miss_ms >= lost_exit_initial_ms)
				{
					if (m_log)
					{
						m_log->logf("flashing: page lost %lld ms >= budget %d ms, exiting (completed=%d)", static_cast<long long>(miss_ms), lost_exit_initial_ms, m_completed_any_level);
					}
					break;
				}
			}
			// Throttle: invisible pages poll slower than locked geometry.
			if (!m_activity_visible)
			{
				Sleep(50);
			}
			else if (!m_circles_ready)
			{
				Sleep(30);
			}
			else
			{
				Sleep(timer_ms);
			}
		}
		hide_overlay();
		if (m_log)
		{
			m_log->logf("flashing: session end (stop=%d, frame=%d)", m_runtime->stop_requested(), m_frame_count);
		}
		if (m_sink)
		{
			m_sink->set_status("A2 idle");
		}
		return m_runtime->stop_requested() ? core::session_result::stopped : core::session_result::completed;
	}

	void flashing::hide_overlay()
	{
		if (m_overlay)
		{
			m_overlay->clear();
		}
	}
}
