# The console's half of the check (title.c), an xsdk title linking FFmpeg-xenon's static libraries:
#   cmake -B build -DCMAKE_TOOLCHAIN_FILE=<xsdk>/cmake/xsdk.cmake -DFFMPEG_XSDK=<build_ffmpeg.sh's out> && cmake --build build
# xsdk/tests/build_check.sh does this, and the rest.
cmake_minimum_required(VERSION 3.25)
project(ffcheck C)

set(FFMPEG_XSDK "$ENV{HOME}/build/ffmpeg-xsdk" CACHE PATH "build_ffmpeg.sh's out folder")

add_executable(ffcheck title.c check.c)
set_target_properties(ffcheck PROPERTIES C_STANDARD 17 C_EXTENSIONS ON)
target_compile_options(ffcheck PRIVATE -O2 -Wall -Wextra -fno-tree-vectorize -fno-tree-slp-vectorize)
target_include_directories(ffcheck PRIVATE "${FFMPEG_XSDK}/include")
# In the order they need each other; xsdk links them in one group with its own library and newlib anyway.
foreach(library avformat avcodec swscale swresample avutil z)
	target_link_libraries(ffcheck PRIVATE "${FFMPEG_XSDK}/lib/lib${library}.a")
endforeach()
set_property(TARGET ffcheck APPEND PROPERTY LINK_DEPENDS "${FFMPEG_XSDK}/ffmpeg-xenon.commit")
xsdk_add_xex(ffcheck TITLE_ID 0x46464D43 NAME "FFmpeg-xenon check")
