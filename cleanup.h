#ifndef CLEANUP_H
#define CLEANUP_H

#include <time.h>

// Nettoyage des anciens fichiers : remplace cleanup_old_files de video_processor.sh.
//
// Sont supprimés, s'ils n'ont pas été modifiés depuis plus de 'retention_days' jours :
//   - les vidéos .mp4 de done_dir et error_dir (les fichiers directement dans ces dossiers) ;
//   - les sous-dossiers de output_dir (un dossier de segments par vidéo), avec leur contenu.
//
// Sécurités :
//   - rien n'est supprimé hors de ces dossiers ; les liens symboliques ne sont jamais suivis ;
//   - un dossier de sortie est jugé sur sa date de modification : tant que le segmenteur
//     y écrit, elle est récente, donc il n'est pas touché ;
//   - un dossier de configuration vide, "/" ou "." est refusé.

typedef struct {
    const char *done_dir;
    const char *error_dir;
    const char *output_dir;
    int         retention_days;    // > 0
} CleanupConfig;

typedef struct {
    int files_removed;             // vidéos supprimées
    int dirs_removed;              // dossiers de segments supprimés
    int errors;                    // éléments qu'on n'a pas pu supprimer
} CleanupStats;

// 'now' sert de référence (passer time(NULL) ; les tests passent une date choisie).
// Retourne 0, ou -1 si la configuration est invalide.
int cleanup_run(const CleanupConfig *cfg, time_t now, CleanupStats *stats);

#endif
