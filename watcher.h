#ifndef WATCHER_H
#define WATCHER_H

#include "job_queue.h"

// Surveille un dossier et met dans la file les fichiers .mp4 à traiter.
//
// Un fichier est annoncé dans deux cas :
//   - il est renommé dans le dossier (IN_MOVED_TO) : c'est ce que fait l'API après un upload ;
//   - il est fermé après écriture (IN_CLOSE_WRITE) : c'est ce que fait un simple 'cp'.
// Les fichiers cachés (nom qui commence par '.', comme .tmp-xxx.part) sont ignorés.
//
// Filet de sécurité : tous les 'rescan_ms' millisecondes, le dossier est parcouru en entier,
// pour rattraper un événement perdu. Les doublons sont écartés par la file.

typedef struct Watcher Watcher;

// Crée le watcher (le dossier doit exister). rescan_ms <= 0 : pas de parcours périodique.
// Retourne NULL en cas d'erreur (inotify indisponible, dossier absent...).
Watcher *watcher_create(const char *dir, JobQueue *queue, int rescan_ms);

// Parcourt le dossier et met tous les .mp4 présents dans la file.
// Retourne le nombre de fichiers ajoutés, ou -1 en cas d'erreur.
int watcher_scan(Watcher *w);

// Boucle de surveillance : bloque jusqu'à watcher_stop(). Retourne 0 si arrêt demandé, -1 si erreur.
// Peut bloquer sur la file si elle est pleine (contre-pression) : pour arrêter proprement,
// appeler job_queue_close() puis watcher_stop(). Si la file est fermée, watcher_run() retourne 0.
int watcher_run(Watcher *w);

// Demande l'arrêt de watcher_run(). Peut être appelée depuis un autre thread
// ou depuis un gestionnaire de signal.
void watcher_stop(Watcher *w);

// Libère le watcher. watcher_run() doit être terminé.
void watcher_destroy(Watcher *w);

#endif
