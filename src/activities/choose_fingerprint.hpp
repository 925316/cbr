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
	// Fingerprint scanner: pick the 4 of 8 candidate prints that match the
	// target (online NCC scoring, no built-in template library), keyboard only.
	class choose_fingerprint : public core::activity
	{
	public:
		explicit choose_fingerprint(core::activity_context context);

		core::detection_result detect_active() override;
		core::session_result run_session() override;
		void hide_overlay() override;
		const char* category_code() const override
		{
			return "FS"; // HUD category: fingerprint scanner (spec table used A3 as a placeholder)
		}

	private:
		static constexpr int option_count                 = 8;
		static constexpr int frame_delay_ms               = 10;   // main loop frame delay
		static constexpr int submit_hold_ms               = 2000; // hold Tab to submit
		static constexpr int tap_hold_ms                  = 20;   // key hold, fixed
		static constexpr int tap_gap_ms                   = 30;   // key gap, fixed
		static constexpr int lost_exit_frames             = 15;   // consecutive misses before exiting
		static constexpr int lost_exit_after_round_frames = 30;   // fast-frame miss budget once a round was completed
		static constexpr int locating_scan_interval       = 10;   // full capture+scan cadence while the page is gone
		static constexpr int retry_submit_ms              = 600;  // resubmit throttle after a failed submit
		static constexpr int layout_check_interval_frames = 10;   // full-frame gate frequency once the layout is locked
		static constexpr int answer_stable_frames   = 2; // frames the answer must stay unchanged before automation acts
		static constexpr int success_confirm_frames = 2; // frames a success panel must hold before acting
		static constexpr int success_error_red_pct  = 20; // red-dominant probe = game error banner, never success
		static constexpr int cursor_stable_frames   = 2;  // frames the cursor must stay on one slot before planning
		static constexpr int selected_stable_frames = 3; // frames the selected model must stay unchanged before planning
		static constexpr int submit_retry_max = 3;       // resubmits before forcing an answer recompute
		static constexpr int submit_total_timeout_ms = 12000; // a submit that never resolves (finished task page) ends the session
		static constexpr int error_hold_wait_ms = 2500; // hold after an error banner: wait for the banner to clear and the page to settle
		static constexpr int error_retry_max = 3;       // error banners per page before giving up on the round
		static constexpr int settle_required_frames = 5; // consecutive identical target hashes before a read is trusted (skips entry/error animations; MUST stay well under one animation-state duration so a cyclic animation page can still commit)
		static constexpr int low_conf_submit_frames = 6; // identical low-confidence rankings before degrading to commit anyway (bounded by error retries; must fit inside one animation-state window together with settle)
		static constexpr double reference_height = 1080.0;

		static constexpr WORD scan_up     = 0x48; // extended
		static constexpr WORD scan_down   = 0x50; // extended
		static constexpr WORD scan_left   = 0x4B; // extended
		static constexpr WORD scan_right  = 0x4D; // extended
		static constexpr WORD scan_return = 0x1C; // not extended
		static constexpr WORD scan_tab    = 0x0F; // not extended

		// Locked layout of one screen (frame coordinates): the title bar, the
		// component area, the signals strip and the surrounding panel.
		struct activity_layout
		{
			common::rect title_bar{};  // tb: "Fingerprint Scanner" title
			common::rect components{}; // cb: area holding the 8 candidates
			common::rect signals{};    // sb: signal strip below the components
			common::rect panel{};      // p: enclosing panel
			int score = 0;
		};

		// Binarized, possibly downsampled fingerprint mask (0/1 samples).
		struct binary_mask
		{
			int w = 0;
			int h = 0;
			std::vector<std::uint8_t> data;
		};

		// ---- visual detection (9.4-9.6) ----
		bool detect_activity(const core::frame& f, activity_layout& out);
		bool detect_rois(const core::frame& f, const activity_layout& layout, common::rect& target, std::vector<common::rect>& boxes) const;
		bool detect_component_boxes_by_border(const core::frame& f, const common::rect& cb, const common::rect& panel, std::vector<common::rect>& boxes) const;
		bool is_success_panel_visible(const core::frame& f, const common::rect& panel, int* white_pct_out = nullptr, int* red_pct_out = nullptr) const;
		void analyze_frame(const core::frame& f);
		void mark_states(const core::frame& f);

		// ---- NCC matching (9.3) ----
		binary_mask binarize_roi(const core::frame& f, const common::rect& roi, bool include_bright) const;
		binary_mask downsample_mask(const binary_mask& src) const;
		void trim_mask(binary_mask& mask) const;
		double match_score(const binary_mask& target, const binary_mask& component, double scale, int* match_x = nullptr, int* match_y = nullptr, int* match_w = nullptr, int* match_h = nullptr, double* overlap_out = nullptr) const;
		bool answer_scores(const core::frame& f, const common::rect& target, const std::vector<common::rect>& boxes);
		std::uint64_t fingerprint_hash(const core::frame& f, const common::rect& roi) const;
		int hash_distance(std::uint64_t a, std::uint64_t b) const;

		// ---- automation (9.6/9.7) ----
		// One queued key step; taps and Tab are executed asynchronously from
		// the session loop so the screen keeps being analyzed while keys play.
		struct queue_step
		{
			WORD scan     = 0;
			bool extended = false;
			bool tab_down = false; // hold submit_hold_ms then auto release
			bool tab_up   = false;
		};

		void plan_and_run_automation();
		void tick_input_queue();
		void cancel_input_queue();
		void append_cursor_moves(int& cur, int target, std::vector<queue_step>& keys);
		void log_plan_gate(const char* reason);

		// ---- helpers ----
		double analysis_scale(const core::frame& f) const;
		int scaled_px(double value, double scale) const;
		int scaled_px(double value) const;
		int scaled_area(double area) const;
		common::rect pad_rect(const common::rect& r, double fraction) const;
		common::rect inset_rect(const common::rect& r, double fraction) const;
		void publish_overlay(const core::frame& f);
		void set_behavior(const char* code);
		void reset_for_session();
		void clear_answer_cache();

#ifndef NDEBUG
		// ---- debug frame dump ----
		// Phase A: session start trajectory (seq 00..09, ~500ms apart).
		// Phase B: one frame after each automation event (plan/tab/success).
		int m_dump_seq   = 0; // sequence number of the next dumped frame
		int m_dump_event = 0; // pending event trigger: 1=plan, 2=tab down, 3=tab up, 4=success
		std::chrono::steady_clock::time_point m_last_dump_at{};
		void maybe_dump_frame(const core::frame& f);
#endif

		// ---- dependencies (injected) ----
		core::screen_capture* m_capture          = nullptr;
		core::runtime_control* m_runtime         = nullptr;
		core::overlay_preferences* m_preferences = nullptr;
		core::logger* m_log                      = nullptr;
		core::status_sink* m_sink                = nullptr;
		core::overlay_state_store* m_overlay     = nullptr;
		core::input_simulator* m_input           = nullptr;

		// ---- per-session state ----
		int m_frame_count      = 0;
		int m_lost_frames      = 0;
		bool m_visible         = false;
		bool m_success_visible = false;
		double m_scale         = 1.0;
		activity_layout m_layout{};
		int m_layout_gate_counter = 0;                          // frames since the last full-frame layout gate
		common::rect m_target{};                                // extrapolated target region (frame coords)
		std::array<common::rect, option_count> m_match_boxes{}; // best-match window of each slot inside the target (frame coords)
		std::vector<common::rect> m_boxes{};                    // 8 slots, row-major, index 0..7
		std::array<bool, option_count> m_correct{};             // desired selected state per slot
		std::array<bool, option_count> m_selected{};            // current selected state per slot
		int m_cursor_index         = 0;                         // 1..8 or 0 when unknown
		bool m_cursor_seen         = false;
		int m_cursor_last_index    = 0;     // previous frame's cursor slot
		int m_cursor_stable_frames = 0;     // consecutive frames on the same slot
		int m_success_frames       = 0;     // consecutive confirmed success frames
		int m_submit_retries       = 0;     // consecutive resubmits on the same target hash
		bool m_error_hold          = false; // waiting out a game error banner (no input until it clears)
		std::chrono::steady_clock::time_point m_error_hold_start{}; // when the current error hold began
		int m_error_epochs = 0;                                     // error banners seen on the current page
		std::array<std::array<bool, option_count>, option_count> m_failed_sets{}; // top-4 sets the game rejected this round
		int m_failed_set_count = 0; // number of rejected sets recorded
		std::array<bool, option_count> m_prev_selected{};           // selected model of the previous frame
		int m_selected_stable_frames = 0;     // consecutive frames the selected model stayed unchanged
		bool m_finish_requested      = false; // set when a stuck page must end the session
		int m_logged_cursor_index    = -1;    // last logged cursor slot (log throttling)
		int m_logged_cursor_st       = -1;    // last logged stability milestone (log throttling)

		// ---- answer cache ----
		std::uint64_t m_target_hash = 0;
		common::rect m_cached_target{};
		int m_cache_frame_w = 0;
		int m_cache_frame_h = 0;
		bool m_cache_valid  = false;
		std::chrono::steady_clock::time_point m_last_score_log_at{}; // scored-rejection log throttle (target not visible / weak answer spam)

		// ---- automation state ----
		bool m_submitted             = false;
		std::uint64_t m_planned_hash = 0;
		std::array<bool, option_count> m_planned_selected{}; // selected model when the current plan was built
		std::array<bool, option_count> m_planned_answer{};   // answer bits the current plan submits (for failed-set exclusion)
		bool m_tab_held     = false;
		int m_answer_stable = 0; // frames the answer has stayed unchanged
	std::uint64_t m_settle_hash = 0;      // last target hash observed by the still-frame gate
	int m_settle_frames = 0;              // consecutive frames the target hash was identical
	std::array<int, option_count> m_low_conf_rank{}; // last low-confidence ranking (descending slot ids)
	int m_low_conf_frames = 0;            // consecutive frames the low-confidence ranking was identical
		std::chrono::steady_clock::time_point m_last_submit_at{};
		bool m_submit_epoch_active = false; // a submit epoch is running (first submit of this round not yet resolved by the game)
		std::chrono::steady_clock::time_point m_submit_epoch_start{}; // when the current unresolved submit epoch began (never refreshed by resubmits, so a frozen game hits submit_total_timeout_ms instead of resubmitting forever)
		std::chrono::steady_clock::time_point m_last_gate_log_at{}; // plan gate log throttle

		std::vector<queue_step> m_key_queue{};
		std::size_t m_queue_pos = 0;                          // next unplayed step
		bool m_tab_queued       = false;                      // a tab_down step is currently held
		std::chrono::steady_clock::time_point m_step_start{}; // when the current step began
		bool m_completed_any_level = false;                   // at least one round finished
	};
}
