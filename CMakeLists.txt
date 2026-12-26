cmake_minimum_required(VERSION 3.20)
project(video_segmenter C)
set(CMAKE_C_STANDARD 11)

find_package(Threads REQUIRED)

add_executable(video_segmenter video_segmenter.c)
target_link_libraries(video_segmenter PRIVATE avformat avcodec avutil m Threads::Threads)

add_executable(test_video_segmenter test_video_segmenter.c)
target_link_libraries(test_video_segmenter PRIVATE avformat avcodec avutil m Threads::Threads)
