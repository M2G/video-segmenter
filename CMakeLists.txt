cmake_minimum_required(VERSION 3.20)
project(video_segmenter C)
set(CMAKE_C_STANDARD 11)

find_package(Threads REQUIRED)

# File de paquets FFmpeg entre le thread de lecture et le thread d'écriture + ses tests
add_library(pkt_queue STATIC pkt_queue.c)
target_include_directories(pkt_queue PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(pkt_queue PUBLIC avcodec avutil Threads::Threads)

add_executable(test_pkt_queue test_pkt_queue.c)
target_link_libraries(test_pkt_queue PRIVATE pkt_queue)

# Programme : ligne de commande (main.c) + bibliothèque de segmentation (video_segmenter.c)
add_executable(video_segmenter main.c video_segmenter.c)
target_link_libraries(video_segmenter PRIVATE pkt_queue avformat avcodec avutil m)

# Tests : test "boîte blanche", le .c est inclus directement par le fichier de test
add_executable(test_video_segmenter test_video_segmenter.c)
target_include_directories(test_video_segmenter PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(test_video_segmenter PRIVATE pkt_queue avformat avcodec avutil m)

# File d'attente entre threads + ses tests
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

# Traitement d'une vidéo dans un sous-processus + ses tests
add_library(processor STATIC processor.c)
target_include_directories(processor PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

add_executable(test_processor test_processor.c)
target_link_libraries(test_processor PRIVATE processor Threads::Threads)

# Nettoyage des anciens fichiers + ses tests
add_library(cleanup STATIC cleanup.c)
target_include_directories(cleanup PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

add_executable(test_cleanup test_cleanup.c)
target_link_libraries(test_cleanup PRIVATE cleanup)

# Service : watcher + file + workers + nettoyage + arrêt propre, et le programme video_service
add_library(service STATIC service.c)
target_link_libraries(service PUBLIC processor watcher job_queue cleanup Threads::Threads)

add_executable(video_service service_main.c)
target_link_libraries(video_service PRIVATE service)

add_executable(test_service test_service.c)
target_link_libraries(test_service PRIVATE service)
