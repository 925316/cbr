#include "activities/sort_fingerprint.hpp"

#include "activities/common/color.hpp"
#include "activities/common/input_simulator.hpp"
#include "activities/common/scale.hpp"
#include "core/dispatcher.hpp"
#include "core/logger.hpp"
#include "core/overlay_preferences.hpp"
#include "core/overlay_state_store.hpp"
#include "core/runtime_control.hpp"
#include "core/screen_capture.hpp"

#include "common.hpp"
#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <functional>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <utility>

#if defined(_MSC_VER)
	#include <intrin.h>
#endif

namespace cbr::activities
{
	namespace
	{
		bool is_green(std::uint32_t p, int minimum = 65)
		{
			return common::is_green(p, minimum);
		}

		bool is_white(std::uint32_t p)
		{
			return common::is_white_165(p);
		}

		int gray(std::uint32_t p)
		{
			return common::gray_of(p);
		}

		std::vector<int> largest_cluster(const std::vector<int>& indices, int max_gap)
		{
			if (indices.empty())
			{
				return {};
			}
			std::size_t best_start = 0, best_end = 1, start = 0;
			for (std::size_t i = 1; i <= indices.size(); ++i)
			{
				if (i == indices.size() || indices[i] - indices[i - 1] > max_gap)
				{
					if (indices[i - 1] - indices[start] > indices[best_end - 1] - indices[best_start])
					{
						best_start = start;
						best_end   = i;
					}
					start = i;
				}
			}
			return std::vector<int>(indices.begin() + static_cast<long long>(best_start), indices.begin() + static_cast<long long>(best_end));
		}
	} // namespace

	sort_fingerprint::sort_fingerprint(core::activity_context context) :
	    m_capture(context.capture),
	    m_runtime(context.runtime),
	    m_preferences(context.preferences),
	    m_log(context.log),
	    m_sink(context.sink),
	    m_overlay(context.overlay),
	    m_input(context.input)
	{
	}

	double sort_fingerprint::analysis_scale(const core::frame& f) const
	{
		return common::analysis_scale(f);
	}

	int sort_fingerprint::scaled_px(double value, double scale) const
	{
		return common::scaled_px(value, scale);
	}

	int sort_fingerprint::scaled_px(double value) const
	{
		return scaled_px(value, m_scale);
	}

	std::vector<sort_fingerprint::rect> sort_fingerprint::dedupe_rects(std::vector<rect> input, int tolerance)
	{
		std::sort(input.begin(), input.end(), [](const rect& a, const rect& b) {
			return a.w * a.h > b.w * b.h;
		});
		std::vector<rect> result;
		for (const rect& candidate : input)
		{
			bool duplicate = false;
			for (const rect& kept : result)
			{
				const double dx = std::abs(candidate.cx() - kept.cx());
				const double dy = std::abs(candidate.cy() - kept.cy());
				if (std::hypot(dx, dy) > tolerance)
				{
					continue;
				}
				const int width_tolerance  = std::max(tolerance, kept.w * 8 / 100);
				const int height_tolerance = std::max(tolerance, kept.h * 8 / 100);
				if (std::abs(candidate.w - kept.w) <= width_tolerance && std::abs(candidate.h - kept.h) <= height_tolerance)
				{
					duplicate = true;
					break;
				}
			}
			if (!duplicate)
			{
				result.push_back(candidate);
			}
		}
		std::sort(result.begin(), result.end(), [](const rect& a, const rect& b) {
			return a.y == b.y ? a.x < b.x : a.y < b.y;
		});
		return result;
	}

	std::vector<sort_fingerprint::rect> sort_fingerprint::find_header_bars(const core::frame& f)
	{
		const int band_h      = std::max(8, static_cast<int>(std::lround(f.height * .026)));
		const int y_step      = std::max(1, f.height / 1080);
		const int allowed_gap = std::max(3, static_cast<int>(f.width * .0045));
		std::vector<int> columns(f.width, 0);
		for (int y = 0; y < std::min(band_h, f.height); ++y)
		{
			for (int x = 0; x < f.width; ++x)
			{
				columns[x] += is_green(f.bgra[static_cast<std::size_t>(y) * f.width + x]) ? 1 : 0;
			}
		}

		std::vector<rect> raw;
		for (int y = 0; y + band_h <= f.height; ++y)
		{
			if (y > 0)
			{
				for (int x = 0; x < f.width; ++x)
				{
					columns[x] -= is_green(f.bgra[static_cast<std::size_t>(y - 1) * f.width + x]) ? 1 : 0;
					columns[x] += is_green(f.bgra[static_cast<std::size_t>(y + band_h - 1) * f.width + x]) ? 1 : 0;
				}
			}
			if (y % y_step != 0)
			{
				continue;
			}
			int start = -1, last_active = -1;
			long long density_sum = 0;
			auto finish           = [&](int end_x) {
				if (start < 0)
				{
					return;
				}
				const int width = end_x - start + 1;
				if (width >= f.width * .18 && width <= f.width * .48)
				{
					const double fill = static_cast<double>(density_sum) / (width * band_h);
					if (fill >= .65)
					{
						raw.push_back({start, y, width, band_h});
					}
				}
				start       = -1;
				last_active = -1;
				density_sum = 0;
			};
			for (int x = 0; x < f.width; ++x)
			{
				const bool active = columns[x] >= std::max(2, static_cast<int>(band_h * .16));
				if (active)
				{
					if (start < 0)
					{
						start = x;
					}
					last_active = x;
				}
				if (start >= 0)
				{
					density_sum += columns[x];
				}
				if (start >= 0 && x - last_active > allowed_gap)
				{
					finish(last_active);
				}
			}
			if (start >= 0)
			{
				finish(last_active);
			}
		}
		return dedupe_rects(std::move(raw), std::max(7, f.height / 80));
	}

	std::optional<sort_fingerprint::anchors> sort_fingerprint::select_anchors(const std::vector<rect>& headers, int sw, int sh)
	{
		double best_score = -1e30;
		std::optional<anchors> best;
		for (std::size_t i = 0; i < headers.size(); ++i)
		{
			for (std::size_t j = i + 1; j < headers.size(); ++j)
			{
				rect left = headers[i], right = headers[j];
				if (left.x > right.x)
				{
					std::swap(left, right);
				}
				const double same_row = std::abs(left.cy() - right.cy());
				if (same_row > std::max({left.h * 1.0, right.h * 1.0, sh * .018}))
				{
					continue;
				}
				if (right.cx() - left.cx() < sw * .17)
				{
					continue;
				}
				if (std::abs(left.w - right.w) > std::max(left.w, right.w) * .35)
				{
					continue;
				}
				for (const rect& top : headers)
				{
					if (top.cy() >= right.cy() - right.h * 1.5)
					{
						continue;
					}
					if (std::abs(top.cx() - right.cx()) >= right.w * .25)
					{
						continue;
					}
					if (std::abs(top.w - right.w) >= right.w * .35)
					{
						continue;
					}
					const double score = left.y * 2.0 - same_row - std::abs(left.w - right.w) * .2;
					if (score > best_score)
					{
						best_score = score;
						best       = anchors{top, left, right};
					}
				}
			}
		}
		return best;
	}

	double sort_fingerprint::green_fill_ratio(const core::frame& f, const rect& r)
	{
		const int x1     = std::clamp(r.x, 0, f.width);
		const int y1     = std::clamp(r.y, 0, f.height);
		const int x2     = std::clamp(r.right(), 0, f.width);
		const int y2     = std::clamp(r.bottom(), 0, f.height);
		int green_pixels = 0;
		for (int y = y1; y < y2; ++y)
		{
			for (int x = x1; x < x2; ++x)
			{
				green_pixels += is_green(f.bgra[static_cast<std::size_t>(y) * f.width + x]) ? 1 : 0;
			}
		}
		return static_cast<double>(green_pixels) / std::max(1, (x2 - x1) * (y2 - y1));
	}

	bool sort_fingerprint::anchors_present(const core::frame& f, const anchors& a)
	{
		return green_fill_ratio(f, a.top) >= .48 && green_fill_ratio(f, a.left) >= .48 && green_fill_ratio(f, a.right) >= .48;
	}

	bool sort_fingerprint::is_sort_fingerprint_anchor_layout(const anchors& a, int screen_h)
	{
		const double scale         = screen_h / reference_height;
		const int align_tolerance  = std::max(6, static_cast<int>(std::lround(16 * scale)));
		const int row_tolerance    = std::max(6, static_cast<int>(std::lround(18 * scale)));
		const int height_tolerance = std::max(4, static_cast<int>(std::lround(7 * scale)));
		const int column_gap       = a.right.x - a.left.right();
		const int row_gap          = a.right.y - a.top.y;

		if (std::abs(a.top.x - a.right.x) > align_tolerance)
		{
			return false;
		}
		if (std::abs(a.top.right() - a.right.right()) > align_tolerance)
		{
			return false;
		}
		if (std::abs(a.left.y - a.right.y) > row_tolerance)
		{
			return false;
		}
		if (std::abs(a.top.h - a.right.h) > height_tolerance)
		{
			return false;
		}
		if (std::abs(a.left.h - a.right.h) > height_tolerance)
		{
			return false;
		}
		if (column_gap < static_cast<int>(4 * scale) || column_gap > static_cast<int>(44 * scale))
		{
			return false;
		}
		if (row_gap < static_cast<int>(160 * scale) || row_gap > static_cast<int>(235 * scale))
		{
			return false;
		}
		if (a.left.w < screen_h * .42 || a.left.w > screen_h * .56)
		{
			return false;
		}
		if (a.right.w < screen_h * .55 || a.right.w > screen_h * .70)
		{
			return false;
		}
		return true;
	}

	std::vector<sort_fingerprint::rect> sort_fingerprint::find_fragment_frames(const core::frame& f, const rect& header)
	{
		struct line_group
		{
			int y1 = 0, y2 = 0, x1 = 0, x2 = 0, count = 0;
		};

		const int x1        = std::max(0, header.x - static_cast<int>(header.w * .03));
		const int x2        = std::min(f.width, header.right() + static_cast<int>(header.w * .03));
		const int y1        = std::min(f.height - 1, header.bottom() + std::max(4, static_cast<int>(f.height * .010)));
		const int threshold = std::max(30, static_cast<int>(header.w * .55));
		const int allowed_gap = std::max(3, static_cast<int>(header.w * .010));
		std::vector<line_group> lines;
		for (int y = y1; y < f.height; ++y)
		{
			int count = 0, first = x2, last = x1;
			int run_start = -1, run_last = -1, run_count = 0;
			auto finish_run = [&]() {
				if (run_start >= 0 && run_last - run_start > last - first)
				{
					first = run_start;
					last  = run_last;
					count = run_count;
				}
				run_start = run_last = -1;
				run_count            = 0;
			};
			for (int x = x1; x < x2; ++x)
			{
				const auto p = f.bgra[static_cast<std::size_t>(y) * f.width + x];
				if (is_green(p) || is_white(p))
				{
					if (run_start < 0)
					{
						run_start = x;
					}
					run_last = x;
					++run_count;
				}
				if (run_start >= 0 && x - run_last > allowed_gap)
				{
					finish_run();
				}
			}
			finish_run();
			if (count < threshold)
			{
				continue;
			}
			if (!lines.empty() && y <= lines.back().y2 + 2)
			{
				line_group& line = lines.back();
				line.y2          = y;
				if (count > line.count)
				{
					line.count = count;
					line.x1    = first;
					line.x2    = last;
				}
			}
			else
			{
				lines.push_back({y, y, first, last, count});
			}
		}

		std::vector<rect> candidates;
		for (std::size_t i = 0; i < lines.size(); ++i)
		{
			for (std::size_t j = i + 1; j < lines.size(); ++j)
			{
				const int box_h = lines[j].y2 - lines[i].y1 + 1;
				if (box_h > f.height * .10)
				{
					break;
				}
				if (box_h < f.height * .03)
				{
					continue;
				}
				const int bx1   = std::min(lines[i].x1, lines[j].x1);
				const int bx2   = std::max(lines[i].x2, lines[j].x2);
				const int box_w = bx2 - bx1 + 1;
				if (box_w < header.w * .64 || box_w > header.w * 1.04)
				{
					continue;
				}
				if (std::abs((bx1 + bx2) / 2.0 - header.cx()) > header.w * .18)
				{
					continue;
				}
				candidates.push_back({bx1, lines[i].y1, box_w, box_h});
			}
		}
		candidates = dedupe_rects(std::move(candidates), std::max(2, f.height / 500));

		double best_pair_score = 1e30;
		std::optional<std::pair<rect, rect>> first_pair;
		for (const rect& first : candidates)
		{
			for (const rect& second : candidates)
			{
				if (second.y <= first.y)
				{
					continue;
				}
				const double average_h = (first.h + second.h) / 2.0;
				const int pitch        = second.y - first.y;
				const double gap       = pitch - average_h;
				if (std::abs(first.h - second.h) > average_h * .12)
				{
					continue;
				}
				if (std::abs(first.w - second.w) > std::max(first.w, second.w) * .08)
				{
					continue;
				}
				if (std::abs(first.cx() - second.cx()) > std::max(first.w, second.w) * .05)
				{
					continue;
				}
				if (gap < average_h * .03 || gap > average_h * .32)
				{
					continue;
				}
				const double score = first.y * 1000.0 + std::abs(first.h - second.h) * 20.0 + std::abs(first.w - second.w) + gap;
				if (score < best_pair_score)
				{
					best_pair_score = score;
					first_pair      = std::make_pair(first, second);
				}
			}
		}
		if (!first_pair)
		{
			return {};
		}

		const rect& first  = first_pair->first;
		const rect& second = first_pair->second;
		const int pitch    = second.y - first.y;
		const int x        = static_cast<int>(std::lround((first.x + second.x) / 2.0));
		const int w        = static_cast<int>(std::lround((first.w + second.w) / 2.0));
		const int h        = static_cast<int>(std::lround((first.h + second.h) / 2.0));
		std::vector<rect> inferred;
		inferred.reserve(8);
		for (int index = 0; index < 8; ++index)
		{
			inferred.push_back({x, first.y + index * pitch, w, h});
		}
		return inferred;
	}

	std::optional<std::array<sort_fingerprint::rect, 8>> sort_fingerprint::select_eight_frames(const std::vector<rect>& candidates, const rect& header)
	{
		std::vector<rect> useful;
		for (const rect& r : candidates)
		{
			if (r.y > header.bottom())
			{
				useful.push_back(r);
			}
		}
		std::sort(useful.begin(), useful.end(), [](const rect& a, const rect& b) {
			return a.cy() < b.cy();
		});
		if (useful.size() < 8)
		{
			return std::nullopt;
		}
		if (useful.size() > 18)
		{
			useful.resize(18);
		}

		double best_score = 1e30;
		std::optional<std::array<rect, 8>> best;
		std::array<int, 8> pick{};
		auto evaluate = [&]() {
			std::array<rect, 8> group{};
			std::array<double, 7> gaps{};
			double avg_h = 0, avg_w = 0, avg_x = 0;
			for (int i = 0; i < 8; ++i)
			{
				group[i] = useful[pick[i]];
				avg_h += group[i].h;
				avg_w += group[i].w;
				avg_x += group[i].cx();
				if (i)
				{
					gaps[i - 1] = group[i].cy() - group[i - 1].cy();
				}
			}
			avg_h /= 8;
			avg_w /= 8;
			avg_x /= 8;
			auto sorted_gaps = gaps;
			std::sort(sorted_gaps.begin(), sorted_gaps.end());
			const double pitch = sorted_gaps[3];
			if (pitch < avg_h * .90 || pitch > avg_h * 1.80)
			{
				return;
			}
			for (double gap : gaps)
			{
				if (gap <= avg_h * .65)
				{
					return;
				}
			}
			double gap_err = 0, width_err = 0, x_err = 0, height_err = 0;
			for (double gap : gaps)
			{
				gap_err += std::abs(gap - pitch) / pitch;
			}
			for (const rect& r : group)
			{
				width_err += std::abs(r.w - avg_w) / avg_w;
				x_err += std::abs(r.cx() - avg_x) / avg_w;
				height_err += std::abs(r.h - avg_h) / avg_h;
			}
			const double score = gap_err * 5 + width_err * 3 + x_err * 4 + height_err * 2;
			if (score < best_score)
			{
				best_score = score;
				best       = group;
			}
		};
		std::function<void(int, int)> choose = [&](int depth, int start) {
			if (depth == 8)
			{
				evaluate();
				return;
			}
			for (int i = start; i <= static_cast<int>(useful.size()) - (8 - depth); ++i)
			{
				pick[depth] = i;
				choose(depth + 1, i + 1);
			}
		};
		choose(0, 0);
		return best;
	}

	int sort_fingerprint::find_selected(const core::frame& f, const std::array<rect, 8>& frames)
	{
		int selected      = -1;
		double best_ratio = 0;
		int best_white    = 0;
		for (int index = 0; index < 8; ++index)
		{
			const rect& r    = frames[index];
			const int band_y = std::max(2, static_cast<int>(r.h * .13));
			const int band_x = std::max(2, static_cast<int>(r.w * .018));
			const int upper  = std::max(band_y + 1, static_cast<int>(r.h * .58));
			int white_count = 0, green_count = 0;
			for (int y = 0; y < upper; ++y)
			{
				for (int x = 0; x < r.w; ++x)
				{
					if (!(y < band_y || x < band_x || x >= r.w - band_x))
					{
						continue;
					}
					const auto p = f.bgra[static_cast<std::size_t>(r.y + y) * f.width + r.x + x];
					white_count += is_white(p) ? 1 : 0;
					green_count += is_green(p) ? 1 : 0;
				}
			}
			const double ratio = static_cast<double>(white_count) / std::max(1, white_count + green_count);
			if (ratio > best_ratio)
			{
				best_ratio = ratio;
				best_white = white_count;
				selected   = index;
			}
		}
		if (selected < 0 || best_ratio < .52 || best_white < std::max(20, static_cast<int>(frames[selected].w * .12)))
		{
			throw std::runtime_error("white selected frame was not found");
		}
		return selected;
	}

	std::pair<sort_fingerprint::rect, sort_fingerprint::binary_mask> sort_fingerprint::find_target(const core::frame& f, const rect& header, const std::array<rect, 8>& frames)
	{
		const int x1 = std::max(0, header.x + static_cast<int>(header.w * .05));
		const int x2 = std::min(f.width, header.right() - static_cast<int>(header.w * .05));
		const int y1 = std::min(f.height - 1, header.bottom() + std::max(8, static_cast<int>(f.height * .012)));
		const int y2 = std::min(f.height, std::max(frames[7].bottom() + static_cast<int>(f.height * .025), y1 + static_cast<int>(f.height * .35)));
		const int rw = x2 - x1, rh = y2 - y1;
		binary_mask mask{rw, rh, std::vector<std::uint8_t>(static_cast<std::size_t>(rw) * rh)};
		std::vector<int> row_counts(rh), col_counts(rw);
		for (int y = 0; y < rh; ++y)
		{
			for (int x = 0; x < rw; ++x)
			{
				if (is_green(f.bgra[static_cast<std::size_t>(y1 + y) * f.width + x1 + x], 105))
				{
					mask.at(x, y) = 1;
					++row_counts[y];
					++col_counts[x];
				}
			}
		}
		std::vector<int> rows, cols;
		const int row_min = std::max(4, static_cast<int>(header.w * .012));
		const int col_min = std::max(4, static_cast<int>(rh * .012));
		for (int y = 0; y < rh; ++y)
		{
			if (row_counts[y] >= row_min && row_counts[y] < rw * .62)
			{
				rows.push_back(y);
			}
		}
		for (int x = 0; x < rw; ++x)
		{
			if (col_counts[x] >= col_min && col_counts[x] < rh * .62)
			{
				cols.push_back(x);
			}
		}
		rows = largest_cluster(rows, std::max(7, static_cast<int>(rh * .018)));
		cols = largest_cluster(cols, std::max(7, static_cast<int>(rw * .018)));
		if (rows.size() < 20 || cols.size() < 20)
		{
			throw std::runtime_error("target fingerprint was not found");
		}
		rect target{x1 + cols.front(), y1 + rows.front(), cols.back() - cols.front() + 1, rows.back() - rows.front() + 1};
		binary_mask cropped{target.w, target.h, std::vector<std::uint8_t>(static_cast<std::size_t>(target.w) * target.h)};
		for (int y = 0; y < target.h; ++y)
		{
			for (int x = 0; x < target.w; ++x)
			{
				cropped.at(x, y) = mask.at(cols.front() + x, rows.front() + y);
			}
		}
		return {target, std::move(cropped)};
	}

	int sort_fingerprint::otsu_threshold(const std::array<int, 256>& histogram, int total)
	{
		long long sum = 0;
		for (int i = 0; i < 256; ++i)
		{
			sum += static_cast<long long>(i) * histogram[i];
		}
		long long background_sum = 0;
		int background_weight    = 0;
		double best              = -1;
		int threshold            = 0;
		for (int t = 0; t < 256; ++t)
		{
			background_weight += histogram[t];
			if (!background_weight)
			{
				continue;
			}
			const int foreground_weight = total - background_weight;
			if (!foreground_weight)
			{
				break;
			}
			background_sum += static_cast<long long>(t) * histogram[t];
			const double mean_b = static_cast<double>(background_sum) / background_weight;
			const double mean_f = static_cast<double>(sum - background_sum) / foreground_weight;
			const double between = static_cast<double>(background_weight) * foreground_weight * (mean_b - mean_f) * (mean_b - mean_f);
			if (between > best)
			{
				best      = between;
				threshold = t;
			}
		}
		return threshold;
	}

	sort_fingerprint::binary_mask sort_fingerprint::extract_piece(const core::frame& f, const rect& r, bool selected)
	{
		const int x1 = r.x + static_cast<int>(r.w * .11);
		const int x2 = r.x + static_cast<int>(r.w * .89);
		const int y1 = r.y + std::max(2, static_cast<int>(r.h * .10));
		const int y2 = r.y + std::min(r.h - 2, static_cast<int>(r.h * .90));
		binary_mask result{x2 - x1, y2 - y1, std::vector<std::uint8_t>(static_cast<std::size_t>(x2 - x1) * (y2 - y1))};
		std::array<int, 256> histogram{};
		for (int y = y1; y < y2; ++y)
		{
			for (int x = x1; x < x2; ++x)
			{
				++histogram[gray(f.bgra[static_cast<std::size_t>(y) * f.width + x])];
			}
		}
		const int threshold = otsu_threshold(histogram, result.w * result.h);
		for (int y = 0; y < result.h; ++y)
		{
			for (int x = 0; x < result.w; ++x)
			{
				const auto pixel                = f.bgra[static_cast<std::size_t>(y1 + y) * f.width + x1 + x];
				const bool grayscale_foreground = gray(pixel) > threshold;
				const bool expected_color       = selected ? is_white(pixel) : is_green(pixel);
				result.at(x, y)                 = grayscale_foreground && expected_color ? 1 : 0;
			}
		}
		return result;
	}

	sort_fingerprint::binary_mask sort_fingerprint::normalize(const binary_mask& source, int out_w, int out_h)
	{
		int min_x = source.w, min_y = source.h, max_x = -1, max_y = -1, count = 0;
		for (int y = 0; y < source.h; ++y)
		{
			for (int x = 0; x < source.w; ++x)
			{
				if (source.at(x, y))
				{
					min_x = std::min(min_x, x);
					min_y = std::min(min_y, y);
					max_x = std::max(max_x, x);
					max_y = std::max(max_y, y);
					++count;
				}
			}
		}
		binary_mask output{out_w, out_h, std::vector<std::uint8_t>(static_cast<std::size_t>(out_w) * out_h)};
		if (count < 12)
		{
			return output;
		}
		const int sw = max_x - min_x + 1, sh = max_y - min_y + 1;
		const double scale = std::min((out_w - 8.0) / sw, (out_h - 4.0) / sh);
		const int nw       = std::max(1, static_cast<int>(sw * scale));
		const int nh       = std::max(1, static_cast<int>(sh * scale));
		const int ox = (out_w - nw) / 2, oy = (out_h - nh) / 2;
		for (int y = 0; y < nh; ++y)
		{
			for (int x = 0; x < nw; ++x)
			{
				const int sx              = min_x + std::min(sw - 1, static_cast<int>(x / scale));
				const int sy              = min_y + std::min(sh - 1, static_cast<int>(y / scale));
				output.at(ox + x, oy + y) = source.at(sx, sy);
			}
		}
		return output;
	}

	sort_fingerprint::binary_mask sort_fingerprint::resize_full(const binary_mask& source, int out_w, int out_h)
	{
		binary_mask output{out_w, out_h, std::vector<std::uint8_t>(static_cast<std::size_t>(out_w) * out_h)};
		for (int y = 0; y < out_h; ++y)
		{
			const int sy = std::min(source.h - 1, y * source.h / out_h);
			for (int x = 0; x < out_w; ++x)
			{
				const int sx    = std::min(source.w - 1, x * source.w / out_w);
				output.at(x, y) = source.at(sx, sy);
			}
		}
		return output;
	}

	sort_fingerprint::packed_mask sort_fingerprint::pack_mask(const binary_mask& source, int shift_x)
	{
		packed_mask packed;
		for (int y = 0; y < compare_h; ++y)
		{
			for (int x = 0; x < compare_w; ++x)
			{
				if (!source.at(x, y))
				{
					continue;
				}
				const int destination_x = x + shift_x;
				if (destination_x < 0 || destination_x >= compare_w)
				{
					continue;
				}
				packed.words[static_cast<std::size_t>(y) * packed_words_per_row + destination_x / 64] |= 1ULL << (destination_x % 64);
			}
		}
		return packed;
	}

	int sort_fingerprint::popcount64(std::uint64_t value)
	{
#if defined(_MSC_VER)
		return static_cast<int>(__popcnt64(value));
#else
		return __builtin_popcountll(value);
#endif
	}

	std::vector<sort_fingerprint::target_candidate> sort_fingerprint::build_target_candidates(const binary_mask& target)
	{
		std::vector<target_candidate> candidates;
		const int min_window  = std::max(8, static_cast<int>(target.h * .090));
		const int max_window  = std::max(min_window, static_cast<int>(target.h * .132));
		const int window_step = std::max(2, target.h / 60);
		const int y_step      = std::max(1, target.h / 180);
		for (int window_h = min_window; window_h <= max_window; window_h += window_step)
		{
			const double segment_pitch = (target.h - window_h) / 7.0;
			if (segment_pitch <= 0)
			{
				continue;
			}
			for (int y = 0; y + window_h <= target.h; y += y_step)
			{
				binary_mask resized{compare_w, compare_h, std::vector<std::uint8_t>(static_cast<std::size_t>(compare_w) * compare_h)};
				for (int out_y = 0; out_y < compare_h; ++out_y)
				{
					const int source_y = y + std::min(window_h - 1, out_y * window_h / compare_h);
					for (int out_x = 0; out_x < compare_w; ++out_x)
					{
						const int source_x       = std::min(target.w - 1, out_x * target.w / compare_w);
						resized.at(out_x, out_y) = target.at(source_x, source_y);
					}
				}
				target_candidate candidate;
				candidate.label = std::clamp(static_cast<int>(std::lround(y / segment_pitch)), 0, 7);
				for (int shift_index = 0; shift_index < 5; ++shift_index)
				{
					candidate.shifted[shift_index] = pack_mask(resized, (shift_index - 2) * shift_step);
				}
				candidates.push_back(std::move(candidate));
			}
		}
		return candidates;
	}

	std::array<double, 8> sort_fingerprint::sliding_scores(const binary_mask& piece, const std::vector<target_candidate>& candidates, double valid_fraction)
	{
		const binary_mask normalized_piece = resize_full(piece, compare_w, compare_h);
		const packed_mask packed_piece     = pack_mask(normalized_piece);
		const int valid_height             = std::max(1, static_cast<int>(compare_h * valid_fraction));
		int piece_count                    = 0;
		for (int y = 0; y < valid_height; ++y)
		{
			for (int word = 0; word < packed_words_per_row; ++word)
			{
				piece_count += popcount64(packed_piece.words[static_cast<std::size_t>(y) * packed_words_per_row + word]);
			}
		}

		std::array<double, 8> scores{};
		for (const target_candidate& candidate : candidates)
		{
			double best = 0;
			for (const packed_mask& shifted : candidate.shifted)
			{
				int candidate_count = 0, intersection = 0;
				for (int y = 0; y < valid_height; ++y)
				{
					for (int word = 0; word < packed_words_per_row; ++word)
					{
						const std::size_t index = static_cast<std::size_t>(y) * packed_words_per_row + word;
						candidate_count += popcount64(shifted.words[index]);
						intersection += popcount64(packed_piece.words[index] & shifted.words[index]);
					}
				}
				best = std::max(best, 2.0 * intersection / std::max(1, piece_count + candidate_count));
			}
			scores[candidate.label] = std::max(scores[candidate.label], best);
		}
		return scores;
	}

	std::uint64_t sort_fingerprint::fingerprint_hash(const binary_mask& target)
	{
		const binary_mask fixed = normalize(target, normalize_hash_w, normalize_hash_h);
		std::uint64_t hash      = 0;
		int bit_index           = 0;
		for (int by = 0; by < fixed.h; by += hash_block_h)
		{
			for (int bx = 0; bx < fixed.w; bx += hash_block_w)
			{
				int occupied = 0;
				for (int y = by; y < std::min(by + hash_block_h, fixed.h); ++y)
				{
					for (int x = bx; x < std::min(bx + hash_block_w, fixed.w); ++x)
					{
						occupied += fixed.at(x, y);
					}
				}
				if (occupied >= hash_pixels_per_block)
				{
					hash |= (1ULL << bit_index);
				}
				++bit_index;
			}
		}
		return hash;
	}

	int sort_fingerprint::hash_distance(std::uint64_t a, std::uint64_t b)
	{
		std::uint64_t value = a ^ b;
		int count           = 0;
		while (value)
		{
			value &= value - 1;
			++count;
		}
		return count;
	}

	void sort_fingerprint::analyze_pieces(const core::frame& f, roi_result& result)
	{
		const auto target_candidates = build_target_candidates(result.target_mask);
		std::array<std::array<double, 8>, 8> scores{};
		for (int row = 0; row < 8; ++row)
		{
			const int tolerance = std::max(3, static_cast<int>(result.frames[row].h * .06)) + row;
			std::vector<std::pair<int, binary_mask>> variants;
			variants.reserve(tolerance * 2 + 1);
			for (int offset = -tolerance; offset <= tolerance; ++offset)
			{
				rect shifted = result.frames[row];
				shifted.y    = std::clamp(shifted.y + offset, 0, f.height - shifted.h);
				variants.emplace_back(offset, extract_piece(f, shifted, row == result.selected));
			}
			for (const auto& variant : variants)
			{
				const double valid_fraction = (row == 7 && row == result.selected) ? .50 : 1.0;
				const auto variant_scores   = sliding_scores(variant.second, target_candidates, valid_fraction);
				for (int target_index = 0; target_index < 8; ++target_index)
				{
					const double adjusted     = variant_scores[target_index] - std::abs(variant.first) * .005;
					scores[row][target_index] = std::max(scores[row][target_index], adjusted);
				}
			}
		}
		for (int row = 0; row < 8; ++row)
		{
			result.labels[row] = static_cast<int>(std::max_element(scores[row].begin(), scores[row].end()) - scores[row].begin());
			std::array<double, 8> sorted = scores[row];
			std::sort(sorted.rbegin(), sorted.rend());
			const double margin    = sorted[0] - sorted[1];
			result.confidence[row] = std::clamp(scores[row][result.labels[row]] * .75 + margin * 1.5, 0.0, 1.0);
		}
	}

	sort_fingerprint::roi_result sort_fingerprint::analyze_stored_roi(const core::frame& f, const roi_geometry& geometry, bool include_piece_analysis)
	{
		roi_result result;
		result.anchors_    = geometry.anchors_;
		result.frames      = geometry.frames;
		result.selected    = find_selected(f, result.frames);
		auto target        = find_target(f, geometry.anchors_.right, result.frames);
		result.target_rect = target.first;
		result.target_mask = std::move(target.second);
		result.target_hash = fingerprint_hash(result.target_mask);
		if (include_piece_analysis)
		{
			analyze_pieces(f, result);
		}
		return result;
	}

	sort_fingerprint::roi_result sort_fingerprint::analyze_roi(const core::frame& f, const anchors& a, bool include_piece_analysis)
	{
		const auto candidates = find_fragment_frames(f, a.left);
		const auto frames     = select_eight_frames(candidates, a.left);
		if (!frames)
		{
			throw std::runtime_error("eight colored fragment frames were not found");
		}
		return analyze_stored_roi(f, roi_geometry{a, *frames}, include_piece_analysis);
	}

	sort_fingerprint::plan sort_fingerprint::make_plan(const roi_result& result)
	{
		plan plan_;
		plan_.labels           = result.labels;
		plan_.selected         = result.selected;
		int last_required_step = -1;
		for (int step = 0; step < 8; ++step)
		{
			const int row = (result.selected + step) % 8;
			if (result.labels[row] != row)
			{
				last_required_step = step;
			}
		}
		for (int step = 0; step <= last_required_step; ++step)
		{
			const int row         = (result.selected + step) % 8;
			const int current     = result.labels[row];
			const int target      = row;
			const int right_steps = (target - current + 8) % 8;
			const int left_steps  = (current - target + 8) % 8;
			const WORD key        = right_steps <= left_steps ? 'D' : 'A';
			const int count       = std::min(right_steps, left_steps);
			for (int i = 0; i < count; ++i)
			{
				plan_.keys.push_back(key);
			}
			if (step != last_required_step)
			{
				plan_.keys.push_back('S');
			}
		}
		return plan_;
	}

	void sort_fingerprint::set_behavior(const char* code)
	{
		if (m_sink && m_last_behavior != code)
		{
			m_last_behavior = code;
			m_sink->set_behavior(code);
		}
	}

	void sort_fingerprint::publish_overlay(const core::frame& f, const roi_result& result, bool include_plan)
	{
		if (!m_overlay || !m_preferences || !m_preferences->overlay_enabled())
		{
			return;
		}
		std::vector<core::overlay_primitive> primitives;
		const double sx = f.to_screen_x > 0.0 ? f.to_screen_x : 1.0;
		const double sy = f.to_screen_y > 0.0 ? f.to_screen_y : 1.0;
		for (int row = 0; row < 8; ++row)
		{
			const rect& r = result.frames[row];
			int clicks    = 0;
			if (include_plan)
			{
				const int right_clicks = (row - result.labels[row] + 8) % 8;
				const int left_clicks  = (result.labels[row] - row + 8) % 8;
				clicks                 = std::min(right_clicks, left_clicks);
			}
			const std::uint32_t color = clicks > 0 ? IM_COL32(255, 55, 65, 255) : IM_COL32(24, 174, 255, 255);
			core::overlay_primitive frame_rect;
			frame_rect.kind_     = core::overlay_primitive::kind::rect;
			frame_rect.x1        = static_cast<float>(r.x * sx);
			frame_rect.y1        = static_cast<float>(r.y * sy);
			frame_rect.x2        = static_cast<float>(r.right() * sx);
			frame_rect.y2        = static_cast<float>(r.bottom() * sy);
			frame_rect.color     = color;
			frame_rect.thickness = 2.0f;
			primitives.push_back(frame_rect);

			if (clicks > 0)
			{
				core::overlay_primitive label;
				label.kind_ = core::overlay_primitive::kind::text;
				label.x1    = static_cast<float>((r.x - scaled_px(90)) * sx);
				label.y1    = static_cast<float>((r.y + r.h / 2 - scaled_px(14)) * sy);
				label.color = IM_COL32(245, 248, 252, 255);
				label.text  = std::to_string(clicks) + " clicks";
				primitives.push_back(label);
			}
		}
		m_overlay->publish(std::move(primitives));
	}

	core::detection_result sort_fingerprint::detect_active()
	{
		if (!m_capture)
		{
			return core::detection_result::not_detected;
		}
		const core::frame* f = m_capture->latest_full_frame();
		if (!f)
		{
			return core::detection_result::not_detected;
		}
		try
		{
			const auto headers  = find_header_bars(*f);
			const auto anchors_ = select_anchors(headers, f->width, f->height);
			if (!anchors_ || !anchors_present(*f, *anchors_))
			{
				return core::detection_result::not_detected;
			}
			return is_sort_fingerprint_anchor_layout(*anchors_, f->height) ? core::detection_result::detected : core::detection_result::not_detected;
		}
		catch (...)
		{
			return core::detection_result::not_detected;
		}
	}

	core::session_result sort_fingerprint::run_session()
	{
		reset_for_session();
		if (m_log)
		{
			m_log->log("sort: session start");
		}

		core::frame f;
		auto wait_for_next_frame = [&](std::chrono::steady_clock::time_point frame_started) {
			const auto deadline = frame_started + std::chrono::microseconds(frame_interval_us);
			while (!m_runtime->stop_requested() && std::chrono::steady_clock::now() < deadline)
			{
				const auto remaining = deadline - std::chrono::steady_clock::now();
				if (remaining > std::chrono::milliseconds(2))
				{
					Sleep(1);
				}
				else
				{
					std::this_thread::yield();
				}
			}
		};
		while (!m_runtime->stop_requested())
		{
			++m_frame_count;
			const auto frame_started = std::chrono::steady_clock::now();

			if (!m_capture || !m_capture->capture_frame(f))
			{
				++m_lost_frames;
				if (m_lost_frames >= lost_exit_frames)
				{
					break;
				}
				Sleep(10);
				continue;
			}
			m_lost_frames         = 0;
			m_scale               = analysis_scale(f);
			const HWND foreground = GetForegroundWindow();

			try
			{
				// ---- Phase 1: locate geometry once ----
				if (!m_stored_geometry)
				{
					const auto headers  = find_header_bars(f);
					const auto anchors_ = select_anchors(headers, f.width, f.height);
					if (!anchors_)
					{
						set_behavior("LC"); // locating
						wait_for_next_frame(frame_started);
						continue;
					}
					roi_result located = analyze_roi(f, *anchors_, false);
					m_stored_geometry  = roi_geometry{located.anchors_, located.frames};
					publish_overlay(f, located, false);
					set_behavior("AN"); // analyzing
					if (m_log)
					{
						m_log->log("sort: detected first round; cached ROI geometry");
					}
					wait_for_next_frame(frame_started);
					continue;
				}

				// ---- Phase 2: anchor judgement (time-based, checked every frame) ----
				if (anchors_present(f, m_stored_geometry->anchors_))
				{
					const bool was_absent = m_absent_since.time_since_epoch().count() != 0;
					m_absent_since       = {};
					if (was_absent && m_sent_keys)
					{
						// Anchors came back after a gap = next round.
						m_round_solved_logged = false;
						if (m_log)
						{
							m_log->log("sort: detected next round; reusing cached ROI geometry");
						}
					}
				}
				else
				{
					if (!m_absent_since.time_since_epoch().count())
					{
						m_absent_since = std::chrono::steady_clock::now();
					}
					// Time budget: after any interaction the round transition is
					// buffered; without any it is a fast misdetection exit.  The
					// anchors are re-checked every frame, so a returning anchor
					// resumes immediately - this is not a blind sleep.
					const auto elapsed = std::chrono::steady_clock::now() - m_absent_since;
					const auto budget  = m_sent_keys ? std::chrono::milliseconds(absent_timeout_ms) : std::chrono::milliseconds(absent_misdetect_ms);
					if (elapsed >= budget)
					{
						if (m_log)
						{
							m_log->logf("sort: anchors gone for %lld ms; minigame over", static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()));
						}
						break;
					}
					wait_for_next_frame(frame_started);
					continue;
				}

				// ---- Phase 3: send cooldown scaled by the keys sent ----
				// Re-analysing before the game finished animating the moves
				// yields a mid-animation state and a bogus correction plan, so
				// wait key_count*(hold+gap) + settle margin after every send.
				if (m_last_send_at.time_since_epoch().count())
				{
					const std::uint64_t elapsed_ms = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - m_last_send_at)
					        .count());
					const std::uint64_t cooldown_ms = static_cast<std::uint64_t>(m_last_send_keys) * (key_hold_ms + key_gap_ms) + send_settle_ms;
					if (elapsed_ms < cooldown_ms)
					{
						wait_for_next_frame(frame_started);
						continue;
					}
				}

				// ---- Phase 4: analyse, plan, execute ----
				roi_result result = analyze_stored_roi(f, *m_stored_geometry, false);
				analyze_pieces(f, result);
				const plan plan_ = make_plan(result);
				publish_overlay(f, result, true);

				if (plan_.keys.empty())
				{
					// Round solved: no more keys, wait for the anchors to
					// vanish (next round) or stay gone (minigame over).
					m_sent_keys = true;
					if (!m_round_solved_logged)
					{
						m_round_solved_logged = true;
						if (m_log)
						{
							m_log->log("sort: round complete");
						}
					}
					set_behavior("DN");
					wait_for_next_frame(frame_started);
					continue;
				}

				// Round not solved yet - send keys (or resend after a correction).
				if (m_input && foreground && GetForegroundWindow() == foreground)
				{
					for (WORD key : plan_.keys)
					{
						const WORD vk   = key;
						const WORD scan = static_cast<WORD>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
						const bool ext  = core::scan::is_extended(scan);
						m_input->tap_scan(scan, ext, key_hold_ms, key_gap_ms);
					}
					m_last_send_at   = std::chrono::steady_clock::now();
					m_last_send_keys = static_cast<int>(plan_.keys.size());
					m_sent_keys      = true;
					set_behavior("VF"); // verifying
					if (m_log)
					{
						std::ostringstream line;
						line << "sort: plan, selected row " << (result.selected + 1) << ", keys: ";
						for (WORD key : plan_.keys)
						{
							line << static_cast<char>(key) << ' ';
						}
						m_log->log(line.str().c_str());
					}
				}
				else
				{
					if (m_log)
					{
						m_log->log("sort: foreground changed; dropping plan");
					}
				}
			}
			catch (const std::exception& error)
			{
				const std::string what = error.what();
				const auto now         = std::chrono::steady_clock::now();
				if (what != m_last_error || now - m_last_error_time >= std::chrono::seconds(2))
				{
					if (m_log)
					{
						std::string message = "sort: ROI not stable: ";
						message.append(what);
						m_log->log(message.c_str());
					}
					m_last_error      = what;
					m_last_error_time = now;
				}
			}
			wait_for_next_frame(frame_started);
		}

		hide_overlay();
		set_behavior("ID");
		if (m_log)
		{
			m_log->logf("sort: session end (stop=%d frame=%d)", m_runtime->stop_requested() ? 1 : 0, m_frame_count);
		}
		return m_runtime->stop_requested() ? core::session_result::stopped : core::session_result::completed;
	}

	void sort_fingerprint::hide_overlay()
	{
		if (m_overlay)
		{
			m_overlay->clear();
		}
	}

	void sort_fingerprint::reset_for_session()
	{
		m_frame_count = 0;
		m_lost_frames = 0;
		m_scale       = 1.0;
		m_stored_geometry.reset();
		m_sent_keys            = false;
		m_absent_since         = {};
		m_round_solved_logged  = false;
		m_last_send_at        = {};
		m_last_send_keys      = 0;
		m_last_error.clear();
		m_last_error_time = {};
		m_last_behavior.clear();
	}
} // namespace cbr::activities
