cmake_minimum_required(VERSION 3.16)
project(cbr
    VERSION 2.0.0
    DESCRIPTION "Windows C++/Win32 automation helper for five supported activities"
    LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

if (NOT MSVC)
    message(FATAL_ERROR "Unsupported compiler '${CMAKE_CXX_COMPILER_ID}', cbr only supports MSVC.")
endif()

set(SRC_DIR "${PROJECT_SOURCE_DIR}/src")

include(FetchContent)
FetchContent_Declare(
    imgui
    GIT_REPOSITORY https://github.com/ocornut/imgui.git
    GIT_TAG        v1.90
    GIT_PROGRESS   TRUE
)
FetchContent_GetProperties(imgui)
if(NOT imgui_POPULATED)
    FetchContent_Populate(imgui)
endif()

if(NOT TARGET imgui)
    file(GLOB SRC_IMGUI
        "${imgui_SOURCE_DIR}/*.cpp"
        "${imgui_SOURCE_DIR}/backends/imgui_impl_win32.cpp"
        "${imgui_SOURCE_DIR}/backends/imgui_impl_dx11.cpp"
        "${imgui_SOURCE_DIR}/misc/cpp/imgui_stdlib.cpp"
    )
    add_library(imgui STATIC ${SRC_IMGUI})
    source_group(TREE ${imgui_SOURCE_DIR} PREFIX "imgui" FILES ${SRC_IMGUI})
    target_include_directories(imgui PUBLIC
        "${imgui_SOURCE_DIR}"
        "${imgui_SOURCE_DIR}/backends"
        "${imgui_SOURCE_DIR}/misc/cpp"
    )
    set_property(TARGET imgui PROPERTY
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    if(MSVC)
        target_compile_options(imgui PRIVATE /EHsc)
    endif()
endif()

# ---- cbr ----
message(STATUS "cbr")
file(GLOB_RECURSE SRC_MAIN
    "${SRC_DIR}/**.hpp"
    "${SRC_DIR}/**.h"
    "${SRC_DIR}/**.cpp"
    "${SRC_DIR}/**.cc"
    "${SRC_DIR}/**.cxx"
)

add_executable(${PROJECT_NAME} ${SRC_MAIN})
source_group(TREE ${SRC_DIR} PREFIX "src" FILES ${SRC_MAIN})

target_include_directories(${PROJECT_NAME} PRIVATE "${SRC_DIR}")

# Precompiled header: windows.h first for every TU, one shared compile pass
# for the common system/stdlib includes.
target_precompile_headers(${PROJECT_NAME} PRIVATE "${SRC_DIR}/common.hpp")

target_compile_definitions(${PROJECT_NAME} PRIVATE
    UNICODE
    _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
    _WIN32_WINNT=0x0A00
)

target_link_libraries(${PROJECT_NAME} PRIVATE
	imgui d3d11 dxgi user32 gdi32 shell32 dwmapi winmm dcomp
)

if(MSVC)
	target_compile_options(${PROJECT_NAME} PRIVATE /EHsc)
endif()

# Console subsystem so a terminal window opens on launch; main() entry works.
if(MSVC)
	target_link_options(${PROJECT_NAME} PRIVATE
		/SUBSYSTEM:CONSOLE
	)
endif()
