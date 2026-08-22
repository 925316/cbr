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
	class choose_fingerprint : public core::activity
	{
	public:
		explicit choose_fingerprint(core::activity_context context);

		core::detection_result detect_active() override;
		core::session_result run_session() override;
		void hide_overlay() override;
		const char* category_code() const override
		{
			return "FS";
		}

	private:
		static constexpr int option_count                 = 8;
		static constexpr int frame_delay_ms               = 10;
		static constexpr int submit_hold_ms               = 2000;
		static constexpr int tap_hold_ms                  = 20;
		static constexpr int tap_gap_ms                   = 30;
		static constexpr int lost_exit_frames             = 8;
		static constexpr int lost_exit_after_round_frames = 15;
		static constexpr int locating_scan_interval       = 10;
		static constexpr int retry_submit_ms              = 600;
		static constexpr int layout_check_interval_frames = 10;
		static constexpr int answer_stable_frames         = 1;
		static constexpr int success_confirm_frames       = 2;
		static constexpr int success_error_red_pct        = 20;
		static constexpr int cursor_stable_frames         = 2;
		static constexpr int selected_stable_frames       = 3;
		static constexpr int submit_retry_max             = 3;
		static constexpr int submit_total_timeout_ms      = 12000;
		static constexpr int error_hold_wait_ms           = 2500;
		static constexpr int error_retry_max              = 3;
		static constexpr int settle_required_frames = 3; // kept under one animation-state duration so cyclic pages can still commit
		static constexpr int low_conf_submit_frames = 6; // must fit inside one animation-state window together with settle
		static constexpr double reference_height = 1080.0;

		struct activity_layout
		{
			common::rect title_bar{};
			common::rect components{};
			common::rect signals{};
			common::rect panel{};
		};

		struct binary_mask
		{
			int w = 0;
			int h = 0;
			std::vector<std::uint8_t> data;
		};

		struct gray_patch
		{
			int w = 0;
			int h = 0;
			std::vector<std::uint8_t> data;
		};

		struct feature_map
		{
			int w = 0;
			int h = 0;
			std::vector<float> data;
		};

		struct gradient_set
		{
			feature_map gray; // raw gray
			feature_map gx;   // horizontal gradient
			feature_map gy;   // vertical gradient
			feature_map mag;  // gradient magnitude
			feature_map oc2;  // orientation field cos(2*theta), robust to lighting/contrast/rerender
			feature_map os2;  // orientation field sin(2*theta)
		};

		struct zncc_match
		{
			double score  = -2.0; // top1 peak (fused score)
			double second = -2.0; // second peak (sharpness)
			double top5   = -2.0; // average of top5 peaks
			double top10  = -2.0; // average of top10 peaks
			double unique = 0.0;
			int x         = 0;
			int y         = 0;
			int w         = 0;
			int h         = 0;
		};

		// ---- visual detection ----
		bool detect_activity(const core::frame& f, activity_layout& out);
		bool detect_rois(const core::frame& f, const activity_layout& layout, common::rect& target, std::vector<common::rect>& boxes) const;
		bool detect_component_boxes_by_border(const core::frame& f, const common::rect& cb, const common::rect& panel, std::vector<common::rect>& boxes) const;
		bool is_success_panel_visible(const core::frame& f, const common::rect& panel, int* white_pct_out = nullptr, int* red_pct_out = nullptr) const;
		void analyze_frame(const core::frame& f);
		void mark_states(const core::frame& f);

		// ---- NCC matching ----
		binary_mask binarize_roi(const core::frame& f, const common::rect& roi, bool include_bright) const;
		binary_mask downsample_mask(const binary_mask& src) const;
		void trim_mask(binary_mask& mask) const;
		double match_score(const binary_mask& target, const binary_mask& component, double scale, int* match_x = nullptr, int* match_y = nullptr, int* match_w = nullptr, int* match_h = nullptr, double* overlap_out = nullptr) const;
		gray_patch grayscale_roi(const core::frame& f, const common::rect& r) const;
		gray_patch downsample_gray_mean(const gray_patch& src, int divisor) const;
		gray_patch resize_gray_nearest(const gray_patch& src, int w, int h) const;
		gradient_set compute_gradients(const gray_patch& src) const;
		zncc_match feature_zncc_best(const gradient_set& target, const gradient_set& tmpl, const double* weights, int feature_count) const;
		bool answer_scores(const core::frame& f, const common::rect& target, const std::vector<common::rect>& boxes);
		std::uint64_t fingerprint_hash(const core::frame& f, const common::rect& roi) const;
		int hash_distance(std::uint64_t a, std::uint64_t b) const;

		// ---- automation ----
		// Keys play asynchronously from the session loop, so the screen keeps being analyzed while they run.
		struct queue_step
		{
			WORD scan     = 0;
			bool extended = false;
			bool tab_down = false;
		};

		void plan_and_run_automation();
		void tick_input_queue();
		void cancel_input_queue();
		void append_cursor_moves(int& cur, int target, std::vector<queue_step>& keys);
		void log_plan_gate(const char* reason);
		// Remember a rejected answer so answer_scores never proposes the same set again.
		void record_failed_answer();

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
		int m_dump_seq   = 0;
		int m_dump_event = 0; // pending event trigger: 1=plan, 2=tab down, 3=tab up, 4=success
		std::chrono::steady_clock::time_point m_last_dump_at{};
		void maybe_dump_frame(const core::frame& f);
#endif

		core::screen_capture* m_capture          = nullptr;
		core::runtime_control* m_runtime         = nullptr;
		core::overlay_preferences* m_preferences = nullptr;
		core::logger* m_log                      = nullptr;
		core::status_sink* m_sink                = nullptr;
		core::overlay_state_store* m_overlay     = nullptr;
		core::input_simulator* m_input           = nullptr;

		int m_frame_count      = 0;
		int m_lost_frames      = 0;
		bool m_visible         = false;
		bool m_success_visible = false;
		double m_scale         = 1.0;
		activity_layout m_layout{};
		int m_layout_gate_counter = 0;
		common::rect m_target{};
		std::array<common::rect, option_count> m_match_boxes{};
		std::vector<common::rect> m_boxes{};
		std::array<bool, option_count> m_correct{};
		std::array<bool, option_count> m_selected{};
		int m_cursor_index         = 0; // 1..8 or 0 when unknown
		bool m_cursor_seen         = false;
		int m_cursor_last_index    = 0;
		int m_cursor_stable_frames = 0;
		int m_success_frames       = 0;
		int m_submit_retries       = 0;
		bool m_error_hold          = false;
		std::chrono::steady_clock::time_point m_error_hold_start{};
		int m_error_epochs = 0;
		std::array<std::array<bool, option_count>, option_count> m_failed_sets{};
		int m_failed_set_count = 0;
		std::array<bool, option_count> m_prev_selected{};
		int m_selected_stable_frames = 0;
		bool m_finish_requested      = false;
		int m_logged_cursor_index    = -1;
		int m_logged_cursor_st       = -1;

		std::uint64_t m_target_hash = 0;
		common::rect m_cached_target{};
		int m_cache_frame_w = 0;
		int m_cache_frame_h = 0;
		bool m_cache_valid  = false;
		std::chrono::steady_clock::time_point m_last_score_log_at{};

		bool m_submitted             = false;
		std::uint64_t m_planned_hash = 0;
		std::array<bool, option_count> m_planned_selected{};
		std::array<bool, option_count> m_planned_answer{};
		bool m_tab_held             = false;
		int m_answer_stable         = 0;
		std::uint64_t m_settle_hash = 0;
		int m_settle_frames         = 0;
		std::array<int, option_count> m_low_conf_rank{};
		int m_low_conf_frames = 0;
		std::chrono::steady_clock::time_point m_last_submit_at{};
		bool m_submit_epoch_active = false;
		std::chrono::steady_clock::time_point m_submit_epoch_start{};
		std::chrono::steady_clock::time_point m_last_gate_log_at{};

		std::vector<queue_step> m_key_queue{};
		std::size_t m_queue_pos = 0;
		bool m_tab_queued       = false;
		std::chrono::steady_clock::time_point m_step_start{};
		bool m_completed_any_level = false;
	};
}
