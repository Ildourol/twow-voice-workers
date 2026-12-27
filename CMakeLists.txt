cmake_minimum_required(VERSION 3.16)
project(twow-voice-workers LANGUAGES C CXX)

# C++14 is required by the workers and the standalone IPC tests.
set(CMAKE_CXX_STANDARD 14)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

set(TWOW_DEPS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/deps" CACHE PATH
    "Directory containing pinned third-party dependencies")
set(TWOW_WHISPER_DIR "${TWOW_DEPS_DIR}/whisper.cpp" CACHE PATH
    "Path to pinned whisper.cpp checkout")
set(TWOW_SHERPA_LIB_DIR "${TWOW_DEPS_DIR}/sherpa-static/lib" CACHE PATH
    "Directory containing static sherpa-onnx / ONNX Runtime archives")
set(TWOW_SHERPA_INCLUDE_DIR "${TWOW_DEPS_DIR}/sherpa-static/include" CACHE PATH
    "Directory containing sherpa-onnx public headers")
set(TWOW_SHERPA_STATIC_LIBS "" CACHE STRING
    "Optional explicit list of static sherpa-onnx archives (semicolon or space separated)")
set(TWOW_MINIAUDIO_DIR "${TWOW_DEPS_DIR}/miniaudio" CACHE PATH
    "Path to pinned miniaudio checkout (contains miniaudio.h)")
option(TWOW_BUILD_WORKER_TESTS "Build standalone WorkerIpc smoke tests" ON)
option(TWOW_ENABLE_ESPEAK_NG "Enable GPL-3.0 libespeak-ng phonemizer bridge for Piper/VITS in twow-voice-tts" OFF)

set(TWOW_WORKER_INCLUDE_DIRS
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/include/workers_common"
)

# ============================================================================
# twow-voice-stt (MIT): whisper.cpp static, CPU-only, no network/server/SDL2.
# ============================================================================

set(BUILD_SHARED_LIBS OFF CACHE BOOL "Build static libraries only" FORCE)
set(WHISPER_BUILD_TESTS OFF CACHE BOOL "Disable whisper.cpp tests" FORCE)
set(WHISPER_BUILD_EXAMPLES OFF CACHE BOOL "Disable whisper.cpp examples" FORCE)
set(WHISPER_BUILD_SERVER OFF CACHE BOOL "Disable whisper.cpp server" FORCE)
set(WHISPER_CURL OFF CACHE BOOL "Disable whisper.cpp libcurl support" FORCE)
set(WHISPER_SDL2 OFF CACHE BOOL "Disable whisper.cpp SDL2 support" FORCE)
set(GGML_CUDA OFF CACHE BOOL "Disable CUDA backend" FORCE)
set(GGML_VULKAN OFF CACHE BOOL "Disable Vulkan backend" FORCE)
set(GGML_METAL OFF CACHE BOOL "Disable Metal backend" FORCE)
set(GGML_OPENCL OFF CACHE BOOL "Disable OpenCL backend" FORCE)
set(GGML_OPENMP OFF CACHE BOOL "Avoid libgomp runtime dependency on Ubuntu Minimal" FORCE)
set(GGML_NATIVE OFF CACHE BOOL "Disable host-specific -march tuning" FORCE)

if(NOT EXISTS "${TWOW_WHISPER_DIR}/CMakeLists.txt")
    message(FATAL_ERROR
        "whisper.cpp checkout not found at '${TWOW_WHISPER_DIR}'. "
        "Run scripts/fetch-deps.sh or set -DTWOW_WHISPER_DIR=<path>.")
endif()

add_subdirectory("${TWOW_WHISPER_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/whisper.cpp" EXCLUDE_FROM_ALL)

file(GLOB_RECURSE TWOW_STT_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/stt/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/stt/*.cc"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/stt/*.cxx"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/stt/*.c"
)
if(NOT TWOW_STT_SOURCES)
    message(FATAL_ERROR "twow-voice-stt: no source files found under src/stt/")
endif()

add_executable(twow-voice-stt ${TWOW_STT_SOURCES})
target_include_directories(twow-voice-stt PRIVATE ${TWOW_WORKER_INCLUDE_DIRS})
target_link_libraries(twow-voice-stt PRIVATE whisper)

# ============================================================================
# twow-voice-tts (GPL-3.0): static sherpa-onnx + ONNX Runtime + miniaudio.
# ============================================================================

file(GLOB_RECURSE TWOW_TTS_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/tts/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/tts/*.cc"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/tts/*.cxx"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/tts/*.c"
)
if(NOT TWOW_TTS_SOURCES)
    message(FATAL_ERROR "twow-voice-tts: no source files found under src/tts/")
endif()

if(NOT IS_DIRECTORY "${TWOW_SHERPA_INCLUDE_DIR}")
    message(FATAL_ERROR
        "sherpa-onnx include directory not found at '${TWOW_SHERPA_INCLUDE_DIR}'. "
        "Run scripts/fetch-deps.sh or set -DTWOW_SHERPA_INCLUDE_DIR=<path>.")
endif()

if(NOT IS_DIRECTORY "${TWOW_MINIAUDIO_DIR}")
    message(FATAL_ERROR
        "miniaudio checkout not found at '${TWOW_MINIAUDIO_DIR}'. "
        "Run scripts/fetch-deps.sh or set -DTWOW_MINIAUDIO_DIR=<path>.")
endif()

# Glob static archives from TWOW_SHERPA_LIB_DIR and TWOW_SHERPA_LIB_DIR/lib,
# excluding shared-ABI archives, then add any explicit TWOW_SHERPA_STATIC_LIBS.
set(TWOW_SHERPA_LINK_LIBS "")

set(_sherpa_explicit "${TWOW_SHERPA_STATIC_LIBS}")
if(_sherpa_explicit)
    string(REPLACE ";" " " _sherpa_explicit "${_sherpa_explicit}")
    separate_arguments(_sherpa_explicit_list UNIX_COMMAND "${_sherpa_explicit}")
    foreach(_item IN LISTS _sherpa_explicit_list)
        if(_item STREQUAL "")
            continue()
        endif()
        if(IS_ABSOLUTE "${_item}" OR _item MATCHES "^-" OR EXISTS "${_item}")
            list(APPEND TWOW_SHERPA_LINK_LIBS "${_item}")
        else()
            set(_resolved "")
            foreach(_dir "${TWOW_SHERPA_LIB_DIR}" "${TWOW_SHERPA_LIB_DIR}/lib")
                if(EXISTS "${_dir}/${_item}")
                    set(_resolved "${_dir}/${_item}")
                    break()
                endif()
            endforeach()
            if(_resolved)
                list(APPEND TWOW_SHERPA_LINK_LIBS "${_resolved}")
            else()
                # Leave unresolved names for the linker search path.
                list(APPEND TWOW_SHERPA_LINK_LIBS "${_item}")
            endif()
        endif()
    endforeach()
endif()

set(_sherpa_glob_libs "")
foreach(_dir "${TWOW_SHERPA_LIB_DIR}" "${TWOW_SHERPA_LIB_DIR}/lib")
    if(IS_DIRECTORY "${_dir}")
        file(GLOB _found_a "${_dir}/*.a")
        if(_found_a)
            list(APPEND _sherpa_glob_libs ${_found_a})
        endif()
    endif()
endforeach()

if(_sherpa_glob_libs)
    list(REMOVE_DUPLICATES _sherpa_glob_libs)
    foreach(_lib IN LISTS _sherpa_glob_libs)
        get_filename_component(_libname "${_lib}" NAME)
        if(_libname MATCHES "_shared")
            continue()
        endif()
        list(APPEND TWOW_SHERPA_LINK_LIBS "${_lib}")
    endforeach()
endif()

if(TWOW_SHERPA_LINK_LIBS)
    list(REMOVE_DUPLICATES TWOW_SHERPA_LINK_LIBS)
endif()

if(NOT TWOW_SHERPA_LINK_LIBS)
    message(FATAL_ERROR
        "No static sherpa-onnx archives found. Looked in '${TWOW_SHERPA_LIB_DIR}' and "
        "'${TWOW_SHERPA_LIB_DIR}/lib' for *.a, and TWOW_SHERPA_STATIC_LIBS was empty. "
        "Run scripts/fetch-deps.sh or set -DTWOW_SHERPA_LIB_DIR=<path> / "
        "-DTWOW_SHERPA_STATIC_LIBS=<archives>.")
endif()

find_package(Threads REQUIRED)

add_executable(twow-voice-tts ${TWOW_TTS_SOURCES})
target_include_directories(twow-voice-tts PRIVATE
    ${TWOW_WORKER_INCLUDE_DIRS}
    "${TWOW_SHERPA_INCLUDE_DIR}"
    "${TWOW_MINIAUDIO_DIR}"
)

if(TWOW_ENABLE_ESPEAK_NG)
    find_path(ESPEAK_NG_INCLUDE_DIR NAMES espeak-ng/speak_lib.h)
    find_library(ESPEAK_NG_LIBRARY NAMES espeak-ng)
    if(NOT ESPEAK_NG_INCLUDE_DIR OR NOT ESPEAK_NG_LIBRARY)
        message(FATAL_ERROR
            "TWOW_ENABLE_ESPEAK_NG=ON but libespeak-ng was not found. "
            "On Ubuntu 24.04 ARM64 install: sudo apt-get install libespeak-ng-dev. "
            "On Windows pass -DESPEAK_NG_INCLUDE_DIR and -DESPEAK_NG_LIBRARY.")
    endif()
    target_compile_definitions(twow-voice-tts PRIVATE TWOW_USE_ESPEAK_NG=1)
    target_include_directories(twow-voice-tts PRIVATE "${ESPEAK_NG_INCLUDE_DIR}")
    target_link_libraries(twow-voice-tts PRIVATE "${ESPEAK_NG_LIBRARY}")
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_libraries(twow-voice-tts PRIVATE
        -Wl,--start-group
        ${TWOW_SHERPA_LINK_LIBS}
        -Wl,--end-group
        Threads::Threads
        dl
        m
    )
elseif(UNIX)
    target_link_libraries(twow-voice-tts PRIVATE
        ${TWOW_SHERPA_LINK_LIBS}
        Threads::Threads
        ${CMAKE_DL_LIBS}
        m
    )
else()
    target_link_libraries(twow-voice-tts PRIVATE
        ${TWOW_SHERPA_LINK_LIBS}
        Threads::Threads
    )
endif()

# ============================================================================
# twow-voice-workers-tests: standalone, zero external dependencies.
# ============================================================================

if(TWOW_BUILD_WORKER_TESTS)
    enable_testing()
    add_executable(twow-voice-workers-tests src/tests/ipc_smoke_test.cpp)
    target_include_directories(twow-voice-workers-tests PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/include/workers_common"
    )
    add_test(NAME twow-voice-workers-tests COMMAND twow-voice-workers-tests)
endif()

# ============================================================================
# Install layout: binaries land directly in bin/.
# ============================================================================

install(TARGETS twow-voice-stt twow-voice-tts RUNTIME DESTINATION bin)
if(TWOW_BUILD_WORKER_TESTS)
    install(TARGETS twow-voice-workers-tests RUNTIME DESTINATION bin)
endif()
