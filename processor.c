#define _GNU_SOURCE
#include "processor.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

#define DEFAULT_STABILITY_WAIT_MS 2000
#define STABILITY_MAX_ATTEMPTS    5

// ---------------------------------------------------------------------------
// Outils
// ---------------------------------------------------------------------------

static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void sleep_ms(int ms) {
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) { }
}

// Écrit une ligne datée dans le journal (et dans la copie). Une ligne = un seul fputs,
// donc deux threads ne mélangent pas leurs lignes.
void processor_log(const ProcessorConfig *cfg, int is_error, const char *fmt, ...) {
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    char stamp[32];
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &tm);

    char line[1100];
    snprintf(line, sizeof(line), "[%s] %s%s\n", stamp, is_error ? "ERROR: " : "", msg);

    if (cfg->log_file) { fputs(line, cfg->log_file); fflush(cfg->log_file); }
    if (cfg->echo)     { fputs(line, cfg->echo);     fflush(cfg->echo); }
}

int processor_mkdir_p(const char *path) {
    char tmp[PATH_MAX];
    size_t n = strlen(path);
    if (n == 0 || n >= sizeof(tmp)) return -1;
    memcpy(tmp, path, n + 1);

    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/') continue;
        *p = '\0';
        if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return -1;
        *p = '/';
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return -1;
    return 0;
}

static long long file_size(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 ? (long long)st.st_size : 0;
}

// "Clip.MP4" -> "Clip" ; un nom sans .mp4 est gardé tel quel.
static void strip_mp4(const char *filename, char *out, size_t out_size) {
    size_t len = strlen(filename);
    if (len > 4 && strcasecmp(filename + len - 4, ".mp4") == 0) len -= 4;
    if (len >= out_size) len = out_size - 1;
    memcpy(out, filename, len);
    out[len] = '\0';
}

// Écrit "a/b" dans out. Retourne -1 si le chemin est trop long (jamais de chemin tronqué).
static int join_path(char *out, size_t size, const char *a, const char *b) {
    int n = snprintf(out, size, "%s/%s", a, b);
    return (n < 0 || (size_t)n >= size) ? -1 : 0;
}

static const char *base_name(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static void move_to_dir(const ProcessorConfig *cfg, const char *file, const char *dir) {
    char dest[PATH_MAX];
    if (join_path(dest, sizeof(dest), dir, base_name(file)) != 0) {
        processor_log(cfg, 1, "Chemin trop long : %s/%s", dir, base_name(file));
        return;
    }
    if (strcmp(file, dest) == 0) return;
    if (rename(file, dest) != 0) {
        processor_log(cfg, 1, "Impossible de déplacer %s vers %s : %s", file, dir, strerror(errno));
    }
}

// Compte les segments "segment-*<extension>" du dossier.
static int count_segments(const char *dir, const char *ext) {
    DIR *d = opendir(dir);
    if (!d) return 0;

    size_t ext_len = strlen(ext);
    int count = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        size_t len = strlen(e->d_name);
        if (strncmp(e->d_name, "segment-", 8) == 0 && len >= ext_len &&
            strcmp(e->d_name + len - ext_len, ext) == 0) {
            count++;
        }
    }
    closedir(d);
    return count;
}

// ---------------------------------------------------------------------------
// Contrôle de stabilité
// ---------------------------------------------------------------------------

// Deux mesures de taille espacées : identiques et non nulles = le fichier ne bouge plus.
static int wait_stable(const ProcessorConfig *cfg, const char *path) {
    int wait_ms = cfg->stability_wait_ms > 0 ? cfg->stability_wait_ms : DEFAULT_STABILITY_WAIT_MS;

    for (int attempt = 0; attempt <= STABILITY_MAX_ATTEMPTS; attempt++) {
        if (access(path, F_OK) != 0) {
            processor_log(cfg, 0, "Fichier introuvable: %s", path);
            return -1;
        }
        long long size1 = file_size(path);
        sleep_ms(wait_ms);
        long long size2 = file_size(path);
        processor_log(cfg, 0, "Vérification stabilité: taille1=%lld, taille2=%lld", size1, size2);

        if (size1 == size2 && size1 > 0) return 0;
        if (attempt < STABILITY_MAX_ATTEMPTS) {
            processor_log(cfg, 0, "Tentative %d/%d - Fichier potentiellement en cours d'écriture, attente...",
                 attempt + 1, STABILITY_MAX_ATTEMPTS);
        }
    }
    return -1;
}

// ---------------------------------------------------------------------------
// Sous-processus
// ---------------------------------------------------------------------------

typedef enum { RUN_OK, RUN_FAILED, RUN_TIMEOUT, RUN_SPAWN_ERROR } RunStatus;

// Lance le segmenteur et attend sa fin. 'detail' reçoit une phrase pour le journal.
static RunStatus run_segmenter(const ProcessorConfig *cfg, char *const argv[],
                               char *detail, size_t detail_size) {
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    if (cfg->log_file) {
        int fd = fileno(cfg->log_file);
        posix_spawn_file_actions_adddup2(&fa, fd, 1);
        posix_spawn_file_actions_adddup2(&fa, fd, 2);
    } else {
        posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
        posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
    }

    pid_t pid;
    int rc = posix_spawn(&pid, cfg->segmenter_path, &fa, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    if (rc != 0) {
        snprintf(detail, detail_size, "lancement impossible (%s)", strerror(rc));
        return RUN_SPAWN_ERROR;
    }

    int status = 0;
    int timed_out = 0;

    if (cfg->timeout_s <= 0) {
        while (waitpid(pid, &status, 0) < 0) {
            if (errno != EINTR) { snprintf(detail, detail_size, "waitpid: %s", strerror(errno)); return RUN_FAILED; }
        }
    } else {
        long long deadline = now_ms() + (long long)cfg->timeout_s * 1000;
        int delay = 1;
        for (;;) {
            pid_t r = waitpid(pid, &status, WNOHANG);
            if (r == pid) break;
            if (r < 0 && errno != EINTR) {
                snprintf(detail, detail_size, "waitpid: %s", strerror(errno));
                return RUN_FAILED;
            }
            if (now_ms() >= deadline) {
                kill(pid, SIGKILL);
                while (waitpid(pid, &status, 0) < 0 && errno == EINTR) { }
                timed_out = 1;
                break;
            }
            sleep_ms(delay);
            if (delay < 50) delay *= 2;
        }
    }

    if (timed_out) {
        snprintf(detail, detail_size, "délai dépassé (%d s), sous-processus arrêté", cfg->timeout_s);
        return RUN_TIMEOUT;
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) return RUN_OK;
    if (WIFSIGNALED(status)) {
        snprintf(detail, detail_size, "sous-processus tué par le signal %d (%s)",
                 WTERMSIG(status), strsignal(WTERMSIG(status)));
    } else {
        snprintf(detail, detail_size, "code de sortie %d", WEXITSTATUS(status));
    }
    return RUN_FAILED;
}

// ---------------------------------------------------------------------------
// API
// ---------------------------------------------------------------------------

int processor_prepare(const ProcessorConfig *cfg) {
    if (processor_mkdir_p(cfg->output_dir) != 0) return -1;
    if (processor_mkdir_p(cfg->processing_dir) != 0) return -1;
    if (processor_mkdir_p(cfg->done_dir) != 0) return -1;
    if (processor_mkdir_p(cfg->error_dir) != 0) return -1;
    return 0;
}

int processor_process(const ProcessorConfig *cfg, const char *input_path, ProcessResult *result) {
    ProcessResult local = {0};
    if (!result) result = &local;
    memset(result, 0, sizeof(*result));

    const char *filename = base_name(input_path);
    char name[NAME_MAX + 1];
    strip_mp4(filename, name, sizeof(name));

    processor_log(cfg, 0, "=========================================");
    processor_log(cfg, 0, "Traitement: %s", filename);
    processor_log(cfg, 0, "=========================================");

    // 1. vers processing/ (déjà dedans : rien à faire)
    char processing_file[PATH_MAX];
    if (join_path(processing_file, sizeof(processing_file), cfg->processing_dir, filename) != 0) {
        processor_log(cfg, 1, "Chemin trop long : %s/%s", cfg->processing_dir, filename);
        return -1;
    }
    if (strcmp(input_path, processing_file) != 0 && rename(input_path, processing_file) != 0) {
        processor_log(cfg, 1, "Impossible de déplacer le fichier vers processing : %s", strerror(errno));
        return -1;
    }

    result->bytes = file_size(processing_file);
    long long t_start = now_ms();

    // 2. stabilité
    if (!cfg->stability_check && result->bytes > 0) {
        processor_log(cfg, 0, "Contrôle de stabilité désactivé");
    } else {
        processor_log(cfg, 0, "Vérification de la stabilité du fichier...");
        if (wait_stable(cfg, processing_file) != 0) {
            processor_log(cfg, 1, "Le fichier n'est pas stable : %s", filename);
            move_to_dir(cfg, processing_file, cfg->error_dir);
            return -1;
        }
        processor_log(cfg, 0, "Fichier stable, début du traitement");
        result->bytes = file_size(processing_file);
    }
    long long t_stable = now_ms();
    result->stability_ms = (int)(t_stable - t_start);

    // 3. sous-processus
    char output_subdir[PATH_MAX], index_file[PATH_MAX];
    char index_name[NAME_MAX + 8];
    snprintf(index_name, sizeof(index_name), "%s.m3u8", name);
    if (join_path(output_subdir, sizeof(output_subdir), cfg->output_dir, name) != 0 ||
        join_path(index_file, sizeof(index_file), output_subdir, index_name) != 0) {
        processor_log(cfg, 1, "Chemin de sortie trop long pour %s", filename);
        move_to_dir(cfg, processing_file, cfg->error_dir);
        return -1;
    }

    if (processor_mkdir_p(output_subdir) != 0) {
        processor_log(cfg, 1, "Impossible de créer %s : %s", output_subdir, strerror(errno));
        move_to_dir(cfg, processing_file, cfg->error_dir);
        return -1;
    }

    char duration[16], max_segments[16];
    snprintf(duration, sizeof(duration), "%d", cfg->segment_duration);
    snprintf(max_segments, sizeof(max_segments), "%d", cfg->max_segments);
    const char *ext = cfg->extension ? cfg->extension : ".ts";

    char *argv[] = { (char *)cfg->segmenter_path, processing_file, output_subdir, index_file,
                     "segment", (char *)ext, duration, max_segments, NULL };

    processor_log(cfg, 0, "Lancement de la segmentation...");
    processor_log(cfg, 0, "Commande: %s \"%s\" \"%s\" \"%s\" \"segment\" \"%s\" \"%s\" \"%s\"",
         cfg->segmenter_path, processing_file, output_subdir, index_file, ext, duration, max_segments);

    char detail[256] = "";
    RunStatus st = run_segmenter(cfg, argv, detail, sizeof(detail));
    long long t_done = now_ms();
    result->segment_ms = (int)(t_done - t_stable);

    if (st != RUN_OK) {
        processor_log(cfg, 1, "Échec de la segmentation: %s (%s)", filename, detail);
        move_to_dir(cfg, processing_file, cfg->error_dir);
        return -1;
    }

    // 4. succès
    processor_log(cfg, 0, "Segmentation réussie: %s", filename);
    move_to_dir(cfg, processing_file, cfg->done_dir);

    char info_path[PATH_MAX];
    FILE *info = NULL;
    if (join_path(info_path, sizeof(info_path), output_subdir, "info.txt") == 0) info = fopen(info_path, "w");
    if (info) {
        char stamp[32];
        time_t t = time(NULL);
        struct tm tm;
        localtime_r(&t, &tm);
        strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &tm);
        fprintf(info, "Fichier source: %s\nDate de traitement: %s\nDurée segments: %ds\nIndex: %s.m3u8\n",
                filename, stamp, cfg->segment_duration, name);
        fclose(info);
    }

    result->segments = count_segments(output_subdir, ext);
    processor_log(cfg, 0, "Fichiers générés dans: %s", output_subdir);
    processor_log(cfg, 0, "Nombre de segments: %d", result->segments);

    double mb = (double)result->bytes / 1048576.0;
    double sec = (result->segment_ms > 0 ? result->segment_ms : 1) / 1000.0;
    processor_log(cfg, 0, "Perf: %s | taille=%.0f Mo | stabilité=%d ms | segmentation=%d ms | débit=%.1f Mo/s | segments=%d",
         filename, mb, result->stability_ms, result->segment_ms, mb / sec, result->segments);
    return 0;
}
