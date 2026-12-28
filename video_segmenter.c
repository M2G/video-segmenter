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

#include "libavformat/avformat.h"
#include "libavcodec/avcodec.h"
#include "libavutil/mathematics.h"

#include "video_segmenter.h"
#include "pkt_queue.h"

#define MAX_FILENAME_LENGTH 512
#define INITIAL_SEGMENTS    256
// En mode VOD (max_list_length == 0), la playlist n'est écrite qu'une fois, à la fin : un
// observateur qui la voit apparaître sait que tous les segments existent (le backend marque
// le job DONE à ce moment-là). Elle évite aussi de réécrire toute la liste à chaque segment
// (coût O(n²) : 6000 segments = 5,4 s). En fenêtre glissante (live), elle est écrite à chaque segment.
// Taille du tampon de lecture du fichier d'entrée. Le défaut de FFmpeg (32 Ko) est trop petit
// pour un MP4 dont l'audio et la vidéo sont éloignés : chaque saut vide le tampon et le
// fichier est relu plusieurs fois. Avec 8 Mo, les sauts restent dans le tampon (sans appel système).
#define INPUT_BUFFER_SIZE   (8 * 1024 * 1024)
#define FF_INPUT_BUF_SIZE   128
// Marge de tolérance (secondes) avant la durée cible d'un segment.
// Sans cette marge, une keyframe arrivant juste après la durée exacte
// (ex: 10.01s au lieu de 10.0s) ferait attendre la keyframe suivante,
// produisant des segments trop longs (une sorte de curseur d'ajustement du temps).
#define SEGMENT_DURATION_MARGIN 0.25

// @see https://github.com/catchorg/Catch2/issues/929#issuecomment-308663820
// @see https://github.com/catchorg/Catch2/issues/929#issuecomment-308663820
#define CHECK(cond, msg, ...)                                     \
do {                                                          \
    if (cond) {                                               \
        fprintf(stderr, "Erreur: " msg "\n", ##__VA_ARGS__); \
        ret = SEG_ERR;                                        \
        goto cleanup;                                         \
    }                                                         \
} while((void)0, 0)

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

static SegResult write_index_file(
    const char        *index,
    const char        *tmp_index,
    unsigned int       num_segments,
    const double       *durations,
    unsigned int       offset,
    const char        *prefix,
    const char        *ext,
    unsigned int       max_duration,
    int                islast
) {
    if (num_segments < 1) return SEG_OK;

    FILE *fp = fopen(tmp_index, "w");
    if (!fp) {
        fprintf(stderr, "Erreur: Impossible d'ouvrir '%s' pour écriture: %s\n", tmp_index, strerror(errno));
        return SEG_ERR;
    }

    fprintf(fp, "#EXTM3U\n"
                "#EXT-X-VERSION:3\n"
                "#EXT-X-MEDIA-SEQUENCE:%u\n"
                "#EXT-X-TARGETDURATION:%u\n",
            offset, max_duration < 1 ? 1 : max_duration);

    for (unsigned int i = 0; i < num_segments; i++) {
        // if (fp, duration[i], prefix, i + offset, ext < 0) fclose(fp);
        if (fprintf(fp, "#EXTINF:%.3f,\n%s-%u%s\n", durations[i], prefix, i + offset, ext) < 0) {
            fprintf(stderr, "Erreur : Échec écriture idx\n");
            fclose(fp);

            return SEG_ERR;
        }
    }

    if (islast) fprintf(fp, "#EXT-X-ENDLIST\n");

    fclose(fp);

    if (rename(tmp_index, index) != 0) {
        fprintf(stderr, "Erreur : rename '%s' > '%s' : %s\n", tmp_index, index, strerror(errno));
        return SEG_ERR;
    }

    return SEG_OK;
}

static SegResult open_next_segment(
    AVFormatContext *output_ctx,
    char *filename_out,
    size_t filename_size,
    const char *dir,
    const char *name,
    unsigned int idx,
    const char *ext
) {
    snprintf(filename_out, filename_size, "%s/%s-%u%s", dir, name, idx, ext);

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
    AVFormatContext *input_ctx = NULL;
    AVFormatContext *output_ctx = NULL;
    AVPacket *pkt = NULL;
    SegResult ret = SEG_OK;

    char current_file_name[MAX_FILENAME_LENGTH];
    char tmp_idx_file[MAX_FILENAME_LENGTH];
    double *durations = NULL;
    size_t durations_cap = 0;
    unsigned int max_duration = 0;
    unsigned int num_segments = 0;
    unsigned int output_idx = 1;
    unsigned int list_offset = 1;

    double segment_start = 0.0;
    double pkt_time = 0.0;
    double seg_end_time = 0.0; // fin (pts + durée) du dernier paquet vidéo vu

    int input_video_idx = -1;
    int input_audio_idx = -1;
    int output_video_idx = -1;
    int output_audio_idx = -1;
    int wait_first_keyframe = 1;

    // mode pipeline
    PktQueue *pq = NULL;
    pthread_t reader_thread;
    int reader_started = 0;
    ReaderArg reader_arg;
    AVRational in_video_tb = {0, 1};
    AVRational in_audio_tb = {0, 1};

    snprintf(tmp_idx_file, MAX_FILENAME_LENGTH, "%s.tmp", output_idx_file);

    InputIO input_io = { .fd = -1 };
    AVIOContext *input_avio = NULL;

    int ff_ret = open_input(&input_ctx, &input_io, &input_avio, input_file);
    if (ff_ret < 0) {
        char errbuf[FF_INPUT_BUF_SIZE];
        av_strerror(ff_ret, errbuf, sizeof(errbuf));
        fprintf(stderr, "Erreur : Impossible d'ouvrir '%s' : %s\n", input_file, errbuf);
        ret = SEG_ERR;
        goto cleanup;
    }
    CHECK(avformat_find_stream_info(input_ctx, NULL) < 0, "Impossible de lire les infos. des flux");

    // détecte des flux vidéo/audio
    for (unsigned int i = 0; i < input_ctx->nb_streams; i++) {
        enum AVMediaType type = input_ctx->streams[i]->codecpar->codec_type;
        if (type == AVMEDIA_TYPE_VIDEO && input_video_idx < 0) input_video_idx = i;
        if (type == AVMEDIA_TYPE_AUDIO && input_audio_idx < 0) input_audio_idx = i;
    }
    CHECK(input_video_idx < 0, "Aucun flux vidéo trouvé");
    {
        enum AVCodecID vid = input_ctx->streams[input_video_idx]->codecpar->codec_id;
        CHECK(!is_hls_video_codec(vid), "Codec vidéo '%s' non supporté (H.264 ou HEVC attendu)",
              avcodec_get_name(vid));
        if (input_audio_idx >= 0) {
            enum AVCodecID aid = input_ctx->streams[input_audio_idx]->codecpar->codec_id;
            CHECK(!is_hls_audio_codec(aid), "Codec audio '%s' non supporté (AAC, MP3, MP2, AC3 ou EAC3 attendu)",
                  avcodec_get_name(aid));
        }
    }
    // Bases de temps copiées maintenant : en mode pipeline le lecteur utilise le contexte d'entrée
    in_video_tb = input_ctx->streams[input_video_idx]->time_base;
    if (input_audio_idx >= 0) in_audio_tb = input_ctx->streams[input_audio_idx]->time_base;
    printf("Flux vidéo : idx %d\n", input_video_idx);
    if (input_audio_idx >= 0) printf("Flux audio : idx %d\n", input_audio_idx);

    CHECK(avformat_alloc_output_context2(&output_ctx, NULL, "mpegts", NULL) < 0, "Impossible d'allouer le ctx de sortie");

    AVStream *output_video_stream = add_out_stream(output_ctx, input_ctx->streams[input_video_idx]);
    CHECK(!output_video_stream, "Impossible d'allouer le stream vidéo");
    output_video_idx = output_video_stream->index;

    AVStream *output_audio_stream = NULL;
    if (input_audio_idx >= 0) {
        output_audio_stream = add_out_stream(output_ctx, input_ctx->streams[input_audio_idx]);
        CHECK(!output_audio_stream, "Impossible d'allouer le stream audio");
        output_audio_idx = output_audio_stream->index;
    }

    CHECK(open_next_segment(
        output_ctx, current_file_name, MAX_FILENAME_LENGTH, base_dirpath, base_file_name, output_idx, base_file_ext)
        != SEG_OK, "Impossible d'ouvrir le premier segment");

    if (avformat_write_header(output_ctx, NULL) < 0) {
        avio_closep(&output_ctx->pb);
        CHECK(1, "Impossible d'écrire l'en-tête MPEG-TS");
    }
    const double video_pts2time = av_q2d(input_ctx->streams[input_video_idx]->time_base);
    // alloc packet
    pkt = av_packet_alloc();
    CHECK(!pkt, "Impossible d'allouer AVPacket");

    if (opts && opts->pipeline) {
        pq = pkt_queue_create(PIPELINE_MAX_PACKETS, PIPELINE_MAX_BYTES);
        reader_arg = (ReaderArg){ input_ctx, pq, input_video_idx, input_audio_idx };
        if (pq && pthread_create(&reader_thread, NULL, reader_main, &reader_arg) == 0) {
            reader_started = 1;
            printf("Mode pipeline : thread de lecture actif\n");
        } else {
            fprintf(stderr, "Avertissement : pipeline indisponible, lecture directe\n");
            pkt_queue_destroy(pq);
            pq = NULL;
        }
    }

    while (next_packet(input_ctx, pq, pkt) >= 0) {
        int is_keyframe = 0;
        int orginal_stream_idx = pkt->stream_index;

        if (pkt->stream_index == input_video_idx) {
            pkt_time = packet_time(pkt, video_pts2time, pkt_time);
            is_keyframe = pkt->flags & AV_PKT_FLAG_KEY;
            if (is_keyframe && wait_first_keyframe) {
                wait_first_keyframe = 0;
                segment_start = pkt_time;
            }
            pkt->stream_index = output_video_idx;
        } else if (pkt->stream_index == input_audio_idx && output_audio_stream) {
            pkt->stream_index = output_audio_idx;
        } else {
            av_packet_unref(pkt);
            continue;
        }

        if (wait_first_keyframe) {
            av_packet_unref(pkt);
            continue;
        }

        if (is_keyframe && (pkt_time - segment_start) >= (segment_length - SEGMENT_DURATION_MARGIN)) {
            avio_flush(output_ctx->pb);
            avio_closep(&output_ctx->pb);

            // La nouvelle keyframe marque la fin exacte du segment précédent
            double seg_dur = pkt_time - segment_start;
            CHECK(ensure_capacity(&durations, &durations_cap, (size_t)num_segments + 1) != SEG_OK,
                  "Impossible d'agrandir la liste des segments");
            unsigned int seg_dur_rounded = (unsigned int)rint(seg_dur);
            durations[num_segments] = seg_dur;
            if (seg_dur_rounded > max_duration) max_duration = seg_dur_rounded;
            num_segments++;

            char old_filename[MAX_FILENAME_LENGTH];
            old_filename[0] = '\0';
            if (max_list_length > 0 && num_segments > (unsigned int)max_list_length) {
                snprintf(old_filename, MAX_FILENAME_LENGTH, "%s/%s-%u%s", base_dirpath, base_file_name, list_offset, base_file_ext);
                list_offset++;
                num_segments--;
                unsigned int removed_rounded = (unsigned int)rint(durations[0]);
                memmove(durations, durations + 1, num_segments * sizeof(durations[0]));

                // recalcule le max seulement si le segment supprimé était le plus long
                if (removed_rounded >= max_duration) {
                    max_duration = 0;
                    for (unsigned int i = 0; i < num_segments; i++) {
                        unsigned int d = (unsigned int)rint(durations[i]);
                        if (d > max_duration) max_duration = d;
                    }
                }
            }
            // playlist intermédiaire : seulement en fenêtre glissante (live)
            if (max_list_length > 0) {
                write_index_file(output_idx_file, tmp_idx_file, num_segments, durations, list_offset, base_file_name, base_file_ext, max_duration, 0);
            }

            ++output_idx;

            // open seg next and delete older (unlink diff)
            if (open_next_segment(output_ctx, current_file_name, MAX_FILENAME_LENGTH, base_dirpath, base_file_name, output_idx, base_file_ext) != SEG_OK) {
                av_packet_unref(pkt);
                ret = SEG_ERR;
                goto cleanup;
            }
            if (old_filename[0]) unlink(old_filename);
            segment_start = pkt_time;
        }
        if (pkt->stream_index == output_video_idx) {
            double end = pkt_time + pkt->duration * video_pts2time;
            if (end > seg_end_time) seg_end_time = end;
        }

        // Rescale timestamp : base tempo. input to output
        AVRational in_tb = orginal_stream_idx == input_video_idx ? in_video_tb : in_audio_tb;
        AVStream *out_stream = output_ctx->streams[pkt->stream_index];
        pkt->pts = av_rescale_q_rnd(pkt->pts, in_tb, out_stream->time_base, AV_ROUND_NEAR_INF | AV_ROUND_PASS_MINMAX);
        pkt->dts = av_rescale_q_rnd(pkt->dts, in_tb, out_stream->time_base, AV_ROUND_NEAR_INF | AV_ROUND_PASS_MINMAX);
        pkt->duration = av_rescale_q(pkt->duration, in_tb, out_stream->time_base);
        pkt->pos = -1;

        // erreur fatal, stop and do not continue
        if (av_interleaved_write_frame(output_ctx, pkt) < 0) {
            fprintf(stderr, "Erreur : Impossible d'écrire le paquet\n");
            av_packet_unref(pkt);
            ret = SEG_ERR;
            goto cleanup;
        }
    }

    // last segm
    av_write_trailer(output_ctx);
    avio_closep(&output_ctx->pb);
    if (num_segments > 0 || !wait_first_keyframe) {
        // fin du dernier paquet (pts + durée), pas seulement son début
        double last_dur = seg_end_time - segment_start;
        if (last_dur < 0.001) last_dur = 0.001;
        unsigned int last_rounded = (unsigned int)rint(last_dur);
        CHECK(ensure_capacity(&durations, &durations_cap, (size_t)num_segments + 1) != SEG_OK,
              "Impossible d'agrandir la liste des segments");
        durations[num_segments] = last_dur;
        if (last_rounded > max_duration) max_duration = last_rounded;
        num_segments++;

        ret = write_index_file(output_idx_file, tmp_idx_file, num_segments, durations,
             list_offset, base_file_name, base_file_ext, max_duration, 1);
    }
    cleanup:
    // le lecteur utilise le contexte d'entrée : il doit être arrêté avant de le fermer
    if (reader_started) {
        pkt_queue_abort(pq);
        pthread_join(reader_thread, NULL);
    }
    pkt_queue_destroy(pq);
    free(durations);
     if (pkt) av_packet_free(&pkt);
    if (output_ctx) {
        if (output_ctx->pb) avio_closep(&output_ctx->pb);
        avformat_free_context(output_ctx);
    }
    close_input(&input_ctx, &input_io, &input_avio);

     if (ret == SEG_OK) printf("Segmentation finished successfully : %u segments created\n", num_segments);

    return ret;
}
