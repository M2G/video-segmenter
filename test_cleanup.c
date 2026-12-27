// test_cleanup.c
//
// Tests de cleanup.c (suppression des anciens fichiers). Linux uniquement.
//
// Chaque test travaille dans un dossier /tmp/ctest-XXXXXX qu'il crée. Ces dossiers ne sont
// pas effacés par le test : lancé dans 'docker run --rm', ils disparaissent avec le conteneur.
//
// Compilation :
//   gcc -Wall -Wextra -O1 -g test_cleanup.c cleanup.c -o test_cleanup
// Avec les outils de vérification : ajouter -fsanitize=address,undefined
//
// Exécution :
//   ./test_cleanup

#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "cleanup.h"

static int tests_run    = 0;
static int tests_passed = 0;

#define TEST_ASSERT(cond, msg)                                              \
    do {                                                                    \
        tests_run++;                                                        \
        if (cond) { tests_passed++; printf("  PASS: %s\n", msg); }          \
        else      { printf("  FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); } \
    } while (0)

#define DAY 86400

typedef struct {
    char root[96], done[128], error[128], output[128];
    CleanupConfig cfg;
} Env;

static void env_init(Env *e) {
    snprintf(e->root, sizeof(e->root), "/tmp/ctest-XXXXXX");
    if (!mkdtemp(e->root)) { perror("mkdtemp"); exit(2); }
    snprintf(e->done, sizeof(e->done), "%s/done", e->root);
    snprintf(e->error, sizeof(e->error), "%s/error", e->root);
    snprintf(e->output, sizeof(e->output), "%s/out", e->root);
    mkdir(e->done, 0755);
    mkdir(e->error, 0755);
    mkdir(e->output, 0755);
    e->cfg = (CleanupConfig){ e->done, e->error, e->output, 7 };
}

// Date de modification = maintenant - age_days jours
static void set_age(const char *path, int age_days) {
    struct timespec ts[2];
    ts[0].tv_sec = ts[1].tv_sec = time(NULL) - (time_t)age_days * DAY;
    ts[0].tv_nsec = ts[1].tv_nsec = 0;
    utimensat(AT_FDCWD, path, ts, AT_SYMLINK_NOFOLLOW);
}

static void make_file(const char *dir, const char *name, int age_days) {
    char p[400];
    snprintf(p, sizeof(p), "%s/%s", dir, name);
    FILE *f = fopen(p, "w");
    if (!f) { perror("fopen"); exit(2); }
    fputs("x", f);
    fclose(f);
    set_age(p, age_days);
}

// Dossier de segments avec un contenu, puis la date du dossier lui-même
static void make_job_dir(const char *output, const char *name, int age_days) {
    char dir[400], sub[500];
    snprintf(dir, sizeof(dir), "%s/%s", output, name);
    mkdir(dir, 0755);
    make_file(dir, "segment-0.ts", age_days);
    make_file(dir, "segment-1.ts", age_days);
    make_file(dir, "index.m3u8", age_days);
    snprintf(sub, sizeof(sub), "%s/sous-dossier", dir);
    mkdir(sub, 0755);
    make_file(sub, "x.bin", age_days);
    set_age(sub, age_days);
    set_age(dir, age_days);   // en dernier : ajouter des fichiers modifie la date du dossier
}

static int exists(const char *dir, const char *name) {
    char p[400];
    snprintf(p, sizeof(p), "%s/%s", dir, name);
    struct stat st;
    return lstat(p, &st) == 0;
}

static void test_old_videos(void) {
    printf("\n[vidéos] seules les anciennes .mp4 de done/ et error/ partent\n");
    Env e; env_init(&e);
    make_file(e.done, "vieille.mp4", 10);
    make_file(e.done, "recente.mp4", 2);
    make_file(e.done, "VIEILLE-MAJ.MP4", 30);
    make_file(e.done, "notes.txt", 30);
    make_file(e.error, "erreur-vieille.mp4", 8);
    make_file(e.error, "erreur-recente.mp4", 1);

    CleanupStats s;
    TEST_ASSERT(cleanup_run(&e.cfg, time(NULL), &s) == 0, "retourne 0");
    TEST_ASSERT(!exists(e.done, "vieille.mp4"), "vieille vidéo supprimée");
    TEST_ASSERT(!exists(e.done, "VIEILLE-MAJ.MP4"), "extension en majuscules reconnue");
    TEST_ASSERT(exists(e.done, "recente.mp4"), "vidéo récente conservée");
    TEST_ASSERT(exists(e.done, "notes.txt"), "autre type de fichier conservé");
    TEST_ASSERT(!exists(e.error, "erreur-vieille.mp4"), "vieille vidéo en erreur supprimée");
    TEST_ASSERT(exists(e.error, "erreur-recente.mp4"), "vidéo en erreur récente conservée");
    TEST_ASSERT(s.files_removed == 3 && s.dirs_removed == 0 && s.errors == 0, "compteurs : 3 vidéos");
}

static void test_old_dirs(void) {
    printf("\n[segments] les dossiers anciens partent avec leur contenu\n");
    Env e; env_init(&e);
    make_job_dir(e.output, "ancien", 10);
    make_job_dir(e.output, "recent", 1);
    make_file(e.output, "fichier-isole.txt", 30);

    CleanupStats s;
    cleanup_run(&e.cfg, time(NULL), &s);
    TEST_ASSERT(!exists(e.output, "ancien"), "ancien dossier supprimé (avec son contenu)");
    TEST_ASSERT(exists(e.output, "recent/segment-0.ts"), "dossier récent intact");
    TEST_ASSERT(exists(e.output, "fichier-isole.txt"), "fichier isolé non touché");
    TEST_ASSERT(s.dirs_removed == 1 && s.errors == 0, "compteurs : 1 dossier");
}

static void test_active_dir_is_kept(void) {
    printf("\n[écriture en cours] un dossier récent n'est jamais touché, même avec de vieux fichiers\n");
    Env e; env_init(&e);
    make_job_dir(e.output, "en-cours", 10);
    char dir[300];
    snprintf(dir, sizeof(dir), "%s/en-cours", e.output);
    set_age(dir, 0);   // le segmenteur vient d'y écrire

    cleanup_run(&e.cfg, time(NULL), NULL);
    TEST_ASSERT(exists(e.output, "en-cours/segment-0.ts"), "dossier conservé");
}

static void test_symlinks_not_followed(void) {
    printf("\n[liens symboliques] jamais suivis\n");
    Env e; env_init(&e);

    // une cible hors du dossier, que des liens anciens désignent
    char target[200], link[300], victim[300];
    snprintf(target, sizeof(target), "%s/cible", e.root);
    mkdir(target, 0755);
    make_file(target, "precieux.txt", 100);
    snprintf(link, sizeof(link), "%s/lien", e.output);
    if (symlink(target, link) != 0) { perror("symlink"); exit(2); }
    set_age(link, 100);

    snprintf(victim, sizeof(victim), "%s/precieux.txt", target);
    char link2[300];
    snprintf(link2, sizeof(link2), "%s/lien.mp4", e.done);
    if (symlink(victim, link2) != 0) { perror("symlink"); exit(2); }
    set_age(link2, 100);

    cleanup_run(&e.cfg, time(NULL), NULL);
    TEST_ASSERT(exists(target, "precieux.txt"), "le contenu de la cible est intact");
    TEST_ASSERT(exists(e.output, "lien"), "le lien de dossier n'est pas supprimé");
    TEST_ASSERT(exists(e.done, "lien.mp4"), "le lien vers une vidéo n'est pas supprimé");
}

static void test_invalid_config(void) {
    printf("\n[configuration] valeurs dangereuses refusées\n");
    Env e; env_init(&e);
    make_file(e.done, "vieille.mp4", 10);

    CleanupConfig bad = e.cfg;
    bad.retention_days = 0;
    TEST_ASSERT(cleanup_run(&bad, time(NULL), NULL) == -1, "0 jour refusé");
    bad = e.cfg; bad.retention_days = -3;
    TEST_ASSERT(cleanup_run(&bad, time(NULL), NULL) == -1, "durée négative refusée");
    bad = e.cfg; bad.output_dir = "/";
    TEST_ASSERT(cleanup_run(&bad, time(NULL), NULL) == -1, "dossier de sortie \"/\" refusé");
    bad = e.cfg; bad.done_dir = "";
    TEST_ASSERT(cleanup_run(&bad, time(NULL), NULL) == -1, "chemin vide refusé");
    bad = e.cfg; bad.error_dir = NULL;
    TEST_ASSERT(cleanup_run(&bad, time(NULL), NULL) == -1, "chemin NULL refusé");
    TEST_ASSERT(cleanup_run(NULL, time(NULL), NULL) == -1, "configuration NULL refusée");
    TEST_ASSERT(exists(e.done, "vieille.mp4"), "rien n'a été supprimé");
}

static void test_missing_dirs(void) {
    printf("\n[dossiers absents] aucune erreur\n");
    CleanupConfig cfg = { "/tmp/n-existe-pas-1", "/tmp/n-existe-pas-2", "/tmp/n-existe-pas-3", 7 };
    CleanupStats s;
    TEST_ASSERT(cleanup_run(&cfg, time(NULL), &s) == 0, "retourne 0");
    TEST_ASSERT(s.errors == 0, "pas d'erreur comptée");
}

static void test_reference_time(void) {
    printf("\n[date de référence] 'now' est respecté\n");
    Env e; env_init(&e);
    make_file(e.done, "v.mp4", 2);

    TEST_ASSERT(cleanup_run(&e.cfg, time(NULL), NULL) == 0 && exists(e.done, "v.mp4"),
                "aujourd'hui : conservée");
    cleanup_run(&e.cfg, time(NULL) + 6 * DAY, NULL);
    TEST_ASSERT(!exists(e.done, "v.mp4"), "dans 6 jours (8 jours d'âge) : supprimée");
}

int main(void) {
    printf("=== Tests cleanup ===\n");
    test_old_videos();
    test_old_dirs();
    test_active_dir_is_kept();
    test_symlinks_not_followed();
    test_invalid_config();
    test_missing_dirs();
    test_reference_time();

    printf("\n=== Resultat : %d/%d tests reussis ===\n", tests_passed, tests_run);
    return tests_passed == tests_run ? 0 : 1;
}
