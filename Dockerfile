# --- Dépendances de compilation (partagées par "builder" et "tests") ---
FROM debian:bookworm-slim AS base

RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential \
    cmake \
    libavcodec-dev \
    libavformat-dev \
    libavutil-dev \
    pkg-config \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src


# --- Compilation du programme : uniquement les sources de production, sans les tests ---
FROM base AS builder

COPY CMakeLists.txt main.c video_segmenter.c video_segmenter.h pkt_queue.c pkt_queue.h \
     job_queue.c job_queue.h watcher.c watcher.h processor.c processor.h \
     cleanup.c cleanup.h service.c service.h service_main.c ./
RUN cmake -B build -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTS=OFF \
    && cmake --build build --target video_segmenter video_service


# --- Tests (à la demande) : docker build --target tests . ---
FROM base AS tests

COPY *.c *.h CMakeLists.txt ./
RUN cmake -B build -DCMAKE_BUILD_TYPE=Debug \
    && cmake --build build \
    && ctest --test-dir build --output-on-failure


# --- Image finale : bibliothèques d'exécution et deux binaires ---
FROM debian:bookworm-slim AS release

RUN apt-get update && apt-get install -y --no-install-recommends \
    libavcodec59 \
    libavformat59 \
    libavutil57 \
    && rm -rf /var/lib/apt/lists/*

# Même utilisateur (10001) que le backend Java : les fichiers de ./data ont le même propriétaire.
# /app/tmp et /app/var reçoivent les dossiers de travail et le journal par défaut.
RUN groupadd --system --gid 10001 app \
    && useradd --system --uid 10001 --gid app --no-create-home app \
    && mkdir -p /app/tmp /app/var \
    && chown -R app:app /app

WORKDIR /app

COPY --from=builder /src/build/video_segmenter /app/usr/local/bin/video_segmenter
COPY --from=builder /src/build/video_service /app/video_service

USER app

ENTRYPOINT ["/app/video_service", "watch"]
