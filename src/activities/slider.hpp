#pragma once

#include "activities/common/geometry.hpp"
#include "core/activity.hpp"
#include "core/activity_context.hpp"
#include "core/frame.hpp"

#include <chrono>
#include <cstdint>
#include <vector>

namespace cbr::activities
{
	// Slider: a red bar sweeps across a row of white slots; a yellow gap on the
	// active slot is the alignment target. Pure vision + a single Enter press.
	class slider : public core::activity
	{
	public:
		explicit slider(core::activity_context context);

		core::detection_result detect_active() override;
		core::session_result run_session() override;
		void hide_overlay() override;

	private:
		// ---- analysis geometry (frame coordinates) ----
		struct slot_model
		{
			int x1           = 0;
			int x2           = 0;
			int gap_center_y = 0;
			int score        = 0;
		};

		struct yellow_measure
		{
			int center_y = 0;
			int score    = 0;
		};

		struct track_sample
		{
			std::chrono::steady_clock::time_point t;
			double error = 0.0;
		};

		// ---- layout detection (7.4) ----
		bool locate_red_bar(const core::frame& f);
		std::vector<cbr::common::rect> locate_white_bars(const core::frame& f);
		bool build_search_cells(const std::vector<cbr::common::rect>& bars);
		yellow_measure measure_yellow_gap_for_bar(const core::frame& f, const slot_model& bar);

		// ---- frame analysis ----
		bool analyze_frame(const core::frame& f);
		bool analyze_locked_geometry(const core::frame& f);

		// ---- tracking / prediction (7.5) ----
		double edge_trigger_error(double velocity, int gap_center_y) const;
		double estimate_edge_trigger_time(double edge_error, double velocity) const;
		void add_track_sample(double error);
		double estimate_velocity() const;
		bool is_moving() const;
		bool is_usable_timing(double seconds) const;

		// ---- input / overlay (7.7) ----
		void press_enter();
		void publish_overlay(const core::frame& f);

		// ---- scaling (7.8) ----
		double analysis_scale(const core::frame& f) const;
		int scaled_px(double value, double scale) const;

		// ---- session state ----
		bool process_frame(const core::frame& f, bool& out_done);

		core::screen_capture* m_capture          = nullptr;
		core::runtime_control* m_runtime         = nullptr;
		core::overlay_preferences* m_preferences = nullptr;
		core::logger* m_log                      = nullptr;
		core::status_sink* m_sink                = nullptr;
		core::overlay_state_store* m_overlay     = nullptr;
		core::input_simulator* m_input           = nullptr;

		// ---- geometry lock ----
		bool m_geometry_locked = false;
		cbr::common::rect m_red{};
		std::vector<slot_model> m_slots; // up to 8, sorted by x
		double m_analysis_scale = 1.0;

		// ---- tracking ----
		std::vector<track_sample> m_history; // capped at 32

		double m_velocity = 0.0;

		double m_velocity_prior = 0.0; // last bar's signed speed; reused on cold start

		double m_worker_frame_ms = 8.0; // last worker capture cadence; lead source (7.6)

		// ---- end-to-end latency calibration (session observability) ----
		// Measured as press -> next bar visible; used only for hit/miss accounting
		// and logs. The press lead comes from m_worker_frame_ms (7.6), NOT this.

		double m_latency_seconds = 0.060; // default 60ms; slow EMA after each press

		int m_latency_sample_count = 0; // 0 = not yet calibrated

		int m_pending_press_bar = -1; // bar pressed; waiting for bar+1 to confirm

		std::chrono::steady_clock::time_point m_press_started_at{}; // when Enter was sent

		// ---- deferred one-shot press (mirror of the old project's QueueImmediate) ----
		bool m_press_scheduled = false;
		std::chrono::steady_clock::time_point m_press_at{}; // absolute fire time

		// ---- hit/miss accounting (session observability) ----
		int m_press_hits   = 0;
		int m_press_misses = 0;
		#ifndef NDEBUG
		// ---- debug frame dump (5s trajectory, ~500ms apart) ----
		int m_dump_seq = 0;
		std::chrono::steady_clock::time_point m_last_dump_at{};
		void maybe_dump_frame(const core::frame& f);
		#endif

		// ---- focused capture (7.4/7.6: only grab the tracking region once locked) ----
		bool m_has_tracking_region = false;  // valid while geometry is locked
		cbr::common::rect m_tracking_region; // frame coordinates, rebuilt when slots move
		// Lock baseline: geometry is stored in the frame space of the locking capture.
		// When we later capture a sub-region, its frame origin moves; these allow
		// converting locked coords into the current sub-frame (AGENTS 4.6/7.4).
		int m_lock_screen_x       = 0;
		int m_lock_screen_y       = 0;
		int m_lock_frame_w        = 0;
		int m_lock_frame_h        = 0;
		double m_lock_to_screen_x = 1.0;
		double m_lock_to_screen_y = 1.0;
		int to_local_x(const core::frame& f, int full_x) const;
		int to_local_y(const core::frame& f, int full_y) const;
		int to_full_y(const core::frame& f, int local_y) const;
		int to_screen_x_from_lock(int full_x) const;
		int to_screen_y_from_lock(int full_y) const;
		void build_tracking_region(const core::frame& f);

		// ---- state machine ----
		int m_active_index            = -1; // slot with the yellow gap this frame (-1 none)
		int m_expected_index          = 0;  // next slot we expect the gap on
		int m_last_yellow_index       = -1; // last slot that carried the gap
		int m_miss_frames             = 0;
		bool m_finish_pending_after_8 = false;
		std::chrono::steady_clock::time_point m_finish_pending_at{};
		std::chrono::steady_clock::time_point m_search_started_at{};
		std::chrono::steady_clock::time_point m_last_press_at{};
		std::chrono::steady_clock::time_point m_last_capture_done{};
		bool m_had_first_capture = false;
		bool m_ever_found_yellow = false; // 10s first-search timeout applies only before the first find
	};
}
