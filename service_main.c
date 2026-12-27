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

int main(int argc, char **argv) {
    const char *cmd = argc > 1 ? argv[1] : "";

    if (strcmp(cmd, "-h") == 0 || strcmp(cmd, "--help") == 0) {
        usage(argv[0]);
        return 0;
    }
    if (strcmp(cmd, "watch") != 0 && strcmp(cmd, "once") != 0 && strcmp(cmd, "cleanup") != 0) {
        usage(argv[0]);
        return 2;
    }

    char base[PATH_MAX];
    if (exe_dir(base, sizeof(base)) != 0) snprintf(base, sizeof(base), ".");

    char d_watch[PATH_MAX], d_output[PATH_MAX], d_log[PATH_MAX], d_lock[PATH_MAX], d_seg[PATH_MAX];
    default_path(d_watch, sizeof(d_watch), base, "tmp/videos");
    default_path(d_output, sizeof(d_output), base, "var/www/html/streams");
    default_path(d_log, sizeof(d_log), base, "var/log/video_processor.log");
    default_path(d_lock, sizeof(d_lock), base, "var/run/video_processor.lock");
    default_path(d_seg, sizeof(d_seg), base, "usr/local/bin/video_segmenter");

    const char *watch_dir = env_str("WATCH_DIR", d_watch);
    const char *output_dir = env_str("OUTPUT_DIR", d_output);
    char d_proc[PATH_MAX], d_done[PATH_MAX], d_err[PATH_MAX];
    default_path(d_proc, sizeof(d_proc), watch_dir, "processing");
    default_path(d_done, sizeof(d_done), watch_dir, "done");
    default_path(d_err, sizeof(d_err), watch_dir, "error");
    const char *log_path = env_str("LOG_FILE", d_log);

    // --- cleanup : pas besoin du reste
    if (strcmp(cmd, "cleanup") == 0) {
        int days = argc > 2 ? atoi(argv[2]) : env_int("RETENTION_DAYS", 7, 1);
        CleanupConfig cc = {
            .done_dir = env_str("DONE_DIR", d_done), .error_dir = env_str("ERROR_DIR", d_err),
            .output_dir = output_dir, .retention_days = days,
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

    // --- journal : en ajout, créé avec son dossier
    char log_dir[PATH_MAX];
    snprintf(log_dir, sizeof(log_dir), "%s", log_path);
    char *slash = strrchr(log_dir, '/');
    if (slash && slash != log_dir) { *slash = '\0'; processor_mkdir_p(log_dir); }
    FILE *log = fopen(log_path, "a");
    if (!log) {
        fprintf(stderr, "Impossible d'ouvrir le journal %s : %s\n", log_path, strerror(errno));
        return 1;
    }

    ServiceConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.proc.output_dir = output_dir;
    cfg.proc.processing_dir = env_str("PROCESSING_DIR", d_proc);
    cfg.proc.done_dir = env_str("DONE_DIR", d_done);
    cfg.proc.error_dir = env_str("ERROR_DIR", d_err);
    cfg.proc.segmenter_path = env_str("SEGMENTER", d_seg);
    cfg.proc.segment_duration = env_int("SEGMENT_DURATION", 10, 1);
    cfg.proc.max_segments = env_int("MAX_SEGMENTS", 0, 0);
    cfg.proc.extension = env_str("EXTENSION", ".ts");
    cfg.proc.stability_check = env_int("STABILITY_CHECK", 1, 0) != 0;
    cfg.proc.timeout_s = env_int("SEGMENT_TIMEOUT", 1800, 0);
    cfg.proc.log_file = log;
    cfg.proc.echo = stdout;

    cfg.watch_dir = watch_dir;
    cfg.lock_path = env_str("LOCK_FILE", d_lock);
    cfg.max_parallel = env_int("MAX_PARALLEL", 2, 1);
    cfg.rescan_ms = env_int("POLL_INTERVAL", 30, 0) * 1000;
    cfg.retention_days = env_int("RETENTION_DAYS", 7, 0);
    cfg.cleanup_interval_s = env_int("CLEANUP_INTERVAL", 3600, 1);

    if (access(cfg.proc.segmenter_path, X_OK) != 0) {
        fprintf(stderr, "Le binaire %s n'existe pas ou n'est pas exécutable\n", cfg.proc.segmenter_path);
        fclose(log);
        return 1;
    }

    ServiceStats stats;
    ServiceResult rc = service_run(&cfg, strcmp(cmd, "watch") == 0 ? SERVICE_WATCH : SERVICE_ONCE, &stats);

    if (strcmp(cmd, "once") == 0 && rc != SERVICE_LOCKED && rc != SERVICE_ERROR) {
        char line[200];
        snprintf(line, sizeof(line), "Résumé: %d vidéo(s) traitée(s) | Succès: %d | Échecs: %d\n",
                 stats.processed + stats.failed, stats.processed, stats.failed);
        fputs(line, stdout);
    }
    fclose(log);
    return rc == SERVICE_OK ? 0 : (rc == SERVICE_SOME_FAILED ? 1 : (rc == SERVICE_LOCKED ? 3 : 2));
}
