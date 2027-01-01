cmake_minimum_required(VERSION 3.20)
project(video_segmenter C)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

# Les tests sont compilés par défaut. Le Dockerfile les désactive pour l'image finale
# (-DBUILD_TESTS=OFF) : seuls les sources du programme sont alors nécessaires.
option(BUILD_TESTS "Compiler les tests unitaires" ON)

find_package(Threads REQUIRED)

add_compile_options(-Wall -Wextra -Wshadow)

# --- Bibliothèques --------------------------------------------------------------------------------

# File de paquets FFmpeg entre le thread de lecture et le thread d'écriture
add_library(pkt_queue STATIC pkt_queue.c)
target_include_directories(pkt_queue PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(pkt_queue PUBLIC avcodec avutil Threads::Threads)

# File d'attente entre threads
add_library(job_queue STATIC job_queue.c)
target_include_directories(job_queue PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(job_queue PUBLIC Threads::Threads)

# Surveillance d'un dossier (inotify, Linux)
add_library(watcher STATIC watcher.c)
target_include_directories(watcher PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(watcher PUBLIC job_queue)

# Traitement d'une vidéo dans un sous-processus
add_library(processor STATIC processor.c)
target_include_directories(processor PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

# Nettoyage des anciens fichiers
add_library(cleanup STATIC cleanup.c)
target_include_directories(cleanup PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

# Service : watcher + file + workers + nettoyage + arrêt propre
add_library(service STATIC service.c)
target_link_libraries(service PUBLIC processor watcher job_queue cleanup Threads::Threads)

# --- Programmes -----------------------------------------------------------------------------------

# Ligne de commande (main.c) + bibliothèque de segmentation (video_segmenter.c)
add_executable(video_segmenter main.c video_segmenter.c)
target_link_libraries(video_segmenter PRIVATE pkt_queue avformat avcodec avutil m)

add_executable(video_service service_main.c)
target_link_libraries(video_service PRIVATE service)

# --- Tests ----------------------------------------------------------------------------------------

if(BUILD_TESTS)
    enable_testing()

    # add_unit_test(<nom> <bibliothèques...>) : compile test_<nom>.c et l'enregistre dans ctest
    function(add_unit_test name)
        add_executable(test_${name} test_${name}.c)
        target_link_libraries(test_${name} PRIVATE ${ARGN})
        add_test(NAME ${name} COMMAND test_${name})
    endfunction()

    add_unit_test(pkt_queue pkt_queue)
    add_unit_test(job_queue job_queue)
    add_unit_test(watcher watcher)
    add_unit_test(processor processor Threads::Threads)
    add_unit_test(cleanup cleanup)
    add_unit_test(service service)

    # test "boîte blanche" : le .c testé est inclus directement par le fichier de test
    add_unit_test(video_segmenter pkt_queue avformat avcodec avutil m)
    target_include_directories(test_video_segmenter PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
endif()
