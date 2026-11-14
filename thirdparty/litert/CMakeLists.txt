# LiteRT (Google AI Edge) prebuilt runtime, shipped as shared libraries.
#
# We link the LiteRT C API (litert/c/*.h -> libLiteRt.so) and the GPU
# accelerator (libLiteRtClGlAccelerator.so). The accelerator is a runtime plugin
# that libLiteRt.so dlopen()s when compiling a model; we reference none of its
# symbols, but listing it in litert::all's link line is what makes AGP package
# the .so into the APK's lib/<abi>/ (an IMPORTED lib that nothing links is
# silently dropped from the APK).
#
# Version: LiteRT 2.1.6, arm64-v8a (OpenCL + OpenGL). See VERSION.txt.
#
# Public targets:
#   litert::runtime    - libLiteRt.so + C API include dir.
#   litert::accelerator - libLiteRtClGlAccelerator.so (runtime plugin).
#   litert::all        - convenience: runtime + EGL/GLESv3 system libs.

if(NOT ANDROID)
    message(FATAL_ERROR "AVF: LiteRT prebuilt is currently only provided for Android.")
endif()

if(ANDROID_ABI STREQUAL "arm64-v8a")
    set(_avf_litert_lib_dir "${CMAKE_CURRENT_SOURCE_DIR}/android/arm64-v8a/lib")
else()
    message(FATAL_ERROR
        "AVF: no prebuilt LiteRT for ANDROID_ABI=${ANDROID_ABI} "
        "(only arm64-v8a is bundled).")
endif()

set(_avf_litert_include_dir "${CMAKE_CURRENT_SOURCE_DIR}/include")

function(_avf_litert_add_lib TARGET FILENAME)
    set(_artifact "${_avf_litert_lib_dir}/${FILENAME}")
    if(NOT EXISTS "${_artifact}")
        message(FATAL_ERROR "AVF: missing prebuilt ${_artifact}")
    endif()
    add_library(${TARGET} SHARED IMPORTED GLOBAL)
    set_target_properties(${TARGET} PROPERTIES
        IMPORTED_LOCATION "${_artifact}"
        INTERFACE_INCLUDE_DIRECTORIES "${_avf_litert_include_dir}")
endfunction()

_avf_litert_add_lib(litert::runtime     libLiteRt.so)
_avf_litert_add_lib(litert::accelerator libLiteRtClGlAccelerator.so)

# The C API drives the GPU delegate over EGL/GLES3 (see litert/c/litert_gl_types.h).
add_library(litert::all INTERFACE IMPORTED GLOBAL)
target_link_libraries(litert::all INTERFACE litert::runtime litert::accelerator EGL GLESv3)

message(STATUS "AVF: prebuilt LiteRT available (Android ${ANDROID_ABI}, LiteRT 2.1.6)")