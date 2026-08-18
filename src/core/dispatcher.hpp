#pragma once

#include <string>
#include <windows.h>

namespace cbr::core
{
	// Two lanes share WM_APP+1: category (wparam=0), behavior (wparam=1).
	class status_sink
	{
	public:
		virtual ~status_sink()                      = default;
		virtual void set_status(std::string text)   = 0;
		virtual void set_behavior(std::string text) = 0;
	};

	// Worker calls set_status/set_behavior; everything else runs on the UI thread.
	class dispatcher : public status_sink
	{
	public:
		dispatcher()                             = default;
		dispatcher(const dispatcher&)            = delete;
		dispatcher& operator=(const dispatcher&) = delete;

		void set_ui_thread_id(DWORD thread_id); // before the worker starts
		void set_status(std::string text) override;
		void set_behavior(std::string text) override;
		void handle_status_message(WPARAM wparam, LPARAM lparam);
		std::string take_status();
		std::string take_behavior();
		bool has_status() const;

		static constexpr UINT status_message = WM_APP + 1; // claimed exclusively here

	private:
		DWORD m_ui_thread_id = 0;
		std::string m_status;
		std::string m_behavior;
	};
}
