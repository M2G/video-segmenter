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

// Lance le segmenteur : stdin vers /dev/null, stdout et stderr vers le journal (ou /dev/null).
static int spawn_segmenter(const ProcessorConfig *cfg, char *const argv[], pid_t *pid) {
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

    int rc = posix_spawn(pid, cfg->segmenter_path, &fa, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    return rc;
}

// Attend la fin du sous-processus, sans limite de durée. 0 si terminé.
static int wait_forever(pid_t pid, int *status) {
    while (waitpid(pid, status, 0) < 0) {
        if (errno != EINTR) return -1;
    }
    return 0;
}

typedef enum { WAIT_DONE, WAIT_TIMEOUT, WAIT_ERROR } WaitStatus;

// Attend la fin du sous-processus ; le tue s'il dépasse timeout_s secondes.
static WaitStatus wait_with_timeout(pid_t pid, int timeout_s, int *status) {
    long long deadline = now_ms() + (long long)timeout_s * 1000;
    int delay = 1;
    for (;;) {
        pid_t r = waitpid(pid, status, WNOHANG);
        if (r == pid) return WAIT_DONE;
        if (r < 0 && errno != EINTR) return WAIT_ERROR;
        if (now_ms() >= deadline) {
            kill(pid, SIGKILL);
            while (waitpid(pid, status, 0) < 0 && errno == EINTR) { }
            return WAIT_TIMEOUT;
        }
        sleep_ms(delay);
        if (delay < 50) delay *= 2;
    }
}

// Traduit le statut de sortie en RunStatus et en phrase pour le journal.
static RunStatus describe_exit(int status, char *detail, size_t detail_size) {
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) return RUN_OK;
    if (WIFSIGNALED(status)) {
        snprintf(detail, detail_size, "sous-processus tué par le signal %d (%s)",
                 WTERMSIG(status), strsignal(WTERMSIG(status)));
    } else {
        snprintf(detail, detail_size, "code de sortie %d", WEXITSTATUS(status));
    }
    return RUN_FAILED;
}

// Lance le segmenteur et attend sa fin. 'detail' reçoit une phrase pour le journal.
static RunStatus run_segmenter(const ProcessorConfig *cfg, char *const argv[],
                               char *detail, size_t detail_size) {
    pid_t pid;
    int rc = spawn_segmenter(cfg, argv, &pid);
    if (rc != 0) {
        snprintf(detail, detail_size, "lancement impossible (%s)", strerror(rc));
        return RUN_SPAWN_ERROR;
    }

    int status = 0;
    if (cfg->timeout_s <= 0) {
        if (wait_forever(pid, &status) != 0) {
            snprintf(detail, detail_size, "waitpid: %s", strerror(errno));
            return RUN_FAILED;
        }
        return describe_exit(status, detail, detail_size);
    }

    switch (wait_with_timeout(pid, cfg->timeout_s, &status)) {
        case WAIT_TIMEOUT:
            snprintf(detail, detail_size, "délai dépassé (%d s), sous-processus arrêté", cfg->timeout_s);
            return RUN_TIMEOUT;
        case WAIT_ERROR:
            snprintf(detail, detail_size, "waitpid: %s", strerror(errno));
            return RUN_FAILED;
        default:
            return describe_exit(status, detail, detail_size);
    }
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

// Ce qu'il faut savoir d'une vidéo pendant son traitement.
typedef struct {
    const char *filename;
    char        name[NAME_MAX + 1];       // nom sans ".mp4"
    char        processing_file[PATH_MAX];
    char        output_subdir[PATH_MAX];
    char        index_file[PATH_MAX];
} Job;

// Étape 1 : amène la vidéo dans processing/ (déjà dedans : rien à faire).
static int stage_input(const ProcessorConfig *cfg, Job *job, const char *input_path) {
    if (join_path(job->processing_file, sizeof(job->processing_file), cfg->processing_dir, job->filename) != 0) {
        processor_log(cfg, 1, "Chemin trop long : %s/%s", cfg->processing_dir, job->filename);
        return -1;
    }
    if (strcmp(input_path, job->processing_file) != 0 && rename(input_path, job->processing_file) != 0) {
        processor_log(cfg, 1, "Impossible de déplacer le fichier vers processing : %s", strerror(errno));
        return -1;
    }
    return 0;
}

// Étape 2 : attend que le fichier ait fini d'être écrit. Met à jour result->bytes.
static int check_stability(const ProcessorConfig *cfg, const Job *job, ProcessResult *result) {
    if (!cfg->stability_check && result->bytes > 0) {
        processor_log(cfg, 0, "Contrôle de stabilité désactivé");
        return 0;
    }
    processor_log(cfg, 0, "Vérification de la stabilité du fichier...");
    if (wait_stable(cfg, job->processing_file) != 0) {
        processor_log(cfg, 1, "Le fichier n'est pas stable : %s", job->filename);
        return -1;
    }
    processor_log(cfg, 0, "Fichier stable, début du traitement");
    result->bytes = file_size(job->processing_file);
    return 0;
}

// Étape 3a : calcule et crée le dossier de sortie.
static int prepare_output(const ProcessorConfig *cfg, Job *job) {
    char index_name[NAME_MAX + 8];
    snprintf(index_name, sizeof(index_name), "%s.m3u8", job->name);
    if (join_path(job->output_subdir, sizeof(job->output_subdir), cfg->output_dir, job->name) != 0 ||
        join_path(job->index_file, sizeof(job->index_file), job->output_subdir, index_name) != 0) {
        processor_log(cfg, 1, "Chemin de sortie trop long pour %s", job->filename);
        return -1;
    }
    if (processor_mkdir_p(job->output_subdir) != 0) {
        processor_log(cfg, 1, "Impossible de créer %s : %s", job->output_subdir, strerror(errno));
        return -1;
    }
    return 0;
}

// Étape 3b : lance la segmentation. Retourne RUN_OK en cas de succès.
static RunStatus segment(const ProcessorConfig *cfg, const Job *job, const char *ext, char *detail, size_t size) {
    char duration[16], max_segments[16];
    snprintf(duration, sizeof(duration), "%d", cfg->segment_duration);
    snprintf(max_segments, sizeof(max_segments), "%d", cfg->max_segments);

    char *argv[] = { (char *)cfg->segmenter_path, (char *)job->processing_file, (char *)job->output_subdir,
                     (char *)job->index_file, "segment", (char *)ext, duration, max_segments, NULL };

    processor_log(cfg, 0, "Lancement de la segmentation...");
    processor_log(cfg, 0, "Commande: %s \"%s\" \"%s\" \"%s\" \"segment\" \"%s\" \"%s\" \"%s\"",
         cfg->segmenter_path, job->processing_file, job->output_subdir, job->index_file, ext, duration, max_segments);

    return run_segmenter(cfg, argv, detail, size);
}

// info.txt à côté des segments (facultatif : un échec est ignoré).
static void write_info_file(const ProcessorConfig *cfg, const Job *job) {
    char info_path[PATH_MAX];
    if (join_path(info_path, sizeof(info_path), job->output_subdir, "info.txt") != 0) return;
    FILE *info = fopen(info_path, "w");
    if (!info) return;

    char stamp[32];
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &tm);
    fprintf(info, "Fichier source: %s\nDate de traitement: %s\nDurée segments: %ds\nIndex: %s.m3u8\n",
            job->filename, stamp, cfg->segment_duration, job->name);
    fclose(info);
}

static void log_success(const ProcessorConfig *cfg, const Job *job, const char *ext, ProcessResult *result) {
    write_info_file(cfg, job);
    result->segments = count_segments(job->output_subdir, ext);
    processor_log(cfg, 0, "Fichiers générés dans: %s", job->output_subdir);
    processor_log(cfg, 0, "Nombre de segments: %d", result->segments);

    double mb = (double)result->bytes / 1048576.0;
    double sec = (result->segment_ms > 0 ? result->segment_ms : 1) / 1000.0;
    processor_log(cfg, 0, "Perf: %s | taille=%.0f Mo | stabilité=%d ms | segmentation=%d ms | débit=%.1f Mo/s | segments=%d",
         job->filename, mb, result->stability_ms, result->segment_ms, mb / sec, result->segments);
}

int processor_process(const ProcessorConfig *cfg, const char *input_path, ProcessResult *result) {
    ProcessResult local = {0};
    if (!result) result = &local;
    memset(result, 0, sizeof(*result));

    Job job;
    job.filename = base_name(input_path);
    strip_mp4(job.filename, job.name, sizeof(job.name));

    processor_log(cfg, 0, "=========================================");
    processor_log(cfg, 0, "Traitement: %s", job.filename);
    processor_log(cfg, 0, "=========================================");

    if (stage_input(cfg, &job, input_path) != 0) return -1;

    result->bytes = file_size(job.processing_file);
    long long t_start = now_ms();

    if (check_stability(cfg, &job, result) != 0 || prepare_output(cfg, &job) != 0) {
        move_to_dir(cfg, job.processing_file, cfg->error_dir);
        return -1;
    }
    long long t_stable = now_ms();
    result->stability_ms = (int)(t_stable - t_start);

    const char *ext = cfg->extension ? cfg->extension : ".ts";
    char detail[256] = "";
    RunStatus st = segment(cfg, &job, ext, detail, sizeof(detail));
    result->segment_ms = (int)(now_ms() - t_stable);

    if (st != RUN_OK) {
        processor_log(cfg, 1, "Échec de la segmentation: %s (%s)", job.filename, detail);
        move_to_dir(cfg, job.processing_file, cfg->error_dir);
        return -1;
    }

    processor_log(cfg, 0, "Segmentation réussie: %s", job.filename);
    move_to_dir(cfg, job.processing_file, cfg->done_dir);
    log_success(cfg, &job, ext, result);
    return 0;
}
