# FFmpeg shared libraries (headers, import libraries, DLLs).
#   -DFFMPEG_ROOT=<folder with include/ lib/ bin/>   use this build
#   -DFFMPEG_URL=<archive>                           download this build
# Default: the newest BtbN GPL build of FFmpeg master. That URL moves: LavfiVersion() reports which FFmpeg is in use.
# It is unpacked into deps/, outside the build folder. For a newer one delete deps/ and configure again.
set(FFMPEG_ROOT "" CACHE PATH "FFmpeg shared build (include, lib, bin); empty: download FFMPEG_URL")
set(FFMPEG_URL
  "https://github.com/BtbN/FFmpeg-Builds/releases/download/latest/ffmpeg-master-latest-win64-gpl-shared.zip"
  CACHE STRING "FFmpeg shared build to download when FFMPEG_ROOT is empty")

if(FFMPEG_ROOT)
  set(_ff "${FFMPEG_ROOT}")
else()
  include(FetchContent)
  set(FETCHCONTENT_BASE_DIR "${CMAKE_SOURCE_DIR}/deps")
  FetchContent_Declare(ffmpeg URL "${FFMPEG_URL}" DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
  FetchContent_MakeAvailable(ffmpeg)
  set(_ff "${ffmpeg_SOURCE_DIR}")
endif()

add_library(ffmpeg_libs INTERFACE)
target_include_directories(ffmpeg_libs SYSTEM INTERFACE "${_ff}/include")
target_link_libraries(ffmpeg_libs INTERFACE "${_ff}/lib/avcodec.lib" "${_ff}/lib/avfilter.lib" "${_ff}/lib/avutil.lib"
  "${_ff}/lib/swresample.lib")
# avfilter needs all of the others (movie= reads files through avformat / avcodec)
file(GLOB FFMPEG_DLLS "${_ff}/bin/av*.dll" "${_ff}/bin/sw*.dll")
list(FILTER FFMPEG_DLLS EXCLUDE REGEX "avdevice")
