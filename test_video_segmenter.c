// test_video_segmenter.c
//
// Tests unitaires pour video_segmenter.c
//
// Compilation :
//   gcc -Wall -Wextra -O0 -g -pthread test_video_segmenter.c -o test_video_segmenter \
//       $(pkg-config --cflags --libs libavformat libavcodec libavutil) -lm
//
// Exécution :
//   ./test_video_segmenter

#include <stdio.h>
#include <assert.h>

#define main video_segmenter_main
#include "video_segmenter.c"
#undef main

// ---------------------------------------------------------------------------
// Compteurs globaux de test
// ---------------------------------------------------------------------------
static int tests_run    = 0;
static int tests_passed = 0;

// ---------------------------------------------------------------------------
// Utilitaires de test
// ---------------------------------------------------------------------------

// Lit le contenu complet d'un fichier dans un buffer alloué (à libérer par
// l'appelant). Retourne NULL si le fichier n'existe pas ou est illisible.
static char *read_file_content(const char *path) {
    FILE *fp = fopen(path, "r");
    if (!fp) return NULL;

    fseek(fp, 0, SEEK_END);
    long size = ftell(fp);
    fseek(fp, 0, SEEK_SET);

    if (size < 0) { fclose(fp); return NULL; }

    char *buf = malloc((size_t)size + 1);
    if (!buf) { fclose(fp); return NULL; }

    size_t read_bytes = fread(buf, 1, (size_t)size, fp);
    buf[read_bytes] = '\0';
    fclose(fp);
    return buf;
}

// Vérif. qu'un fichier existe sur disque.
static int file_exists(const char *path) {
    FILE *fp = fopen(path, "r");
    if (fp) { fclose(fp); return 1; }
    return 0;
}

// Macro d'assertion de test : affiche PASS/FAIL et incrémente les compteurs.
// Ne stoppe pas l'exécution des autres tests en cas d'échec (contrairement
// à assert() standard), pour voir tous les résultats en une passe.
#define TEST_ASSERT(cond, msg)                                    \
    do {                                                          \
        tests_run++;                                              \
        if (cond) {                                               \
            tests_passed++;                                       \
            printf("  [PASS] %s\n", msg);                         \
        } else {                                                  \
            printf("  [FAIL] %s (%s:%d)\n", msg, __FILE__, __LINE__); \
        }                                                          \
    } while (0)

// ---------------------------------------------------------------------------
// Test 1 - Cas normal : plusieurs segments, islast=0
// ---------------------------------------------------------------------------

static void test_write_index_basic(void) {
    printf("test_write_index_basic\n");

    const char *index_path = "/tmp/test_index.m3u8";
    const char *tmp_path   = "/tmp/test_index.m3u8.tmp";
    double durations[3] = {10.0, 9.0, 11.0};

    SegResult ret = write_index_file(
        index_path, tmp_path,
        3, durations,
        1,                  // offset
        "segment", ".ts",
        11,                 // max_duration
        0                   // islast
    );

    TEST_ASSERT(ret == SEG_OK, "write_index_file retourne SEG_OK");
    TEST_ASSERT(file_exists(index_path), "le fichier index.m3u8 existe apres l'appel");
    TEST_ASSERT(!file_exists(tmp_path), "le fichier temporaire a ete supprime (rename)");

    char *content = read_file_content(index_path);
    TEST_ASSERT(content != NULL, "le contenu du fichier est lisible");

    if (content) {
        TEST_ASSERT(strstr(content, "#EXTM3U") != NULL, "contient #EXTM3U");
        TEST_ASSERT(strstr(content, "#EXT-X-VERSION:3") != NULL, "contient #EXT-X-VERSION:3");
        TEST_ASSERT(strstr(content, "#EXT-X-MEDIA-SEQUENCE:1") != NULL, "contient le bon offset");
        TEST_ASSERT(strstr(content, "#EXT-X-TARGETDURATION:11") != NULL, "contient la bonne duree max");
        TEST_ASSERT(strstr(content, "#EXTINF:10.000,\nsegment-1.ts") != NULL, "contient le segment 1");
        TEST_ASSERT(strstr(content, "#EXTINF:9.000,\nsegment-2.ts") != NULL, "contient le segment 2");
        TEST_ASSERT(strstr(content, "#EXTINF:11.000,\nsegment-3.ts") != NULL, "contient le segment 3");
        free(content);
    }

    unlink(index_path);
}

// ---------------------------------------------------------------------------
// Test 2 - islast=1 doit ecrire EXT-X-ENDLIST
// ---------------------------------------------------------------------------

static void test_write_index_islast_true(void) {
    printf("test_write_index_islast_true\n");

    const char *index_path = "/tmp/test_index_last.m3u8";
    const char *tmp_path   = "/tmp/test_index_last.m3u8.tmp";
    double durations[1] = {5.0};

    SegResult ret = write_index_file(
        index_path, tmp_path,
        1, durations,
        1, "segment", ".ts",
        5,
        1   // islast = 1
    );

    TEST_ASSERT(ret == SEG_OK, "write_index_file retourne SEG_OK");

    char *content = read_file_content(index_path);
    TEST_ASSERT(content != NULL, "le contenu du fichier est lisible");
    if (content) {
        TEST_ASSERT(strstr(content, "#EXT-X-ENDLIST") != NULL,
                    "contient #EXT-X-ENDLIST quand islast=1");
        free(content);
    }

    unlink(index_path);
}

// ---------------------------------------------------------------------------
// Test 3 - islast=0 ne doit PAS ecrire EXT-X-ENDLIST
// ---------------------------------------------------------------------------

static void test_write_index_islast_false(void) {
    printf("test_write_index_islast_false\n");

    const char *index_path = "/tmp/test_index_notlast.m3u8";
    const char *tmp_path   = "/tmp/test_index_notlast.m3u8.tmp";
    double durations[1] = {5.0};

    SegResult ret = write_index_file(
        index_path, tmp_path,
        1, durations,
        1, "segment", ".ts",
        5,
        0   // islast = 0
    );

    TEST_ASSERT(ret == SEG_OK, "write_index_file retourne SEG_OK");

    char *content = read_file_content(index_path);
    TEST_ASSERT(content != NULL, "le contenu du fichier est lisible");
    if (content) {
        TEST_ASSERT(strstr(content, "#EXT-X-ENDLIST") == NULL,
                    "ne contient PAS #EXT-X-ENDLIST quand islast=0");
        free(content);
    }

    unlink(index_path);
}

// ---------------------------------------------------------------------------
// Test 4 - num_segments=0 : ne doit rien ecrire, retourne SEG_OK
// ---------------------------------------------------------------------------

static void test_write_index_empty(void) {
    printf("test_write_index_empty\n");

    const char *index_path = "/tmp/test_index_empty.m3u8";
    const char *tmp_path   = "/tmp/test_index_empty.m3u8.tmp";
    double durations[1] = {0.0};  // tableau non utilisé si num_segments=0

    // S'assure qu'aucun fichier residuel d'un test precedent ne fausse le resultat
    unlink(index_path);
    unlink(tmp_path);

    SegResult ret = write_index_file(
        index_path, tmp_path,
        0,  // num_segments = 0
        durations,
        1, "segment", ".ts",
        0, 0
    );

    TEST_ASSERT(ret == SEG_OK, "retourne SEG_OK meme avec num_segments=0");
    TEST_ASSERT(!file_exists(index_path), "n'ecrit aucun fichier si num_segments=0");
}

// ---------------------------------------------------------------------------
// Test 5 - Le rename est bien atomique : tmp disparait, index apparait
// ---------------------------------------------------------------------------

static void test_write_index_rename_cleanup(void) {
    printf("test_write_index_rename_cleanup\n");

    const char *index_path = "/tmp/test_index_rename.m3u8";
    const char *tmp_path   = "/tmp/test_index_rename.m3u8.tmp";
    double durations[1] = {7.0};

    unlink(index_path);
    unlink(tmp_path);

    write_index_file(index_path, tmp_path, 1, durations, 1, "segment", ".ts", 7, 0);

    TEST_ASSERT(file_exists(index_path), "index.m3u8 existe apres rename");
    TEST_ASSERT(!file_exists(tmp_path), "le .tmp n'existe plus apres rename");

    unlink(index_path);
}

// ---------------------------------------------------------------------------
// Test 6 - ensure_capacity : le tableau grandit, garde ses valeurs
// ---------------------------------------------------------------------------

static void test_ensure_capacity_grows(void) {
    printf("test_ensure_capacity_grows\n");

    double *arr = NULL;
    size_t cap = 0;

    TEST_ASSERT(ensure_capacity(&arr, &cap, 1) == SEG_OK, "1er appel retourne SEG_OK");
    TEST_ASSERT(cap >= INITIAL_SEGMENTS, "capacite initiale >= INITIAL_SEGMENTS");

    for (size_t i = 0; i < cap; i++) arr[i] = (double)i;
    size_t old_cap = cap;

    TEST_ASSERT(ensure_capacity(&arr, &cap, old_cap + 1) == SEG_OK, "agrandissement retourne SEG_OK");
    TEST_ASSERT(cap > old_cap, "la capacite augmente");
    TEST_ASSERT(arr[0] == 0.0 && arr[old_cap - 1] == (double)(old_cap - 1),
                "les anciennes valeurs sont conservees");

    size_t cap_before = cap;
    TEST_ASSERT(ensure_capacity(&arr, &cap, 10) == SEG_OK && cap == cap_before,
                "pas de realloc si la capacite suffit");

    TEST_ASSERT(ensure_capacity(&arr, &cap, 100000) == SEG_OK && cap >= 100000,
                "gere plus que l'ancien plafond de 4096 segments");

    free(arr);
}

// ---------------------------------------------------------------------------
// Test 7 - Codecs acceptes / refuses
// ---------------------------------------------------------------------------

static void test_codec_support(void) {
    printf("test_codec_support\n");

    TEST_ASSERT(is_hls_video_codec(AV_CODEC_ID_H264), "H.264 accepte");
    TEST_ASSERT(is_hls_video_codec(AV_CODEC_ID_HEVC), "HEVC accepte");
    TEST_ASSERT(!is_hls_video_codec(AV_CODEC_ID_VP9), "VP9 refuse");
    TEST_ASSERT(!is_hls_video_codec(AV_CODEC_ID_AV1), "AV1 refuse");
    TEST_ASSERT(is_hls_audio_codec(AV_CODEC_ID_AAC), "AAC accepte");
    TEST_ASSERT(is_hls_audio_codec(AV_CODEC_ID_AC3), "AC3 accepte");
    TEST_ASSERT(!is_hls_audio_codec(AV_CODEC_ID_OPUS), "Opus refuse");
    TEST_ASSERT(!is_hls_audio_codec(AV_CODEC_ID_FLAC), "FLAC refuse");
}

// ---------------------------------------------------------------------------
// Test 8 - Lecture du fichier d'entree avec gros tampon (input_read / input_seek)
// ---------------------------------------------------------------------------

static void test_input_io(void) {
    printf("test_input_io\n");

    const char *path = "/tmp/vs_test_input.bin";
    FILE *fp = fopen(path, "w");
    if (!fp) { printf("  [SKIP] ecriture impossible\n"); return; }
    fputs("0123456789", fp);
    fclose(fp);

    InputIO io = { .fd = open(path, O_RDONLY), .pos = 0, .size = 10 };
    uint8_t buf[16];

    TEST_ASSERT(io.fd >= 0, "ouverture du fichier de test");
    TEST_ASSERT(input_seek(&io, 0, AVSEEK_SIZE) == 10, "AVSEEK_SIZE retourne la taille");
    TEST_ASSERT(input_read(&io, buf, 4) == 4 && memcmp(buf, "0123", 4) == 0, "lit les 4 premiers octets");
    TEST_ASSERT(input_seek(&io, 2, SEEK_CUR) == 6, "SEEK_CUR avance de 2");
    TEST_ASSERT(input_read(&io, buf, 16) == 4 && memcmp(buf, "6789", 4) == 0, "lit la fin du fichier");
    TEST_ASSERT(input_read(&io, buf, 16) == AVERROR_EOF, "EOF en fin de fichier");
    TEST_ASSERT(input_seek(&io, -3, SEEK_END) == 7, "SEEK_END depuis la fin");
    TEST_ASSERT(input_read(&io, buf, 16) == 3 && memcmp(buf, "789", 3) == 0, "lit apres SEEK_END");
    TEST_ASSERT(input_seek(&io, -1, SEEK_SET) < 0, "position negative refusee");
    TEST_ASSERT(input_seek(&io, 0, 12345) < 0, "whence inconnu refuse");

    close(io.fd);
    unlink(path);
}

// ---------------------------------------------------------------------------
// Tests d'integration (necessitent le binaire ffmpeg, ignores sinon)
// ---------------------------------------------------------------------------

static int ffmpeg_available(void) {
    return system("ffmpeg -version > /dev/null 2>&1") == 0;
}

// Genere une video de test avec une cle toutes les secondes. Retourne 1 si OK.
static int make_test_video(const char *path, int seconds, const char *codecs) {
    char cmd[1024];
    snprintf(cmd, sizeof(cmd),
        "ffmpeg -loglevel error -y -f lavfi -i testsrc=size=64x48:rate=10 "
        "-f lavfi -i sine=frequency=440:sample_rate=48000 -t %d %s -shortest %s",
        seconds, codecs, path);
    return system(cmd) == 0;
}

static void test_segment_more_than_old_limit(void) {
    printf("test_segment_more_than_old_limit\n");
    if (!ffmpeg_available()) { printf("  [SKIP] ffmpeg absent\n"); return; }

    const char *dir = "/tmp/vs_test_many";
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "rm -rf %s && mkdir -p %s", dir, dir);
    if (system(cmd) != 0) return;

    // 4300 s -> ~4300 segments de 1 s, au-dela de l'ancien plafond (4096)
    if (!make_test_video("/tmp/vs_test_many/in.mp4", 4300,
        "-c:v libx264 -preset ultrafast -g 10 -keyint_min 10 -sc_threshold 0 -c:a aac -b:a 16k")) {
        printf("  [SKIP] generation de la video impossible\n");
        return;
    }
    SegResult r = segment_video("/tmp/vs_test_many/in.mp4", dir, "/tmp/vs_test_many/index.m3u8",
                                "seg", ".ts", 1, 0);
    TEST_ASSERT(r == SEG_OK, "plus de 4096 segments : segmentation reussie");

    char *content = read_file_content("/tmp/vs_test_many/index.m3u8");
    TEST_ASSERT(content != NULL, "index.m3u8 present");
    if (content) {
        TEST_ASSERT(strstr(content, "#EXT-X-ENDLIST") != NULL, "contient #EXT-X-ENDLIST");
        TEST_ASSERT(strstr(content, "seg-4300.ts") != NULL, "contient le segment 4300");
        free(content);
    }
    snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
    if (system(cmd) != 0) { /* nettoyage best-effort */ }
}

static void test_segment_playlist_complete(void) {
    printf("test_segment_playlist_complete\n");
    if (!ffmpeg_available()) { printf("  [SKIP] ffmpeg absent\n"); return; }

    const char *dir = "/tmp/vs_test_playlist";
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "rm -rf %s && mkdir -p %s", dir, dir);
    if (system(cmd) != 0) return;

    if (!make_test_video("/tmp/vs_test_playlist/in.mp4", 120,
        "-c:v libx264 -preset ultrafast -g 10 -keyint_min 10 -sc_threshold 0 -c:a aac -b:a 16k")) {
        printf("  [SKIP] generation de la video impossible\n");
        return;
    }
    // Segmentation rapide : bien plus de segments que d'ecritures de playlist intermediaires.
    SegResult r = segment_video("/tmp/vs_test_playlist/in.mp4", dir, "/tmp/vs_test_playlist/index.m3u8",
                                "seg", ".ts", 1, 0);
    TEST_ASSERT(r == SEG_OK, "segmentation reussie");

    char *content = read_file_content("/tmp/vs_test_playlist/index.m3u8");
    TEST_ASSERT(content != NULL, "index.m3u8 present");
    if (content) {
        int extinf = 0;
        for (const char *p = content; (p = strstr(p, "#EXTINF:")) != NULL; p++) extinf++;
        TEST_ASSERT(extinf == 120, "la playlist finale liste les 120 segments");
        TEST_ASSERT(strstr(content, "seg-120.ts") != NULL, "contient le dernier segment");
        TEST_ASSERT(strstr(content, "#EXT-X-ENDLIST") != NULL, "contient #EXT-X-ENDLIST");
        free(content);
    }
    snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
    if (system(cmd) != 0) { /* nettoyage best-effort */ }
}

static void test_pipeline_same_output(void) {
    printf("test_pipeline_same_output\n");
    if (!ffmpeg_available()) { printf("  [SKIP] ffmpeg absent\n"); return; }

    const char *dir_a = "/tmp/vs_test_pipe_a";
    const char *dir_b = "/tmp/vs_test_pipe_b";
    char cmd[512];
    snprintf(cmd, sizeof(cmd), "rm -rf %s %s && mkdir -p %s %s", dir_a, dir_b, dir_a, dir_b);
    if (system(cmd) != 0) return;

    if (!make_test_video("/tmp/vs_test_pipe_a/in.mp4", 300,
        "-c:v libx264 -preset ultrafast -g 10 -keyint_min 10 -sc_threshold 0 -c:a aac -b:a 16k")) {
        printf("  [SKIP] generation de la video impossible\n");
        return;
    }

    setenv("SEGMENTER_PIPELINE", "0", 1);
    SegResult ra = segment_video("/tmp/vs_test_pipe_a/in.mp4", dir_a, "/tmp/vs_test_pipe_a/index.m3u8",
                                 "seg", ".ts", 2, 0);
    setenv("SEGMENTER_PIPELINE", "1", 1);
    SegResult rb = segment_video("/tmp/vs_test_pipe_a/in.mp4", dir_b, "/tmp/vs_test_pipe_b/index.m3u8",
                                 "seg", ".ts", 2, 0);
    unsetenv("SEGMENTER_PIPELINE");

    TEST_ASSERT(ra == SEG_OK && rb == SEG_OK, "les deux modes reussissent");

    // Meme playlist et memes segments, octet pour octet.
    snprintf(cmd, sizeof(cmd),
        "cmp -s %s/index.m3u8 %s/index.m3u8 && for f in %s/seg-*.ts; do cmp -s \"$f\" %s/$(basename \"$f\") || exit 1; done",
        dir_a, dir_b, dir_a, dir_b);
    TEST_ASSERT(system(cmd) == 0, "pipeline et lecture sequentielle produisent des fichiers identiques");

    snprintf(cmd, sizeof(cmd), "rm -rf %s %s", dir_a, dir_b);
    if (system(cmd) != 0) { /* nettoyage best-effort */ }
}

static void test_segment_rejects_unsupported_codec(void) {
    printf("test_segment_rejects_unsupported_codec\n");
    if (!ffmpeg_available()) { printf("  [SKIP] ffmpeg absent\n"); return; }

    const char *dir = "/tmp/vs_test_codec";
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "rm -rf %s && mkdir -p %s", dir, dir);
    if (system(cmd) != 0) return;

    if (!make_test_video("/tmp/vs_test_codec/in.mkv", 3, "-c:v libx264 -g 10 -c:a libopus")) {
        printf("  [SKIP] generation de la video impossible\n");
        return;
    }
    SegResult r = segment_video("/tmp/vs_test_codec/in.mkv", dir, "/tmp/vs_test_codec/index.m3u8",
                                "seg", ".ts", 1, 0);
    TEST_ASSERT(r == SEG_ERR, "audio Opus : segmentation refusee");
    TEST_ASSERT(!file_exists("/tmp/vs_test_codec/index.m3u8"), "aucun index ecrit pour un codec refuse");

    snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
    if (system(cmd) != 0) { /* nettoyage best-effort */ }
}

int main(void) {
    printf("=== Tests unitaires : write_index_file ===\n\n");

    test_write_index_basic();
    test_write_index_islast_true();
    test_write_index_islast_false();
    test_write_index_empty();
    test_write_index_rename_cleanup();
    test_ensure_capacity_grows();
    test_codec_support();
    test_input_io();
    test_segment_more_than_old_limit();
    test_segment_playlist_complete();
    test_pipeline_same_output();
    test_segment_rejects_unsupported_codec();

    printf("\n=== Resultat : %d/%d tests reussis ===\n", tests_passed, tests_run);

    return (tests_passed == tests_run) ? 0 : 1;
}