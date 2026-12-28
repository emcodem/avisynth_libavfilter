cmake_minimum_required(VERSION 3.24)
project(avs_lavfi VERSION 0.2.0 LANGUAGES CXX)

if(NOT MINGW)
  message(FATAL_ERROR "gcc (mingw-w64, UCRT) is needed, of the version of tools/ffmpeg/build.sh's image: use build.cmd")
endif()
include(cmake/FetchFFmpeg.cmake)

# One DLL with FFmpeg in it: a program that brings its own FFmpeg cannot get in the way.
add_library(avslavfi MODULE
  src/core/engine.cpp src/core/fields.cpp src/core/decode.cpp src/core/timing.cpp src/core/trace.cpp
  src/gpu/mvtools.cpp src/gpu/vulkan.cpp
  src/avs/plugin.cpp
  src/vs/plugin.cpp src/vs/gpu_frames.cpp)
target_include_directories(avslavfi PRIVATE src)
target_include_directories(avslavfi SYSTEM PRIVATE third_party/avisynth third_party/mvtools third_party/vapoursynth)
target_compile_features(avslavfi PRIVATE cxx_std_17)
target_compile_options(avslavfi PRIVATE -Wall -Wextra -Wno-missing-field-initializers)
target_compile_definitions(avslavfi PRIVATE PLUGIN_VERSION="${PROJECT_VERSION}" VS_USE_API_43 _WIN32_WINNT=0x0A00)
target_link_libraries(avslavfi PRIVATE ffmpeg_libs)
# --exclude-all-symbols: the functions of the libraries are not exported
target_link_options(avslavfi PRIVATE -static -s -Wl,--gc-sections -Wl,--exclude-all-symbols)
set_target_properties(avslavfi PROPERTIES PREFIX "" LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

# one file: nothing but DLLs of Windows
add_custom_command(TARGET avslavfi POST_BUILD
  COMMAND ${CMAKE_COMMAND} "-DOBJDUMP=${CMAKE_OBJDUMP}" "-DPLUGIN=$<TARGET_FILE:avslavfi>"
          -P "${CMAKE_SOURCE_DIR}/cmake/CheckSingleFile.cmake" VERBATIM)
