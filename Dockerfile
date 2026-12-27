FROM debian:bookworm-slim AS builder

RUN apt-get update && apt-get install -y \
    build-essential \
    cmake \
    libavcodec-dev \
    libavformat-dev \
    libavutil-dev \
    libswscale-dev \
    pkg-config \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY CMakeLists.txt main.c video_segmenter.c video_segmenter.h test_video_segmenter.c job_queue.c job_queue.h test_job_queue.c watcher.c watcher.h test_watcher.c processor.c processor.h test_processor.c cleanup.c cleanup.h test_cleanup.c service.c service.h service_main.c test_service.c ./
RUN cmake -B build -DCMAKE_BUILD_TYPE=Release \
    && cmake --build build --target video_segmenter test_job_queue test_watcher test_processor test_cleanup test_service video_service


FROM debian:bookworm-slim AS release

RUN apt-get update && apt-get install -y \
    bash \
    ffmpeg \
    inotify-tools \
    libavcodec59 \
    libavformat59 \
    libavutil57 \
    libswscale6 \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /app

COPY --from=builder /src/build/video_segmenter /app/usr/local/bin/video_segmenter
COPY --from=builder /src/build/video_service /app/video_service
COPY video_processor.sh /app/video_processor.sh

RUN chmod +x /app/video_processor.sh /app/video_service /app/usr/local/bin/video_segmenter

ENTRYPOINT ["/app/video_processor.sh", "watch"]