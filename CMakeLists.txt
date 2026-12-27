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

# File d'attente entre threads + ses tests
find_package(Threads REQUIRED)
add_library(job_queue STATIC job_queue.c)
target_include_directories(job_queue PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(job_queue PUBLIC Threads::Threads)

add_executable(test_job_queue test_job_queue.c)
target_link_libraries(test_job_queue PRIVATE job_queue)

# Surveillance d'un dossier (inotify, Linux) + ses tests
add_library(watcher STATIC watcher.c)
target_include_directories(watcher PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(watcher PUBLIC job_queue)

add_executable(test_watcher test_watcher.c)
target_link_libraries(test_watcher PRIVATE watcher)
