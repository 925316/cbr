#pragma once

#include <string>
#include <windows.h>

namespace cbr::core
{
	// Worker -> UI short status text channel. The worker never touches the UI
	// thread state directly; it posts a heap payload to the UI thread queue.
	class status_sink
	{
	public:
		virtual ~status_sink()                    = default;
		virtual void set_status(std::string text) = 0;
	};

	// Adapts worker status updates into WM_APP+1 messages posted to the UI
	// thread queue (PostThreadMessageW). The UI thread drains them and writes
	// the shared HUD state.
	class dispatcher : public status_sink
	{
	public:
		dispatcher()                             = default;
		dispatcher(const dispatcher&)            = delete;
		dispatcher& operator=(const dispatcher&) = delete;

		void set_ui_thread_id(DWORD thread_id);                   // UI thread, before the worker starts
		void set_status(std::string text) override;               // worker thread
		void handle_status_message(WPARAM wparam, LPARAM lparam); // UI thread, WM_APP+1 handler
		std::string take_status();                                // UI thread, drains the latest status
		bool has_status() const;                                  // UI thread

		static constexpr UINT status_message = WM_APP + 1; // owned exclusively by status_sink

	private:
		DWORD m_ui_thread_id = 0; // set by set_ui_thread_id before the worker starts
		std::string m_status;     // UI-thread-owned shared state
		bool m_has_status = false;
	};
}
