#pragma once

#include <d3d11.h>
#include <dcomp.h>
#include <windows.h>

struct ImFont;
struct ImGuiContext;
struct IDXGISwapChain1;

namespace cbr::core
{
	class logger;
}

namespace cbr::overlay
{
	// One renderer per window; all windows share a single ID3D11Device created by the root.
	class renderer
	{
	public:
		explicit renderer(ID3D11Device* device, core::logger* logger = nullptr);
		renderer(const renderer&)            = delete;
		renderer& operator=(const renderer&) = delete;
		~renderer();

		bool init(HWND hwnd, int width, int height);
		void begin_frame();
		void render();
		void present_clear();
		void resize_buffers(int width, int height);
		void shutdown();

		// Forward a Win32 input message to imgui; returns true when imgui consumed it.
		bool wnd_proc(UINT message, WPARAM wparam, LPARAM lparam);

		ID3D11DeviceContext* context() const;
		ImGuiContext* imgui_context() const;
		HWND hwnd() const
		{
			return m_hwnd;
		}
		ImFont* status_font() const // always non-null after init
		{
			return m_status_font;
		}
		ImFont* timer_font() const // may alias status_font on failure
		{
			return m_timer_font;
		}

	private:
		bool create_swap_chain(int width, int height);
		void release_swap_chain();
		void logf(const char* format, ...);

		core::logger* m_logger           = nullptr;
		ID3D11Device* m_device           = nullptr;
		ID3D11DeviceContext* m_context   = nullptr;
		IDXGISwapChain1* m_swap_chain    = nullptr;
		IDCompositionDevice* m_dcomp     = nullptr;
		IDCompositionTarget* m_dcomp_tgt = nullptr;
		IDCompositionVisual* m_dcomp_vis = nullptr;
		ID3D11RenderTargetView* m_rtv    = nullptr;
		ImGuiContext* m_imgui_ctx        = nullptr;
		HWND m_hwnd                      = nullptr;
		ImFont* m_status_font            = nullptr;
		ImFont* m_timer_font             = nullptr;
		int m_width                      = 0;
		int m_height                     = 0;
	};
}
