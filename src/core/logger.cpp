#include "core/logger.hpp"

#ifndef NDEBUG
	#include <cstdarg>
	#include <cstdio>
	#include <mutex>
	#include <windows.h>
#endif

namespace cbr::core
{
	logger::logger()
	{
#ifndef NDEBUG
		wchar_t path[MAX_PATH]{};
		GetModuleFileNameW(nullptr, path, MAX_PATH);
		wchar_t* dot = wcsrchr(path, L'.');
		if (dot)
		{
			wcscpy_s(dot, MAX_PATH - static_cast<size_t>(dot - path), L".log");
		}
		else
		{
			wcscat_s(path, L".log"); // exe name without an extension
		}
		m_file  = _wfopen(path, L"w");
		m_mutex = new std::mutex;
		if (!AttachConsole(ATTACH_PARENT_PROCESS))
		{
			AllocConsole();
		}
		FILE* console_file = nullptr;
		if (freopen_s(&console_file, "CONOUT$", "w", stdout) == 0 && console_file)
		{
			std::setvbuf(stdout, nullptr, _IONBF, 0);
		}
		if (freopen_s(&console_file, "CONOUT$", "w", stderr) == 0 && console_file)
		{
			std::setvbuf(stderr, nullptr, _IONBF, 0);
		}
#endif
	}

	logger::~logger()
	{
#ifndef NDEBUG
		if (m_file)
		{
			std::fclose(static_cast<FILE*>(m_file));
		}
		delete static_cast<std::mutex*>(m_mutex);
#endif
	}

	void logger::log(const std::string& text)
	{
#ifndef NDEBUG
		std::lock_guard<std::mutex> lock(*static_cast<std::mutex*>(m_mutex));
		if (m_file)
		{
			write_timestamp(static_cast<FILE*>(m_file));
			std::fprintf(static_cast<FILE*>(m_file), "%s\n", text.c_str());
			std::fflush(static_cast<FILE*>(m_file));
		}
		// Mirror to the console window so a terminal launch shows the log live.
		write_timestamp(stdout);
		std::fprintf(stdout, "%s\n", text.c_str());
		std::fflush(stdout);
#endif
	}
	void logger::logf(const char* format, ...)
	{
#ifndef NDEBUG
		va_list args;
		va_start(args, format);
		std::lock_guard<std::mutex> lock(*static_cast<std::mutex*>(m_mutex));
		if (m_file)
		{
			write_timestamp(static_cast<FILE*>(m_file));
			std::vfprintf(static_cast<FILE*>(m_file), format, args);
			std::fputc('\n', static_cast<FILE*>(m_file));
			std::fflush(static_cast<FILE*>(m_file));
		}
		// Mirror to the console window; the file version already consumed args.
		va_end(args);
		va_start(args, format);
		write_timestamp(stdout);
		std::vfprintf(stdout, format, args);
		std::fputc('\n', stdout);
		std::fflush(stdout);
		va_end(args);
#endif
	}

	void logger::write_timestamp(void* file_stream)
	{
#ifndef NDEBUG
		SYSTEMTIME st{};
		GetLocalTime(&st);
		std::fprintf(static_cast<FILE*>(file_stream), "[%02u:%02u:%02u.%03u] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
#endif
	}
}
