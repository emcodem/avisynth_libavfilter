cmake_minimum_required(VERSION 3.24)
project(avs_lavfi VERSION 0.1.0 LANGUAGES CXX)

include(cmake/FetchFFmpeg.cmake)

# headers only (libavutil/hwcontext_vulkan.h includes them); the functions come from FFmpeg's device
find_path(VULKAN_INCLUDE_DIR vulkan/vulkan_core.h HINTS "$ENV{VULKAN_SDK}/Include" "$ENV{VULKAN_SDK}/include")
if(NOT VULKAN_INCLUDE_DIR)
  message(FATAL_ERROR "Vulkan headers not found: install the Vulkan SDK or set -DVULKAN_INCLUDE_DIR=<folder>")
endif()

add_library(lavfi_core STATIC src/core/engine.cpp src/core/engine.h src/core/fields.cpp src/core/fields.h src/core/decode.cpp src/core/decode.h src/core/lookback.cpp src/core/lookback.h
  src/core/trace.cpp src/core/trace.h
  src/gpu/mvtools.cpp src/gpu/mvtools.h src/gpu/vulkan.cpp src/gpu/vulkan.h src/gpu/vulkan_internal.h)
target_include_directories(lavfi_core PUBLIC src)
target_include_directories(lavfi_core SYSTEM PRIVATE "${VULKAN_INCLUDE_DIR}" PUBLIC third_party/mvtools)
target_link_libraries(lavfi_core PUBLIC ffmpeg_libs)

add_library(avslavfi MODULE src/avs/plugin.cpp src/vs/plugin.cpp src/vs/gpu_frames.cpp src/vs/gpu_frames.h)
target_include_directories(avslavfi SYSTEM PRIVATE third_party/avisynth third_party/vapoursynth "${VULKAN_INCLUDE_DIR}")
target_compile_definitions(avslavfi PRIVATE PLUGIN_VERSION="${PROJECT_VERSION}" VS_USE_API_43)
target_link_libraries(avslavfi PRIVATE lavfi_core)

foreach(t lavfi_core avslavfi)
  target_compile_features(${t} PUBLIC cxx_std_17)
  target_compile_options(${t} PRIVATE /W4 /utf-8 /EHsc)
  target_compile_definitions(${t} PRIVATE _CRT_SECURE_NO_WARNINGS)  # getenv
  # static C++ runtime: a host's own old MSVCP140.dll cannot get in the way (see avisynth_mxfsource)
  set_property(TARGET ${t} PROPERTY MSVC_RUNTIME_LIBRARY MultiThreaded)
endforeach()

# build/bin: the plugin with the FFmpeg DLLs next to it, ready for LoadPlugin. The DLLs get names of our own: a host that
# has loaded its own avfilter-12.dll would otherwise give the plugin that one (tools/private_dlls.cpp).
add_executable(private_dlls tools/private_dlls.cpp)
target_compile_features(private_dlls PRIVATE cxx_std_17)
target_compile_options(private_dlls PRIVATE /W4 /utf-8 /EHsc)
add_dependencies(avslavfi private_dlls)
set_target_properties(avslavfi PROPERTIES LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
  LINK_DEPENDS "${FFMPEG_DLLS}")
add_custom_command(TARGET avslavfi POST_BUILD
  COMMAND private_dlls avs_ "$<TARGET_FILE:avslavfi>" ${FFMPEG_DLLS})

if(MSVC)  # debug symbols (a .pdb next to the DLL) for release builds too
  target_compile_options(lavfi_core PRIVATE /Z7)
  target_compile_options(avslavfi PRIVATE /Z7)
  target_link_options(avslavfi PRIVATE /DEBUG /OPT:REF /OPT:ICF)
endif()
