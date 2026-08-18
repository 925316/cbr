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

	class activity
	{
	public:
		virtual ~activity() = default;

		virtual detection_result detect_active()  = 0;
		virtual session_result run_session()      = 0;
		virtual void hide_overlay()               = 0;
		virtual const char* category_code() const = 0;
	};
}
