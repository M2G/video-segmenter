// test_job_queue.c
//
// Tests de job_queue.c (file d'attente bornée, sûre entre threads).
//
// Compilation :
//   gcc -Wall -Wextra -O1 -g -pthread test_job_queue.c job_queue.c -o test_job_queue
// Avec les outils de vérification (à lancer séparément) :
//   ... -fsanitize=thread               (courses de données)
//   ... -fsanitize=address,undefined    (mémoire, fuites)
//
// Exécution :
//   ./test_job_queue

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <stdatomic.h>
#include <unistd.h>

#include "job_queue.h"

static int tests_run    = 0;
static int tests_passed = 0;

#define TEST_ASSERT(cond, msg)                                              \
    do {                                                                    \
        tests_run++;                                                        \
        if (cond) { tests_passed++; printf("  PASS: %s\n", msg); }          \
        else      { printf("  FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); } \
    } while (0)

// Retire un élément et vérifie sa valeur ("expected" NULL : la file doit rendre NULL).
static int pop_is(JobQueue *q, const char *expected) {
    char *s = job_queue_pop(q);
    int ok = expected ? (s && strcmp(s, expected) == 0) : (s == NULL);
    free(s);
    return ok;
}

// ---------------------------------------------------------------------------
// Tests séquentiels
// ---------------------------------------------------------------------------

static void test_create_invalid(void) {
    printf("\n[create] capacité nulle refusée\n");
    TEST_ASSERT(job_queue_create(0) == NULL, "create(0) retourne NULL");
}

static void test_fifo_order(void) {
    printf("\n[fifo] l'ordre d'arrivée est respecté\n");
    JobQueue *q = job_queue_create(4);
    job_queue_push(q, "a");
    job_queue_push(q, "b");
    job_queue_push(q, "c");
    TEST_ASSERT(job_queue_size(q) == 3, "3 éléments en attente");
    TEST_ASSERT(pop_is(q, "a"), "premier : a");
    TEST_ASSERT(pop_is(q, "b"), "deuxième : b");
    TEST_ASSERT(pop_is(q, "c"), "troisième : c");
    TEST_ASSERT(job_queue_size(q) == 0, "file vide");
    job_queue_destroy(q);
}

static void test_wraparound(void) {
    printf("\n[tampon circulaire] l'ordre tient après un tour complet\n");
    JobQueue *q = job_queue_create(3);
    job_queue_push(q, "a");
    job_queue_push(q, "b");
    job_queue_push(q, "c");
    TEST_ASSERT(pop_is(q, "a"), "pop a");
    TEST_ASSERT(job_queue_push(q, "d") == JQ_PUSHED, "push d (reprend au début du tampon)");
    TEST_ASSERT(pop_is(q, "b"), "pop b");
    TEST_ASSERT(pop_is(q, "c"), "pop c");
    TEST_ASSERT(pop_is(q, "d"), "pop d");
    job_queue_destroy(q);
}

static void test_duplicate(void) {
    printf("\n[doublons] un chemin déjà en attente est ignoré\n");
    JobQueue *q = job_queue_create(4);
    TEST_ASSERT(job_queue_push(q, "x") == JQ_PUSHED, "premier push de x");
    TEST_ASSERT(job_queue_push(q, "x") == JQ_DUPLICATE, "deuxième push de x : doublon");
    TEST_ASSERT(job_queue_size(q) == 1, "un seul élément");
    TEST_ASSERT(pop_is(q, "x"), "pop x");
    TEST_ASSERT(job_queue_push(q, "x") == JQ_PUSHED, "x peut revenir une fois retiré");
    job_queue_destroy(q);
}

static void test_close_drains(void) {
    printf("\n[close] les éléments restants sont encore servis\n");
    JobQueue *q = job_queue_create(4);
    job_queue_push(q, "a");
    job_queue_close(q);
    TEST_ASSERT(job_queue_push(q, "b") == JQ_CLOSED, "push refusé après close");
    TEST_ASSERT(pop_is(q, "a"), "a est encore servi");
    TEST_ASSERT(pop_is(q, NULL), "puis NULL : les workers s'arrêtent");
    job_queue_destroy(q);
}

static void test_destroy_with_leftovers(void) {
    printf("\n[destroy] les éléments restants sont libérés\n");
    JobQueue *q = job_queue_create(8);
    job_queue_push(q, "un");
    job_queue_push(q, "deux");
    job_queue_push(q, "trois");
    job_queue_destroy(q);
    TEST_ASSERT(1, "destroy sans fuite (vérifié par ASan)");
}

// ---------------------------------------------------------------------------
// Tests avec threads
// ---------------------------------------------------------------------------

typedef struct {
    JobQueue   *q;
    char       *result;
    atomic_int  done;
} PopArg;

static void *pop_thread(void *p) {
    PopArg *a = p;
    a->result = job_queue_pop(a->q);
    atomic_store(&a->done, 1);
    return NULL;
}

typedef struct {
    JobQueue    *q;
    const char  *path;
    JobQueuePush rc;
    atomic_int   done;
} PushArg;

static void *push_thread(void *p) {
    PushArg *a = p;
    a->rc = job_queue_push(a->q, a->path);
    atomic_store(&a->done, 1);
    return NULL;
}

static void test_pop_blocks_until_push(void) {
    printf("\n[pop bloquant] attend un élément\n");
    JobQueue *q = job_queue_create(4);
    PopArg arg = { .q = q, .result = NULL };
    atomic_init(&arg.done, 0);
    pthread_t t;
    pthread_create(&t, NULL, pop_thread, &arg);

    usleep(100 * 1000);
    TEST_ASSERT(atomic_load(&arg.done) == 0, "pop attend tant que la file est vide");
    job_queue_push(q, "job");
    pthread_join(t, NULL);
    TEST_ASSERT(arg.result && strcmp(arg.result, "job") == 0, "pop reçoit job");
    free(arg.result);
    job_queue_destroy(q);
}

static void test_close_wakes_pop(void) {
    printf("\n[close] réveille un pop bloqué\n");
    JobQueue *q = job_queue_create(4);
    PopArg arg = { .q = q, .result = (char *)"sentinelle" };
    atomic_init(&arg.done, 0);
    pthread_t t;
    pthread_create(&t, NULL, pop_thread, &arg);

    usleep(100 * 1000);
    TEST_ASSERT(atomic_load(&arg.done) == 0, "pop bloqué avant close");
    job_queue_close(q);
    pthread_join(t, NULL);
    TEST_ASSERT(arg.result == NULL, "pop retourne NULL après close");
    job_queue_destroy(q);
}

static void test_push_blocks_when_full(void) {
    printf("\n[file pleine] push attend qu'une place se libère\n");
    JobQueue *q = job_queue_create(2);
    job_queue_push(q, "a");
    job_queue_push(q, "b");

    PushArg arg = { .q = q, .path = "c", .rc = JQ_NOMEM };
    atomic_init(&arg.done, 0);
    pthread_t t;
    pthread_create(&t, NULL, push_thread, &arg);

    usleep(100 * 1000);
    TEST_ASSERT(atomic_load(&arg.done) == 0, "push de c attend (file pleine)");
    TEST_ASSERT(pop_is(q, "a"), "pop a libère une place");
    pthread_join(t, NULL);
    TEST_ASSERT(arg.rc == JQ_PUSHED, "push de c réussit");
    TEST_ASSERT(pop_is(q, "b"), "ordre : b");
    TEST_ASSERT(pop_is(q, "c"), "ordre : c");
    job_queue_destroy(q);
}

static void test_close_wakes_blocked_push(void) {
    printf("\n[close] réveille un push bloqué\n");
    JobQueue *q = job_queue_create(1);
    job_queue_push(q, "a");

    PushArg arg = { .q = q, .path = "b", .rc = JQ_NOMEM };
    atomic_init(&arg.done, 0);
    pthread_t t;
    pthread_create(&t, NULL, push_thread, &arg);

    usleep(100 * 1000);
    TEST_ASSERT(atomic_load(&arg.done) == 0, "push bloqué avant close");
    job_queue_close(q);
    pthread_join(t, NULL);
    TEST_ASSERT(arg.rc == JQ_CLOSED, "push retourne JQ_CLOSED");
    job_queue_destroy(q);
}

// Plusieurs producteurs et plusieurs consommateurs sur une petite file : chaque élément
// doit être livré exactement une fois, sans perte ni doublon.
#define PRODUCERS     4
#define CONSUMERS     4
#define PER_PRODUCER  2000

typedef struct {
    JobQueue *q;
    int       id;
} StressArg;

static atomic_int seen[PRODUCERS][PER_PRODUCER];
static atomic_int push_failures;
static atomic_int bad_items;

static void *producer(void *p) {
    StressArg *a = p;
    char path[64];
    for (int n = 0; n < PER_PRODUCER; n++) {
        snprintf(path, sizeof(path), "p%d-%d", a->id, n);
        if (job_queue_push(a->q, path) != JQ_PUSHED) atomic_fetch_add(&push_failures, 1);
    }
    return NULL;
}

static void *consumer(void *p) {
    StressArg *a = p;
    char *s;
    while ((s = job_queue_pop(a->q)) != NULL) {
        int id, n;
        if (sscanf(s, "p%d-%d", &id, &n) == 2 &&
            id >= 0 && id < PRODUCERS && n >= 0 && n < PER_PRODUCER) {
            atomic_fetch_add(&seen[id][n], 1);
        } else {
            atomic_fetch_add(&bad_items, 1);
        }
        free(s);
    }
    return NULL;
}

static void test_stress_mpmc(void) {
    printf("\n[stress] %d producteurs, %d consommateurs, %d éléments chacun, file de 16\n",
           PRODUCERS, CONSUMERS, PER_PRODUCER);
    JobQueue *q = job_queue_create(16);
    StressArg pa[PRODUCERS], ca[CONSUMERS];
    pthread_t pt[PRODUCERS], ct[CONSUMERS];

    for (int i = 0; i < CONSUMERS; i++) {
        ca[i] = (StressArg){ .q = q, .id = i };
        pthread_create(&ct[i], NULL, consumer, &ca[i]);
    }
    for (int i = 0; i < PRODUCERS; i++) {
        pa[i] = (StressArg){ .q = q, .id = i };
        pthread_create(&pt[i], NULL, producer, &pa[i]);
    }
    for (int i = 0; i < PRODUCERS; i++) pthread_join(pt[i], NULL);
    job_queue_close(q);
    for (int i = 0; i < CONSUMERS; i++) pthread_join(ct[i], NULL);

    int exactly_once = 1;
    for (int i = 0; i < PRODUCERS; i++)
        for (int n = 0; n < PER_PRODUCER; n++)
            if (atomic_load(&seen[i][n]) != 1) exactly_once = 0;

    TEST_ASSERT(atomic_load(&push_failures) == 0, "tous les push ont réussi");
    TEST_ASSERT(atomic_load(&bad_items) == 0, "aucun élément corrompu");
    TEST_ASSERT(exactly_once, "chaque élément livré exactement une fois");
    TEST_ASSERT(job_queue_size(q) == 0, "file vide à la fin");
    job_queue_destroy(q);
}

int main(void) {
    // Un blocage ferait attendre le test indéfiniment : on l'arrête au bout d'une minute
    alarm(60);

    printf("=== Tests job_queue ===\n");
    test_create_invalid();
    test_fifo_order();
    test_wraparound();
    test_duplicate();
    test_close_drains();
    test_destroy_with_leftovers();
    test_pop_blocks_until_push();
    test_close_wakes_pop();
    test_push_blocks_when_full();
    test_close_wakes_blocked_push();
    test_stress_mpmc();

    printf("\n=== Resultat : %d/%d tests reussis ===\n", tests_passed, tests_run);
    return tests_passed == tests_run ? 0 : 1;
}
