#include "activities/choose_fingerprint.hpp"

#include "activities/common/color.hpp"
#include "activities/common/input_simulator.hpp"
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
#include <functional>
#include <imgui.h>
#include <limits>
#include <numeric>
#include <string>
#include <utility>
#include <vector>
#include <windows.h>

namespace cbr::activities
{
	namespace
	{
		// Binary mask thresholds (spec 9.2): fingerprint foreground in
		// [25, 180] luma, plus bright pixels (g >= 185) when include_bright.
		constexpr int threshold_lo            = 25;
		constexpr int threshold_hi            = 180;
		constexpr int bright_g                = 185;
		constexpr int min_region_area         = 1659; // 1080p reference, squared for other heights
		constexpr double closing_kernel_ratio = 0.0028;
		constexpr int downsample_divisor      = 4;
		// NCC scale ladder (spec 9.3).
		constexpr double match_scales[] = {1.0, 1.15, 1.3, 1.45};
		constexpr int sample_stride     = 2; // sample every other pixel; downsampled ridges stay several px wide
		constexpr int integral_step     = 2; // sliding step on the downsampled target
		// The game draws each candidate slot inside a bright border frame. With
		// include_bright the border is binarized into the mask and, being nearly
		// identical across all 8 slots, dominates the NCC and drowns the actual
		// ridge texture (observed: all scores cluster 0.3-0.55, top-4 flips every
		// frame). Inset the slot ROI so the mask captures only the fingerprint.
		constexpr double slot_inset_fraction = 0.08;
		// Minimum confidence before a top-4 answer may drive automation: the
		// best slot must beat the noise floor or the ranking is unreliable
		// and gets re-read. Frame-to-frame consistency (m_answer_stable)
		// is the separation signal: a noisy top-4 flips between frames and
		// never accumulates stability, a settled one repeats and commits.
		constexpr double min_top1_score = 0.45;

		struct region
		{
			common::rect rect{};
			int pixels = 0;
		};

		// Gradient magnitude |dx| + |dy| of BT.601 gray. Used by
		// edge_weighted_gray and the cursor band score; absolute brightness
		// is unreliable under HDR tone mapping, gradients are not.
		int gradient_at(const core::frame& f, int x, int y)
		{
			x                             = std::clamp(x, 1, f.width - 2);
			y                             = std::clamp(y, 1, f.height - 2);
			const std::uint32_t* row_prev = &f.bgra[static_cast<size_t>(y - 1) * f.width];
			const std::uint32_t* row_cur  = &f.bgra[static_cast<size_t>(y) * f.width];
			const std::uint32_t* row_next = &f.bgra[static_cast<size_t>(y + 1) * f.width];
			const int dx                  = std::abs(common::gray_of(row_cur[x + 1]) - common::gray_of(row_cur[x - 1]));
			const int dy                  = std::abs(common::gray_of(row_next[x]) - common::gray_of(row_prev[x]));
			return dx + dy;
		}

		int odd_kernel_size(int min_dimension)
		{
			int size = std::max(3, static_cast<int>(std::lround(min_dimension * closing_kernel_ratio)));
			if (size % 2 == 0)
			{
				++size;
			}
			return size;
		}

		// Bridge horizontal gaps of up to max_gap between bright runs: keeps
		// title-text strokes connected so the row-run scan below can see
		// full-width bars.
		void bridge_horizontal_gaps(std::vector<std::uint8_t>& mask, int width, int height, int max_gap)
		{
			for (int y = 0; y < height; ++y)
			{
				int previous      = -1;
				std::uint8_t* row = mask.data() + static_cast<size_t>(y) * width;
				for (int x = 0; x < width; ++x)
				{
					if (!row[x])
					{
						continue;
					}
					if (previous >= 0 && x - previous - 1 <= max_gap)
					{
						std::fill(row + previous + 1, row + x, 1);
					}
					previous = x;
				}
			}
		}

		// Row-run scan for wide bright bars: any horizontal bright run >=
		// min_run becomes a title-bar candidate. This is the primary path;
		// connected-region extraction is only a fallback.
		std::vector<region> find_title_bars_by_runs(const core::frame& f, const std::vector<std::uint8_t>& mask, double scale)
		{
			const auto s_px = [&](int px) {
				return std::max(1, static_cast<int>(std::lround(px * scale)));
			};
			const int fw         = f.width;
			const int fh         = f.height;
			const int min_run    = s_px(269);
			const int bar_height = s_px(24);
			std::vector<region> candidates;
			for (int y = s_px(40); y < static_cast<int>(std::lround(fh * 0.86)); y += 2)
			{
				int start               = -1;
				const std::uint8_t* row = mask.data() + static_cast<size_t>(y) * fw;
				for (int x = 0; x <= fw; ++x)
				{
					const bool on = x < fw && row[x];
					if (on && start < 0)
					{
						start = x;
					}
					else if (!on && start >= 0)
					{
						if (x - start >= min_run)
						{
							region r;
							r.rect.x            = start;
							r.rect.y            = std::max(0, y - s_px(5));
							r.rect.w            = std::min(x - start, fw - r.rect.x);
							r.rect.h            = std::min(bar_height, fh - r.rect.y);
							r.pixels            = r.rect.w * r.rect.h;
							const double aspect = r.rect.w / static_cast<double>(std::max(1, r.rect.h));
							if (r.rect.w > s_px(269) && r.rect.h >= s_px(7) && r.rect.h <= s_px(48) && aspect > 5.0
							    && r.rect.cy() > fh * 0.04 && r.rect.cy() < fh * 0.86)
							{
								candidates.push_back(r);
							}
						}
						start = -1;
					}
				}
			}

			// Sort by width descending, then dedupe by vertical proximity and overlap.
			std::sort(candidates.begin(), candidates.end(), [](const region& a, const region& b) {
				return a.rect.w > b.rect.w;
			});
			std::vector<region> kept;
			for (const region& cand : candidates)
			{
				bool duplicate = false;
				for (const region& k : kept)
				{
					const int overlap =
					    std::min(cand.rect.x + cand.rect.w, k.rect.x + k.rect.w) - std::max(cand.rect.x, k.rect.x);
					if (std::abs(cand.rect.cy() - k.rect.cy()) <= s_px(24) && overlap > std::min(cand.rect.w, k.rect.w) * 0.45)
					{
						duplicate = true;
						break;
					}
				}
				if (!duplicate)
				{
					kept.push_back(cand);
				}
			}
			return kept;
		}

		// 8-connected flood fill over the mask; returns regions >= min_area.
		std::vector<region> connected_regions(const std::vector<std::uint8_t>& mask, int width, int height, int min_area)
		{
			std::vector<region> regions;
			std::vector<std::uint8_t> visited(static_cast<size_t>(width) * height, 0);
			for (int y = 0; y < height; ++y)
			{
				for (int x = 0; x < width; ++x)
				{
					const int seed = y * width + x;
					if (!mask[seed] || visited[seed])
					{
						continue;
					}
					int min_x = x, max_x = x, min_y = y, max_y = y;
					int pixels = 0;
					std::vector<std::pair<int, int>> stack;
					stack.emplace_back(x, y);
					visited[seed] = 1;
					while (!stack.empty())
					{
						const auto [cx, cy] = stack.back();
						stack.pop_back();
						++pixels;
						min_x = std::min(min_x, cx);
						max_x = std::max(max_x, cx);
						min_y = std::min(min_y, cy);
						max_y = std::max(max_y, cy);
						for (int dy = -1; dy <= 1; ++dy)
						{
							for (int dx = -1; dx <= 1; ++dx)
							{
								if (dx == 0 && dy == 0)
								{
									continue;
								}
								const int nx = cx + dx;
								const int ny = cy + dy;
								if (nx < 0 || nx >= width || ny < 0 || ny >= height)
								{
									continue;
								}
								const int idx = ny * width + nx;
								if (mask[idx] && !visited[idx])
								{
									visited[idx] = 1;
									stack.emplace_back(nx, ny);
								}
							}
						}
					}
					if (pixels >= min_area)
					{
						region r;
						r.rect.x = min_x;
						r.rect.y = min_y;
						r.rect.w = max_x - min_x + 1;
						r.rect.h = max_y - min_y + 1;
						r.pixels = pixels;
						regions.push_back(r);
					}
				}
			}
			return regions;
		}

		// 5-point mean smoothing over the projection; returns local-maximum
		// peak positions (absolute, base-offset applied) with greedy dedupe.
		std::vector<int> edge_line_peaks(const std::vector<int>& projection, int base, int min_dist)
		{
			const int n = static_cast<int>(projection.size());
			if (n < 5)
			{
				return {};
			}
			std::vector<int> smooth(n, 0);
			for (int i = 0; i < n; ++i)
			{
				int sum = 0;
				int cnt = 0;
				for (int k = -2; k <= 2; ++k)
				{
					const int j = i + k;
					if (j >= 0 && j < n)
					{
						sum += projection[j];
						++cnt;
					}
				}
				smooth[i] = sum / cnt;
			}
			int max_val = 0;
			for (const int v : smooth)
			{
				max_val = std::max(max_val, v);
			}
			if (max_val <= 0)
			{
				return {};
			}
			const int threshold = static_cast<int>(std::lround(max_val * 0.45));
			std::vector<std::pair<int, int>> candidates; // (value, position)
			for (int i = 1; i < n - 1; ++i)
			{
				if (smooth[i] >= threshold && smooth[i] >= smooth[i - 1] && smooth[i] >= smooth[i + 1])
				{
					candidates.emplace_back(smooth[i], i + base);
				}
			}
			std::sort(candidates.begin(), candidates.end(), [](const auto& a, const auto& b) {
				return a.first > b.first;
			});
			std::vector<int> kept;
			for (const auto& [value, pos] : candidates)
			{
				bool duplicate = false;
				for (const int k : kept)
				{
					if (std::abs(k - pos) < min_dist)
					{
						duplicate = true;
						break;
					}
				}
				if (!duplicate)
				{
					kept.push_back(pos);
				}
			}
			std::sort(kept.begin(), kept.end());
			return kept;
		}

		// Legacy selectGridBorderPairs: DFS over peak pairs minimizing
		// (side-expectedSide)^2 and (gap-expectedGap)^2 costs, honoring
		// minSide/maxSide and minGap/maxGap windows.
		std::vector<std::pair<int, int>> select_grid_border_pairs(const std::vector<int>& peaks, int pair_count, int min_side, int max_side, double expected_side, double expected_gap)
		{
			std::vector<std::pair<int, int>> best;
			std::vector<std::pair<int, int>> current;
			double best_cost  = 1e100;
			const int min_gap = std::max(1, static_cast<int>(std::lround(expected_gap * 0.25)));
			const int max_gap = std::max(min_gap, static_cast<int>(std::lround(expected_gap * 2.5)));

			std::function<void(int, double)> search = [&](int first_index, double cost) {
				if (static_cast<int>(current.size()) == pair_count)
				{
					if (cost < best_cost)
					{
						best_cost = cost;
						best      = current;
					}
					return;
				}
				const int pairs_left = pair_count - static_cast<int>(current.size());
				if (static_cast<int>(peaks.size()) - first_index < pairs_left * 2)
				{
					return;
				}
				for (int left_index = first_index; left_index + 1 < static_cast<int>(peaks.size()); ++left_index)
				{
					if (!current.empty())
					{
						const int gap = peaks[left_index] - current.back().second;
						if (gap < min_gap)
						{
							continue;
						}
						if (gap > max_gap)
						{
							break;
						}
					}
					for (int right_index = left_index + 1; right_index < static_cast<int>(peaks.size()); ++right_index)
					{
						const int side = peaks[right_index] - peaks[left_index];
						if (side < min_side)
						{
							continue;
						}
						if (side > max_side)
						{
							break;
						}
						double next_cost = cost + std::pow((side - expected_side) / expected_side, 2.0);
						if (!current.empty())
						{
							const int gap = peaks[left_index] - current.back().second;
							next_cost += std::pow((gap - expected_gap) / expected_gap, 2.0);
						}
						if (next_cost >= best_cost)
						{
							continue;
						}
						current.emplace_back(peaks[left_index], peaks[right_index]);
						search(right_index + 1, next_cost);
						current.pop_back();
					}
				}
			};

			search(0, 0.0);
			return best;
		}
	} // namespace

	choose_fingerprint::choose_fingerprint(core::activity_context context) :
	    m_capture(context.capture),
	    m_runtime(context.runtime),
	    m_preferences(context.preferences),
	    m_log(context.log),
	    m_sink(context.sink),
	    m_overlay(context.overlay),
	    m_input(context.input)
	{
	}

	double choose_fingerprint::analysis_scale(const core::frame& f) const
	{
		return f.height > 0 ? static_cast<double>(f.height) / reference_height : 1.0;
	}

	int choose_fingerprint::scaled_px(double value, double scale) const
	{
		return std::max(1, static_cast<int>(std::lround(value * scale)));
	}

	int choose_fingerprint::scaled_px(double value) const
	{
		return scaled_px(value, m_scale);
	}

	int choose_fingerprint::scaled_area(double area) const
	{
		return std::max(1, static_cast<int>(std::lround(area * m_scale * m_scale)));
	}

	common::rect choose_fingerprint::pad_rect(const common::rect& r, double fraction) const
	{
		const int pad    = static_cast<int>(std::lround(std::max(r.w, r.h) * fraction));
		common::rect out = r;
		out.x -= pad;
		out.y -= pad;
		out.w += pad * 2;
		out.h += pad * 2;
		return out;
	}

	common::rect choose_fingerprint::inset_rect(const common::rect& r, double fraction) const
	{
		const int inset  = static_cast<int>(std::lround(std::max(r.w, r.h) * fraction));
		common::rect out = r;
		out.x += inset;
		out.y += inset;
		out.w = std::max(1, out.w - inset * 2);
		out.h = std::max(1, out.h - inset * 2);
		return out;
	}

	// ---- 9.6 gate / page recognition ----

	bool choose_fingerprint::detect_activity(const core::frame& f, activity_layout& out)
	{
		const int fw = f.width;
		const int fh = f.height;
		if (fw <= 0 || fh <= 0)
		{
			return false;
		}
		m_scale = analysis_scale(f);

		// 1. bright mask (flashing-style white, aligned with the gate).
		std::vector<std::uint8_t> bright(static_cast<size_t>(fw) * fh, 0);
		for (int i = 0; i < fw * fh; ++i)
		{
			bright[i] = common::is_white_ui(f.bgra[i]) ? 1 : 0;
		}

		// 1.5 bridge horizontal gaps up to 18px so title text strokes merge
		// into full-width bars for the row-run scan below.
		bridge_horizontal_gaps(bright, fw, fh, scaled_px(18.0));

		// 2. closing (dilate then erode) with an odd kernel, one iteration.
		std::vector<std::uint8_t> closed = bright;
		{
			const int kernel = odd_kernel_size(std::min(fw, fh));
			const int half   = kernel / 2;
			std::vector<std::uint8_t> dilated(static_cast<size_t>(fw) * fh, 0);
			for (int y = 0; y < fh; ++y)
			{
				for (int x = 0; x < fw; ++x)
				{
					bool any = false;
					for (int dy = -half; dy <= half && !any; ++dy)
					{
						const int ny = y + dy;
						if (ny < 0 || ny >= fh)
						{
							continue;
						}
						for (int dx = -half; dx <= half; ++dx)
						{
							const int nx = x + dx;
							if (nx < 0 || nx >= fw)
							{
								continue;
							}
							if (bright[ny * fw + nx])
							{
								any = true;
								break;
							}
						}
					}
					dilated[y * fw + x] = any ? 1 : 0;
				}
			}
			for (int y = 0; y < fh; ++y)
			{
				for (int x = 0; x < fw; ++x)
				{
					bool all = true;
					for (int dy = -half; dy <= half && all; ++dy)
					{
						const int ny = y + dy;
						if (ny < 0 || ny >= fh)
						{
							all = false;
							break;
						}
						for (int dx = -half; dx <= half; ++dx)
						{
							const int nx = x + dx;
							if (nx < 0 || nx >= fw)
							{
								all = false;
								break;
							}
							if (!dilated[ny * fw + nx])
							{
								all = false;
								break;
							}
						}
					}
					closed[y * fw + x] = all ? 1 : 0;
				}
			}
		}

		// 3. connected regions (8-neighbor, min area).
		const std::vector<region> regions = connected_regions(closed, fw, fh, scaled_area(min_region_area));

		// 4-5. title bar candidates: row-run scan (primary path) plus
		// strips from connected regions (fallback), so title text survives
		// stroke gaps inside the closing kernel.
		std::vector<region> title_candidates = find_title_bars_by_runs(f, closed, m_scale);
		for (const region& r : regions)
		{
			const int w               = r.rect.w;
			const int h               = r.rect.h;
			const auto is_title_shape = [&](const common::rect& rc) {
				return rc.w > scaled_px(269) && rc.h >= scaled_px(7) && rc.h <= scaled_px(48) && rc.w > rc.h * 5 && rc.cy() > fh * 0.04 && rc.cy() < fh * 0.86;
			};
			if (is_title_shape(r.rect))
			{
				title_candidates.push_back(r);
			}
			else if (r.rect.w > scaled_px(269) && h > scaled_px(48) && h < scaled_px(140) && r.rect.cy() > fh * 0.04
			    && r.rect.cy() < fh * 0.86)
			{
				// Legacy extractTitleStripFromTallRegion: scan from the top of
				// the tall region, keep the first active run (gap <= max_gap),
				// then measure the strip's true pixel bounds.
				const int row_on       = std::max(4, static_cast<int>(std::lround(w * 0.012)));
				const int max_gap      = scaled_px(4);
				const int max_search_h = std::min(h, scaled_px(62));
				int start              = -1;
				int end                = -1;
				int gap                = 0;
				for (int yy = 0; yy < max_search_h; ++yy)
				{
					const std::uint8_t* row = &closed[(r.rect.y + yy) * fw + r.rect.x];
					int count               = 0;
					for (int x = 0; x < w; ++x)
					{
						if (row[x])
						{
							++count;
						}
					}
					if (count >= row_on)
					{
						if (start < 0)
						{
							start = yy;
						}
						end = yy;
						gap = 0;
					}
					else if (start >= 0 && ++gap > max_gap)
					{
						break;
					}
				}
				if (start < 0 || end < start)
				{
					continue;
				}
				const int y0 = r.rect.y + start;
				const int y1 = r.rect.y + end;
				int min_x    = r.rect.x + w;
				int max_x    = r.rect.x - 1;
				int pixels   = 0;
				for (int y = y0; y <= y1; ++y)
				{
					const std::uint8_t* row = &closed[y * fw];
					for (int x = r.rect.x; x < r.rect.x + w; ++x)
					{
						if (!row[x])
						{
							continue;
						}
						min_x = std::min(min_x, x);
						max_x = std::max(max_x, x);
						++pixels;
					}
				}
				if (max_x < min_x)
				{
					continue;
				}
				common::rect strip{min_x, y0, max_x - min_x + 1, y1 - y0 + 1};
				if (is_title_shape(strip))
				{
					region sr;
					sr.rect   = strip;
					sr.pixels = pixels;
					title_candidates.push_back(sr);
				}
			}
		}

		// 6. triple match: target / components / signals (candidates from the
		// merged bar list so row-run bars can fill all three roles).
		std::vector<region> target_cands;
		std::vector<region> component_cands;
		std::vector<region> signal_cands;
		for (const region& r : title_candidates)
		{
			if (r.rect.w > scaled_px(461) && r.rect.w < scaled_px(1056) && r.rect.cy() > fh * 0.05 && r.rect.cy() < fh * 0.20)
			{
				target_cands.push_back(r);
			}
			if (r.rect.w > scaled_px(307) && r.rect.w < scaled_px(730))
			{
				component_cands.push_back(r);
			}
			if (r.rect.cy() < fh * 0.84)
			{
				signal_cands.push_back(r);
			}
		}

		const auto same_rect = [](const common::rect& a, const common::rect& b) {
			return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h;
		};
		int best_score = 0;
		bool found     = false;
		region best_target;
		region best_components;
		region best_signals;
		common::rect best_panel;
		for (const region& t : target_cands)
		{
			for (const region& c : component_cands)
			{
				// Legacy iterates one bar list and skips the same bar by
				// pointer; the three roles must be distinct bars.
				if (same_rect(c.rect, t.rect))
				{
					continue;
				}
				if (c.rect.cx() >= t.rect.cx() - scaled_px(384))
				{
					continue;
				}
				if (c.rect.cy() <= t.rect.cy() + fh * 0.07 || c.rect.cy() >= t.rect.cy() + fh * 0.23)
				{
					continue;
				}
				for (const region& s : signal_cands)
				{
					// Signals must be a third distinct bar.
					if (same_rect(s.rect, t.rect) || same_rect(s.rect, c.rect))
					{
						continue;
					}
					if (s.rect.cy() <= c.rect.cy() + fh * 0.35)
					{
						continue;
					}
					if (std::abs(s.rect.cx() - t.rect.cx()) > scaled_px(230))
					{
						continue;
					}
					if (std::abs(s.rect.w - t.rect.w) > scaled_px(307))
					{
						continue;
					}
					common::rect panel;
					panel.x = c.rect.x - scaled_px(36);
					panel.y = t.rect.y - scaled_px(14);
					panel.w = std::max(t.rect.right(), s.rect.right()) + scaled_px(36) - panel.x;
					panel.h = s.rect.bottom() + scaled_px(170) - panel.y;
					if (panel.w <= scaled_px(864) || panel.h <= fh * 0.45 || panel.w <= panel.h || panel.w >= panel.h * 2)
					{
						continue;
					}
					const int score = t.pixels + c.pixels + s.pixels
					    - static_cast<int>(std::lround(std::abs(s.rect.cx() - t.rect.cx()) * 2.0))
					    - static_cast<int>(std::lround(std::abs((t.rect.cx() - c.rect.cx()) - scaled_px(595)) * 1.5));
					if (score > best_score)
					{
						best_score      = score;
						best_target     = t;
						best_components = c;
						best_signals    = s;
						best_panel      = panel;
						found           = true;
					}
				}
			}
		}
		if (!found)
		{
			return false;
		}

		// The triple-match target bar is itself the ROI anchor: detect_rois
		// uses the target as the title-bar reference.
		out.title_bar  = best_target.rect;
		out.components = best_components.rect;
		out.signals    = best_signals.rect;
		out.panel      = best_panel;
		out.score      = best_score;
		return true;
	}

	// ---- 9.5 target ROI ----

	bool choose_fingerprint::detect_rois(const core::frame& f, const activity_layout& layout, common::rect& target, std::vector<common::rect>& boxes) const
	{
		const common::rect& tb = layout.title_bar;
		const common::rect& sb = layout.signals;
		target.x               = tb.x + static_cast<int>(std::lround(tb.w * 0.12));
		target.w               = tb.x + static_cast<int>(std::lround(tb.w * 0.72)) - target.x;
		target.y               = tb.y + tb.h + static_cast<int>(std::lround(tb.h * 0.35));
		target.h               = sb.y - static_cast<int>(std::lround(tb.h * 0.55)) - target.y;
		const bool target_ok =
		    target.w > 0 && target.h > 0 && target.x >= 0 && target.y >= 0 && target.right() <= f.width && target.bottom() <= f.height;
		if (!target_ok)
		{
			return false;
		}
		if (!detect_component_boxes_by_border(f, layout.components, layout.panel, boxes))
		{
			return false;
		}
		return boxes.size() == static_cast<size_t>(option_count);
	}

	// ---- 9.4 component slot boxes by border projection ----

	bool choose_fingerprint::detect_component_boxes_by_border(const core::frame& f, const common::rect& cb, const common::rect& panel, std::vector<common::rect>& boxes) const
	{
		const int search_left   = cb.x + static_cast<int>(std::lround(cb.w * 0.08));
		const int search_right  = cb.x + static_cast<int>(std::lround(cb.w * 0.86));
		const int search_top    = cb.y + cb.h + static_cast<int>(std::lround(cb.h * 0.25));
		const int search_bottom = panel.y + static_cast<int>(std::lround(panel.h * 0.84));
		const int left          = std::max(1, search_left);
		const int right         = std::min(f.width - 1, search_right);
		const int top           = std::max(1, search_top);
		const int bottom        = std::min(f.height - 1, search_bottom);
		if (left >= right || top >= bottom)
		{
			return false;
		}

		// Vertical-edge projection (columns): adjacent gray difference summed over rows.
		const int span_x = right - left;
		const int span_y = bottom - top;
		std::vector<int> proj_x(span_x, 0);
		std::vector<int> proj_y(span_y, 0);
		for (int y = top; y < bottom; ++y)
		{
			const std::uint32_t* row0 = &f.bgra[y * f.width + left];
			const std::uint32_t* row1 = &f.bgra[(y + 1) * f.width + left];
			for (int x = 0; x < span_x; ++x)
			{
				proj_x[x] += std::abs(common::gray_of(row0[x + 1]) - common::gray_of(row0[x]));
				proj_y[y - top] += std::abs(common::gray_of(row1[x]) - common::gray_of(row0[x]));
			}
		}

		const int min_dist             = scaled_px(10);
		const std::vector<int> v_peaks = edge_line_peaks(proj_x, left, min_dist);
		const std::vector<int> h_peaks = edge_line_peaks(proj_y, top, min_dist);
		if (v_peaks.size() < 4 || h_peaks.size() < 8)
		{
			return false;
		}

		// Column pairs: exactly 2, spacing in [max(45px, 0.16cb.w), max(min_side+1, 0.36cb.w)].
		const int min_side   = std::max(scaled_px(45), static_cast<int>(std::lround(cb.w * 0.16)));
		const int max_side   = std::max(min_side + 1, static_cast<int>(std::lround(cb.w * 0.36)));
		const auto col_pairs = select_grid_border_pairs(v_peaks, 2, min_side, max_side, cb.w * 0.255, cb.w * 0.05);
		if (col_pairs.size() != 2)
		{
			return false;
		}

		// Row pairs: exactly 4, spacing in [0.72avgW, 1.35avgW] where avgW is the mean column width.
		const double avg_w = ((col_pairs[0].second - col_pairs[0].first) + (col_pairs[1].second - col_pairs[1].first)) / 2.0;
		const auto row_pairs = select_grid_border_pairs(h_peaks, 4, static_cast<int>(std::lround(avg_w * 0.72)), static_cast<int>(std::lround(avg_w * 1.35)), avg_w, avg_w * 0.20);
		if (row_pairs.size() != 4)
		{
			return false;
		}

		// 8 boxes, row-major; left column gets 1-based odd indices.
		boxes.clear();
		boxes.reserve(option_count);
		for (int row = 0; row < 4; ++row)
		{
			const int slot_h = row_pairs[row].second - row_pairs[row].first + 1;
			for (int col = 0; col < 2; ++col)
			{
				common::rect box;
				box.x = col_pairs[col].first;
				box.y = row_pairs[row].first;
				box.w = col_pairs[col].second - col_pairs[col].first + 1;
				box.h = slot_h;
				boxes.push_back(box);
			}
		}
		return true;
	}

	// ---- success panel (9.6) ----

	// Anchors the expected SIGNAL MATCH popup area on the detected panel,
	// because the popup spans both panes. The success panel is a solid
	// WHITE banner; the game's error feedback is a solid RED banner drawn
	// at the same spot. Counting only white pixels mistook the error
	// banner's white text for success (w=4..17% vs real 50%+), so the red
	// channel is measured too and a red-dominant probe is rejected.
	bool choose_fingerprint::is_success_panel_visible(const core::frame& f, const common::rect& panel, int* white_pct_out, int* red_pct_out) const
	{
		const int fw = f.width;
		const int fh = f.height;
		if (fw <= 0 || fh <= 0 || panel.w <= 0 || panel.h <= 0)
		{
			if (white_pct_out)
			{
				*white_pct_out = 0;
			}
			if (red_pct_out)
			{
				*red_pct_out = 0;
			}
			return false;
		}
		const int sx   = panel.x + static_cast<int>(std::lround(panel.w * 0.27));
		const int sy   = panel.y + static_cast<int>(std::lround(panel.h * 0.40));
		const int ex   = panel.x + static_cast<int>(std::lround(panel.w * 0.75));
		const int ey   = panel.y + static_cast<int>(std::lround(panel.h * 0.60));
		const int step = std::max(1, static_cast<int>(std::lround(panel.w / 314.0)));
		int white      = 0;
		int red        = 0;
		int total      = 0;
		for (int y = std::max(0, sy); y < std::min(fh, ey); y += step)
		{
			const std::uint32_t* row = &f.bgra[y * fw];
			for (int x = std::max(0, sx); x < std::min(fw, ex); x += step)
			{
				++total;
				if (common::is_white_ui(row[x]))
				{
					++white;
				}
				else if (common::is_red(row[x]))
				{
					++red;
				}
			}
		}
		if (white_pct_out)
		{
			*white_pct_out = total > 0 ? white * 100 / total : 0;
		}
		if (red_pct_out)
		{
			*red_pct_out = total > 0 ? red * 100 / total : 0;
		}
		// Red-dominant probe = the game's error banner (white text on red),
		// which must never count as success.
		if (total > 0 && red * 100 >= total * 20)
		{
			return false;
		}
		// Solid white success banner: requires a strong white majority and
		// no significant red; keeps the blink/transition dim frames out
		// (they stay below 25% white, so the confirmation counter freezes
		// instead of resetting mid-success).
		return total > 0 && white * 100 >= total * 25 && white * 100 > red * 100 * 4;
	}

	// ---- fingerprint binarization / downsampling / trimming ----

	choose_fingerprint::binary_mask choose_fingerprint::binarize_roi(const core::frame& f, const common::rect& roi, bool include_bright) const
	{
		binary_mask out;
		const int left   = std::max(0, roi.x);
		const int top    = std::max(0, roi.y);
		const int right  = std::min(f.width, roi.right());
		const int bottom = std::min(f.height, roi.bottom());
		if (left >= right || top >= bottom)
		{
			return out;
		}
		out.w = right - left;
		out.h = bottom - top;
		out.data.resize(static_cast<size_t>(out.w) * out.h);
		for (int y = top; y < bottom; ++y)
		{
			const std::uint32_t* row = &f.bgra[y * f.width];
			const int dy             = y - top;
			for (int x = left; x < right; ++x)
			{
				const std::uint32_t px = row[x];
				const int gray         = common::gray_of(px);
				// The game's cursor highlight is a saturated yellow frame.
				// With include_bright it lands in the mask (g >= bright_g)
				// and, sitting on top of a slot, drags that slot's NCC score
				// up or down by ~0.05 every time the cursor moves over it -
				// enough to flip the top-4 and shuttle a stable answer in and
				// out of the confidence gate (observed in the third round).
				// Fingerprint ridges are neutral gray/white (b ~= g ~= r), so
				// a yellow-dominant pixel (g high, b much lower) can never be
				// fingerprint content; exclude it unconditionally.
				const std::uint8_t r = common::r_of(px);
				const std::uint8_t g = common::g_of(px);
				const std::uint8_t b = common::b_of(px);
				// UI overlays are saturated primaries that must never enter a
				// fingerprint mask: yellow = the cursor highlight frame,
				// red = the game's error banner (its fade-out frame leaves a
				// red tint over the target region that inflates every NCC
				// score for exactly one frame - observed: 0.61 on the banner
				// fade, 0.40-0.50 on every settled frame after it).
				const bool yellow = r >= bright_g && g >= bright_g && b < bright_g - 35;
				const bool red    = r >= bright_g && g < bright_g - 35 && b < bright_g - 35;
				const bool on = !yellow && !red && ((gray >= threshold_lo && gray <= threshold_hi) || (include_bright && g >= bright_g));
				out.data[static_cast<size_t>(dy) * out.w + (x - left)] = on ? 1 : 0;
			}
		}
		return out;
	}

	choose_fingerprint::binary_mask choose_fingerprint::downsample_mask(const binary_mask& src) const
	{
		binary_mask out;
		if (src.w <= 0 || src.h <= 0)
		{
			return out;
		}
		out.w = std::max(1, src.w / downsample_divisor);
		out.h = std::max(1, src.h / downsample_divisor);
		out.data.resize(static_cast<size_t>(out.w) * out.h);
		for (int y = 0; y < out.h; ++y)
		{
			const int sy = std::min(src.h - 1, y * src.h / out.h);
			for (int x = 0; x < out.w; ++x)
			{
				const int sx                                 = std::min(src.w - 1, x * src.w / out.w);
				out.data[static_cast<size_t>(y) * out.w + x] = src.data[static_cast<size_t>(sy) * src.w + sx];
			}
		}
		return out;
	}

	void choose_fingerprint::trim_mask(binary_mask& mask) const
	{
		if (mask.w <= 0 || mask.h <= 0)
		{
			return;
		}
		int min_x = mask.w, max_x = -1, min_y = mask.h, max_y = -1;
		for (int y = 0; y < mask.h; ++y)
		{
			for (int x = 0; x < mask.w; ++x)
			{
				if (mask.data[static_cast<size_t>(y) * mask.w + x])
				{
					min_x = std::min(min_x, x);
					max_x = std::max(max_x, x);
					min_y = std::min(min_y, y);
					max_y = std::max(max_y, y);
				}
			}
		}
		if (max_x < 0)
		{
			mask.data.assign(mask.data.size(), 0);
			return;
		}
		const int nw = max_x - min_x + 1;
		const int nh = max_y - min_y + 1;
		binary_mask trimmed;
		trimmed.w = nw;
		trimmed.h = nh;
		trimmed.data.resize(static_cast<size_t>(nw) * nh);
		for (int y = min_y; y <= max_y; ++y)
		{
			const std::uint8_t* src = &mask.data[static_cast<size_t>(y) * mask.w + min_x];
			std::uint8_t* dst       = &trimmed.data[static_cast<size_t>(y - min_y) * nw];
			std::copy(src, src + nw, dst);
		}
		mask = std::move(trimmed);
	}

	// ---- 9.3 NCC matching ----

	double choose_fingerprint::match_score(const binary_mask& target, const binary_mask& component, double scale, int* match_x, int* match_y, int* match_w, int* match_h, double* overlap_out) const
	{
		if (target.w <= 0 || target.h <= 0 || component.w <= 0 || component.h <= 0)
		{
			return -1.0;
		}
		const int sw = std::max(scaled_px(8), static_cast<int>(std::lround(component.w * scale)));
		const int sh = std::max(scaled_px(8), static_cast<int>(std::lround(component.h * scale)));
		if (sw >= target.w || sh >= target.h)
		{
			return -1.0; // the component must be strictly smaller than the target
		}

		// Resize the component mask to the scaled window (nearest neighbor);
		// the sw*sh window is what we slide over the target, so the mask must
		// have exactly that many samples.
		binary_mask scaled;
		if (sw == component.w && sh == component.h)
		{
			scaled = component;
		}
		else
		{
			scaled.w = sw;
			scaled.h = sh;
			scaled.data.resize(static_cast<size_t>(sw) * sh);
			for (int y = 0; y < sh; ++y)
			{
				const int sy            = std::min(component.h - 1, y * component.h / sh);
				const std::uint8_t* src = &component.data[static_cast<size_t>(sy) * component.w];
				std::uint8_t* dst       = &scaled.data[static_cast<size_t>(y) * sw];
				for (int x = 0; x < sw; ++x)
				{
					dst[x] = src[std::min(component.w - 1, x * component.w / sw)];
				}
			}
		}

		// Component-side statistics over a strided sample of the scaled
		// window; stride keeps the workload ~4x lower while the downsampled
		// ridges remain several pixels wide (structure survives).
		int n             = 0;
		long long csum    = 0;
		long long csum_sq = 0;
		for (int y = 0; y < sh; y += sample_stride)
		{
			const std::uint8_t* src = &scaled.data[static_cast<size_t>(y) * sw];
			for (int x = 0; x < sw; x += sample_stride)
			{
				const int v = src[x];
				csum += v;
				csum_sq += v * v;
				++n;
			}
		}
		if (n == 0)
		{
			return -1.0;
		}
		const double cvar = static_cast<double>(csum_sq) - static_cast<double>(csum) * csum / n;
		if (cvar < 1e-6)
		{
			return -1.0;
		}

		// Slide the window; both the target window and the component are
		// sampled with the same stride so the statistics stay consistent.
		double best = -1.0;
		int best_x0 = 0;
		int best_y0 = 0;
		for (int y0 = 0; y0 + sh <= target.h; y0 += integral_step)
		{
			for (int x0 = 0; x0 + sw <= target.w; x0 += integral_step)
			{
				long long tsum    = 0;
				long long tsum_sq = 0;
				long long tcross  = 0;
				for (int y = 0; y < sh; y += sample_stride)
				{
					const std::uint8_t* trow = &target.data[static_cast<size_t>(y0 + y) * target.w + x0];
					const std::uint8_t* crow = &scaled.data[static_cast<size_t>(y) * sw];
					for (int x = 0; x < sw; x += sample_stride)
					{
						const int tv = trow[x];
						const int cv = crow[x];
						tsum += tv;
						tsum_sq += tv * tv;
						tcross += tv * cv;
					}
				}
				const double tvar = static_cast<double>(tsum_sq) - static_cast<double>(tsum) * tsum / n;
				if (tvar < 1e-6)
				{
					continue;
				}
				const double dot   = static_cast<double>(tcross) - static_cast<double>(tsum) * csum / n;
				const double score = dot / std::sqrt(tvar * cvar);
				if (score > best)
				{
					best = score;
					best_x0
						= x0;
						best_y0
							= y0;
				}
			}
		}
		if (match_x)
		{
			*match_x = best_x0;
		}
		if (match_y)
		{
			*match_y = best_y0;
		}
		if (match_w)
		{
			*match_w = best >= 0.0 ? sw : 0;
		}
		if (match_h)
		{
			*match_h = best >= 0.0 ? sh : 0;
		}
		if (overlap_out)
		{
			// Ridge-overlap rate at the best window: the NCC score is
			// dominated by the both-zero background agreement (the target is
			// only ~19% foreground), so true vs distractor slots collapse
			// into a narrow band (0.42-0.58 vs 0.25-0.46). The overlap rate
			// - (ridges of the component that land on target ridges) minus
			// (ridges that land on target valleys) - concentrates on the
			// discriminating pixels and separates the groups by 2-3x
			// (measured 0.44-0.59 true vs 0.006-0.24 distractor).
			*overlap_out = -1.0;
			if (best >= 0.0)
			{
				long long comp_ones = 0;
				long long hit       = 0;
				long long miss      = 0;
				for (int y = 0; y < sh; y += sample_stride)
				{
					const std::uint8_t* trow = &target.data[static_cast<size_t>(best_y0 + y) * target.w + best_x0];
					const std::uint8_t* crow = &scaled.data[static_cast<size_t>(y) * sw];
					for (int x = 0; x < sw; x += sample_stride)
					{
						const int cv = crow[x];
						if (cv)
						{
							++comp_ones;
							if (trow[x])
							{
								++hit;
							}
							else
							{
								++miss;
							}
						}
					}
				}
				if (comp_ones > 0)
				{
					*overlap_out = static_cast<double>(hit - miss) / comp_ones;
				}
			}
		}
		return best;
	}

	bool choose_fingerprint::answer_scores(const core::frame& f, const common::rect& target, const std::vector<common::rect>& boxes)
	{
		const common::rect troi    = pad_rect(target, 0.02);
		const binary_mask raw_mask = binarize_roi(f, troi, true);
		if (raw_mask.data.empty())
		{
			m_cache_valid = false;
			return false;
		}
		// The target region must actually look like a fingerprint. A page
		// that is animating away or covered by UI yields a near-empty mask
		// (dark overlay) or a near-solid one (white panel), and NCC would
		// happily "match" that garbage against every candidate. Reject both
		// extremes so a vanished fingerprint can never seed the answer.
		int foreground = 0;
		int max_x = -1, max_y = -1;
		for (int y = 0; y < raw_mask.h; ++y)
		{
			const std::uint8_t* row = &raw_mask.data[static_cast<size_t>(y) * raw_mask.w];
			for (int x = 0; x < raw_mask.w; ++x)
			{
				if (row[x])
				{
					++foreground;
					if (x > max_x)
					{
						max_x = x;
					}
					if (y > max_y)
					{
						max_y = y;
					}
				}
			}
		}
		const double fill =
		    static_cast<double>(foreground) / static_cast<double>(std::max(1, static_cast<int>(raw_mask.data.size())));
		const auto score_log_ok = [&]() {
			// The rejection paths below re-run every frame while the page is
			// unusable; allow the log line at most once per second so the
			// session log does not drown in repeated one-liners.
			if (!m_log)
			{
				return false;
			}
			const auto now = std::chrono::steady_clock::now();
			if (m_last_score_log_at.time_since_epoch().count() != 0 &&
			    now - m_last_score_log_at < std::chrono::seconds(1))
			{
				return false;
			}
			m_last_score_log_at = now;
			return true;
		};
		if (fill < 0.05 || fill > 0.85)
		{
			m_cache_valid = false;
			m_match_boxes = {};
			if (score_log_ok())
			{
				m_log->logf("choose: scored: target fill invalid (%.2f)", fill);
			}
			return false;
		}
		if (max_x < 0)
		{
			m_cache_valid = false;
			m_match_boxes = {};
			return false;
		}
		const binary_mask tmask = downsample_mask(raw_mask);
		// Downsample mapping from tmask coordinates back to frame pixels.
		const double rx = static_cast<double>(raw_mask.w) / tmask.w;
		const double ry = static_cast<double>(raw_mask.h) / tmask.h;
		std::array<double, option_count> scores{};
		std::array<double, option_count> overlaps{}; // ridge-overlap rate of each slot's best window (P0 metric; used to re-rank low-confidence reads which NCC cannot separate)
		for (int i = 0; i < option_count && i < static_cast<int>(boxes.size()); ++i)
		{
			// Spec 9.3 component side: binarize -> trim -> downsample -> trim,
			// so base_w/base_h measure the trimmed, downsampled mask. The slot
			// ROI is inset by slot_inset_fraction instead of padded: the game's
			// bright border frame would otherwise enter the mask (via
			// include_bright) and, being identical across all 8 slots, dominate
			// the NCC at the expense of the ridge texture itself.
			const common::rect croi = inset_rect(boxes[i], slot_inset_fraction);
			binary_mask cmask      = binarize_roi(f, croi, true);
			trim_mask(cmask);
			cmask = downsample_mask(cmask);
			trim_mask(cmask);
			double best = -1.0;
			double best_overlap = -1.0;
			int best_x = 0, best_y = 0, best_w = 0, best_h = 0;
			for (const double s : match_scales)
			{
				int mx = 0, my = 0, mw = 0, mh = 0;
				double ov = -1.0;
				const double sc = match_score(tmask, cmask, s, &mx, &my, &mw, &mh, &ov);
				if (sc > best)
				{
					best         = sc;
					best_overlap = ov;
					best_x       = mx;
					best_y       = my;
					best_w       = mw;
					best_h       = mh;
				}
			}
			scores[i]   = best;
			overlaps[i] = best_overlap;
			// Best-match window of this slot inside the target fingerprint,
			// in frame coordinates: a slot's fragment covers only that patch
			// of the full fingerprint, never the whole region.
			if (best_w > 0 && best_h > 0)
			{
				const int raw_x = std::min(raw_mask.w - 1, static_cast<int>(std::lround(best_x * rx)));
				const int raw_y = std::min(raw_mask.h - 1, static_cast<int>(std::lround(best_y * ry)));
				m_match_boxes[i] = common::rect{troi.x + raw_x, troi.y + raw_y, std::max(1, static_cast<int>(std::lround(best_w * rx))), std::max(1, static_cast<int>(std::lround(best_h * ry)))};
			}
			else
			{
				m_match_boxes[i] = {};
			}
		}
		const int valid_scores = static_cast<int>(std::count_if(scores.begin(), scores.end(), [](double s) {
			return s > -1.0;
		}));
		if (valid_scores < 4)
		{
			// Fingerprint features are insufficient this frame; keep
			// the answer cache invalid and mark no slot as correct so the
			// automation does not act on unreliable scores.
			m_cache_valid = false;
			m_match_boxes = {};
			if (score_log_ok())
			{
				m_log->logf("choose: scored: insufficient valid=%d", valid_scores);
			}
			return false;
		}
		std::array<int, option_count> order{0, 1, 2, 3, 4, 5, 6, 7};
		std::sort(order.begin(), order.end(), [&](int a, int b) {
			return scores[a] > scores[b];
		});
		// Confidence gate: the ranking only becomes actionable when the best
		// score clears the noise floor. A small gap45 (4th vs 5th slot) is
		// NOT a reason to reject: two slots can be genuinely tied (observed:
		// 4=49 7=48 6=42 5=41 8=41, gap45=0.001, 137 identical frames), and
		// waiting never separates a real tie - it only deadlocks the round.
		// Frame-to-frame consistency (m_answer_stable upstream) is the much
		// stronger signal: a noisy ranking flips between frames and never
		// accumulates stability, while a settled answer repeats and is
		// committed after answer_stable_frames. Wrong answers are caught by
		// the game's error banner and the bounded retry budget.
		if (scores[order[0]] < min_top1_score)
		{
			// Low-confidence read. A single weak frame is neutral (upstream
			// keeps m_answer_stable), but a ranking that repeats identically
			// on a still page is the round's true score - waiting would
			// deadlock forever (observed: 110s of identical top1=0.44 after
			// an error banner). Degrade after N identical frames: commit the
			// ranking anyway and let the game's error banner arbitrate
			// (bounded by the retry budget and failed-set exclusion).
			const std::array<int, 4> rank{order[0], order[1], order[2], order[3]};
			const bool same_rank = m_low_conf_frames > 0 && rank[0] == m_low_conf_rank[0] && rank[1] == m_low_conf_rank[1] && rank[2] == m_low_conf_rank[2] && rank[3] == m_low_conf_rank[3];
			if (same_rank)
			{
				m_low_conf_frames = std::min(m_low_conf_frames + 1, low_conf_submit_frames);
			}
			else
			{
				m_low_conf_rank   = {rank[0], rank[1], rank[2], rank[3]};
				m_low_conf_frames = 1;
			}
			if (m_low_conf_frames < low_conf_submit_frames)
			{
				m_cache_valid = false;
				m_match_boxes = {};
				if (score_log_ok())
				{
					std::string all;
					for (int i = 0; i < option_count; ++i)
					{
						all += std::to_string(i + 1) + "=" + std::to_string(static_cast<int>(std::lround(scores[i] * 100))) + " ";
					}
					std::string bs;
					for (const common::rect& b : boxes)
					{
						bs += "(" + std::to_string(b.x) + "," + std::to_string(b.y) + "," + std::to_string(b.w) + "," + std::to_string(b.h) + ") ";
					}
					const double gap45 = scores[order[3]] - scores[order[4]];
					m_log->logf("choose: scored: low confidence top1=%.2f gap45=%.3f target=(%d,%d,%d,%d) boxes=%s scores=%s", scores[order[0]], gap45, target.x, target.y, target.w, target.h, bs.c_str(), all.c_str());
				}
				return false;
			}
			// Degrade: the still page's score is what it is; commit and let
			// the game judge. Log once so the retry path is visible.
			//
			// The NCC top-4 on a hard round is a coin flip between two
			// near-tied groups (measured: (7,8,3,1) vs (7,3,8,6) alternate
			// frame-to-frame); the ridge-overlap rate separates them 2-3x
			// better. Re-rank by overlap when available so the degraded
			// commit starts from the most discriminative read, then fall
			// through to the failed-set exclusion.
			{
				int usable = 0;
				for (double ov : overlaps)
				{
					if (ov >= 0.0)
					{
						++usable;
					}
				}
				if (usable >= 4)
				{
					std::sort(order.begin(), order.end(), [&](int a, int b) {
						return overlaps[a] > overlaps[b];
					});
				}
			}
			m_low_conf_frames = 0;
			m_cache_valid     = false;
			m_match_boxes     = {};
			if (m_log)
			{
				std::string all;
				for (int i = 0; i < option_count; ++i)
				{
					all += std::to_string(i + 1) + "=" + std::to_string(static_cast<int>(std::lround(scores[i] * 100))) + " ";
				}
				m_log->logf("choose: scored: low confidence stable %d frames, committing ranking anyway (top1=%.2f) scores=%s", low_conf_submit_frames, scores[order[0]], all.c_str());
			}
			// Fall through to the failed-set exclusion and commit below.
		}
		else
		{
			m_low_conf_frames = 0;
		}
		// Exclude top-4 sets the game already rejected this round: the gap45
		// gate is gone, so the anchor is the first three slots (highest NCC)
		// and the 4th slot is picked from the next-best candidates, skipping
		// any combination that failed. Only one set is rejected per banner,
		// so this terminates within the retry budget instead of resubmitting
		// the same wrong answer until the session ends.
		int chosen4 = -1;
		for (int slot = 3; slot < option_count && chosen4 < 0; ++slot)
		{
			std::array<bool, option_count> cand{};
			cand[order[0]] = true;
			cand[order[1]] = true;
			cand[order[2]] = true;
			cand[order[slot]] = true;
			bool failed = false;
			for (int f = 0; f < m_failed_set_count; ++f)
			{
				if (cand == m_failed_sets[f])
				{
					failed = true;
					break;
				}
			}
			if (!failed)
			{
				chosen4 = slot;
			}
		}
		if (chosen4 < 0)
		{
			// Every candidate set was rejected by the game; nothing left to
			// try without flipping the strong anchors, so wait for a fresh
			// read instead of resubmitting a known-wrong set.
			m_cache_valid = false;
			m_match_boxes = {};
			if (score_log_ok())
			{
				m_log->log("choose: scored: all top-4 candidates rejected by game");
			}
			return false;
		}
		m_correct.fill(false);
		m_correct[order[0]] = true;
		m_correct[order[1]] = true;
		m_correct[order[2]] = true;
		m_correct[order[chosen4]] = true;
		m_target_hash   = fingerprint_hash(f, target);
		m_cached_target = target;
		m_cache_frame_w = f.width;
		m_cache_frame_h = f.height;
		m_cache_valid   = true;
		if (m_log)
		{
			m_log->logf("choose: scored: top4=(%d,%d,%d,%d) s=(%.2f,%.2f,%.2f,%.2f)", order[0] + 1, order[1] + 1, order[2] + 1, order[chosen4] + 1, scores[order[0]], scores[order[1]], scores[order[2]], scores[order[chosen4]]);
		}
		return true;
	}

	std::uint64_t choose_fingerprint::fingerprint_hash(const core::frame& f, const common::rect& roi) const
	{
		// 8x8 difference hash: each cell sums gradient energy over a 4x4
		// sample grid, then one bit per adjacent pair records which side is
		// brighter. Pairwise ordering is stable under monotonic gamma and
		// exposure changes, so the hash survives minor lighting shifts.
		std::uint64_t hash = 0;
		for (int row = 0; row < 8; ++row)
		{
			int values[9]{};
			for (int col = 0; col < 9; ++col)
			{
				int energy = 0;
				for (int sy = 0; sy < 4; ++sy)
				{
					const int y               = roi.y + std::min(roi.h - 1, (row * 4 + sy) * roi.h / 32);
					const std::uint32_t* line = &f.bgra[static_cast<size_t>(y) * f.width];
					for (int sx = 0; sx < 4; ++sx)
					{
						const int x = roi.x + std::min(roi.w - 1, (col * 4 + sx) * roi.w / 36);
						energy += std::abs(static_cast<int>(common::gray_of(line[x])) - static_cast<int>(common::gray_of(line[std::max(roi.x, x - 1)])));
					}
				}
				values[col] = energy;
			}
			for (int col = 0; col < 8; ++col)
			{
				hash <<= 1;
				hash |= values[col] > values[col + 1] ? 1ull : 0ull;
			}
		}
		return hash;
	}

	int choose_fingerprint::hash_distance(std::uint64_t a, std::uint64_t b) const
	{
		std::uint64_t bits = a ^ b;
		int count          = 0;
		while (bits)
		{
			bits &= bits - 1;
			++count;
		}
		return count;
	}

	// ---- per-slot selected state (9.6 mark_states) ----

	void choose_fingerprint::mark_states(const core::frame& f)
	{
		// While queued keys are still playing, the game state lags behind the
		// planned selected model (SendInput has not been applied yet). Freeze
		// the selected model during playback so a replan after the queue never
		// re-flips slots that were already flipped. Once playback ends, live
		// detection takes over again, which turns the replan into a
		// verify-before-submit check.
		const bool input_in_flight = m_queue_pos < static_cast<int>(m_key_queue.size()) || m_tab_queued;
		struct ranked_state
		{
			int score = 0;
			int index = 0;
		};
		std::vector<ranked_state> selected_scores;
		selected_scores.reserve(option_count);

		int best_cursor  = -1;
		int best_score   = -1;
		int second_score = -1;
		std::vector<int> cursor_scores;
		cursor_scores.reserve(option_count);

		for (int i = 0; i < option_count && i < static_cast<int>(m_boxes.size()); ++i)
		{
			const common::rect& box = m_boxes[i];

			// Selected score: edge-weighted gray inside the inner 8% region.
			const int inset           = std::max(1, static_cast<int>(std::lround(std::min(box.w, box.h) * 0.08)));
			const int sx0             = std::max(0, box.x + inset);
			const int sy0             = std::max(0, box.y + inset);
			const int sx1             = std::min(f.width, box.right() - inset);
			const int sy1             = std::min(f.height, box.bottom() - inset);
			std::int64_t weighted     = 0;
			std::int64_t total_weight = 0;
			for (int y = sy0; y < sy1; ++y)
			{
				const std::uint32_t* row = &f.bgra[y * f.width];
				for (int x = sx0; x < sx1; ++x)
				{
					const int weight = gradient_at(f, x, y);
					weighted += static_cast<std::int64_t>(common::gray_of(row[x])) * weight;
					total_weight += weight;
				}
			}
			selected_scores.push_back({total_weight > 0 ? static_cast<int>(weighted / total_weight) : 0, i});
			if (!input_in_flight)
			{
				m_selected[i] = false;
			}

			// Cursor score: gradient over the four edge bands of the 12% padded rect.
			const common::rect cursor_rect = pad_rect(box, 0.12);
			const int len = std::max(scaled_px(10), static_cast<int>(std::lround(std::min(cursor_rect.w, cursor_rect.h) * 0.22)));
			const int band = std::max(scaled_px(3), static_cast<int>(std::lround(std::min(cursor_rect.w, cursor_rect.h) * 0.045)));
			const auto at = [&](int x, int y) {
				return gradient_at(f, cursor_rect.x + x, cursor_rect.y + y);
			};
			int score = 0;
			for (int y = 0; y < band; ++y)
			{
				for (int x = 0; x < len; ++x)
				{
					score += at(x, y) + at(cursor_rect.w - 1 - x, y);
				}
			}
			for (int y = 0; y < len; ++y)
			{
				for (int x = 0; x < band; ++x)
				{
					score += at(x, y) + at(cursor_rect.w - 1 - x, y);
				}
			}
			for (int y = 0; y < band; ++y)
			{
				for (int x = 0; x < len; ++x)
				{
					score += at(x, cursor_rect.h - 1 - y) + at(cursor_rect.w - 1 - x, cursor_rect.h - 1 - y);
				}
			}
			for (int y = 0; y < len; ++y)
			{
				for (int x = 0; x < band; ++x)
				{
					score += at(x, cursor_rect.h - 1 - y) + at(cursor_rect.w - 1 - x, cursor_rect.h - 1 - y);
				}
			}
			cursor_scores.push_back(score);
			if (score > best_score)
			{
				second_score = best_score;
				best_score   = score;
				best_cursor  = i;
			}
			else if (score > second_score)
			{
				second_score = score;
			}
		}

		// Selected ridges are brighter than unselected ones, but their absolute
		// value depends on HDR tone mapping. Split the eight relative scores
		// only when two compact groups are clearly separated; otherwise the
		// round is treated as its normal all-unselected initial state.
		std::sort(selected_scores.begin(), selected_scores.end(), [](const ranked_state& a, const ranked_state& b) {
			return a.score < b.score;
		});
		double best_separation = 0.0;
		int best_split         = -1;
		for (int split = 1; split < static_cast<int>(selected_scores.size()); ++split)
		{
			double low_mean  = 0.0;
			double high_mean = 0.0;
			for (int i = 0; i < split; ++i)
			{
				low_mean += selected_scores[i].score;
			}
			for (int i = split; i < static_cast<int>(selected_scores.size()); ++i)
			{
				high_mean += selected_scores[i].score;
			}
			low_mean /= split;
			high_mean /= selected_scores.size() - split;
			double low_var  = 0.0;
			double high_var = 0.0;
			for (int i = 0; i < split; ++i)
			{
				low_var += std::pow(selected_scores[i].score - low_mean, 2.0);
			}
			for (int i = split; i < static_cast<int>(selected_scores.size()); ++i)
			{
				high_var += std::pow(selected_scores[i].score - high_mean, 2.0);
			}
			low_var /= split;
			high_var /= selected_scores.size() - split;
			const double separation = std::pow(high_mean - low_mean, 2.0) / (low_var + high_var + 1.0);
			if (separation > best_separation)
			{
				best_separation = separation;
				best_split      = split;
			}
		}
		if (!input_in_flight && best_split > 0 && best_separation >= 9.0)
		{
			for (int i = best_split; i < static_cast<int>(selected_scores.size()); ++i)
			{
				m_selected[selected_scores[i].index] = true;
			}
		}

		// Cursor: single slot whose edge score clearly dominates the
		// second-best and the median of all eight scores. The absolute floor
		// rejects pages that no longer carry a cursor frame (the finished
		// task screen scores ~15k while a live slot scores ~150k; the
		// relative separation alone would accept the noise).
		std::sort(cursor_scores.begin(), cursor_scores.end());
		const int median_cursor = cursor_scores.empty() ? 0 : cursor_scores[cursor_scores.size() / 2];
		const bool cursor_separated = best_cursor >= 0 && best_score >= scaled_px(70000) && static_cast<std::int64_t>(best_score) * 100 >= static_cast<std::int64_t>(std::max(0, second_score)) * 108 && static_cast<std::int64_t>(best_score) * 100 >= static_cast<std::int64_t>(median_cursor) * 115;
		m_cursor_index = 0;
		m_cursor_seen  = false;
		if (cursor_separated)
		{
			m_cursor_index = best_cursor + 1;
			m_cursor_seen  = true;
			// The cursor keeps scoring while keys are playing; count only
			// consecutive frames on the same slot so a one-frame misdetect
			// can never seed a plan from a wrong slot.
			if (m_cursor_index == m_cursor_last_index)
			{
				m_cursor_stable_frames = std::min(m_cursor_stable_frames + 1, 64);
			}
			else
			{
				m_cursor_stable_frames = 1;
			}
			m_cursor_last_index = m_cursor_index;
		}
		else
		{
			m_cursor_stable_frames = 0;
		}
		// The selected model only settles once the page stopped animating; a
		// plan built during the round-transition animation would flip slots
		// from a half-rendered model. Track consecutive identical models and
		// gate planning on it (in-flight playback keeps the frozen model).
		if (!input_in_flight)
		{
			if (m_selected == m_prev_selected)
			{
				m_selected_stable_frames = std::min(m_selected_stable_frames + 1, 64);
			}
			else
			{
				m_selected_stable_frames = 1;
			}
			m_prev_selected = m_selected;
		}
		if (m_cursor_seen && m_log)
		{
			// Throttle the per-frame cursor spam: log on a slot change or on
			// power-of-two stability milestones (1, 2, 4, ... 64) only, so a
			// long idle spell produces a handful of lines instead of
			// thousands.
			const bool st_milestone = (m_cursor_stable_frames & (m_cursor_stable_frames - 1)) == 0;
			if (m_cursor_index != m_logged_cursor_index || (st_milestone && m_cursor_stable_frames != m_logged_cursor_st))
			{
				m_log->logf("choose: cursor -> slot %d (b=%d s=%d m=%d st=%d)", m_cursor_index, best_score, second_score, median_cursor, m_cursor_stable_frames);
				m_logged_cursor_index = m_cursor_index;
				m_logged_cursor_st    = st_milestone ? m_cursor_stable_frames : m_logged_cursor_st;
			}
		}
	}

	// ---- per-frame analysis ----

	void choose_fingerprint::analyze_frame(const core::frame& f)
	{
		m_success_visible   = false;
		int first_white_pct = 0;
		int first_red_pct   = 0;
		int fresh_white_pct = 0;
		if (m_error_hold)
		{
			// A game error banner is up: hold ALL automation until it clears
			// and the page settles. Submitting into the banner is the exact
			// loop the retry logic must break; never plan while it is shown.
			const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - m_error_hold_start)
			                         .count();
			if (elapsed < error_hold_wait_ms)
			{
				return;
			}
			// Banner window over: force a fresh answer read on the settled
			// page instead of trusting a hash captured through the banner.
			// The game reset the selection after the failed submit; drop the
			// stale selected/cursor model so the next plan is built from a
			// freshly detected state (observed: after an error the old
			// "already selected" model caused keys=T only - resubmitting the
			// exact answer the game just rejected).
			m_error_hold = false;
			clear_answer_cache();
			m_planned_hash          = 0;
			m_answer_stable         = 0;
			m_settle_hash           = 0;
			m_settle_frames         = 0;
			m_low_conf_frames       = 0;
			m_selected.fill(false);
			m_prev_selected.fill(false);
			m_selected_stable_frames = 0;
			m_cursor_stable_frames   = 0;
			m_cursor_last_index      = 0;
			m_cursor_seen            = false;
		}
		if (!m_visible || m_layout_gate_counter >= layout_check_interval_frames)
		{
			// Full-frame layout gate: runs on every frame until the layout is
			// first seen, then throttled to one check per interval so locked
			// pages keep a high analysis rate (the closed full-frame region
			// scan is the expensive part).
			activity_layout layout;
			if (!detect_activity(f, layout))
			{
				clear_answer_cache();
				cancel_input_queue(); // page gone: abort any in-flight keys
				m_visible = false;
				return;
			}
			m_visible             = true;
			m_layout              = layout;
			m_layout_gate_counter = 0;
		}
		else
		{
			++m_layout_gate_counter;
		}
		if (is_success_panel_visible(f, m_layout.panel, &first_white_pct, &first_red_pct))
		{
			// A suspected success panel must survive a fresh full-frame gate:
			// the cached layout may belong to the previous page, and a page
			// transition can briefly make the old panel sample white. Re-run
			// the gate; only a success measured on the current layout counts.
			activity_layout fresh;
			if (!detect_activity(f, fresh))
			{
				clear_answer_cache();
				cancel_input_queue(); // page gone: abort any in-flight keys
				m_visible        = false;
				m_success_frames = 0;
				return;
			}
			m_layout              = fresh;
			m_layout_gate_counter = 0;
			if (!is_success_panel_visible(f, m_layout.panel, &fresh_white_pct))
			{
				// Not really a success: the page settled after a transition.
				// Fall through and analyze the new round normally.
				m_success_frames = 0;
			}
			else
			{
				// The panel must hold for a couple of frames before acting:
				// a single-frame white flash (animation, transition) must
				// never be mistaken for a finished round.
				++m_success_frames;
				if (m_success_frames < success_confirm_frames)
				{
					return;
				}
				if (m_log)
				{
					m_log->logf("choose: success panel (w=%d%% r=%d%% -> %d%%)", first_white_pct, first_red_pct, fresh_white_pct);
				}
				clear_answer_cache();
				cancel_input_queue(); // the round is done; nothing may still be held
				m_submitted       = false;
				m_submit_retries  = 0;
				m_error_epochs    = 0; // round complete: fresh error budget for the next page
				m_failed_set_count = 0; // new round: rejected sets no longer apply
				m_submit_epoch_active = false; // round resolved by the game
				m_success_visible = true;
#ifndef NDEBUG
				m_dump_event = 4; // success panel
#endif
				return;
			}
		}
		else if (first_red_pct >= success_error_red_pct)
		{
			// The game's red error banner: the round did NOT complete. Abort
			// any in-flight input immediately (a held Tab must not keep
			// submitting into the banner), then hold automation until the
			// banner clears and the page settles. Bounded retries per page:
			// running out means the answer never matches - end the session
			// instead of resubmitting into the banner forever.
			cancel_input_queue();
			m_submitted      = false;
			m_success_frames = 0;
			if (!m_error_hold)
			{
				// Record the rejected answer so answer_scores never proposes
				// the same set again (observed: after an error the mod
				// resubmitted the identical top-4 via keys=T until the retry
				// budget ran out; excluding failed sets forces a real
				// alternative on each retry).
				bool dup = false;
				for (int f = 0; f < m_failed_set_count; ++f)
				{
					if (m_failed_sets[f] == m_planned_answer)
					{
						dup = true;
						break;
					}
				}
				if (!dup && m_failed_set_count < option_count)
				{
					m_failed_sets[m_failed_set_count++] = m_planned_answer;
				}
				m_error_hold       = true;
				m_error_hold_start = std::chrono::steady_clock::now();
				m_submit_epoch_active = false; // the game resolved the submit (with an error)
				if (++m_error_epochs > error_retry_max)
				{
					m_finish_requested = true;
					if (m_log)
					{
						m_log->log("choose: error banner repeated; ending session");
					}
					return;
				}
			}
			if (m_log)
			{
				m_log->logf("choose: error banner (r=%d%%)", first_red_pct);
			}
			return;
		}
		common::rect target;
		std::vector<common::rect> boxes;
		if (!detect_rois(f, m_layout, target, boxes))
		{
			clear_answer_cache();
			// Cannot find the slots: force a full-frame gate next frame so a
			// vanished page is confirmed quickly instead of waiting for the
			// throttled interval.
			m_layout_gate_counter = layout_check_interval_frames;
			return;
		}
		// The cursor highlight can shift the slot border projection by a
		// pixel or two; tolerate that so a moving cursor never cancels the
		// input queue mid-round. A real page change moves the geometry more.
		const auto rect_close = [](const common::rect& a, const common::rect& b) {
			return std::abs(a.x - b.x) <= 2 && std::abs(a.y - b.y) <= 2 && std::abs(a.w - b.w) <= 4 && std::abs(a.h - b.h) <= 4;
		};
		const bool geometry_changed =
		    !rect_close(target, m_target) || !std::equal(m_boxes.begin(), m_boxes.end(), boxes.begin(), boxes.end(), rect_close);
		if (geometry_changed)
		{
			// Geometry changed (new round/page): abort any in-flight keys and
			// replan; a queued Tab must never play onto the new page.
			cancel_input_queue();
			m_submitted      = false;
			m_answer_stable  = 0;
			m_settle_hash    = 0;
			m_settle_frames  = 0;
			m_low_conf_frames = 0;
			m_submit_retries = 0;
			m_error_epochs   = 0; // new page: fresh error-banner budget
			m_failed_set_count = 0; // new page: rejected sets no longer apply
			m_submit_epoch_active = false; // new page: old submit epoch is dead
		}
		m_target                 = target;
		m_boxes                  = boxes;
		const std::uint64_t hash = fingerprint_hash(f, target);
		// Still-frame gate: during page-entry / error-banner animations the
		// captured frame flips between states, so the hash changes every
		// frame and any scoring read yields an alternating top-4 that never
		// accumulates answer stability (observed: 30+s of (4,8,2,6)/(8,4,3,2)
		// alternation after a game error). Require consecutive identical
		// hashes before ANY read (cache or recompute) is trusted; animation
		// frames are simply skipped until the page goes still.
		if (hash == m_settle_hash && m_settle_frames > 0)
		{
			m_settle_frames = std::min(m_settle_frames + 1, settle_required_frames);
		}
		else
		{
			m_settle_hash   = hash;
			m_settle_frames = 1;
		}
		if (m_settle_frames < settle_required_frames)
		{
			cancel_input_queue();
			log_plan_gate("page settling");
			return;
		}
		// Difference hashes tolerate minor lighting/cursor movement: a small
		// hamming distance still means the same fingerprint, so the answer
		// cache survives frames instead of recomputing NCC every frame. The
		// target rect is matched with the same sub-pixel tolerance as the
		// layout check; a 1px UI jitter must not invalidate the cache, which
		// would make the top-4 answer reshuffle on every frame.
		const bool cache_hit = m_cache_valid && hash_distance(hash, m_target_hash) <= 6 && rect_close(m_cached_target, target) && m_cache_frame_w == f.width && m_cache_frame_h == f.height;
		if (!cache_hit)
		{
			const std::array<bool, option_count> prev_answer = m_correct;
			if (!answer_scores(f, target, boxes))
			{
				// Unreliable scores: abort any in-flight plan and wait for
				// a stable read before acting again.
				//
				// Do NOT reset m_answer_stable here. A rejected frame means
				// "this frame's read is unreliable", not "the answer changed";
				// answer_scores leaves m_correct untouched on rejection, and
				// geometry/page changes already reset the counter above. The
				// third-round deathlock was exactly this: the game's cursor
				// highlight swung one slot's score across the confidence gate
				// every other frame (pass 0.49 / reject 0.43 alternating), so
				// the counter kept snapping back to 0 and the session never
				// committed the stable top-4 that passed frames repeatedly
				// agreed on. Treat a rejected frame as neutral: the counter
				// only restarts when the answer itself changes (below).
				cancel_input_queue();
				return;
			}
			if (prev_answer != m_correct)
			{
				// The answer moved (round transition or a still-settling
				// screen): the queue in flight was planned against the old
				// answer, so drop it and let the answer settle for a few
				// frames before planning again.
				cancel_input_queue();
				m_answer_stable = 0;
			}
			else
			{
				m_answer_stable = std::min(m_answer_stable + 1, answer_stable_frames);
			}
		}
		else
		{
			m_answer_stable = std::min(m_answer_stable + 1, answer_stable_frames);
		}
		mark_states(f);
		plan_and_run_automation();
	}

	// ---- 9.6 automation ----

	void choose_fingerprint::log_plan_gate(const char* reason)
	{
		if (!m_log)
		{
			return;
		}
		const auto now = std::chrono::steady_clock::now();
		if (now - m_last_gate_log_at < std::chrono::seconds(2))
		{
			return;
		}
		m_last_gate_log_at = now;
		m_log->logf("choose: plan wait: %s (ans=%d sel=%d cur=%d)", reason, m_answer_stable, m_selected_stable_frames, m_cursor_stable_frames);
	}

	void choose_fingerprint::plan_and_run_automation()
	{
		if (!m_input)
		{
			return;
		}
		// Never act on an answer that is still settling: a flipped unstable
		// top-4 would flip the wrong slots. Plan only once the answer has
		// repeated for answer_stable_frames consecutive frames.
		if (m_answer_stable < answer_stable_frames)
		{
			log_plan_gate("answer settling");
			return;
		}
		// A queue is still playing: keep analyzing while it runs so a success
		// panel that appears mid-submit is never missed (async key queue).
		if (m_queue_pos < m_key_queue.size() || m_tab_queued)
		{
			log_plan_gate("queue playing");
			return;
		}
		if (!m_visible)
		{
			// Reset: release a possibly held Tab.
			cancel_input_queue();
			m_submitted = false;
			return;
		}
		if (m_submitted)
		{
			if (m_planned_hash != m_target_hash)
			{
				// The target changed (next round): clear and replan.
				m_submitted      = false;
				m_planned_hash   = 0;
				m_submit_retries = 0;
			}
			else
			{
				// The game reset the selection after a failed submit (or the
				// player moved the cursor): the old plan no longer applies,
				// abandon it and replan from the live state next frame.
				if (m_selected != m_planned_selected)
				{
					m_submitted = false;
					return;
				}
				// A submit that never resolves (task-finished page, the game
				// stopped reacting) must not retry forever: end the session.
				// Measured from the epoch start (first submit), not from the
				// latest resubmit - otherwise a retry loop refreshes the clock
				// and the timeout never fires.
				const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(m_submit_epoch_active
				                                                                             ? std::chrono::steady_clock::now() - m_submit_epoch_start
				                                                                             : std::chrono::steady_clock::now() - m_last_submit_at)
				                         .count();
				if (elapsed >= submit_total_timeout_ms)
				{
					m_finish_requested = true;
					if (m_log)
					{
						m_log->log("choose: submit never resolved; ending session");
					}
					return;
				}
				// The page is still on this round: the submit did not land yet.
				// Retry after a throttle so we do not re-hold Tab every frame.
				if (elapsed < retry_submit_ms)
				{
					log_plan_gate("submit throttle");
					return;
				}
				// Several identical resubmits without a page change mean the
				// planned answer never matches the game: force an answer
				// recompute instead of replaying the same doomed plan.
				if (++m_submit_retries > submit_retry_max)
				{
					m_submit_retries = 0;
					clear_answer_cache();
					m_planned_hash = 0;
					m_submitted    = false;
					return;
				}
				m_submitted = false;
			}
		}
		// Trust the cursor only after it has held on one slot for a couple of
		// frames, and the selected model only once the page stopped animating
		// (round-transition frames would seed the plan from a stale model):
		// a single frame of edge noise otherwise seeds the whole move plan.
		if (!m_cursor_seen || m_cursor_stable_frames < cursor_stable_frames || m_selected_stable_frames < selected_stable_frames
		    || m_boxes.size() != static_cast<size_t>(option_count))
		{
			log_plan_gate("cursor/selected settling");
			return;
		}
		// Build the async key queue: move to each slot whose state differs
		// from the answer, flip it, then hold Tab to submit. Nothing here
		// blocks; tick_input_queue() plays one step per session frame.
		std::vector<queue_step> keys;
		const std::array<bool, option_count> selected_before = m_selected;
		m_planned_selected                                   = selected_before;
		// m_planned_answer is pinned at tab_down (actual submit), not here:
		// a replan between submit and the game's error banner must not lose
		// what was actually submitted.
		int cursor                                           = m_cursor_index;
		for (int i = 1; i <= option_count; ++i)
		{
			const bool want = m_correct[i - 1];
			const bool cur  = m_selected[i - 1];
			if (cur != want)
			{
				append_cursor_moves(cursor, i, keys);
				queue_step enter;
				enter.scan = VK_RETURN;
				keys.push_back(enter);
				m_selected[i - 1] = want; // local model of the new state
				cursor            = i;
			}
		}
		queue_step tab;
		tab.tab_down = true;
		keys.push_back(tab);
		m_key_queue    = std::move(keys);
		m_queue_pos    = 0;
		m_step_start   = std::chrono::steady_clock::now();
		m_planned_hash = m_target_hash;
		if (m_log)
		{
			// Diagnostic summary: the desired answer bits, the detected
			// selected model before planning, the cursor anchor and the
			// queued key sequence (R/L/U/D = move, E = enter, T = tab).
			char ans[option_count + 1] = {};
			char sel[option_count + 1] = {};
			std::string keysdesc;
			keysdesc.reserve(m_key_queue.size());
			for (int i = 0; i < option_count; ++i)
			{
				ans[i] = m_correct[i] ? '1' : '0';
				sel[i] = selected_before[i] ? '1' : '0';
			}
			for (const queue_step& k : m_key_queue)
			{
				if (k.tab_down)
				{
					keysdesc += 'T';
				}
				else if (k.scan == VK_RETURN)
				{
					keysdesc += 'E';
				}
				else
				{
					keysdesc += k.scan == VK_RIGHT ? 'R' : k.scan == VK_LEFT ? 'L' : k.scan == VK_UP ? 'U' : 'D';
				}
			}
			m_log->logf("choose: plan ans=%s sel=%s cur=%d st=%d keys=%s",
			    ans,
			    sel,
			    m_cursor_index,
			    m_cursor_stable_frames,
			    keysdesc.c_str());
		}
#ifndef NDEBUG
		m_dump_event = 1; // plan issued
#endif
	}

	void choose_fingerprint::tick_input_queue()
	{
		if (!m_input)
		{
			return;
		}
		const auto now = std::chrono::steady_clock::now();
		if (m_tab_queued)
		{
			// Tab is being held; release after submit_hold_ms, then mark
			// the round submitted. The loop keeps analyzing meanwhile.
			const auto held = std::chrono::duration_cast<std::chrono::milliseconds>(now - m_step_start).count();
			if (held >= submit_hold_ms)
			{
				if (m_log)
				{
					m_log->logf("choose: tab up (held=%lldms)", static_cast<long long>(held));
				}
				m_input->scan_up(scan_tab, false);
				m_tab_held       = false;
				m_tab_queued     = false;
				m_submitted      = true;
				m_planned_hash   = m_target_hash;
				m_last_submit_at = now;
				// Start a submit epoch on the first submit of this round;
				// resubmits keep the original epoch start so a game that
				// never resolves the round (freeze, page gone) is bounded
				// by submit_total_timeout_ms instead of retrying forever.
				if (!m_submit_epoch_active)
				{
					m_submit_epoch_active = true;
					m_submit_epoch_start  = now;
				}
#ifndef NDEBUG
				m_dump_event = 3; // tab up
#endif
				set_behavior("NL"); // next level
			}
			return;
		}
		if (m_queue_pos >= m_key_queue.size())
		{
			return;
		}
		// The queue was planned for m_planned_hash; if the target moved
		// since (new round or a still-settling page), every queued key is
		// stale and must never play onto the current screen. This guards
		// against a Tab that would otherwise land after the answer changed.
		if (m_planned_hash != m_target_hash)
		{
			cancel_input_queue();
			return;
		}
		const queue_step& step = m_key_queue[m_queue_pos];
		if (step.tab_down)
		{
			set_behavior("SB"); // submitting
			if (m_log)
			{
				m_log->log("choose: tab down");
			}
			// Pin the submitted answer here: the game's error banner arrives
			// ~2.4s later, by which time a replan may have overwritten
			// m_planned_answer with a not-yet-submitted set.
			m_planned_answer = m_correct;
#ifndef NDEBUG
			m_dump_event = 2; // tab down
#endif
			m_input->scan_down(scan_tab, false);
			m_tab_held   = true;
			m_tab_queued = true;
			m_step_start = now;
			++m_queue_pos;
			return;
		}
		// Ordinary tap: down, hold, up, gap (blocking per key is fine: at most
		// ~50ms and the queue is short; the long Tab hold never blocks).
		m_input->tap_key(step.scan, tap_hold_ms, tap_gap_ms);
		++m_queue_pos;
	}

	void choose_fingerprint::cancel_input_queue()
	{
		if (m_input && m_tab_held)
		{
			m_input->scan_up(scan_tab, false);
		}
		m_tab_held   = false;
		m_tab_queued = false;
		m_key_queue.clear();
		m_queue_pos = 0;
	}

	void choose_fingerprint::append_cursor_moves(int& cursor, int target, std::vector<queue_step>& keys)
	{
		int row              = (cursor - 1) / 2;
		int col              = (cursor - 1) % 2;
		const int target_row = (target - 1) / 2;
		const int target_col = (target - 1) % 2;
		// Horizontal first, then vertical.
		while (col != target_col)
		{
			queue_step k;
			k.scan     = col < target_col ? VK_RIGHT : VK_LEFT;
			k.extended = true;
			keys.push_back(k);
			col += col < target_col ? 1 : -1;
		}
		while (row != target_row)
		{
			queue_step k;
			k.scan     = row < target_row ? VK_DOWN : VK_UP;
			k.extended = true;
			keys.push_back(k);
			row += row < target_row ? 1 : -1;
		}
		cursor = target;
	}

	// ---- debug frame dump ----

#ifndef NDEBUG

	namespace
	{
		// Write one captured frame as a 32-bit top-down BMP next to the exe.
		// The caller draws overlay-primitive markers into the pixel copy.
		void dump_frame_bmp(const core::frame& f, const std::vector<std::uint32_t>& px, int seq)
		{
			if (f.width <= 0 || f.height <= 0 || px.empty())
			{
				return;
			}

			const std::uint32_t row_bytes = static_cast<std::uint32_t>(f.width) * 4u;
			const std::uint32_t data_size = row_bytes * static_cast<std::uint32_t>(f.height);
			const std::uint32_t file_size = 14u + 40u + data_size;
			std::vector<std::uint8_t> bmp(file_size, 0);
			bmp[0]                   = 'B';
			bmp[1]                   = 'M';
			bmp[2]                   = static_cast<std::uint8_t>(file_size & 0xff);
			bmp[3]                   = static_cast<std::uint8_t>((file_size >> 8) & 0xff);
			bmp[4]                   = static_cast<std::uint8_t>((file_size >> 16) & 0xff);
			bmp[5]                   = static_cast<std::uint8_t>((file_size >> 24) & 0xff);
			bmp[10]                  = 14u + 40u;
			bmp[14]                  = 40u;
			bmp[18]                  = static_cast<std::uint8_t>(f.width & 0xff);
			bmp[19]                  = static_cast<std::uint8_t>((f.width >> 8) & 0xff);
			bmp[20]                  = static_cast<std::uint8_t>((f.width >> 16) & 0xff);
			bmp[21]                  = static_cast<std::uint8_t>((f.width >> 24) & 0xff);
			const std::int32_t neg_h = -static_cast<std::int32_t>(f.height);
			bmp[22]                  = static_cast<std::uint8_t>(neg_h & 0xff);
			bmp[23]                  = static_cast<std::uint8_t>((neg_h >> 8) & 0xff);
			bmp[24]                  = static_cast<std::uint8_t>((neg_h >> 16) & 0xff);
			bmp[25]                  = static_cast<std::uint8_t>((neg_h >> 24) & 0xff);
			bmp[26]                  = 1u;
			bmp[28]                  = 32u;
			std::memcpy(bmp.data() + 54u, px.data(), data_size);

			wchar_t exe_path[MAX_PATH] = {};
			GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
			std::wstring dir(exe_path);
			const auto slash = dir.find_last_of(L"\\/");
			if (slash != std::wstring::npos)
			{
				dir.resize(slash + 1);
			}
			wchar_t path[MAX_PATH] = {};
			wsprintfW(path, L"%schoose_dbg_%02d.bmp", dir.c_str(), seq);
			HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
			if (h == INVALID_HANDLE_VALUE)
			{
				return;
			}
			DWORD written = 0;
			WriteFile(h, bmp.data(), file_size, &written, nullptr);
			CloseHandle(h);
		}
	}

	// Trigger dumps: first 10 frames of the session (startup trajectory),
	// then every significant automation event so the failing moment is
	// captured on disk for offline pixel comparison.
	void choose_fingerprint::maybe_dump_frame(const core::frame& f)
	{
		if (f.width <= 0 || f.height <= 0 || f.bgra.empty())
		{
			return;
		}
		const auto now = std::chrono::steady_clock::now();
		if (m_dump_seq < 10)
		{
			if (m_dump_seq > 0 && now - m_last_dump_at < std::chrono::milliseconds(500))
			{
				return;
			}
			m_last_dump_at = now;
			dump_frame_bmp(f, f.bgra, m_dump_seq);
			++m_dump_seq;
			return;
		}
		if (m_dump_event != 0 && now - m_last_dump_at >= std::chrono::milliseconds(80))
		{
			m_last_dump_at = now;
			// Overlay markers: correct slots blue, cursor yellow, target
			// green, wrong-but-selected slots purple, candidates grey,
			// match windows red.
			std::vector<std::uint32_t> px = f.bgra;
			const auto put_px             = [&](int x, int y, std::uint32_t c) {
                if (x >= 0 && y >= 0 && x < f.width && y < f.height)
                {
                    px[static_cast<std::size_t>(y) * f.width + static_cast<std::size_t>(x)] = c;
                }
			};
			const auto draw_rect_marker = [&](const common::rect& r, std::uint32_t c, int thick) {
				if (r.w <= 0 || r.h <= 0)
				{
					return;
				}
				for (int t = 0; t < thick; ++t)
				{
					for (int x = r.x; x < r.right(); ++x)
					{
						put_px(x, r.y + t, c);
						put_px(x, r.bottom() - 1 - t, c);
					}
					for (int y = r.y; y < r.bottom(); ++y)
					{
						put_px(r.x + t, y, c);
						put_px(r.right() - 1 - t, y, c);
					}
				}
			};
			for (int i = 0; i < option_count && i < static_cast<int>(m_boxes.size()); ++i)
			{
				const std::uint32_t color = m_correct[i] ? 0xFF0055FFu : m_selected[i] ? 0xFF8800BBu : 0xFF666666u;
				draw_rect_marker(m_boxes[i], color, 2);
			}
			if (m_cursor_index >= 1 && m_cursor_index <= option_count)
			{
				draw_rect_marker(m_boxes[m_cursor_index - 1], 0xFFFFFF00u, 3);
			}
			draw_rect_marker(m_target, 0xFF00FF00u, 2);
			for (int i = 0; i < option_count; ++i)
			{
				if (m_match_boxes[i].w > 0 && m_match_boxes[i].h > 0)
				{
					draw_rect_marker(m_match_boxes[i], 0xFFFF6600u, 1);
				}
			}
			dump_frame_bmp(f, px, m_dump_seq);
			++m_dump_seq;
			m_dump_event = 0;
		}
	}

#endif // NDEBUG

	// ---- overlay ----

	void choose_fingerprint::publish_overlay(const core::frame& f)
	{
		if (!m_overlay || !m_preferences || !m_preferences->overlay_enabled())
		{
			return;
		}
		std::vector<core::overlay_primitive> primitives;
		const double sx     = f.to_screen_x > 0.0 ? f.to_screen_x : 1.0;
		const double sy     = f.to_screen_y > 0.0 ? f.to_screen_y : 1.0;
		const auto add_rect = [&](const common::rect& r, std::uint32_t color, float thickness) {
			core::overlay_primitive p;
			p.kind_     = core::overlay_primitive::kind::rect;
			p.x1        = static_cast<float>(r.x * sx);
			p.y1        = static_cast<float>(r.y * sy);
			p.x2        = static_cast<float>(r.right() * sx);
			p.y2        = static_cast<float>(r.bottom() * sy);
			p.color     = color;
			p.thickness = thickness;
			primitives.push_back(p);
		};
		// No enclosing panel box: only the answer slots, the cursor and the
		// target region are drawn.
		for (int i = 0; i < option_count && i < static_cast<int>(m_boxes.size()); ++i)
		{
			if (m_correct[i])
			{
				add_rect(m_boxes[i], IM_COL32(40, 170, 255, 255), 2.0f);
			}
		}
		for (int i = 0; i < option_count; ++i)
		{
			// Each answer slot's matched patch inside the full target
			// fingerprint: a slot is a fragment, so only its own match
			// window is marked, never the whole fingerprint.
			if (m_correct[i] && m_match_boxes[i].w > 0 && m_match_boxes[i].h > 0)
			{
				add_rect(m_match_boxes[i], IM_COL32(40, 170, 255, 255), 1.5f);
			}
		}
		if (m_cursor_index >= 1 && m_cursor_index <= option_count)
		{
			add_rect(m_boxes[m_cursor_index - 1], IM_COL32(255, 240, 40, 255), 3.0f);
		}
		m_overlay->publish(std::move(primitives));
	}

	void choose_fingerprint::set_behavior(const char* code)
	{
		if (m_sink)
		{
			m_sink->set_behavior(code);
		}
	}

	// ---- session ----

	core::detection_result choose_fingerprint::detect_active()
	{
		if (!m_capture)
		{
			return core::detection_result::not_detected;
		}
		// Reuse the frame cached by the detection poll (spec 12.4); do not
		// run another screen capture here.
		const core::frame* f = m_capture->latest_full_frame();
		if (!f)
		{
			return core::detection_result::not_detected;
		}
		activity_layout layout;
		return detect_activity(*f, layout) ? core::detection_result::detected : core::detection_result::not_detected;
	}

	core::session_result choose_fingerprint::run_session()
	{
		reset_for_session();
		if (m_log)
		{
			m_log->log("choose: session start");
		}
		while (!m_runtime->stop_requested() && !m_finish_requested)
		{
			++m_frame_count;
			const int budget = m_completed_any_level ? lost_exit_after_round_frames : lost_exit_frames;
			if (!m_visible && !m_success_visible)
			{
				// The page is gone. Count the miss on every fast frame so the
				// exit decision is prompt, but run the expensive capture+scan
				// only once per locating_scan_interval frames (a full-frame
				// scan costs ~250ms). Once a round was completed the
				// round-transition window (success -> next round) is ~0.7s
				// worst case, so the scan cadence keeps rediscovery latency
				// well below the miss budget; a cold session keeps scanning
				// every frame so the first page is still found quickly.
				++m_lost_frames;
				set_behavior("LC"); // locating
				if (m_log && m_lost_frames == 5)
				{
					m_log->log("choose: page lost");
				}
				if (m_lost_frames >= budget)
				{
					break;
				}
				if (m_completed_any_level && (m_frame_count % locating_scan_interval) != 0)
				{
					Sleep(frame_delay_ms * 3);
					continue;
				}
			}
			core::frame f;
			if (!m_capture || !m_capture->capture_frame(f))
			{
				++m_lost_frames;
				if (m_lost_frames >= lost_exit_frames)
				{
					break;
				}
				Sleep(frame_delay_ms);
				continue;
			}
			m_scale = analysis_scale(f);
			analyze_frame(f);
#ifndef NDEBUG
			maybe_dump_frame(f);
#endif
			if (m_success_visible)
			{
				m_completed_any_level = true;
				set_behavior("DN"); // done
				Sleep(120);
			}
			else if (m_visible)
			{
				m_lost_frames = 0;
				set_behavior(m_submitted ? "NL" : "IN"); // next round / auto in
				tick_input_queue();                      // play queued keys while analyzing
			}
			// else: the page was just lost this frame; the miss is counted
			// at the loop head on the next iteration.
			publish_overlay(f);
			Sleep(frame_delay_ms);
		}
		hide_overlay();
		cancel_input_queue();
		set_behavior("ID");
		if (m_log)
		{
			m_log->logf("choose: session end (stop=%d finish=%d frame=%d)", m_runtime->stop_requested(), m_finish_requested ? 1 : 0, m_frame_count);
		}
		return m_runtime->stop_requested() ? core::session_result::stopped : core::session_result::completed;
	}

	void choose_fingerprint::hide_overlay()
	{
		if (m_tab_held && m_input)
		{
			m_input->scan_up(scan_tab, false);
			m_tab_held = false;
		}
		if (m_overlay)
		{
			m_overlay->clear();
		}
	}

	void choose_fingerprint::reset_for_session()
	{
		m_frame_count         = 0;
		m_lost_frames         = 0;
		m_visible             = false;
		m_success_visible     = false;
		m_scale               = 1.0;
		m_layout              = {};
		m_layout_gate_counter = 0;
		m_target              = {};
		m_match_boxes         = {};
		m_boxes.clear();
		m_correct.fill(false);
		m_selected.fill(false);
		m_cursor_index         = 0;
		m_cursor_seen          = false;
		m_cursor_last_index    = 0;
		m_cursor_stable_frames = 0;
		m_success_frames       = 0;
		m_submit_retries       = 0;
		m_error_hold           = false;
		m_error_epochs         = 0;
		m_failed_set_count     = 0;
		m_settle_hash          = 0;
		m_settle_frames        = 0;
		m_low_conf_frames      = 0;
		m_prev_selected.fill(false);
		m_selected_stable_frames = 0;
		m_finish_requested       = false;
		m_logged_cursor_index    = -1;
		m_logged_cursor_st       = -1;
		m_last_score_log_at      = {};
		clear_answer_cache();
		m_submitted    = false;
		m_planned_hash = 0;
		m_planned_selected.fill(false);
		m_tab_held         = false;
		m_last_submit_at   = {};
		m_submit_epoch_active = false;
		m_submit_epoch_start  = {};
		m_last_gate_log_at = {};
		cancel_input_queue();
		m_completed_any_level = false;
#ifndef NDEBUG
		m_dump_seq     = 0;
		m_dump_event   = 0;
		m_last_dump_at = {};
#endif
	}

	void choose_fingerprint::clear_answer_cache()
	{
		m_target_hash   = 0;
		m_cached_target = {};
		m_cache_frame_w = 0;
		m_cache_frame_h = 0;
		m_cache_valid   = false;
		m_answer_stable = 0; // the answer is gone; the stability gate restarts
	}
} // namespace cbr::activities
