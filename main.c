// Ligne de commande de video_segmenter : lit les arguments, crée le dossier de sortie
// et appelle segment_video() (voir video_segmenter.h).

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <sys/stat.h>

#include "video_segmenter.h"

#define MSG_SUCCESS "OK"
#define MSG_FAILURE "Fail"

int main (int argc, char *argv[]) {
    if (argc < 7) {
        fprintf(stderr, "Usage: %s <input> <output_dir> <index.m3u8> <base_name> <.ext> [segment_duration] [max_segments]\n", argv[0]);
        return SEG_ERR;
    }

    const char *input_file = argv[1];
    const char *output_dir = argv[2];
    const char *idx_file = argv[3];
    const char *base_name = argv[4];
    const char *ext = argv[5];
    int segment_duration = atoi(argv[6]);
    int max_segments = argc > 7 ? atoi(argv[7]) : 0;

    if (segment_duration <= 0) {
        fprintf(stderr, "Erreur: La durée du segment doit être positive\n");
        return SEG_ERR;
    }
    struct stat st = {0};
    if (stat(output_dir, &st) == -1) {
        if (mkdir(output_dir, 0755) != 0) {
            fprintf(stderr, "Erreur: Impossible de créer '%s': %s\n", output_dir, strerror(errno));
            return SEG_ERR;
        }
    }
    printf("=== Segmentation vidéo ===\n");
    printf("Entrée : %s\n", input_file);
    printf("Sortie : %s/%s-*%s\n", output_dir, base_name, ext);
    // SEGMENTER_PIPELINE=1 : thread de lecture séparé du thread d'écriture
    const char *pipeline_env = getenv("SEGMENTER_PIPELINE");
    SegOptions opts = { .pipeline = pipeline_env && strcmp(pipeline_env, "1") == 0 };

    SegResult result = segment_video_opts(
        input_file,
        output_dir,
        idx_file,
        base_name,
        ext,
        segment_duration,
        max_segments,
        &opts);


    printf("\n%s\n", result == SEG_OK ? MSG_SUCCESS : MSG_FAILURE);
    return result;
}
