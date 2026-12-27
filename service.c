#define _GNU_SOURCE
#include "service.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <time.h>
#include <unistd.h>

#include "cleanup.h"
#include "job_queue.h"
#include "watcher.h"

#define DEFAULT_QUEUE_CAPACITY    64
#define DEFAULT_CLEANUP_INTERVAL  3600

typedef struct {
    const ServiceConfig *cfg;
    JobQueue            *queue;
    Watcher             *watcher;       // NULL en mode ONCE

    pthread_mutex_t      lock;          // protège stopped, inflight
    pthread_cond_t       cv;            // réveille le thread de nettoyage
    int                  stopped;       // arrêt demandé
    atomic_int           stopping;      // lu par les workers : ne plus démarrer de vidéo

    char               **inflight;      // chemins en cours de traitement (un par worker)
    int                  inflight_cap;

    atomic_int           processed;
    atomic_int           failed;

    pthread_t            signal_thread;
} Ctx;

// Pour service_request_stop()
static _Atomic(Ctx *) g_ctx = NULL;

// ---------------------------------------------------------------------------
// Arrêt
// ---------------------------------------------------------------------------

// Demande l'arrêt (peut être appelée plusieurs fois, depuis n'importe quel thread).
static void stop_all(Ctx *c) {
    pthread_mutex_lock(&c->lock);
    int first = !c->stopped;
    c->stopped = 1;
    pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->lock);
    if (!first) return;

    atomic_store(&c->stopping, 1);
    job_queue_close(c->queue);                   // libère un watcher bloqué sur une file pleine
    if (c->watcher) watcher_stop(c->watcher);
}

// Thread qui attend les signaux. Les signaux sont bloqués dans tous les autres threads, donc
// ici (contexte normal, pas de gestionnaire de signal) on peut utiliser mutex et file.
static void *signal_main(void *arg) {
    Ctx *c = arg;
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGTERM);
    sigaddset(&set, SIGINT);
    sigaddset(&set, SIGUSR1);          // réveil interne : fin normale ou service_request_stop()

    int sig = 0;
    if (sigwait(&set, &sig) != 0) return NULL;

    if (sig == SIGTERM || sig == SIGINT) {
        processor_log(&c->cfg->proc, 0, "Signal %d reçu : arrêt en cours (les traitements en cours se terminent)...", sig);
    }
    stop_all(c);
    return NULL;
}

void service_request_stop(void) {
    Ctx *c = atomic_load(&g_ctx);
    if (c) pthread_kill(c->signal_thread, SIGUSR1);
}

// ---------------------------------------------------------------------------
// Vidéos en cours (évite de traiter deux fois le même chemin)
// ---------------------------------------------------------------------------

static int inflight_add(Ctx *c, const char *path) {
    int ok = 0;
    pthread_mutex_lock(&c->lock);
    int free_slot = -1;
    for (int i = 0; i < c->inflight_cap; i++) {
        if (c->inflight[i]) {
            if (strcmp(c->inflight[i], path) == 0) { free_slot = -2; break; }
        } else if (free_slot == -1) {
            free_slot = i;
        }
    }
    if (free_slot >= 0) {
        c->inflight[free_slot] = strdup(path);
        ok = c->inflight[free_slot] != NULL;
    }
    pthread_mutex_unlock(&c->lock);
    return ok;
}

static void inflight_remove(Ctx *c, const char *path) {
    pthread_mutex_lock(&c->lock);
    for (int i = 0; i < c->inflight_cap; i++) {
        if (c->inflight[i] && strcmp(c->inflight[i], path) == 0) {
            free(c->inflight[i]);
            c->inflight[i] = NULL;
            break;
        }
    }
    pthread_mutex_unlock(&c->lock);
}

// ---------------------------------------------------------------------------
// Workers
// ---------------------------------------------------------------------------

static void *worker_main(void *arg) {
    Ctx *c = arg;
    char *path;

    while ((path = job_queue_pop(c->queue)) != NULL) {
        // Arrêt demandé : on ne démarre plus rien, le fichier reste en place pour le prochain démarrage
        if (atomic_load(&c->stopping)) { free(path); continue; }

        // Déjà en cours, ou déjà traité entre-temps (doublon d'un parcours de sécurité)
        if (!inflight_add(c, path)) { free(path); continue; }
        if (access(path, F_OK) != 0) { inflight_remove(c, path); free(path); continue; }

        int rc = processor_process(&c->cfg->proc, path, NULL);
        inflight_remove(c, path);

        if (rc == 0) atomic_fetch_add(&c->processed, 1);
        else         atomic_fetch_add(&c->failed, 1);
        free(path);
    }
    return NULL;
}

// ---------------------------------------------------------------------------
// Nettoyage périodique
// ---------------------------------------------------------------------------

static void *cleanup_main(void *arg) {
    Ctx *c = arg;
    const ServiceConfig *cfg = c->cfg;
    int interval = cfg->cleanup_interval_s > 0 ? cfg->cleanup_interval_s : DEFAULT_CLEANUP_INTERVAL;

    CleanupConfig cc = {
        .done_dir = cfg->proc.done_dir,
        .error_dir = cfg->proc.error_dir,
        .output_dir = cfg->proc.output_dir,
        .retention_days = cfg->retention_days,
    };

    for (;;) {
        processor_log(&cfg->proc, 0, "Nettoyage des fichiers de plus de %d jours...", cc.retention_days);
        CleanupStats st;
        if (cleanup_run(&cc, time(NULL), &st) == 0) {
            processor_log(&cfg->proc, 0, "Nettoyage terminé: %d vidéo(s), %d dossier(s) de segments supprimé(s)%s",
                          st.files_removed, st.dirs_removed, st.errors ? " (avec des erreurs)" : "");
        } else {
            processor_log(&cfg->proc, 1, "Nettoyage impossible : configuration invalide");
        }

        struct timespec deadline;
        clock_gettime(CLOCK_MONOTONIC, &deadline);
        deadline.tv_sec += interval;

        pthread_mutex_lock(&c->lock);
        while (!c->stopped) {
            if (pthread_cond_timedwait(&c->cv, &c->lock, &deadline) == ETIMEDOUT) break;
        }
        int stop = c->stopped;
        pthread_mutex_unlock(&c->lock);
        if (stop) return NULL;
    }
}

// ---------------------------------------------------------------------------
// Verrou
// ---------------------------------------------------------------------------

// Retourne le descripteur du verrou, -2 si un autre service le tient, -1 en cas d'erreur.
static int acquire_lock(const char *path) {
    int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) return -1;
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        int busy = (errno == EWOULDBLOCK);
        close(fd);
        return busy ? -2 : -1;
    }
    if (ftruncate(fd, 0) == 0) dprintf(fd, "%d\n", (int)getpid());
    return fd;
}

static int make_parent_dir(const char *path) {
    char dir[PATH_MAX];
    size_t n = strlen(path);
    if (n == 0 || n >= sizeof(dir)) return -1;
    memcpy(dir, path, n + 1);
    char *slash = strrchr(dir, '/');
    if (!slash) return 0;               // fichier du dossier courant
    if (slash == dir) return 0;         // "/fichier"
    *slash = '\0';
    return processor_mkdir_p(dir);
}

// ---------------------------------------------------------------------------
// Service
// ---------------------------------------------------------------------------

static int valid_config(const ServiceConfig *cfg) {
    const ProcessorConfig *p = &cfg->proc;
    return p->output_dir && p->processing_dir && p->done_dir && p->error_dir &&
           p->segmenter_path && cfg->watch_dir && cfg->lock_path && cfg->max_parallel >= 1;
}

// Met dans la file les vidéos d'un dossier. Retourne le nombre ajouté.
static int enqueue_dir(const char *dir, JobQueue *q) {
    Watcher *w = watcher_create(dir, q, 0);
    if (!w) return 0;
    int n = watcher_scan(w);
    watcher_destroy(w);
    return n > 0 ? n : 0;
}

ServiceResult service_run(const ServiceConfig *cfg, ServiceMode mode, ServiceStats *stats_out) {
    ServiceStats local;
    if (!stats_out) stats_out = &local;
    memset(stats_out, 0, sizeof(*stats_out));

    if (!cfg || !valid_config(cfg)) return SERVICE_ERROR;
    const ProcessorConfig *pc = &cfg->proc;

    // --- dossiers et verrou
    if (processor_prepare(pc) != 0 || processor_mkdir_p(cfg->watch_dir) != 0 ||
        make_parent_dir(cfg->lock_path) != 0) {
        processor_log(pc, 1, "Impossible de créer les dossiers de travail");
        return SERVICE_ERROR;
    }

    int lock_fd = acquire_lock(cfg->lock_path);
    if (lock_fd == -2) {
        processor_log(pc, 1, "Une autre instance est déjà en cours (verrou %s)", cfg->lock_path);
        return SERVICE_LOCKED;
    }
    if (lock_fd < 0) {
        processor_log(pc, 1, "Impossible de prendre le verrou %s : %s", cfg->lock_path, strerror(errno));
        return SERVICE_ERROR;
    }

    // --- les signaux sont bloqués dans ce thread et ceux qu'il crée ; un thread dédié les attend
    sigset_t block, old_mask;
    sigemptyset(&block);
    sigaddset(&block, SIGTERM);
    sigaddset(&block, SIGINT);
    sigaddset(&block, SIGUSR1);
    pthread_sigmask(SIG_BLOCK, &block, &old_mask);

    ServiceResult result = SERVICE_ERROR;
    Ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.cfg = cfg;
    atomic_init(&ctx.stopping, 0);
    atomic_init(&ctx.processed, 0);
    atomic_init(&ctx.failed, 0);

    pthread_t *workers = NULL;
    int n_workers = 0;
    int cleanup_started = 0, signal_started = 0;
    pthread_t cleanup_thread;

    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_mutex_init(&ctx.lock, NULL);
    pthread_cond_init(&ctx.cv, &ca);
    pthread_condattr_destroy(&ca);

    ctx.queue = job_queue_create(cfg->queue_capacity > 0 ? (size_t)cfg->queue_capacity : DEFAULT_QUEUE_CAPACITY);
    ctx.inflight_cap = cfg->max_parallel;
    ctx.inflight = calloc((size_t)ctx.inflight_cap, sizeof(*ctx.inflight));
    workers = calloc((size_t)cfg->max_parallel, sizeof(*workers));
    if (!ctx.queue || !ctx.inflight || !workers) {
        processor_log(pc, 1, "Mémoire insuffisante");
        goto teardown;
    }

    if (mode == SERVICE_WATCH) {
        ctx.watcher = watcher_create(cfg->watch_dir, ctx.queue, cfg->rescan_ms);
        if (!ctx.watcher) {
            processor_log(pc, 1, "Impossible de surveiller %s (inotify)", cfg->watch_dir);
            goto teardown;
        }
    }

    if (pthread_create(&ctx.signal_thread, NULL, signal_main, &ctx) != 0) {
        processor_log(pc, 1, "Impossible de démarrer le thread des signaux");
        goto teardown;
    }
    signal_started = 1;
    atomic_store(&g_ctx, &ctx);

    processor_log(pc, 0, "Service démarré (%s) : %d worker(s), dossier %s",
                  mode == SERVICE_WATCH ? "surveillance" : "une seule passe", cfg->max_parallel, cfg->watch_dir);

    for (int i = 0; i < cfg->max_parallel; i++) {
        if (pthread_create(&workers[n_workers], NULL, worker_main, &ctx) == 0) n_workers++;
    }
    if (n_workers == 0) {
        processor_log(pc, 1, "Impossible de démarrer les workers");
        stop_all(&ctx);
        goto teardown;
    }

    if (mode == SERVICE_WATCH && cfg->retention_days > 0) {
        cleanup_started = pthread_create(&cleanup_thread, NULL, cleanup_main, &ctx) == 0;
    }

    // --- reprise : vidéos restées dans processing/, puis dossier surveillé
    int recovered = enqueue_dir(pc->processing_dir, ctx.queue);
    if (recovered > 0) processor_log(pc, 0, "Reprise de %d vidéo(s) restée(s) dans processing/", recovered);

    result = SERVICE_OK;
    if (mode == SERVICE_WATCH) {
        watcher_scan(ctx.watcher);
        if (watcher_run(ctx.watcher) < 0) {
            processor_log(pc, 1, "La surveillance du dossier s'est arrêtée sur une erreur");
            result = SERVICE_ERROR;
        }
        stop_all(&ctx);
    } else {
        enqueue_dir(cfg->watch_dir, ctx.queue);
        job_queue_close(ctx.queue);              // les workers vident la file, puis s'arrêtent
    }

teardown:
    if (ctx.queue) job_queue_close(ctx.queue);   // dans tous les cas, plus rien ne sera ajouté
    atomic_store(&g_ctx, NULL);

    for (int i = 0; i < n_workers; i++) pthread_join(workers[i], NULL);

    pthread_mutex_lock(&ctx.lock);
    ctx.stopped = 1;
    pthread_cond_broadcast(&ctx.cv);
    pthread_mutex_unlock(&ctx.lock);
    if (cleanup_started) pthread_join(cleanup_thread, NULL);

    if (signal_started) {
        pthread_kill(ctx.signal_thread, SIGUSR1);   // le réveille s'il attend encore
        pthread_join(ctx.signal_thread, NULL);
    }

    stats_out->processed = atomic_load(&ctx.processed);
    stats_out->failed = atomic_load(&ctx.failed);
    if (signal_started) {
        processor_log(pc, 0, "Service arrêté (traitées: %d, échecs: %d)", stats_out->processed, stats_out->failed);
    }
    if (result == SERVICE_OK && mode == SERVICE_ONCE && stats_out->failed > 0) result = SERVICE_SOME_FAILED;

    watcher_destroy(ctx.watcher);
    job_queue_destroy(ctx.queue);
    if (ctx.inflight) {
        for (int i = 0; i < ctx.inflight_cap; i++) free(ctx.inflight[i]);
        free(ctx.inflight);
    }
    free(workers);
    pthread_cond_destroy(&ctx.cv);
    pthread_mutex_destroy(&ctx.lock);

    pthread_sigmask(SIG_SETMASK, &old_mask, NULL);
    close(lock_fd);
    return result;
}
