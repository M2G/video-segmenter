#ifndef PROCESSOR_H
#define PROCESSOR_H

#include <stdio.h>

// Traitement d'UNE vidéo : remplace la fonction process_video de video_processor.sh.
//
// Étapes :
//   1. le fichier est déplacé dans processing_dir (s'il y est déjà, par exemple après un
//      redémarrage, il y reste) ;
//   2. contrôle de stabilité de la taille (optionnel) ;
//   3. le segmenteur est lancé dans un SOUS-PROCESSUS : s'il plante ou s'il dépasse le délai,
//      le programme principal n'est pas touché ;
//   4. succès : le fichier va dans done_dir et info.txt est écrit à côté des segments ;
//      échec : le fichier va dans error_dir.
//
// La fonction peut être appelée en même temps depuis plusieurs threads, pour des vidéos
// différentes. La configuration n'est jamais modifiée.

typedef struct {
    const char *output_dir;        // un sous-dossier par vidéo y est créé (nom du fichier sans .mp4)
    const char *processing_dir;
    const char *done_dir;
    const char *error_dir;
    const char *segmenter_path;    // binaire video_segmenter

    int         segment_duration;  // secondes
    int         max_segments;      // 0 = mode VOD (playlist complète écrite à la fin)
    const char *extension;         // ".ts"

    int         stability_check;   // 1 : attendre que la taille ne bouge plus ; 0 : pas de contrôle
    int         stability_wait_ms; // pause entre deux mesures de taille ; 0 = 2000

    int         timeout_s;         // durée maximale de la segmentation ; 0 = illimité

    FILE       *log_file;          // journal ; DOIT être ouvert en ajout ("a"), le sous-processus y écrit aussi
    FILE       *echo;              // copie de nos lignes de journal (par exemple stdout) ; peut être NULL
} ProcessorConfig;

typedef struct {
    long long bytes;               // taille de la vidéo
    int       stability_ms;
    int       segment_ms;
    int       segments;            // nombre de segments produits
} ProcessResult;

// Écrit une ligne datée dans le journal (et dans la copie). Une ligne = un seul fputs.
// is_error : la ligne commence par "ERROR: ".
void processor_log(const ProcessorConfig *cfg, int is_error, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

// Crée un dossier et ses parents (comme mkdir -p). 0 ou -1.
int processor_mkdir_p(const char *path);

// Crée processing_dir, done_dir, error_dir et output_dir s'ils n'existent pas. 0 ou -1.
int processor_prepare(const ProcessorConfig *cfg);

// Traite la vidéo. Retourne 0 si la segmentation a réussi, -1 sinon.
// 'result' peut être NULL.
int processor_process(const ProcessorConfig *cfg, const char *input_path, ProcessResult *result);

#endif
