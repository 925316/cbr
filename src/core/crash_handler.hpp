#pragma once

// Crash diagnostics: lazy crash log with stack backtrace, plus SEH,
// std::terminate and CRT-assert hooks installed in one call.

namespace cbr::crash
{
	// Install the SEH filter, terminate handler and CRT assert hook.
	void install();

	// Delete stale *_dbg_*.bmp frame dumps next to the executable.
	void cleanup_debug_dumps();
} // namespace cbr::crash
