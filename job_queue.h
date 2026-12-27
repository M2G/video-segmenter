#ifndef JOB_QUEUE_H
#define JOB_QUEUE_H

#include <stddef.h>

// File d'attente FIFO bornée, sûre entre threads, de chemins de fichiers à traiter.
//
//   - job_queue_push() bloque tant que la file est pleine (contre-pression : un watcher
//     rapide ne peut pas empiler sans limite) ;
//   - job_queue_pop() bloque tant que la file est vide ;
//   - job_queue_close() réveille tout le monde : les éléments restants peuvent encore être
//     retirés, puis job_queue_pop() retourne NULL, ce qui dit aux workers de s'arrêter.

typedef struct JobQueue JobQueue;

typedef enum {
    JQ_PUSHED    =  0,  // ajouté
    JQ_DUPLICATE =  1,  // déjà en attente dans la file : ignoré
    JQ_CLOSED    = -1,  // file fermée : refusé
    JQ_NOMEM     = -2   // mémoire insuffisante
} JobQueuePush;

// Crée une file de 'capacity' éléments (> 0). Retourne NULL en cas d'erreur.
JobQueue *job_queue_create(size_t capacity);

// Libère la file et les éléments encore en attente. Aucun thread ne doit plus l'utiliser :
// fermer la file et attendre la fin des threads avant d'appeler cette fonction.
void job_queue_destroy(JobQueue *q);

// Ajoute une copie de 'path'. Bloque si la file est pleine.
// Seuls les éléments encore en attente sont comparés : un chemin déjà retiré par un worker
// peut être ajouté de nouveau (c'est au processeur de savoir ce qui est en cours).
JobQueuePush job_queue_push(JobQueue *q, const char *path);

// Retire le plus ancien élément. Bloque si la file est vide et ouverte.
// Retourne NULL quand la file est fermée ET vide. L'appelant libère le résultat avec free().
char *job_queue_pop(JobQueue *q);

// Ferme la file : plus aucun ajout, les workers se terminent une fois la file vidée.
void job_queue_close(JobQueue *q);

// Nombre d'éléments en attente.
size_t job_queue_size(JobQueue *q);

#endif
