#define _GNU_SOURCE
#include "cleanup.h"

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

static int is_safe_dir(const char *dir) {
    if (!dir || dir[0] == '\0') return 0;
    if (strcmp(dir, "/") == 0 || strcmp(dir, ".") == 0 || strcmp(dir, "..") == 0) return 0;
    return 1;
}

static int has_mp4_extension(const char *name) {
    size_t len = strlen(name);
    return len > 4 && strcasecmp(name + len - 4, ".mp4") == 0;
}

static int remove_tree(const char *path);

static int is_dot_entry(const char *name) {
    return strcmp(name, ".") == 0 || strcmp(name, "..") == 0;
}

// Écrit "dir/name" dans out. Retourne -1 si le chemin est trop long.
static int join_path(char *out, size_t size, const char *dir, const char *name) {
    int n = snprintf(out, size, "%s/%s", dir, name);
    return (n < 0 || (size_t)n >= size) ? -1 : 0;
}

// Supprime le contenu d'un dossier ouvert. Retourne 0 si tout est supprimé.
static int remove_children(DIR *d, const char *path) {
    int failed = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (is_dot_entry(e->d_name)) continue;
        char child[PATH_MAX];
        if (join_path(child, sizeof(child), path, e->d_name) != 0 || remove_tree(child) != 0) failed = 1;
    }
    return failed ? -1 : 0;
}

// Supprime un dossier et tout ce qu'il contient, sans suivre les liens symboliques.
// Retourne 0 si tout est supprimé.
static int remove_tree(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return errno == ENOENT ? 0 : -1;

    if (!S_ISDIR(st.st_mode)) return unlink(path);

    DIR *d = opendir(path);
    if (!d) return -1;
    int rc = remove_children(d, path);
    closedir(d);

    return rc == 0 ? rmdir(path) : -1;
}

typedef enum { KIND_VIDEO_FILES, KIND_SUBDIRS } Kind;

// L'entrée 'name' de 'dir' est-elle du bon genre (vidéo .mp4 ou sous-dossier) et plus vieille que cutoff ?
// Un lien symbolique n'est jamais retenu. Retourne -1 si le chemin est trop long, 1 si oui, 0 sinon.
static int is_expired(const char *dir, const char *name, Kind kind, time_t cutoff, char *path, size_t size) {
    if (kind == KIND_VIDEO_FILES ? !has_mp4_extension(name) : is_dot_entry(name)) return 0;
    if (join_path(path, size, dir, name) != 0) return -1;

    struct stat st;
    if (lstat(path, &st) != 0) return 0;
    int right_type = kind == KIND_VIDEO_FILES ? S_ISREG(st.st_mode) : S_ISDIR(st.st_mode);
    return right_type && st.st_mtime < cutoff;
}

// Supprime une entrée retenue et met à jour les compteurs.
static void remove_entry(const char *path, Kind kind, CleanupStats *stats) {
    int is_file = kind == KIND_VIDEO_FILES;
    if ((is_file ? unlink(path) : remove_tree(path)) != 0) {
        stats->errors++;
    } else if (is_file) {
        stats->files_removed++;
    } else {
        stats->dirs_removed++;
    }
}

// Supprime les vidéos .mp4 (ou les sous-dossiers) anciens directement dans 'dir'.
static void clean_dir(const char *dir, time_t cutoff, Kind kind, CleanupStats *stats) {
    DIR *d = opendir(dir);
    if (!d) { if (errno != ENOENT) stats->errors++; return; }

    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        char path[PATH_MAX];
        int expired = is_expired(dir, e->d_name, kind, cutoff, path, sizeof(path));
        if (expired < 0) { stats->errors++; continue; }
        if (!expired) continue;

        remove_entry(path, kind, stats);
    }
    closedir(d);
}

int cleanup_run(const CleanupConfig *cfg, time_t now, CleanupStats *stats) {
    CleanupStats local;
    if (!stats) stats = &local;
    memset(stats, 0, sizeof(*stats));

    if (!cfg || cfg->retention_days <= 0) return -1;
    if (!is_safe_dir(cfg->done_dir) || !is_safe_dir(cfg->error_dir) || !is_safe_dir(cfg->output_dir)) return -1;

    time_t cutoff = now - (time_t)cfg->retention_days * 86400;

    clean_dir(cfg->done_dir, cutoff, KIND_VIDEO_FILES, stats);
    clean_dir(cfg->error_dir, cutoff, KIND_VIDEO_FILES, stats);
    clean_dir(cfg->output_dir, cutoff, KIND_SUBDIRS, stats);
    return 0;
}
