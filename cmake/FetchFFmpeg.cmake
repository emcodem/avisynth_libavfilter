# FFmpeg as static libraries, with all libraries it uses, made by tools/ffmpeg/build.sh:
#   include/  FFmpeg and Vulkan headers      lib/      the libraries       libs.txt  their order for the linker
#   runtime/  the runtime libraries of the gcc they were built with
#
#   -DFFMPEG_ROOT=<folder with these>        use this one
#   -DFFMPEG_URL=<zip>                       download this one, into deps/
set(FFMPEG_ROOT "" CACHE PATH "folder made by tools/ffmpeg/build.sh; empty: download FFMPEG_URL")
set(FFMPEG_URL "https://github.com/emcodem/avisynth_libavfilter/releases/download/ffmpeg-N-130772/ffmpeg-static-win64.zip"
  CACHE STRING "static FFmpeg to download when FFMPEG_ROOT is empty")
set(FFMPEG_SHA256 "a020f8291267d18f627ae4b1821a2b3fccf35cdbf3b1e0d2714da3fb027d7bc5" CACHE STRING "of FFMPEG_URL")

if(FFMPEG_ROOT)
  file(TO_CMAKE_PATH "${FFMPEG_ROOT}" _ff)
else()
  include(FetchContent)
  set(FETCHCONTENT_BASE_DIR "${CMAKE_SOURCE_DIR}/deps")
  FetchContent_Declare(ffmpeg_static URL "${FFMPEG_URL}" URL_HASH "SHA256=${FFMPEG_SHA256}" DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
  FetchContent_MakeAvailable(ffmpeg_static)
  set(_ff "${ffmpeg_static_SOURCE_DIR}")
endif()

file(STRINGS "${_ff}/libs.txt" _libs)
separate_arguments(_libs UNIX_COMMAND "${_libs}")
add_library(ffmpeg_libs INTERFACE)
target_include_directories(ffmpeg_libs SYSTEM INTERFACE "${_ff}/include")
target_link_directories(ffmpeg_libs INTERFACE "${_ff}/runtime" "${_ff}/lib")
target_link_options(ffmpeg_libs INTERFACE "-B${_ff}/runtime")
target_link_libraries(ffmpeg_libs INTERFACE -Wl,--start-group ${_libs} -Wl,--end-group)
