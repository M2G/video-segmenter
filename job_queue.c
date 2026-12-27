#include "job_queue.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

struct JobQueue {
    pthread_mutex_t lock;
    pthread_cond_t  not_empty;
    pthread_cond_t  not_full;
    char          **items;     // tampon circulaire
    size_t          capacity;
    size_t          head;      // index du plus ancien élément
    size_t          count;
    int             closed;
};

JobQueue *job_queue_create(size_t capacity) {
    if (capacity == 0) return NULL;

    JobQueue *q = calloc(1, sizeof(*q));
    if (!q) return NULL;

    q->items = calloc(capacity, sizeof(*q->items));
    if (!q->items) {
        free(q);
        return NULL;
    }
    q->capacity = capacity;

    if (pthread_mutex_init(&q->lock, NULL) != 0) goto fail_mutex;
    if (pthread_cond_init(&q->not_empty, NULL) != 0) goto fail_not_empty;
    if (pthread_cond_init(&q->not_full, NULL) != 0) goto fail_not_full;
    return q;

fail_not_full:
    pthread_cond_destroy(&q->not_empty);
fail_not_empty:
    pthread_mutex_destroy(&q->lock);
fail_mutex:
    free(q->items);
    free(q);
    return NULL;
}

void job_queue_destroy(JobQueue *q) {
    if (!q) return;

    for (size_t i = 0; i < q->count; i++) {
        free(q->items[(q->head + i) % q->capacity]);
    }
    pthread_cond_destroy(&q->not_full);
    pthread_cond_destroy(&q->not_empty);
    pthread_mutex_destroy(&q->lock);
    free(q->items);
    free(q);
}

// À appeler verrou pris.
static int contains_locked(const JobQueue *q, const char *path) {
    for (size_t i = 0; i < q->count; i++) {
        if (strcmp(q->items[(q->head + i) % q->capacity], path) == 0) return 1;
    }
    return 0;
}

JobQueuePush job_queue_push(JobQueue *q, const char *path) {
    size_t len = strlen(path) + 1;
    char *copy = malloc(len);
    if (!copy) return JQ_NOMEM;
    memcpy(copy, path, len);

    pthread_mutex_lock(&q->lock);
    for (;;) {
        if (q->closed) {
            pthread_mutex_unlock(&q->lock);
            free(copy);
            return JQ_CLOSED;
        }
        if (contains_locked(q, path)) {
            pthread_mutex_unlock(&q->lock);
            free(copy);
            return JQ_DUPLICATE;
        }
        if (q->count < q->capacity) break;
        pthread_cond_wait(&q->not_full, &q->lock);
    }

    q->items[(q->head + q->count) % q->capacity] = copy;
    q->count++;
    pthread_cond_signal(&q->not_empty);
    pthread_mutex_unlock(&q->lock);
    return JQ_PUSHED;
}

char *job_queue_pop(JobQueue *q) {
    pthread_mutex_lock(&q->lock);
    while (q->count == 0 && !q->closed) {
        pthread_cond_wait(&q->not_empty, &q->lock);
    }

    if (q->count == 0) {            // fermée et vide
        pthread_mutex_unlock(&q->lock);
        return NULL;
    }

    char *item = q->items[q->head];
    q->items[q->head] = NULL;
    q->head = (q->head + 1) % q->capacity;
    q->count--;
    pthread_cond_signal(&q->not_full);
    pthread_mutex_unlock(&q->lock);
    return item;
}

void job_queue_close(JobQueue *q) {
    pthread_mutex_lock(&q->lock);
    q->closed = 1;
    pthread_cond_broadcast(&q->not_empty);
    pthread_cond_broadcast(&q->not_full);
    pthread_mutex_unlock(&q->lock);
}

size_t job_queue_size(JobQueue *q) {
    pthread_mutex_lock(&q->lock);
    size_t n = q->count;
    pthread_mutex_unlock(&q->lock);
    return n;
}
