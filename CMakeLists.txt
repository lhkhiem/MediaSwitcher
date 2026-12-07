cmake_minimum_required(VERSION 3.20)

project(MediaSwitcher VERSION 1.6.1 LANGUAGES CXX)

include(CTest)

set(OBS_RUNTIME_ROOT "" CACHE PATH "Controlled libobs runtime root")
set(YOUTUBE_TOOLS_ROOT "D:/deps/youtube-tools" CACHE PATH "yt-dlp and ffmpeg tools root")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if (MSVC)
    add_compile_options(/Zm1000 /bigobj)
endif()

# Setup Output Directories
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)

# FetchContent for spdlog and fmt
include(FetchContent)

include(cmake/FindObsRuntime.cmake)

FetchContent_Declare(
    fmt
    GIT_REPOSITORY https://github.com/fmtlib/fmt.git
    GIT_TAG        10.1.1
)
FetchContent_MakeAvailable(fmt)

FetchContent_Declare(
    spdlog
    GIT_REPOSITORY https://github.com/gabime/spdlog.git
    GIT_TAG        v1.12.0
)
FetchContent_MakeAvailable(spdlog)

# Add subdirectories
add_subdirectory(src)
if (BUILD_TESTING)
    add_subdirectory(tests)
endif()

