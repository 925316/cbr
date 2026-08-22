#include "activities/choose_fingerprint.hpp"

#include "activities/common/color.hpp"
#include "activities/common/input_simulator.hpp"
#include "core/dispatcher.hpp"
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
#include <future>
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
		constexpr int threshold_lo            = 25;
		constexpr int threshold_hi            = 180;
		constexpr int bright_g                = 185;
		constexpr int min_region_area         = 1659;
		constexpr double closing_kernel_ratio = 0.0028;
		constexpr int downsample_divisor      = 4;
		constexpr int sample_stride           = 2;
		constexpr int integral_step           = 2;
		// The slot's bright border frame would dominate NCC if binarized; inset
		// the ROI so the mask captures only the fingerprint.
		constexpr double slot_inset_fraction = 0.08;
		constexpr double min_top1_score      = 1.0;

		struct region
		{
			common::rect rect{};
			int pixels = 0;
		};

		// |dx| + |dy| of BT.601 gray; absolute brightness is unreliable under HDR tone mapping.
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
			std::vector<std::pair<int, int>> candidates;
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

	bool choose_fingerprint::detect_activity(const core::frame& f, activity_layout& out)
	{
		const int fw = f.width;
		const int fh = f.height;
		if (fw <= 0 || fh <= 0)
		{
			return false;
		}
		m_scale = analysis_scale(f);

		std::vector<std::uint8_t> bright(static_cast<size_t>(fw) * fh, 0);
		for (int i = 0; i < fw * fh; ++i)
		{
			bright[i] = common::is_white(f.bgra[i], 176, 54) ? 1 : 0;
		}

		bridge_horizontal_gaps(bright, fw, fh, scaled_px(18.0));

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

		const std::vector<region> regions = connected_regions(closed, fw, fh, scaled_area(min_region_area));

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

		out.title_bar  = best_target.rect;
		out.components = best_components.rect;
		out.signals    = best_signals.rect;
		out.panel      = best_panel;
		return true;
	}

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

		const int min_side   = std::max(scaled_px(45), static_cast<int>(std::lround(cb.w * 0.16)));
		const int max_side   = std::max(min_side + 1, static_cast<int>(std::lround(cb.w * 0.36)));
		const auto col_pairs = select_grid_border_pairs(v_peaks, 2, min_side, max_side, cb.w * 0.255, cb.w * 0.05);
		if (col_pairs.size() != 2)
		{
			return false;
		}

		const double avg_w = ((col_pairs[0].second - col_pairs[0].first) + (col_pairs[1].second - col_pairs[1].first)) / 2.0;
		const auto row_pairs = select_grid_border_pairs(h_peaks, 4, static_cast<int>(std::lround(avg_w * 0.72)), static_cast<int>(std::lround(avg_w * 1.35)), avg_w, avg_w * 0.20);
		if (row_pairs.size() != 4)
		{
			return false;
		}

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

	// The success panel is a white banner; the error banner at the same spot is red, so a red-dominant probe is rejected.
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
				if (common::is_white(row[x], 176, 54))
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
		if (total > 0 && red * 100 >= total * 20)
		{
			return false;
		}
		return total > 0 && white * 100 >= total * 25 && white * 100 > red * 100 * 4;
	}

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
				// A saturated yellow pixel is the cursor highlight, never fingerprint
				// content (ridges are neutral gray/white); exclude it unconditionally.
				const std::uint8_t r = common::r_of(px);
				const std::uint8_t g = common::g_of(px);
				const std::uint8_t b = common::b_of(px);
				// Saturated red is the game's error banner; such pixels must never
				// enter the fingerprint mask.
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

	choose_fingerprint::gray_patch choose_fingerprint::grayscale_roi(const core::frame& f, const common::rect& r) const
	{
		gray_patch out;
		const int left   = std::max(0, r.x);
		const int top    = std::max(0, r.y);
		const int right  = std::min(f.width, r.right());
		const int bottom = std::min(f.height, r.bottom());
		if (left >= right || top >= bottom)
		{
			return out;
		}
		out.w = right - left;
		out.h = bottom - top;
		out.data.resize(static_cast<size_t>(out.w) * out.h);
		for (int y = top; y < bottom; ++y)
		{
			const std::uint32_t* row = &f.bgra[y * f.width + left];
			std::uint8_t* dst        = &out.data[static_cast<size_t>(y - top) * out.w];
			for (int x = 0; x < out.w; ++x)
			{
				dst[x] = static_cast<std::uint8_t>(common::gray_of(row[x]));
			}
		}
		return out;
	}

	choose_fingerprint::gray_patch choose_fingerprint::downsample_gray_mean(const gray_patch& src, int divisor) const
	{
		gray_patch out;
		if (src.w <= 0 || src.h <= 0 || divisor <= 1)
		{
			return src;
		}
		out.w = std::max(1, src.w / divisor);
		out.h = std::max(1, src.h / divisor);
		out.data.resize(static_cast<size_t>(out.w) * out.h);
		for (int y = 0; y < out.h; ++y)
		{
			const int sy0     = y * src.h / out.h;
			const int sy1     = (y + 1) * src.h / out.h;
			std::uint8_t* dst = &out.data[static_cast<size_t>(y) * out.w];
			for (int x = 0; x < out.w; ++x)
			{
				const int sx0 = x * src.w / out.w;
				const int sx1 = (x + 1) * src.w / out.w;
				int sum = 0, count = 0;
				for (int sy = sy0; sy < sy1; ++sy)
				{
					const std::uint8_t* row = &src.data[static_cast<size_t>(sy) * src.w];
					for (int sx = sx0; sx < sx1; ++sx)
					{
						sum += row[sx];
						++count;
					}
				}
				dst[x] = static_cast<std::uint8_t>(sum / std::max(1, count));
			}
		}
		return out;
	}

	choose_fingerprint::gray_patch choose_fingerprint::resize_gray_nearest(const gray_patch& src, int w, int h) const
	{
		gray_patch out;
		out.w = std::max(1, w);
		out.h = std::max(1, h);
		out.data.resize(static_cast<size_t>(out.w) * out.h);
		if (src.w <= 0 || src.h <= 0)
		{
			return out;
		}
		for (int y = 0; y < out.h; ++y)
		{
			const int sy             = std::min(src.h - 1, y * src.h / out.h);
			const std::uint8_t* srow = &src.data[static_cast<size_t>(sy) * src.w];
			std::uint8_t* drow       = &out.data[static_cast<size_t>(y) * out.w];
			for (int x = 0; x < out.w; ++x)
			{
				drow[x] = srow[std::min(src.w - 1, x * src.w / out.w)];
			}
		}
		return out;
	}

	choose_fingerprint::gradient_set choose_fingerprint::compute_gradients(const gray_patch& src) const
	{
		// Mirrors the prototype's make_features on the (already downsampled) patch:
		// gray, central-difference gx/gy, mag, and the orientation field oc2/os2
		// (2x2 block average of cos(2θ)/sin(2θ) resized back to full size so every
		// feature map has the same dimensions and can be fused).
		gradient_set out;
		const int w = src.w;
		const int h = src.h;
		auto alloc  = [&](int cw, int ch) {
            feature_map m;
            m.w = cw;
            m.h = ch;
            m.data.assign(static_cast<size_t>(cw) * ch, 0.0f);
            return m;
		};
		out.gray = alloc(w, h);
		out.gx   = alloc(w, h);
		out.gy   = alloc(w, h);
		out.mag  = alloc(w, h);
		out.oc2  = alloc(w, h);
		out.os2  = alloc(w, h);
		std::vector<float> ang(static_cast<size_t>(w) * h, 0.0f);
		for (int y = 0; y < h; ++y)
		{
			const std::uint8_t* row_m = &src.data[static_cast<size_t>(y) * w];
			const std::uint8_t* row_u = &src.data[static_cast<size_t>(std::max(0, y - 1)) * w];
			const std::uint8_t* row_d = &src.data[static_cast<size_t>(std::min(h - 1, y + 1)) * w];
			float* gray_row           = &out.gray.data[static_cast<size_t>(y) * w];
			float* gx_row             = &out.gx.data[static_cast<size_t>(y) * w];
			float* gy_row             = &out.gy.data[static_cast<size_t>(y) * w];
			float* mg_row             = &out.mag.data[static_cast<size_t>(y) * w];
			float* ang_row            = &ang[static_cast<size_t>(y) * w];
			for (int x = 0; x < w; ++x)
			{
				gray_row[x]     = static_cast<float>(row_m[x]);
				const int xm    = std::max(0, x - 1);
				const int xp    = std::min(w - 1, x + 1);
				const float gxv = (static_cast<float>(row_m[xp]) - static_cast<float>(row_m[xm])) * 0.5f;
				const float gyv = (static_cast<float>(row_d[x]) - static_cast<float>(row_u[x])) * 0.5f;
				gx_row[x]       = gxv;
				gy_row[x]       = gyv;
				const float m   = std::sqrt(gxv * gxv + gyv * gyv);
				mg_row[x]       = m;
				ang_row[x]      = std::atan2(gyv, gxv);
			}
		}
		// 2x2 block average of cos(2θ)/sin(2θ), then nearest-neighbor upscale back
		// to (w, h), exactly like the prototype's blockavg + resize_nearest.
		const int bw = std::max(1, w / 2);
		const int bh = std::max(1, h / 2);
		std::vector<float> c2b(static_cast<size_t>(bw) * bh, 0.0f);
		std::vector<float> s2b(static_cast<size_t>(bw) * bh, 0.0f);
		for (int by = 0; by < bh; ++by)
		{
			const int y0 = std::min(h, by * h / bh);
			const int y1 = std::min(h, (by + 1) * h / bh);
			for (int bx = 0; bx < bw; ++bx)
			{
				const int x0 = std::min(w, bx * w / bw);
				const int x1 = std::min(w, (bx + 1) * w / bw);
				float cs = 0.0f, ss = 0.0f;
				int cnt = 0;
				for (int y = y0; y < y1; ++y)
				{
					const float* arow = &ang[static_cast<size_t>(y) * w];
					for (int x = x0; x < x1; ++x)
					{
						cs += std::cos(2.0f * arow[x]);
						ss += std::sin(2.0f * arow[x]);
						++cnt;
					}
				}
				c2b[static_cast<size_t>(by) * bw + bx] = cs / std::max(1, cnt);
				s2b[static_cast<size_t>(by) * bw + bx] = ss / std::max(1, cnt);
			}
		}
		for (int y = 0; y < h; ++y)
		{
			const int sy       = std::min(bh - 1, y * bh / h);
			const float* c2row = &c2b[static_cast<size_t>(sy) * bw];
			const float* s2row = &s2b[static_cast<size_t>(sy) * bw];
			float* oc2_row     = &out.oc2.data[static_cast<size_t>(y) * w];
			float* os2_row     = &out.os2.data[static_cast<size_t>(y) * w];
			for (int x = 0; x < w; ++x)
			{
				const int sx = std::min(bw - 1, x * bw / w);
				oc2_row[x]   = c2row[sx];
				os2_row[x]   = s2row[sx];
			}
		}
		return out;
	}

	choose_fingerprint::zncc_match choose_fingerprint::feature_zncc_best(const gradient_set& target, const gradient_set& tmpl, const double* weights, int feature_count) const
	{
		// Mirrors the prototype's ncc_map + peak_quality: fuse per-feature ZNCC
		// over every sliding window, then collect the top peaks (8px-radius
		// uniqueness like the prototype's PEAK_RADIUS=5 on the down4 grid),
		// returning top1/top2/top5/top10 statistics for the quality formula.
		zncc_match best{};
		if (feature_count <= 0 || tmpl.gx.w <= 0 || tmpl.gx.w >= target.gx.w || tmpl.gx.h >= target.gx.h)
		{
			return best;
		}
		const feature_map* tmaps[6] = {&target.gray, &target.gx, &target.gy, &target.mag, &target.oc2, &target.os2};
		const feature_map* cmaps[6] = {&tmpl.gray, &tmpl.gx, &tmpl.gy, &tmpl.mag, &tmpl.oc2, &tmpl.os2};
		const int nf                = std::min(feature_count, 6);
		const int cw                = tmpl.gx.w;
		const int ch                = tmpl.gx.h;
		const int n                 = cw * ch;
		const int tw                = target.gx.w;
		const int th                = target.gx.h;
		// Template statistics per feature.
		double csum[6]{}, csum2[6]{};
		for (int k = 0; k < nf; ++k)
		{
			const float* cdata = cmaps[k]->data.data();
			double s = 0.0, s2 = 0.0;
			for (int i = 0; i < n; ++i)
			{
				const double v = cdata[i];
				s += v;
				s2 += v * v;
			}
			csum[k]  = s;
			csum2[k] = s2;
		}
		// Integral images of target feature maps.
		std::vector<double> ii[6];
		std::vector<double> ii2[6];
		for (int k = 0; k < nf; ++k)
		{
			ii[k].assign(static_cast<size_t>(tw + 1) * (th + 1), 0.0);
			ii2[k].assign(static_cast<size_t>(tw + 1) * (th + 1), 0.0);
			const float* tdata = tmaps[k]->data.data();
			for (int y = 0; y < th; ++y)
			{
				double run = 0.0, run2 = 0.0;
				const double* ip  = &ii[k][static_cast<size_t>(y) * (tw + 1)];
				double* ic        = &ii[k][static_cast<size_t>(y + 1) * (tw + 1)];
				const double* i2p = &ii2[k][static_cast<size_t>(y) * (tw + 1)];
				double* i2c       = &ii2[k][static_cast<size_t>(y + 1) * (tw + 1)];
				for (int x = 0; x < tw; ++x)
				{
					const double v = tdata[static_cast<size_t>(y) * tw + x];
					run += v;
					run2 += v * v;
					ic[x + 1]  = ip[x + 1] + run;
					i2c[x + 1] = i2p[x + 1] + run2;
				}
			}
		}
		// Two-phase sliding-window ZNCC (prototype ncc_map semantics, but
		// restructured for speed): a stride-4 fused-score grid covers the full
		// search area, then only the 5px-radius neighborhoods of the top-8
		// coarse seeds are recomputed at full resolution. The merged score map
		// feeds the same peak statistics as the prototype.
		const int sw = tw - cw + 1;
		const int sh = th - ch + 1;
		if (sw <= 0 || sh <= 0 || static_cast<size_t>(sw) * sh > 4'000'000)
		{
			return best;
		}
		std::vector<float> scores(static_cast<size_t>(sw) * sh, -2.0f);
		const auto score_window = [&](int y0, int x0) -> float {
			double fused   = 0.0;
			bool valid_any = false;
			for (int k = 0; k < nf; ++k)
			{
				const double* ip    = &ii[k][static_cast<size_t>(y0) * (tw + 1)];
				const double* i2p   = &ii2[k][static_cast<size_t>(y0) * (tw + 1)];
				const double* ib    = &ii[k][static_cast<size_t>(y0 + ch) * (tw + 1)];
				const double* i2b   = &ii2[k][static_cast<size_t>(y0 + ch) * (tw + 1)];
				const double sum_i  = ib[x0 + cw] - ib[x0] - ip[x0 + cw] + ip[x0];
				const double sum_i2 = i2b[x0 + cw] - i2b[x0] - i2p[x0 + cw] + i2p[x0];
				const double var_i  = sum_i2 - sum_i * sum_i / n;
				const double var_t  = csum2[k] - csum[k] * csum[k] / n;
				if (var_i <= 1e-6 || var_t <= 1e-6)
				{
					continue;
				}
				const float* tdata = tmaps[k]->data.data();
				const float* cdata = cmaps[k]->data.data();
				double corr        = 0.0;
				for (int y = 0; y < ch; ++y)
				{
					const float* trow = &tdata[static_cast<size_t>(y0 + y) * tw + x0];
					const float* crow = &cdata[static_cast<size_t>(y) * cw];
					for (int x = 0; x < cw; ++x)
					{
						corr += static_cast<double>(trow[x]) * crow[x];
					}
				}
				const double num = corr - sum_i * csum[k] / n;
				const double zn  = num / std::sqrt(var_i * var_t);
				fused += weights[k] * zn;
				valid_any = true;
			}
			return valid_any ? static_cast<float>(fused) : -2.0f;
		};
		// Coarse grid pass (stride 4) + seed collection with 5px uniqueness.
		constexpr int cstep     = 4;
		constexpr int radius    = 5;
		constexpr int kRadiusSq = radius * radius;
		const int grid_w        = (sw - 1) / cstep + 1;
		const int grid_h        = (sh - 1) / cstep + 1;
		std::vector<std::uint8_t> taken(static_cast<size_t>(grid_h) * grid_w, 0);
		struct Seed
		{
			int x;
			int y;
		};
		std::vector<Seed> seeds;
		seeds.reserve(8);
		for (int y0 = 0; y0 < sh; y0 += cstep)
		{
			for (int x0 = 0; x0 < sw; x0 += cstep)
			{
				scores[static_cast<size_t>(y0) * sw + x0] = score_window(y0, x0);
			}
		}
		for (int iter = 0; iter < 8; ++iter)
		{
			int by = -1, bx = -1;
			float bv = -2.0f;
			for (int y0 = 0, yg = 0; y0 < sh; y0 += cstep, ++yg)
			{
				const std::uint8_t* trow = &taken[static_cast<size_t>(yg) * grid_w];
				const float* srow        = &scores[static_cast<size_t>(y0) * sw];
				for (int x0 = 0, xg = 0; x0 < sw; x0 += cstep, ++xg)
				{
					if (!trow[xg] && srow[x0] > bv)
					{
						bv = srow[x0];
						bx = x0;
						by = y0;
					}
				}
			}
			if (by < 0 || bv < -1.5)
			{
				break;
			}
			seeds.push_back({bx, by});
			const int sx0 = std::max(0, bx - radius);
			const int sx1 = std::min(sw - 1, bx + radius);
			const int sy0 = std::max(0, by - radius);
			const int sy1 = std::min(sh - 1, by + radius);
			for (int y = sy0; y <= sy1; ++y)
			{
				const int dy = y - by;
				int xl       = radius;
				while (xl >= 0 && (xl * xl + dy * dy) > kRadiusSq)
				{
					--xl;
				}
				const int xl2 = std::max(0, bx - xl);
				const int xr2 = std::min(sw - 1, bx + xl);
				for (int x = xl2; x <= xr2; ++x)
				{
					taken[static_cast<size_t>(y / cstep) * grid_w + x / cstep] = 1;
				}
			}
		}
		// Refine pass: exact full-resolution scores in each seed neighborhood.
		for (const Seed& s : seeds)
		{
			const int rx0 = std::max(0, s.x - radius);
			const int rx1 = std::min(sw - 1, s.x + radius);
			const int ry0 = std::max(0, s.y - radius);
			const int ry1 = std::min(sh - 1, s.y + radius);
			for (int y0 = ry0; y0 <= ry1; ++y0)
			{
				for (int x0 = rx0; x0 <= rx1; ++x0)
				{
					scores[static_cast<size_t>(y0) * sw + x0] = score_window(y0, x0);
				}
			}
		}
		// Peak collection with 5px-radius uniqueness (prototype PEAK_RADIUS).
		struct Peak
		{
			double v;
			int x;
			int y;
		};
		std::vector<Peak> peaks;
		peaks.reserve(10);
		std::vector<std::uint8_t> taken2(static_cast<size_t>(sw) * sh, 0);
		for (int iter = 0; iter < 10; ++iter)
		{
			int by = -1, bx = -1;
			float bv = -2.0f;
			for (int y = 0; y < sh; ++y)
			{
				const float* row         = &scores[static_cast<size_t>(y) * sw];
				const std::uint8_t* trow = &taken2[static_cast<size_t>(y) * sw];
				for (int x = 0; x < sw; ++x)
				{
					if (!trow[x] && row[x] > bv)
					{
						bv = row[x];
						bx = x;
						by = y;
					}
				}
			}
			if (by < 0 || bv < -1.5)
			{
				break;
			}
			peaks.push_back({bv, bx, by});
			// Mask the 5px-radius neighborhood.
			const int x0 = std::max(0, bx - radius);
			const int x1 = std::min(sw - 1, bx + radius);
			const int y0 = std::max(0, by - radius);
			const int y1 = std::min(sh - 1, by + radius);
			for (int y = y0; y <= y1; ++y)
			{
				const int dy       = y - by;
				std::uint8_t* trow = &taken2[static_cast<size_t>(y) * sw];
				int xl             = radius;
				while (xl >= 0 && (xl * xl + dy * dy) > kRadiusSq)
				{
					--xl;
				}
				const int xl2 = std::max(0, bx - xl);
				const int xr2 = std::min(sw - 1, bx + xl);
				for (int x = xl2; x <= xr2; ++x)
				{
					trow[x] = 1;
				}
			}
		}
		if (peaks.empty())
		{
			return best;
		}
		best.score = peaks[0].v;
		best.x     = peaks[0].x;
		best.y     = peaks[0].y;
		best.w     = cw;
		best.h     = ch;
		if (peaks.size() >= 2)
		{
			best.second = peaks[1].v;
		}
		int cnt5  = 0;
		int cnt10 = 0;
		double s5 = 0.0, s10 = 0.0;
		for (const Peak& p : peaks)
		{
			if (cnt10 < 10)
			{
				s10
					+= p.v;
					++cnt10;
			}
			if (cnt5 < 5)
			{
				s5 += p.v;
				++cnt5;
			}
		}
		best.top5   = cnt5 ? s5 / cnt5 : best.score;
		best.top10  = cnt10 ? s10 / cnt10 : best.score;
		best.unique = (peaks.size() >= 2) ? peaks[0].v - peaks[1].v : 0.0;
		return best;
	}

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

		// The sliding window is sw*sh; the component mask must have exactly
		// that many samples.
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

		// Strided sampling keeps the workload ~4x lower; the downsampled ridges
		// stay several px wide, so the structure survives.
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

		// Target and component are sampled with the same stride so the statistics
		// stay consistent.
		double best           = -1.0;
		int best_x0           = 0;
		int best_y0           = 0;
		long long best_tcross = 0;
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
							best_tcross = tcross;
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
			// NCC is dominated by the both-zero background agreement; the ridge-overlap
			// rate concentrates on discriminating pixels and separates true from
			// distractor slots better. Masks are binary, so hit == tcross and
			// comp_ones == csum at the winning position: no re-scan needed.
			*overlap_out = best >= 0.0 ? static_cast<double>(2 * best_tcross - csum) / csum : -1.0;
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
		// A near-empty or near-solid mask means the page is animating away or
		// covered by UI; reject both extremes so a vanished fingerprint can
		// never seed the answer.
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
			// Rejection paths re-run every frame; log at most once per second.
			if (!m_log)
			{
				return false;
			}
			const auto now = std::chrono::steady_clock::now();
			if (m_last_score_log_at.time_since_epoch().count() != 0 && now - m_last_score_log_at < std::chrono::seconds(1))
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
		// Feature matching mirrors the current prototype (7/7 on the offline
		// set): each candidate is scaled independently and scored against the
		// downsampled target. Features are gray/gx/gy/mag plus the orientation
		// field oc2/os2 (2x2 block of cos(2θ)/sin(2θ)), fused by weighted ZNCC
		// over every sliding window; the scale maximizing the peak-quality
		// formula (0.55*top1+0.15*top5+0.05*top10+0.25*sharpness) wins.
		// static: addressable from the worker lambdas without capture.
		static constexpr double kFeatW[6]      = {0.20, 0.15, 0.15, 0.15, 1.50, 1.50}; // gray gx gy mag oc2 os2
		static constexpr int kDown             = 4;
		static constexpr int kFeatCount        = 6;
		static constexpr double match_scales[] = {1.0, 1.15, 1.3, 1.45};

		const gray_patch tgray = grayscale_roi(f, target);
		if (tgray.w <= 0 || tgray.h <= 0)
		{
			m_cache_valid = false;
			m_match_boxes = {};
			return false;
		}
		const gray_patch tds = downsample_gray_mean(tgray, kDown);
		if (tds.w <= 0 || tds.h <= 0)
		{
			m_cache_valid = false;
			m_match_boxes = {};
			return false;
		}
		const gradient_set tfeats = compute_gradients(tds);

		std::vector<gray_patch> cgray_ds;
		cgray_ds.reserve(option_count);
		for (int i = 0; i < option_count && i < static_cast<int>(boxes.size()); ++i)
		{
			cgray_ds.push_back(downsample_gray_mean(grayscale_roi(f, boxes[i]), kDown));
		}

		std::array<double, option_count> scores{};
		std::array<double, option_count> overlaps{}; // re-ranks low-confidence reads which NCC cannot separate
		std::array<int, option_count> best_x{}, best_y{}, best_w{}, best_h{};
		{
			struct slot_result
			{
				double q = 0.0;
				int x    = 0;
				int y    = 0;
				int w    = 0;
				int h    = 0;
			};
			// One task per (slot, scale) pair: 8 slots x 4 scales run fully in
			// parallel, so a cache-miss read costs a single matching pass.
			std::vector<std::future<slot_result>> futures;
			const int scale_count = static_cast<int>(sizeof(match_scales) / sizeof(match_scales[0]));
			futures.reserve(static_cast<size_t>(option_count) * scale_count);
			for (int i = 0; i < option_count && i < static_cast<int>(cgray_ds.size()); ++i)
			{
				for (int si = 0; si < scale_count; ++si)
				{
					futures.push_back(std::async(std::launch::async, [this, i, si, &cgray_ds, &tds, &tfeats]() -> slot_result {
						slot_result r;
						const double s = match_scales[si];
						const int sw   = std::max(2, static_cast<int>(std::lround(cgray_ds[i].w * s)));
						const int sh   = std::max(2, static_cast<int>(std::lround(cgray_ds[i].h * s)));
						if (sw >= tds.w || sh >= tds.h)
						{
							return r;
						}
						const gray_patch cscaled  = resize_gray_nearest(cgray_ds[i], sw, sh);
						const gradient_set cfeats = compute_gradients(cscaled);
						const zncc_match m        = feature_zncc_best(tfeats, cfeats, kFeatW, kFeatCount);
						if (m.score < -1.5)
						{
							return r;
						}
						const double sharp = (m.second > -1.5) ? (m.score - m.second) : 0.0;
						r.q                = 0.55 * m.score + 0.15 * m.top5 + 0.05 * m.top10 + 0.25 * sharp;
						r                  = {r.q, m.x, m.y, m.w, m.h};
						return r;
					}));
				}
			}
			for (int i = 0; i < option_count && i < static_cast<int>(cgray_ds.size()); ++i)
			{
				double best_q = -1e300;
				slot_result best;
				for (int si = 0; si < scale_count; ++si)
				{
					const slot_result r = futures[static_cast<size_t>(i) * scale_count + si].get();
					if (r.q > best_q)
					{
						best_q = r.q;
						best   = r;
					}
				}
				scores[i] = best_q > -1e299 ? best_q : 0.0;
				best_x[i] = best.x;
				best_y[i] = best.y;
				best_w[i] = best.w;
				best_h[i] = best.h;
			}
		}
		for (int i = 0; i < option_count; ++i)
		{
			overlaps[i] = -1.0;
			if (best_w[i] > 0 && best_h[i] > 0)
			{
				m_match_boxes[i] = common::rect{target.x + best_x[i] * kDown, target.y + best_y[i] * kDown, std::max(1, best_w[i] * kDown), std::max(1, best_h[i] * kDown)};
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
		// A small 4th-vs-5th gap is not a rejection reason: genuinely tied
		// slots deadlock the round if we wait for separation.
		if (scores[order[0]] < min_top1_score)
		{
			// A ranking that repeats identically on a still page is the round's true
			// score; commit after low_conf_submit_frames and let the game's
			// error banner arbitrate.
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
						bs += "(" + std::to_string(b.x) + "," + std::to_string(b.y) + "," + std::to_string(b.w) + ","
						    + std::to_string(b.h) + ") ";
					}
					const double gap45 = scores[order[3]] - scores[order[4]];
					m_log->logf("choose: scored: low confidence top1=%.2f gap45=%.3f target=(%d,%d,%d,%d) boxes=%s scores=%s",
					    scores[order[0]],
					    gap45,
					    target.x,
					    target.y,
					    target.w,
					    target.h,
					    bs.c_str(),
					    all.c_str());
				}
				return false;
			}
			// Re-rank by ridge-overlap when available: it separates near-tied NCC
			// groups better than the NCC score itself.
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
		int chosen4 = -1;
		for (int slot = 3; slot < option_count && chosen4 < 0; ++slot)
		{
			std::array<bool, option_count> cand{};
			cand[order[0]]    = true;
			cand[order[1]]    = true;
			cand[order[2]]    = true;
			cand[order[slot]] = true;
			bool failed       = false;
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
			m_cache_valid = false;
			m_match_boxes = {};
			if (score_log_ok())
			{
				m_log->log("choose: scored: all top-4 candidates rejected by game");
			}
			return false;
		}
		m_correct.fill(false);
		m_correct[order[0]]       = true;
		m_correct[order[1]]       = true;
		m_correct[order[2]]       = true;
		m_correct[order[chosen4]] = true;
		m_target_hash             = fingerprint_hash(f, target);
		m_cached_target           = target;
		m_cache_frame_w           = f.width;
		m_cache_frame_h           = f.height;
		m_cache_valid             = true;
		if (m_log)
		{
			m_log->logf("choose: scored: top4=(%d,%d,%d,%d) s=(%.2f,%.2f,%.2f,%.2f)", order[0] + 1, order[1] + 1, order[2] + 1, order[chosen4] + 1, scores[order[0]], scores[order[1]], scores[order[2]], scores[order[chosen4]]);
		}
		return true;
	}

	std::uint64_t choose_fingerprint::fingerprint_hash(const core::frame& f, const common::rect& roi) const
	{
		// 8x8 difference hash: pairwise ordering is stable under monotonic
		// gamma/exposure changes, so the hash survives minor lighting shifts.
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

	void choose_fingerprint::mark_states(const core::frame& f)
	{
		// While queued keys are still playing the game state lags behind the
		// planned model; freeze the selected model during playback so a replan
		// never re-flips slots that were already flipped.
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

			const int inset           = std::max(1, static_cast<int>(std::lround(std::min(box.w, box.h) * 0.08)));
			const int sx0             = std::max(0, box.x + inset);
			const int sy0             = std::max(0, box.y + inset);
			const int sx1             = std::min(f.width, box.right() - inset);
			const int sy1             = std::min(f.height, box.bottom() - inset);
			std::int64_t weighted     = 0;
			std::int64_t total_weight = 0;
			// Strided sampling keeps the weighted-mean estimator unbiased while
			// cutting this per-frame scan to a quarter of the pixels.
			for (int y = sy0; y < sy1; y += 2)
			{
				const std::uint32_t* row = &f.bgra[y * f.width];
				for (int x = sx0; x < sx1; x += 2)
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

		// Absolute selected-ridge brightness depends on HDR tone mapping; split
		// the relative scores only when two compact groups are clearly separated.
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

		// The absolute floor rejects pages that no longer carry a cursor frame;
		// relative separation alone would accept the noise.
		std::sort(cursor_scores.begin(), cursor_scores.end());
		const int median_cursor = cursor_scores.empty() ? 0 : cursor_scores[cursor_scores.size() / 2];
		const bool cursor_separated = best_cursor >= 0 && best_score >= scaled_px(70000) && static_cast<std::int64_t>(best_score) * 100 >= static_cast<std::int64_t>(std::max(0, second_score)) * 108 && static_cast<std::int64_t>(best_score) * 100 >= static_cast<std::int64_t>(median_cursor) * 115;
		m_cursor_index = 0;
		m_cursor_seen  = false;
		if (cursor_separated)
		{
			m_cursor_index = best_cursor + 1;
			m_cursor_seen  = true;
			// Count consecutive frames on the same slot so a one-frame misdetect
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
		// Gate planning on consecutive identical selected models; a plan built
		// mid-animation would flip slots from a half-rendered model.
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
			// Log on slot change or power-of-two stability milestones only, to
			// avoid per-frame cursor spam.
			const bool st_milestone = (m_cursor_stable_frames & (m_cursor_stable_frames - 1)) == 0;
			if (m_cursor_index != m_logged_cursor_index || (st_milestone && m_cursor_stable_frames != m_logged_cursor_st))
			{
				m_log->logf("choose: cursor -> slot %d (b=%d s=%d m=%d st=%d)", m_cursor_index, best_score, second_score, median_cursor, m_cursor_stable_frames);
				m_logged_cursor_index = m_cursor_index;
				m_logged_cursor_st    = st_milestone ? m_cursor_stable_frames : m_logged_cursor_st;
			}
		}
	}

	void choose_fingerprint::analyze_frame(const core::frame& f)
	{
		m_success_visible   = false;
		int first_white_pct = 0;
		int first_red_pct   = 0;
		int fresh_white_pct = 0;
		if (m_error_hold)
		{
			// Hold all automation while the error banner is up; submitting into it
			// would loop the retry logic.
			const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - m_error_hold_start)
			                         .count();
			if (elapsed < error_hold_wait_ms)
			{
				return;
			}
			// The game reset the selection after the failed submit; drop the stale
			// selected/cursor model so the next plan is built from a fresh state.
			m_error_hold = false;
			clear_answer_cache();
			m_planned_hash    = 0;
			m_answer_stable   = 0;
			m_settle_hash     = 0;
			m_settle_frames   = 0;
			m_low_conf_frames = 0;
			m_selected.fill(false);
			m_prev_selected.fill(false);
			m_selected_stable_frames = 0;
			m_cursor_stable_frames   = 0;
			m_cursor_last_index      = 0;
			m_cursor_seen            = false;
		}
		if (!m_visible || m_layout_gate_counter >= layout_check_interval_frames)
		{
			// Throttle the expensive full-frame scan to one check per interval
			// once the layout is locked.
			activity_layout layout;
			if (!detect_activity(f, layout))
			{
				clear_answer_cache();
				cancel_input_queue();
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
			// A suspected success must survive a fresh full-frame gate; a page
			// transition can briefly make the old panel sample white.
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
				m_success_frames = 0;
			}
			else if (m_success_frames + 1 < success_confirm_frames)
			{
				// Hold for a couple of frames so a single-frame white flash is
				// never mistaken for a finished round.
				++m_success_frames;
				return;
			}
			else
			{
				++m_success_frames;
				if (m_log)
				{
					m_log->logf("choose: success panel (w=%d%% r=%d%% -> %d%%)", first_white_pct, first_red_pct, fresh_white_pct);
				}
				clear_answer_cache();
				cancel_input_queue();
				m_submitted           = false;
				m_submit_retries      = 0;
				m_error_epochs        = 0;
				m_failed_set_count    = 0;
				m_submit_epoch_active = false;
				m_success_visible     = true;
#ifndef NDEBUG
				m_dump_event = 4;
#endif
				return;
			}
		}
		else if (first_red_pct >= success_error_red_pct)
		{
			// The red banner means the round failed. Abort in-flight input so a held
			// Tab cannot keep submitting into it, hold until it clears, and end
			// the session if the retry budget runs out.
			cancel_input_queue();
			m_submitted      = false;
			m_success_frames = 0;
			if (!m_error_hold)
			{
				record_failed_answer();
				m_error_hold          = true;
				m_error_hold_start    = std::chrono::steady_clock::now();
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
		// The component grid is static UI; re-deriving it every frame is wasted
		// work. Full rescan only on layout-gate frames (or when no cache exists);
		// a real page change flips the layout gate and rescans next gate frame.
		if (m_layout_gate_counter == 0 || m_target.w <= 0)
		{
			if (!detect_rois(f, m_layout, target, boxes))
			{
				clear_answer_cache();
				// Force a full-frame gate next frame so a vanished page is confirmed
				// quickly instead of after the throttled interval.
				m_layout_gate_counter = layout_check_interval_frames;
				return;
			}
		}
		else
		{
			target = m_target;
			boxes  = m_boxes;
		}
		// Tolerate 1-2px cursor-highlight jitter so a moving cursor never cancels
		// the input queue mid-round; a real page change moves the geometry more.
		const auto rect_close = [](const common::rect& a, const common::rect& b) {
			return std::abs(a.x - b.x) <= 2 && std::abs(a.y - b.y) <= 2 && std::abs(a.w - b.w) <= 4 && std::abs(a.h - b.h) <= 4;
		};
		const bool geometry_changed =
		    !rect_close(target, m_target) || !std::equal(m_boxes.begin(), m_boxes.end(), boxes.begin(), boxes.end(), rect_close);
		if (geometry_changed)
		{
			// A queued Tab must never play onto the new page.
			cancel_input_queue();
			m_submitted           = false;
			m_answer_stable       = 0;
			m_settle_hash         = 0;
			m_settle_frames       = 0;
			m_low_conf_frames     = 0;
			m_submit_retries      = 0;
			m_error_epochs        = 0;
			m_failed_set_count    = 0;
			m_submit_epoch_active = false;
		}
		m_target                 = target;
		m_boxes                  = boxes;
		const std::uint64_t hash = fingerprint_hash(f, target);
		// During page-entry/error-banner animations the frame flips states each
		// frame; require consecutive identical hashes before any read is trusted.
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
		// A small hamming distance still means the same fingerprint, so the cache
		// survives lighting/cursor jitter instead of recomputing NCC every frame.
		const bool cache_hit = m_cache_valid && hash_distance(hash, m_target_hash) <= 6 && rect_close(m_cached_target, target) && m_cache_frame_w == f.width && m_cache_frame_h == f.height;
		if (!cache_hit)
		{
			const std::array<bool, option_count> prev_answer = m_correct;
			if (!answer_scores(f, target, boxes))
			{
				// A rejected frame means "this read is unreliable", not "the answer
				// changed"; do not reset m_answer_stable here. The counter only
				// restarts when the answer itself changes (below).
				cancel_input_queue();
				return;
			}
			if (prev_answer != m_correct)
			{
				// The queue in flight was planned against the old answer; drop it and
				// let the answer settle before planning again.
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

	void choose_fingerprint::record_failed_answer()
	{
		for (int f = 0; f < m_failed_set_count; ++f)
		{
			if (m_failed_sets[f] == m_planned_answer)
			{
				return;
			}
		}
		if (m_failed_set_count < option_count)
		{
			m_failed_sets[m_failed_set_count++] = m_planned_answer;
		}
	}

	void choose_fingerprint::plan_and_run_automation()
	{
		if (!m_input)
		{
			return;
		}
		// Act only once the top-4 has repeated for answer_stable_frames frames;
		// an unstable ranking would flip the wrong slots.
		if (m_answer_stable < answer_stable_frames)
		{
			log_plan_gate("answer settling");
			return;
		}
		// Keep analyzing while the queue plays so a success panel that appears
		// mid-submit is never missed.
		if (m_queue_pos < m_key_queue.size() || m_tab_queued)
		{
			log_plan_gate("queue playing");
			return;
		}
		if (!m_visible)
		{
			cancel_input_queue();
			m_submitted = false;
			return;
		}
		if (m_submitted)
		{
			if (m_planned_hash != m_target_hash)
			{
				m_submitted      = false;
				m_planned_hash   = 0;
				m_submit_retries = 0;
			}
			else if (m_selected != m_planned_selected)
			{
				// The game reset the selection (or the player moved the cursor); the
				// old plan no longer applies.
				m_submitted = false;
				return;
			}
			else
			{
				// Timeout measured from the epoch start (first submit), not from the
				// latest resubmit - a retry loop would otherwise refresh the
				// clock and the timeout never fires.
				const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(m_submit_epoch_active ? std::chrono::steady_clock::now() - m_submit_epoch_start : std::chrono::steady_clock::now() - m_last_submit_at)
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
				// Retry after a throttle so we do not re-hold Tab every frame.
				if (elapsed < retry_submit_ms)
				{
					log_plan_gate("submit throttle");
					return;
				}
				// Identical resubmits without a page change mean the answer never
				// matches; force a recompute instead of replaying the same plan.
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
		// A single frame of edge noise must not seed the whole move plan; trust
		// the cursor and selected model only once each has been stable.
		if (!m_cursor_seen || m_cursor_stable_frames < cursor_stable_frames || m_selected_stable_frames < selected_stable_frames
		    || m_boxes.size() != static_cast<size_t>(option_count))
		{
			log_plan_gate("cursor/selected settling");
			return;
		}
		std::vector<queue_step> keys;
		const std::array<bool, option_count> selected_before = m_selected;
		m_planned_selected                                   = selected_before;
		// m_planned_answer is pinned at tab_down (actual submit), not here: a
		// replan between submit and the game's error banner must not lose
		// what was actually submitted.
		int cursor = m_cursor_index;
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
				m_selected[i - 1] = want;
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
		m_dump_event = 1;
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
			const auto held = std::chrono::duration_cast<std::chrono::milliseconds>(now - m_step_start).count();
			if (held >= submit_hold_ms)
			{
				if (m_log)
				{
					m_log->logf("choose: tab up (held=%lldms)", static_cast<long long>(held));
				}
				m_input->scan_up(core::scan::tab, false);
				m_tab_held       = false;
				m_tab_queued     = false;
				m_submitted      = true;
				m_planned_hash   = m_target_hash;
				m_last_submit_at = now;
				// Resubmits keep the epoch start so a round that never resolves
				// is bounded by submit_total_timeout_ms.
				if (!m_submit_epoch_active)
				{
					m_submit_epoch_active = true;
					m_submit_epoch_start  = now;
				}
#ifndef NDEBUG
				m_dump_event = 3;
#endif
				set_behavior("NL"); // next level
			}
			return;
		}
		if (m_queue_pos >= m_key_queue.size())
		{
			return;
		}
		// The queue was planned for m_planned_hash; if the target moved since,
		// every queued key is stale and must never play onto the current screen.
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
			// Pin the submitted answer here; by the time the game's error banner
			// arrives, a replan may have overwritten m_planned_answer.
			m_planned_answer = m_correct;
#ifndef NDEBUG
			m_dump_event = 2; // tab down
#endif
			m_input->scan_down(core::scan::tab, false);
			m_tab_held   = true;
			m_tab_queued = true;
			m_step_start = now;
			++m_queue_pos;
			return;
		}
		// Blocking per key is fine: at most ~50ms and the queue is short; the long
		// Tab hold never blocks.
		m_input->tap_key(step.scan, tap_hold_ms, tap_gap_ms);
		++m_queue_pos;
	}

	void choose_fingerprint::cancel_input_queue()
	{
		if (m_input && m_tab_held)
		{
			m_input->scan_up(core::scan::tab, false);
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

#ifndef NDEBUG

	namespace
	{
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
			// Marker colors: blue correct, yellow cursor, green target, purple
			// wrong-but-selected, grey candidate, red match window.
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
		for (int i = 0; i < option_count && i < static_cast<int>(m_boxes.size()); ++i)
		{
			if (m_correct[i])
			{
				add_rect(m_boxes[i], IM_COL32(40, 170, 255, 255), 2.0f);
			}
		}
		for (int i = 0; i < option_count; ++i)
		{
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

	core::detection_result choose_fingerprint::detect_active()
	{
		if (!m_capture)
		{
			return core::detection_result::not_detected;
		}
		// Reuse the frame cached by the detection poll; no second capture.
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
		// Reused across iterations: the full-frame buffer keeps its capacity (up to ~8 MB).
		core::frame f;
		while (!m_runtime->stop_requested() && !m_finish_requested)
		{
			++m_frame_count;
			const int budget = m_completed_any_level ? lost_exit_after_round_frames : lost_exit_frames;
			if (!m_visible && !m_success_visible)
			{
				// Page gone: count misses on every fast frame, but run the
				// expensive capture+scan only once per locating_scan_interval.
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
			const auto t_cap0 = std::chrono::steady_clock::now();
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
			m_scale           = analysis_scale(f);
			const auto t_anl0 = std::chrono::steady_clock::now();
			analyze_frame(f);
#ifndef NDEBUG
			maybe_dump_frame(f);
#endif
			const auto t_ovl0 = std::chrono::steady_clock::now();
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
			// else: page lost this frame; the miss is counted at the loop head
			// on the next iteration.
			publish_overlay(f);
			const auto t_end = std::chrono::steady_clock::now();
			if (m_log && (m_frame_count % 15) == 0)
			{
				m_log->logf("choose: frame %d: cap=%lldms anl=%lldms ovl=%lldms",
				    m_frame_count,
				    static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(t_anl0 - t_cap0).count()),
				    static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(t_ovl0 - t_anl0).count()),
				    static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(t_end - t_ovl0).count()));
			}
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
			m_input->scan_up(core::scan::tab, false);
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
		m_tab_held            = false;
		m_last_submit_at      = {};
		m_submit_epoch_active = false;
		m_submit_epoch_start  = {};
		m_last_gate_log_at    = {};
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
		m_answer_stable = 0;
	}
} // namespace cbr::activities
