// test_service.c
//
// Tests de service.c (watcher + file + workers + nettoyage + arrêt). Linux uniquement.
// Le segmenteur est remplacé par de petits scripts shell.
//
// Chaque test travaille dans /tmp/stest-XXXXXX qu'il crée ; ces dossiers ne sont pas effacés
// par le test (dans 'docker run --rm' ils disparaissent avec le conteneur).
//
// Compilation :
//   gcc -Wall -Wextra -O1 -g -pthread test_service.c service.c processor.c cleanup.c watcher.c job_queue.c -o test_service
// Avec les outils de vérification : ajouter -fsanitize=thread, ou -fsanitize=address,undefined
//
// Test optionnel avec le vrai segmenteur et une vraie vidéo :
//   REAL_SEGMENTER=/chemin/video_segmenter REAL_VIDEO=/chemin/video.mp4 ./test_service

#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "service.h"

static int tests_run    = 0;
static int tests_passed = 0;

#define TEST_ASSERT(cond, msg)                                              \
    do {                                                                    \
        tests_run++;                                                        \
        if (cond) { tests_passed++; printf("  PASS: %s\n", msg); }          \
        else      { printf("  FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); } \
    } while (0)

// ---------------------------------------------------------------------------
// Environnement
// ---------------------------------------------------------------------------

typedef struct {
    char root[96], watch[128], output[128], processing[160], done[160], error[160];
    char log_path[128], lock[128], script[128];
    FILE *log;
    ServiceConfig cfg;
} Env;

static void env_init(Env *e, const char *script_body) {
    snprintf(e->root, sizeof(e->root), "/tmp/stest-XXXXXX");
    if (!mkdtemp(e->root)) { perror("mkdtemp"); exit(2); }
    snprintf(e->watch, sizeof(e->watch), "%s/watch", e->root);
    snprintf(e->output, sizeof(e->output), "%s/out", e->root);
    snprintf(e->processing, sizeof(e->processing), "%s/processing", e->watch);
    snprintf(e->done, sizeof(e->done), "%s/done", e->watch);
    snprintf(e->error, sizeof(e->error), "%s/error", e->watch);
    snprintf(e->log_path, sizeof(e->log_path), "%s/log.txt", e->root);
    snprintf(e->lock, sizeof(e->lock), "%s/run/service.lock", e->root);
    snprintf(e->script, sizeof(e->script), "%s/segmenter.sh", e->root);

    // le dossier surveillé et ses sous-dossiers existent avant le service (comme avec Docker)
    mkdir(e->watch, 0755);

    e->log = fopen(e->log_path, "a");
    if (!e->log) { perror("fopen log"); exit(2); }

    if (script_body) {
        FILE *f = fopen(e->script, "w");
        fprintf(f, "#!/bin/bash\n%s\n", script_body);
        fclose(f);
        chmod(e->script, 0755);
    }

    memset(&e->cfg, 0, sizeof(e->cfg));
    e->cfg.proc = (ProcessorConfig){
        .output_dir = e->output, .processing_dir = e->processing,
        .done_dir = e->done, .error_dir = e->error, .segmenter_path = e->script,
        .segment_duration = 10, .max_segments = 0, .extension = ".ts",
        .stability_check = 0, .timeout_s = 0, .log_file = e->log,
    };
    e->cfg.watch_dir = e->watch;
    e->cfg.lock_path = e->lock;
    e->cfg.max_parallel = 2;
    e->cfg.rescan_ms = 0;
    e->cfg.retention_days = 0;
}

static void write_video(const char *dir, const char *name) {
    char p[400];
    snprintf(p, sizeof(p), "%s/%s", dir, name);
    FILE *f = fopen(p, "w");
    if (!f) { perror("fopen"); exit(2); }
    fputs("contenu de la video", f);
    fclose(f);
}

static int exists_in(const char *dir, const char *name) {
    char p[400];
    snprintf(p, sizeof(p), "%s/%s", dir, name);
    return access(p, F_OK) == 0;
}

static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void sleep_ms(int ms) { usleep((useconds_t)ms * 1000); }

// Attend (au plus 'ms') que "dir/name" existe.
static int wait_exists(const char *dir, const char *name, int ms) {
    for (int waited = 0; waited <= ms; waited += 10) {
        if (exists_in(dir, name)) return 1;
        sleep_ms(10);
    }
    return 0;
}

static int log_contains(Env *e, const char *needle) {
    fflush(e->log);
    FILE *f = fopen(e->log_path, "r");
    if (!f) return 0;
    char line[2048];
    int found = 0;
    while (fgets(line, sizeof(line), f)) if (strstr(line, needle)) { found = 1; break; }
    fclose(f);
    return found;
}

// Faux segmenteur : $1 entrée, $2 dossier, $3 index. Échoue si le nom contient "bad".
#define OK_SCRIPT \
    "case \"$1\" in *bad*) echo 'segmentation impossible' >&2; exit 1;; esac\n" \
    "echo x > \"$2/segment-0$5\"; echo x > \"$2/segment-1$5\"\n" \
    "echo '#EXTM3U' > \"$3\""

typedef struct {
    ServiceConfig cfg;
    ServiceMode   mode;
    ServiceStats  stats;
    ServiceResult rc;
} Run;

static void *run_thread(void *p) {
    Run *r = p;
    r->rc = service_run(&r->cfg, r->mode, &r->stats);
    return NULL;
}

static void block_signals(void) {
    sigset_t s;
    sigemptyset(&s);
    sigaddset(&s, SIGTERM);
    sigaddset(&s, SIGINT);
    sigaddset(&s, SIGUSR1);
    pthread_sigmask(SIG_BLOCK, &s, NULL);
}

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

static void test_invalid_config(void) {
    printf("\n[configuration] refus d'une configuration invalide\n");
    Env e; env_init(&e, OK_SCRIPT);

    ServiceStats st;
    TEST_ASSERT(service_run(NULL, SERVICE_ONCE, &st) == SERVICE_ERROR, "configuration NULL");
    ServiceConfig bad = e.cfg;
    bad.max_parallel = 0;
    TEST_ASSERT(service_run(&bad, SERVICE_ONCE, &st) == SERVICE_ERROR, "0 worker refusé");
    bad = e.cfg; bad.watch_dir = NULL;
    TEST_ASSERT(service_run(&bad, SERVICE_ONCE, &st) == SERVICE_ERROR, "dossier surveillé absent refusé");
    bad = e.cfg; bad.lock_path = NULL;
    TEST_ASSERT(service_run(&bad, SERVICE_ONCE, &st) == SERVICE_ERROR, "verrou absent refusé");
}

static void test_once(void) {
    printf("\n[une passe] 5 vidéos traitées, puis arrêt\n");
    Env e; env_init(&e, OK_SCRIPT);
    for (int i = 0; i < 5; i++) { char n[32]; snprintf(n, sizeof(n), "v%d.mp4", i); write_video(e.watch, n); }
    write_video(e.watch, "notes.txt");

    ServiceStats st;
    ServiceResult rc = service_run(&e.cfg, SERVICE_ONCE, &st);
    TEST_ASSERT(rc == SERVICE_OK, "retourne SERVICE_OK");
    TEST_ASSERT(st.processed == 5 && st.failed == 0, "5 traitées, 0 échec");
    int all = 1;
    for (int i = 0; i < 5; i++) {
        char n[32], p[64];
        snprintf(n, sizeof(n), "v%d.mp4", i);
        snprintf(p, sizeof(p), "v%d/v%d.m3u8", i, i);
        if (!exists_in(e.done, n) || !exists_in(e.output, p)) all = 0;
    }
    TEST_ASSERT(all, "toutes dans done/, playlists créées");
    TEST_ASSERT(exists_in(e.watch, "notes.txt"), "le .txt n'est pas touché");
    TEST_ASSERT(log_contains(&e, "Service arrêté (traitées: 5, échecs: 0)"), "arrêt journalisé");
}

static void test_once_with_failure(void) {
    printf("\n[échec] une vidéo en échec ne bloque pas les autres\n");
    Env e; env_init(&e, OK_SCRIPT);
    write_video(e.watch, "a.mp4");
    write_video(e.watch, "bad.mp4");
    write_video(e.watch, "c.mp4");

    ServiceStats st;
    ServiceResult rc = service_run(&e.cfg, SERVICE_ONCE, &st);
    TEST_ASSERT(rc == SERVICE_SOME_FAILED, "retourne SERVICE_SOME_FAILED");
    TEST_ASSERT(st.processed == 2 && st.failed == 1, "2 réussies, 1 échec");
    TEST_ASSERT(exists_in(e.error, "bad.mp4"), "bad.mp4 dans error/");
    TEST_ASSERT(exists_in(e.done, "a.mp4") && exists_in(e.done, "c.mp4"), "les autres dans done/");
}

static void test_parallel_speed(void) {
    printf("\n[parallélisme] 6 vidéos de 300 ms avec 3 workers\n");
    Env e; env_init(&e, "sleep 0.3\n" OK_SCRIPT);
    e.cfg.max_parallel = 3;
    for (int i = 0; i < 6; i++) { char n[32]; snprintf(n, sizeof(n), "v%d.mp4", i); write_video(e.watch, n); }

    ServiceStats st;
    long long t0 = now_ms();
    service_run(&e.cfg, SERVICE_ONCE, &st);
    long long elapsed = now_ms() - t0;
    TEST_ASSERT(st.processed == 6, "6 traitées");
    TEST_ASSERT(elapsed < 1500, "bien plus rapide qu'en série (1800 ms)");
    printf("  (durée : %lld ms)\n", elapsed);
}

static void test_recovery(void) {
    printf("\n[reprise] vidéo restée dans processing/\n");
    Env e; env_init(&e, OK_SCRIPT);
    mkdir(e.processing, 0755);
    write_video(e.processing, "interrompue.mp4");
    write_video(e.watch, "nouvelle.mp4");

    ServiceStats st;
    service_run(&e.cfg, SERVICE_ONCE, &st);
    TEST_ASSERT(st.processed == 2, "les deux sont traitées");
    TEST_ASSERT(exists_in(e.done, "interrompue.mp4"), "la vidéo interrompue est reprise");
    TEST_ASSERT(log_contains(&e, "Reprise de 1 vidéo(s)"), "reprise journalisée");
}

static void test_watch(void) {
    printf("\n[surveillance] vidéo présente au départ, puis déposées pendant l'exécution\n");
    Env e; env_init(&e, OK_SCRIPT);
    write_video(e.watch, "avant.mp4");

    Run r = { .cfg = e.cfg, .mode = SERVICE_WATCH };
    block_signals();
    pthread_t t;
    pthread_create(&t, NULL, run_thread, &r);

    TEST_ASSERT(wait_exists(e.done, "avant.mp4", 3000), "vidéo présente au démarrage traitée");

    // dépôt par renommage, comme le fait l'API
    char from[300], to[300];
    snprintf(from, sizeof(from), "%s/.tmp-1.part", e.watch);
    snprintf(to, sizeof(to), "%s/pendant.mp4", e.watch);
    FILE *f = fopen(from, "w"); fputs("x", f); fclose(f);
    rename(from, to);
    TEST_ASSERT(wait_exists(e.done, "pendant.mp4", 3000), "vidéo déposée pendant l'exécution traitée");

    write_video(e.watch, "copie.mp4");
    TEST_ASSERT(wait_exists(e.done, "copie.mp4", 3000), "vidéo copiée traitée");

    service_request_stop();
    pthread_join(t, NULL);
    TEST_ASSERT(r.rc == SERVICE_OK, "arrêt propre : SERVICE_OK");
    TEST_ASSERT(r.stats.processed == 3 && r.stats.failed == 0, "3 traitées");
    TEST_ASSERT(!exists_in(e.watch, "avant.mp4") && !exists_in(e.processing, "avant.mp4"), "rien ne traîne");
}

static void test_sigterm(void) {
    printf("\n[SIGTERM] arrêt propre sur un vrai signal\n");
    Env e; env_init(&e, OK_SCRIPT);

    Run r = { .cfg = e.cfg, .mode = SERVICE_WATCH };
    block_signals();                      // le thread de test ne doit pas recevoir le signal
    pthread_t t;
    pthread_create(&t, NULL, run_thread, &r);
    sleep_ms(200);

    kill(getpid(), SIGTERM);
    long long t0 = now_ms();
    pthread_join(t, NULL);
    TEST_ASSERT(now_ms() - t0 < 2000, "le service s'arrête rapidement");
    TEST_ASSERT(r.rc == SERVICE_OK, "SERVICE_OK");
    TEST_ASSERT(log_contains(&e, "Signal 15 reçu"), "signal journalisé");
}

static void test_lock(void) {
    printf("\n[verrou] deux services sur le même dossier\n");
    Env e; env_init(&e, OK_SCRIPT);

    Run r = { .cfg = e.cfg, .mode = SERVICE_WATCH };
    block_signals();
    pthread_t t;
    pthread_create(&t, NULL, run_thread, &r);
    sleep_ms(300);

    ServiceStats st;
    TEST_ASSERT(service_run(&e.cfg, SERVICE_ONCE, &st) == SERVICE_LOCKED, "le second est refusé (SERVICE_LOCKED)");
    TEST_ASSERT(log_contains(&e, "Une autre instance est déjà en cours"), "refus journalisé");

    service_request_stop();
    pthread_join(t, NULL);
    TEST_ASSERT(service_run(&e.cfg, SERVICE_ONCE, &st) == SERVICE_OK, "verrou libéré après l'arrêt");
}

static void test_stop_leaves_pending(void) {
    printf("\n[arrêt] la vidéo en cours finit, les autres restent pour le prochain démarrage\n");
    Env e; env_init(&e, "sleep 0.6\n" OK_SCRIPT);
    e.cfg.max_parallel = 1;
    for (int i = 0; i < 3; i++) { char n[32]; snprintf(n, sizeof(n), "v%d.mp4", i); write_video(e.watch, n); }

    Run r = { .cfg = e.cfg, .mode = SERVICE_WATCH };
    block_signals();
    pthread_t t;
    pthread_create(&t, NULL, run_thread, &r);
    sleep_ms(300);                        // la première vidéo est en cours

    long long t0 = now_ms();
    service_request_stop();
    pthread_join(t, NULL);
    long long waited = now_ms() - t0;

    int in_watch = 0, in_done = 0;
    for (int i = 0; i < 3; i++) {
        char n[32]; snprintf(n, sizeof(n), "v%d.mp4", i);
        if (exists_in(e.watch, n)) in_watch++;
        if (exists_in(e.done, n)) in_done++;
    }
    TEST_ASSERT(in_done == 1, "la vidéo en cours est terminée (dans done/)");
    TEST_ASSERT(in_watch == 2, "les 2 autres sont restées dans le dossier surveillé");
    TEST_ASSERT(waited < 1500, "arrêt sans attendre les vidéos en attente");

    // au prochain démarrage, elles sont traitées
    ServiceStats st;
    e.cfg.max_parallel = 2;
    service_run(&e.cfg, SERVICE_ONCE, &st);
    TEST_ASSERT(st.processed == 2, "redémarrage : les 2 restantes sont traitées");
}

static void test_cleanup_thread(void) {
    printf("\n[nettoyage] une vieille vidéo de done/ est supprimée au démarrage\n");
    Env e; env_init(&e, OK_SCRIPT);
    mkdir(e.done, 0755);
    write_video(e.done, "vieille.mp4");
    write_video(e.done, "recente.mp4");
    char p[300];
    snprintf(p, sizeof(p), "%s/vieille.mp4", e.done);
    struct timespec ts[2];
    ts[0].tv_sec = ts[1].tv_sec = time(NULL) - 10 * 86400;
    ts[0].tv_nsec = ts[1].tv_nsec = 0;
    utimensat(AT_FDCWD, p, ts, 0);

    e.cfg.retention_days = 7;
    Run r = { .cfg = e.cfg, .mode = SERVICE_WATCH };
    block_signals();
    pthread_t t;
    pthread_create(&t, NULL, run_thread, &r);

    int removed = 0;
    for (int waited = 0; waited < 3000; waited += 10) {
        if (!exists_in(e.done, "vieille.mp4")) { removed = 1; break; }
        sleep_ms(10);
    }
    TEST_ASSERT(removed, "vieille vidéo supprimée");
    TEST_ASSERT(exists_in(e.done, "recente.mp4"), "vidéo récente conservée");

    service_request_stop();
    pthread_join(t, NULL);
    TEST_ASSERT(log_contains(&e, "Nettoyage terminé: 1 vidéo(s)"), "nettoyage journalisé");
}

static void test_real_segmenter(void) {
    const char *seg = getenv("REAL_SEGMENTER");
    const char *vid = getenv("REAL_VIDEO");
    if (!seg || !vid) { printf("\n[réel] ignoré (REAL_SEGMENTER et REAL_VIDEO non définis)\n"); return; }

    printf("\n[réel] vrai segmenteur, 4 vraies vidéos, 2 workers\n");
    Env e; env_init(&e, NULL);
    e.cfg.proc.segmenter_path = seg;
    e.cfg.proc.timeout_s = 120;
    for (int i = 0; i < 4; i++) {
        char cmd[800];
        snprintf(cmd, sizeof(cmd), "cp '%s' '%s/reel%d.mp4'", vid, e.watch, i);
        if (system(cmd) != 0) { printf("  copie impossible\n"); return; }
    }

    ServiceStats st;
    long long t0 = now_ms();
    ServiceResult rc = service_run(&e.cfg, SERVICE_ONCE, &st);
    TEST_ASSERT(rc == SERVICE_OK && st.processed == 4, "4 vidéos segmentées");
    int all = 1;
    for (int i = 0; i < 4; i++) {
        char p[64]; snprintf(p, sizeof(p), "reel%d/reel%d.m3u8", i, i);
        if (!exists_in(e.output, p)) all = 0;
    }
    TEST_ASSERT(all, "4 playlists présentes");
    printf("  (durée : %lld ms)\n", now_ms() - t0);
}

int main(void) {
    alarm(180);

    printf("=== Tests service ===\n");
    test_invalid_config();
    test_once();
    test_once_with_failure();
    test_parallel_speed();
    test_recovery();
    test_watch();
    test_sigterm();
    test_lock();
    test_stop_leaves_pending();
    test_cleanup_thread();
    test_real_segmenter();

    printf("\n=== Resultat : %d/%d tests reussis ===\n", tests_passed, tests_run);
    return tests_passed == tests_run ? 0 : 1;
}
