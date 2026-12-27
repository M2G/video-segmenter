// test_watcher.c
//
// Tests de watcher.c (surveillance d'un dossier par inotify). Linux uniquement.
//
// Compilation :
//   gcc -Wall -Wextra -O1 -g -pthread test_watcher.c watcher.c job_queue.c -o test_watcher
// Avec les outils de vérification : ajouter -fsanitize=thread, ou -fsanitize=address,undefined
//
// Exécution :
//   ./test_watcher

#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "watcher.h"

static int tests_run    = 0;
static int tests_passed = 0;

#define TEST_ASSERT(cond, msg)                                              \
    do {                                                                    \
        tests_run++;                                                        \
        if (cond) { tests_passed++; printf("  PASS: %s\n", msg); }          \
        else      { printf("  FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); } \
    } while (0)

// ---------------------------------------------------------------------------
// Outils
// ---------------------------------------------------------------------------

static void make_dir(char *tmpl) {
    if (!mkdtemp(tmpl)) { perror("mkdtemp"); exit(2); }
}

static void write_file(const char *dir, const char *name, const char *content) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    FILE *f = fopen(path, "w");
    if (!f) { perror("fopen"); exit(2); }
    fputs(content, f);
    fclose(f);
}

static void remove_dir(const char *dir) {
    char cmd[600];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", dir);
    if (system(cmd) != 0) fprintf(stderr, "nettoyage de %s impossible\n", dir);
}

// Attend (au plus 'ms' millisecondes) que la file contienne au moins n éléments.
static int wait_size(JobQueue *q, size_t n, int ms) {
    for (int waited = 0; waited <= ms; waited += 10) {
        if (job_queue_size(q) >= n) return 1;
        usleep(10 * 1000);
    }
    return 0;
}

// Vide la file (sans bloquer) et dit si "dir/name" y était.
static int drain_has(JobQueue *q, const char *dir, const char *name) {
    char want[600];
    snprintf(want, sizeof(want), "%s/%s", dir, name);
    int found = 0;
    size_t n = job_queue_size(q);
    for (size_t i = 0; i < n; i++) {
        char *s = job_queue_pop(q);
        if (s && strcmp(s, want) == 0) found = 1;
        free(s);
    }
    return found;
}

typedef struct { Watcher *w; int rc; } RunArg;

static void *run_thread(void *p) {
    RunArg *a = p;
    a->rc = watcher_run(a->w);
    return NULL;
}

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

static void test_create_invalid(void) {
    printf("\n[create] arguments invalides\n");
    char dir[] = "/tmp/wtest-XXXXXX";
    make_dir(dir);
    write_file(dir, "fichier.txt", "x");
    char file[600];
    snprintf(file, sizeof(file), "%s/fichier.txt", dir);
    JobQueue *q = job_queue_create(4);

    TEST_ASSERT(watcher_create(NULL, q, 0) == NULL, "dossier NULL refusé");
    TEST_ASSERT(watcher_create(dir, NULL, 0) == NULL, "file NULL refusée");
    TEST_ASSERT(watcher_create("/tmp/n-existe-pas-xyz", q, 0) == NULL, "dossier absent refusé");
    TEST_ASSERT(watcher_create(file, q, 0) == NULL, "un fichier n'est pas un dossier");

    job_queue_destroy(q);
    remove_dir(dir);
}

static void test_scan_filters(void) {
    printf("\n[scan] seuls les .mp4 visibles et réguliers sont retenus\n");
    char dir[] = "/tmp/wtest-XXXXXX";
    make_dir(dir);
    write_file(dir, "a.mp4", "x");
    write_file(dir, "B.MP4", "x");
    write_file(dir, "notes.txt", "x");
    write_file(dir, ".cache.mp4", "x");
    write_file(dir, ".tmp-1.part", "x");
    write_file(dir, "mp4", "x");
    char sub[600];
    snprintf(sub, sizeof(sub), "%s/dossier.mp4", dir);
    mkdir(sub, 0755);

    JobQueue *q = job_queue_create(16);
    Watcher *w = watcher_create(dir, q, 0);
    TEST_ASSERT(w != NULL, "watcher créé");

    TEST_ASSERT(watcher_scan(w) == 2, "2 fichiers ajoutés");
    TEST_ASSERT(job_queue_size(q) == 2, "2 éléments en file");
    TEST_ASSERT(watcher_scan(w) == 0, "deuxième parcours : doublons écartés");
    TEST_ASSERT(drain_has(q, dir, "a.mp4"), "a.mp4 présent");

    watcher_destroy(w);
    job_queue_destroy(q);
    remove_dir(dir);
}

static void test_trailing_slash(void) {
    printf("\n[chemin] le slash final du dossier est retiré\n");
    char dir[] = "/tmp/wtest-XXXXXX";
    make_dir(dir);
    write_file(dir, "a.mp4", "x");
    char dir_slash[600];
    snprintf(dir_slash, sizeof(dir_slash), "%s//", dir);

    JobQueue *q = job_queue_create(4);
    Watcher *w = watcher_create(dir_slash, q, 0);
    watcher_scan(w);
    char *s = job_queue_pop(q);
    char want[600];
    snprintf(want, sizeof(want), "%s/a.mp4", dir);
    TEST_ASSERT(s && strcmp(s, want) == 0, "chemin sans double slash");
    free(s);

    watcher_destroy(w);
    job_queue_destroy(q);
    remove_dir(dir);
}

static void test_events(void) {
    printf("\n[événements] fermeture après écriture et renommage\n");
    char dir[] = "/tmp/wtest-XXXXXX";
    make_dir(dir);
    JobQueue *q = job_queue_create(16);
    Watcher *w = watcher_create(dir, q, 0);
    RunArg arg = { .w = w, .rc = -99 };
    pthread_t t;
    pthread_create(&t, NULL, run_thread, &arg);
    usleep(100 * 1000);

    // 1. fichier écrit puis fermé (comme 'cp')
    write_file(dir, "copie.mp4", "contenu");
    TEST_ASSERT(wait_size(q, 1, 2000), "fichier fermé : annoncé");
    TEST_ASSERT(drain_has(q, dir, "copie.mp4"), "c'est bien copie.mp4");

    // 2. fichier temporaire puis renommage (comme l'API)
    write_file(dir, ".tmp-1.part", "contenu");
    usleep(150 * 1000);
    TEST_ASSERT(job_queue_size(q) == 0, ".part ignoré pendant l'écriture");
    char from[600], to[600];
    snprintf(from, sizeof(from), "%s/.tmp-1.part", dir);
    snprintf(to, sizeof(to), "%s/job1.mp4", dir);
    rename(from, to);
    TEST_ASSERT(wait_size(q, 1, 2000), "renommage en .mp4 : annoncé");
    TEST_ASSERT(drain_has(q, dir, "job1.mp4"), "c'est bien job1.mp4");

    // 3. fichiers à ignorer
    write_file(dir, "notes.txt", "x");
    write_file(dir, ".cache.mp4", "x");
    usleep(200 * 1000);
    TEST_ASSERT(job_queue_size(q) == 0, ".txt et fichiers cachés ignorés");

    // 4. écriture en cours : rien tant que le fichier n'est pas fermé
    char path[600];
    snprintf(path, sizeof(path), "%s/long.mp4", dir);
    FILE *f = fopen(path, "w");
    fputs("debut", f);
    fflush(f);
    usleep(200 * 1000);
    TEST_ASSERT(job_queue_size(q) == 0, "fichier encore ouvert : pas annoncé");
    fclose(f);
    TEST_ASSERT(wait_size(q, 1, 2000), "fermé : annoncé");
    TEST_ASSERT(drain_has(q, dir, "long.mp4"), "c'est bien long.mp4");

    watcher_stop(w);
    pthread_join(t, NULL);
    TEST_ASSERT(arg.rc == 0, "watcher_run retourne 0 après stop");

    watcher_destroy(w);
    job_queue_destroy(q);
    remove_dir(dir);
}

static void test_stop_is_prompt(void) {
    printf("\n[stop] arrêt immédiat, même sans événement\n");
    char dir[] = "/tmp/wtest-XXXXXX";
    make_dir(dir);
    JobQueue *q = job_queue_create(4);
    Watcher *w = watcher_create(dir, q, 0);   // pas de parcours périodique : poll attend indéfiniment
    RunArg arg = { .w = w, .rc = -99 };
    pthread_t t;
    pthread_create(&t, NULL, run_thread, &arg);
    usleep(100 * 1000);

    watcher_stop(w);
    pthread_join(t, NULL);
    TEST_ASSERT(arg.rc == 0, "watcher_run s'arrête");

    watcher_destroy(w);
    job_queue_destroy(q);
    remove_dir(dir);
}

static void test_periodic_rescan(void) {
    printf("\n[parcours périodique] rattrape un fichier présent avant le démarrage\n");
    char dir[] = "/tmp/wtest-XXXXXX";
    make_dir(dir);
    write_file(dir, "ancien.mp4", "x");

    JobQueue *q = job_queue_create(4);
    Watcher *w = watcher_create(dir, q, 100);
    RunArg arg = { .w = w, .rc = -99 };
    pthread_t t;
    pthread_create(&t, NULL, run_thread, &arg);

    TEST_ASSERT(wait_size(q, 1, 2000), "fichier trouvé sans événement");
    TEST_ASSERT(drain_has(q, dir, "ancien.mp4"), "c'est bien ancien.mp4");

    watcher_stop(w);
    pthread_join(t, NULL);
    watcher_destroy(w);
    job_queue_destroy(q);
    remove_dir(dir);
}

static void test_closed_queue_stops_run(void) {
    printf("\n[file fermée] watcher_run s'arrête de lui-même\n");
    char dir[] = "/tmp/wtest-XXXXXX";
    make_dir(dir);
    JobQueue *q = job_queue_create(4);
    Watcher *w = watcher_create(dir, q, 0);
    RunArg arg = { .w = w, .rc = -99 };
    pthread_t t;
    pthread_create(&t, NULL, run_thread, &arg);
    usleep(100 * 1000);

    job_queue_close(q);
    write_file(dir, "tard.mp4", "x");     // l'événement provoque l'arrêt
    pthread_join(t, NULL);
    TEST_ASSERT(arg.rc == 0, "retourne 0 quand la file est fermée");

    watcher_destroy(w);
    job_queue_destroy(q);
    remove_dir(dir);
}

#define MANY 300

typedef struct { JobQueue *q; int seen[MANY]; int bad; int count; } ConsumerArg;

static void *consumer(void *p) {
    ConsumerArg *a = p;
    char *s;
    while ((s = job_queue_pop(a->q)) != NULL) {
        const char *base = strrchr(s, '/');
        int n;
        if (base && sscanf(base, "/v%d.mp4", &n) == 1 && n >= 0 && n < MANY) a->seen[n]++;
        else a->bad++;
        __atomic_add_fetch(&a->count, 1, __ATOMIC_RELEASE);
        free(s);
    }
    return NULL;
}

static void test_many_files(void) {
    printf("\n[charge] %d fichiers créés d'affilée, file de 8 (contre-pression)\n", MANY);
    char dir[] = "/tmp/wtest-XXXXXX";
    make_dir(dir);
    JobQueue *q = job_queue_create(8);
    Watcher *w = watcher_create(dir, q, 0);
    RunArg arg = { .w = w, .rc = -99 };
    ConsumerArg ca = { .q = q };
    pthread_t tw, tc;
    pthread_create(&tw, NULL, run_thread, &arg);
    pthread_create(&tc, NULL, consumer, &ca);
    usleep(100 * 1000);

    for (int i = 0; i < MANY; i++) {
        char name[64];
        snprintf(name, sizeof(name), "v%d.mp4", i);
        write_file(dir, name, "x");
    }

    for (int waited = 0; waited < 10000 && __atomic_load_n(&ca.count, __ATOMIC_ACQUIRE) < MANY; waited += 10)
        usleep(10 * 1000);

    job_queue_close(q);          // libère le watcher s'il attendait de la place
    watcher_stop(w);
    pthread_join(tw, NULL);
    pthread_join(tc, NULL);

    int once = 1;
    for (int i = 0; i < MANY; i++) if (ca.seen[i] != 1) once = 0;
    TEST_ASSERT(ca.bad == 0, "aucun nom corrompu");
    TEST_ASSERT(once, "chaque fichier annoncé exactement une fois");

    watcher_destroy(w);
    job_queue_destroy(q);
    remove_dir(dir);
}

int main(void) {
    alarm(120);   // un blocage ne doit pas attendre indéfiniment

    printf("=== Tests watcher ===\n");
    test_create_invalid();
    test_scan_filters();
    test_trailing_slash();
    test_events();
    test_stop_is_prompt();
    test_periodic_rescan();
    test_closed_queue_stops_run();
    test_many_files();

    printf("\n=== Resultat : %d/%d tests reussis ===\n", tests_passed, tests_run);
    return tests_passed == tests_run ? 0 : 1;
}
