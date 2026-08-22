#include "core/crash_handler.hpp"

#include "common.hpp"

#include <crtdbg.h>
#include <dbghelp.h>
#include <exception>
#include <mutex>

namespace cbr::crash
{
	namespace
	{
		std::FILE* g_log   = nullptr;
		std::mutex g_mutex = {};

		void write_stack(const char* reason)
		{
			std::lock_guard<std::mutex> lock(g_mutex);
			if (!g_log)
			{
				// Created lazily on the first actual crash so normal runs leave no
				// empty log file behind (Debug and Release alike).
				g_log = std::fopen("cbr_crash.log", "w");
			}
			std::FILE* file = g_log;
			if (!file)
			{
				return;
			}
			std::fprintf(file, "=== crash captured: %s ===\n", reason ? reason : "(unknown)");
			std::fflush(file);

			void* frames[48]   = {};
			const USHORT count = CaptureStackBackTrace(1, 48, frames, nullptr);

			HMODULE dbghelp = LoadLibraryA("dbghelp.dll");
			if (!dbghelp)
			{
				for (USHORT i = 0; i < count; ++i)
				{
					std::fprintf(file, "  #%u 0x%llX\n", i, reinterpret_cast<DWORD64>(frames[i]));
				}
				std::fflush(file);
				return;
			}

			using sym_initialize_t    = BOOL(WINAPI*)(HANDLE, PCSTR, BOOL);
			using sym_from_addr_t     = BOOL(WINAPI*)(HANDLE, DWORD64, PDWORD64, PSYMBOL_INFO);
			using sym_get_line_t      = BOOL(WINAPI*)(HANDLE, DWORD64, PDWORD, PIMAGEHLP_LINE64);
			using sym_cleanup_t       = BOOL(WINAPI*)(HANDLE);
			const auto sym_initialize = reinterpret_cast<sym_initialize_t>(GetProcAddress(dbghelp, "SymInitialize"));
			const auto sym_from_addr  = reinterpret_cast<sym_from_addr_t>(GetProcAddress(dbghelp, "SymFromAddr"));
			const auto sym_get_line = reinterpret_cast<sym_get_line_t>(GetProcAddress(dbghelp, "SymGetLineFromAddr64"));
			const auto sym_cleanup  = reinterpret_cast<sym_cleanup_t>(GetProcAddress(dbghelp, "SymCleanup"));
			if (sym_initialize)
			{
				sym_initialize(GetCurrentProcess(), nullptr, TRUE);
			}
			for (USHORT i = 0; i < count; ++i)
			{
				const DWORD64 address                         = reinterpret_cast<DWORD64>(frames[i]);
				char symbol_buffer[sizeof(SYMBOL_INFO) + 256] = {};
				auto* symbol                                  = reinterpret_cast<PSYMBOL_INFO>(symbol_buffer);
				symbol->SizeOfStruct                          = sizeof(SYMBOL_INFO);
				symbol->MaxNameLen                            = 256;
				DWORD64 displacement                          = 0;
				if (sym_from_addr && sym_from_addr(GetCurrentProcess(), address, &displacement, symbol))
				{
					IMAGEHLP_LINE64 line{};
					line.SizeOfStruct       = sizeof(line);
					DWORD line_displacement = 0;
					if (sym_get_line && sym_get_line(GetCurrentProcess(), address, &line_displacement, &line))
					{
						std::fprintf(file, "  #%u %s at %s:%lu +0x%llX\n", i, symbol->Name, line.FileName, line.LineNumber, displacement);
					}
					else
					{
						std::fprintf(file, "  #%u %s +0x%llX\n", i, symbol->Name, displacement);
					}
				}
				else
				{
					std::fprintf(file, "  #%u 0x%llX\n", i, address);
				}
				std::fflush(file);
			}
			if (sym_cleanup)
			{
				sym_cleanup(GetCurrentProcess());
			}
			FreeLibrary(dbghelp);
			std::fflush(file);
		}

		int __cdecl crt_report_hook(int report_type, char* message, int* /*return_value*/)
		{
			if (report_type == _CRT_ASSERT)
			{
				write_stack(message);
				std::abort();
			}
			return FALSE;
		}

		LONG WINAPI seh_filter(EXCEPTION_POINTERS* /*info*/)
		{
			write_stack("unhandled exception");
			return EXCEPTION_CONTINUE_SEARCH;
		}

		void terminate_handler()
		{
			write_stack("std::terminate");
			std::abort();
		}
	} // namespace

	void install()
	{
		_CrtSetReportHook2(_CRT_RPTHOOK_INSTALL, crt_report_hook);
		SetUnhandledExceptionFilter(seh_filter);
		std::set_terminate(terminate_handler);
	}

	void cleanup_debug_dumps()
	{
		wchar_t exe_path[MAX_PATH] = {};
		GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
		std::wstring dir(exe_path);
		const auto slash = dir.find_last_of(L"\\/");
		if (slash != std::wstring::npos)
		{
			dir.resize(slash + 1);
		}
		WIN32_FIND_DATAW fd{};
		HANDLE h = FindFirstFileW((dir + L"*_dbg_*.bmp").c_str(), &fd);
		if (h == INVALID_HANDLE_VALUE)
		{
			return;
		}
		do
		{
			DeleteFileW((dir + fd.cFileName).c_str());
		} while (FindNextFileW(h, &fd));
		FindClose(h);
	}
} // namespace cbr::crash
