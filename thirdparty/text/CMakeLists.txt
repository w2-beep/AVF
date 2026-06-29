# Text stack: FreeType (glyph loading + outlines) + HarfBuzz (shaping).
#
# Both are built from source via FetchContent (the googletest pattern) so the
# host unit-test build and the Android NDK build link the SAME engine — text
# layout/shaping is host-testable core logic (ADR-0036). We deliberately build
# the two libraries WITHOUT integrating them with each other:
#
#   - FreeType WITHOUT HarfBuzz (FT_DISABLE_HARFBUZZ) — FreeType's optional use
#     of HarfBuzz is only for auto-hinting of complex scripts, which we do not
#     need; disabling it breaks the well-known FreeType<->HarfBuzz dependency
#     cycle and the find_package friction it causes under FetchContent.
#   - HarfBuzz WITHOUT FreeType (HB_HAVE_FREETYPE OFF) — HarfBuzz shapes via its
#     own built-in OpenType engine (hb-ot) straight from a font blob, so it does
#     not need FreeType to produce glyph ids + advances. FreeType is used
#     separately (by the core text module) only to load outlines for MSDF.
#
# All optional HarfBuzz backends (GLIB / ICU / Graphite2 / subsetting) are off:
# we only want Unicode -> positioned-glyph shaping.
include(FetchContent)

# ---- FreeType ----
set(FT_DISABLE_HARFBUZZ ON  CACHE BOOL "" FORCE)
set(FT_DISABLE_PNG      ON  CACHE BOOL "" FORCE)
set(FT_DISABLE_BROTLI   ON  CACHE BOOL "" FORCE)
set(FT_DISABLE_BZIP2    ON  CACHE BOOL "" FORCE)
set(FT_DISABLE_ZLIB     ON  CACHE BOOL "" FORCE)
FetchContent_Declare(freetype
    GIT_REPOSITORY https://github.com/freetype/freetype.git
    GIT_TAG        VER-2-13-3
    GIT_SHALLOW    ON)

# ---- HarfBuzz ----
set(HB_HAVE_FREETYPE  OFF CACHE BOOL "" FORCE)
set(HB_HAVE_GLIB      OFF CACHE BOOL "" FORCE)
set(HB_HAVE_ICU       OFF CACHE BOOL "" FORCE)
set(HB_HAVE_GRAPHITE2 OFF CACHE BOOL "" FORCE)
set(HB_BUILD_SUBSET   OFF CACHE BOOL "" FORCE)
set(HB_BUILD_TESTS    OFF CACHE BOOL "" FORCE)
set(HB_BUILD_UTILS    OFF CACHE BOOL "" FORCE)
FetchContent_Declare(harfbuzz
    GIT_REPOSITORY https://github.com/harfbuzz/harfbuzz.git
    GIT_TAG        10.1.0
    GIT_SHALLOW    ON)

# ---- msdfgen (MSDF generation, CORE ONLY) ----
# Only the SDF-generation core: we feed it glyph outlines we decompose from OUR
# FreeType (FT_Outline), so msdfgen needs neither its own FreeType nor PNG/SVG.
# This keeps a single FreeType in the build and avoids msdfgen's
# find_package(Freetype) entirely (which would break the Android NDK build).
set(MSDFGEN_CORE_ONLY        ON  CACHE BOOL "" FORCE)
set(MSDFGEN_BUILD_STANDALONE OFF CACHE BOOL "" FORCE)
set(MSDFGEN_USE_VCPKG        OFF CACHE BOOL "" FORCE)
set(MSDFGEN_USE_SKIA         OFF CACHE BOOL "" FORCE)
set(MSDFGEN_INSTALL          OFF CACHE BOOL "" FORCE)
set(MSDFGEN_DISABLE_SVG      ON  CACHE BOOL "" FORCE)
set(MSDFGEN_DISABLE_PNG      ON  CACHE BOOL "" FORCE)
FetchContent_Declare(msdfgen
    GIT_REPOSITORY https://github.com/Chlumsky/msdfgen.git
    GIT_TAG        v1.12
    GIT_SHALLOW    ON)

FetchContent_MakeAvailable(freetype harfbuzz msdfgen)

# Expose a single convenience target for avf-core to link. Consumers get both
# libraries plus their headers. Mark the includes SYSTEM so FreeType/HarfBuzz
# headers don't trip avf-core's -Wall -Wextra -Wpedantic.
add_library(avf_text_stack INTERFACE)
target_link_libraries(avf_text_stack INTERFACE freetype harfbuzz msdfgen-core)

foreach(_t freetype harfbuzz msdfgen-core)
    get_target_property(_inc ${_t} INTERFACE_INCLUDE_DIRECTORIES)
    if(_inc)
        set_target_properties(${_t} PROPERTIES
            INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${_inc}")
    endif()
    # Always optimise the text stack, even in Debug. msdfgen's per-glyph MSDF
    # generation is O(pixels x edges); at -O0 a complex CJK glyph took ~110ms,
    # so a fresh sentence froze the render thread for >1s on a Debug native
    # build. These are third-party value-libraries we never step through, so
    # -O2 in Debug costs no debuggability of our own code and turns the freeze
    # into the few-ms/glyph the algorithm is meant to be.
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(${_t} PRIVATE $<$<CONFIG:Debug>:-O2>)
    endif()
endforeach()
