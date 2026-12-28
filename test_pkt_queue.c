// test_pkt_queue.c
//
// Tests de pkt_queue.c (file de paquets FFmpeg entre un thread lecteur et un thread écrivain).
//
// Compilation :
//   gcc -Wall -Wextra -O1 -g -pthread test_pkt_queue.c pkt_queue.c $(pkg-config --cflags --libs libavcodec libavutil) -o test_pkt_queue
// Avec les outils de vérification : ajouter -fsanitize=thread, ou -fsanitize=address,undefined
//
// Exécution :
//   ./test_pkt_queue

#define _GNU_SOURCE
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "pkt_queue.h"

static int tests_run    = 0;
static int tests_passed = 0;

#define TEST_ASSERT(cond, msg)                                              \
    do {                                                                    \
        tests_run++;                                                        \
        if (cond) { tests_passed++; printf("  PASS: %s\n", msg); }          \
        else      { printf("  FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); } \
    } while (0)

// Paquet de 'size' octets dont tous les octets valent (pts & 0xff), avec ce pts.
static AVPacket *make_packet(int64_t pts, int size) {
    AVPacket *p = av_packet_alloc();
    if (!p || av_new_packet(p, size) < 0) { fprintf(stderr, "allocation\n"); exit(2); }
    memset(p->data, (int)(pts & 0xff), (size_t)size);
    p->pts = pts;
    p->dts = pts;
    return p;
}

static int push_new(PktQueue *q, int64_t pts, int size) {
    AVPacket *p = make_packet(pts, size);
    int rc = pkt_queue_push(q, p);
    av_packet_free(&p);
    return rc;
}

// Retire un paquet et vérifie pts et contenu. Retourne 1 si correct.
static int pop_is(PktQueue *q, int64_t pts, int size) {
    AVPacket *p = av_packet_alloc();
    int rc = pkt_queue_pop(q, p);
    int ok = rc == 1 && p->pts == pts && p->size == size &&
             (size == 0 || (p->data[0] == (uint8_t)(pts & 0xff) && p->data[size - 1] == (uint8_t)(pts & 0xff)));
    av_packet_free(&p);
    return ok;
}

// ---------------------------------------------------------------------------

static void test_create_invalid(void) {
    printf("\n[create] bornes nulles refusées\n");
    TEST_ASSERT(pkt_queue_create(0, 100) == NULL, "0 paquet refusé");
    TEST_ASSERT(pkt_queue_create(10, 0) == NULL, "0 octet refusé");
}

static void test_fifo_and_content(void) {
    printf("\n[fifo] ordre et contenu conservés\n");
    PktQueue *q = pkt_queue_create(4, 1 << 20);
    push_new(q, 1, 100);
    push_new(q, 2, 200);
    push_new(q, 3, 50);
    TEST_ASSERT(pop_is(q, 1, 100), "premier paquet");
    TEST_ASSERT(pop_is(q, 2, 200), "deuxième paquet");
    TEST_ASSERT(pop_is(q, 3, 50), "troisième paquet");
    pkt_queue_destroy(q);
}

static void test_wraparound(void) {
    printf("\n[tampon circulaire] ordre conservé après un tour\n");
    PktQueue *q = pkt_queue_create(3, 1 << 20);
    push_new(q, 1, 10); push_new(q, 2, 10); push_new(q, 3, 10);
    TEST_ASSERT(pop_is(q, 1, 10), "pop 1");
    push_new(q, 4, 10);
    TEST_ASSERT(pop_is(q, 2, 10) && pop_is(q, 3, 10) && pop_is(q, 4, 10), "2, 3, 4 dans l'ordre");
    pkt_queue_destroy(q);
}

static void test_close_drains(void) {
    printf("\n[close] les paquets restants sont servis, puis fin de flux\n");
    PktQueue *q = pkt_queue_create(4, 1 << 20);
    push_new(q, 1, 10);
    pkt_queue_close(q);
    TEST_ASSERT(push_new(q, 2, 10) == -1, "push refusé après close");
    TEST_ASSERT(pop_is(q, 1, 10), "le paquet restant est servi");
    AVPacket *p = av_packet_alloc();
    TEST_ASSERT(pkt_queue_pop(q, p) == 0, "puis fin de flux (0)");
    av_packet_free(&p);
    pkt_queue_destroy(q);
}

static void test_abort(void) {
    printf("\n[abort] les paquets restants sont perdus\n");
    PktQueue *q = pkt_queue_create(4, 1 << 20);
    push_new(q, 1, 10);
    pkt_queue_abort(q);
    AVPacket *p = av_packet_alloc();
    TEST_ASSERT(pkt_queue_pop(q, p) == -1, "pop retourne -1");
    TEST_ASSERT(push_new(q, 2, 10) == -1, "push retourne -1");
    av_packet_free(&p);
    pkt_queue_destroy(q);
}

static void test_destroy_with_leftovers(void) {
    printf("\n[destroy] les paquets restants sont libérés\n");
    PktQueue *q = pkt_queue_create(8, 1 << 20);
    for (int i = 0; i < 5; i++) push_new(q, i, 1000);
    pkt_queue_destroy(q);
    TEST_ASSERT(1, "destroy sans fuite (vérifié par ASan)");
}

// ---------------------------------------------------------------------------
// Avec threads
// ---------------------------------------------------------------------------

typedef struct { PktQueue *q; int64_t pts; int size; int rc; atomic_int done; } PushArg;

static void *push_thread(void *p) {
    PushArg *a = p;
    a->rc = push_new(a->q, a->pts, a->size);
    atomic_store(&a->done, 1);
    return NULL;
}

typedef struct { PktQueue *q; int rc; atomic_int done; } PopArg;

static void *pop_thread(void *p) {
    PopArg *a = p;
    AVPacket *pkt = av_packet_alloc();
    a->rc = pkt_queue_pop(a->q, pkt);
    av_packet_free(&pkt);
    atomic_store(&a->done, 1);
    return NULL;
}

static void test_blocks_when_full_by_count(void) {
    printf("\n[file pleine : nombre] push attend qu'une place se libère\n");
    PktQueue *q = pkt_queue_create(2, 1 << 20);
    push_new(q, 1, 10); push_new(q, 2, 10);

    PushArg a = { .q = q, .pts = 3, .size = 10, .rc = -9 };
    atomic_init(&a.done, 0);
    pthread_t t;
    pthread_create(&t, NULL, push_thread, &a);
    usleep(100 * 1000);
    TEST_ASSERT(atomic_load(&a.done) == 0, "push de 3 attend");
    TEST_ASSERT(pop_is(q, 1, 10), "pop libère une place");
    pthread_join(t, NULL);
    TEST_ASSERT(a.rc == 0, "push de 3 réussit");
    TEST_ASSERT(pop_is(q, 2, 10) && pop_is(q, 3, 10), "ordre conservé");
    pkt_queue_destroy(q);
}

static void test_blocks_when_full_by_bytes(void) {
    printf("\n[file pleine : octets] la borne en octets bloque aussi\n");
    PktQueue *q = pkt_queue_create(100, 1000);
    push_new(q, 1, 600);

    PushArg a = { .q = q, .pts = 2, .size = 600, .rc = -9 };   // 1200 > 1000
    atomic_init(&a.done, 0);
    pthread_t t;
    pthread_create(&t, NULL, push_thread, &a);
    usleep(100 * 1000);
    TEST_ASSERT(atomic_load(&a.done) == 0, "push de 600 octets attend (600 + 600 > 1000)");
    TEST_ASSERT(pop_is(q, 1, 600), "pop libère 600 octets");
    pthread_join(t, NULL);
    TEST_ASSERT(a.rc == 0, "push réussit");
    pkt_queue_destroy(q);
}

static void test_oversized_packet(void) {
    printf("\n[gros paquet] un paquet plus gros que la borne passe seul\n");
    PktQueue *q = pkt_queue_create(10, 1000);
    TEST_ASSERT(push_new(q, 1, 5000) == 0, "paquet de 5000 octets accepté dans une file vide");

    PushArg a = { .q = q, .pts = 2, .size = 10, .rc = -9 };
    atomic_init(&a.done, 0);
    pthread_t t;
    pthread_create(&t, NULL, push_thread, &a);
    usleep(100 * 1000);
    TEST_ASSERT(atomic_load(&a.done) == 0, "le suivant attend tant que le gros paquet est là");
    TEST_ASSERT(pop_is(q, 1, 5000), "le gros paquet sort");
    pthread_join(t, NULL);
    TEST_ASSERT(a.rc == 0, "le suivant passe");
    pkt_queue_destroy(q);
}

static void test_pop_blocks_until_push(void) {
    printf("\n[pop bloquant] attend un paquet\n");
    PktQueue *q = pkt_queue_create(4, 1 << 20);
    PopArg a = { .q = q, .rc = -9 };
    atomic_init(&a.done, 0);
    pthread_t t;
    pthread_create(&t, NULL, pop_thread, &a);
    usleep(100 * 1000);
    TEST_ASSERT(atomic_load(&a.done) == 0, "pop attend");
    push_new(q, 1, 10);
    pthread_join(t, NULL);
    TEST_ASSERT(a.rc == 1, "pop reçoit le paquet");
    pkt_queue_destroy(q);
}

static void test_abort_wakes_producer(void) {
    printf("\n[abort] réveille un producteur bloqué\n");
    PktQueue *q = pkt_queue_create(1, 1 << 20);
    push_new(q, 1, 10);
    PushArg a = { .q = q, .pts = 2, .size = 10, .rc = -9 };
    atomic_init(&a.done, 0);
    pthread_t t;
    pthread_create(&t, NULL, push_thread, &a);
    usleep(100 * 1000);
    TEST_ASSERT(atomic_load(&a.done) == 0, "producteur bloqué");
    pkt_queue_abort(q);
    pthread_join(t, NULL);
    TEST_ASSERT(a.rc == -1, "push retourne -1");
    pkt_queue_destroy(q);
}

static void test_close_wakes_consumer(void) {
    printf("\n[close] réveille un consommateur bloqué\n");
    PktQueue *q = pkt_queue_create(4, 1 << 20);
    PopArg a = { .q = q, .rc = -9 };
    atomic_init(&a.done, 0);
    pthread_t t;
    pthread_create(&t, NULL, pop_thread, &a);
    usleep(100 * 1000);
    pkt_queue_close(q);
    pthread_join(t, NULL);
    TEST_ASSERT(a.rc == 0, "pop retourne 0 (fin de flux)");
    pkt_queue_destroy(q);
}

// Un producteur, un consommateur, 20 000 paquets de tailles variées, petite file.
#define STRESS_COUNT 20000

typedef struct { PktQueue *q; } StressArg;
static atomic_int stress_bad;
static atomic_int stress_received;

static void *stress_producer(void *p) {
    StressArg *a = p;
    for (int i = 0; i < STRESS_COUNT; i++) {
        if (push_new(a->q, i, 1 + (i * 37) % 4000) != 0) atomic_fetch_add(&stress_bad, 1);
    }
    pkt_queue_close(a->q);
    return NULL;
}

static void *stress_consumer(void *p) {
    StressArg *a = p;
    AVPacket *pkt = av_packet_alloc();
    int64_t expected = 0;
    while (pkt_queue_pop(a->q, pkt) == 1) {
        int size = 1 + (int)((expected * 37) % 4000);
        if (pkt->pts != expected || pkt->size != size ||
            pkt->data[0] != (uint8_t)(expected & 0xff) || pkt->data[size - 1] != (uint8_t)(expected & 0xff)) {
            atomic_fetch_add(&stress_bad, 1);
        }
        expected++;
        atomic_fetch_add(&stress_received, 1);
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
    return NULL;
}

static void test_stress(void) {
    printf("\n[stress] %d paquets, file de 8 paquets / 10 Ko\n", STRESS_COUNT);
    PktQueue *q = pkt_queue_create(8, 10 * 1024);
    StressArg a = { .q = q };
    pthread_t tp, tc;
    pthread_create(&tc, NULL, stress_consumer, &a);
    pthread_create(&tp, NULL, stress_producer, &a);
    pthread_join(tp, NULL);
    pthread_join(tc, NULL);
    TEST_ASSERT(atomic_load(&stress_bad) == 0, "ordre et contenu corrects");
    TEST_ASSERT(atomic_load(&stress_received) == STRESS_COUNT, "tous les paquets reçus");
    pkt_queue_destroy(q);
}

int main(void) {
    alarm(120);

    printf("=== Tests pkt_queue ===\n");
    test_create_invalid();
    test_fifo_and_content();
    test_wraparound();
    test_close_drains();
    test_abort();
    test_destroy_with_leftovers();
    test_blocks_when_full_by_count();
    test_blocks_when_full_by_bytes();
    test_oversized_packet();
    test_pop_blocks_until_push();
    test_abort_wakes_producer();
    test_close_wakes_consumer();
    test_stress();

    printf("\n=== Resultat : %d/%d tests reussis ===\n", tests_passed, tests_run);
    return tests_passed == tests_run ? 0 : 1;
}
