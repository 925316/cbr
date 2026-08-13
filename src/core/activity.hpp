#pragma once

namespace cbr::core
{
	enum class detection_result
	{
		not_detected,
		detected,
	};

	enum class session_result
	{
		completed,
		stopped,
		target_lost,
		timed_out,
		failed,
	};

	// Activity interface: no HWND setter, no callback bundle, no thread object.
	class activity
	{
	public:
		virtual ~activity() = default;

		virtual detection_result detect_active() = 0;           // whether the current frame is this minigame
		virtual session_result run_session()     = 0;           // run one full session until done/stopped/timed out
		virtual void hide_overlay()              = 0;           // hide this activity's overlay
		virtual const char* category_code() const = 0;          // HUD category code, two uppercase letters, e.g. "SR"
	};
}
