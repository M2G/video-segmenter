// service_main.c : programme video_service (remplace video_processor.sh)
//
// Usage :
//   video_service watch        surveillance continue (jusqu'à SIGTERM / SIGINT)
//   video_service once         traite les vidéos présentes, puis s'arrête
//   video_service cleanup [N]  supprime originaux et segments de plus de N jours
//
// Tous les réglages passent par des variables d'environnement (mêmes noms que le script).

#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "cleanup.h"
#include "service.h"

static void usage(const char *prog) {
    printf(
        "Usage: %s <commande>\n"
        "\n"
        "COMMANDES:\n"
        "  watch         Surveillance continue (jusqu'à SIGTERM / SIGINT)\n"
        "  once          Traite les MP4 présents dans le dossier, puis s'arrête\n"
        "  cleanup [N]   Supprime originaux et segments de plus de N jours (défaut: RETENTION_DAYS)\n"
        "  -h, --help    Affiche cette aide\n"
        "\n"
        "VARIABLES D'ENVIRONNEMENT:\n"
        "  WATCH_DIR, OUTPUT_DIR, PROCESSING_DIR, DONE_DIR, ERROR_DIR\n"
        "  LOG_FILE, LOCK_FILE, SEGMENTER\n"
        "  SEGMENT_DURATION (10), MAX_SEGMENTS (0), EXTENSION (.ts)\n"
        "  MAX_PARALLEL (2)        : segmentations simultanées\n"
        "  STABILITY_CHECK (1)     : 0 = pas de contrôle de taille (dépôt par renommage atomique)\n"
        "  SEGMENT_TIMEOUT (1800)  : durée maximale d'une segmentation en secondes, 0 = illimitée\n"
        "  POLL_INTERVAL (30)      : parcours de sécurité du dossier, en secondes\n"
        "  RETENTION_DAYS (7), CLEANUP_INTERVAL (3600)\n",
        prog);
}

// Entier de l'environnement ; valeur absente ou invalide : défaut.
static int env_int(const char *name, int def, int min) {
    const char *v = getenv(name);
    if (!v || !*v) return def;
    char *end;
    errno = 0;
    long n = strtol(v, &end, 10);
    if (errno != 0 || *end != '\0' || n < min || n > INT_MAX) {
        fprintf(stderr, "Valeur invalide pour %s : '%s' (défaut %d)\n", name, v, def);
        return def;
    }
    return (int)n;
}

// Chaîne de l'environnement, ou défaut. Les chemins par défaut sont construits à partir du
// dossier du programme, comme le faisait le script (SCRIPT_DIR).
static const char *env_str(const char *name, const char *def) {
    const char *v = getenv(name);
    return (v && *v) ? v : def;
}

static int exe_dir(char *out, size_t size) {
    char path[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", path, sizeof(path) - 1);
    if (n <= 0) return -1;
    path[n] = '\0';
    char *slash = strrchr(path, '/');
    if (!slash) return -1;
    *slash = '\0';
    snprintf(out, size, "%s", path[0] ? path : "/");
    return 0;
}

static void default_path(char *out, size_t size, const char *base, const char *suffix) {
    snprintf(out, size, "%s/%s", base, suffix);
}

// Chemins résolus : variable d'environnement si définie, sinon valeur par défaut construite
// à partir du dossier du programme. Ne pas copier : les pointeurs visent les tampons de la structure.
typedef struct {
    char d_watch[PATH_MAX], d_output[PATH_MAX], d_log[PATH_MAX], d_lock[PATH_MAX], d_seg[PATH_MAX];
    char d_proc[PATH_MAX], d_done[PATH_MAX], d_err[PATH_MAX];
    const char *watch, *output, *log, *lock, *segmenter, *processing, *done, *error;
} Paths;

static void resolve_paths(Paths *p) {
    char base[PATH_MAX];
    if (exe_dir(base, sizeof(base)) != 0) snprintf(base, sizeof(base), ".");

    default_path(p->d_watch, sizeof(p->d_watch), base, "tmp/videos");
    default_path(p->d_output, sizeof(p->d_output), base, "var/www/html/streams");
    default_path(p->d_log, sizeof(p->d_log), base, "var/log/video_processor.log");
    default_path(p->d_lock, sizeof(p->d_lock), base, "var/run/video_processor.lock");
    default_path(p->d_seg, sizeof(p->d_seg), base, "usr/local/bin/video_segmenter");

    p->watch = env_str("WATCH_DIR", p->d_watch);
    p->output = env_str("OUTPUT_DIR", p->d_output);
    p->log = env_str("LOG_FILE", p->d_log);
    p->lock = env_str("LOCK_FILE", p->d_lock);
    p->segmenter = env_str("SEGMENTER", p->d_seg);

    // processing/, done/ et error/ vivent par défaut dans le dossier surveillé
    default_path(p->d_proc, sizeof(p->d_proc), p->watch, "processing");
    default_path(p->d_done, sizeof(p->d_done), p->watch, "done");
    default_path(p->d_err, sizeof(p->d_err), p->watch, "error");
    p->processing = env_str("PROCESSING_DIR", p->d_proc);
    p->done = env_str("DONE_DIR", p->d_done);
    p->error = env_str("ERROR_DIR", p->d_err);
}

// Commande "cleanup" : un seul nettoyage, sans service.
static int run_cleanup(int argc, char **argv, const Paths *p) {
    int days = argc > 2 ? atoi(argv[2]) : env_int("RETENTION_DAYS", 7, 1);
    CleanupConfig cc = {
        .done_dir = p->done, .error_dir = p->error,
        .output_dir = p->output, .retention_days = days,
    };
    CleanupStats st;
    if (cleanup_run(&cc, time(NULL), &st) != 0) {
        fprintf(stderr, "Nettoyage impossible : durée de conservation ou dossiers invalides\n");
        return 1;
    }
    printf("Nettoyage terminé: %d vidéo(s), %d dossier(s) de segments supprimé(s), %d erreur(s)\n",
           st.files_removed, st.dirs_removed, st.errors);
    return st.errors ? 1 : 0;
}

// Ouvre le journal en ajout, en créant son dossier.
static FILE *open_log(const char *log_path) {
    char log_dir[PATH_MAX];
    snprintf(log_dir, sizeof(log_dir), "%s", log_path);
    char *slash = strrchr(log_dir, '/');
    if (slash && slash != log_dir) { *slash = '\0'; processor_mkdir_p(log_dir); }

    FILE *log = fopen(log_path, "a");
    if (!log) fprintf(stderr, "Impossible d'ouvrir le journal %s : %s\n", log_path, strerror(errno));
    return log;
}

static void build_config(ServiceConfig *cfg, const Paths *p, FILE *log) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->proc.output_dir = p->output;
    cfg->proc.processing_dir = p->processing;
    cfg->proc.done_dir = p->done;
    cfg->proc.error_dir = p->error;
    cfg->proc.segmenter_path = p->segmenter;
    cfg->proc.segment_duration = env_int("SEGMENT_DURATION", 10, 1);
    cfg->proc.max_segments = env_int("MAX_SEGMENTS", 0, 0);
    cfg->proc.extension = env_str("EXTENSION", ".ts");
    cfg->proc.stability_check = env_int("STABILITY_CHECK", 1, 0) != 0;
    cfg->proc.timeout_s = env_int("SEGMENT_TIMEOUT", 1800, 0);
    cfg->proc.log_file = log;
    cfg->proc.echo = stdout;

    cfg->watch_dir = p->watch;
    cfg->lock_path = p->lock;
    cfg->max_parallel = env_int("MAX_PARALLEL", 2, 1);
    cfg->rescan_ms = env_int("POLL_INTERVAL", 30, 0) * 1000;
    cfg->retention_days = env_int("RETENTION_DAYS", 7, 0);
    cfg->cleanup_interval_s = env_int("CLEANUP_INTERVAL", 3600, 1);
}

static int exit_code(ServiceResult rc) {
    switch (rc) {
        case SERVICE_OK:          return 0;
        case SERVICE_SOME_FAILED: return 1;
        case SERVICE_LOCKED:      return 3;
        default:                  return 2;
    }
}

static int is_command(const char *cmd) {
    return strcmp(cmd, "watch") == 0 || strcmp(cmd, "once") == 0 || strcmp(cmd, "cleanup") == 0;
}

// Lance le service et retourne le code de sortie du programme.
static int run_service(const char *cmd, const Paths *paths) {
    FILE *log = open_log(paths->log);
    if (!log) return 1;

    ServiceConfig cfg;
    build_config(&cfg, paths, log);

    if (access(cfg.proc.segmenter_path, X_OK) != 0) {
        fprintf(stderr, "Le binaire %s n'existe pas ou n'est pas exécutable\n", cfg.proc.segmenter_path);
        fclose(log);
        return 1;
    }

    int is_once = strcmp(cmd, "once") == 0;
    ServiceStats stats;
    ServiceResult rc = service_run(&cfg, is_once ? SERVICE_ONCE : SERVICE_WATCH, &stats);

    if (is_once && rc != SERVICE_LOCKED && rc != SERVICE_ERROR) {
        printf("Résumé: %d vidéo(s) traitée(s) | Succès: %d | Échecs: %d\n",
               stats.processed + stats.failed, stats.processed, stats.failed);
    }
    fclose(log);
    return exit_code(rc);
}

int main(int argc, char **argv) {
    const char *cmd = argc > 1 ? argv[1] : "";

    if (strcmp(cmd, "-h") == 0 || strcmp(cmd, "--help") == 0) {
        usage(argv[0]);
        return 0;
    }
    if (!is_command(cmd)) {
        usage(argv[0]);
        return 2;
    }

    Paths paths;
    resolve_paths(&paths);
    if (strcmp(cmd, "cleanup") == 0) return run_cleanup(argc, argv, &paths);
    return run_service(cmd, &paths);
}
