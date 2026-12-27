// test_processor.c
//
// Tests de processor.c (traitement d'une vidéo dans un sous-processus). Linux uniquement.
// Le segmenteur est remplacé par de petits scripts shell : il réussit, échoue, plante ou bloque.
//
// Compilation :
//   gcc -Wall -Wextra -O1 -g -pthread test_processor.c processor.c -o test_processor
// Avec les outils de vérification : ajouter -fsanitize=thread, ou -fsanitize=address,undefined
//
// Test optionnel avec le vrai segmenteur et une vraie vidéo :
//   REAL_SEGMENTER=/chemin/video_segmenter REAL_VIDEO=/chemin/video.mp4 ./test_processor

#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "processor.h"

static int tests_run    = 0;
static int tests_passed = 0;

#define TEST_ASSERT(cond, msg)                                              \
    do {                                                                    \
        tests_run++;                                                        \
        if (cond) { tests_passed++; printf("  PASS: %s\n", msg); }          \
        else      { printf("  FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); } \
    } while (0)

// ---------------------------------------------------------------------------
// Environnement de test : un dossier temporaire avec tous les sous-dossiers
// ---------------------------------------------------------------------------

typedef struct {
    char root[128];
    char watch[160], output[160], processing[160], done[160], error[160];
    char log_path[160], script[160];
    FILE *log;
    ProcessorConfig cfg;
} Env;

static void env_init(Env *e, const char *script_body) {
    snprintf(e->root, sizeof(e->root), "/tmp/ptest-XXXXXX");
    if (!mkdtemp(e->root)) { perror("mkdtemp"); exit(2); }

    snprintf(e->watch, sizeof(e->watch), "%s/watch", e->root);
    snprintf(e->output, sizeof(e->output), "%s/out", e->root);
    snprintf(e->processing, sizeof(e->processing), "%s/watch/processing", e->root);
    snprintf(e->done, sizeof(e->done), "%s/watch/done", e->root);
    snprintf(e->error, sizeof(e->error), "%s/watch/error", e->root);
    snprintf(e->log_path, sizeof(e->log_path), "%s/log.txt", e->root);
    snprintf(e->script, sizeof(e->script), "%s/segmenter.sh", e->root);

    e->log = fopen(e->log_path, "a");
    if (!e->log) { perror("fopen log"); exit(2); }

    if (script_body) {
        FILE *f = fopen(e->script, "w");
        fprintf(f, "#!/bin/bash\n%s\n", script_body);
        fclose(f);
        chmod(e->script, 0755);
    }

    e->cfg = (ProcessorConfig){
        .output_dir = e->output, .processing_dir = e->processing,
        .done_dir = e->done, .error_dir = e->error,
        .segmenter_path = e->script,
        .segment_duration = 10, .max_segments = 0, .extension = ".ts",
        .stability_check = 0, .stability_wait_ms = 30, .timeout_s = 0,
        .log_file = e->log, .echo = NULL,
    };
    if (processor_prepare(&e->cfg) != 0) { fprintf(stderr, "processor_prepare a échoué\n"); exit(2); }
}

static void env_free(Env *e) {
    fclose(e->log);
    char cmd[300];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", e->root);
    if (system(cmd) != 0) fprintf(stderr, "nettoyage impossible\n");
}

static void make_video(const Env *e, const char *name, size_t bytes, char *path_out, size_t size) {
    snprintf(path_out, size, "%s/%s", e->watch, name);
    FILE *f = fopen(path_out, "w");
    for (size_t i = 0; i < bytes; i++) fputc('x', f);
    fclose(f);
}

static int exists_in(const char *dir, const char *name) {
    char p[400];
    snprintf(p, sizeof(p), "%s/%s", dir, name);
    return access(p, F_OK) == 0;
}

static int log_contains(const Env *e, const char *needle) {
    fflush(e->log);
    FILE *f = fopen(e->log_path, "r");
    if (!f) return 0;
    char line[2048];
    int found = 0;
    while (fgets(line, sizeof(line), f)) if (strstr(line, needle)) { found = 1; break; }
    fclose(f);
    return found;
}

static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

// Faux segmenteur qui réussit : $1 entrée, $2 dossier, $3 index, $4 base, $5 ext, $6 durée, $7 max
#define OK_SCRIPT \
    "echo \"$@\" > \"$2/args.txt\"\n" \
    "echo hello-from-segmenter\n" \
    "echo x > \"$2/segment-0$5\"; echo x > \"$2/segment-1$5\"\n" \
    "echo '#EXTM3U' > \"$3\""

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

static void test_success(void) {
    printf("\n[succès] déplacements, arguments, info.txt, journal\n");
    Env e; env_init(&e, OK_SCRIPT);
    char in[300]; make_video(&e, "Clip.MP4", 2 * 1048576, in, sizeof(in));

    ProcessResult r;
    int rc = processor_process(&e.cfg, in, &r);
    TEST_ASSERT(rc == 0, "retourne 0");
    TEST_ASSERT(exists_in(e.done, "Clip.MP4"), "vidéo dans done/");
    TEST_ASSERT(!exists_in(e.processing, "Clip.MP4"), "plus dans processing/");
    TEST_ASSERT(!exists_in(e.watch, "Clip.MP4"), "plus dans le dossier surveillé");
    TEST_ASSERT(exists_in(e.output, "Clip/Clip.m3u8"), "dossier de sortie nommé sans .MP4, playlist présente");
    TEST_ASSERT(exists_in(e.output, "Clip/info.txt"), "info.txt écrit");
    TEST_ASSERT(r.segments == 2, "2 segments comptés");
    TEST_ASSERT(r.bytes == 2 * 1048576, "taille mesurée");

    char args_path[400], args[1024] = "", want[1024];
    snprintf(args_path, sizeof(args_path), "%s/Clip/args.txt", e.output);
    FILE *f = fopen(args_path, "r");
    if (f) { if (fgets(args, sizeof(args), f)) args[strcspn(args, "\n")] = 0; fclose(f); }
    snprintf(want, sizeof(want), "%s/Clip.MP4 %s/Clip %s/Clip/Clip.m3u8 segment .ts 10 0",
             e.processing, e.output, e.output);
    TEST_ASSERT(strcmp(args, want) == 0, "arguments passés au segmenteur");

    TEST_ASSERT(log_contains(&e, "hello-from-segmenter"), "sortie du segmenteur dans le journal");
    TEST_ASSERT(log_contains(&e, "Perf: Clip.MP4 | taille=2 Mo"), "ligne Perf");
    TEST_ASSERT(log_contains(&e, "segments=2"), "Perf : nombre de segments");
    env_free(&e);
}

static void test_failure(void) {
    printf("\n[échec] le segmenteur retourne une erreur\n");
    Env e; env_init(&e, "echo boum >&2\nexit 3");
    char in[300]; make_video(&e, "v.mp4", 100, in, sizeof(in));

    TEST_ASSERT(processor_process(&e.cfg, in, NULL) == -1, "retourne -1");
    TEST_ASSERT(exists_in(e.error, "v.mp4"), "vidéo dans error/");
    TEST_ASSERT(!exists_in(e.done, "v.mp4"), "pas dans done/");
    TEST_ASSERT(log_contains(&e, "code de sortie 3"), "code de sortie journalisé");
    TEST_ASSERT(log_contains(&e, "boum"), "stderr du segmenteur dans le journal");
    env_free(&e);
}

static void test_crash(void) {
    printf("\n[plantage] le segmenteur est tué par un signal\n");
    Env e; env_init(&e, "kill -SEGV $$");
    char in[300]; make_video(&e, "v.mp4", 100, in, sizeof(in));

    TEST_ASSERT(processor_process(&e.cfg, in, NULL) == -1, "retourne -1, le programme survit");
    TEST_ASSERT(exists_in(e.error, "v.mp4"), "vidéo dans error/");
    TEST_ASSERT(log_contains(&e, "signal 11"), "signal journalisé");
    env_free(&e);
}

static void test_timeout(void) {
    printf("\n[délai] un segmenteur bloqué est arrêté\n");
    Env e; env_init(&e, "exec sleep 30");
    e.cfg.timeout_s = 1;
    char in[300]; make_video(&e, "v.mp4", 100, in, sizeof(in));

    long long t0 = now_ms();
    int rc = processor_process(&e.cfg, in, NULL);
    long long elapsed = now_ms() - t0;
    TEST_ASSERT(rc == -1, "retourne -1");
    TEST_ASSERT(elapsed >= 900 && elapsed < 5000, "arrêt après environ 1 s (pas 30 s)");
    TEST_ASSERT(exists_in(e.error, "v.mp4"), "vidéo dans error/");
    TEST_ASSERT(log_contains(&e, "délai dépassé"), "délai journalisé");
    env_free(&e);
}

static void test_missing_segmenter(void) {
    printf("\n[binaire absent] le segmenteur n'existe pas\n");
    Env e; env_init(&e, NULL);
    snprintf(e.script, sizeof(e.script), "/tmp/n-existe-pas-segmenter");
    e.cfg.segmenter_path = e.script;
    char in[300]; make_video(&e, "v.mp4", 100, in, sizeof(in));

    TEST_ASSERT(processor_process(&e.cfg, in, NULL) == -1, "retourne -1");
    TEST_ASSERT(exists_in(e.error, "v.mp4"), "vidéo dans error/");
    TEST_ASSERT(log_contains(&e, "lancement impossible"), "cause journalisée");
    env_free(&e);
}

static void test_missing_input(void) {
    printf("\n[fichier absent] la vidéo a disparu\n");
    Env e; env_init(&e, OK_SCRIPT);
    char in[300];
    snprintf(in, sizeof(in), "%s/fantome.mp4", e.watch);

    TEST_ASSERT(processor_process(&e.cfg, in, NULL) == -1, "retourne -1 sans planter");
    TEST_ASSERT(log_contains(&e, "Impossible de déplacer"), "erreur journalisée");
    env_free(&e);
}

static void test_stability(void) {
    printf("\n[stabilité] contrôle de la taille\n");
    {
        Env e; env_init(&e, OK_SCRIPT);
        e.cfg.stability_check = 1;
        char in[300]; make_video(&e, "stable.mp4", 1000, in, sizeof(in));
        ProcessResult r;
        TEST_ASSERT(processor_process(&e.cfg, in, &r) == 0, "fichier stable : traité");
        TEST_ASSERT(r.stability_ms >= 30, "au moins une pause de mesure");
        TEST_ASSERT(log_contains(&e, "Fichier stable"), "stabilité journalisée");
        env_free(&e);
    }
    {
        Env e; env_init(&e, OK_SCRIPT);
        e.cfg.stability_check = 1;
        char in[300]; make_video(&e, "vide.mp4", 0, in, sizeof(in));
        TEST_ASSERT(processor_process(&e.cfg, in, NULL) == -1, "fichier vide : jamais stable");
        TEST_ASSERT(exists_in(e.error, "vide.mp4"), "vidéo vide dans error/");
        env_free(&e);
    }
    {
        Env e; env_init(&e, OK_SCRIPT);
        e.cfg.stability_check = 0;
        e.cfg.stability_wait_ms = 2000;
        char in[300]; make_video(&e, "rapide.mp4", 1000, in, sizeof(in));
        ProcessResult r;
        TEST_ASSERT(processor_process(&e.cfg, in, &r) == 0, "contrôle désactivé : traité");
        TEST_ASSERT(r.stability_ms < 500, "sans attente");
        env_free(&e);
    }
    {
        Env e; env_init(&e, OK_SCRIPT);
        e.cfg.stability_check = 0;
        char in[300]; make_video(&e, "zero.mp4", 0, in, sizeof(in));
        TEST_ASSERT(processor_process(&e.cfg, in, NULL) == -1, "contrôle désactivé mais fichier vide : refusé");
        env_free(&e);
    }
}

static void test_recovery_in_processing(void) {
    printf("\n[reprise] vidéo déjà dans processing/ (redémarrage du service)\n");
    Env e; env_init(&e, OK_SCRIPT);
    char in[300];
    snprintf(in, sizeof(in), "%s/reprise.mp4", e.processing);
    FILE *f = fopen(in, "w"); fputs("contenu", f); fclose(f);

    TEST_ASSERT(processor_process(&e.cfg, in, NULL) == 0, "traitée sur place");
    TEST_ASSERT(exists_in(e.done, "reprise.mp4"), "dans done/");
    TEST_ASSERT(!exists_in(e.processing, "reprise.mp4"), "processing/ vidé");
    env_free(&e);
}

static void test_name_without_extension(void) {
    printf("\n[nom] fichier sans extension .mp4\n");
    Env e; env_init(&e, OK_SCRIPT);
    char in[300]; make_video(&e, "brut", 100, in, sizeof(in));
    TEST_ASSERT(processor_process(&e.cfg, in, NULL) == 0, "traité");
    TEST_ASSERT(exists_in(e.output, "brut/brut.m3u8"), "nom gardé tel quel");
    env_free(&e);
}

static void test_path_too_long(void) {
    printf("\n[chemin trop long] aucun chemin tronqué\n");
    Env e; env_init(&e, OK_SCRIPT);
    char name[400];
    memset(name, 'a', 300);
    snprintf(name + 300, sizeof(name) - 300, ".mp4");
    TEST_ASSERT(processor_process(&e.cfg, "/tmp/inexistant/aaaa.mp4", NULL) == -1, "fichier absent : -1");
    // nom de plus de 255 caractères : le système de fichiers le refuse, la fonction ne plante pas
    char in[600];
    snprintf(in, sizeof(in), "%s/%s", e.watch, name);
    TEST_ASSERT(processor_process(&e.cfg, in, NULL) == -1, "nom de fichier trop long : -1 sans planter");
    env_free(&e);
}

// Plusieurs threads en même temps, chacun sa vidéo ; le faux segmenteur dort 300 ms.
#define THREADS 6

typedef struct { Env *e; char path[300]; int rc; } ThreadArg;

static void *worker(void *p) {
    ThreadArg *a = p;
    a->rc = processor_process(&a->e->cfg, a->path, NULL);
    return NULL;
}

static void test_concurrent(void) {
    printf("\n[parallèle] %d threads, chacun sa vidéo\n", THREADS);
    Env e; env_init(&e, "sleep 0.3\n" OK_SCRIPT);
    ThreadArg args[THREADS];
    pthread_t th[THREADS];

    for (int i = 0; i < THREADS; i++) {
        char name[32]; snprintf(name, sizeof(name), "p%d.mp4", i);
        args[i].e = &e;
        make_video(&e, name, 1000, args[i].path, sizeof(args[i].path));
    }

    long long t0 = now_ms();
    for (int i = 0; i < THREADS; i++) pthread_create(&th[i], NULL, worker, &args[i]);
    for (int i = 0; i < THREADS; i++) pthread_join(th[i], NULL);
    long long elapsed = now_ms() - t0;

    int all_ok = 1, all_done = 1;
    for (int i = 0; i < THREADS; i++) {
        char name[32]; snprintf(name, sizeof(name), "p%d.mp4", i);
        if (args[i].rc != 0) all_ok = 0;
        if (!exists_in(e.done, name)) all_done = 0;
    }
    TEST_ASSERT(all_ok, "tous les traitements réussissent");
    TEST_ASSERT(all_done, "toutes les vidéos dans done/");
    TEST_ASSERT(elapsed < THREADS * 300, "plus rapide qu'en série");

    // chaque ligne du journal doit être entière : on compte les lignes Perf
    fflush(e.log);
    FILE *f = fopen(e.log_path, "r");
    char line[2048]; int perf = 0, broken = 0;
    while (fgets(line, sizeof(line), f)) {
        if (strstr(line, "Perf: ")) { perf++; if (!strstr(line, "segments=2\n")) broken++; }
    }
    fclose(f);
    TEST_ASSERT(perf == THREADS && broken == 0, "une ligne Perf entière par vidéo (journal non mélangé)");
    env_free(&e);
}

static void test_real_segmenter(void) {
    const char *seg = getenv("REAL_SEGMENTER");
    const char *vid = getenv("REAL_VIDEO");
    if (!seg || !vid) { printf("\n[réel] ignoré (REAL_SEGMENTER et REAL_VIDEO non définis)\n"); return; }

    printf("\n[réel] vrai segmenteur, vraie vidéo\n");
    Env e; env_init(&e, NULL);
    e.cfg.segmenter_path = seg;
    e.cfg.timeout_s = 120;
    char in[300];
    snprintf(in, sizeof(in), "%s/reel.mp4", e.watch);
    char cmd[800];
    snprintf(cmd, sizeof(cmd), "cp '%s' '%s'", vid, in);
    if (system(cmd) != 0) { printf("  copie impossible\n"); env_free(&e); return; }

    ProcessResult r;
    TEST_ASSERT(processor_process(&e.cfg, in, &r) == 0, "segmentation réussie");
    TEST_ASSERT(exists_in(e.output, "reel/reel.m3u8"), "playlist présente");
    TEST_ASSERT(r.segments > 0, "segments produits");
    TEST_ASSERT(exists_in(e.done, "reel.mp4"), "vidéo dans done/");
    printf("  (segments=%d, %d ms)\n", r.segments, r.segment_ms);
    env_free(&e);
}

int main(void) {
    alarm(120);

    printf("=== Tests processor ===\n");
    test_success();
    test_failure();
    test_crash();
    test_timeout();
    test_missing_segmenter();
    test_missing_input();
    test_stability();
    test_recovery_in_processing();
    test_name_without_extension();
    test_path_too_long();
    test_concurrent();
    test_real_segmenter();

    printf("\n=== Resultat : %d/%d tests reussis ===\n", tests_passed, tests_run);
    return tests_passed == tests_run ? 0 : 1;
}
