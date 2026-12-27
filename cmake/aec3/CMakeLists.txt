cmake_minimum_required(VERSION 3.20)
project(aec3 CXX C)

get_filename_component(REPO_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
set(WEBRTC_ROOT "${REPO_ROOT}/third_party/webrtc-audio-processing/webrtc")

# The driver toolset links AecApo.dll with the static runtime, and C++ libraries must match it.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Keep Abseil's libraries next to aec3.lib so the DLL has one library directory.
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")

set(ABSL_PROPAGATE_CXX_STD ON)
set(ABSL_MSVC_STATIC_RUNTIME ON)
add_subdirectory("${REPO_ROOT}/third_party/abseil-cpp" abseil EXCLUDE_FROM_ALL)

file(GLOB AEC3_SOURCES "${WEBRTC_ROOT}/modules/audio_processing/aec3/*.cc")
list(FILTER AEC3_SOURCES EXCLUDE REGEX "_neon\\.cc$")

set(SUPPORT_SOURCES
    api/audio/audio_processing_statistics.cc
    api/audio/channel_layout.cc
    api/audio/echo_canceller3_config.cc
    common_audio/channel_buffer.cc
    common_audio/resampler/push_sinc_resampler.cc
    common_audio/resampler/sinc_resampler.cc
    common_audio/resampler/sinc_resampler_avx2.cc
    common_audio/resampler/sinc_resampler_sse.cc
    common_audio/audio_util.cc
    common_audio/signal_processing/splitting_filter.c
    common_audio/third_party/ooura/fft_size_128/ooura_fft.cc
    common_audio/third_party/ooura/fft_size_128/ooura_fft_sse2.cc
    modules/audio_processing/audio_buffer.cc
    modules/audio_processing/high_pass_filter.cc
    modules/audio_processing/logging/apm_data_dumper.cc
    modules/audio_processing/splitting_filter.cc
    modules/audio_processing/three_band_filter_bank.cc
    modules/audio_processing/utility/cascaded_biquad_filter.cc
    rtc_base/checks.cc
    rtc_base/experiments/field_trial_parser.cc
    rtc_base/logging.cc
    rtc_base/memory/aligned_malloc.cc
    rtc_base/platform_thread_types.cc
    rtc_base/race_checker.cc
    rtc_base/string_encode.cc
    rtc_base/string_to_number.cc
    rtc_base/string_utils.cc
    rtc_base/strings/string_builder.cc
    rtc_base/system_time.cc
    rtc_base/time_utils.cc
    system_wrappers/source/cpu_features.cc
    system_wrappers/source/denormal_disabler.cc
    system_wrappers/source/field_trial.cc
    system_wrappers/source/metrics.cc)
list(TRANSFORM SUPPORT_SOURCES PREPEND "${WEBRTC_ROOT}/")
list(APPEND AEC3_SOURCES ${SUPPORT_SOURCES})

set(AVX2_SOURCES ${AEC3_SOURCES})
list(FILTER AVX2_SOURCES INCLUDE REGEX "_avx2\\.cc$")
set_source_files_properties(${AVX2_SOURCES} PROPERTIES COMPILE_OPTIONS "/arch:AVX2")

add_library(aec3 STATIC ${AEC3_SOURCES} "${REPO_ROOT}/src/Aec3.cpp")
target_include_directories(aec3 PRIVATE "${WEBRTC_ROOT}")
target_compile_definitions(aec3 PRIVATE
    WEBRTC_WIN
    WEBRTC_LIBRARY_IMPL
    WEBRTC_ENABLE_AVX2
    WEBRTC_APM_DEBUG_DUMP=0
    RTC_DISABLE_LOGGING
    RTC_DISABLE_METRICS
    NOMINMAX
    WIN32_LEAN_AND_MEAN
    _USE_MATH_DEFINES)
# Conversions, macros and pragmas in WebRTC that MSVC warns about.
target_compile_options(aec3 PRIVATE /wd4005 /wd4068 /wd4244 /wd4267)
target_link_libraries(aec3 PRIVATE absl::strings absl::any_invocable absl::algorithm_container absl::nullability)
