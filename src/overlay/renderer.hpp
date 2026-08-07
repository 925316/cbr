#pragma once

#include <windows.h>
#include <d3d11.h>
#include <dcomp.h>

struct ImFont;
struct ImGuiContext;
struct IDXGISwapChain1;

namespace cbr::core
{
	class logger;
}

namespace cbr::overlay
{
	// One renderer per window: owns the D3D11 swap chain, its own imgui context
	// and both backends. All windows share a single ID3D11Device created by the root.
	class renderer
	{
	public:
		explicit renderer(ID3D11Device* device, cbr::core::logger* logger = nullptr);
		renderer(const renderer&)            = delete;
		renderer& operator=(const renderer&) = delete;
		~renderer();

		bool init(HWND hwnd, int width, int height); // create swap chain + imgui backends
		void begin_frame();                          // NewFrame x3 (current context)
		void render();                               // ImGui::Render + RenderDrawData + Present
		void present_clear();                        // clear the swap chain fully transparent + Present
		void resize_buffers(int width, int height);  // recreate RTV after a window resize
		void shutdown();

		// Forward a Win32 input message to imgui. Returns true when imgui consumed it.
		bool wnd_proc(UINT message, WPARAM wparam, LPARAM lparam);

		ID3D11DeviceContext* context() const; // for setting the render target before Present
		ImGuiContext* imgui_context() const;
		HWND hwnd() const
		{
			return m_hwnd;
		}
		ImFont* status_font() const // 18px status face; always non-null after init
		{
			return m_status_font;
		}
		ImFont* timer_font() const // 32px timer face; may alias status_font on failure
		{
			return m_timer_font;
		}

	private:
		bool create_swap_chain(int width, int height);
		void release_swap_chain();
		void logf(const char* format, ...);

		cbr::core::logger* m_logger        = nullptr;
		ID3D11Device* m_device             = nullptr;
		ID3D11DeviceContext* m_context     = nullptr;
		IDXGISwapChain1* m_swap_chain      = nullptr;
		IDCompositionDevice* m_dcomp       = nullptr;
		IDCompositionTarget* m_dcomp_tgt   = nullptr;
		IDCompositionVisual* m_dcomp_vis   = nullptr;
		ID3D11RenderTargetView* m_rtv      = nullptr;
		ImGuiContext* m_imgui_ctx          = nullptr;
		HWND m_hwnd                        = nullptr;
		ImFont* m_status_font          = nullptr;
		ImFont* m_timer_font           = nullptr;
		int m_width                        = 0;
		int m_height                       = 0;
	};
}
