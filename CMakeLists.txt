cmake_minimum_required(VERSION 3.20)
project(video_segmenter C)
set(CMAKE_C_STANDARD 11)

# Programme : ligne de commande (main.c) + bibliothèque de segmentation (video_segmenter.c)
add_executable(video_segmenter main.c video_segmenter.c)
target_link_libraries(video_segmenter PRIVATE avformat avcodec avutil m)

# Tests : test "boîte blanche", le .c est inclus directement par le fichier de test
add_executable(test_video_segmenter test_video_segmenter.c)
target_include_directories(test_video_segmenter PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(test_video_segmenter PRIVATE avformat avcodec avutil m)
