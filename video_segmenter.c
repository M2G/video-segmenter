#include <stdlib.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>
#include <pthread.h>
#include <limits.h>
#include <stdarg.h>

#include "libavformat/avformat.h"
#include "libavcodec/avcodec.h"
#include "libavutil/mathematics.h"

#include "video_segmenter.h"
#include "pkt_queue.h"

#define INITIAL_SEGMENTS    256
// Taille du tampon de lecture du fichier d'entrée. Le défaut de FFmpeg (32 Ko) est trop petit
// pour un MP4 dont l'audio et la vidéo sont éloignés : chaque saut vide le tampon et le
// fichier est relu plusieurs fois. Avec 8 Mo, les sauts restent dans le tampon (sans appel système).
#define INPUT_BUFFER_SIZE   (8 * 1024 * 1024)
#define ERRBUF_SIZE         128
// Marge de tolérance (secondes) avant la durée cible d'un segment.
// Sans cette marge, une keyframe arrivant juste après la durée exacte
// (ex: 10.01s au lieu de 10.0s) ferait attendre la keyframe suivante,
// produisant des segments trop longs (une sorte de curseur d'ajustement du temps).
#define SEGMENT_DURATION_MARGIN 0.25

// Affiche une erreur sur stderr et retourne SEG_ERR.
#define FAIL(...) seg_fail(__VA_ARGS__)
static SegResult seg_fail(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static SegResult seg_fail(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fputs("Erreur: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    return SEG_ERR;
}

// Temps (en secondes) d'un paquet : pts si présent, sinon dts, sinon 'fallback'.
// Certains flux n'ont pas de pts (AV_NOPTS_VALUE) : le multiplier tel quel donne une valeur absurde.
static double packet_time(const AVPacket *pkt, double time_base, double fallback) {
    int64_t ts = (pkt->pts != AV_NOPTS_VALUE) ? pkt->pts : pkt->dts;
    return ts == AV_NOPTS_VALUE ? fallback : (double)ts * time_base;
}

// Garantit que le tableau 'arr' peut contenir au moins 'needed' éléments.
// La capacité double à chaque fois (coût amorti constant).
static SegResult ensure_capacity(double **arr, size_t *capacity, size_t needed) {
    if (needed <= *capacity) return SEG_OK;

    size_t new_cap = *capacity ? *capacity : INITIAL_SEGMENTS;
    while (new_cap < needed) {
        if (new_cap > SIZE_MAX / 2 / sizeof(double)) {
            fprintf(stderr, "Erreur: Trop de segments\n");
            return SEG_ERR;
        }
        new_cap *= 2;
    }

    double *tmp = realloc(*arr, new_cap * sizeof(double));
    if (!tmp) {
        fprintf(stderr, "Erreur: Mémoire insuffisante pour %zu segments\n", new_cap);
        return SEG_ERR;
    }
    *arr = tmp;
    *capacity = new_cap;
    return SEG_OK;
}

// Le MPEG-TS/HLS en copie directe (sans ré-encodage) n'accepte que certains codecs.
// Retourne 1 si le flux peut être copié tel quel.
static int is_hls_video_codec(enum AVCodecID id) {
    return id == AV_CODEC_ID_H264 || id == AV_CODEC_ID_HEVC;
}

static int is_hls_audio_codec(enum AVCodecID id) {
    return id == AV_CODEC_ID_AAC  || id == AV_CODEC_ID_MP3 ||
           id == AV_CODEC_ID_MP2  || id == AV_CODEC_ID_AC3 ||
           id == AV_CODEC_ID_EAC3;
}

// Lecture du fichier d'entrée avec un gros tampon (voir INPUT_BUFFER_SIZE).
typedef struct {
    int     fd;
    int64_t pos;
    int64_t size;
} InputIO;

static int input_read(void *opaque, uint8_t *buf, int buf_size) {
    InputIO *io = opaque;
    ssize_t n;
    do {
        n = pread(io->fd, buf, (size_t)buf_size, (off_t)io->pos);
    } while (n < 0 && errno == EINTR);

    if (n < 0) return AVERROR(errno);
    if (n == 0) return AVERROR_EOF;
    io->pos += n;
    return (int)n;
}

static int64_t input_seek(void *opaque, int64_t offset, int whence) {
    InputIO *io = opaque;
    if (whence & AVSEEK_SIZE) return io->size;
    whence &= ~AVSEEK_FORCE;

    int64_t new_pos;
    switch (whence) {
        case SEEK_SET: new_pos = offset; break;
        case SEEK_CUR: new_pos = io->pos + offset; break;
        case SEEK_END: new_pos = io->size + offset; break;
        default:       return AVERROR(EINVAL);
    }
    if (new_pos < 0) return AVERROR(EINVAL);
    io->pos = new_pos;
    return new_pos;
}

// Ouvre 'path' en lecture avec un gros tampon. Retourne 0 ou une erreur FFmpeg (< 0).
// En cas d'échec, l'appelant libère quand même *avio et io->fd via close_input().
static int open_input(AVFormatContext **ctx, InputIO *io, AVIOContext **avio, const char *path) {
    struct stat st;

    io->fd = open(path, O_RDONLY);
    if (io->fd < 0) return AVERROR(errno);
    if (fstat(io->fd, &st) != 0) return AVERROR(errno);
    io->pos = 0;
    io->size = (int64_t)st.st_size;

    uint8_t *buffer = av_malloc(INPUT_BUFFER_SIZE);
    if (!buffer) return AVERROR(ENOMEM);
    *avio = avio_alloc_context(buffer, INPUT_BUFFER_SIZE, 0, io, input_read, NULL, input_seek);
    if (!*avio) {
        av_free(buffer);
        return AVERROR(ENOMEM);
    }

    *ctx = avformat_alloc_context();
    if (!*ctx) return AVERROR(ENOMEM);
    (*ctx)->pb = *avio;
    (*ctx)->flags |= AVFMT_FLAG_CUSTOM_IO;

    // En cas d'échec, avformat_open_input libère *ctx et le remet à NULL (pas le pb custom).
    return avformat_open_input(ctx, path, NULL, NULL);
}

static void close_input(AVFormatContext **ctx, InputIO *io, AVIOContext **avio) {
    if (*ctx) avformat_close_input(ctx);
    if (*avio) {
        av_freep(&(*avio)->buffer);
        avio_context_free(avio);
    }
    if (io->fd >= 0) {
        close(io->fd);
        io->fd = -1;
    }
}

static AVStream *add_out_stream(AVFormatContext *output_ctx, AVStream *in_stream) {
    AVStream *out_stream = avformat_new_stream(output_ctx, NULL);

    if (!out_stream) {
        fprintf(stderr, "Erreur: Impossible d'allouer le flux de sortie\n");
        return NULL;
    }

    // copy param codec
    if (avcodec_parameters_copy(out_stream->codecpar, in_stream->codecpar) < 0) {
        fprintf(stderr, "Erreur avcodec_parameters_copy\n");
        return NULL;
    }

    out_stream->codecpar->codec_tag = 0;
    out_stream->time_base = in_stream->time_base;
    return out_stream;
}

typedef struct {
    double      *durations;
    size_t       capacity;
    unsigned int count;          // segments présents dans la playlist
    unsigned int max_duration;   // durée arrondie du plus long (EXT-X-TARGETDURATION)
    unsigned int offset;         // numéro du premier segment de la playlist (EXT-X-MEDIA-SEQUENCE)
} Playlist;

// Paramètres (ne changent pas pendant la segmentation).
typedef struct {
    const char *dir;
    const char *name;
    const char *ext;
    const char *index;
    char        tmp_index[PATH_MAX];
    int         max_list_length;
    int         segment_length;
} SegParams;

// Écrit la playlist (fichier temporaire puis renommage : un lecteur ne voit jamais une playlist à moitié écrite).
// En mode VOD (max_list_length == 0), elle n'est écrite qu'une fois, à la fin : un observateur qui la voit
// apparaître sait que tous les segments existent (le backend marque le job DONE à ce moment-là). Elle évite
// aussi de réécrire toute la liste à chaque segment (coût O(n²) : 6000 segments = 5,4 s).
// En fenêtre glissante (live), elle est réécrite à chaque segment.
static SegResult write_index_file(const SegParams *p, const Playlist *pl, int islast) {
    if (pl->count < 1) return SEG_OK;

    FILE *fp = fopen(p->tmp_index, "w");
    if (!fp) {
        fprintf(stderr, "Erreur: Impossible d'ouvrir '%s' pour écriture: %s\n", p->tmp_index, strerror(errno));
        return SEG_ERR;
    }

    fprintf(fp, "#EXTM3U\n"
                "#EXT-X-VERSION:3\n"
                "#EXT-X-MEDIA-SEQUENCE:%u\n"
                "#EXT-X-TARGETDURATION:%u\n",
            pl->offset, pl->max_duration < 1 ? 1 : pl->max_duration);

    for (unsigned int i = 0; i < pl->count; i++) {
        if (fprintf(fp, "#EXTINF:%.3f,\n%s-%u%s\n", pl->durations[i], p->name, i + pl->offset, p->ext) < 0) {
            fprintf(stderr, "Erreur : Échec écriture idx\n");
            fclose(fp);
            return SEG_ERR;
        }
    }
    if (islast) fprintf(fp, "#EXT-X-ENDLIST\n");
    fclose(fp);

    if (rename(p->tmp_index, p->index) != 0) {
        fprintf(stderr, "Erreur : rename '%s' > '%s' : %s\n", p->tmp_index, p->index, strerror(errno));
        return SEG_ERR;
    }
    return SEG_OK;
}

// Écrit le chemin du segment numéro idx dans out. Retourne -1 s'il est trop long (jamais tronqué).
static int segment_path(char *out, size_t size, const SegParams *p, unsigned int idx) {
    int n = snprintf(out, size, "%s/%s-%u%s", p->dir, p->name, idx, p->ext);
    return (n < 0 || (size_t)n >= size) ? -1 : 0;
}

static SegResult open_next_segment(const SegParams *p, AVFormatContext *output_ctx,
                                   char *filename_out, size_t filename_size, unsigned int idx) {
    if (segment_path(filename_out, filename_size, p, idx) != 0) {
        fprintf(stderr, "Erreur : Chemin de segment trop long\n");
        return SEG_ERR;
    }

    if (avio_open(&output_ctx->pb, filename_out, AVIO_FLAG_WRITE) < 0) {
        fprintf(stderr, "Erreur : Impossible d'ouvrir '%s'\n", filename_out);
        return SEG_ERR;
    }

    printf("Segment : '%s'\n", filename_out);
    return SEG_OK;
}

// ---------------------------------------------------------------------------
// Mode pipeline : un thread lit les paquets (av_read_frame), le thread principal les écrit
// ---------------------------------------------------------------------------

#define PIPELINE_MAX_PACKETS 512
#define PIPELINE_MAX_BYTES   (32u * 1024 * 1024)

typedef struct {
    AVFormatContext *ctx;
    PktQueue        *queue;
    int              video_idx;
    int              audio_idx;   // -1 si pas d'audio
} ReaderArg;

// Thread lecteur : ne garde que les flux utiles (les autres seraient ignorés plus loin).
static void *reader_main(void *arg) {
    ReaderArg *a = arg;
    AVPacket *pkt = av_packet_alloc();
    if (pkt) {
        while (av_read_frame(a->ctx, pkt) >= 0) {
            if (pkt->stream_index != a->video_idx && pkt->stream_index != a->audio_idx) {
                av_packet_unref(pkt);
                continue;
            }
            if (pkt_queue_push(a->queue, pkt) != 0) break;   // l'écrivain s'est arrêté
        }
        av_packet_free(&pkt);
    }
    pkt_queue_close(a->queue);
    return NULL;
}

// Source de paquets de la boucle d'écriture : la file (pipeline) ou le fichier (direct).
// Retourne >= 0 si un paquet a été lu, < 0 à la fin.
static int next_packet(AVFormatContext *ctx, PktQueue *queue, AVPacket *pkt) {
    if (queue) return pkt_queue_pop(queue, pkt) == 1 ? 0 : -1;
    return av_read_frame(ctx, pkt);
}

// ---------------------------------------------------------------------------
// Liste des segments de la playlist
// ---------------------------------------------------------------------------


static unsigned int round_duration(double d) {
    return (unsigned int)rint(d);
}

static SegResult playlist_add(Playlist *pl, double duration) {
    if (ensure_capacity(&pl->durations, &pl->capacity, (size_t)pl->count + 1) != SEG_OK) {
        return FAIL("Impossible d'agrandir la liste des segments");
    }
    pl->durations[pl->count++] = duration;

    unsigned int rounded = round_duration(duration);
    if (rounded > pl->max_duration) pl->max_duration = rounded;
    return SEG_OK;
}

// Fenêtre glissante : retire le plus ancien segment de la liste.
static void playlist_drop_oldest(Playlist *pl) {
    unsigned int removed = round_duration(pl->durations[0]);
    pl->offset++;
    pl->count--;
    memmove(pl->durations, pl->durations + 1, pl->count * sizeof(pl->durations[0]));

    // recalcule le max seulement si le segment retiré était le plus long
    if (removed >= pl->max_duration) {
        pl->max_duration = 0;
        for (unsigned int i = 0; i < pl->count; i++) {
            unsigned int d = round_duration(pl->durations[i]);
            if (d > pl->max_duration) pl->max_duration = d;
        }
    }
}

// ---------------------------------------------------------------------------
// État d'une segmentation
// ---------------------------------------------------------------------------


typedef struct {
    AVFormatContext *in;
    InputIO          io;
    AVIOContext     *avio;
    int              in_video;      // index des flux d'entrée (-1 : absent)
    int              in_audio;
    AVRational       in_video_tb;
    AVRational       in_audio_tb;
    double           video_pts2time;

    AVFormatContext *out;
    int              out_video;
    int              out_audio;

    Playlist         pl;

    PktQueue        *pq;            // mode pipeline
    ReaderArg        reader_arg;
    pthread_t        reader;
    int              reader_started;
} Seg;

// Position dans la vidéo pendant la boucle d'écriture.
typedef struct {
    double       segment_start;
    double       pkt_time;
    double       seg_end_time;      // fin (pts + durée) du dernier paquet vidéo vu
    int          wait_first_keyframe;
    unsigned int output_idx;        // numéro du segment en cours d'écriture
    char         current_file[PATH_MAX];
} Cursor;

// Mémorise le premier flux vidéo et le premier flux audio.
static void find_streams(Seg *s) {
    for (unsigned int i = 0; i < s->in->nb_streams; i++) {
        enum AVMediaType type = s->in->streams[i]->codecpar->codec_type;
        if (type == AVMEDIA_TYPE_VIDEO && s->in_video < 0) s->in_video = (int)i;
        if (type == AVMEDIA_TYPE_AUDIO && s->in_audio < 0) s->in_audio = (int)i;
    }
}

// Vérifie que les codecs peuvent être copiés tels quels dans du MPEG-TS pour HLS.
static SegResult check_codecs(const Seg *s) {
    enum AVCodecID vid = s->in->streams[s->in_video]->codecpar->codec_id;
    if (!is_hls_video_codec(vid)) {
        return FAIL("Codec vidéo '%s' non supporté (H.264 ou HEVC attendu)", avcodec_get_name(vid));
    }
    if (s->in_audio < 0) return SEG_OK;

    enum AVCodecID aid = s->in->streams[s->in_audio]->codecpar->codec_id;
    if (!is_hls_audio_codec(aid)) {
        return FAIL("Codec audio '%s' non supporté (AAC, MP3, MP2, AC3 ou EAC3 attendu)", avcodec_get_name(aid));
    }
    return SEG_OK;
}

// Ouvre le fichier, repère les flux vidéo/audio et vérifie que leurs codecs passent en HLS.
static SegResult open_and_probe(Seg *s, const char *input_file) {
    int ff_ret = open_input(&s->in, &s->io, &s->avio, input_file);
    if (ff_ret < 0) {
        char errbuf[ERRBUF_SIZE];
        av_strerror(ff_ret, errbuf, sizeof(errbuf));
        fprintf(stderr, "Erreur : Impossible d'ouvrir '%s' : %s\n", input_file, errbuf);
        return SEG_ERR;
    }
    if (avformat_find_stream_info(s->in, NULL) < 0) return FAIL("Impossible de lire les infos. des flux");

    find_streams(s);
    if (s->in_video < 0) return FAIL("Aucun flux vidéo trouvé");
    if (check_codecs(s) != SEG_OK) return SEG_ERR;

    // Bases de temps copiées maintenant : en mode pipeline le lecteur utilise le contexte d'entrée
    s->in_video_tb = s->in->streams[s->in_video]->time_base;
    s->video_pts2time = av_q2d(s->in_video_tb);
    if (s->in_audio >= 0) s->in_audio_tb = s->in->streams[s->in_audio]->time_base;
    printf("Flux vidéo : idx %d\n", s->in_video);
    if (s->in_audio >= 0) printf("Flux audio : idx %d\n", s->in_audio);
    return SEG_OK;
}

// Crée la sortie MPEG-TS, le premier segment et écrit l'en-tête.
static SegResult open_output(Seg *s, const SegParams *p, Cursor *c) {
    if (avformat_alloc_output_context2(&s->out, NULL, "mpegts", NULL) < 0) {
        return FAIL("Impossible d'allouer le ctx de sortie");
    }

    AVStream *video = add_out_stream(s->out, s->in->streams[s->in_video]);
    if (!video) return FAIL("Impossible d'allouer le stream vidéo");
    s->out_video = video->index;

    if (s->in_audio >= 0) {
        AVStream *audio = add_out_stream(s->out, s->in->streams[s->in_audio]);
        if (!audio) return FAIL("Impossible d'allouer le stream audio");
        s->out_audio = audio->index;
    }

    if (open_next_segment(p, s->out, c->current_file, sizeof(c->current_file), c->output_idx) != SEG_OK) {
        return FAIL("Impossible d'ouvrir le premier segment");
    }
    if (avformat_write_header(s->out, NULL) < 0) {
        avio_closep(&s->out->pb);
        return FAIL("Impossible d'écrire l'en-tête MPEG-TS");
    }
    return SEG_OK;
}

// Mode pipeline : démarre le thread de lecture. En cas d'échec, retombe sur la lecture directe.
static void start_reader(Seg *s) {
    s->pq = pkt_queue_create(PIPELINE_MAX_PACKETS, PIPELINE_MAX_BYTES);
    s->reader_arg = (ReaderArg){ s->in, s->pq, s->in_video, s->in_audio };
    if (s->pq && pthread_create(&s->reader, NULL, reader_main, &s->reader_arg) == 0) {
        s->reader_started = 1;
        printf("Mode pipeline : thread de lecture actif\n");
        return;
    }
    fprintf(stderr, "Avertissement : pipeline indisponible, lecture directe\n");
    pkt_queue_destroy(s->pq);
    s->pq = NULL;
}

// Trie le paquet lu. Retourne 0 s'il doit être ignoré (il est alors libéré).
static int prepare_packet(const Seg *s, Cursor *c, AVPacket *pkt, int *is_keyframe) {
    *is_keyframe = 0;

    if (pkt->stream_index == s->in_video) {
        c->pkt_time = packet_time(pkt, s->video_pts2time, c->pkt_time);
        *is_keyframe = (pkt->flags & AV_PKT_FLAG_KEY) != 0;
        if (*is_keyframe && c->wait_first_keyframe) {
            c->wait_first_keyframe = 0;
            c->segment_start = c->pkt_time;
        }
        pkt->stream_index = s->out_video;
    } else if (pkt->stream_index == s->in_audio && s->out_audio >= 0) {
        pkt->stream_index = s->out_audio;
    } else {
        av_packet_unref(pkt);
        return 0;
    }

    if (c->wait_first_keyframe) {      // rien n'est écrit avant la première image clé
        av_packet_unref(pkt);
        return 0;
    }
    return 1;
}

// Termine le segment en cours sur une nouvelle image clé et ouvre le suivant.
static SegResult rotate_segment(Seg *s, const SegParams *p, Cursor *c) {
    avio_flush(s->out->pb);
    avio_closep(&s->out->pb);

    // La nouvelle image clé marque la fin exacte du segment précédent
    if (playlist_add(&s->pl, c->pkt_time - c->segment_start) != SEG_OK) return SEG_ERR;

    char old_filename[PATH_MAX];
    old_filename[0] = '\0';
    if (p->max_list_length > 0 && s->pl.count > (unsigned int)p->max_list_length) {
        if (segment_path(old_filename, sizeof(old_filename), p, s->pl.offset) != 0) {
            old_filename[0] = '\0';
        }
        playlist_drop_oldest(&s->pl);
    }
    // playlist intermédiaire : seulement en fenêtre glissante (live)
    if (p->max_list_length > 0) {
        write_index_file(p, &s->pl, 0);
    }

    c->output_idx++;
    if (open_next_segment(p, s->out, c->current_file, sizeof(c->current_file), c->output_idx) != SEG_OK) {
        return SEG_ERR;
    }
    if (old_filename[0]) unlink(old_filename);
    c->segment_start = c->pkt_time;
    return SEG_OK;
}

// Convertit les horloges du paquet vers celles de la sortie.
static void rescale_packet(const Seg *s, AVPacket *pkt, int original_stream) {
    AVRational in_tb = original_stream == s->in_video ? s->in_video_tb : s->in_audio_tb;
    AVRational out_tb = s->out->streams[pkt->stream_index]->time_base;

    pkt->pts = av_rescale_q_rnd(pkt->pts, in_tb, out_tb, AV_ROUND_NEAR_INF | AV_ROUND_PASS_MINMAX);
    pkt->dts = av_rescale_q_rnd(pkt->dts, in_tb, out_tb, AV_ROUND_NEAR_INF | AV_ROUND_PASS_MINMAX);
    pkt->duration = av_rescale_q(pkt->duration, in_tb, out_tb);
    pkt->pos = -1;
}

// Lit tous les paquets et les écrit, en changeant de segment à chaque image clé assez espacée.
static SegResult write_packets(Seg *s, const SegParams *p, Cursor *c, AVPacket *pkt) {
    while (next_packet(s->in, s->pq, pkt) >= 0) {
        int original_stream = pkt->stream_index;
        int is_keyframe;
        if (!prepare_packet(s, c, pkt, &is_keyframe)) continue;

        if (is_keyframe && (c->pkt_time - c->segment_start) >= (p->segment_length - SEGMENT_DURATION_MARGIN)) {
            if (rotate_segment(s, p, c) != SEG_OK) {
                av_packet_unref(pkt);
                return SEG_ERR;
            }
        }
        if (pkt->stream_index == s->out_video) {
            double end = c->pkt_time + (double)pkt->duration * s->video_pts2time;
            if (end > c->seg_end_time) c->seg_end_time = end;
        }

        rescale_packet(s, pkt, original_stream);

        // erreur fatale : on s'arrête
        if (av_interleaved_write_frame(s->out, pkt) < 0) {
            av_packet_unref(pkt);
            return FAIL("Impossible d'écrire le paquet");
        }
    }
    return SEG_OK;
}

// Ferme le dernier segment et écrit la playlist finale.
static SegResult finish_output(Seg *s, const SegParams *p, Cursor *c) {
    av_write_trailer(s->out);
    avio_closep(&s->out->pb);

    if (c->wait_first_keyframe) return FAIL("Aucune image clé trouvée : rien à segmenter");

    // fin du dernier paquet (pts + durée), pas seulement son début
    double last_dur = c->seg_end_time - c->segment_start;
    if (last_dur < 0.001) last_dur = 0.001;
    if (playlist_add(&s->pl, last_dur) != SEG_OK) return SEG_ERR;

    return write_index_file(p, &s->pl, 1);
}

static void close_all(Seg *s, AVPacket **pkt) {
    // le lecteur utilise le contexte d'entrée : il doit être arrêté avant de le fermer
    if (s->reader_started) {
        pkt_queue_abort(s->pq);
        pthread_join(s->reader, NULL);
    }
    pkt_queue_destroy(s->pq);
    free(s->pl.durations);
    av_packet_free(pkt);
    if (s->out) {
        if (s->out->pb) avio_closep(&s->out->pb);
        avformat_free_context(s->out);
    }
    close_input(&s->in, &s->io, &s->avio);
}

SegResult segment_video(
    const char *input_file,
    const char *base_dirpath,
    const char *output_idx_file,
    const char *base_file_name,
    const char *base_file_ext,
    int segment_length,
    int max_list_length) {
    return segment_video_opts(input_file, base_dirpath, output_idx_file, base_file_name,
                              base_file_ext, segment_length, max_list_length, NULL);
}

SegResult segment_video_opts(
    const char *input_file,
    const char *base_dirpath,
    const char *output_idx_file,
    const char *base_file_name,
    const char *base_file_ext,
    int segment_length,
    int max_list_length,
    const SegOptions *opts) {
    Seg s = { .in_video = -1, .in_audio = -1, .out_video = -1, .out_audio = -1,
              .in_video_tb = {0, 1}, .in_audio_tb = {0, 1}, .io = { .fd = -1 },
              .pl = { .offset = 1 } };
    SegParams p = { .dir = base_dirpath, .name = base_file_name, .ext = base_file_ext,
                    .index = output_idx_file, .max_list_length = max_list_length,
                    .segment_length = segment_length };
    Cursor c = { .wait_first_keyframe = 1, .output_idx = 1 };
    AVPacket *pkt = NULL;
    SegResult ret = SEG_ERR;

    int n = snprintf(p.tmp_index, sizeof(p.tmp_index), "%s.tmp", output_idx_file);
    if (n < 0 || (size_t)n >= sizeof(p.tmp_index)) {
        FAIL("Chemin de la playlist trop long");
        goto done;
    }

    if (open_and_probe(&s, input_file) != SEG_OK) goto done;
    if (open_output(&s, &p, &c) != SEG_OK) goto done;

    pkt = av_packet_alloc();
    if (!pkt) {
        FAIL("Impossible d'allouer AVPacket");
        goto done;
    }
    if (opts && opts->pipeline) start_reader(&s);

    ret = write_packets(&s, &p, &c, pkt);
    if (ret == SEG_OK) ret = finish_output(&s, &p, &c);

done:
    close_all(&s, &pkt);
    if (ret == SEG_OK) printf("Segmentation finished successfully : %u segments created\n", s.pl.count);
    return ret;
}
