#include <string>
#include <windows.h>

namespace
{
	constexpr wchar_t window_class_name[] = L"CbrWindow";
	constexpr wchar_t window_title[]      = L"cbr";

	LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam)
	{
		switch (message)
		{
		case WM_DESTROY: PostQuitMessage(0); return 0;
		case WM_PAINT:
		{
			PAINTSTRUCT ps;
			HDC dc                  = BeginPaint(hwnd, &ps);
			const std::wstring text = L"cbr skeleton";
			RECT rect{};
			GetClientRect(hwnd, &rect);
			DrawTextW(dc, text.c_str(), -1, &rect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
			EndPaint(hwnd, &ps);
			return 0;
		}
		default: break;
		}
		return DefWindowProcW(hwnd, message, wparam, lparam);
	}
} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show_command)
{
	WNDCLASSEXW window_class{};
	window_class.cbSize        = sizeof(window_class);
	window_class.lpfnWndProc   = window_proc;
	window_class.hInstance     = instance;
	window_class.lpszClassName = window_class_name;
	if (!RegisterClassExW(&window_class))
	{
		return 1;
	}

	HWND hwnd = CreateWindowExW(0, window_class_name, window_title, WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 360, 120, nullptr, nullptr, instance, nullptr);
	if (!hwnd)
	{
		return 1;
	}

	ShowWindow(hwnd, show_command);

	MSG message{};
	while (GetMessageW(&message, nullptr, 0, 0) > 0)
	{
		TranslateMessage(&message);
		DispatchMessageW(&message);
	}
	return static_cast<int>(message.wParam);
}
