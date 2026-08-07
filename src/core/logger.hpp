#pragma once

#include <string>

namespace cbr::core
{
	// Debug builds write cbr.log next to the executable (truncated at start).
	// Release builds compile the logging calls away and never create the file.
	class logger
	{
	public:
		logger();
		~logger();
		logger(const logger&)            = delete;
		logger& operator=(const logger&) = delete;

		void log(const std::string& text);
		void logf(const char* format, ...);

	private:
		void write_timestamp(void* file_stream);
		void* m_file = nullptr;  // FILE* kept as void* to avoid <cstdio> in the header
		void* m_mutex = nullptr; // std::mutex kept as void* to avoid <mutex> in the header
	};
}
