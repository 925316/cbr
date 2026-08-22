#pragma once

// Shared prelude for every translation unit, wired in as the precompiled
// header. Windows headers come first so later system headers (dbghelp and
// friends) always see the base types, no matter how local include blocks are
// sorted.

// clang-format off : windows.h must stay first; do not sort this block.
#include <windows.h>
#include <d3d11.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <future>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

// clang-format on