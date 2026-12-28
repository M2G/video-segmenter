#ifndef VIDEO_SEGMENTER_H
#define VIDEO_SEGMENTER_H

typedef enum {
    SEG_OK  =  0,
    SEG_ERR = -1
} SegResult;

// Découpe une vidéo (H.264 ou HEVC, audio AAC/MP3/MP2/AC3/EAC3) en segments HLS, sans réencodage.
//
//   input_file       fichier d'entrée (MP4)
//   base_dirpath     dossier de sortie (doit exister)
//   output_idx_file  chemin de la playlist .m3u8
//   base_file_name   préfixe des segments : <base_file_name>-<n><base_file_ext>
//   base_file_ext    extension des segments, avec le point (".ts")
//   segment_length   durée cible d'un segment, en secondes (> 0)
//   max_list_length  0 : VOD, la playlist n'est écrite qu'une fois, à la fin (sa présence prouve
//                    que tous les segments existent). > 0 : fenêtre glissante de N segments,
//                    playlist réécrite à chaque segment.
//
// Retourne SEG_OK, ou SEG_ERR avec un message sur stderr (aucune playlist n'est alors écrite
// pour un codec non supporté).
SegResult segment_video(
    const char *input_file,
    const char *base_dirpath,
    const char *output_idx_file,
    const char *base_file_name,
    const char *base_file_ext,
    int segment_length,
    int max_list_length);

// Options facultatives.
typedef struct {
    int pipeline;   // 1 : un thread lit le fichier pendant que le thread principal écrit les segments
                    //     (utile si la lecture et l'écriture sont lentes et sur des disques différents) ;
                    // 0 : lecture et écriture dans le même thread (par défaut)
} SegOptions;

// Comme segment_video(), avec des options ('opts' peut être NULL).
SegResult segment_video_opts(
    const char *input_file,
    const char *base_dirpath,
    const char *output_idx_file,
    const char *base_file_name,
    const char *base_file_ext,
    int segment_length,
    int max_list_length,
    const SegOptions *opts);

#endif
