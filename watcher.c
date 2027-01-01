#define _GNU_SOURCE
#include "watcher.h"

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

struct Watcher {
    char     *dir;
    JobQueue *queue;
    int       rescan_ms;
    int       inotify_fd;
    int       stop_fd;      // eventfd : écrire dedans réveille poll()
};

// Vrai pour "video.mp4" / "VIDEO.MP4", faux pour ".tmp-1.part", ".cache.mp4" ou "notes.txt".
static int is_candidate(const char *name) {
    size_t len = strlen(name);
    if (len < 5 || name[0] == '.') return 0;
    return strcasecmp(name + len - 4, ".mp4") == 0;
}

// Envoie "dir/name" dans la file. Retourne 1 si ajouté, 0 sinon, -1 si la file est fermée.
static int enqueue(Watcher *w, const char *name) {
    char path[PATH_MAX];
    int n = snprintf(path, sizeof(path), "%s/%s", w->dir, name);
    if (n < 0 || (size_t)n >= sizeof(path)) return 0;

    JobQueuePush rc = job_queue_push(w->queue, path);
    if (rc == JQ_PUSHED) return 1;
    if (rc == JQ_CLOSED) return -1;
    return 0;
}

static int is_directory(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

// Pas de "dir//x" quand on recolle un nom de fichier.
static void trim_trailing_slashes(char *path) {
    size_t len = strlen(path);
    while (len > 1 && path[len - 1] == '/') path[--len] = '\0';
}

// Ouvre inotify (surveillance du dossier) et l'eventfd qui sert à arrêter watcher_run().
static int open_descriptors(Watcher *w) {
    w->inotify_fd = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
    if (w->inotify_fd < 0) return -1;
    if (inotify_add_watch(w->inotify_fd, w->dir, IN_CLOSE_WRITE | IN_MOVED_TO) < 0) return -1;

    w->stop_fd = eventfd(0, EFD_CLOEXEC);
    return w->stop_fd < 0 ? -1 : 0;
}

Watcher *watcher_create(const char *dir, JobQueue *queue, int rescan_ms) {
    if (!dir || !queue || !is_directory(dir)) return NULL;

    Watcher *w = calloc(1, sizeof(*w));
    if (!w) return NULL;
    w->inotify_fd = -1;
    w->stop_fd = -1;
    w->queue = queue;
    w->rescan_ms = rescan_ms;

    w->dir = strdup(dir);
    if (!w->dir) {
        watcher_destroy(w);
        return NULL;
    }
    trim_trailing_slashes(w->dir);

    if (open_descriptors(w) != 0) {
        watcher_destroy(w);
        return NULL;
    }
    return w;
}

void watcher_destroy(Watcher *w) {
    if (!w) return;
    if (w->inotify_fd >= 0) close(w->inotify_fd);
    if (w->stop_fd >= 0) close(w->stop_fd);
    free(w->dir);
    free(w);
}

int watcher_scan(Watcher *w) {
    DIR *d = opendir(w->dir);
    if (!d) return -1;

    int added = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (!is_candidate(e->d_name)) continue;

        char path[PATH_MAX];
        struct stat st;
        snprintf(path, sizeof(path), "%s/%s", w->dir, e->d_name);
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) continue;

        int rc = enqueue(w, e->d_name);
        if (rc < 0) break;
        added += rc;
    }
    closedir(d);
    return added;
}

void watcher_stop(Watcher *w) {
    uint64_t one = 1;
    ssize_t r = write(w->stop_fd, &one, sizeof(one));   // async-signal-safe
    (void)r;
}

// Un événement sur un fichier (pas un dossier) dont le nom est une vidéo à traiter.
static int is_candidate_event(const struct inotify_event *ev) {
    return !(ev->mask & IN_ISDIR) && ev->len > 0 && is_candidate(ev->name);
}

// Lit les événements disponibles. Retourne 0, ou -1 si la file est fermée.
static int drain_events(Watcher *w) {
    char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));

    for (;;) {
        ssize_t n = read(w->inotify_fd, buf, sizeof(buf));
        if (n <= 0) return 0;   // EAGAIN : plus rien à lire (descripteur non bloquant)

        for (char *p = buf; p < buf + n; ) {
            const struct inotify_event *ev = (const struct inotify_event *)p;
            p += sizeof(*ev) + ev->len;

            if (is_candidate_event(ev) && enqueue(w, ev->name) < 0) return -1;
        }
    }
}

// Résultat d'une attente : continuer, s'arrêter proprement (0) ou sur erreur (-1).
enum { RUN_ON = 1 };

static int wait_and_handle(Watcher *w, struct pollfd fds[2]) {
    int timeout = w->rescan_ms > 0 ? w->rescan_ms : -1;
    int rc = poll(fds, 2, timeout);

    if (rc < 0) return errno == EINTR ? RUN_ON : -1;
    if (fds[1].revents & POLLIN) return 0;
    if (rc == 0) return watcher_scan(w) < 0 ? -1 : RUN_ON;   // délai écoulé : parcours de sécurité
    if ((fds[0].revents & POLLIN) && drain_events(w) < 0) return 0;   // file fermée : arrêt propre
    return RUN_ON;
}

int watcher_run(Watcher *w) {
    struct pollfd fds[2] = {
        { .fd = w->inotify_fd, .events = POLLIN },
        { .fd = w->stop_fd,    .events = POLLIN },
    };

    int state;
    while ((state = wait_and_handle(w, fds)) == RUN_ON) { }
    return state;
}
