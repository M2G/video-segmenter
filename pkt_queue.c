#include "pkt_queue.h"

#include <pthread.h>
#include <stdlib.h>

struct PktQueue {
    pthread_mutex_t lock;
    pthread_cond_t  not_empty;
    pthread_cond_t  not_full;
    AVPacket      **items;       // tampon circulaire
    size_t          capacity;
    size_t          head;
    size_t          count;
    size_t          bytes;       // octets des paquets en attente
    size_t          max_bytes;
    int             closed;
    int             aborted;
};

PktQueue *pkt_queue_create(size_t max_packets, size_t max_bytes) {
    if (max_packets == 0 || max_bytes == 0) return NULL;

    PktQueue *q = calloc(1, sizeof(*q));
    if (!q) return NULL;
    q->items = calloc(max_packets, sizeof(*q->items));
    if (!q->items) { free(q); return NULL; }
    q->capacity = max_packets;
    q->max_bytes = max_bytes;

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

void pkt_queue_destroy(PktQueue *q) {
    if (!q) return;
    for (size_t i = 0; i < q->count; i++) {
        AVPacket *p = q->items[(q->head + i) % q->capacity];
        av_packet_free(&p);
    }
    pthread_cond_destroy(&q->not_full);
    pthread_cond_destroy(&q->not_empty);
    pthread_mutex_destroy(&q->lock);
    free(q->items);
    free(q);
}

int pkt_queue_push(PktQueue *q, AVPacket *pkt) {
    size_t size = pkt->size > 0 ? (size_t)pkt->size : 0;

    // Le paquet est préparé avant de prendre le verrou
    AVPacket *copy = av_packet_alloc();
    if (!copy) return -1;

    pthread_mutex_lock(&q->lock);
    for (;;) {
        if (q->aborted || q->closed) {
            pthread_mutex_unlock(&q->lock);
            av_packet_free(&copy);
            return -1;
        }
        int room_count = q->count < q->capacity;
        int room_bytes = q->bytes + size <= q->max_bytes || q->count == 0;   // gros paquet : seul
        if (room_count && room_bytes) break;
        pthread_cond_wait(&q->not_full, &q->lock);
    }

    av_packet_move_ref(copy, pkt);
    q->items[(q->head + q->count) % q->capacity] = copy;
    q->count++;
    q->bytes += size;
    pthread_cond_signal(&q->not_empty);
    pthread_mutex_unlock(&q->lock);
    return 0;
}

int pkt_queue_pop(PktQueue *q, AVPacket *pkt) {
    pthread_mutex_lock(&q->lock);
    while (q->count == 0 && !q->closed && !q->aborted) {
        pthread_cond_wait(&q->not_empty, &q->lock);
    }
    if (q->aborted) {
        pthread_mutex_unlock(&q->lock);
        return -1;
    }
    if (q->count == 0) {            // fermée et vide
        pthread_mutex_unlock(&q->lock);
        return 0;
    }

    AVPacket *item = q->items[q->head];
    q->items[q->head] = NULL;
    q->head = (q->head + 1) % q->capacity;
    q->count--;
    q->bytes -= item->size > 0 ? (size_t)item->size : 0;
    pthread_cond_signal(&q->not_full);
    pthread_mutex_unlock(&q->lock);

    av_packet_move_ref(pkt, item);
    av_packet_free(&item);
    return 1;
}

void pkt_queue_close(PktQueue *q) {
    pthread_mutex_lock(&q->lock);
    q->closed = 1;
    pthread_cond_broadcast(&q->not_empty);
    pthread_cond_broadcast(&q->not_full);
    pthread_mutex_unlock(&q->lock);
}

void pkt_queue_abort(PktQueue *q) {
    pthread_mutex_lock(&q->lock);
    q->aborted = 1;
    pthread_cond_broadcast(&q->not_empty);
    pthread_cond_broadcast(&q->not_full);
    pthread_mutex_unlock(&q->lock);
}
