cmake_minimum_required(VERSION 3.16)
project(avf
    VERSION 0.0.1
    DESCRIPTION "Cross-platform C++17 audio/video pipeline framework"
    LANGUAGES CXX)

# -------- options --------
option(AVF_BUILD_TESTS    "Build unit tests"          ON)
option(AVF_ENABLE_ASAN    "Enable AddressSanitizer"   OFF)
option(AVF_ENABLE_TSAN    "Enable ThreadSanitizer"    OFF)
option(AVF_ENABLE_UBSAN   "Enable UndefinedBehaviorSanitizer" OFF)
option(AVF_WARNINGS_AS_ERRORS "Treat warnings as errors" OFF)

# -------- global settings --------
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "" FORCE)
endif()

# Strict warnings and sanitizers are applied per-target (avf-core) further
# down. We deliberately avoid add_compile_options() here so that flags do
# NOT propagate to subdirectories such as third-party Oboe / FFmpeg / demo
# JNI libs — those projects have their own warning policies and bleeding
# avf's pedantic flags into them causes build failures.

# -------- core library --------
add_library(avf-core)
add_library(avf::core ALIAS avf-core)

file(GLOB_RECURSE AVF_CORE_HEADERS CONFIGURE_DEPENDS
    "include/avf/core/*.h"
    "include/avf/system/*.h"
    "include/avf/base/*.h"
    "include/avf/elements/*.h"
    "include/avf/api/*.h"
    "include/avf/platforms/*.h")

file(GLOB_RECURSE AVF_CORE_SOURCES CONFIGURE_DEPENDS
    "src/core/*.cc"
    "src/system/*.cc"
    "src/base/*.cc"
    "src/elements/*.cc"
    "src/api/*.cc")

target_sources(avf-core PRIVATE ${AVF_CORE_SOURCES})
# Track headers in IDEs even though they're consumed via include dirs.
target_sources(avf-core PRIVATE ${AVF_CORE_HEADERS})
set_source_files_properties(${AVF_CORE_HEADERS} PROPERTIES HEADER_FILE_ONLY ON)

target_include_directories(avf-core
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>)

# --- per-target compile options (don't leak to subdirs) ---
if(NOT MSVC)
    target_compile_options(avf-core PRIVATE
        -Wall -Wextra -Wpedantic -Wno-unused-parameter)
    if(AVF_WARNINGS_AS_ERRORS)
        target_compile_options(avf-core PRIVATE -Werror)
    endif()
else()
    target_compile_options(avf-core PRIVATE /W4 /permissive-)
    if(AVF_WARNINGS_AS_ERRORS)
        target_compile_options(avf-core PRIVATE /WX)
    endif()
endif()

# [TEMP measurement] Force -O2 for avf-core even in Debug so the MSDF/layout
# glue (glyph_msdf.cc, text_layout.cc, glyph_atlas.cc) isn't penalised by -O0.
# Lets us tell whether the ~14ms/glyph is inherent MSDF cost (msdfgen-core is
# already -O2) or just Debug overhead in our own core. Revert after measuring.
if(NOT MSVC)
    target_compile_options(avf-core PRIVATE $<$<CONFIG:Debug>:-O2>)
endif()

if(AVF_ENABLE_ASAN)
    target_compile_options(avf-core PUBLIC
        -fsanitize=address -fno-omit-frame-pointer)
    target_link_options   (avf-core PUBLIC -fsanitize=address)
endif()
if(AVF_ENABLE_TSAN)
    target_compile_options(avf-core PUBLIC
        -fsanitize=thread  -fno-omit-frame-pointer)
    target_link_options   (avf-core PUBLIC -fsanitize=thread)
endif()
if(AVF_ENABLE_UBSAN)
    target_compile_options(avf-core PUBLIC
        -fsanitize=undefined -fno-omit-frame-pointer)
    target_link_options   (avf-core PUBLIC -fsanitize=undefined)
endif()

find_package(Threads REQUIRED)
target_link_libraries(avf-core PUBLIC Threads::Threads)

# -------- text stack (FreeType + HarfBuzz, host + Android) --------
# Text shaping/layout is host-testable core logic (ADR-0036), so the text
# engine links into avf-core on every platform — including the host unit-test
# build — not just Android.
add_subdirectory(thirdparty/text)
target_link_libraries(avf-core PUBLIC avf_text_stack)

if(UNIX AND NOT APPLE AND NOT ANDROID)
    target_link_libraries(avf-core PUBLIC ${CMAKE_DL_LIBS})
endif()

# -------- platform backends --------
if(ANDROID)
    add_subdirectory(src/platforms/android)
endif()

# -------- tests --------
if(AVF_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
