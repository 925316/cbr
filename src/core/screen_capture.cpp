#include "core/screen_capture.hpp"

#include "core/win32.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <tlhelp32.h>
#include <windows.h>

namespace cbr::core
{
	namespace
	{
		constexpr int reference_height = 1080;

		struct window_search
		{
			const DWORD* pids = nullptr;
			size_t pid_count  = 0;
			HWND best         = nullptr;
			int best_area     = 0;
			bool has_rect     = false;
			RECT best_rect{};
		};

		BOOL CALLBACK find_window_callback(HWND window, LPARAM lparam)
		{
			auto* search = reinterpret_cast<window_search*>(lparam);

			DWORD pid = 0;
			GetWindowThreadProcessId(window, &pid);

			bool pid_matches = false;
			for (size_t i = 0; i < search->pid_count; ++i)
			{
				if (search->pids[i] == pid)
				{
					pid_matches = true;
					break;
				}
			}
			if (!pid_matches)
			{
				return TRUE;
			}

			if (GetWindow(window, GW_OWNER) != nullptr)
			{
				return TRUE;
			}

			RECT rect{};
			if (!core::read_client_rect(window, rect))
			{
				return TRUE;
			}

			const int area = (rect.right - rect.left) * (rect.bottom - rect.top);
			if (area > search->best_area)
			{
				search->best      = window;
				search->best_area = area;
				search->best_rect = rect;
				search->has_rect  = true;
			}
			return TRUE;
		}

		struct capture_resources
		{
			HDC memory_dc      = nullptr;
			HBITMAP bitmap     = nullptr;
			HBITMAP old_bitmap = nullptr;
			void* pixels       = nullptr;
			int width          = 0;
			int height         = 0;

			void teardown()
			{
				if (old_bitmap)
				{
					SelectObject(memory_dc, old_bitmap);
				}
				if (bitmap)
				{
					DeleteObject(bitmap);
				}
				if (memory_dc)
				{
					DeleteDC(memory_dc);
				}
				old_bitmap = nullptr;
				bitmap     = nullptr;
				memory_dc  = nullptr;
				pixels     = nullptr;
				width      = 0;
				height     = 0;
			}

			~capture_resources()
			{
				teardown();
			}

			bool ensure(int width, int height)
			{
				if (memory_dc && this->width == width && this->height == height)
				{
					return true;
				}

				teardown();

				memory_dc = CreateCompatibleDC(nullptr);
				if (!memory_dc)
				{
					return false;
				}

				BITMAPINFO info{};
				info.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
				info.bmiHeader.biWidth       = width;
				info.bmiHeader.biHeight      = -height;
				info.bmiHeader.biPlanes      = 1;
				info.bmiHeader.biBitCount    = 32;
				info.bmiHeader.biCompression = BI_RGB;

				void* pixels = nullptr;
				bitmap       = CreateDIBSection(memory_dc, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
				if (!bitmap)
				{
					DeleteDC(memory_dc);
					memory_dc = nullptr;
					return false;
				}

				old_bitmap   = static_cast<HBITMAP>(SelectObject(memory_dc, bitmap));
				this->pixels = pixels;
				this->width  = width;
				this->height = height;
				return true;
			}
		};

		thread_local capture_resources t_capture_resources;
	} // namespace

	bool screen_capture::find_target_window()
	{
		clear_target_window();

		HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
		if (snapshot == INVALID_HANDLE_VALUE)
		{
			return false;
		}

		std::vector<DWORD> pids;
		PROCESSENTRY32W entry{};
		entry.dwSize = sizeof(entry);
		if (Process32FirstW(snapshot, &entry))
		{
			do
			{
				if (core::matches_process_exe(entry.szExeFile))
				{
					pids.push_back(entry.th32ProcessID);
				}
			} while (Process32NextW(snapshot, &entry));
		}
		CloseHandle(snapshot);

		if (pids.empty())
		{
			return false;
		}

		window_search search{};
		search.pids      = pids.data();
		search.pid_count = pids.size();
		EnumWindows(find_window_callback, reinterpret_cast<LPARAM>(&search));

		if (!search.has_rect)
		{
			return false;
		}

		m_has_client_rect = true;
		m_client_rect     = search.best_rect;
		return true;
	}

	bool screen_capture::client_rect(RECT& rect) const
	{
		if (!m_has_client_rect)
		{
			return false;
		}
		rect = m_client_rect;
		return true;
	}

	bool screen_capture::capture_frame(frame& out, const RECT* region) const
	{
		return capture_into(out, region, false);
	}

	bool screen_capture::capture_frame_cached() const
	{
		return capture_into(m_latest_full, nullptr, true);
	}

	bool screen_capture::capture_into(frame& out, const RECT* region, bool cache) const
	{
		RECT client{};
		if (!client_rect(client))
		{
			return false;
		}

		RECT source = client;
		if (region)
		{
			RECT intersected{};
			if (!IntersectRect(&intersected, &client, region))
			{
				return false;
			}
			source = intersected;
		}

		const int client_h = client.bottom - client.top;
		const double scale = client_h > reference_height ? static_cast<double>(reference_height) / client_h : 1.0;
		const int source_w = source.right - source.left;
		const int source_h = source.bottom - source.top;
		const int width    = std::max(1, static_cast<int>(std::lround(source_w * scale)));
		const int height   = std::max(1, static_cast<int>(std::lround(source_h * scale)));

		if (!t_capture_resources.ensure(width, height))
		{
			return false;
		}

		HDC screen = GetDC(nullptr);
		if (!screen)
		{
			return false;
		}

		SetStretchBltMode(t_capture_resources.memory_dc, COLORONCOLOR);
		const BOOL ok = StretchBlt(t_capture_resources.memory_dc, 0, 0, width, height, screen, source.left, source.top, source_w, source_h, SRCCOPY);
		ReleaseDC(nullptr, screen);

		if (!ok)
		{
			return false;
		}

		out.screen_x    = source.left;
		out.screen_y    = source.top;
		out.screen_w    = source_w;
		out.screen_h    = source_h;
		out.width       = width;
		out.height      = height;
		out.to_screen_x = static_cast<double>(source_w) / width;
		out.to_screen_y = static_cast<double>(source_h) / height;
		out.bgra.resize(static_cast<size_t>(width) * height);

		std::memcpy(out.bgra.data(), t_capture_resources.pixels, out.bgra.size() * sizeof(std::uint32_t));
		if (cache)
		{
			m_has_latest_full = true;
		}
		return true;
	}

	const frame* screen_capture::latest_full_frame() const
	{
		return m_has_latest_full ? &m_latest_full : nullptr;
	}

	void screen_capture::clear_target_window()
	{
		m_has_client_rect = false;
		m_has_latest_full = false;
	}
} // namespace cbr::core
