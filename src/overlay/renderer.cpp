#include "overlay/renderer.hpp"

#include "core/logger.hpp"

#include <dxgi1_2.h>
#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>

// imgui deliberately hides this behind #if 0 in the header; forward declare it.
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);
namespace cbr::overlay
{
	renderer::renderer(ID3D11Device* device, core::logger* logger) :
	    m_logger(logger),
	    m_device(device)
	{
	}

	renderer::~renderer()
	{
		shutdown();
	}

	bool renderer::init(HWND hwnd, int width, int height)
	{
		m_hwnd   = hwnd;
		m_width  = width;
		m_height = height;

		m_device->GetImmediateContext(&m_context); // returns void; cannot fail
		if (!create_swap_chain(width, height))
		{
			if (m_logger)
			{
				m_logger->logf("renderer: swap chain creation failed");
			}
			// No imgui context exists yet; shutdown() only unwinds the device context acquired above.
			shutdown();
			return false;
		}

		m_imgui_ctx = ImGui::CreateContext();
		ImGui::SetCurrentContext(m_imgui_ctx);
		ImGuiIO& io    = ImGui::GetIO();
		io.IniFilename = nullptr; // never persist window state to disk

		m_status_font = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\consolab.ttf", 18.0f);
		if (!m_status_font)
		{
			if (m_logger)
			{
				m_logger->logf("renderer: consolab.ttf 18px failed to load; falling back to the imgui default font");
			}
			m_status_font = io.Fonts->AddFontDefault();
		}

		m_timer_font = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\consolab.ttf", 32.0f);
		if (!m_timer_font)
		{
			if (m_logger)
			{
				m_logger->logf("renderer: consolab.ttf 32px failed to load; reusing the status font");
			}
			m_timer_font = m_status_font;
		}

		// Build the atlas up front so a build failure is logged here instead
		// of silently surfacing later as blank text.
		if (!io.Fonts->Build())
		{
			if (m_logger)
			{
				m_logger->logf("renderer: font atlas build failed");
			}
		}
		const size_t status_glyphs = m_status_font ? m_status_font->Glyphs.size() : 0;
		const size_t timer_glyphs  = m_timer_font && m_timer_font != m_status_font ? m_timer_font->Glyphs.size() : 0;
		if (m_logger)
		{
			m_logger->logf("renderer: fonts=%zu configs=%zu atlas=%dx%d glyphs=(%zu,%zu)",
			    io.Fonts->Fonts.size(),
			    io.Fonts->ConfigData.Size,
			    io.Fonts->TexWidth,
			    io.Fonts->TexHeight,
			    status_glyphs,
			    timer_glyphs);
		}

		if (!ImGui_ImplWin32_Init(hwnd) || !ImGui_ImplDX11_Init(m_device, m_context))
		{
			if (m_logger)
			{
				m_logger->logf("renderer: imgui backend init failed");
			}
			shutdown();
			return false;
		}
		return true;
	}

	bool renderer::create_swap_chain(int width, int height)
	{
		IDXGIDevice* dxgi_device = nullptr;
		if (FAILED(m_device->QueryInterface(IID_PPV_ARGS(&dxgi_device))))
		{
			if (m_logger)
			{
				m_logger->logf("renderer: QueryInterface(IDXGIDevice) failed");
			}
			return false;
		}
		IDXGIAdapter* adapter = nullptr;
		if (FAILED(dxgi_device->GetAdapter(&adapter)))
		{
			if (m_logger)
			{
				m_logger->logf("renderer: GetAdapter failed");
			}
			dxgi_device->Release();
			return false;
		}
		IDXGIFactory2* factory = nullptr;
		if (FAILED(adapter->GetParent(IID_PPV_ARGS(&factory))))
		{
			if (m_logger)
			{
				m_logger->logf("renderer: GetParent(IDXGIFactory2) failed");
			}
			adapter->Release();
			dxgi_device->Release();
			return false;
		}
		adapter->Release();

		DXGI_SWAP_CHAIN_DESC1 desc{};
		desc.Width              = static_cast<UINT>(width);
		desc.Height             = static_cast<UINT>(height);
		desc.Format             = DXGI_FORMAT_B8G8R8A8_UNORM;
		desc.Stereo             = FALSE;
		desc.SampleDesc.Count   = 1;
		desc.SampleDesc.Quality = 0;
		desc.BufferUsage        = DXGI_USAGE_RENDER_TARGET_OUTPUT;
		desc.BufferCount        = 2;
		desc.Scaling            = DXGI_SCALING_STRETCH;
		// Per-pixel alpha requires DirectComposition; CreateSwapChainForHwnd rejects PREMULTIPLIED, composition forces the flip model, and flip model needs >= 2 buffers.
		desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
		desc.AlphaMode  = DXGI_ALPHA_MODE_PREMULTIPLIED;
		desc.Flags      = 0;

		HRESULT hr = factory->CreateSwapChainForComposition(m_device, &desc, nullptr, &m_swap_chain);
		factory->Release();
		if (FAILED(hr))
		{
			if (m_logger)
			{
				m_logger->logf("renderer: CreateSwapChainForComposition failed hr=0x%08X", static_cast<unsigned>(hr));
			}
			dxgi_device->Release();
			return false;
		}

		// Bind the swap chain to the window through a DirectComposition
		// visual; this is the only path that keeps per-pixel alpha.
		if (FAILED(DCompositionCreateDevice(dxgi_device, IID_PPV_ARGS(&m_dcomp))))
		{
			if (m_logger)
			{
				m_logger->logf("renderer: DCompositionCreateDevice failed");
			}
			dxgi_device->Release();
			// m_swap_chain was created above: every failure from here on
			// unwinds all members acquired so far via release_swap_chain().
			release_swap_chain();
			return false;
		}
		dxgi_device->Release();

		if (FAILED(m_dcomp->CreateTargetForHwnd(m_hwnd, TRUE, &m_dcomp_tgt)))
		{
			if (m_logger)
			{
				m_logger->logf("renderer: CreateTargetForHwnd failed");
			}
			release_swap_chain();
			return false;
		}
		if (FAILED(m_dcomp->CreateVisual(&m_dcomp_vis)))
		{
			if (m_logger)
			{
				m_logger->logf("renderer: CreateVisual failed");
			}
			release_swap_chain();
			return false;
		}
		if (FAILED(m_dcomp_vis->SetContent(m_swap_chain)))
		{
			if (m_logger)
			{
				m_logger->logf("renderer: visual SetContent failed");
			}
			release_swap_chain();
			return false;
		}
		if (FAILED(m_dcomp_tgt->SetRoot(m_dcomp_vis)))
		{
			if (m_logger)
			{
				m_logger->logf("renderer: target SetRoot failed");
			}
			release_swap_chain();
			return false;
		}
		if (FAILED(m_dcomp->Commit()))
		{
			if (m_logger)
			{
				m_logger->logf("renderer: dcomp Commit failed");
			}
			release_swap_chain();
			return false;
		}

		ID3D11Texture2D* back_buffer = nullptr;
		if (FAILED(m_swap_chain->GetBuffer(0, IID_PPV_ARGS(&back_buffer))))
		{
			if (m_logger)
			{
				m_logger->logf("renderer: GetBuffer failed");
			}
			release_swap_chain();
			return false;
		}
		hr = m_device->CreateRenderTargetView(back_buffer, nullptr, &m_rtv);
		back_buffer->Release();
		if (FAILED(hr))
		{
			if (m_logger)
			{
				m_logger->logf("renderer: CreateRenderTargetView failed hr=0x%08X", static_cast<unsigned>(hr));
			}
			release_swap_chain();
			return false;
		}
		return true;
	}

	void renderer::release_swap_chain()
	{
		if (m_rtv)
		{
			m_rtv->Release();
			m_rtv = nullptr;
		}
		if (m_dcomp_vis)
		{
			m_dcomp_vis->SetContent(nullptr);
			m_dcomp_vis->Release();
			m_dcomp_vis = nullptr;
		}
		if (m_dcomp_tgt)
		{
			m_dcomp_tgt->Release();
			m_dcomp_tgt = nullptr;
		}
		if (m_dcomp)
		{
			m_dcomp->Release();
			m_dcomp = nullptr;
		}
		if (m_swap_chain)
		{
			m_swap_chain->Release();
			m_swap_chain = nullptr;
		}
	}

	void renderer::begin_frame()
	{
		ImGui::SetCurrentContext(m_imgui_ctx);
		ImGui_ImplDX11_NewFrame();
		ImGui_ImplWin32_NewFrame();
		ImGui::NewFrame();
	}

	void renderer::render()
	{
		ImGui::SetCurrentContext(m_imgui_ctx);
		ImGui::Render();
		if (!m_context || !m_rtv || !m_swap_chain)
		{
			// Same guard as present_clear(): a failed ResizeBuffers can leave m_rtv null.
			return;
		}
		m_context->OMSetRenderTargets(1, &m_rtv, nullptr);
		// Clear to fully transparent: DComp hit-tests and blends by alpha, and a dirty buffer shows garbage.
		const float clear_color[4] = {0.0f, 0.0f, 0.0f, 0.0f};
		m_context->ClearRenderTargetView(m_rtv, clear_color);
		ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
		m_swap_chain->Present(1, 0);
	}

	void renderer::present_clear()
	{
		if (!m_context || !m_rtv || !m_swap_chain)
		{
			return;
		}
		// Fully transparent frame: DWM hit-tests the composed alpha, so
		// clearing to (0,0,0,0) makes the whole overlay click-through.
		const float clear_color[4] = {0.0f, 0.0f, 0.0f, 0.0f};
		m_context->OMSetRenderTargets(1, &m_rtv, nullptr);
		m_context->ClearRenderTargetView(m_rtv, clear_color);
		m_swap_chain->Present(1, 0);
	}
	void renderer::resize_buffers(int width, int height)
	{
		if (!m_swap_chain)
		{
			return;
		}
		// Flip model: back buffer 0 must be unreferenced when ResizeBuffers runs;
		// an outstanding RTV makes DXGI fail the call.
		if (m_rtv)
		{
			m_rtv->Release();
			m_rtv = nullptr;
		}
		// BufferCount 0 keeps the existing count; DXGI_FORMAT_UNKNOWN keeps the creation format.
		// On failure the old buffers stay valid; rebuild the RTV against them so render() keeps presenting.
		if (FAILED(m_swap_chain->ResizeBuffers(0, static_cast<UINT>(width), static_cast<UINT>(height), DXGI_FORMAT_UNKNOWN, 0)))
		{
			if (m_logger)
			{
				m_logger->logf("renderer: ResizeBuffers(%d,%d) failed", width, height);
			}
			ID3D11Texture2D* back_buffer = nullptr;
			if (SUCCEEDED(m_swap_chain->GetBuffer(0, IID_PPV_ARGS(&back_buffer))))
			{
				m_device->CreateRenderTargetView(back_buffer, nullptr, &m_rtv);
				back_buffer->Release();
			}
			return;
		}
		m_width  = width;
		m_height = height;
		// Composition visuals auto-stretch to the new swap chain size;
		// commit so the change is picked up by the compositor.
		if (m_dcomp)
		{
			m_dcomp->Commit();
		}
		ID3D11Texture2D* back_buffer = nullptr;
		if (SUCCEEDED(m_swap_chain->GetBuffer(0, IID_PPV_ARGS(&back_buffer))))
		{
			ID3D11RenderTargetView* new_rtv = nullptr;
			if (SUCCEEDED(m_device->CreateRenderTargetView(back_buffer, nullptr, &new_rtv)))
			{
				m_rtv = new_rtv;
			}
			back_buffer->Release();
		}
	}
	void renderer::shutdown()
	{
		if (m_imgui_ctx)
		{
			ImGui::SetCurrentContext(m_imgui_ctx);
			ImGui_ImplDX11_Shutdown();
			ImGui_ImplWin32_Shutdown();
			ImGui::DestroyContext(m_imgui_ctx);
			m_imgui_ctx = nullptr;
		}
		release_swap_chain();
		if (m_context)
		{
			m_context->Release();
			m_context = nullptr;
		}
	}
	bool renderer::wnd_proc(UINT message, WPARAM wparam, LPARAM lparam)
	{
		if (!m_imgui_ctx)
		{
			return false;
		}
		ImGui::SetCurrentContext(m_imgui_ctx);
		return ImGui_ImplWin32_WndProcHandler(m_hwnd, message, wparam, lparam);
	}
}
