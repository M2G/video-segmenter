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

// Supprime un dossier et tout ce qu'il contient, sans suivre les liens symboliques.
// Retourne 0 si tout est supprimé.
static int remove_tree(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return errno == ENOENT ? 0 : -1;

    if (!S_ISDIR(st.st_mode)) return unlink(path);

    DIR *d = opendir(path);
    if (!d) return -1;

    int failed = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        char child[PATH_MAX];
        int n = snprintf(child, sizeof(child), "%s/%s", path, e->d_name);
        if (n < 0 || (size_t)n >= sizeof(child)) { failed = 1; continue; }
        if (remove_tree(child) != 0) failed = 1;
    }
    closedir(d);

    if (failed) return -1;
    return rmdir(path);
}

// Vidéos .mp4 anciennes directement dans 'dir'.
static void clean_videos(const char *dir, time_t cutoff, CleanupStats *stats) {
    DIR *d = opendir(dir);
    if (!d) { if (errno != ENOENT) stats->errors++; return; }

    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (!has_mp4_extension(e->d_name)) continue;

        char path[PATH_MAX];
        int n = snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
        if (n < 0 || (size_t)n >= sizeof(path)) { stats->errors++; continue; }

        struct stat st;
        if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        if (st.st_mtime >= cutoff) continue;

        if (unlink(path) == 0) stats->files_removed++;
        else stats->errors++;
    }
    closedir(d);
}

// Sous-dossiers anciens de 'dir'.
static void clean_subdirs(const char *dir, time_t cutoff, CleanupStats *stats) {
    DIR *d = opendir(dir);
    if (!d) { if (errno != ENOENT) stats->errors++; return; }

    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;

        char path[PATH_MAX];
        int n = snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
        if (n < 0 || (size_t)n >= sizeof(path)) { stats->errors++; continue; }

        struct stat st;
        if (lstat(path, &st) != 0 || !S_ISDIR(st.st_mode)) continue;   // lien ou fichier : ignoré
        if (st.st_mtime >= cutoff) continue;

        if (remove_tree(path) == 0) stats->dirs_removed++;
        else stats->errors++;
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

    clean_videos(cfg->done_dir, cutoff, stats);
    clean_videos(cfg->error_dir, cutoff, stats);
    clean_subdirs(cfg->output_dir, cutoff, stats);
    return 0;
}
