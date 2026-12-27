#ifndef SERVICE_H
#define SERVICE_H

#include "processor.h"

// Le service : assemble le watcher, la file, un pool de workers et le nettoyage.
// Remplace la boucle de video_processor.sh.
//
//            +---------+     +-----------+     +-----------------------+
//   dossier  | watcher | --> | job_queue | --> | N workers             |
//   surveillé|(inotify)|     | (bornée)  |     |  processor_process()  |
//            +---------+     +-----------+     |  -> sous-processus    |
//                                              +-----------------------+
//   + un thread de nettoyage (toutes les cleanup_interval_s secondes)
//   + un thread qui attend SIGTERM / SIGINT pour un arrêt propre
//
// Démarrage : les vidéos restées dans processing/ (service arrêté en cours de route) sont
// reprises, puis le dossier surveillé est parcouru.
//
// Arrêt : plus aucune vidéo n'est démarrée, les traitements en cours se terminent, les
// vidéos encore en attente restent dans le dossier surveillé pour le prochain démarrage.
//
// Un verrou (flock) empêche deux services de travailler sur le même dossier. Il est libéré
// automatiquement si le programme s'arrête, même brutalement.

typedef struct {
    ProcessorConfig proc;        // dossiers de travail, segmenteur, journal...
    const char *watch_dir;       // dossier surveillé (reçoit les .mp4)
    const char *lock_path;       // fichier de verrou

    int max_parallel;            // nombre de workers, >= 1
    int rescan_ms;               // parcours de sécurité du dossier ; 0 = aucun
    int queue_capacity;          // 0 = 64

    int retention_days;          // 0 = pas de nettoyage automatique
    int cleanup_interval_s;      // 0 = 3600
} ServiceConfig;

typedef struct {
    int processed;               // vidéos traitées avec succès
    int failed;                  // vidéos en échec
} ServiceStats;

typedef enum {
    SERVICE_WATCH,               // surveille sans fin, jusqu'à SIGTERM / SIGINT
    SERVICE_ONCE                 // traite ce qui est présent, puis s'arrête
} ServiceMode;

typedef enum {
    SERVICE_OK         =  0,
    SERVICE_SOME_FAILED =  1,    // mode ONCE : au moins une vidéo en échec
    SERVICE_LOCKED     =  2,     // un autre service tourne déjà
    SERVICE_ERROR      = -1      // configuration invalide ou erreur système
} ServiceResult;

// Lance le service et bloque jusqu'à son arrêt. Un seul service par processus.
// Pendant l'exécution, SIGTERM et SIGINT sont captés par le service.
ServiceResult service_run(const ServiceConfig *cfg, ServiceMode mode, ServiceStats *stats);

// Demande l'arrêt du service en cours (utile aux tests ; sinon utiliser SIGTERM).
// Sans effet si aucun service ne tourne.
void service_request_stop(void);

#endif
