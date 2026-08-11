#pragma once

#include "activities/common/geometry.hpp"
#include "core/activity.hpp"
#include "core/activity_context.hpp"
#include "core/frame.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <vector>
#include <windows.h>

namespace cbr::activities
{
	// Flashing (Signal Repeater): a 5x6 grid of blue circular nodes flashes a
	// sequence; the player replays it column by column with the arrow keys and
	// Enter. The module locks the grid pose, reads which cells light up per
	// frame, locks the repeated pattern, then drives the input automatically.
	class flashing : public core::activity
	{
	public:
		explicit flashing(core::activity_context context);

		core::detection_result detect_active() override;
		core::session_result run_session() override;
		void hide_overlay() override;

	private:
		static constexpr int grid_rows  = 5;
		static constexpr int grid_cols  = 6;
		static constexpr int grid_cells = grid_rows * grid_cols;

		// A grid circle; center + radius in LOCK frame space (the full-frame
		// capture that ran detect_circles). Overlay converts via lock scale.
		struct circle
		{
			int x     = 0;
			int y     = 0;
			int r     = 0;
			int score = 0;
		};

		// A white title bar found by find_white_bars (frame coordinates).
		struct white_bar
		{
			cbr::common::rect rect;
			int score = 0;
		};

		// ---- page recognition (8.5) ----
		std::vector<white_bar> find_white_bars(const core::frame& f);
		white_bar find_signal_repeater_bar(const std::vector<white_bar>& bars, int frame_h) const;
		bool analyze_activity_page(const std::vector<white_bar>& bars, const white_bar& signal, int frame_h) const;
		white_bar find_decoded_digits_bar(const std::vector<white_bar>& bars, const white_bar& signal) const;

		// ---- circle detection (8.4) ----
		int edge_score_at(const core::frame& f, int x, int y) const;
		int circle_edge_score(const core::frame& f, int cx, int cy, int r) const;
		circle refine_circle_by_edge(const core::frame& f, int seed_cx, int seed_cy, int seed_r, int radius_slack, int half_wx, int half_wy) const;
		bool detect_circles(const core::frame& f, int roi_x, int roi_y, int roi_w, int roi_h);

		// ---- level detection (8.6) ----
		bool find_level_block(const core::frame& f, cbr::common::rect& out) const;
		bool find_level_focus_frame(const core::frame& f, const cbr::common::rect& block, cbr::common::rect& out) const;
		int detect_level_slot(const cbr::common::rect& block, const cbr::common::rect& focus) const;
		void update_observed_level_slot(int slot);

		// ---- session helpers ----
		bool is_activity_visible();
		bool auto_locate_roi();
		bool capture_roi(core::frame& f) const;
		void update_pattern(const core::frame& f);
		void update_selection(const core::frame& f);
		bool update_level(const core::frame& f); // true when the level slot advanced
		void accumulate_flash();
		void record_completed_flash(std::uint32_t p);
		void tick_auto_input();
		void press_scan_code(WORD scan, bool extended);
		void publish_overlay();
		void iterate();
		void reset_for_session();
	void clear_level_state();
		bool tick_level(); // true when a level switch cleared the level state

		// ---- scaling / coordinate conversion ----
		double analysis_scale(const core::frame& f) const;
		int scaled_px(double value, double scale) const;
		int to_local_x(const core::frame& f, int lock_x) const;
		int to_local_y(const core::frame& f, int lock_y) const;
		int lock_size_to_local(double lock_px, const core::frame& f) const;
		int to_lock_x(const core::frame& f, int local_x) const;
		int to_lock_y(const core::frame& f, int local_y) const;
		int lock_size_to_lock(double local_px, const core::frame& f) const;

		// ---- dependencies (injected) ----
		core::screen_capture* m_capture          = nullptr;
		core::runtime_control* m_runtime         = nullptr;
		core::overlay_preferences* m_preferences = nullptr;
		core::logger* m_log                      = nullptr;
		core::status_sink* m_sink                = nullptr;
		core::overlay_state_store* m_overlay     = nullptr;
		core::input_simulator* m_input           = nullptr;

		// ---- geometry (lock frame space) ----
		bool m_circles_ready = false;
		std::array<circle, grid_cells> m_circles{};
		int m_circle_radius = 0;
		cbr::common::rect m_roi{430, 285, 680, 540}; // frame coords of the capture ROI
		cbr::common::rect m_decoded{};               // decoded digits bar (lock coords)
		cbr::common::rect m_level_focus{};           // level focus frame (lock coords)
		bool m_level_focus_hit    = false;           // true when the focus frame was detected this update
		double m_analysis_scale   = 1.0;
		int m_lock_screen_x       = 0;
		int m_lock_screen_y       = 0;
		double m_lock_to_screen_x = 1.0;
		double m_lock_to_screen_y = 1.0;

		// ---- per-session state ----
		int m_frame_count               = 0;
		bool m_activity_visible         = false;
		int m_lost_frames               = 0;
		std::chrono::steady_clock::time_point m_lost_since{}; // first page-miss timestamp
		bool m_completed_any_level      = false;              // at least one round finished
		bool m_submit_page_lost         = false;              // page vanished while awaiting submit result
		std::uint32_t m_current_pattern = 0; // cells lit this frame (bitmask)
		int m_selected_index            = -1;
		int m_selected_stable_frames    = 0;

		// ---- target / replay state ----
		bool m_target_ready         = false;
		std::uint32_t m_target      = 0; // locked pattern to replay
		std::uint32_t m_answer_path = 0;
		bool m_auto_input_enabled   = false;
		int m_pending_verify_col    = -1;
		std::chrono::steady_clock::time_point m_final_submit_at{};
		std::chrono::steady_clock::time_point m_next_input_at{};

		// ---- flash accumulation ----
		std::uint32_t m_last_flash  = 0;
		int m_repeat_count          = 0;
		std::uint32_t m_flash_union = 0;
		int m_blank_frames          = 0;
		int m_detected_count        = 0;

		// ---- level tracking ----
		int m_level_pending_slot  = 0;
		int m_level_stable_frames = 0;
		int m_level_miss_frames   = 0;
		int m_observed_level_slot = 0;
		int m_last_level_slot     = 0;
	};
}
