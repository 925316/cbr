#pragma once

#include "core/activity.hpp"
#include "core/activity_context.hpp"
#include "core/frame.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>
#include <windows.h>

namespace cbr::activities
{
	// Sort fingerprint: 8 fragment slots are sorted by moving them with A/D
	// keys and confirming with S. Three green header bars (top/left/right)
	// anchor the layout. Each slot's ridge pattern is compared to the target
	// fingerprint region via Dice similarity on packed bitmasks.
	class sort_fingerprint : public core::activity
	{
	public:
		explicit sort_fingerprint(core::activity_context context);

		core::detection_result detect_active() override;
		core::session_result run_session() override;
		void hide_overlay() override;
		const char* category_code() const override
		{
			return "FC";
		}

	private:
		// ---- constants ----
		static constexpr int compare_w                    = 120;
		static constexpr int compare_h                    = 24;
		static constexpr int packed_words_per_row         = (compare_w + 63) / 64; // 2
		static constexpr int shift_step                   = 4;
		static constexpr int key_hold_ms                  = 20;
		static constexpr int key_gap_ms                   = 30;
		static constexpr int send_settle_ms               = 400; // extra margin after the last key of a plan
		static constexpr int frame_interval_us            = 16667;
		static constexpr int normalize_piece_w            = 256;
		static constexpr int normalize_piece_h            = 56;
		static constexpr int normalize_hash_w             = 64;
		static constexpr int normalize_hash_h             = 96;
		static constexpr int hash_block_w                 = 8;
		static constexpr int hash_block_h                 = 12;
		static constexpr int hash_pixels_per_block        = 11;
		static constexpr int lost_exit_frames               = 8;   // capture failure exit
		static constexpr int absent_timeout_ms              = 5000; // anchors gone this long without return = minigame over (round transition buffer)
		static constexpr int absent_misdetect_ms            = 400;  // no interaction yet: short buffer for false detection
		static constexpr double reference_height            = 1080.0;
		// ---- internal types ----
		struct rect
		{
			int x = 0, y = 0, w = 0, h = 0;
			int right() const
			{
				return x + w;
			}
			int bottom() const
			{
				return y + h;
			}
			int cx() const
			{
				return x + w / 2;
			}
			int cy() const
			{
				return y + h / 2;
			}
		};

		struct binary_mask
		{
			int w = 0;
			int h = 0;
			std::vector<std::uint8_t> data;
			std::uint8_t at(int px, int py) const
			{
				return data[static_cast<std::size_t>(py) * w + px];
			}
			std::uint8_t& at(int px, int py)
			{
				return data[static_cast<std::size_t>(py) * w + px];
			}
		};

		struct anchors
		{
			rect top;
			rect left;
			rect right;
		};

		struct roi_geometry
		{
			anchors anchors_;
			std::array<rect, 8> frames;
		};

		struct roi_result
		{
			anchors anchors_;
			std::array<rect, 8> frames;
			rect target_rect;
			binary_mask target_mask;
			int selected = 0;
			std::array<int, 8> labels{};
			std::array<double, 8> confidence{};
			std::uint64_t target_hash = 0;
		};

		struct plan
		{
			std::vector<WORD> keys;
			std::array<int, 8> labels{};
			int selected = 0;
		};

		struct packed_mask
		{
			std::array<std::uint64_t, compare_h * packed_words_per_row> words{};
		};

		struct target_candidate
		{
			int label = 0;
			std::array<packed_mask, 5> shifted;
		};

		// ---- visual detection ----
		std::vector<rect> dedupe_rects(std::vector<rect> input, int tolerance);
		std::vector<rect> find_header_bars(const core::frame& f);
		std::optional<anchors> select_anchors(const std::vector<rect>& headers, int sw, int sh);
		double green_fill_ratio(const core::frame& f, const rect& r);
		bool anchors_present(const core::frame& f, const anchors& a);
		bool is_sort_fingerprint_anchor_layout(const anchors& a, int screen_h);

		std::vector<rect> find_fragment_frames(const core::frame& f, const rect& header);
		std::optional<std::array<rect, 8>> select_eight_frames(const std::vector<rect>& candidates, const rect& header);

		int find_selected(const core::frame& f, const std::array<rect, 8>& frames);
		std::pair<rect, binary_mask> find_target(const core::frame& f, const rect& header, const std::array<rect, 8>& frames);

		// ---- fingerprint matching ----
		int otsu_threshold(const std::array<int, 256>& histogram, int total);
		binary_mask extract_piece(const core::frame& f, const rect& r, bool selected);
		binary_mask normalize(const binary_mask& source, int out_w, int out_h);
		binary_mask resize_full(const binary_mask& source, int out_w, int out_h);

		packed_mask pack_mask(const binary_mask& source, int shift_x = 0);
		int popcount64(std::uint64_t value);
		std::vector<target_candidate> build_target_candidates(const binary_mask& target);
		std::array<double, 8> sliding_scores(const binary_mask& piece, const std::vector<target_candidate>& candidates, double valid_fraction);

		std::uint64_t fingerprint_hash(const binary_mask& target);
		int hash_distance(std::uint64_t a, std::uint64_t b);

		void analyze_pieces(const core::frame& f, roi_result& result);
		roi_result analyze_stored_roi(const core::frame& f, const roi_geometry& geometry, bool include_piece_analysis);
		roi_result analyze_roi(const core::frame& f, const anchors& a, bool include_piece_analysis);

		plan make_plan(const roi_result& result);

		// ---- helpers ----
		double analysis_scale(const core::frame& f) const;
		int scaled_px(double value, double scale) const;
		int scaled_px(double value) const;
		void publish_overlay(const core::frame& f, const roi_result& result, bool include_plan);
		void set_behavior(const char* code);
		void reset_for_session();

		// ---- dependency injection ----
		core::screen_capture* m_capture          = nullptr;
		core::runtime_control* m_runtime         = nullptr;
		core::overlay_preferences* m_preferences = nullptr;
		core::logger* m_log                      = nullptr;
		core::status_sink* m_sink                = nullptr;
		core::overlay_state_store* m_overlay     = nullptr;
		core::input_simulator* m_input           = nullptr;

		// ---- session state ----
		int m_frame_count = 0;
		int m_lost_frames = 0; // consecutive capture failures
		double m_scale    = 1.0;
		std::optional<roi_geometry> m_stored_geometry;

		// Consecutive-judgement state.  After a plan is sent, analysis stops
		// until the send cooldown elapses (prevents re-planning during animation).
		// A round is solved when the plan comes back empty; the module then
		// waits for the anchors to vanish (next round transition) or stay gone
		// past a time budget (minigame over).  Every frame checks the anchors,
		// so a returning anchor resumes immediately.
		bool m_sent_keys           = false;                     // any plan sent OR a round solved this session
		std::chrono::steady_clock::time_point m_absent_since{}; // anchors first missing; timeout measured from here
		bool m_round_solved_logged = false;                     // avoid spamming "round complete" log
		std::chrono::steady_clock::time_point m_last_send_at{}; // send cooldown
		int m_last_send_keys = 0;                               // keys in the last sent plan (cooldown length)

		std::string m_last_error;
		std::chrono::steady_clock::time_point m_last_error_time{};
		std::string m_last_behavior;
	};
} // namespace cbr::activities
